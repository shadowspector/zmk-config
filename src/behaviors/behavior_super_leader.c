/*
 * Super Leader for ZMK, after getreuer's QMK "Super Leader".
 *
 * Put it on the comma key. Tap it, then type a short code (like "p") to run
 * that code's binding. If what you type isn't a code, or you wait past the
 * timeout, you just get a comma followed by whatever you typed, so normal
 * typing (", " or "a,b") still works. Holding a modifier when you press the
 * key skips the leader and uses the second binding (Shift+comma -> "!").
 *
 * Sequences are keycode-based: the letters you type, wherever they are on
 * the keymap. If one code is the start of another, the shorter one wins.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zmk_behavior_super_leader

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>

#include <dt-bindings/zmk/hid_usage_pages.h>
#include <dt-bindings/zmk/modifiers.h>
#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/hid.h>
#include <zmk/keymap.h>
#include <zmk/keys.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define MAX_SEQ_LEN 5
#define MAX_HELD 8

struct sl_seq {
    uint8_t len;
    uint32_t keys[MAX_SEQ_LEN];
    struct zmk_behavior_binding binding;
};

struct sl_config {
    struct zmk_behavior_binding plain;    /* typed on no match / timeout */
    struct zmk_behavior_binding with_mod; /* used when a modifier is held */
    uint32_t timeout_ms;
    size_t seqs_len;
    const struct sl_seq *seqs;
};

static const struct sl_config *cfg;
static bool active;
static bool replaying;
static bool with_mod_pressed;
static struct zmk_behavior_binding_event leader_event;

/* Keys typed since the leader, as encoded keycodes (with implicit mods). */
static uint32_t buf[MAX_SEQ_LEN];
static uint8_t buf_len;

/* Keys whose press we swallowed, so their release is swallowed too. */
static uint32_t held[MAX_HELD];
static uint8_t held_len;

static struct k_work_delayable timeout_work;

static inline uint32_t usage_of(uint32_t encoded) {
    uint32_t page = ZMK_HID_USAGE_PAGE(encoded);
    uint32_t id = ZMK_HID_USAGE_ID(encoded);
    if (!page) {
        page = HID_USAGE_KEY;
    }
    return ZMK_HID_USAGE(page, id);
}

static void tap(const struct zmk_behavior_binding *binding, int64_t timestamp) {
    struct zmk_behavior_binding_event ev = leader_event;
    ev.timestamp = timestamp;
    zmk_behavior_invoke_binding(binding, ev, true);
    zmk_behavior_invoke_binding(binding, ev, false);
}

/* No code matched: type the comma, then the keys we held back. */
static void flush(int64_t timestamp) {
    active = false;
    k_work_cancel_delayable(&timeout_work);
    replaying = true;
    /* Don't let a Shift that's down right now turn the comma into "<". */
    zmk_hid_masked_modifiers_set(0xFF);
    tap(&cfg->plain, timestamp);
    zmk_hid_masked_modifiers_clear();
    for (int i = 0; i < buf_len; i++) {
        raise_zmk_keycode_state_changed_from_encoded(buf[i], true, timestamp);
        raise_zmk_keycode_state_changed_from_encoded(buf[i], false, timestamp);
    }
    replaying = false;
    buf_len = 0;
}

static void timeout_handler(struct k_work *work) {
    if (active) {
        LOG_DBG("super leader: timeout");
        flush(k_uptime_get());
    }
}

