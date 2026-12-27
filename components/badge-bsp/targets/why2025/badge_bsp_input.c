// SPDX-FileCopyrightText: 2026 Nicolai Electronics
// SPDX-License-Identifier: MIT

#include <stdint.h>
#include <stdio.h>
#include "badge_bsp_input_hooks.h"
#include "bsp/i2c.h"
#include "bsp/input.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "tca8418.h"
#include "why2025_hardware.h"

void bsp_audio_why2025_volume_step(int direction);  // badge_bsp_audio.c
void bsp_display_why2025_toggle_auto_rotation(void);  // badge_bsp_rotation.c
esp_err_t why2025_usb_keyboard_start(void);              // badge_bsp_usb_keyboard.c

static char const* TAG = "BSP INPUT";

static QueueHandle_t           event_queue       = NULL;
static bool                    prev_button_state = false;
static tca8418_handle_t        tca8418_handle    = {0};
static uint32_t                active_modifiers  = 0;
static bool                    super_used        = false;
static i2c_master_bus_handle_t i2c_handle;

typedef enum {
    WHY2025_KEY_ESC       = 1,
    // Symbol keys, numbered as on the Tanmatsu so the launcher/app icons match the key caps:
    // F1 cross, F2 triangle, F3 square, F4 circle, F5 cloud, F6 diamond.
    // On the WHY2025 the square is the first key (code 2) and the cross the third (code 4).
    WHY2025_KEY_F1        = 4,
    WHY2025_KEY_F2        = 3,
    WHY2025_KEY_F3        = 2,
    WHY2025_KEY_F4        = 5,
    WHY2025_KEY_F5        = 6,
    WHY2025_KEY_F6        = 7,
    WHY2025_KEY_BACKSPACE = 8,
    WHY2025_KEY_NUM_0     = 9,

    WHY2025_KEY_NUM_MINUS = 10,
    WHY2025_KEY_GRAVE     = 11,
    WHY2025_KEY_NUM_1     = 12,
    WHY2025_KEY_NUM_2     = 13,
    WHY2025_KEY_NUM_3     = 14,
    WHY2025_KEY_NUM_4     = 15,
    WHY2025_KEY_NUM_5     = 16,
    WHY2025_KEY_NUM_6     = 17,
    WHY2025_KEY_NUM_7     = 18,
    WHY2025_KEY_NUM_8     = 19,

    WHY2025_KEY_NUM_9 = 20,
    WHY2025_KEY_TAB   = 21,
    WHY2025_KEY_Q     = 22,
    WHY2025_KEY_W     = 23,
    WHY2025_KEY_E     = 24,
    WHY2025_KEY_R     = 25,
    WHY2025_KEY_T     = 26,
    WHY2025_KEY_Y     = 27,
    WHY2025_KEY_U     = 28,
    WHY2025_KEY_I     = 29,
    WHY2025_KEY_O     = 30,

    WHY2025_KEY_FN = 31,
    WHY2025_KEY_A  = 32,
    WHY2025_KEY_S  = 33,
    WHY2025_KEY_D  = 34,
    WHY2025_KEY_F  = 35,
    WHY2025_KEY_G  = 36,
    WHY2025_KEY_H  = 37,
    WHY2025_KEY_J  = 38,
    WHY2025_KEY_K  = 39,
    WHY2025_KEY_L  = 40,

    WHY2025_KEY_LEFT_SHIFT = 41,
    WHY2025_KEY_Z          = 42,
    WHY2025_KEY_X          = 43,
    WHY2025_KEY_C          = 44,
    WHY2025_KEY_V          = 45,
    WHY2025_KEY_B          = 46,
    WHY2025_KEY_N          = 47,
    WHY2025_KEY_M          = 48,
    WHY2025_KEY_COMMA      = 49,
    WHY2025_KEY_DOT        = 50,

    WHY2025_KEY_LEFT        = 51,
    WHY2025_KEY_DOWN        = 52,
    WHY2025_KEY_RIGHT       = 53,
    WHY2025_KEY_SLASH       = 54,
    WHY2025_KEY_UP          = 55,
    WHY2025_KEY_RIGHT_SHIFT = 56,
    WHY2025_KEY_SEMICOLON   = 57,
    WHY2025_KEY_APOSTROPHE  = 58,
    WHY2025_KEY_ENTER       = 59,
    WHY2025_KEY_EQUAL       = 60,

    WHY2025_KEY_CTRL         = 61,
    WHY2025_KEY_SUPER        = 62,
    WHY2025_KEY_LEFT_ALT     = 63,
    WHY2025_KEY_BACKSLASH    = 64,
    WHY2025_KEY_SPACE        = 65,
    WHY2025_KEY_RIGHT_ALT    = 68,
    WHY2025_KEY_P            = 69,
    WHY2025_KEY_LEFT_BRACKET = 70,

    WHY2025_KEY_RIGHT_BRACKET = 80,

} WHY2025_keys_t;

