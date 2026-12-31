// The part of SDL2 that MMB4L uses, on the WHY2025 badge. See SDL.h.
//
// SPDX-License-Identifier: MIT
#include "SDL.h"

#include "sdkconfig.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/audio.h"
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "driver/i2s_common.h"
#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "sdlshim";

// ---------------------------------------------------------------- init, errors, time

static char error_text[96] = "";

static void set_error(const char *msg) { snprintf(error_text, sizeof(error_text), "%s", msg); }

const char *SDL_GetError(void) { return error_text; }

int SDL_Init(Uint32 flags) { return 0; }

void SDL_Quit(void) {}

void SDL_Delay(Uint32 ms) {
    TickType_t t = pdMS_TO_TICKS(ms);
    vTaskDelay(t ? t : 1);
}

// MMB4L asks the time after every statement: the FreeRTOS tick count (1 kHz, a memory read) is
// far cheaper than esp_timer_get_time(), which reads the system timer's registers.
#if CONFIG_FREERTOS_HZ != 1000
#error SDL_GetTicks() wants CONFIG_FREERTOS_HZ=1000
#endif
Uint32 SDL_GetTicks(void) { return (Uint32)xTaskGetTickCount(); }

Uint64 SDL_GetTicks64(void) { return (Uint64)xTaskGetTickCount(); }

void SDL_free(void *mem) { free(mem); }

// ---------------------------------------------------------------- mutexes, threads

struct SDL_mutex {
    SemaphoreHandle_t sem;
};

