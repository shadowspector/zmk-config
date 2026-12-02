/*
 * Orbital Mouse for ZMK.
 *
 * A port of Pascal Getreuer's QMK "Orbital Mouse" module
 * (https://getreuer.info/posts/keyboards/orbital-mouse/).
 * The pointer moves along a heading: Forward/Back move along it, Steer turns
 * it. Fast/Slow change speed while held. Straight (an addition for this
 * keyboard) turns Forward/Back/Steer into plain up/down/left/right while held,
 * like getreuer's OM_CS_* keys.
 *
 * Movement goes out as relative input events from this behavior's device, so
 * the keymap needs a "zmk,input-listener" node pointing at it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zmk_behavior_orbital_mouse

#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>

#include <zmk/behavior.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

/* Actions, matching the constants in the keymap. */
#define OM_FORWARD 0
#define OM_BACK 1
#define OM_STEER_LEFT 2
#define OM_STEER_RIGHT 3
#define OM_FAST 4
#define OM_SLOW 5
#define OM_STRAIGHT 6

/* getreuer's defaults. */
#define INTERVAL_MS 16
#define NUM_ANGLES 64
#define NUM_SPEED_CURVE_INTERVALS 16
#define RADIUS 36                           /* orbit radius, pixels */
#define RADIUS_Q6_2 ((uint8_t)(RADIUS * 4)) /* Q6.2 */
#define SLOW_MOVE_FACTOR_Q_8 85             /* 0.333 */
#define SLOW_TURN_FACTOR_Q_8 128            /* 0.5 */
#define FAST_MOVE_FACTOR_Q4_4 48            /* 3.0 */
#define FAST_TURN_FACTOR_Q4_4 32            /* 2.0 */

enum {
    HELD_U = 1,
    HELD_D = 2,
    HELD_L = 4,
    HELD_R = 8,
};

struct behavior_orbital_mouse_config {
    uint8_t speed_curve[NUM_SPEED_CURVE_INTERVALS];
};

static struct {
    const struct device *dev;
    const struct behavior_orbital_mouse_config *cfg;
    struct k_work_delayable work;
    bool running;
    int16_t x; /* sub-pixel accumulators, Q8.8 */
    int16_t y;
    int16_t speed;
    uint8_t held_keys;
    uint8_t move_t;
    int8_t move_dir;
    int8_t steer_dir;
    uint16_t angle; /* Q6.8, 0 = up, 16 = left, 32 = down, 48 = right */
    bool slow;
    bool fast;
    bool straight;
} state;

/*
 * Fixed-point sine with specified amplitude and phase.
 * amplitude: nonnegative Q6.2. phase: [0, 63]. Returns Q6.8.
 */
static int16_t scaled_sin(uint8_t amplitude, uint8_t phase) {
    static const uint8_t lut[NUM_ANGLES / 2] = {0,   25,  50,  74,  98,  120, 142, 162,
                                                180, 197, 212, 225, 236, 244, 250, 254,
                                                255, 254, 250, 244, 236, 225, 212, 197,
                                                180, 162, 142, 120, 98,  74,  50,  25};
    int16_t value =
        (int16_t)(((uint16_t)amplitude * lut[phase & (NUM_ANGLES / 2 - 1)] + 2) >> 2);
    return ((NUM_ANGLES / 2) & phase) == 0 ? value : -value;
}

static int16_t scaled_cos(uint8_t amplitude, uint8_t phase) {
    return scaled_sin(amplitude, phase + (NUM_ANGLES / 4));
}

static void wake(void) {
    if (!state.running) {
        state.running = true;
        k_work_reschedule(&state.work, K_NO_WAIT);
    }
}

static int8_t dir_from_bits(uint8_t bits) {
    static const int8_t dir[4] = {0, 1, -1, 0};
    return dir[bits & 3];
}

/* Steering moves the pointer around its orbit, like getreuer's version. */
static void set_angle_fractional(uint16_t angle) {
    state.x += scaled_sin(RADIUS_Q6_2, state.angle >> 8);
    state.y += scaled_cos(RADIUS_Q6_2, state.angle >> 8);
    state.angle = angle;
    state.x -= scaled_sin(RADIUS_Q6_2, angle >> 8);
    state.y -= scaled_cos(RADIUS_Q6_2, angle >> 8);
}

/* Angle for the held keys in Straight mode, or 0 if none (0x80 marks "up"). */
static uint8_t straight_angle(void) {
    static const uint8_t angles[16] = {
        [HELD_U] = 0x80,
        [HELD_U | HELD_L] = 1 * (NUM_ANGLES / 8),
        [HELD_L] = 2 * (NUM_ANGLES / 8),
        [HELD_D | HELD_L] = 3 * (NUM_ANGLES / 8),
        [HELD_D] = 4 * (NUM_ANGLES / 8),
        [HELD_D | HELD_R] = 5 * (NUM_ANGLES / 8),
        [HELD_R] = 6 * (NUM_ANGLES / 8),
        [HELD_U | HELD_R] = 7 * (NUM_ANGLES / 8),
    };
    return angles[state.held_keys & 0xF];
}