// Current key state, for bsp_input_read_navigation_key() / bsp_input_read_scancode().
static bool nav_state[64];
static bool scancode_state[0x200];  // 0x00-0xff plain, 0x100 | low byte for 0xe0xx escaped codes

static int scancode_index(uint32_t scancode) {
    scancode &= ~(uint32_t)BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
    if (scancode < 0x100) return (int)scancode;
    if ((scancode & 0xff00) == 0xe000) return 0x100 | (int)(scancode & 0xff);
    return -1;
}

static void send_navigation_event(bsp_input_navigation_key_t key, bool state, uint32_t modifiers) {
    if ((unsigned)key < sizeof(nav_state)) nav_state[key] = state;
    bsp_input_event_t event = {
        .type                      = INPUT_EVENT_TYPE_NAVIGATION,
        .args_navigation.key       = key,
        .args_navigation.modifiers = modifiers,
        .args_navigation.state     = state,
    };
    // Offer to hooks first; if consumed, don't queue
    if (!bsp_input_hooks_process(&event)) {
        xQueueSend(event_queue, &event, 0);
    }
}

static void send_keyboard_event(char ascii, char const* utf8, uint32_t modifiers) {
    bsp_input_event_t event = {
        .type                    = INPUT_EVENT_TYPE_KEYBOARD,
        .args_keyboard.ascii     = ascii,
        .args_keyboard.modifiers = modifiers,
    };
    strlcpy(event.args_keyboard.utf8, utf8, sizeof(event.args_keyboard.utf8));
    // Offer to hooks first; if consumed, don't queue
    if (!bsp_input_hooks_process(&event)) {
        xQueueSend(event_queue, &event, 0);
    }
}

static void send_action_event(bsp_input_action_type_t action, bool state) {
    bsp_input_event_t event = {
        .type              = INPUT_EVENT_TYPE_ACTION,
        .args_action.type  = action,
        .args_action.state = state,
    };
    // Offer to hooks first; if consumed, don't queue
    if (!bsp_input_hooks_process(&event)) {
        xQueueSend(event_queue, &event, 0);
    }
}

static void send_scancode_event(bsp_input_scancode_t scancode, bool state) {
    int index = scancode_index(scancode);
    if (index >= 0) scancode_state[index] = state;
    bsp_input_event_t event = {
        .type                   = INPUT_EVENT_TYPE_SCANCODE,
        .args_scancode.scancode = scancode | (state ? 0 : BSP_INPUT_SCANCODE_RELEASE_MODIFIER),
    };
    // Offer to hooks first; if consumed, don't queue
    if (!bsp_input_hooks_process(&event)) {
        xQueueSend(event_queue, &event, 0);
    }
}

// State (pressed/released) of the key event currently being handled. Text is only
// entered on key press; without this every character was entered twice (press + release).
static bool text_entry_key_pressed = false;

static void handle_keyboard_text_entry(char ascii, char ascii_shift, char const* utf8, char const* utf8_shift,
                                       char const* utf8_alt, char const* utf8_shift_alt, uint32_t modifiers) {
    if (!text_entry_key_pressed) {
        return;
    }
    char              value_ascii = (modifiers & BSP_INPUT_MODIFIER_SHIFT) ? ascii_shift : ascii;
    char const*       value_utf8  = (modifiers & BSP_INPUT_MODIFIER_ALT_R)
                                        ? ((modifiers & BSP_INPUT_MODIFIER_SHIFT) ? utf8_shift_alt : utf8_alt)
                                        : ((modifiers & BSP_INPUT_MODIFIER_SHIFT) ? utf8_shift : utf8);
    bsp_input_event_t event       = {
        .type                    = INPUT_EVENT_TYPE_KEYBOARD,
        .args_keyboard.ascii     = value_ascii,
        .args_keyboard.modifiers = modifiers,
    };
    if (value_utf8) {
        strlcpy(event.args_keyboard.utf8, value_utf8, sizeof(event.args_keyboard.utf8));
    } else {
        event.args_keyboard.utf8[0] = value_ascii;
        event.args_keyboard.utf8[1] = 0;
    }
    xQueueSend(event_queue, &event, 0);
}

static void tca8418_cad_callback(tca8418_handle_t* handle) {
    ESP_LOGI(TAG, "Ctrl-Alt-Del key sequence detected\r\n");
}

static void tca8418_overflow_callback(tca8418_handle_t* handle) {
    ESP_LOGW(TAG, "key event FIFO overflow\r\n");
}

static void tca8418_lock_callback(tca8418_handle_t* handle) {
    ESP_LOGI(TAG, "keypad lock state changed\r\n");
}

static void tca8418_gpi_callback(tca8418_handle_t* handle) {
    ESP_LOGI(TAG, "GPI state changed\r\n");
}