SDL_mutex *SDL_CreateMutex(void) {
    SDL_mutex *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->sem = xSemaphoreCreateRecursiveMutex();
    if (!m->sem) {
        free(m);
        set_error("out of memory");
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

struct SDL_Thread {
    SDL_ThreadFunction fn;
    void              *data;
};

static void thread_entry(void *arg) {
    struct SDL_Thread *t = arg;
    t->fn(t->data);
    vTaskDelete(NULL);
}

SDL_Thread *SDL_CreateThread(SDL_ThreadFunction fn, const char *name, void *data) {
    struct SDL_Thread *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->fn   = fn;
    t->data = data;
    if (xTaskCreatePinnedToCore(thread_entry, name, 8192, t, 5, NULL, 1) != pdPASS) {
        free(t);
        set_error("cannot create task");
        return NULL;
    }
    return t;
}

// ---------------------------------------------------------------- display

struct SDL_Window {
    Uint32          id;
    Uint32          flags;
    int             w, h;             // on the panel
    const uint32_t *shown;            // the pixels last presented in this window (ARGB8888)
    int             shown_w, shown_h;
    SDL_Renderer   *shown_by;
};

struct SDL_Renderer {
    SDL_Window *window;
    Uint8       r, g, b;
};

struct SDL_Texture {
    int       w, h;
    uint32_t *pixels;  // ARGB8888, 64-byte aligned
    size_t    size;    // allocated, a multiple of 64
};

#define MAX_WINDOWS 8
static SDL_Window      *windows[MAX_WINDOWS];
static Uint32           next_window_id = 1;
static SDL_Window      *front;  // the window the panel shows

static uint16_t                *fb[2];
static int                      fb_back;            // index of the buffer not on the panel
static int                      fb_geometry[2];     // the geometry each buffer's black border was made for
static int                      geometry = 1;       // bumped when the picture's place on the panel changes
static size_t                   panel_w, panel_h;
static ppa_client_handle_t      ppa_srm, ppa_fill;
static ppa_srm_rotation_angle_t rotation = PPA_SRM_ROTATION_ANGLE_0;
static TaskHandle_t             present_task;
static SemaphoreHandle_t        present_lock;  // guards the request below
static struct {
    const uint32_t *px;
    int             w, h;          // of px
    int             out_w, out_h;  // on the panel
    SDL_Renderer   *by;
    bool            pending;
} request;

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

// The PPA scales in steps of 1/16.
static float quantise_scale(float s) {
    float q = floorf(s * 16.0f) / 16.0f;
    return q < 0.0625f ? 0.0625f : q;
}

static void present_one(const uint32_t *px, int tw, int th, int out_w, int out_h) {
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
    float sx = quantise_scale((float)out_w / tw);
    float sy = quantise_scale((float)out_h / th);
    int   ow = (int)(tw * sx), oh = (int)(th * sy);
    bool  sideways = rotation == PPA_SRM_ROTATION_ANGLE_90 || rotation == PPA_SRM_ROTATION_ANGLE_270;
    int   pw = sideways ? oh : ow, ph = sideways ? ow : oh;
    if (pw > (int)panel_w || ph > (int)panel_h) return;
    // The PPA driver writes the cache back for its input itself.
    ppa_srm_oper_config_t op = {
        .in             = {.buffer = px, .pic_w = tw, .pic_h = th, .block_w = tw,
                           .block_h = th, .srm_cm = PPA_SRM_COLOR_MODE_ARGB8888},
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
        for (;;) {
            xSemaphoreTake(present_lock, portMAX_DELAY);
            bool pending    = request.pending;
            request.pending = false;
            // Under the lock: the pixels are not freed meanwhile (see SDL_DestroyRenderer).
            if (pending) present_one(request.px, request.w, request.h, request.out_w, request.out_h);
            xSemaphoreGive(present_lock);
            if (!pending) break;
        }
    }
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
    // The panel shows fb[0] first: draw into fb[1].
    fb_back = 1;
    ppa_client_config_t pc = {.oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1};
    ppa_client_config_t fc = {.oper_type = PPA_OPERATION_FILL, .max_pending_trans_num = 1};
    if (ppa_register_client(&pc, &ppa_srm) != ESP_OK || ppa_register_client(&fc, &ppa_fill) != ESP_OK) {
        ESP_LOGE(TAG, "no PPA");
        return false;
    }
    present_lock = xSemaphoreCreateMutex();
    if (!present_lock ||
        xTaskCreatePinnedToCore(present_main, "present", 4096, NULL, 6, &present_task, 1) != pdPASS) {
        return false;
    }
    update_rotation();
    ESP_LOGI(TAG, "panel %ux%u, rotation %d", (unsigned)panel_w, (unsigned)panel_h, (int)rotation);
    return true;
}

int SDL_GetCurrentDisplayMode(int display, SDL_DisplayMode *mode) {
    // MMB4L keeps a window within 85% of the display, for window decorations. The badge has none:
    // report a display that much bigger, so a window may fill the panel.
    update_rotation();
    bool sideways = rotation == PPA_SRM_ROTATION_ANGLE_90 || rotation == PPA_SRM_ROTATION_ANGLE_270;
    int  w = sideways ? panel_h : panel_w, h = sideways ? panel_w : panel_h;
    *mode  = (SDL_DisplayMode){.format = SDL_PIXELFORMAT_ARGB8888, .w = (int)ceilf(w / 0.85f),
                               .h = (int)ceilf(h / 0.85f), .refresh_rate = 60};
    return 0;
}

SDL_Window *SDL_CreateWindow(const char *title, int x, int y, int w, int h, Uint32 flags) {
    int slot = -1;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (!windows[i]) {
            slot = i;
            break;
        }
    if (slot < 0) {
        set_error("too many windows");
        return NULL;
    }
    SDL_Window *win = calloc(1, sizeof(*win));
    if (!win) {
        set_error("out of memory");
        return NULL;
    }
    win->id       = next_window_id++;
    win->flags    = flags & (SDL_WINDOW_SHOWN | SDL_WINDOW_HIDDEN);
    win->w        = w;
    win->h        = h;
    windows[slot] = win;
    if (flags & SDL_WINDOW_SHOWN) SDL_RaiseWindow(win);
    return win;
}

void SDL_DestroyWindow(SDL_Window *w) {
    if (!w) return;
    xSemaphoreTake(present_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i] == w) windows[i] = NULL;
    if (front == w) {
        front = NULL;
        for (int i = MAX_WINDOWS - 1; i >= 0; i--)
            if (windows[i] && (windows[i]->flags & SDL_WINDOW_SHOWN)) {
                front = windows[i];
                break;
            }
        front ? (front->flags |= SDL_WINDOW_INPUT_FOCUS) : 0;
        geometry++;
        if (front && front->shown) {
            request = (typeof(request)){.px = front->shown, .w = front->shown_w, .h = front->shown_h,
                                        .out_w = front->w, .out_h = front->h, .by = front->shown_by, .pending = true};
            xTaskNotifyGive(present_task);
        }
    }
    xSemaphoreGive(present_lock);
    free(w);
}

Uint32 SDL_GetWindowID(SDL_Window *w) { return w ? w->id : 0; }

Uint32 SDL_GetWindowFlags(SDL_Window *w) { return w ? w->flags : 0; }

void SDL_ShowWindow(SDL_Window *w) {
    if (!w) return;
    w->flags = (w->flags & ~SDL_WINDOW_HIDDEN) | SDL_WINDOW_SHOWN;
    if (!front) SDL_RaiseWindow(w);
}

void SDL_RaiseWindow(SDL_Window *w) {
    if (!w || front == w) return;
    if (front) front->flags &= ~SDL_WINDOW_INPUT_FOCUS;
    front = w;
    w->flags |= SDL_WINDOW_INPUT_FOCUS;
    geometry++;
}

void SDL_SetWindowTitle(SDL_Window *w, const char *title) {}

SDL_Renderer *SDL_CreateRenderer(SDL_Window *w, int index, Uint32 flags) {
    SDL_Renderer *r = calloc(1, sizeof(*r));
    if (!r) {
        set_error("out of memory");
        return NULL;
    }
    r->window = w;
    return r;
}

void SDL_DestroyRenderer(SDL_Renderer *r) {
    if (!r) return;
    // MMB4L frees the pixels after this: no present of them may still run or be pending.
    xSemaphoreTake(present_lock, portMAX_DELAY);
    if (request.by == r) request.pending = false;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i] && windows[i]->shown_by == r) windows[i]->shown = NULL;
    xSemaphoreGive(present_lock);
    free(r);
}

