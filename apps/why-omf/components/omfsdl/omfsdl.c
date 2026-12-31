#include "sdkconfig.h"
// The part of SDL2 that OpenOMF uses, on the WHY2025 badge. See include/SDL.h.
// Display and keyboard code after the MMBasic port's SDL shim (apps/why-mmbasic/components/sdlshim).
//
// SPDX-License-Identifier: MIT
#include "SDL.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "bsp/audio.h"
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "driver/i2s_common.h"
#include "driver/ppa.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "omfsdl";

// ---------------------------------------------------------------- init, errors, time, memory

const char *SDL_GetError(void) { return ""; }
int         SDL_Init(Uint32 flags) { return 0; }
int         SDL_InitSubSystem(Uint32 flags) { return 0; }
void        SDL_QuitSubSystem(Uint32 flags) {}
Uint32      SDL_WasInit(Uint32 flags) { return flags; }
void        SDL_Quit(void) {}

void SDL_GetVersion(SDL_version *ver) { SDL_VERSION(ver); }

const char *SDL_GetPlatform(void) { return "WHY2025 badge"; }

void SDL_Delay(Uint32 ms) {
    TickType_t t = pdMS_TO_TICKS(ms);
    vTaskDelay(t ? t : 1);
}

Uint32 SDL_GetTicks(void) { return (Uint32)(esp_timer_get_time() / 1000); }
Uint64 SDL_GetTicks64(void) { return (Uint64)(esp_timer_get_time() / 1000); }

void *SDL_malloc(size_t size) { return malloc(size); }
void  SDL_free(void *mem) { free(mem); }

// OpenOMF finds its files through OPENOMF_RESOURCE_PATH and friends (set by main.c).
char *SDL_GetBasePath(void) { return NULL; }
char *SDL_GetPrefPath(const char *org, const char *app) { return NULL; }

int      SDL_ShowCursor(int toggle) { return 0; }
char    *SDL_GetClipboardText(void) { return strdup(""); }
SDL_bool SDL_HasClipboardText(void) { return SDL_FALSE; }

int SDL_ShowSimpleMessageBox(Uint32 flags, const char *title, const char *message, SDL_Window *window) {
    ESP_LOGE(TAG, "%s: %s", title, message);
    return 0;
}

// ---------------------------------------------------------------- mutexes

struct SDL_mutex {
    SemaphoreHandle_t sem;
};

SDL_mutex *SDL_CreateMutex(void) {
    SDL_mutex *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->sem = xSemaphoreCreateRecursiveMutex();
    if (!m->sem) {
        free(m);
        return NULL;
    }
    return m;
}

void SDL_DestroyMutex(SDL_mutex *m) {
    if (!m) return;
    vSemaphoreDelete(m->sem);
    free(m);
}

int SDL_LockMutex(SDL_mutex *m) { return m && xSemaphoreTakeRecursive(m->sem, portMAX_DELAY) == pdTRUE ? 0 : -1; }
int SDL_UnlockMutex(SDL_mutex *m) { return m && xSemaphoreGiveRecursive(m->sem) == pdTRUE ? 0 : -1; }

// ---------------------------------------------------------------- files

SDL_RWops *SDL_RWFromFile(const char *file, const char *mode) {
    FILE *f = fopen(file, mode);
    if (!f) return NULL;
    SDL_RWops *rw = calloc(1, sizeof(*rw));
    if (!rw) {
        fclose(f);
        return NULL;
    }
    rw->f = f;
    return rw;
}

size_t SDL_RWwrite(SDL_RWops *ctx, const void *ptr, size_t size, size_t num) {
    return ctx ? fwrite(ptr, size, num, ctx->f) : 0;
}

int SDL_RWclose(SDL_RWops *ctx) {
    if (!ctx) return -1;
    int r = fclose(ctx->f);
    free(ctx);
    return r;
}

// ---------------------------------------------------------------- joysticks: none yet