// Scancodes for keys that the switch below only reports as navigation/modifier events.
// The Tanmatsu BSP sends a scancode for every key and apps (e.g. the game ports) rely on it.
static uint32_t why2025_extra_scancode(WHY2025_keys_t key) {
    switch (key) {
        case WHY2025_KEY_ESC: return BSP_INPUT_SCANCODE_ESC;
        case WHY2025_KEY_F1: return BSP_INPUT_SCANCODE_F1;
        case WHY2025_KEY_F2: return BSP_INPUT_SCANCODE_F2;
        case WHY2025_KEY_F3: return BSP_INPUT_SCANCODE_F3;
        case WHY2025_KEY_F4: return BSP_INPUT_SCANCODE_F4;
        case WHY2025_KEY_F5: return BSP_INPUT_SCANCODE_F5;
        case WHY2025_KEY_F6: return BSP_INPUT_SCANCODE_F6;
        case WHY2025_KEY_TAB: return BSP_INPUT_SCANCODE_TAB;
        case WHY2025_KEY_BACKSPACE: return BSP_INPUT_SCANCODE_BACKSPACE;
        case WHY2025_KEY_ENTER: return BSP_INPUT_SCANCODE_ENTER;
        case WHY2025_KEY_SPACE: return BSP_INPUT_SCANCODE_SPACE;
        case WHY2025_KEY_UP: return BSP_INPUT_SCANCODE_ESCAPED_GREY_UP;
        case WHY2025_KEY_DOWN: return BSP_INPUT_SCANCODE_ESCAPED_GREY_DOWN;
        case WHY2025_KEY_LEFT: return BSP_INPUT_SCANCODE_ESCAPED_GREY_LEFT;
        case WHY2025_KEY_RIGHT: return BSP_INPUT_SCANCODE_ESCAPED_GREY_RIGHT;
        case WHY2025_KEY_LEFT_SHIFT: return BSP_INPUT_SCANCODE_LEFTSHIFT;
        case WHY2025_KEY_RIGHT_SHIFT: return BSP_INPUT_SCANCODE_RIGHTSHIFT;
        case WHY2025_KEY_CTRL: return BSP_INPUT_SCANCODE_LEFTCTRL;
        case WHY2025_KEY_LEFT_ALT: return BSP_INPUT_SCANCODE_LEFTALT;
        case WHY2025_KEY_RIGHT_ALT: return BSP_INPUT_SCANCODE_ESCAPED_RALT;
        case WHY2025_KEY_SUPER: return BSP_INPUT_SCANCODE_ESCAPED_LEFTMETA;
        default: return 0;
    }
}