static void present_pixels(SDL_Renderer *r, const uint32_t *px, int w, int h) {
    SDL_Window *win = r->window;
    xSemaphoreTake(present_lock, portMAX_DELAY);
    win->shown    = px;
    win->shown_w  = w;
    win->shown_h  = h;
    win->shown_by = r;
    bool show     = win == front;
    if (show)
        request = (typeof(request)){.px = px, .w = w, .h = h, .out_w = win->w, .out_h = win->h, .by = r,
                                    .pending = true};
    xSemaphoreGive(present_lock);
    if (show) xTaskNotifyGive(present_task);
}

void SDL_ESP_PresentPixels(SDL_Renderer *r, const uint32_t *pixels, int w, int h) {
    if (r && r->window && pixels) present_pixels(r, pixels, w, h);
}

int SDL_SetRenderDrawColor(SDL_Renderer *r, Uint8 red, Uint8 green, Uint8 blue, Uint8 a) {
    if (!r) return -1;
    r->r = red;
    r->g = green;
    r->b = blue;
    return 0;
}

int SDL_SetRenderDrawBlendMode(SDL_Renderer *r, SDL_BlendMode mode) { return 0; }

int SDL_RenderClear(SDL_Renderer *r) { return 0; }

static SDL_Texture *last_copied;  // RenderCopy's texture, shown by the next RenderPresent

int SDL_RenderCopy(SDL_Renderer *r, SDL_Texture *t, const SDL_Rect *src, const SDL_Rect *dst) {
    last_copied = t;
    return 0;
}

void SDL_RenderPresent(SDL_Renderer *r) {
    if (!r || !r->window || !last_copied) return;
    present_pixels(r, last_copied->pixels, last_copied->w, last_copied->h);
}

SDL_Texture *SDL_CreateTexture(SDL_Renderer *r, Uint32 format, int access, int w, int h) {
    SDL_Texture *t = calloc(1, sizeof(*t));
    if (!t) {
        set_error("out of memory");
        return NULL;
    }
    t->w      = w;
    t->h      = h;
    t->size   = ((size_t)w * h * 4 + 63) & ~(size_t)63;
    t->pixels = heap_caps_aligned_calloc(64, 1, t->size, MALLOC_CAP_SPIRAM);
    if (!t->pixels) {
        free(t);
        set_error("out of memory");
        return NULL;
    }
    return t;
}