int                 SDL_NumJoysticks(void) { return 0; }
SDL_Joystick       *SDL_JoystickOpen(int index) { return NULL; }
void                SDL_JoystickClose(SDL_Joystick *j) {}
SDL_bool            SDL_JoystickGetAttached(SDL_Joystick *j) { return SDL_FALSE; }
SDL_JoystickID      SDL_JoystickInstanceID(SDL_Joystick *j) { return -1; }
const char         *SDL_JoystickNameForIndex(int index) { return NULL; }
SDL_JoystickGUID    SDL_JoystickGetGUID(SDL_Joystick *j) { return (SDL_JoystickGUID){{0}}; }
void                SDL_JoystickGetGUIDString(SDL_JoystickGUID guid, char *out, int len) { if (len > 0) out[0] = 0; }
int                 SDL_JoystickNumAxes(SDL_Joystick *j) { return 0; }
int                 SDL_JoystickNumBalls(SDL_Joystick *j) { return 0; }
int                 SDL_JoystickNumButtons(SDL_Joystick *j) { return 0; }
int                 SDL_JoystickNumHats(SDL_Joystick *j) { return 0; }
SDL_bool            SDL_IsGameController(int index) { return SDL_FALSE; }
SDL_GameController *SDL_GameControllerOpen(int index) { return NULL; }
void                SDL_GameControllerClose(SDL_GameController *c) {}
SDL_bool            SDL_GameControllerGetAttached(SDL_GameController *c) { return SDL_FALSE; }
SDL_Joystick       *SDL_GameControllerGetJoystick(SDL_GameController *c) { return NULL; }
const char         *SDL_GameControllerNameForIndex(int index) { return NULL; }
Uint8               SDL_GameControllerGetButton(SDL_GameController *c, SDL_GameControllerButton b) { return 0; }
Sint16              SDL_GameControllerGetAxis(SDL_GameController *c, SDL_GameControllerAxis a) { return 0; }
int                 SDL_GameControllerAddMappingsFromFile(const char *file) { return 0; }
int                 SDL_GameControllerNumMappings(void) { return 0; }
SDL_Haptic         *SDL_HapticOpenFromJoystick(SDL_Joystick *j) { return NULL; }
void                SDL_HapticClose(SDL_Haptic *h) {}
int                 SDL_HapticRumbleSupported(SDL_Haptic *h) { return 0; }
int                 SDL_HapticRumbleInit(SDL_Haptic *h) { return -1; }
int                 SDL_HapticRumblePlay(SDL_Haptic *h, float strength, Uint32 length) { return -1; }

// ---------------------------------------------------------------- display

static size_t                   panel_w, panel_h;
static uint16_t                *fb[2];
static int                      fb_back;         // the buffer not on the panel
static int                      fb_geometry[2];  // the geometry each buffer's black border was made for
static int                      geometry = 1;    // bumped when the picture's place on the panel changes
static ppa_client_handle_t      ppa_srm, ppa_fill;
static ppa_srm_rotation_angle_t rotation = PPA_SRM_ROTATION_ANGLE_0;
static TaskHandle_t             present_task;
// Three 320x200 pictures: the one the PPA scales (shown), the newest finished one (pending, -1: none) and the
// one the game draws in. No copies.
#define PIC_W 320
#define PIC_H 200
static uint16_t         *pics[3];
static int               pic_shown = -1, pic_pending = -1, pic_writing = -1;
static SemaphoreHandle_t pic_lock;

int SDL_GetNumVideoDisplays(void) { return 1; }
const char *SDL_GetDisplayName(int display) { return display == 0 ? "badge" : NULL; }
int SDL_GetNumDisplayModes(int display) { return display == 0 ? 1 : 0; }

int SDL_GetDisplayMode(int display, int index, SDL_DisplayMode *mode) {
    if (display != 0 || index != 0) return -1;
    memset(mode, 0, sizeof(*mode));
    mode->w            = (int)panel_w;
    mode->h            = (int)panel_h;
    mode->refresh_rate = 60;
    return 0;
}

static void update_rotation(void) {
    ppa_srm_rotation_angle_t r;
    switch (bsp_display_get_rotation()) {
        case BSP_DISPLAY_ROTATION_90: r = PPA_SRM_ROTATION_ANGLE_90; break;
        case BSP_DISPLAY_ROTATION_180: r = PPA_SRM_ROTATION_ANGLE_180; break;
        case BSP_DISPLAY_ROTATION_270: r = PPA_SRM_ROTATION_ANGLE_270; break;
        default: r = PPA_SRM_ROTATION_ANGLE_0; break;
    }
    if (r != rotation) {
        rotation = r;
        geometry++;
    }
}