// One key of the badge's matrix (WHY2025_keys_t), pressed or released. The USB keyboard
// (badge_bsp_usb_keyboard.c) comes in here too, so both behave the same.
static void handle_key(uint8_t code, bool pressed) {
    // The space bar sits on three switches: 65 left, 66 middle, 67 right (key matrix columns 4, 5, 6 on the
    // carrier). Each switch is reported on its own as the Tanmatsu's split space bar (SPACE_L / _M / _R
    // navigation keys: games use the ends as mouse buttons). As text and as the space scancode the bar is one
    // key: down when the first switch goes down, up when the last goes up.
    if (code >= 65 && code <= 67) {
        static const bsp_input_navigation_key_t part[3] = {
            BSP_INPUT_NAVIGATION_KEY_SPACE_L, BSP_INPUT_NAVIGATION_KEY_SPACE_M, BSP_INPUT_NAVIGATION_KEY_SPACE_R};
        send_navigation_event(part[code - 65], pressed, active_modifiers);
        static uint8_t space_switches = 0;
        bool           was_down       = space_switches != 0;
        uint8_t        bit            = (uint8_t)(1u << (code - 65));
        space_switches = pressed ? (space_switches | bit) : (space_switches & ~bit);
        bool now_down  = space_switches != 0;
        if (now_down == was_down) {
            return;
        }
        code    = WHY2025_KEY_SPACE;
        pressed = now_down;
    }
    WHY2025_keys_t key = (WHY2025_keys_t)code;

    // Fn + '-' / Fn + '=': the system volume, in every app (badge_bsp_audio.c). The app does not see
    // these keys, also not their release.
    if (key == WHY2025_KEY_NUM_MINUS || key == WHY2025_KEY_EQUAL) {
        static bool volume_key_down[2];
        int         up = key == WHY2025_KEY_EQUAL;
        if (pressed && (active_modifiers & BSP_INPUT_MODIFIER_FUNCTION)) {
            volume_key_down[up] = true;
            bsp_audio_why2025_volume_step(up ? 1 : -1);
            return;
        }
        if (!pressed && volume_key_down[up]) {
            volume_key_down[up] = false;
            return;
        }
    }

    // Fn + R: automatic rotation on/off for every app (badge_bsp_rotation.c). The app does not see the key.
    if (key == WHY2025_KEY_R) {
        static bool rotation_key_down;
        if (pressed && (active_modifiers & BSP_INPUT_MODIFIER_FUNCTION)) {
            rotation_key_down = true;
            bsp_display_why2025_toggle_auto_rotation();
            return;
        }
        if (!pressed && rotation_key_down) {
            rotation_key_down = false;
            return;
        }
    }

    text_entry_key_pressed = pressed;

    if (key != WHY2025_KEY_SUPER) {
        super_used = true;
    }

    switch (key) {
        case WHY2025_KEY_ESC:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_ESC, pressed, active_modifiers);
            break;
        case WHY2025_KEY_F1:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_F1, pressed, active_modifiers);
            break;
        case WHY2025_KEY_NUM_9:
            send_scancode_event(BSP_INPUT_SCANCODE_9, pressed);
            handle_keyboard_text_entry('9', '(', "9", "(", "‘", "̆", active_modifiers);
            break;
        case WHY2025_KEY_NUM_8:
            send_scancode_event(BSP_INPUT_SCANCODE_8, pressed);
            handle_keyboard_text_entry('8', '*', "8", "*", "¾", "̨", active_modifiers);
            break;
        case WHY2025_KEY_NUM_7:
            send_scancode_event(BSP_INPUT_SCANCODE_7, pressed);
            handle_keyboard_text_entry('7', '&', "7", "&", "½", "̛", active_modifiers);
            break;
        case WHY2025_KEY_F2:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_F2, pressed, active_modifiers);
            break;
        case WHY2025_KEY_F3:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_F3, pressed, active_modifiers);
            break;
        case WHY2025_KEY_F4:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_F4, pressed, active_modifiers);
            break;
        case WHY2025_KEY_F5:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_F5, pressed, active_modifiers);
            break;
        case WHY2025_KEY_F6:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_F6, pressed, active_modifiers);
            break;
        case WHY2025_KEY_Q:
            send_scancode_event(BSP_INPUT_SCANCODE_Q, pressed);
            handle_keyboard_text_entry('q', 'Q', "q", "Q", "ä", "Ä", active_modifiers);
            break;
        case WHY2025_KEY_W:
            send_scancode_event(BSP_INPUT_SCANCODE_W, pressed);
            handle_keyboard_text_entry('w', 'W', "w", "W", "å", "Å", active_modifiers);
            break;
        case WHY2025_KEY_E:
            send_scancode_event(BSP_INPUT_SCANCODE_E, pressed);
            handle_keyboard_text_entry('e', 'E', "e", "E", "é", "É", active_modifiers);
            break;
        case WHY2025_KEY_R:
            send_scancode_event(BSP_INPUT_SCANCODE_R, pressed);
            handle_keyboard_text_entry('r', 'R', "r", "R", "®", "™", active_modifiers);
            break;
        case WHY2025_KEY_T:
            send_scancode_event(BSP_INPUT_SCANCODE_T, pressed);
            handle_keyboard_text_entry('t', 'T', "t", "T", "þ", "Þ", active_modifiers);
            break;
        case WHY2025_KEY_Y:
            send_scancode_event(BSP_INPUT_SCANCODE_Y, pressed);
            handle_keyboard_text_entry('y', 'Y', "y", "Y", "ü", "Ü", active_modifiers);
            break;
        case WHY2025_KEY_U:
            send_scancode_event(BSP_INPUT_SCANCODE_U, pressed);
            handle_keyboard_text_entry('u', 'U', "u", "U", "ú", "Ú", active_modifiers);
            break;
        case WHY2025_KEY_I:
            send_scancode_event(BSP_INPUT_SCANCODE_I, pressed);
            handle_keyboard_text_entry('i', 'I', "i", "I", "í", "Í", active_modifiers);
            break;
        case WHY2025_KEY_O:
            send_scancode_event(BSP_INPUT_SCANCODE_O, pressed);
            handle_keyboard_text_entry('o', 'O', "o", "O", "ó", "Ó", active_modifiers);
            break;
        case WHY2025_KEY_TAB:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_TAB, pressed, active_modifiers);
            break;
        case WHY2025_KEY_A:
            send_scancode_event(BSP_INPUT_SCANCODE_A, pressed);
            handle_keyboard_text_entry('a', 'A', "a", "A", "á", "Á", active_modifiers);
            break;
        case WHY2025_KEY_S:
            send_scancode_event(BSP_INPUT_SCANCODE_S, pressed);
            handle_keyboard_text_entry('s', 'S', "s", "S", "ß", "§", active_modifiers);
            break;
        case WHY2025_KEY_D:
            send_scancode_event(BSP_INPUT_SCANCODE_D, pressed);
            handle_keyboard_text_entry('d', 'D', "d", "D", "ð", "Ð", active_modifiers);
            break;
        case WHY2025_KEY_F:
            send_scancode_event(BSP_INPUT_SCANCODE_F, pressed);
            handle_keyboard_text_entry('f', 'F', "f", "F", "ë", "Ë", active_modifiers);
            break;
        case WHY2025_KEY_G:
            send_scancode_event(BSP_INPUT_SCANCODE_G, pressed);
            handle_keyboard_text_entry('g', 'G', "g", "G", "g", "G", active_modifiers);
            break;
        case WHY2025_KEY_H:
            send_scancode_event(BSP_INPUT_SCANCODE_H, pressed);
            handle_keyboard_text_entry('h', 'H', "h", "H", "h", "H", active_modifiers);
            break;
        case WHY2025_KEY_J:
            send_scancode_event(BSP_INPUT_SCANCODE_J, pressed);
            handle_keyboard_text_entry('j', 'J', "j", "J", "ï", "Ï", active_modifiers);
            break;
        case WHY2025_KEY_K:
            send_scancode_event(BSP_INPUT_SCANCODE_K, pressed);
            handle_keyboard_text_entry('k', 'K', "k", "K", "œ", "Œ", active_modifiers);
            break;
        case WHY2025_KEY_L:
            send_scancode_event(BSP_INPUT_SCANCODE_L, pressed);
            handle_keyboard_text_entry('l', 'L', "l", "L", "ø", "L", active_modifiers);
            break;
        case WHY2025_KEY_LEFT_SHIFT:
            if (pressed) {
                active_modifiers |= BSP_INPUT_MODIFIER_SHIFT_L;
            } else {
                active_modifiers &= ~(BSP_INPUT_MODIFIER_SHIFT_L);
            }
            break;
        case WHY2025_KEY_Z:
            send_scancode_event(BSP_INPUT_SCANCODE_Z, pressed);
            handle_keyboard_text_entry('z', 'Z', "z", "Z", "æ", "Æ", active_modifiers);
            break;
        case WHY2025_KEY_X:
            send_scancode_event(BSP_INPUT_SCANCODE_X, pressed);
            handle_keyboard_text_entry('x', 'X', "x", "X", "·", " ̵", active_modifiers);
            break;
        case WHY2025_KEY_C:
            send_scancode_event(BSP_INPUT_SCANCODE_C, pressed);
            handle_keyboard_text_entry('c', 'C', "c", "C", "©", "¢", active_modifiers);
            break;
        case WHY2025_KEY_V:
            send_scancode_event(BSP_INPUT_SCANCODE_V, pressed);
            handle_keyboard_text_entry('v', 'V', "v", "V", "v", "V", active_modifiers);
            break;
        case WHY2025_KEY_B:
            send_scancode_event(BSP_INPUT_SCANCODE_B, pressed);
            handle_keyboard_text_entry('b', 'B', "b", "B", "b", "B", active_modifiers);
            break;
        case WHY2025_KEY_N:
            send_scancode_event(BSP_INPUT_SCANCODE_N, pressed);
            handle_keyboard_text_entry('n', 'N', "n", "N", "ñ", "Ñ", active_modifiers);
            break;
        case WHY2025_KEY_M:
            send_scancode_event(BSP_INPUT_SCANCODE_M, pressed);
            handle_keyboard_text_entry('m', 'M', "m", "M", "µ", "±", active_modifiers);
            break;
        case WHY2025_KEY_COMMA:
            send_scancode_event(BSP_INPUT_SCANCODE_COMMA, pressed);
            handle_keyboard_text_entry(',', '<', ",", "<", "̧", "̌", active_modifiers);
            break;
        case WHY2025_KEY_DOT:
            send_scancode_event(BSP_INPUT_SCANCODE_DOT, pressed);
            handle_keyboard_text_entry('.', '>', ".", ">", "̇", "̌", active_modifiers);
            break;
        case WHY2025_KEY_CTRL:
            if (pressed) {
                active_modifiers |= BSP_INPUT_MODIFIER_CTRL_L;
            } else {
                active_modifiers &= ~(BSP_INPUT_MODIFIER_CTRL_L);
            }
            break;
        case WHY2025_KEY_SUPER:
            if (pressed) {
                active_modifiers |= BSP_INPUT_MODIFIER_SUPER_L;
                super_used        = false;
            } else {
                active_modifiers &= ~(BSP_INPUT_MODIFIER_SUPER_L);
                if (!super_used) {
                    send_navigation_event(BSP_INPUT_NAVIGATION_KEY_SUPER, true, active_modifiers);
                    send_navigation_event(BSP_INPUT_NAVIGATION_KEY_SUPER, false, active_modifiers);
                }
            }
            break;
        case WHY2025_KEY_LEFT_ALT:
            if (pressed) {
                active_modifiers |= BSP_INPUT_MODIFIER_ALT_L;
            } else {
                active_modifiers &= ~(BSP_INPUT_MODIFIER_ALT_L);
            }
            break;
        case WHY2025_KEY_BACKSLASH:
            send_scancode_event(BSP_INPUT_SCANCODE_BACKSLASH, pressed);
            handle_keyboard_text_entry('\\', '|', "\\", "|", "̇", "̌", active_modifiers);
            break;
        case WHY2025_KEY_SPACE:  // the whole bar (see above); its parts went out as SPACE_L / _M / _R
            handle_keyboard_text_entry(' ', ' ', " ", " ", " ", " ", active_modifiers);
            break;
        case WHY2025_KEY_RIGHT:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_RIGHT, pressed, active_modifiers);
            break;
        case WHY2025_KEY_DOWN:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_DOWN, pressed, active_modifiers);
            break;
        case WHY2025_KEY_LEFT:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_LEFT, pressed, active_modifiers);
            break;
        case WHY2025_KEY_RIGHT_ALT:
            if (pressed) {
                active_modifiers |= BSP_INPUT_MODIFIER_ALT_R;
            } else {
                active_modifiers &= ~(BSP_INPUT_MODIFIER_ALT_R);
            }
            break;
        case WHY2025_KEY_NUM_MINUS:
            send_scancode_event(BSP_INPUT_SCANCODE_MINUS, pressed);
            handle_keyboard_text_entry('-', '_', "-", "_", "¥", "̣", active_modifiers);
            break;
        case WHY2025_KEY_GRAVE:
            send_scancode_event(BSP_INPUT_SCANCODE_GRAVE, pressed);
            handle_keyboard_text_entry('`', '~', "`", "~", "", "", active_modifiers);
            break;
        case WHY2025_KEY_FN:
            if (pressed) {
                active_modifiers |= BSP_INPUT_MODIFIER_FUNCTION;
            } else {
                active_modifiers &= ~(BSP_INPUT_MODIFIER_FUNCTION);
            }
            send_scancode_event(BSP_INPUT_SCANCODE_FN, pressed);
            break;
        case WHY2025_KEY_NUM_6:
            send_scancode_event(BSP_INPUT_SCANCODE_6, pressed);
            handle_keyboard_text_entry('6', '^', "6", "^", "¼", "̂", active_modifiers);
            break;
        case WHY2025_KEY_NUM_5:
            send_scancode_event(BSP_INPUT_SCANCODE_5, pressed);
            handle_keyboard_text_entry('5', '%', "5", "%", "€", "¸", active_modifiers);
            break;
        case WHY2025_KEY_NUM_4:
            send_scancode_event(BSP_INPUT_SCANCODE_4, pressed);
            handle_keyboard_text_entry('4', '$', "4", "$", "¤", "£", active_modifiers);
            break;
        case WHY2025_KEY_RIGHT_BRACKET:
            send_scancode_event(BSP_INPUT_SCANCODE_RIGHTBRACE, pressed);
            handle_keyboard_text_entry(']', '}', "]", "}", "»", "”", active_modifiers);
            break;
        case WHY2025_KEY_LEFT_BRACKET:
            send_scancode_event(BSP_INPUT_SCANCODE_LEFTBRACE, pressed);
            handle_keyboard_text_entry('[', '{', "[", "{", "«", "“", active_modifiers);
            break;
        case WHY2025_KEY_P:
            send_scancode_event(BSP_INPUT_SCANCODE_P, pressed);
            handle_keyboard_text_entry('p', 'P', "p", "P", "ö", "Ö", active_modifiers);
            break;
        case WHY2025_KEY_NUM_3:
            send_scancode_event(BSP_INPUT_SCANCODE_3, pressed);
            handle_keyboard_text_entry('3', '#', "3", "#", "³", "̄", active_modifiers);
            break;
        case WHY2025_KEY_NUM_2:
            send_scancode_event(BSP_INPUT_SCANCODE_2, pressed);
            handle_keyboard_text_entry('2', '@', "2", "@", "²", "̋", active_modifiers);
            break;
        case WHY2025_KEY_NUM_1:
            send_scancode_event(BSP_INPUT_SCANCODE_1, pressed);
            handle_keyboard_text_entry('1', '!', "1", "!", "¡", "¹", active_modifiers);
            break;
        case WHY2025_KEY_ENTER:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_RETURN, pressed, active_modifiers);
            break;
        case WHY2025_KEY_EQUAL:
            send_scancode_event(BSP_INPUT_SCANCODE_EQUAL, pressed);
            handle_keyboard_text_entry('=', '+', "=", "+", "", "", active_modifiers);
            break;
        case WHY2025_KEY_APOSTROPHE:
            send_scancode_event(BSP_INPUT_SCANCODE_APOSTROPHE, pressed);
            handle_keyboard_text_entry('\'', '"', "'", "\"", "́", "̈", active_modifiers);
            break;
        case WHY2025_KEY_SEMICOLON:
            send_scancode_event(BSP_INPUT_SCANCODE_SEMICOLON, pressed);
            handle_keyboard_text_entry(';', ':', ";", ":", "̨", "̈", active_modifiers);
            break;
        case WHY2025_KEY_SLASH:
            send_scancode_event(BSP_INPUT_SCANCODE_SLASH, pressed);
            handle_keyboard_text_entry('/', '?', "/", "?", "¿", "¿", active_modifiers);
            break;
        case WHY2025_KEY_NUM_0:
            send_scancode_event(BSP_INPUT_SCANCODE_0, pressed);
            handle_keyboard_text_entry('0', ')', "0", ")", "’", "̊", active_modifiers);
            break;
        case WHY2025_KEY_RIGHT_SHIFT:
            if (pressed) {
                active_modifiers |= BSP_INPUT_MODIFIER_SHIFT_R;
            } else {
                active_modifiers &= ~(BSP_INPUT_MODIFIER_SHIFT_R);
            }
            break;
        case WHY2025_KEY_UP:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_UP, pressed, active_modifiers);
            break;
        case WHY2025_KEY_BACKSPACE:
            send_navigation_event(BSP_INPUT_NAVIGATION_KEY_BACKSPACE, pressed, active_modifiers);
            break;
        default:
            ESP_LOGW(TAG, "Unmapped key pressed: %u", code);
    }
    uint32_t extra = why2025_extra_scancode(key);
    if (extra != 0) {
        send_scancode_event((bsp_input_scancode_t)extra, pressed);
    }
}

