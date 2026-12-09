/*
 * Sentence Case for ZMK.
 *
 * A port of Pascal Getreuer's QMK "Sentence Case" module
 * (https://getreuer.info/posts/keyboards/sentence-case/).
 * After a sentence ends ("." "?" or "!", then Space), the next letter is
 * capitalized automatically.
 *
 * This isn't a key behavior: it watches every key you type. Configure it with
 * a devicetree node, e.g.
 *     sentence_case { compatible = "zmk,sentence-case"; ignored-layers = <6>; };
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zmk_sentence_case

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/hid.h>
#include <zmk/keymap.h>
#include <zmk/keys.h>

#include <dt-bindings/zmk/hid_usage.h>
#include <dt-bindings/zmk/hid_usage_pages.h>
#include <dt-bindings/zmk/modifiers.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define SC_NODE DT_INST(0, DT_DRV_COMPAT)
#define TIMEOUT_MS DT_PROP(SC_NODE, timeout_ms)

static const uint8_t ignored_layers[] = DT_PROP_OR(SC_NODE, ignored_layers, {});

/* How many recent keys/states to remember, same as getreuer's defaults. */
#define KEY_BUFFER_SIZE 8
#define STATE_HISTORY_SIZE 6

enum {
    STATE_INIT,   /* Initial state. */
    STATE_WORD,   /* Within a word. */
    STATE_ABBREV, /* Within an abbreviation like "e.g.". */
    STATE_ENDING, /* Sentence ended. */
    STATE_PRIMED, /* In the space after an ending: capitalize the next letter. */
};

static uint8_t sentence_state = STATE_INIT;
static uint8_t state_history[STATE_HISTORY_SIZE];
static uint32_t key_buffer[KEY_BUFFER_SIZE];
/* The letter we last capitalized; retyping it (after Backspace) stays lowercase. */
static uint32_t suppress_key;

static struct k_work_delayable idle_timer;

static void set_state(uint8_t new_state) {
    if (new_state != sentence_state) {
        LOG_DBG("sentence case: state %d -> %d", sentence_state, new_state);
    }
    sentence_state = new_state;
}

static void clear_state_history(void) {
    k_work_cancel_delayable(&idle_timer);
    memset(state_history, STATE_INIT, sizeof(state_history));
    set_state(STATE_INIT);
}

static void clear_all(void) {
    clear_state_history();
    suppress_key = 0;
    memset(key_buffer, 0, sizeof(key_buffer));
}

static void idle_timeout(struct k_work *work) {
    LOG_DBG("sentence case: idle timeout");
    clear_state_history();
}

/* True if the last keys typed match pattern (letters compared without Shift). */
static bool just_typed(const uint32_t *pattern, int len) {
    const uint32_t *buf = key_buffer + KEY_BUFFER_SIZE - len;
    for (int i = 0; i < len; i++) {
        if (buf[i] != pattern[i]) {
            return false;
        }
    }
    return true;
}

/* "vs." and "etc." are not real sentence endings. */
static bool is_real_ending(void) {
    static const uint32_t vs[] = {HID_USAGE_KEY_KEYBOARD_SPACEBAR, HID_USAGE_KEY_KEYBOARD_V,
                                  HID_USAGE_KEY_KEYBOARD_S,
                                  HID_USAGE_KEY_KEYBOARD_PERIOD_AND_GREATER_THAN};
    static const uint32_t etc[] = {HID_USAGE_KEY_KEYBOARD_SPACEBAR, HID_USAGE_KEY_KEYBOARD_E,
                                   HID_USAGE_KEY_KEYBOARD_T, HID_USAGE_KEY_KEYBOARD_C,
                                   HID_USAGE_KEY_KEYBOARD_PERIOD_AND_GREATER_THAN};
    return !just_typed(vs, ARRAY_SIZE(vs)) && !just_typed(etc, ARRAY_SIZE(etc));
}

/*
 * Sort a key press into: 'a' letter, '.' sentence ending, '#' other symbol,
 * ' ' space, '\'' quote, or '\0' for anything else (which resets).
 */
static char classify(uint32_t keycode, uint8_t mods) {
    if (mods & ~(MOD_LSFT | MOD_RSFT | MOD_RALT)) {
        return '\0'; /* Ctrl/Alt/GUI shortcut. */
    }
    const bool shifted = mods & (MOD_LSFT | MOD_RSFT);

    if (keycode >= HID_USAGE_KEY_KEYBOARD_A && keycode <= HID_USAGE_KEY_KEYBOARD_Z) {
        return 'a';
    }
    switch (keycode) {
    case HID_USAGE_KEY_KEYBOARD_PERIOD_AND_GREATER_THAN: /* . (Shift: >) */
        return shifted ? '#' : '.';
    case HID_USAGE_KEY_KEYBOARD_1_AND_EXCLAMATION:   /* Shift: ! */
    case HID_USAGE_KEY_KEYBOARD_SLASH_AND_QUESTION_MARK: /* Shift: ? */
        return shifted ? '.' : '#';
    case HID_USAGE_KEY_KEYBOARD_2_AND_AT ... HID_USAGE_KEY_KEYBOARD_0_AND_RIGHT_PARENTHESIS:
    case HID_USAGE_KEY_KEYBOARD_MINUS_AND_UNDERSCORE ... HID_USAGE_KEY_KEYBOARD_SEMICOLON_AND_COLON:
    case HID_USAGE_KEY_KEYBOARD_GRAVE_ACCENT_AND_TILDE:
    case HID_USAGE_KEY_KEYBOARD_COMMA_AND_LESS_THAN:
        return '#';
    case HID_USAGE_KEY_KEYBOARD_SPACEBAR:
        return ' ';
    case HID_USAGE_KEY_KEYBOARD_APOSTROPHE_AND_QUOTE: /* ' and " */
        return '\'';
    }
    return '\0';
}