static void present_one(const uint16_t *px, int w, int h) {
    update_rotation();
    uint16_t *dst = fb[fb_back];
    if (fb_geometry[fb_back] != geometry) {  // a new place on the panel: black everywhere first
        ppa_fill_oper_config_t f = {
            .out          = {.buffer = dst, .buffer_size = panel_w * panel_h * 2, .pic_w = panel_w, .pic_h = panel_h,
                             .fill_cm = PPA_FILL_COLOR_MODE_RGB565},
            .fill_block_w = panel_w,
            .fill_block_h = panel_h,
            .mode         = PPA_TRANS_MODE_BLOCKING,
        };
        if (ppa_do_fill(ppa_fill, &f) != ESP_OK) memset(dst, 0, panel_w * panel_h * 2);
        fb_geometry[fb_back] = geometry;
    }
    bool sideways = rotation == PPA_SRM_ROTATION_ANGLE_90 || rotation == PPA_SRM_ROTATION_ANGLE_270;
    int  room_w = sideways ? panel_h : panel_w, room_h = sideways ? panel_w : panel_h;
    // As large as fits, keeping the 4:3 shape the game was drawn for (320x200 pixels on a 4:3 monitor), in
    // the PPA's steps of 1/16.
    float sx = floorf((float)room_w / w * 16.0f) / 16.0f;
    float sy = floorf(sx * 1.2f * 16.0f) / 16.0f;
    if (h * sy > room_h) {
        sy = floorf((float)room_h / h * 16.0f) / 16.0f;
        sx = floorf(sy / 1.2f * 16.0f) / 16.0f;
    }
    int ow = (int)(w * sx), oh = (int)(h * sy);
    int pw = sideways ? oh : ow, ph = sideways ? ow : oh;
    ppa_srm_oper_config_t op = {
        .in             = {.buffer = px, .pic_w = w, .pic_h = h, .block_w = w, .block_h = h,
                           .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .out            = {.buffer = dst, .buffer_size = panel_w * panel_h * 2, .pic_w = panel_w, .pic_h = panel_h,
                           .block_offset_x = (panel_w - pw) / 2, .block_offset_y = (panel_h - ph) / 2,
                           .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = rotation,
        .scale_x        = sx,
        .scale_y        = sy,
        .mode           = PPA_TRANS_MODE_BLOCKING,
    };
    if (ppa_do_scale_rotate_mirror(ppa_srm, &op) != ESP_OK) {
        ESP_LOGW(TAG, "PPA failed");
        return;
    }
    bsp_display_blit(0, 0, panel_w, panel_h, dst);
    bsp_display_wait(100);
    fb_back ^= 1;
}

static void present_main(void *arg) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(pic_lock, portMAX_DELAY);
        int next = pic_pending;
        if (next >= 0) {
            pic_shown   = next;
            pic_pending = -1;
        }
        xSemaphoreGive(pic_lock);
        if (next >= 0) present_one(pics[next], PIC_W, PIC_H);
    }
}

uint16_t *omfsdl_frame_begin(void) {
    if (!present_task) return NULL;
    xSemaphoreTake(pic_lock, portMAX_DELAY);
    int i = 0;
    while (i == pic_shown || i == pic_pending) i++;
    pic_writing = i;
    xSemaphoreGive(pic_lock);
    return pics[i];
}

void omfsdl_frame_end(void) {
    xSemaphoreTake(pic_lock, portMAX_DELAY);
    pic_pending = pic_writing;  // a picture not shown yet is dropped: the newest wins
    pic_writing = -1;
    xSemaphoreGive(pic_lock);
    xTaskNotifyGive(present_task);
}

void omfsdl_present_rgb565(const uint16_t *pixels, int w, int h) {
    if (w != PIC_W || h != PIC_H) return;
    uint16_t *dst = omfsdl_frame_begin();
    if (!dst) return;
    memcpy(dst, pixels, PIC_W * PIC_H * 2);
    omfsdl_frame_end();
}

