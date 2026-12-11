// Weather station: the BME690 on the WHY2025 badge (or a BME680/688/690 breakout on a Tanmatsu) (temperature, humidity, pressure, air quality) with graphs.
// One measurement every 5 s. History in PSRAM: 5 s samples for the last hour, 1 minute averages for 24 hours.
// The history lives as long as the app runs.
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "bme.h"
#include "bsp/device.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "gfx.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "store.h"
#include "theme.h"
#include "ui.h"

static const char* TAG = "weather";
settings_t          settings;

#define INTERVAL_MS 5000
#define FINE_N      720   // 5 s samples: 1 hour
#define COARSE_N    1440  // 1 minute averages: 24 hours
#define PER_MINUTE  (60000 / INTERVAL_MS)
#define BURN_IN     60    // readings (5 minutes) before the gas baseline is known

enum { S_TEMP, S_HUM, S_PRES, S_AIR, S_COUNT };

typedef struct {
    float v[S_COUNT];
} sample_t;

typedef struct {
    sample_t* buf;
    int       cap, count, head;  // head: the next slot to write
} ring_t;

static ring_t fine, coarse;

static void ring_push(ring_t* r, const sample_t* s) {
    r->buf[r->head] = *s;
    r->head         = (r->head + 1) % r->cap;
    if (r->count < r->cap) r->count++;
}

// i = 0 is the oldest of the last n samples
static const sample_t* ring_last(const ring_t* r, int n, int i) {
    return &r->buf[(r->head - n + i + 2 * r->cap) % r->cap];
}

typedef struct {
    const char* name;
    const char* label;
    const char* unit;
    int         decimals;
    int         ansi;      // theme colour
    float       min_span;  // smallest y range of a graph
} series_t;

static const series_t series[S_COUNT] = {
    {"Temperature", "TEMPERATURE", "°C", 1, 9, 1.0f},
    {"Humidity", "HUMIDITY", "%", 1, 12, 4.0f},
    {"Pressure", "PRESSURE", "hPa", 1, 13, 1.0f},
    {"Air quality", "AIR QUALITY", "/100", 0, 10, 10.0f},
};

typedef struct {
    const char* name;
    const char* hint;
    ring_t*     ring;
    int         n;         // samples across the width
    int         minutes;   // time span
} range_t;

static const range_t ranges[3] = {
    {"Last 10 minutes", "10 min", &fine, 600000 / INTERVAL_MS, 10},
    {"Last hour", "1 hour", &fine, FINE_N, 60},
    {"Last 24 hours", "24 hours", &coarse, COARSE_N, 1440},
};

// ---- state

static bool     sensor_ok;
static sample_t now_s = {{NAN, NAN, NAN, NAN}};
static float    raw_temp = NAN, gas_kohm = NAN, dew_point = NAN;
static int      readings;
static float    gas_baseline, gas_burn[50];
static int      gas_burn_n;
static int      temp_offset10 = 0;  // tenths of a degree, added to the sensor temperature
static sample_t minute_sum;
static int      minute_n;
static int64_t  started_us;

// ---- settings (NVS namespace "weather")

static void settings_load(void) {
    nvs_handle_t h;
    if (nvs_open("weather", NVS_READONLY, &h) != ESP_OK) return;
    int32_t v;
    if (nvs_get_i32(h, "theme", &v) == ESP_OK && v >= 0 && v < themes_count) settings.theme = v;
    if (nvs_get_i32(h, "toffset", &v) == ESP_OK && v > -200 && v < 200) temp_offset10 = v;
    nvs_close(h);
}