/* Turned on and off with the &sentence_case behavior (e.g. leader codes). */
static bool sc_enabled = true;

void sentence_case_set_enabled(bool on) {
    sc_enabled = on;
    clear_all();
}

bool sentence_case_is_enabled(void) { return sc_enabled; }

static bool on_ignored_layer(void) {
    for (int i = 0; i < ARRAY_SIZE(ignored_layers); i++) {
        if (zmk_keymap_layer_active(ignored_layers[i])) {
            return true;
        }
    }
    return false;
}

static int sentence_case_listener(const zmk_event_t *eh) {
    struct zmk_keycode_state_changed *ev = as_zmk_keycode_state_changed(eh);
    if (ev == NULL || !ev->state) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    if (!sc_enabled || on_ignored_layer()) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    if (is_mod(ev->usage_page, ev->keycode)) {
        return ZMK_EV_EVENT_BUBBLE; /* Holding a modifier doesn't count. */
    }

    if (TIMEOUT_MS > 0) {
        k_work_reschedule(&idle_timer, K_MSEC(TIMEOUT_MS));
    }

    if (ev->usage_page != HID_USAGE_KEY) {
        clear_all(); /* Media keys etc. */
        return ZMK_EV_EVENT_BUBBLE;
    }
    const uint32_t keycode = ev->keycode;

    /* Backspace undoes one step, so fixing a typo doesn't confuse it. */
    if (keycode == HID_USAGE_KEY_KEYBOARD_DELETE_BACKSPACE) {
        set_state(state_history[STATE_HISTORY_SIZE - 1]);
        memmove(state_history + 1, state_history, STATE_HISTORY_SIZE - 1);
        state_history[0] = STATE_INIT;
        memmove(key_buffer + 1, key_buffer, (KEY_BUFFER_SIZE - 1) * sizeof(key_buffer[0]));
        key_buffer[0] = 0;
        return ZMK_EV_EVENT_BUBBLE;
    }

    const uint8_t mods = zmk_hid_get_explicit_mods() | ev->implicit_modifiers;
    uint8_t new_state = STATE_INIT;

    switch (classify(keycode, mods)) {
    case '\0':
        clear_all();
        return ZMK_EV_EVENT_BUBBLE;

    case 'a':
        switch (sentence_state) {
        case STATE_ABBREV:
        case STATE_ENDING:
            new_state = STATE_ABBREV;
            break;
        case STATE_PRIMED:
            if (keycode != suppress_key) {
                suppress_key = keycode;
                ev->implicit_modifiers |= MOD_LSFT; /* Capitalize this letter. */
                LOG_DBG("sentence case: capitalizing 0x%02X", keycode);
                new_state = STATE_WORD;
            }
            break;
        default:
            new_state = STATE_WORD;
        }
        break;

    case '.':
        new_state = (sentence_state == STATE_WORD) ? STATE_ENDING : STATE_ABBREV;
        break;

    case ' ':
        if (sentence_state == STATE_PRIMED ||
            (sentence_state == STATE_ENDING && is_real_ending())) {
            new_state = STATE_PRIMED;
            suppress_key = 0;
        }
        break;

    case '\'':
        new_state = sentence_state;
        break;

    case '#':
    default:
        break;
    }

    memmove(key_buffer, key_buffer + 1, (KEY_BUFFER_SIZE - 1) * sizeof(key_buffer[0]));
    memmove(state_history, state_history + 1, STATE_HISTORY_SIZE - 1);
    key_buffer[KEY_BUFFER_SIZE - 1] = keycode;
    if (new_state == STATE_ENDING && !is_real_ending()) {
        new_state = STATE_INIT;
    }
    state_history[STATE_HISTORY_SIZE - 1] = sentence_state;
    set_state(new_state);
    return ZMK_EV_EVENT_BUBBLE;
}

/*
 * The Shift we add must be on the event before ZMK's HID listener sends it to
 * the computer. Listeners run in link order, and module code links ahead of
 * the HID listener (checked in the built firmware's symbol table).
 */
ZMK_LISTENER(sentence_case, sentence_case_listener);
ZMK_SUBSCRIPTION(sentence_case, zmk_keycode_state_changed);

static int sentence_case_init(void) {
    k_work_init_delayable(&idle_timer, idle_timeout);
    clear_all();
    return 0;
}

SYS_INIT(sentence_case_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