static bool display_init(void) {
    bsp_configuration_t cfg = {.display = {.requested_color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB, .num_fbs = 2}};
    if (bsp_device_initialize(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "BSP init failed");
        return false;
    }
    bsp_display_color_format_t fmt;
    bsp_display_get_parameters(&panel_w, &panel_h, &fmt, NULL);
    esp_lcd_panel_handle_t panel;
    if (bsp_display_get_panel(&panel) != ESP_OK ||
        esp_lcd_dpi_panel_get_frame_buffer(panel, 2, (void **)&fb[0], (void **)&fb[1]) != ESP_OK) {
        ESP_LOGE(TAG, "no framebuffers");
        return false;
    }
    fb_back = 1;  // the panel shows fb[0] first
    ppa_client_config_t pc = {.oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1};
    ppa_client_config_t fc = {.oper_type = PPA_OPERATION_FILL, .max_pending_trans_num = 1};
    if (ppa_register_client(&pc, &ppa_srm) != ESP_OK || ppa_register_client(&fc, &ppa_fill) != ESP_OK) {
        ESP_LOGE(TAG, "no PPA");
        return false;
    }
    for (int i = 0; i < 3; i++) {
        pics[i] = heap_caps_aligned_calloc(64, 1, (PIC_W * PIC_H * 2 + 63) & ~63, MALLOC_CAP_SPIRAM);
        if (!pics[i]) return false;
    }
    pic_lock = xSemaphoreCreateMutex();
    if (!pic_lock ||
        xTaskCreatePinnedToCore(present_main, "present", 4096, NULL, 6, &present_task, 1) != pdPASS) {
        return false;
    }
    update_rotation();
    ESP_LOGI(TAG, "panel %ux%u, rotation %d", (unsigned)panel_w, (unsigned)panel_h, (int)rotation);
    return true;
}

// ---------------------------------------------------------------- keyboard and events

static QueueHandle_t input_queue;
static SDL_Keymod    mods;
static bool          fn_held;
static bool          quit_requested;
static Uint8         key_state[SDL_NUM_SCANCODES];
static bool          text_input;
#define PENDING_MAX 32
static SDL_Event pending[PENDING_MAX];
static int       pending_head, pending_count;

static void push_event(const SDL_Event *e) {
    if (pending_count == PENDING_MAX) return;
    pending[(pending_head + pending_count) % PENDING_MAX] = *e;
    pending_count++;
}