static int on_pressed(struct zmk_behavior_binding *binding,
                      struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    if (active) {
        flush(event.timestamp); /* ",," -> first comma, then start again */
    }
    cfg = dev->config;
    leader_event = event;

    if (zmk_hid_get_explicit_mods()) {
        with_mod_pressed = true;
        return zmk_behavior_invoke_binding(&cfg->with_mod, event, true);
    }

    active = true;
    buf_len = 0;
    k_work_reschedule(&timeout_work, K_MSEC(cfg->timeout_ms));
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_released(struct zmk_behavior_binding *binding,
                       struct zmk_behavior_binding_event event) {
    if (with_mod_pressed) {
        with_mod_pressed = false;
        return zmk_behavior_invoke_binding(&cfg->with_mod, event, false);
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_super_leader_driver_api = {
    .binding_pressed = on_pressed,
    .binding_released = on_released,
};

static bool take_held(uint32_t usage) {
    for (int i = 0; i < held_len; i++) {
        if (held[i] == usage) {
            held[i] = held[--held_len];
            return true;
        }
    }
    return false;
}

static int super_leader_listener(const zmk_event_t *eh) {
    struct zmk_keycode_state_changed *ev = as_zmk_keycode_state_changed(eh);
    if (ev == NULL || replaying) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    const uint32_t page = ev->usage_page, id = ev->keycode;
    const uint32_t usage = ZMK_HID_USAGE(page, id);

    if (!ev->state) {
        return take_held(usage) ? ZMK_EV_EVENT_HANDLED : ZMK_EV_EVENT_BUBBLE;
    }
    if (!active || is_mod(ev->usage_page, ev->keycode)) {
        return ZMK_EV_EVENT_BUBBLE; /* Shift etc. don't end or count. */
    }

    /* Would this key continue or finish any code? */
    const struct sl_seq *done = NULL;
    bool possible = false;
    if (ev->usage_page == HID_USAGE_KEY && buf_len < MAX_SEQ_LEN) {
        for (int s = 0; s < cfg->seqs_len && !done; s++) {
            const struct sl_seq *seq = &cfg->seqs[s];
            if (seq->len <= buf_len) {
                continue;
            }
            bool match = usage_of(seq->keys[buf_len]) == usage;
            for (int i = 0; match && i < buf_len; i++) {
                match = usage_of(seq->keys[i]) == usage_of(buf[i]);
            }
            if (match) {
                possible = true;
                if (seq->len == buf_len + 1) {
                    done = seq;
                }
            }
        }
    }

    if (!possible) {
        flush(ev->timestamp);
        return ZMK_EV_EVENT_BUBBLE; /* then this key types normally */
    }

    if (held_len < MAX_HELD) {
        held[held_len++] = usage;
    }
    if (done) {
        LOG_DBG("super leader: code matched");
        active = false;
        buf_len = 0;
        k_work_cancel_delayable(&timeout_work);
        tap(&done->binding, ev->timestamp);
    } else {
        buf[buf_len++] = APPLY_MODS(ev->implicit_modifiers, usage);
        k_work_reschedule(&timeout_work, K_MSEC(cfg->timeout_ms));
    }
    return ZMK_EV_EVENT_HANDLED;
}

/* Runs before Sentence Case and the HID listener (link order). */
ZMK_LISTENER(behavior_super_leader, super_leader_listener);
ZMK_SUBSCRIPTION(behavior_super_leader, zmk_keycode_state_changed);

static int super_leader_init(const struct device *dev) {
    static bool inited;
    if (!inited) {
        k_work_init_delayable(&timeout_work, timeout_handler);
        inited = true;
    }
    return 0;
}

#define SL_KEY(i, node) DT_PROP_BY_IDX(node, sequence, i)

#define SL_SEQ(node)                                                                               \
    {                                                                                              \
        .len = DT_PROP_LEN(node, sequence),                                                        \
        .keys = {LISTIFY(DT_PROP_LEN(node, sequence), SL_KEY, (, ), node)},                        \
        .binding = ZMK_KEYMAP_EXTRACT_BINDING(0, node),                                            \
    },

#define SL_CHECK(node)                                                                             \
    BUILD_ASSERT(DT_PROP_LEN(node, sequence) <= MAX_SEQ_LEN,                                       \
                 "super leader: codes can be at most 5 keys long");

#define SL_INST(n)                                                                                 \
    DT_INST_FOREACH_CHILD(n, SL_CHECK)                                                             \
    static const struct sl_seq sl_seqs_##n[] = {DT_INST_FOREACH_CHILD(n, SL_SEQ)};                 \
    static const struct sl_config sl_config_##n = {                                                \
        .plain = ZMK_KEYMAP_EXTRACT_BINDING(0, DT_DRV_INST(n)),                                    \
        .with_mod = ZMK_KEYMAP_EXTRACT_BINDING(1, DT_DRV_INST(n)),                                 \
        .timeout_ms = DT_INST_PROP(n, timeout_ms),                                                 \
        .seqs_len = ARRAY_SIZE(sl_seqs_##n),                                                       \
        .seqs = sl_seqs_##n,                                                                       \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, super_leader_init, NULL, NULL, &sl_config_##n, POST_KERNEL,         \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                                   \
                            &behavior_super_leader_driver_api);

DT_INST_FOREACH_STATUS_OKAY(SL_INST)

#endif