static void settings_save(void) {
    nvs_handle_t h;
    if (nvs_open("weather", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, "theme", settings.theme);
    nvs_set_i32(h, "toffset", temp_offset10);
    nvs_commit(h);
    nvs_close(h);
}

// ---- measuring

static float sat_vapour(float t) { return 6.112f * expf(17.62f * t / (243.12f + t)); }

// Air quality 0..100 (100 = clean), the usual hobby formula: 75% gas resistance against the baseline of the first
// minutes, 25% humidity against 40%. An estimate: the sensor only sees a change in volatile compounds.
static float air_quality(float gas, float hum) {
    if (gas_baseline <= 0) return NAN;
    if (gas > gas_baseline) gas_baseline = gas;  // the air got cleaner than at the start
    float gas_score = gas / gas_baseline * 75.0f;
    float off       = hum - 40.0f;
    float hum_score = off > 0 ? (100.0f - 40.0f - off) / (100.0f - 40.0f) * 25.0f : (40.0f + off) / 40.0f * 25.0f;
    if (hum_score < 0) hum_score = 0;
    return gas_score + hum_score;
}

static void measure(void) {
    bme_reading_t r;
    if (!sensor_ok || bme_measure(&r) != ESP_OK) {
        ESP_LOGW(TAG, "measurement failed");
        return;
    }
    readings++;
    raw_temp  = r.temperature;
    float t   = r.temperature + temp_offset10 / 10.0f;
    // the same amount of water vapour, at the corrected temperature
    float h   = r.humidity * sat_vapour(r.temperature) / sat_vapour(t);
    h         = h < 0 ? 0 : h > 100 ? 100 : h;
    float g   = logf(fmaxf(h, 0.1f) / 100.0f) + 17.62f * t / (243.12f + t);
    dew_point = 243.12f * g / (17.62f - g);
    gas_kohm  = r.gas_valid ? r.gas : NAN;

    if (r.gas_valid && gas_baseline <= 0) {
        gas_burn[gas_burn_n++ % 50] = r.gas;
        if (readings >= BURN_IN) {
            int   n   = gas_burn_n < 50 ? gas_burn_n : 50;
            float sum = 0;
            for (int i = 0; i < n; i++) sum += gas_burn[i];
            gas_baseline = sum / n;
        }
    }
    now_s.v[S_TEMP] = t;
    now_s.v[S_HUM]  = h;
    now_s.v[S_PRES] = r.pressure;
    now_s.v[S_AIR]  = r.gas_valid ? air_quality(r.gas, h) : NAN;
    ESP_LOGI(TAG, "raw %.2f C, %.1f %%, %.2f hPa, gas %.1f kOhm%s -> %.1f C, %.1f %%, air %.0f", r.temperature,
             r.humidity, r.pressure, r.gas, r.gas_valid ? "" : " (invalid)", t, h, now_s.v[S_AIR]);

    ring_push(&fine, &now_s);
    for (int i = 0; i < S_COUNT; i++) minute_sum.v[i] += now_s.v[i];  // NaN stays NaN for that minute
    if (++minute_n == PER_MINUTE) {
        for (int i = 0; i < S_COUNT; i++) minute_sum.v[i] /= minute_n;
        ring_push(&coarse, &minute_sum);
        memset(&minute_sum, 0, sizeof(minute_sum));
        minute_n = 0;
    }
}

// ---- drawing helpers

static uint32_t mix(uint32_t a, uint32_t b, float f) {  // f = 0: a, f = 1: b
    uint32_t r = 0;
    for (int s = 0; s <= 16; s += 8) {
        float ca = (a >> s) & 0xFF, cb = (b >> s) & 0xFF;
        r |= (uint32_t)(ca + (cb - ca) * f + 0.5f) << s;
    }
    return r;
}

static uint32_t series_color(int s) { return ui_theme()->ansi[series[s].ansi]; }

// Text in a font scaled up by an integer factor
static int text_big(int x, int y, const font_t* f, int scale, const char* s, uint16_t color) {
    while (*s) {
        uint32_t       cp = utf8_next(&s);
        const uint8_t* g  = font_glyph(f, cp);
        for (int j = 0; j < f->h; j++) {
            const uint8_t* row  = g + j * f->bytes_per_row;
            uint32_t       bits = 0;
            for (int b = 0; b < f->bytes_per_row; b++) bits = (bits << 8) | row[b];
            bits <<= (32 - 8 * f->bytes_per_row);
            for (int i = 0; i < f->w; i++)
                if (bits & (0x80000000u >> i)) gfx_fill(x + i * scale, y + j * scale, scale, scale, color);
        }
        x += f->w * scale;
    }
    return x;
}

static void fmt_value(char* buf, size_t len, int s, float v) {
    if (isnan(v)) snprintf(buf, len, "--");
    else snprintf(buf, len, "%.*f", series[s].decimals, v);
}

// Min, max and average of the last n samples of a range
static bool range_stats(const range_t* rg, int s, float* mn, float* mx, float* avg) {
    int n = rg->ring->count < rg->n ? rg->ring->count : rg->n;
    *mn = INFINITY, *mx = -INFINITY;
    float sum = 0;
    int   c   = 0;
    for (int i = 0; i < n; i++) {
        float v = ring_last(rg->ring, n, i)->v[s];
        if (isnan(v)) continue;
        if (v < *mn) *mn = v;
        if (v > *mx) *mx = v;
        sum += v;
        c++;
    }
    if (avg) *avg = c ? sum / c : NAN;
    return c > 0;
}

static float nice_step(float span, int lines) {
    static const float steps[] = {0.1f, 0.2f, 0.5f, 1, 2, 5, 10, 20, 25, 50, 100};
    for (int i = 0; i < (int)(sizeof(steps) / sizeof(steps[0])); i++)
        if (span / steps[i] <= lines) return steps[i];
    return 100;
}

// A graph of series s over range rg, newest at the right edge. With axes: grid lines and labels.
static void graph(int x, int y, int w, int h, int s, const range_t* rg, bool axes) {
    const theme_t* t     = ui_theme();
    uint32_t       col   = series_color(s);
    int            avail = rg->ring->count < rg->n ? rg->ring->count : rg->n;
    float          mn, mx;
    bool           any = range_stats(rg, s, &mn, &mx, NULL);
    if (!any) {
        mn = 0;
        mx = 1;
    }
    float span = mx - mn;
    if (span < series[s].min_span) {
        float mid = (mx + mn) / 2;
        span      = series[s].min_span;
        mn        = mid - span / 2;
        mx        = mid + span / 2;
    }
    float step = nice_step(span, axes ? 5 : 3);
    mn         = floorf((mn - span * 0.08f) / step) * step;
    mx         = ceilf((mx + span * 0.08f) / step) * step;

    if (axes) {
        const font_t* f = ui_small();
        for (float v = mn; v <= mx + step / 2; v += step) {
            int  gy = y + h - 1 - (int)((v - mn) / (mx - mn) * (h - 1));
            char lbl[16];
            snprintf(lbl, sizeof(lbl), step < 1 ? "%.1f" : "%.0f", v);
            gfx_fill(x, gy, w, 1, RGB(mix(t->bg, t->dim, 0.35f)));
            gfx_text(x - 8 - gfx_text_width(f, lbl), gy - 8, f, lbl, RGB(t->dim), -1, 0);
        }
        for (int q = 0; q <= 4; q++) {
            int  gx = x + q * (w - 1) / 4;
            int  m  = rg->minutes * (4 - q) / 4;
            char lbl[16];
            if (q == 4) snprintf(lbl, sizeof(lbl), "now");
            else if (m >= 60) snprintf(lbl, sizeof(lbl), "-%dh", m / 60);
            else snprintf(lbl, sizeof(lbl), "-%d min", m);
            gfx_fill(gx, y, 1, h, RGB(mix(t->bg, t->dim, 0.2f)));
            int lw = gfx_text_width(f, lbl);
            int lx = q == 0 ? gx : q == 4 ? gx - lw : gx - lw / 2;
            gfx_text(lx, y + h + 8, f, lbl, RGB(t->dim), -1, 0);
        }
    }
    if (avail == 0) {
        if (axes) {
            const char* msg = "Waiting for the first measurement";
            gfx_text(x + (w - gfx_text_width(ui_small(), msg)) / 2, y + h / 2 - 8, ui_small(), msg, RGB(t->dim), -1, 0);
        }
        return;
    }

    uint16_t fill = RGB(mix(t->bg, col, 0.22f)), line = RGB(col);
    int      px = -1, py = 0;
    for (int cx = 0; cx < w; cx++) {
        // position of this column in the window, then in the samples we have (right aligned)
        float pos = (float)cx * (rg->n - 1) / (w - 1) - (rg->n - avail);
        if (pos < 0) {
            px = -1;
            continue;
        }
        int   i0 = (int)pos, i1 = i0 + 1 < avail ? i0 + 1 : i0;
        float a = ring_last(rg->ring, avail, i0)->v[s], b = ring_last(rg->ring, avail, i1)->v[s];
        if (isnan(b)) b = a;
        if (isnan(a)) a = b;
        if (isnan(a)) {
            px = -1;
            continue;
        }
        float v  = a + (b - a) * (pos - i0);
        int   cy = y + h - 1 - (int)((v - mn) / (mx - mn) * (h - 1));
        if (cy < y) cy = y;
        if (cy > y + h - 1) cy = y + h - 1;
        gfx_fill(x + cx, cy, 1, y + h - cy, fill);
        if (px >= 0) gfx_line(px, py, x + cx, cy, 2, line);
        px = x + cx;
        py = cy;
    }
    if (px >= 0) gfx_circle(px, py, 4, 4, line);  // the newest value
}

// One line under the big value
static void describe(int s, char* buf, size_t len) {
    float v = now_s.v[s];
    switch (s) {
        case S_TEMP:
            if (isnan(dew_point)) snprintf(buf, len, " ");
            else snprintf(buf, len, "Dew point %.1f°C", dew_point);
            break;
        case S_HUM:
            snprintf(buf, len, "%s",
                     isnan(v) ? " " : v < 30 ? "Dry" : v <= 60 ? "Comfortable" : v <= 70 ? "Humid" : "Very humid");
            break;
        case S_PRES: {
            // trend over up to 3 hours of minute averages
            int n = coarse.count < 180 ? coarse.count : 180;
            if (n < 30) {
                snprintf(buf, len, "Trend after %d min", 30 - n);
                break;
            }
            float d = (ring_last(&coarse, n, n - 1)->v[S_PRES] - ring_last(&coarse, n, 0)->v[S_PRES]) * 180.0f / n;
            snprintf(buf, len, "%s %+.1f hPa/3h", d > 1.0f ? "↑ Rising" : d < -1.0f ? "↓ Falling" : "→ Steady", d);
            break;
        }
        case S_AIR:
            if (gas_baseline <= 0) {
                int left = (BURN_IN - readings) * INTERVAL_MS / 1000;
                snprintf(buf, len, "Warming up, %d:%02d", left / 60 > 0 ? left / 60 : 0, left > 0 ? left % 60 : 0);
            } else {
                snprintf(buf, len, "%s · %.0f kΩ",
                         isnan(v) ? "?" : v >= 90 ? "Excellent" : v >= 75 ? "Good" : v >= 55 ? "Moderate" : v >= 35 ? "Poor" : "Bad",
                         gas_kohm);
            }
            break;
    }
}

static void tile(int x, int y, int w, int h, int s, bool selected) {
    const theme_t* t   = ui_theme();
    uint32_t       col = series_color(s);
    // 720x720: the value at twice the 16x32 font; 800x480 (Tanmatsu): less height, so the font as it is
    const bool compact = GFX_H < 600;
    const int  scale = compact ? 1 : 2, vy = y + (compact ? 34 : 38), vh = 32 * scale;
    const int  sub_y = vy + vh + (compact ? 6 : 10), gy = sub_y + (compact ? 24 : 32);
    gfx_fill(x, y, w, h, RGB(mix(t->bg, t->fg, 0.05f)));
    gfx_fill(x, y, 6, h, RGB(col));
    if (selected) gfx_rect(x, y, w, h, 3, RGB(t->accent));
    gfx_text(x + 22, y + 14, ui_small(), series[s].label, RGB(col), -1, 0);

    char val[24], line[48];
    fmt_value(val, sizeof(val), s, now_s.v[s]);
    int ex = text_big(x + 20, vy, fonts[3], scale, val, RGB(t->fg));
    gfx_text(ex + 6, vy + vh - (compact ? 26 : 30), compact ? ui_small() : ui_font(), series[s].unit, RGB(t->dim), -1, 0);
    describe(s, line, sizeof(line));
    gfx_text(x + 22, sub_y, ui_small(), line, RGB(t->fg), -1, w - 40);

    float mn, mx;
    if (range_stats(&ranges[1], s, &mn, &mx, NULL)) {
        char a[16], b[16];
        fmt_value(a, sizeof(a), s, mn);
        fmt_value(b, sizeof(b), s, mx);
        snprintf(line, sizeof(line), "1h  %s – %s", a, b);
        gfx_text(x + w - 16 - gfx_text_width(ui_small(), line), y + 14, ui_small(), line, RGB(t->dim), -1, 0);
    }
    graph(x + 16, gy, w - 32, y + h - 16 - gy, s, &ranges[1], false);
}

static char status_buf[48];
static const char* status_text(void) {
    int min = (int)((esp_timer_get_time() - started_us) / 60000000);
    if (!sensor_ok) return "no sensor";
    snprintf(status_buf, sizeof(status_buf), "%s · every %d s · %d:%02d", bme_name(), INTERVAL_MS / 1000, min / 60, min % 60);
    return status_buf;
}

static void draw_dashboard(int sel) {
    const char* hints[6] = {"Quit", NULL, NULL, gfx_autorotate() ? "Rotate: on" : "Rotate: off", "Theme", "Calibrate"};
    ui_frame("Weather station", hints, NULL);
    if (!sensor_ok) {
        ui_wrap_text(24, UI_HEADER_H + 40, GFX_W - 48, ui_font(),
                     CC_TANMATSU ? "No BME680, BME688 or BME690 sensor found. The Tanmatsu has none of its own: connect a "
                                   "breakout board with one of them to the internal I2C bus (address 0x76 or 0x77)."
                                 : "The BME690 sensor (I2C address 0x76) does not answer.",
                     RGB(ui_theme()->warn));
        gfx_present();
        return;
    }
    const int gap = 14, top = UI_HEADER_H + gap, bottom = GFX_H - UI_FOOTER_H - gap;
    int       w = (GFX_W - 3 * gap) / 2, h = (bottom - top - gap) / 2;
    for (int s = 0; s < S_COUNT; s++) tile(gap + (s % 2) * (w + gap), top + (s / 2) * (h + gap), w, h, s, s == sel);
    gfx_present();
}

static void draw_detail(int s, int rg) {
    const theme_t* t = ui_theme();
    const char*    hints[6] = {"Back", ranges[0].hint, ranges[1].hint, ranges[2].hint, "Theme", NULL};
    ui_frame(series[s].name, hints, NULL);
    uint32_t col = series_color(s);
    int      y   = UI_HEADER_H + 20;

    char val[24], line[48];
    fmt_value(val, sizeof(val), s, now_s.v[s]);
    int ex = text_big(24, y, fonts[3], 2, val, RGB(t->fg));
    gfx_text(ex + 6, y + 64 - 30, ui_font(), series[s].unit, RGB(t->dim), -1, 0);
    describe(s, line, sizeof(line));
    gfx_text(26, y + 74, ui_small(), line, RGB(col), -1, 0);

    // statistics of the chosen range, at the right
    float mn, mx, avg;
    int   sx = GFX_W - 250;
    gfx_text(sx, y, ui_small(), ranges[rg].name, RGB(col), -1, 0);
    if (range_stats(&ranges[rg], s, &mn, &mx, &avg)) {
        const char* names[3] = {"Low", "High", "Average"};
        float       vals[3]  = {mn, mx, avg};
        for (int i = 0; i < 3; i++) {
            fmt_value(val, sizeof(val), s, vals[i]);
            gfx_text(sx, y + 26 + i * 26, ui_font(), names[i], RGB(t->dim), -1, 0);
            gfx_text(GFX_W - 24 - gfx_text_width(ui_font(), val), y + 26 + i * 26, ui_font(), val, RGB(t->fg), -1, 0);
        }
    }
    int gx = 76, gy = y + 130, gw = GFX_W - gx - 28, gh = GFX_H - UI_FOOTER_H - gy - 44;
    graph(gx, gy, gw, gh, s, &ranges[rg], true);
    gfx_present();
}

// Temperature offset: the badge's own warmth makes the sensor read too high.
static void calibrate(void) {
    int old = temp_offset10;
    for (;;) {
        const theme_t*     t        = ui_theme();
        static const char* hints[6] = {"Cancel", NULL, NULL, NULL, NULL, NULL};
        ui_frame("Calibrate temperature", hints, NULL);
        int  y = UI_HEADER_H + 24;
        char buf[64];
        y = ui_wrap_text(24, y, GFX_W - 48, ui_small(),
                         "The badge warms the sensor a little, so it reads too high. Put a thermometer next to the "
                         "badge, wait a few minutes and set the offset until both agree. Humidity is corrected with "
                         "it.",
                         RGB(t->fg)) + 30;
        snprintf(buf, sizeof(buf), "%+.1f", temp_offset10 / 10.0f);
        int ex = text_big(24, y, fonts[3], 2, buf, RGB(t->accent));
        gfx_text(ex + 6, y + 34, ui_font(), "°C offset", RGB(t->dim), -1, 0);
        y += 90;
        snprintf(buf, sizeof(buf), "Sensor   %.1f°C", raw_temp);
        gfx_text(24, y, ui_font(), buf, RGB(t->dim), -1, 0);
        snprintf(buf, sizeof(buf), "Shown    %.1f°C", raw_temp + temp_offset10 / 10.0f);
        gfx_text(24, y + 32, ui_font(), buf, RGB(t->fg), -1, 0);
        y = ui_wrap_text(24, y + 90, GFX_W - 48, ui_small(),
                         "Up/down: 0.1°   Left/right: 1°   Enter: save", RGB(t->dim));
        gfx_present();

        ukey_t k;
        if (!ui_get_key(&k, 1000)) continue;
        if (ui_is_back(&k)) {
            temp_offset10 = old;
            return;
        }
        if (ui_is_enter(&k)) {
            settings_save();
            return;
        }
        if (k.type != UK_NAV) continue;
        if (k.nav == BSP_INPUT_NAVIGATION_KEY_UP) temp_offset10++;
        if (k.nav == BSP_INPUT_NAVIGATION_KEY_DOWN) temp_offset10--;
        if (k.nav == BSP_INPUT_NAVIGATION_KEY_RIGHT) temp_offset10 += 10;
        if (k.nav == BSP_INPUT_NAVIGATION_KEY_LEFT) temp_offset10 -= 10;
        if (temp_offset10 < -150) temp_offset10 = -150;
        if (temp_offset10 > 150) temp_offset10 = 150;
    }
}

static void next_theme(void) {
    settings.theme = (settings.theme + 1) % themes_count;
    settings_save();
}

void app_main(void) {
    nvs_flash_init();
    if (!gfx_init()) return;
    ui_input_init();
    settings_load();
    ui_status_text = status_text;
    started_us     = esp_timer_get_time();

    fine.cap   = FINE_N;
    coarse.cap = COARSE_N;
    fine.buf   = heap_caps_calloc(FINE_N, sizeof(sample_t), MALLOC_CAP_SPIRAM);
    coarse.buf = heap_caps_calloc(COARSE_N, sizeof(sample_t), MALLOC_CAP_SPIRAM);
    sensor_ok  = fine.buf && coarse.buf && bme_init() == ESP_OK;
    if (!sensor_ok) ESP_LOGE(TAG, "no BME680/688/690");

    int     sel = 0, detail = -1, rg = 1;
    int64_t next = 0;
    bool    dirty = true;
    for (;;) {
        int64_t now = esp_timer_get_time();
        if (sensor_ok && now >= next) {
            next = now + INTERVAL_MS * 1000LL;
            measure();
            dirty = true;
        }
        if (dirty) {
            if (detail >= 0) draw_detail(detail, rg);
            else draw_dashboard(sel);
            dirty = false;
        }
        int64_t wait = (next - esp_timer_get_time()) / 1000;
        ukey_t  k;
        if (!ui_get_key(&k, wait < 10 ? 10 : wait > 1000 ? 1000 : (uint32_t)wait)) {
            if (wait > 1000) dirty = true;  // the running time in the header
            continue;
        }
        dirty   = true;
        int sym = ui_symbol_index(&k);
        if (detail >= 0) {
            if (ui_is_back(&k)) detail = -1;
            else if (sym >= 1 && sym <= 3) rg = sym - 1;
            else if (sym == 4) next_theme();
            else if (k.type == UK_NAV && k.nav == BSP_INPUT_NAVIGATION_KEY_RIGHT) detail = (detail + 1) % S_COUNT;
            else if (k.type == UK_NAV && k.nav == BSP_INPUT_NAVIGATION_KEY_LEFT) detail = (detail + S_COUNT - 1) % S_COUNT;
            continue;
        }
        if (ui_is_back(&k)) break;
        if (sym == 4) next_theme();
        if (sym == 5) calibrate();
        if (sym == 3) gfx_set_autorotate(!gfx_autorotate());  // this app turns with the badge, or not
        if (ui_is_enter(&k) && sensor_ok) detail = sel;
        if (k.type == UK_NAV) {
            if (k.nav == BSP_INPUT_NAVIGATION_KEY_LEFT || k.nav == BSP_INPUT_NAVIGATION_KEY_RIGHT) sel ^= 1;
            if (k.nav == BSP_INPUT_NAVIGATION_KEY_UP || k.nav == BSP_INPUT_NAVIGATION_KEY_DOWN) sel ^= 2;
        }
    }
    bsp_device_restart_to_launcher();
}