void SDL_DestroyTexture(SDL_Texture *t) {
    if (!t) return;
    xSemaphoreTake(present_lock, portMAX_DELAY);
    if (request.px == t->pixels) request.pending = false;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i] && windows[i]->shown == t->pixels) windows[i]->shown = NULL;
    if (last_copied == t) last_copied = NULL;
    xSemaphoreGive(present_lock);
    heap_caps_free(t->pixels);
    free(t);
}

int SDL_UpdateTexture(SDL_Texture *t, const SDL_Rect *rect, const void *pixels, int pitch) {
    if (!t) return -1;
    if (rect) return -1;  // MMB4L updates whole textures only
    for (int y = 0; y < t->h; y++) memcpy(t->pixels + y * t->w, (const uint8_t *)pixels + y * pitch, t->w * 4);
    return 0;
}

int SDL_LockTexture(SDL_Texture *t, const SDL_Rect *rect, void **pixels, int *pitch) {
    if (!t || rect) return -1;
    *pixels = t->pixels;
    *pitch  = t->w * 4;
    return 0;
}

void SDL_UnlockTexture(SDL_Texture *t) {}

int SDL_SetTextureBlendMode(SDL_Texture *t, SDL_BlendMode mode) { return 0; }

// ---------------------------------------------------------------- keyboard and events

static QueueHandle_t input_queue;
static SDL_Keymod    mods;
static bool          fn_held;
static bool          quit_requested;
#define PENDING_MAX 16
static SDL_Event pending[PENDING_MAX];
static int       pending_head, pending_count;

static void push_event(const SDL_Event *e) {
    if (pending_count == PENDING_MAX) return;
    pending[(pending_head + pending_count) % PENDING_MAX] = *e;
    pending_count++;
}