static SDL_Scancode scancode_to_sdl(uint32_t sc) {
    static const SDL_Scancode set1[0x59] = {
        [0x01] = SDL_SCANCODE_ESCAPE,      [0x02] = SDL_SCANCODE_1,           [0x03] = SDL_SCANCODE_2,
        [0x04] = SDL_SCANCODE_3,           [0x05] = SDL_SCANCODE_4,           [0x06] = SDL_SCANCODE_5,
        [0x07] = SDL_SCANCODE_6,           [0x08] = SDL_SCANCODE_7,           [0x09] = SDL_SCANCODE_8,
        [0x0A] = SDL_SCANCODE_9,           [0x0B] = SDL_SCANCODE_0,           [0x0C] = SDL_SCANCODE_MINUS,
        [0x0D] = SDL_SCANCODE_EQUALS,      [0x0E] = SDL_SCANCODE_BACKSPACE,   [0x0F] = SDL_SCANCODE_TAB,
        [0x10] = SDL_SCANCODE_Q,           [0x11] = SDL_SCANCODE_W,           [0x12] = SDL_SCANCODE_E,
        [0x13] = SDL_SCANCODE_R,           [0x14] = SDL_SCANCODE_T,           [0x15] = SDL_SCANCODE_Y,
        [0x16] = SDL_SCANCODE_U,           [0x17] = SDL_SCANCODE_I,           [0x18] = SDL_SCANCODE_O,
        [0x19] = SDL_SCANCODE_P,           [0x1A] = SDL_SCANCODE_LEFTBRACKET, [0x1B] = SDL_SCANCODE_RIGHTBRACKET,
        [0x1C] = SDL_SCANCODE_RETURN,      [0x1D] = SDL_SCANCODE_LCTRL,       [0x1E] = SDL_SCANCODE_A,
        [0x1F] = SDL_SCANCODE_S,           [0x20] = SDL_SCANCODE_D,           [0x21] = SDL_SCANCODE_F,
        [0x22] = SDL_SCANCODE_G,           [0x23] = SDL_SCANCODE_H,           [0x24] = SDL_SCANCODE_J,
        [0x25] = SDL_SCANCODE_K,           [0x26] = SDL_SCANCODE_L,           [0x27] = SDL_SCANCODE_SEMICOLON,
        [0x28] = SDL_SCANCODE_APOSTROPHE,  [0x29] = SDL_SCANCODE_GRAVE,       [0x2A] = SDL_SCANCODE_LSHIFT,
        [0x2B] = SDL_SCANCODE_BACKSLASH,   [0x2C] = SDL_SCANCODE_Z,           [0x2D] = SDL_SCANCODE_X,
        [0x2E] = SDL_SCANCODE_C,           [0x2F] = SDL_SCANCODE_V,           [0x30] = SDL_SCANCODE_B,
        [0x31] = SDL_SCANCODE_N,           [0x32] = SDL_SCANCODE_M,           [0x33] = SDL_SCANCODE_COMMA,
        [0x34] = SDL_SCANCODE_PERIOD,      [0x35] = SDL_SCANCODE_SLASH,       [0x36] = SDL_SCANCODE_RSHIFT,
        [0x37] = SDL_SCANCODE_KP_MULTIPLY, [0x38] = SDL_SCANCODE_LALT,        [0x39] = SDL_SCANCODE_SPACE,
        [0x3A] = SDL_SCANCODE_CAPSLOCK,    [0x3B] = SDL_SCANCODE_F1,          [0x3C] = SDL_SCANCODE_F2,
        [0x3D] = SDL_SCANCODE_F3,          [0x3E] = SDL_SCANCODE_F4,          [0x3F] = SDL_SCANCODE_F5,
        [0x40] = SDL_SCANCODE_F6,          [0x41] = SDL_SCANCODE_F7,          [0x42] = SDL_SCANCODE_F8,
        [0x43] = SDL_SCANCODE_F9,          [0x44] = SDL_SCANCODE_F10,         [0x45] = SDL_SCANCODE_NUMLOCKCLEAR,
        [0x46] = SDL_SCANCODE_SCROLLLOCK,  [0x47] = SDL_SCANCODE_KP_7,        [0x48] = SDL_SCANCODE_KP_8,
        [0x49] = SDL_SCANCODE_KP_9,        [0x4A] = SDL_SCANCODE_KP_MINUS,    [0x4B] = SDL_SCANCODE_KP_4,
        [0x4C] = SDL_SCANCODE_KP_5,        [0x4D] = SDL_SCANCODE_KP_6,        [0x4E] = SDL_SCANCODE_KP_PLUS,
        [0x4F] = SDL_SCANCODE_KP_1,        [0x50] = SDL_SCANCODE_KP_2,        [0x51] = SDL_SCANCODE_KP_3,
        [0x52] = SDL_SCANCODE_KP_0,        [0x53] = SDL_SCANCODE_KP_PERIOD,   [0x57] = SDL_SCANCODE_F11,
        [0x58] = SDL_SCANCODE_F12,
    };
    if (sc < 0x59) return set1[sc];
    switch (sc) {
        case 0xe01c: return SDL_SCANCODE_KP_ENTER;
        case 0xe01d: return SDL_SCANCODE_RCTRL;
        case 0xe035: return SDL_SCANCODE_KP_DIVIDE;
        case 0xe038: return SDL_SCANCODE_RALT;
        case 0xe047: return SDL_SCANCODE_HOME;
        case 0xe048: return SDL_SCANCODE_UP;
        case 0xe049: return SDL_SCANCODE_PAGEUP;
        case 0xe04b: return SDL_SCANCODE_LEFT;
        case 0xe04d: return SDL_SCANCODE_RIGHT;
        case 0xe04f: return SDL_SCANCODE_END;
        case 0xe050: return SDL_SCANCODE_DOWN;
        case 0xe051: return SDL_SCANCODE_PAGEDOWN;
        case 0xe052: return SDL_SCANCODE_INSERT;
        case 0xe053: return SDL_SCANCODE_DELETE;
        case 0xe05b: return SDL_SCANCODE_LGUI;
        case 0xe05c: return SDL_SCANCODE_RGUI;
        case 0xe05d: return SDL_SCANCODE_APPLICATION;
        default: return SDL_SCANCODE_UNKNOWN;
    }
}

