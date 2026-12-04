/*
 * After-key morph for ZMK.
 *
 * Invokes its first binding if the key pressed just before it was at one of
 * `trigger-positions`, otherwise its second binding. Used for getreuer's
 * "Magic, then Repeat" patterns: Repeat right after the Magic key types N
 * (or S) instead of repeating the last letter.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zmk_behavior_after_key_morph

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>

#include <zmk/behavior.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define MAX_HELD 4

struct behavior_after_key_morph_config {
    struct zmk_behavior_binding after_binding;
    struct zmk_behavior_binding default_binding;
    size_t trigger_positions_len;
    uint32_t trigger_positions[];
};

/* The two most recent key presses (position), newest first. */
static uint32_t recent[2] = {UINT32_MAX, UINT32_MAX};

/* Which binding each held key chose, so release goes to the same one. */
static struct {
    bool used;
    uint32_t position;
    const struct zmk_behavior_binding *binding;
} held[MAX_HELD];

static int after_key_position_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    if (ev != NULL && ev->state) {
        recent[1] = recent[0];
        recent[0] = ev->position;
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(behavior_after_key_morph, after_key_position_listener);
ZMK_SUBSCRIPTION(behavior_after_key_morph, zmk_position_state_changed);

static bool is_trigger(const struct behavior_after_key_morph_config *cfg, uint32_t position) {
    for (size_t i = 0; i < cfg->trigger_positions_len; i++) {
        if (cfg->trigger_positions[i] == position) {
            return true;
        }
    }
    return false;
}

static int on_after_key_morph_binding_pressed(struct zmk_behavior_binding *binding,
                                              struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct behavior_after_key_morph_config *cfg = dev->config;

    /* Our own press may or may not be recorded yet, depending on listener order. */
    const uint32_t previous = (recent[0] == event.position) ? recent[1] : recent[0];
    const struct zmk_behavior_binding *chosen =
        is_trigger(cfg, previous) ? &cfg->after_binding : &cfg->default_binding;

    for (int i = 0; i < MAX_HELD; i++) {
        if (!held[i].used) {
            held[i].used = true;
            held[i].position = event.position;
            held[i].binding = chosen;
            break;
        }
    }
    return zmk_behavior_invoke_binding((struct zmk_behavior_binding *)chosen, event, true);
}

static int on_after_key_morph_binding_released(struct zmk_behavior_binding *binding,
                                               struct zmk_behavior_binding_event event) {
    for (int i = 0; i < MAX_HELD; i++) {
        if (held[i].used && held[i].position == event.position) {
            held[i].used = false;
            return zmk_behavior_invoke_binding((struct zmk_behavior_binding *)held[i].binding,
                                               event, false);
        }
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_after_key_morph_driver_api = {
    .binding_pressed = on_after_key_morph_binding_pressed,
    .binding_released = on_after_key_morph_binding_released,
};

#define _TRANSFORM_ENTRY(idx, node)                                                                \
    {                                                                                              \
        .behavior_dev = DEVICE_DT_NAME(DT_INST_PHANDLE_BY_IDX(node, bindings, idx)),               \
        .param1 = COND_CODE_0(DT_INST_PHA_HAS_CELL_AT_IDX(node, bindings, idx, param1), (0),       \
                              (DT_INST_PHA_BY_IDX(node, bindings, idx, param1))),                  \
        .param2 = COND_CODE_0(DT_INST_PHA_HAS_CELL_AT_IDX(node, bindings, idx, param2), (0),       \
                              (DT_INST_PHA_BY_IDX(node, bindings, idx, param2))),                  \
    }

#define AFTER_KEY_MORPH_INST(n)                                                                    \
    static const struct behavior_after_key_morph_config behavior_after_key_morph_config_##n = {    \
        .after_binding = _TRANSFORM_ENTRY(0, n),                                                   \
        .default_binding = _TRANSFORM_ENTRY(1, n),                                                 \
        .trigger_positions_len = DT_INST_PROP_LEN(n, trigger_positions),                           \
        .trigger_positions = DT_INST_PROP(n, trigger_positions),                                   \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, &behavior_after_key_morph_config_##n,             \
                            POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                      \
                            &behavior_after_key_morph_driver_api);

DT_INST_FOREACH_STATUS_OKAY(AFTER_KEY_MORPH_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
