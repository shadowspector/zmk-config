/*
 * Select Word for ZMK.
 *
 * A port of Pascal Getreuer's QMK "Select Word" module
 * (https://getreuer.info/posts/keyboards/select-word/), Windows/Linux only.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zmk_behavior_select_word

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>

#include <zmk/behavior.h>
#include <zmk/behavior_queue.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/hid.h>
#include <zmk/keys.h>

#include <dt-bindings/zmk/hid_usage.h>
#include <dt-bindings/zmk/hid_usage_pages.h>
#include <dt-bindings/zmk/modifiers.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

/* Actions, matching the constants in the keymap. */
#define SW_WORD 0      /* select word forward, press again to extend */
#define SW_WORD_BACK 1 /* select word backward, press again to extend */
#define SW_LINE 2      /* select line, press again to extend down */
#define SW_LINE_UP 3   /* select line backward, press again to extend up */

/* Key codes, written out to avoid pulling dt-bindings/zmk/keys.h into C. */
#define K(id) ZMK_HID_USAGE(HID_USAGE_KEY, id)
#define K_HOME K(HID_USAGE_KEY_KEYBOARD_HOME)
#define K_END K(HID_USAGE_KEY_KEYBOARD_END)
#define K_RIGHT K(HID_USAGE_KEY_KEYBOARD_RIGHTARROW)
#define K_LEFT K(HID_USAGE_KEY_KEYBOARD_LEFTARROW)
#define K_DOWN K(HID_USAGE_KEY_KEYBOARD_DOWNARROW)
#define K_UP K(HID_USAGE_KEY_KEYBOARD_UPARROW)

struct behavior_select_word_config {
    uint32_t tap_ms;
    uint32_t timeout_ms;
};

/*
 * Selection direction, like getreuer's selection_dir:
 * 0 = nothing selected, +1/-1 = words forward/backward, +2/-2 = lines down/up.
 */
static int8_t selection_dir;

/* The key being held while the select-word key is held, or 0 if none. */
static uint32_t held_keycode;

/* When the keys we queued will have finished sending. */
static int64_t queue_end;

/* Keycodes pressed before this time were sent by us and don't reset the selection. */
static int64_t ignore_keycodes_until;

static const struct behavior_select_word_config *active_cfg;
static struct k_work_delayable idle_timer;
static struct k_work_delayable unmask_timer;

static void idle_timeout(struct k_work *work) {
    LOG_DBG("select word: idle timeout, resetting");
    selection_dir = 0;
}

/*
 * Like getreuer's version, hide any modifiers you're holding (say Ctrl on the
 * Nav home row) while we send our keys, so they don't change what we type.
 */
static void unmask_timeout(struct k_work *work) { zmk_hid_masked_modifiers_clear(); }

/* Queue up one &kp press or release, then wait. */
static void send(const struct zmk_behavior_binding_event *event, uint32_t keycode, bool press,
                 uint32_t wait) {
    const struct zmk_behavior_binding kp = {
        .behavior_dev = DEVICE_DT_NAME(DT_NODELABEL(kp)),
        .param1 = keycode,
    };
    int64_t now = k_uptime_get();
    if (queue_end < now) {
        queue_end = now;
    }
    queue_end += wait;
    /* Set this first: an idle queue runs the binding right away, inside this call. */
    ignore_keycodes_until = queue_end + 20;
    zmk_behavior_queue_add(event, kp, press, wait);
}

static void tap(const struct zmk_behavior_binding_event *event, uint32_t keycode) {
    send(event, keycode, true, active_cfg->tap_ms);
    send(event, keycode, false, active_cfg->tap_ms);
}

static void hold(const struct zmk_behavior_binding_event *event, uint32_t keycode) {
    send(event, keycode, true, active_cfg->tap_ms);
    held_keycode = keycode;
}

static bool is_reversal(int8_t dir) {
    return selection_dir != 0 && ((selection_dir < 0) != (dir < 0));
}

/*
 * dir > 0: Ctrl+Right, Ctrl+Left, then hold Ctrl+Shift+Right.
 * dir < 0: Ctrl+Left, Ctrl+Right, then hold Ctrl+Shift+Left.
 * If a selection exists already, only the last step, which extends it.
 */
static void select_word(const struct zmk_behavior_binding_event *event, int8_t dir) {
    if (is_reversal(dir)) {
        tap(event, dir < 0 ? K_RIGHT : K_LEFT);
    }
    if (selection_dir == 0) {
        tap(event, LC((dir < 0 ? K_LEFT : K_RIGHT)));
        tap(event, LC((dir < 0 ? K_RIGHT : K_LEFT)));
    }
    hold(event, LC(LS((dir < 0 ? K_LEFT : K_RIGHT))));
    selection_dir = dir;
}