// The keycode SDL gives a scancode on a US layout.
static SDL_Keycode scancode_to_keycode(SDL_Scancode s) {
    if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z) return 'a' + (s - SDL_SCANCODE_A);
    if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_9) return '1' + (s - SDL_SCANCODE_1);
    switch (s) {
        case SDL_SCANCODE_0: return '0';
        case SDL_SCANCODE_RETURN: return SDLK_RETURN;
        case SDL_SCANCODE_ESCAPE: return SDLK_ESCAPE;
        case SDL_SCANCODE_BACKSPACE: return SDLK_BACKSPACE;
        case SDL_SCANCODE_TAB: return SDLK_TAB;
        case SDL_SCANCODE_SPACE: return ' ';
        case SDL_SCANCODE_MINUS: return '-';
        case SDL_SCANCODE_EQUALS: return '=';
        case SDL_SCANCODE_LEFTBRACKET: return '[';
        case SDL_SCANCODE_RIGHTBRACKET: return ']';
        case SDL_SCANCODE_BACKSLASH: return '\\';
        case SDL_SCANCODE_SEMICOLON: return ';';
        case SDL_SCANCODE_APOSTROPHE: return '\'';
        case SDL_SCANCODE_GRAVE: return '`';
        case SDL_SCANCODE_COMMA: return ',';
        case SDL_SCANCODE_PERIOD: return '.';
        case SDL_SCANCODE_SLASH: return '/';
        case SDL_SCANCODE_DELETE: return SDLK_DELETE;
        default: return SDL_SCANCODE_TO_KEYCODE(s);
    }
}

static Uint16 modifier_of(SDL_Scancode s) {
    switch (s) {
        case SDL_SCANCODE_LSHIFT: return KMOD_LSHIFT;
        case SDL_SCANCODE_RSHIFT: return KMOD_RSHIFT;
        case SDL_SCANCODE_LCTRL: return KMOD_LCTRL;
        case SDL_SCANCODE_RCTRL: return KMOD_RCTRL;
        case SDL_SCANCODE_LALT: return KMOD_LALT;
        case SDL_SCANCODE_RALT: return KMOD_RALT;
        case SDL_SCANCODE_LGUI: return KMOD_LGUI;
        case SDL_SCANCODE_RGUI: return KMOD_RGUI;
        default: return 0;
    }
}

static void translate(const bsp_input_event_t *ev) {
    SDL_Event e = {0};
    switch (ev->type) {
        case INPUT_EVENT_TYPE_SCANCODE: {
            uint32_t raw     = ev->args_scancode.scancode;
            bool     release = raw & BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
            uint32_t code    = raw & ~(uint32_t)BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
            if (code == BSP_INPUT_SCANCODE_FN) {
                fn_held = !release;
                return;
            }
            if (code == BSP_INPUT_SCANCODE_ESC && fn_held && !release) {
                quit_requested = true;  // Fn + Esc: back to the launcher
                return;
            }
            SDL_Scancode s = scancode_to_sdl(code);
            if (s == SDL_SCANCODE_UNKNOWN) return;
            Uint16 m = modifier_of(s);
            if (m) mods = release ? (mods & ~m) : (mods | m);
            bool repeat = !release && key_state[s];
            key_state[s] = !release;
            e.key.type            = release ? SDL_KEYUP : SDL_KEYDOWN;
            e.key.timestamp       = SDL_GetTicks();
            e.key.state           = release ? SDL_RELEASED : SDL_PRESSED;
            e.key.repeat          = repeat;
            e.key.keysym.scancode = s;
            e.key.keysym.sym      = scancode_to_keycode(s);
            e.key.keysym.mod      = mods;
            push_event(&e);
            return;
        }
        case INPUT_EVENT_TYPE_KEYBOARD: {
            if (!text_input) return;
            if (ev->args_keyboard.modifiers & (BSP_INPUT_MODIFIER_CTRL | BSP_INPUT_MODIFIER_ALT)) return;
            const char *u = ev->args_keyboard.utf8;
            if (!u[0] && ev->args_keyboard.ascii) {
                e.text.text[0] = ev->args_keyboard.ascii;
            } else {
                snprintf(e.text.text, sizeof(e.text.text), "%s", u);
            }
            if ((unsigned char)e.text.text[0] < ' ' || e.text.text[0] == 0x7f) return;
            e.text.type = SDL_TEXTINPUT;
            push_event(&e);
            return;
        }
        default: return;
    }
}