static SDL_Scancode scancode_to_sdl(uint32_t sc) {
    static const SDL_Scancode set1[0x59] = {
        [0x01] = SDL_SCANCODE_ESCAPE,     [0x02] = SDL_SCANCODE_1,         [0x03] = SDL_SCANCODE_2,
        [0x04] = SDL_SCANCODE_3,          [0x05] = SDL_SCANCODE_4,         [0x06] = SDL_SCANCODE_5,
        [0x07] = SDL_SCANCODE_6,          [0x08] = SDL_SCANCODE_7,         [0x09] = SDL_SCANCODE_8,
        [0x0A] = SDL_SCANCODE_9,          [0x0B] = SDL_SCANCODE_0,         [0x0C] = SDL_SCANCODE_MINUS,
        [0x0D] = SDL_SCANCODE_EQUALS,     [0x0E] = SDL_SCANCODE_BACKSPACE, [0x0F] = SDL_SCANCODE_TAB,
        [0x10] = SDL_SCANCODE_Q,          [0x11] = SDL_SCANCODE_W,         [0x12] = SDL_SCANCODE_E,
        [0x13] = SDL_SCANCODE_R,          [0x14] = SDL_SCANCODE_T,         [0x15] = SDL_SCANCODE_Y,
        [0x16] = SDL_SCANCODE_U,          [0x17] = SDL_SCANCODE_I,         [0x18] = SDL_SCANCODE_O,
        [0x19] = SDL_SCANCODE_P,          [0x1A] = SDL_SCANCODE_LEFTBRACKET, [0x1B] = SDL_SCANCODE_RIGHTBRACKET,
        [0x1C] = SDL_SCANCODE_RETURN,     [0x1D] = SDL_SCANCODE_LCTRL,     [0x1E] = SDL_SCANCODE_A,
        [0x1F] = SDL_SCANCODE_S,          [0x20] = SDL_SCANCODE_D,         [0x21] = SDL_SCANCODE_F,
        [0x22] = SDL_SCANCODE_G,          [0x23] = SDL_SCANCODE_H,         [0x24] = SDL_SCANCODE_J,
        [0x25] = SDL_SCANCODE_K,          [0x26] = SDL_SCANCODE_L,         [0x27] = SDL_SCANCODE_SEMICOLON,
        [0x28] = SDL_SCANCODE_APOSTROPHE, [0x29] = SDL_SCANCODE_GRAVE,     [0x2A] = SDL_SCANCODE_LSHIFT,
        [0x2B] = SDL_SCANCODE_BACKSLASH,  [0x2C] = SDL_SCANCODE_Z,         [0x2D] = SDL_SCANCODE_X,
        [0x2E] = SDL_SCANCODE_C,          [0x2F] = SDL_SCANCODE_V,         [0x30] = SDL_SCANCODE_B,
        [0x31] = SDL_SCANCODE_N,          [0x32] = SDL_SCANCODE_M,         [0x33] = SDL_SCANCODE_COMMA,
        [0x34] = SDL_SCANCODE_PERIOD,     [0x35] = SDL_SCANCODE_SLASH,     [0x36] = SDL_SCANCODE_RSHIFT,
        [0x37] = SDL_SCANCODE_KP_MULTIPLY, [0x38] = SDL_SCANCODE_LALT,     [0x39] = SDL_SCANCODE_SPACE,
        [0x3A] = SDL_SCANCODE_CAPSLOCK,   [0x3B] = SDL_SCANCODE_F1,        [0x3C] = SDL_SCANCODE_F2,
        [0x3D] = SDL_SCANCODE_F3,         [0x3E] = SDL_SCANCODE_F4,        [0x3F] = SDL_SCANCODE_F5,
        [0x40] = SDL_SCANCODE_F6,         [0x41] = SDL_SCANCODE_F7,        [0x42] = SDL_SCANCODE_F8,
        [0x43] = SDL_SCANCODE_F9,         [0x44] = SDL_SCANCODE_F10,       [0x45] = SDL_SCANCODE_NUMLOCKCLEAR,
        [0x46] = SDL_SCANCODE_SCROLLLOCK, [0x47] = SDL_SCANCODE_KP_7,      [0x48] = SDL_SCANCODE_KP_8,
        [0x49] = SDL_SCANCODE_KP_9,       [0x4A] = SDL_SCANCODE_KP_MINUS,  [0x4B] = SDL_SCANCODE_KP_4,
        [0x4C] = SDL_SCANCODE_KP_5,       [0x4D] = SDL_SCANCODE_KP_6,      [0x4E] = SDL_SCANCODE_KP_PLUS,
        [0x4F] = SDL_SCANCODE_KP_1,       [0x50] = SDL_SCANCODE_KP_2,      [0x51] = SDL_SCANCODE_KP_3,
        [0x52] = SDL_SCANCODE_KP_0,       [0x53] = SDL_SCANCODE_KP_PERIOD, [0x57] = SDL_SCANCODE_F11,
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
        case 0xe04a: return SDL_SCANCODE_KP_DIVIDE;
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

// The keycode SDL gives a scancode on a US layout: the unshifted character, or the scancode with the mask.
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
            if (s == SDL_SCANCODE_CAPSLOCK && !release) mods ^= KMOD_CAPS;
            e.key.type            = release ? SDL_KEYUP : SDL_KEYDOWN;
            e.key.timestamp       = SDL_GetTicks();
            e.key.windowID        = front ? front->id : 0;
            e.key.state           = release ? SDL_RELEASED : SDL_PRESSED;
            e.key.keysym.scancode = s;
            e.key.keysym.sym      = scancode_to_keycode(s);
            e.key.keysym.mod      = mods;
            push_event(&e);
            return;
        }
        case INPUT_EVENT_TYPE_KEYBOARD: {
            // The character the badge's layout makes: the text MMBasic types. Not with Ctrl or Alt held,
            // those are commands (MMBasic reads them from the key-down).
            if (ev->args_keyboard.modifiers & (BSP_INPUT_MODIFIER_CTRL | BSP_INPUT_MODIFIER_ALT)) return;
            const char *u = ev->args_keyboard.utf8;
            if (!u[0] && ev->args_keyboard.ascii) {
                e.text.text[0] = ev->args_keyboard.ascii;
            } else {
                snprintf(e.text.text, sizeof(e.text.text), "%s", u);
            }
            if ((unsigned char)e.text.text[0] < ' ' || e.text.text[0] == 0x7f) return;
            e.text.type     = SDL_TEXTINPUT;
            e.text.windowID = front ? front->id : 0;
            push_event(&e);
            return;
        }
        default: return;
    }
}