/* Recompute movement and steering from the keys held now. */
static void update_dirs(void) {
    int8_t move_dir = 0;

    if (state.straight && (state.held_keys & 0xF)) {
        const uint8_t angle = straight_angle();
        if (angle) {
            state.angle = (uint16_t)(angle & (NUM_ANGLES - 1)) << 8;
            move_dir = 1;
        }
        state.steer_dir = 0;
    } else {
        move_dir = dir_from_bits(state.held_keys);
        state.steer_dir = dir_from_bits(state.held_keys >> 2);
    }

    if (state.move_dir != move_dir) {
        state.move_dir = move_dir;
        state.move_t = 0;
    }
    wake();
}

static void tick(struct k_work *work) {
    bool active = false;

    if (state.move_dir) {
        const uint8_t *curve = state.cfg->speed_curve;
        if (state.move_t <= 16 * (NUM_SPEED_CURVE_INTERVALS - 1)) {
            if (state.move_t == 0) {
                state.speed = (int16_t)curve[0] * 16;
            } else {
                const uint8_t i = (state.move_t - 1) / 16;
                state.speed += (int16_t)curve[i + 1] - (int16_t)curve[i];
            }
            ++state.move_t;
        }
        uint8_t speed = (state.speed + 8) / 16;
        if (state.slow) {
            speed = ((uint16_t)speed * (1 + SLOW_MOVE_FACTOR_Q_8)) >> 8;
        } else if (state.fast) {
            uint16_t s = ((uint16_t)speed * (1 + FAST_MOVE_FACTOR_Q4_4)) >> 4;
            speed = s > 255 ? 255 : s;
        }
        state.x -= state.move_dir * scaled_sin(speed, state.angle >> 8);
        state.y -= state.move_dir * scaled_cos(speed, state.angle >> 8);
        active = true;
    }

    if (state.steer_dir) {
        int16_t step = state.slow ? SLOW_TURN_FACTOR_Q_8
                                  : (state.fast ? FAST_TURN_FACTOR_Q4_4 << 4 : 256);
        set_angle_fractional(state.angle + state.steer_dir * step);
        active = true;
    }

    const int16_t dx = state.x / 256;
    const int16_t dy = state.y / 256;
    state.x -= dx * 256;
    state.y -= dy * 256;
    if (dx || dy) {
        input_report_rel(state.dev, INPUT_REL_X, dx, false, K_FOREVER);
        input_report_rel(state.dev, INPUT_REL_Y, dy, true, K_FOREVER);
    }

    if (active) {
        k_work_reschedule(&state.work, K_MSEC(INTERVAL_MS));
    } else {
        state.running = false;
    }
}

static int on_binding(struct zmk_behavior_binding *binding, bool pressed) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    state.dev = dev;
    state.cfg = dev->config;

    uint8_t mask = 0;
    switch (binding->param1) {
    case OM_FORWARD:
        mask = HELD_U;
        break;
    case OM_BACK:
        mask = HELD_D;
        break;
    case OM_STEER_LEFT:
        mask = HELD_L;
        break;
    case OM_STEER_RIGHT:
        mask = HELD_R;
        break;
    case OM_FAST:
        state.fast = pressed;
        return ZMK_BEHAVIOR_OPAQUE;
    case OM_SLOW:
        state.slow = pressed;
        return ZMK_BEHAVIOR_OPAQUE;
    case OM_STRAIGHT:
        state.straight = pressed;
        update_dirs();
        return ZMK_BEHAVIOR_OPAQUE;
    default:
        LOG_ERR("orbital mouse: unknown action %d", binding->param1);
        return -ENOTSUP;
    }

    if (pressed) {
        state.held_keys |= mask;
    } else {
        state.held_keys &= ~mask;
    }
    update_dirs();
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_orbital_mouse_binding_pressed(struct zmk_behavior_binding *binding,
                                            struct zmk_behavior_binding_event event) {
    return on_binding(binding, true);
}

static int on_orbital_mouse_binding_released(struct zmk_behavior_binding *binding,
                                             struct zmk_behavior_binding_event event) {
    return on_binding(binding, false);
}

static int behavior_orbital_mouse_init(const struct device *dev) {
    static bool initialized;
    if (!initialized) {
        k_work_init_delayable(&state.work, tick);
        initialized = true;
    }
    return 0;
}

static const struct behavior_driver_api behavior_orbital_mouse_driver_api = {
    .binding_pressed = on_orbital_mouse_binding_pressed,
    .binding_released = on_orbital_mouse_binding_released,
};

#define ORBITAL_MOUSE_INST(n)                                                                      \
    BUILD_ASSERT(DT_INST_PROP_LEN(n, speed_curve) == NUM_SPEED_CURVE_INTERVALS,                    \
                 "speed-curve needs 16 values");                                                   \
    static const struct behavior_orbital_mouse_config behavior_orbital_mouse_config_##n = {        \
        .speed_curve = DT_INST_PROP(n, speed_curve),                                               \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, behavior_orbital_mouse_init, NULL, NULL,                            \
                            &behavior_orbital_mouse_config_##n, POST_KERNEL,                       \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                                   \
                            &behavior_orbital_mouse_driver_api);

DT_INST_FOREACH_STATUS_OKAY(ORBITAL_MOUSE_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