// Testing: a key press or release as if typed on the badge.
void omfsdl_inject_key(SDL_Scancode s, bool down) {
    SDL_Event e = {0};
    Uint16    m = modifier_of(s);
    if (m) mods = down ? (mods | m) : (mods & ~m);
    bool repeat = down && key_state[s];
    key_state[s] = down;
    e.key.type            = down ? SDL_KEYDOWN : SDL_KEYUP;
    e.key.timestamp       = SDL_GetTicks();
    e.key.state           = down ? SDL_PRESSED : SDL_RELEASED;
    e.key.repeat          = repeat;
    e.key.keysym.scancode = s;
    e.key.keysym.sym      = scancode_to_keycode(s);
    e.key.keysym.mod      = mods;
    push_event(&e);
}

static void pump(void) {
    if (!input_queue) return;
    bsp_input_event_t ev;
    while (pending_count < PENDING_MAX - 2 && xQueueReceive(input_queue, &ev, 0) == pdTRUE) translate(&ev);
}

int SDL_PollEvent(SDL_Event *event) {
    if (!pending_count) pump();
    if (quit_requested) {
        if (event) {
            memset(event, 0, sizeof(*event));
            event->type = SDL_QUIT;
        }
        return 1;
    }
    if (!pending_count) return 0;
    if (event) *event = pending[pending_head];
    pending_head = (pending_head + 1) % PENDING_MAX;
    pending_count--;
    return 1;
}

const Uint8 *SDL_GetKeyboardState(int *numkeys) {
    pump();
    if (numkeys) *numkeys = SDL_NUM_SCANCODES;
    return key_state;
}

SDL_Keymod SDL_GetModState(void) { return mods; }
void       SDL_StartTextInput(void) { text_input = true; }
void       SDL_StopTextInput(void) { text_input = false; }
SDL_bool   SDL_IsTextInputActive(void) { return text_input ? SDL_TRUE : SDL_FALSE; }
bool       omfsdl_quit_requested(void) { return quit_requested; }

// SDL's names (SDL_keyboard.c) for the keys a PC keyboard has: OpenOMF stores its key bindings by name.
static const struct {
    SDL_Scancode code;
    const char  *name;
} key_names[] = {
    {SDL_SCANCODE_RETURN, "Return"},      {SDL_SCANCODE_ESCAPE, "Escape"},
    {SDL_SCANCODE_BACKSPACE, "Backspace"}, {SDL_SCANCODE_TAB, "Tab"},
    {SDL_SCANCODE_SPACE, "Space"},        {SDL_SCANCODE_MINUS, "-"},
    {SDL_SCANCODE_EQUALS, "="},           {SDL_SCANCODE_LEFTBRACKET, "["},
    {SDL_SCANCODE_RIGHTBRACKET, "]"},     {SDL_SCANCODE_BACKSLASH, "\\"},
    {SDL_SCANCODE_SEMICOLON, ";"},        {SDL_SCANCODE_APOSTROPHE, "'"},
    {SDL_SCANCODE_GRAVE, "`"},            {SDL_SCANCODE_COMMA, ","},
    {SDL_SCANCODE_PERIOD, "."},           {SDL_SCANCODE_SLASH, "/"},
    {SDL_SCANCODE_CAPSLOCK, "CapsLock"},  {SDL_SCANCODE_INSERT, "Insert"},
    {SDL_SCANCODE_HOME, "Home"},          {SDL_SCANCODE_PAGEUP, "PageUp"},
    {SDL_SCANCODE_DELETE, "Delete"},      {SDL_SCANCODE_END, "End"},
    {SDL_SCANCODE_PAGEDOWN, "PageDown"},  {SDL_SCANCODE_RIGHT, "Right"},
    {SDL_SCANCODE_LEFT, "Left"},          {SDL_SCANCODE_DOWN, "Down"},
    {SDL_SCANCODE_UP, "Up"},              {SDL_SCANCODE_KP_DIVIDE, "Keypad /"},
    {SDL_SCANCODE_KP_MULTIPLY, "Keypad *"}, {SDL_SCANCODE_KP_MINUS, "Keypad -"},
    {SDL_SCANCODE_KP_PLUS, "Keypad +"},   {SDL_SCANCODE_KP_ENTER, "Keypad Enter"},
    {SDL_SCANCODE_KP_PERIOD, "Keypad ."}, {SDL_SCANCODE_LCTRL, "Left Ctrl"},
    {SDL_SCANCODE_LSHIFT, "Left Shift"},  {SDL_SCANCODE_LALT, "Left Alt"},
    {SDL_SCANCODE_LGUI, "Left GUI"},      {SDL_SCANCODE_RCTRL, "Right Ctrl"},
    {SDL_SCANCODE_RSHIFT, "Right Shift"}, {SDL_SCANCODE_RALT, "Right Alt"},
    {SDL_SCANCODE_RGUI, "Right GUI"},
};