int SDL_PollEvent(SDL_Event *event) {
    if (!pending_count && input_queue) {
        bsp_input_event_t ev;
        while (pending_count < PENDING_MAX - 2 && xQueueReceive(input_queue, &ev, 0) == pdTRUE) translate(&ev);
    }
    if (!pending_count) return 0;
    if (event) *event = pending[pending_head];
    pending_head = (pending_head + 1) % PENDING_MAX;
    pending_count--;
    return 1;
}

void SDL_FilterEvents(SDL_EventFilter filter, void *userdata) {
    int n = pending_count, kept = 0;
    SDL_Event tmp[PENDING_MAX];
    for (int i = 0; i < n; i++) {
        SDL_Event *e = &pending[(pending_head + i) % PENDING_MAX];
        if (filter(userdata, e)) tmp[kept++] = *e;
    }
    memcpy(pending, tmp, kept * sizeof(SDL_Event));
    pending_head  = 0;
    pending_count = kept;
}

SDL_Keymod SDL_GetModState(void) { return mods; }

const char *SDL_GetKeyName(SDL_Keycode key) { return ""; }

void SDL_StartTextInput(void) {}

bool sdlshim_quit_requested(void) { return quit_requested; }

// ---------------------------------------------------------------- game controllers: none

int                 SDL_NumJoysticks(void) { return 0; }
SDL_Joystick       *SDL_JoystickOpen(int index) { return NULL; }
void                SDL_JoystickClose(SDL_Joystick *j) {}
SDL_JoystickID      SDL_JoystickInstanceID(SDL_Joystick *j) { return -1; }
int                 SDL_GameControllerEventState(int state) { return 0; }
SDL_GameController *SDL_GameControllerOpen(int index) {
    set_error("no game controller");
    return NULL;
}
void     SDL_GameControllerClose(SDL_GameController *c) {}
char    *SDL_GameControllerMapping(SDL_GameController *c) { return NULL; }
Uint8    SDL_GameControllerGetButton(SDL_GameController *c, SDL_GameControllerButton b) { return 0; }
Sint16   SDL_GameControllerGetAxis(SDL_GameController *c, SDL_GameControllerAxis a) { return 0; }
SDL_bool SDL_GameControllerHasRumble(SDL_GameController *c) { return SDL_FALSE; }
SDL_bool SDL_GameControllerHasRumbleTriggers(SDL_GameController *c) { return SDL_FALSE; }
int      SDL_GameControllerRumble(SDL_GameController *c, Uint16 lo, Uint16 hi, Uint32 ms) { return -1; }
int      SDL_GameControllerRumbleTriggers(SDL_GameController *c, Uint16 l, Uint16 r, Uint32 ms) { return -1; }
int      SDL_GameControllerSetLED(SDL_GameController *c, Uint8 r, Uint8 g, Uint8 b) { return -1; }

// ---------------------------------------------------------------- audio

static SemaphoreHandle_t audio_lock;
static SDL_AudioSpec     audio_spec;
static bool              audio_open, audio_paused = true;
static int               audio_rate_set;
static i2s_chan_handle_t i2s;
static TaskHandle_t      audio_task;
#define AUDIO_FRAMES 512