static SemaphoreHandle_t key_lock;

void why2025_input_key(uint8_t code, bool pressed) {
    if (key_lock) xSemaphoreTake(key_lock, portMAX_DELAY);
    handle_key(code, pressed);
    if (key_lock) xSemaphoreGive(key_lock);
}

// A key that the badge does not have (F7, Home, ...): its scancode, and a navigation event if there is one.
void why2025_input_extra_key(uint32_t scancode, int navigation_key, bool pressed) {
    if (key_lock) xSemaphoreTake(key_lock, portMAX_DELAY);
    send_scancode_event((bsp_input_scancode_t)scancode, pressed);
    if (navigation_key) send_navigation_event((bsp_input_navigation_key_t)navigation_key, pressed, active_modifiers);
    if (key_lock) xSemaphoreGive(key_lock);
}

// Text that the badge's keys do not make (the keypad's * and +): typed on press.
void why2025_input_text(char ascii) {
    char utf8[2] = {ascii, 0};
    if (key_lock) xSemaphoreTake(key_lock, portMAX_DELAY);
    send_keyboard_event(ascii, utf8, active_modifiers);
    if (key_lock) xSemaphoreGive(key_lock);
}

static void tca8418_key_callback(tca8418_handle_t* handle) {
    // Drain the key event FIFO (up to 10 entries deep)
    for (int i = 0; i < 10; i++) {
        bool    pressed = false;
        uint8_t code    = 0;
        if (tca8418_get_key_event_a(handle, &pressed, &code) != ESP_OK || code == 0) {
            break;
        }
        ESP_LOGI(TAG, "key event %d (%s)", code, pressed ? "down" : "up");
        why2025_input_key(code, pressed);
    }
}