const char *SDL_GetScancodeName(SDL_Scancode s) {
    static char one[2];
    static char fkey[4];
    static char keypad[9];
    if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z) {
        one[0] = 'A' + (s - SDL_SCANCODE_A);
        return one;
    }
    if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_0) {
        one[0] = s == SDL_SCANCODE_0 ? '0' : '1' + (s - SDL_SCANCODE_1);
        return one;
    }
    if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F12) {
        snprintf(fkey, sizeof(fkey), "F%d", 1 + (s - SDL_SCANCODE_F1));
        return fkey;
    }
    if (s >= SDL_SCANCODE_KP_1 && s <= SDL_SCANCODE_KP_0) {
        snprintf(keypad, sizeof(keypad), "Keypad %d", s == SDL_SCANCODE_KP_0 ? 0 : 1 + (s - SDL_SCANCODE_KP_1));
        return keypad;
    }
    for (size_t i = 0; i < sizeof(key_names) / sizeof(key_names[0]); i++) {
        if (key_names[i].code == s) return key_names[i].name;
    }
    return "";
}

SDL_Scancode SDL_GetScancodeFromName(const char *name) {
    if (!name || !name[0]) return SDL_SCANCODE_UNKNOWN;
    for (int s = 1; s < SDL_NUM_SCANCODES; s++) {
        const char *n = SDL_GetScancodeName((SDL_Scancode)s);
        if (n[0] && strcasecmp(n, name) == 0) return (SDL_Scancode)s;
    }
    return SDL_SCANCODE_UNKNOWN;
}

// ---------------------------------------------------------------- audio

static i2s_chan_handle_t      i2s;
static TaskHandle_t           audio_task;
static omfsdl_audio_render_fn audio_render;
static unsigned               audio_rate_set;
#define AUDIO_FRAMES 256

static void audio_main(void *arg) {
    static int16_t buf[AUDIO_FRAMES * 2];
    bool           warned = false;
    for (;;) {
        omfsdl_audio_render_fn render = audio_render;
        if (!render) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        render(buf, AUDIO_FRAMES);
        size_t written;
        if (i2s_channel_write(i2s, buf, sizeof(buf), &written, pdMS_TO_TICKS(200)) != ESP_OK && !warned) {
            warned = true;
            ESP_LOGW(TAG, "I2S write failed");
        }
    }
}

bool omfsdl_audio_start(unsigned rate, omfsdl_audio_render_fn render) {
    if (!i2s) return false;
    if (rate != audio_rate_set) {
        audio_render = NULL;
        vTaskDelay(pdMS_TO_TICKS(30));
        if (i2s_channel_disable(i2s) == ESP_OK) {  // the rate only changes while the channel is off
            bsp_audio_set_rate(rate);
            i2s_channel_enable(i2s);
        }
        audio_rate_set = rate;
    }
    audio_render = render;
    return true;
}

void omfsdl_audio_stop(void) { audio_render = NULL; }

static void audio_init(void) {
    if (bsp_audio_get_i2s_handle(&i2s) != ESP_OK) {
        ESP_LOGW(TAG, "no audio");
        i2s = NULL;
        return;
    }
#ifndef CONFIG_BSP_TARGET_TANMATSU  // the Tanmatsu has volume buttons: the BSP keeps their level (NVS)
    bsp_audio_set_volume(100);  // Fn + -/= set the badge's master volume
#endif
    bsp_audio_set_amplifier(true);
    xTaskCreatePinnedToCore(audio_main, "audio", 6144, NULL, 10, &audio_task, 1);
}

// ---------------------------------------------------------------- badge init

bool omfsdl_badge_init(void) {
    if (!display_init()) return false;
    if (bsp_input_get_queue(&input_queue) != ESP_OK) input_queue = NULL;
    audio_init();
    return true;
}