/*
 * dir > 0: Home, Shift+End. Pressed again: hold Shift+Down, then Shift+End on release.
 * dir < 0: End, Shift+Home. Pressed again: hold Shift+Up, then Shift+Home on release.
 */
static void select_line(const struct zmk_behavior_binding_event *event, int8_t dir) {
    if (selection_dir != dir) {
        if (is_reversal(dir)) {
            tap(event, dir < 0 ? K_LEFT : K_RIGHT);
            selection_dir = 0;
        }
        if (selection_dir == 0) {
            tap(event, dir < 0 ? K_END : K_HOME);
        }
        tap(event, LS((dir < 0 ? K_HOME : K_END)));
    } else {
        hold(event, LS((dir < 0 ? K_UP : K_DOWN)));
    }
    selection_dir = dir;
}

static void release_held(const struct zmk_behavior_binding_event *event) {
    if (held_keycode == 0) {
        return;
    }
    uint32_t keycode = held_keycode;
    held_keycode = 0;
    send(event, keycode, false, active_cfg->tap_ms);

    /* After extending by lines, make sure the whole last line is selected. */
    if (keycode == LS(K_DOWN)) {
        tap(event, LS(K_END));
    } else if (keycode == LS(K_UP)) {
        tap(event, LS(K_HOME));
    }
}

static int on_select_word_binding_pressed(struct zmk_behavior_binding *binding,
                                          struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    active_cfg = dev->config;

    k_work_cancel_delayable(&idle_timer);
    k_work_cancel_delayable(&unmask_timer);
    zmk_hid_masked_modifiers_set(0xFF);
    release_held(&event);

    switch (binding->param1) {
    case SW_WORD:
        select_word(&event, 1);
        break;
    case SW_WORD_BACK:
        select_word(&event, -1);
        break;
    case SW_LINE:
        select_line(&event, 2);
        break;
    case SW_LINE_UP:
        select_line(&event, -2);
        break;
    default:
        LOG_ERR("select word: unknown action %d", binding->param1);
        zmk_hid_masked_modifiers_clear();
        return -ENOTSUP;
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_select_word_binding_released(struct zmk_behavior_binding *binding,
                                           struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    active_cfg = dev->config;

    release_held(&event);

    /* Show held modifiers again once everything queued has been sent. */
    int64_t remaining = queue_end - k_uptime_get();
    k_work_reschedule(&unmask_timer, K_MSEC(remaining > 0 ? remaining + 5 : 5));

    if (active_cfg->timeout_ms > 0) {
        k_work_reschedule(&idle_timer, K_MSEC(active_cfg->timeout_ms));
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

/*
 * Typing any other key (not a modifier, not a layer key) ends the selection,
 * so the next select-word press starts fresh. Like getreuer's version,
 * modifiers and layer holds are ignored.
 */
static int select_word_keycode_listener(const zmk_event_t *eh) {
    const struct zmk_keycode_state_changed *ev = as_zmk_keycode_state_changed(eh);
    if (ev == NULL || !ev->state || selection_dir == 0) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    if (is_mod(ev->usage_page, ev->keycode) || k_uptime_get() < ignore_keycodes_until) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    LOG_DBG("select word: other key pressed, resetting");
    selection_dir = 0;
    k_work_cancel_delayable(&idle_timer);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(behavior_select_word, select_word_keycode_listener);
ZMK_SUBSCRIPTION(behavior_select_word, zmk_keycode_state_changed);

static int behavior_select_word_init(const struct device *dev) {
    static bool initialized;
    if (!initialized) {
        k_work_init_delayable(&idle_timer, idle_timeout);
        k_work_init_delayable(&unmask_timer, unmask_timeout);
        initialized = true;
    }
    return 0;
}

static const struct behavior_driver_api behavior_select_word_driver_api = {
    .binding_pressed = on_select_word_binding_pressed,
    .binding_released = on_select_word_binding_released,
};

#define SELECT_WORD_INST(n)                                                                        \
    static const struct behavior_select_word_config behavior_select_word_config_##n = {            \
        .tap_ms = DT_INST_PROP(n, tap_ms),                                                         \
        .timeout_ms = DT_INST_PROP(n, timeout_ms),                                                 \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, behavior_select_word_init, NULL, NULL,                              \
                            &behavior_select_word_config_##n, POST_KERNEL,                         \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                                   \
                            &behavior_select_word_driver_api);

DT_INST_FOREACH_STATUS_OKAY(SELECT_WORD_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