// The TCA8418 interrupt line is not connected to the P4 on the WHY2025 badge
// (BadgeVMS also polls), so poll the interrupt status register instead.
static esp_err_t why_keyboard_configure(void);

static void tca8418_poll_task(void* arg) {
    tca8418_handle_t* handle = (tca8418_handle_t*)arg;
    uint32_t          iter   = 0;
    while (true) {
        // The TCA8418 loses its configuration when the ESP32-C6 is reset (ESP-Hosted
        // resets it while the launcher starts the radio). Re-apply it when that happens.
        if ((iter++ % 25) == 0) {
            bool ai, ge, om, ic, cad_ien, ovf_ien, lck_ien, gpi_ien, ke_ien = true;
            if (tca8418_get_cfg(handle, &ai, &ge, &om, &ic, &cad_ien, &ovf_ien, &lck_ien, &ke_ien) == ESP_OK &&
                !ke_ien) {
                ESP_LOGW(TAG, "Keyboard controller lost its configuration, reconfiguring");
                why_keyboard_configure();
            }
        }
        bool cad_int = false, ovr_flow_int = false, k_lck_int = false, gpi_int = false, k_int = false;
        if (tca8418_get_int_stat(handle, &cad_int, &ovr_flow_int, &k_lck_int, &gpi_int, &k_int) == ESP_OK &&
            (cad_int || ovr_flow_int || k_lck_int || gpi_int || k_int)) {
            if (cad_int && handle->interrupt_callback_cad) handle->interrupt_callback_cad(handle);
            if (ovr_flow_int && handle->interrupt_callback_overflow) handle->interrupt_callback_overflow(handle);
            if (k_lck_int && handle->interrupt_callback_lock) handle->interrupt_callback_lock(handle);
            if (gpi_int && handle->interrupt_callback_gpi) handle->interrupt_callback_gpi(handle);
            if (k_int && handle->interrupt_callback_key) handle->interrupt_callback_key(handle);
            tca8418_set_int_stat(handle, cad_int, ovr_flow_int, k_lck_int, gpi_int, k_int);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static esp_err_t why_keyboard_configure(void) {
    // Use all row and column pins as keypad (key scan) pins
    ESP_RETURN_ON_ERROR(tca8418_set_kp_gpio1(&tca8418_handle, true, true, true, true, true, true, true, true), TAG,
                        "Failed to configure keypad rows");
    ESP_RETURN_ON_ERROR(tca8418_set_kp_gpio2(&tca8418_handle, true, true, true, true, true, true, true, true), TAG,
                        "Failed to configure keypad columns 0-7");
    ESP_RETURN_ON_ERROR(tca8418_set_kp_gpio3(&tca8418_handle, true, true), TAG,
                        "Failed to configure keypad columns 8-9");

    ESP_RETURN_ON_ERROR(tca8418_set_cad_callback(&tca8418_handle, tca8418_cad_callback), TAG,
                        "Failed to set CAD callback");
    ESP_RETURN_ON_ERROR(tca8418_set_lock_callback(&tca8418_handle, tca8418_lock_callback), TAG,
                        "Failed to set lock callback");
    ESP_RETURN_ON_ERROR(tca8418_set_gpi_callback(&tca8418_handle, tca8418_gpi_callback), TAG,
                        "Failed to set GPI callback");
    ESP_RETURN_ON_ERROR(tca8418_set_overflow_callback(&tca8418_handle, tca8418_overflow_callback), TAG,
                        "Failed to set overflow callback");
    ESP_RETURN_ON_ERROR(tca8418_set_key_callback(&tca8418_handle, tca8418_key_callback), TAG,
                        "Failed to set key callback");

    // Enable all interrupt sources (overflow, keypad lock, GPI, key events)
    ESP_RETURN_ON_ERROR(tca8418_set_cfg(&tca8418_handle, false, false, false, false, true, true, true, true), TAG,
                        "Failed to configure TCA8418 interrupts");
    return ESP_OK;
}

esp_err_t why_keyboard_reset_and_init() {
    esp_err_t res = tca8418_initialize(&tca8418_handle, i2c_handle, BSP_KBD_RST, GPIO_NUM_NC);
    if (res != ESP_OK) {
        return res;
    }
    ESP_RETURN_ON_ERROR(why_keyboard_configure(), TAG, "Failed to configure keyboard");
    // on core 0: apps may run their heaviest work (a video decoder) on core 1
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(tca8418_poll_task, "tca8418_poll", 4096, &tca8418_handle, 5, NULL, 0) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "Failed to start keyboard poll task");
    return ESP_OK;
}

esp_err_t bsp_input_initialize(void) {
    if (event_queue == NULL) {
        event_queue = xQueueCreate(32, sizeof(bsp_input_event_t));
        ESP_RETURN_ON_FALSE(event_queue, ESP_ERR_NO_MEM, TAG, "Failed to create input event queue");
    }
    if (key_lock == NULL) {
        key_lock = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(key_lock, ESP_ERR_NO_MEM, TAG, "Failed to create key lock");
    }

    bsp_i2c_primary_bus_get_handle(&i2c_handle);
    ESP_RETURN_ON_ERROR(why_keyboard_reset_and_init(), TAG, "keyboard");
    // A USB keyboard on the bottom USB-C port types like the badge's own keys. Not fatal without it.
    esp_err_t res = why2025_usb_keyboard_start();
    if (res != ESP_OK) ESP_LOGW(TAG, "USB keyboard: %s", esp_err_to_name(res));
    return ESP_OK;
}

esp_err_t bsp_input_get_queue(QueueHandle_t* out_queue) {
    if (out_queue == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (event_queue == NULL) {
        return ESP_FAIL;
    }
    *out_queue = event_queue;
    return ESP_OK;
}

bool bsp_input_needs_on_screen_keyboard(void) {
    return false;
}

esp_err_t bsp_input_get_backlight_brightness(uint8_t* out_percentage) {
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t bsp_input_set_backlight_brightness(uint8_t percentage) {
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t bsp_input_read_navigation_key(bsp_input_navigation_key_t key, bool* out_state) {
    if (out_state == NULL || (unsigned)key >= sizeof(nav_state)) return ESP_ERR_INVALID_ARG;
    *out_state = nav_state[key];
    return ESP_OK;
}

esp_err_t bsp_input_read_scancode(bsp_input_scancode_t key, bool* out_state) {
    int index = scancode_index(key);
    if (out_state == NULL || index < 0) return ESP_ERR_INVALID_ARG;
    *out_state = scancode_state[index];
    return ESP_OK;
}

// Inject an input event, as upstream's common/badge_bsp_input_inject.c (BSP 2.1): the input hooks see it first,
// like the badge's own events, and it is queued if no hook consumes it.
esp_err_t bsp_input_inject_event(bsp_input_event_t* event) {
    if (event == NULL) return ESP_ERR_INVALID_ARG;
    if (xPortInIsrContext()) return ESP_ERR_INVALID_STATE;  // the hooks take a mutex
    if (event_queue == NULL) return ESP_ERR_INVALID_STATE;
    bsp_input_event_t copy = *event;  // hooks may change the event
    if (bsp_input_hooks_process(&copy)) return ESP_OK;
    return xQueueSend(event_queue, &copy, pdMS_TO_TICKS(10)) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t bsp_input_read_action(bsp_input_action_type_t action, bool* out_state) {
    if (action == BSP_INPUT_ACTION_TYPE_SD_CARD && out_state != NULL) {
        // No card-detect switch on the WHY2025 badge: report "inserted" so the launcher
        // tries to mount the card (mounting never formats; a missing card just fails).
        *out_state = true;
        return ESP_OK;
    }
    if (action == BSP_INPUT_ACTION_TYPE_AUDIO_JACK && out_state != NULL) {
        // No headphone jack: never inserted, so the speaker is the output.
        *out_state = false;
        return ESP_OK;
    }
    return ESP_ERR_NOT_SUPPORTED;
}
