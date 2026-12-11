// Autotest only: a sampling profiler. A timer interrupt on one core records the interrupted program counter.
#ifdef MEDIACCC_AUTOTEST
#include "driver/gptimer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "riscv/csr.h"

#define PROF_N 16384
static uint32_t*        prof_pc;
static volatile int     prof_n;
static volatile bool    prof_on;
static gptimer_handle_t prof_timer;

static bool IRAM_ATTR prof_isr(gptimer_handle_t t, const gptimer_alarm_event_data_t* e, void* arg) {
    if (prof_on && prof_n < PROF_N) prof_pc[prof_n++] = RV_READ_CSR(mepc);
    return false;
}

static void prof_setup(void* arg) {
    gptimer_config_t c = {.clk_src = GPTIMER_CLK_SRC_DEFAULT, .direction = GPTIMER_COUNT_UP, .resolution_hz = 1000000};
    gptimer_new_timer(&c, &prof_timer);
    gptimer_event_callbacks_t cb = {.on_alarm = prof_isr};
    gptimer_register_event_callbacks(prof_timer, &cb, NULL);  // the interrupt goes to this core
    gptimer_alarm_config_t a = {.alarm_count = 499, .reload_count = 0, .flags.auto_reload_on_alarm = true};
    gptimer_set_alarm_action(prof_timer, &a);
    gptimer_enable(prof_timer);
    gptimer_start(prof_timer);
    xSemaphoreGive((SemaphoreHandle_t)arg);
    vTaskDelete(NULL);
}

void prof_start(int core) {
    if (!prof_pc) prof_pc = heap_caps_malloc(PROF_N * 4, MALLOC_CAP_SPIRAM);
    if (!prof_timer) {
        SemaphoreHandle_t s = xSemaphoreCreateBinary();
        xTaskCreatePinnedToCore(prof_setup, "prof", 4096, s, 10, NULL, core);
        xSemaphoreTake(s, portMAX_DELAY);
        vSemaphoreDelete(s);
    }
    prof_n  = 0;
    prof_on = true;
}

// Prints the samples as "prof: <pc> <pc> ..." lines, for addr2line on the host
void prof_stop(const char* name) {
    prof_on = false;
    ESP_LOGI("prof", "%s: %d samples", name, prof_n);
    char line[256];
    for (int i = 0; i < prof_n;) {
        int o = 0;
        for (int k = 0; k < 24 && i < prof_n; k++, i++) o += snprintf(line + o, sizeof(line) - o, " %08lx", (unsigned long)prof_pc[i]);
        printf("prof:%s\n", line);
        if (i % 480 == 0) vTaskDelay(1);
    }
    ESP_LOGI("prof", "%s: end", name);
}
#endif
