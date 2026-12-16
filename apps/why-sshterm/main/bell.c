// The terminal bell: a short beep on the speaker and/or a blink of the keyboard backlight, in a task of its own
// so the terminal does not wait for it.
#include "bell.h"
#include <math.h>
#include "bsp/audio.h"
#include "bsp/input.h"
#include "driver/i2s_std.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "store.h"

static volatile int pending;

static void beep(void) {
    i2s_chan_handle_t i2s = NULL;
    if (bsp_audio_get_i2s_handle(&i2s) != ESP_OK || !i2s) return;
    const int rate = 44100;
    bsp_audio_set_rate(rate);
    bsp_audio_set_amplifier(true);
    static int16_t buf[2 * 441];  // 10 ms
    float          phase = 0, step = 2 * (float)M_PI * 880 / rate;
    for (int block = 0; block < 8; block++) {  // 80 ms at 880 Hz, with a soft start and end
        for (int i = 0; i < 441; i++) {
            float env = block == 0 ? i / 441.0f : block == 7 ? 1 - i / 441.0f : 1;
            int16_t v = (int16_t)(sinf(phase) * 5000 * env);
            buf[2 * i] = buf[2 * i + 1] = v;
            phase += step;
            if (phase > 2 * M_PI) phase -= 2 * M_PI;
        }
        size_t written;
        i2s_channel_write(i2s, buf, sizeof(buf), &written, 100);
    }
    for (int i = 0; i < 2 * 441; i++) buf[i] = 0;
    size_t written;
    i2s_channel_write(i2s, buf, sizeof(buf), &written, 100);
    vTaskDelay(pdMS_TO_TICKS(60));
    bsp_audio_set_amplifier(false);
}

static void blink(void) {
    uint8_t before = 0;
    if (bsp_input_get_backlight_brightness(&before) != ESP_OK) return;
    bsp_input_set_backlight_brightness(before > 50 ? 0 : 100);
    vTaskDelay(pdMS_TO_TICKS(150));
    bsp_input_set_backlight_brightness(before);
}

static void bell_task(void* arg) {
    int how = pending;
    if (how & BELL_KBD) blink();
    if (how & BELL_BEEP) beep();
    pending = 0;
    vTaskDelete(NULL);
}

void bell_ring(int how) {
    how &= BELL_BEEP | BELL_KBD;
    if (!how || pending) return;
    pending = how;
    if (xTaskCreate(bell_task, "bell", 3072, NULL, 4, NULL) != pdPASS) pending = 0;
}