static void audio_main(void *arg) {
    static float   fbuf[AUDIO_FRAMES * 2];
    static int16_t sbuf[AUDIO_FRAMES * 2];
    bool           enabled = true;
    for (;;) {
        xSemaphoreTakeRecursive(audio_lock, portMAX_DELAY);
        bool play = audio_open && !audio_paused && audio_spec.callback;
        int  rate = audio_spec.freq, ch = audio_spec.channels ? audio_spec.channels : 2;
        if (play) {
            if (rate != audio_rate_set) {
                if (i2s_channel_disable(i2s) == ESP_OK) {  // the rate only changes while the channel is off
                    bsp_audio_set_rate(rate);
                    i2s_channel_enable(i2s);
                }
                audio_rate_set = rate;
            }
            audio_spec.callback(audio_spec.userdata, (Uint8 *)fbuf, AUDIO_FRAMES * ch * sizeof(float));
        }
        xSemaphoreGiveRecursive(audio_lock);
        if (!play) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        for (int i = 0; i < AUDIO_FRAMES; i++) {
            float l = fbuf[i * ch], r = ch > 1 ? fbuf[i * ch + 1] : l;
            l       = l > 1.0f ? 1.0f : l < -1.0f ? -1.0f : l;
            r       = r > 1.0f ? 1.0f : r < -1.0f ? -1.0f : r;
            sbuf[i * 2]     = (int16_t)(l * 32767.0f);
            sbuf[i * 2 + 1] = (int16_t)(r * 32767.0f);
        }
        size_t written;
        if (i2s_channel_write(i2s, sbuf, sizeof(sbuf), &written, pdMS_TO_TICKS(200)) != ESP_OK && enabled) {
            enabled = false;
            ESP_LOGW(TAG, "I2S write failed");
        }
    }
}

int SDL_OpenAudio(SDL_AudioSpec *desired, SDL_AudioSpec *obtained) {
    if (!i2s) {
        set_error("no audio");
        return -1;
    }
    if (desired->format != AUDIO_F32) {
        set_error("only F32 audio");
        return -1;
    }
    xSemaphoreTakeRecursive(audio_lock, portMAX_DELAY);
    audio_spec   = *desired;
    audio_open   = true;
    audio_paused = true;
    if (obtained) *obtained = audio_spec;
    xSemaphoreGiveRecursive(audio_lock);
    return 0;
}

void SDL_CloseAudio(void) {
    xSemaphoreTakeRecursive(audio_lock, portMAX_DELAY);
    audio_open = false;
    xSemaphoreGiveRecursive(audio_lock);
}

void SDL_PauseAudio(int pause_on) { audio_paused = pause_on != 0; }

void SDL_LockAudio(void) { xSemaphoreTakeRecursive(audio_lock, portMAX_DELAY); }

void SDL_UnlockAudio(void) { xSemaphoreGiveRecursive(audio_lock); }

static void audio_init(void) {
    audio_lock = xSemaphoreCreateRecursiveMutex();
    if (bsp_audio_get_i2s_handle(&i2s) != ESP_OK) {
        ESP_LOGW(TAG, "no audio");
        i2s = NULL;
        return;
    }
#ifndef CONFIG_BSP_TARGET_TANMATSU  // the Tanmatsu has volume buttons: the BSP keeps their level (NVS)
    bsp_audio_set_volume(100);  // Fn + -/= set the badge's master volume
#endif
    bsp_audio_set_amplifier(true);
    xTaskCreatePinnedToCore(audio_main, "audio", 8192, NULL, 10, &audio_task, 1);
}

// ---------------------------------------------------------------- badge init

bool sdlshim_badge_init(void) {
    if (!display_init()) return false;
    if (bsp_input_get_queue(&input_queue) != ESP_OK) input_queue = NULL;
    audio_init();
    return true;
}

// ---------------------------------------------------------------- testing

// The picture the panel shows, on the log: "SHOT name w h", the colours, run-length coded indexes, "END".
void sdlshim_debug_shot(const char *name) {
    SDL_Window *win = front;
    if (!win || !win->shown) {
        printf("\nSHOT none\n");
        return;
    }
    const uint32_t *px = win->shown;
    int      n   = win->shown_w * win->shown_h;
    uint8_t *idx = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    if (!idx) return;
    uint32_t colours[256];
    int      count = 0;
    for (int i = 0; i < n; i++) {
        uint32_t c = px[i] & 0xFFFFFF;
        int      k = 0;
        while (k < count && colours[k] != c) k++;
        if (k == count && count < 256) colours[count++] = c;
        idx[i] = (uint8_t)k;
    }
    printf("\nSHOT %s %d %d\nPAL", name, win->shown_w, win->shown_h);
    for (int k = 0; k < count; k++) printf(" %06lx", (unsigned long)colours[k]);
    printf("\n");
    int col = 0;
    for (int i = 0; i < n;) {
        int run = 1;
        while (i + run < n && idx[i + run] == idx[i] && run < 255) run++;
        printf("%02x%02x", run, idx[i]);
        i += run;
        if (++col == 40) {
            printf("\n");
            col = 0;
        }
    }
    printf("\nEND\n");
    fflush(stdout);
    heap_caps_free(idx);
}

