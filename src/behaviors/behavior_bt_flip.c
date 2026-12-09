/*
 * BT flip for ZMK.
 *
 * One key to switch between two Bluetooth profiles: if the first profile in
 * `profiles` is active, select the second; otherwise select the first.
 * Profiles are zero-based (the keys labelled BT 0, BT 1, ...).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zmk_behavior_bt_flip

#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>

#include <zmk/behavior.h>
#include <zmk/ble.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

struct behavior_bt_flip_config {
    uint8_t first;
    uint8_t second;
};

static int on_bt_flip_pressed(struct zmk_behavior_binding *binding,
                              struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct behavior_bt_flip_config *cfg = dev->config;

    uint8_t target = (zmk_ble_active_profile_index() == cfg->first) ? cfg->second : cfg->first;
    LOG_DBG("bt flip to profile %d", target);
    return zmk_ble_prof_select(target);
}

static int on_bt_flip_released(struct zmk_behavior_binding *binding,
                               struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_bt_flip_driver_api = {
    .binding_pressed = on_bt_flip_pressed,
    .binding_released = on_bt_flip_released,
};

#define BT_FLIP_INST(n)                                                                            \
    BUILD_ASSERT(DT_INST_PROP_LEN(n, profiles) == 2, "bt-flip needs exactly two profiles");      \
    static const struct behavior_bt_flip_config behavior_bt_flip_config_##n = {                    \
        .first = DT_INST_PROP_BY_IDX(n, profiles, 0),                                              \
        .second = DT_INST_PROP_BY_IDX(n, profiles, 1),                                             \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, &behavior_bt_flip_config_##n, POST_KERNEL,        \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_bt_flip_driver_api);

DT_INST_FOREACH_STATUS_OKAY(BT_FLIP_INST)

#endif