// Testing: types 'text' as the badge's keyboard would (scancode press, the character, release),
// into the BSP's own queue. '\r' is Enter, '\x1b' is Esc, '\b' is Backspace, other control
// characters are Ctrl + their letter.
void sdlshim_debug_type(const char *text) {
    static const char *rows[] = {"1234567890-=", "qwertyuiop[]", "asdfghjkl;'`", "\\zxcvbnm,./"};
    static const char *shifted[] = {"!@#$%^&*()_+", "QWERTYUIOP{}", "ASDFGHJKL:\"~", "|ZXCVBNM<>?"};
    static const uint8_t first[] = {0x02, 0x10, 0x1E, 0x2B};
    if (!input_queue) return;
    for (const char *p = text; *p; p++) {
        uint32_t sc = 0;
        bool     shift = false;
        char     c = *p;
        if (c == '\r') sc = BSP_INPUT_SCANCODE_ENTER;
        else if (c == '\x1b') sc = BSP_INPUT_SCANCODE_ESC;
        else if (c == '\b') sc = BSP_INPUT_SCANCODE_BACKSPACE;
        else if (c == ' ') sc = BSP_INPUT_SCANCODE_SPACE;
        for (int r = 0; r < 4 && !sc; r++) {
            const char *f = strchr(rows[r], c);
            if (f) sc = first[r] + (f - rows[r]);
            f = strchr(shifted[r], c);
            if (!sc && f) {
                sc    = first[r] + (f - shifted[r]);
                shift = true;
            }
        }
        bool ctrl = false;
        if (!sc && c >= 1 && c <= 26) {  // Ctrl + letter
            const char *f = strchr(rows[1], 'a' + c - 1);
            if (!f) f = strchr(rows[2], 'a' + c - 1);
            if (!f) f = strchr(rows[3], 'a' + c - 1);
            const char *row = strchr(rows[1], 'a' + c - 1) ? rows[1] : strchr(rows[2], 'a' + c - 1) ? rows[2] : rows[3];
            uint8_t base = row == rows[1] ? first[1] : row == rows[2] ? first[2] : first[3];
            sc   = base + (f - row);
            ctrl = true;
        }
        if (!sc) continue;
        bsp_input_event_t ev = {.type = INPUT_EVENT_TYPE_SCANCODE};
        if (ctrl) {
            ev.args_scancode.scancode = BSP_INPUT_SCANCODE_LEFTCTRL;
            xQueueSend(input_queue, &ev, portMAX_DELAY);
        }
        if (shift) {
            ev.args_scancode.scancode = BSP_INPUT_SCANCODE_LEFTSHIFT;
            xQueueSend(input_queue, &ev, portMAX_DELAY);
        }
        ev.args_scancode.scancode = sc;
        xQueueSend(input_queue, &ev, portMAX_DELAY);
        if (c >= ' ' && c < 0x7f) {
            bsp_input_event_t k = {.type = INPUT_EVENT_TYPE_KEYBOARD};
            k.args_keyboard.ascii   = c;
            k.args_keyboard.utf8[0] = c;
            k.args_keyboard.modifiers = shift ? BSP_INPUT_MODIFIER_SHIFT_L : 0;
            xQueueSend(input_queue, &k, portMAX_DELAY);
        }
        vTaskDelay(pdMS_TO_TICKS(30));
        ev.args_scancode.scancode = sc | BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
        xQueueSend(input_queue, &ev, portMAX_DELAY);
        if (shift) {
            ev.args_scancode.scancode = BSP_INPUT_SCANCODE_LEFTSHIFT | BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
            xQueueSend(input_queue, &ev, portMAX_DELAY);
        }
        if (ctrl) {
            ev.args_scancode.scancode = BSP_INPUT_SCANCODE_LEFTCTRL | BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
            xQueueSend(input_queue, &ev, portMAX_DELAY);
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}
