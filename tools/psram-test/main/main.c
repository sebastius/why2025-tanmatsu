// PSRAM timing explorer for the WHY2025 badge (ESP32-P4, 32 MB AP hex PSRAM).
//
// Boots like a 200 MHz build (IDF's own tuning, 200 MHz latencies) but with the
// PSRAM out of the heap and without the boot memory test. Then, from internal
// RAM and flash only, it changes the PSRAM clock (MPLL / divider), the DQS phase
// and the delay lines itself, and tests the memory through the cache at every
// setting: an "eye" map per clock, then a long test of the middle of the eye.
// Output on the serial console (UART0, the side USB-C port).

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_cache.h"
#include "esp_private/rtc_clk.h"
#include "esp_private/periph_ctrl.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/mspi_ll.h"
#include "hal/psram_ctrlr_ll.h"
#include "soc/soc.h"

#define PSRAM_BASE   ((uint32_t*)SOC_EXTRAM_LOW)
#define EYE_BYTES    (256 * 1024)
#define DELAYS       31
#ifndef PSRAMTEST_EXPERIMENT
#define PSRAMTEST_EXPERIMENT 11
#endif

typedef struct {
    uint32_t mpll_mhz;
    uint32_t div;
} speed_t;

// PSRAM clock = MPLL / div. The MPLL goes in 20 MHz steps.
static const speed_t speeds[] = {
    {320, 4},  // 80 MHz, what the badge uses now
    {400, 4},  // 100 MHz, BadgeVMS tried this
    {400, 3},  // 133 MHz
    {320, 2},  // 160 MHz
    {340, 2},  // 170 MHz
    {360, 2},  // 180 MHz
    {380, 2},  // 190 MHz
    {400, 2},  // 200 MHz, the Tanmatsu
};

// The same table as IDF's tuning (mspi_timing_by_dqs.c): {dqs, data} delay.
static const uint8_t delay_table[DELAYS][2] = {
    {0, 15}, {0, 14}, {0, 13}, {0, 12}, {0, 11}, {0, 10}, {0, 9}, {0, 8}, {0, 7}, {0, 6}, {0, 5},
    {0, 4},  {0, 3},  {0, 2},  {0, 1},  {0, 0},  {1, 0},  {2, 0}, {3, 0}, {4, 0}, {5, 0}, {6, 0},
    {7, 0},  {8, 0},  {9, 0},  {10, 0}, {11, 0}, {12, 0}, {13, 0}, {14, 0}, {15, 0}};

static void set_clock(const speed_t* s) {
    portDISABLE_INTERRUPTS();
    rtc_clk_mpll_configure(40, s->mpll_mhz, false);
    PERIPH_RCC_ATOMIC() {
        psram_ctrlr_ll_set_bus_clock(PSRAM_CTRLR_LL_MSPI_ID_2, s->div);
        psram_ctrlr_ll_set_bus_clock(PSRAM_CTRLR_LL_MSPI_ID_3, s->div);
    }
    portENABLE_INTERRUPTS();
    esp_rom_delay_us(100);
}

static void set_timing(int phase, int delay) {
    portDISABLE_INTERRUPTS();
    mspi_timing_ll_set_dqs_phase(MSPI_LL_DQS_ID_0, (mspi_ll_dqs_phase_t)phase);
    mspi_timing_ll_set_dqs_phase(MSPI_LL_DQS_ID_1, (mspi_ll_dqs_phase_t)phase);
    for (int pin = 0; pin < MSPI_LL_PIN_MAX; pin++) {
        bool dqs = pin == MSPI_LL_PIN_DQS0 || pin == MSPI_LL_PIN_DQS1;
        mspi_timing_ll_set_delayline((mspi_ll_pin_t)pin, delay_table[delay][dqs ? 0 : 1]);
    }
    portENABLE_INTERRUPTS();
}

static inline uint32_t next(uint32_t* x) {
    uint32_t v = *x;
    v ^= v << 13;
    v ^= v >> 17;
    v ^= v << 5;
    return *x = v;
}

static void flush(void* p, size_t bytes) {
    esp_cache_msync(p, bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
}

// Writes a pseudo-random pattern, then its inverse, through the cache and reads
// both back from the PSRAM. Returns the number of wrong words.
static uint32_t test_region(uint32_t* p, size_t bytes, uint32_t seed, uint32_t* first_addr, uint32_t* first_xor) {
    size_t   words  = bytes / 4;
    uint32_t errors = 0;
    for (int inv = 0; inv < 2; inv++) {
        uint32_t x    = seed;
        uint32_t mask = inv ? 0xffffffff : 0;
        for (size_t i = 0; i < words; i++) {
            p[i] = next(&x) ^ mask;
        }
        flush(p, bytes);
        x = seed;
        for (size_t i = 0; i < words; i++) {
            uint32_t want = next(&x) ^ mask;
            uint32_t got  = p[i];
            if (got != want) {
                if (errors == 0 && first_addr) {
                    *first_addr = (uint32_t)&p[i];
                    *first_xor  = got ^ want;
                }
                errors++;
            }
        }
        flush(p, bytes);
    }
    return errors;
}

static int64_t bandwidth_read(uint32_t* p, size_t bytes) {
    flush(p, bytes);
    volatile uint32_t sum   = 0;
    int64_t           start = esp_timer_get_time();
    for (size_t i = 0; i < bytes / 4; i += 8) {
        sum += p[i];  // one word per 32 bytes: the cache line fills are what counts
    }
    return esp_timer_get_time() - start;
}

static int64_t bandwidth_write(uint32_t* p, size_t bytes) {
    flush(p, bytes);
    int64_t start = esp_timer_get_time();
    memset(p, 0x5a, bytes);
    flush(p, bytes);
    return esp_timer_get_time() - start;
}

static void read_tuning(int* phase, int* dqs, int* data) {
    *phase = REG_GET_FIELD(IOMUX_MSPI_PIN_PSRAM_DQS_0_PIN0_REG, IOMUX_MSPI_PIN_REG_PSRAM_DQS_0_PHASE);
    *dqs   = MSPI_IOMUX.psram_pin_group.dqs0.reg_psram_dqs_delay_90;
    *data  = MSPI_IOMUX.psram_pin_group.pin_group0[0].reg_psram_pin_dlc;
}


// ---- Experiment 2: which line fails at 200 MHz, and does its own delay help? ----

static uint32_t bit_hist[32];
static uint32_t read_errs, write_errs;

// Like test_region, but counts failing bits and tells a read error (right after
// a second read from PSRAM) from a write error (still wrong).
static uint32_t test_bits(uint32_t* p, size_t bytes, uint32_t seed) {
    size_t   words  = bytes / 4;
    uint32_t errors = 0;
    for (int inv = 0; inv < 2; inv++) {
        uint32_t x    = seed;
        uint32_t mask = inv ? 0xffffffff : 0;
        for (size_t i = 0; i < words; i++) p[i] = next(&x) ^ mask;
        flush(p, bytes);
        x = seed;
        for (size_t i = 0; i < words; i++) {
            uint32_t want = next(&x) ^ mask;
            uint32_t got  = p[i];
            if (got != want) {
                errors++;
                uint32_t d = got ^ want;
                for (int b = 0; b < 32; b++) if (d & (1u << b)) bit_hist[b]++;
                uint32_t* line = (uint32_t*)((uintptr_t)&p[i] & ~127u);
                flush(line, 128);
                if (p[i] == want) read_errs++; else write_errs++;
            }
        }
        flush(p, bytes);
    }
    return errors;
}

static void set_all(int phase, int dqs, int data) {
    portDISABLE_INTERRUPTS();
    mspi_timing_ll_set_dqs_phase(MSPI_LL_DQS_ID_0, (mspi_ll_dqs_phase_t)phase);
    mspi_timing_ll_set_dqs_phase(MSPI_LL_DQS_ID_1, (mspi_ll_dqs_phase_t)phase);
    for (int pin = 0; pin < MSPI_LL_PIN_MAX; pin++) {
        bool q = pin == MSPI_LL_PIN_DQS0 || pin == MSPI_LL_PIN_DQS1;
        mspi_timing_ll_set_delayline((mspi_ll_pin_t)pin, q ? dqs : data);
    }
    portENABLE_INTERRUPTS();
}

static const char* pin_names[MSPI_LL_PIN_MAX] = {"D0", "D1", "D2", "D3", "D4", "D5", "D6", "D7", "DQS0", "CLK",
                                                  "CS", "D8", "D9", "D10", "D11", "D12", "D13", "D14", "D15", "DQS1"};

static void experiment2(int phase0, int dqs0, int data0) {
    static const speed_t s200 = {400, 2};
    set_clock(&s200);
    set_all(phase0, dqs0, data0);
    memset(bit_hist, 0, sizeof(bit_hist));
    read_errs = write_errs = 0;
    uint32_t e = 0;
    for (int k = 0; k < 4; k++) e += test_bits(PSRAM_BASE, 8 * 1024 * 1024, 0xabc + k);
    printf("PSRAMTEST2 base phase %d dqs %d data %d: %u errors in 4x8 MB (read %u, write %u), bits:", phase0, dqs0,
           data0, (unsigned)e, (unsigned)read_errs, (unsigned)write_errs);
    for (int b = 0; b < 32; b++) if (bit_hist[b]) printf(" %d:%u", b, (unsigned)bit_hist[b]);
    printf("\n");

    for (int pin = 0; pin < MSPI_LL_PIN_MAX; pin++) {
        printf("PSRAMTEST2 %-4s", pin_names[pin]);
        for (int v = 0; v <= 15; v++) {
            set_all(phase0, dqs0, data0);
            portDISABLE_INTERRUPTS();
            mspi_timing_ll_set_delayline((mspi_ll_pin_t)pin, v);
            portENABLE_INTERRUPTS();
            memset(bit_hist, 0, sizeof(bit_hist));
            uint32_t err = test_bits(PSRAM_BASE, 4 * 1024 * 1024, 0x777 + v * 31 + pin);
            int top = -1; uint32_t topn = 0;
            for (int b = 0; b < 32; b++) if (bit_hist[b] > topn) { topn = bit_hist[b]; top = b; }
            if (err == 0) printf("      .");
            else printf(" %3u/%-2d", (unsigned)(err > 999 ? 999 : err), top);
        }
        printf("\n");
    }
    set_all(phase0, dqs0, data0);
}

// ---- Experiment 3: where do the write errors land? ----
#define MAXE 400
static uint32_t eaddr[MAXE], exor[MAXE], ewant[MAXE];
static int      ecount;

static uint32_t test_addrs(uint32_t* p, size_t bytes, uint32_t seed, bool inverse) {
    size_t   words = bytes / 4;
    uint32_t x = seed, mask = inverse ? 0xffffffff : 0, errors = 0;
    for (size_t i = 0; i < words; i++) p[i] = next(&x) ^ mask;
    flush(p, bytes);
    x = seed;
    for (size_t i = 0; i < words; i++) {
        uint32_t want = next(&x) ^ mask, got = p[i];
        if (got != want) {
            errors++;
            if (ecount < MAXE) { eaddr[ecount] = (uint32_t)&p[i]; exor[ecount] = got ^ want; ewant[ecount] = want; ecount++; }
        }
    }
    flush(p, bytes);
    return errors;
}

static void experiment3(void) {
    static const speed_t s200 = {400, 2};
    set_clock(&s200);
    for (int run = 0; run < 2; run++) {
        ecount = 0;
        uint32_t e = 0;
        for (int k = 0; k < 4; k++) e += test_addrs(PSRAM_BASE, 8 * 1024 * 1024, 0x5eed + k, k & 1);
        uint32_t page_off[32] = {0}, in_line[16] = {0}, up = 0;
        for (int i = 0; i < ecount; i++) {
            page_off[(eaddr[i] & 0x7ff) >> 6]++;
            in_line[(eaddr[i] & 0x3f) >> 2]++;
            if (ewant[i] & exor[i]) up++; // wanted 1, got 0
        }
        printf("PSRAMTEST3 run %d: %u errors (first %d kept), wanted-1-got-0 %u\n", run, (unsigned)e, ecount, (unsigned)up);
        printf("PSRAMTEST3 by 64-byte block of the 2 KB page:");
        for (int i = 0; i < 32; i++) printf(" %u", (unsigned)page_off[i]);
        printf("\nPSRAMTEST3 by word in the 64-byte block:");
        for (int i = 0; i < 16; i++) printf(" %u", (unsigned)in_line[i]);
        printf("\nPSRAMTEST3 first addresses:");
        for (int i = 0; i < ecount && i < 24; i++) printf(" %08x/%08x", (unsigned)eaddr[i], (unsigned)exor[i]);
        printf("\n");
    }
}

// ---- Experiment 4: weak cells, supply voltage, and a 160 MHz soak ----
#include "hal/ldo_ll.h"

static void set_psram_ldo(int mv) {
    uint8_t dref, mul;
    bool    rail;
    ldo_ll_voltage_to_dref_mul(LDO_ID2UNIT(2), mv, &dref, &mul, &rail);
    portDISABLE_INTERRUPTS();
    ldo_ll_adjust_voltage(LDO_ID2UNIT(2), dref, mul, rail);
    portENABLE_INTERRUPTS();
    vTaskDelay(pdMS_TO_TICKS(20));
}

static uint32_t ones_test(uint32_t* p, size_t bytes, uint32_t* list, int* n, int max) {
    size_t words = bytes / 4; uint32_t errors = 0;
    for (size_t i = 0; i < words; i++) p[i] = 0xffffffff;
    flush(p, bytes);
    for (size_t i = 0; i < words; i++) {
        if (p[i] != 0xffffffff) { errors++; if (*n < max) list[(*n)++] = (uint32_t)&p[i]; }
    }
    flush(p, bytes);
    return errors;
}

static void experiment4(size_t size) {
    static const speed_t s200 = {400, 2}, s160 = {320, 2}, s170 = {340, 2};
    set_clock(&s200);

    // a) all ones, three times: the same cells?
    static uint32_t l0[MAXE], l1[MAXE];
    int n0 = 0, n1 = 0;
    uint32_t e0 = ones_test(PSRAM_BASE, size, l0, &n0, MAXE);
    for (int r = 1; r < 3; r++) {
        n1 = 0;
        uint32_t e1 = ones_test(PSRAM_BASE, size, l1, &n1, MAXE);
        int same = 0;
        for (int i = 0; i < n1; i++) for (int j = 0; j < n0; j++) if (l1[i] == l0[j]) { same++; break; }
        printf("PSRAMTEST4 ones run %d: %u errors (run 0: %u), %d of the first %d also failed in run 0\n", r,
               (unsigned)e1, (unsigned)e0, same, n1);
    }
    printf("PSRAMTEST4 ones run 0 addresses:");
    for (int i = 0; i < n0 && i < 16; i++) printf(" %08x", (unsigned)l0[i]);
    printf("\n");

    // b) supply voltage at 200 MHz
    static const int mvs[] = {1750, 1800, 1850, 1900, 1950, 1800};
    for (size_t v = 0; v < sizeof(mvs) / sizeof(mvs[0]); v++) {
        set_psram_ldo(mvs[v]);
        uint32_t e = 0;
        for (int k = 0; k < 4; k++) e += test_region(PSRAM_BASE, 8 * 1024 * 1024, 0x900d + k, NULL, NULL);
        printf("PSRAMTEST4 200 MHz at %d mV: %u errors in 4x8 MB\n", mvs[v], (unsigned)e);
    }
    set_psram_ldo(1800);

    // c) soak: 170 MHz once, then 160 MHz for a long time
    set_clock(&s170);
    uint32_t e170 = 0;
    for (int pass = 0; pass < 5; pass++)
        for (size_t off = 0; off < size; off += 1024 * 1024)
            e170 += test_region(PSRAM_BASE + off / 4, 1024 * 1024, 0x170 + pass * 7919 + off, NULL, NULL);
    printf("PSRAMTEST4 170 MHz: %u errors in 5x%u MB\n", (unsigned)e170, (unsigned)(size >> 20));
    set_clock(&s160);
    int64_t t0 = esp_timer_get_time();
    uint32_t e160 = 0, passes = 0, ones160 = 0;
    while (esp_timer_get_time() - t0 < 180LL * 1000000) {
        for (size_t off = 0; off < size; off += 1024 * 1024)
            e160 += test_region(PSRAM_BASE + off / 4, 1024 * 1024, 0x160 + passes * 104729 + off, NULL, NULL);
        int n = 0;
        ones160 += ones_test(PSRAM_BASE, size, l1, &n, 0);
        passes++;
        printf("PSRAMTEST4 160 MHz soak: pass %u, %u errors, %u in all-ones\n", (unsigned)passes, (unsigned)e160,
               (unsigned)ones160);
    }
}

// ---- Experiment 5: ECC on (build with CONFIG_SPIRAM_ECC_ENABLE): 200 and 160 MHz ----
static void experiment5(size_t size) {
    static const speed_t sp[] = {{400, 2}, {320, 2}, {320, 4}};
    for (int i = 0; i < 3; i++) {
        set_clock(&sp[i]);
        uint32_t total = 0;
        int64_t  t0    = esp_timer_get_time();
        int      passes = 0;
        while (esp_timer_get_time() - t0 < 40LL * 1000000) {
            for (size_t off = 0; off + 1024 * 1024 <= size; off += 1024 * 1024)
                total += test_region(PSRAM_BASE + off / 4, 1024 * 1024, 0xecc + passes * 7907 + off, NULL, NULL);
            passes++;
        }
        int64_t rd = bandwidth_read(PSRAM_BASE, 8 * 1024 * 1024);
        int64_t wr = bandwidth_write(PSRAM_BASE, 8 * 1024 * 1024);
        printf("PSRAMTEST5 ECC %u MHz: %u errors in %dx%u MB, read %u MB/s, write %u MB/s\n",
               (unsigned)(sp[i].mpll_mhz / sp[i].div), (unsigned)total, passes, (unsigned)(size >> 20),
               (unsigned)(8000000 / rd), (unsigned)(8000000 / wr));
    }
}

// ---- Experiment 6: corrected ECC errors per clock (build with ECC) ----
#include "soc/spi_mem_s_reg.h"

static uint32_t ecc_take(void) {
    uint32_t n = REG_GET_FIELD(SPI_MEM_S_ECC_CTRL_REG, SPI_MEM_S_ECC_ERR_CNT);
    REG_WRITE(SPI_MEM_S_INT_CLR_REG, SPI_MEM_S_ECC_ERR_INT_CLR);
    return n;
}

static void experiment6(size_t size) {
    REG_SET_BIT(SPI_MEM_S_SMEM_ECC_CTRL_REG, SPI_MEM_S_SMEM_ECC_ERR_INT_EN);  // count; the interrupt stays off
    static const speed_t sp[] = {{400, 2}, {380, 2}, {360, 2}, {340, 2}, {320, 2}, {300, 2}};
    for (int i = 0; i < 6; i++) {
        set_clock(&sp[i]);
        uint32_t total = 0, corrected = 0, sat = 0, bits[128 / 8] = {0};
        int      passes = 0;
        int64_t  t0     = esp_timer_get_time();
        ecc_take();
        while (esp_timer_get_time() - t0 < 20LL * 1000000) {
            for (size_t off = 0; off + 1024 * 1024 <= size; off += 1024 * 1024) {
                total += test_region(PSRAM_BASE + off / 4, 1024 * 1024, 0xe6 + passes * 7907 + off, NULL, NULL);
                uint32_t b = REG_GET_FIELD(SPI_MEM_S_ECC_CTRL_REG, SPI_MEM_S_ECC_ERR_BITS);
                uint32_t n = ecc_take();
                if (n) bits[b / 8]++;
                if (n >= 63) sat++;
                corrected += n;
            }
            passes++;
        }
        printf("PSRAMTEST6 ECC %u MHz: %u uncorrected, %u corrected (%u MB chunks saturated) in %dx%u MB; error byte:",
               (unsigned)(sp[i].mpll_mhz / sp[i].div), (unsigned)total, (unsigned)corrected, (unsigned)sat, passes,
               (unsigned)(size >> 20));
        for (int k = 0; k < 16; k++) if (bits[k]) printf(" %d:%u", k, (unsigned)bits[k]);
        printf("\n");
    }
}

// ---- Experiment 7: 150 and 160 MHz without ECC: soak, speed, chip temperature ----
#include "driver/temperature_sensor.h"

static void experiment7(size_t size) {
    temperature_sensor_handle_t ts = NULL;
    temperature_sensor_config_t tc = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
    if (temperature_sensor_install(&tc, &ts) == ESP_OK) temperature_sensor_enable(ts);
    static const speed_t sp[] = {{300, 2}, {320, 2}, {300, 2}, {320, 2}};
    for (int i = 0; i < 4; i++) {
        set_clock(&sp[i]);
        uint32_t total = 0;
        int      passes = 0;
        int64_t  t0     = esp_timer_get_time();
        while (esp_timer_get_time() - t0 < 60LL * 1000000) {
            for (size_t off = 0; off < size; off += 1024 * 1024)
                total += test_region(PSRAM_BASE + off / 4, 1024 * 1024, 0x77 + passes * 7907 + off + i, NULL, NULL);
            passes++;
        }
        int64_t rd = bandwidth_read(PSRAM_BASE, 8 * 1024 * 1024);
        int64_t wr = bandwidth_write(PSRAM_BASE, 8 * 1024 * 1024);
        float t = 0;
        if (ts) temperature_sensor_get_celsius(ts, &t);
        printf("PSRAMTEST7 %u MHz: %u errors in %dx%u MB, read %u MB/s, write %u MB/s, chip %d C\n",
               (unsigned)(sp[i].mpll_mhz / sp[i].div), (unsigned)total, passes, (unsigned)(size >> 20),
               (unsigned)(8000000 / rd), (unsigned)(8000000 / wr), (int)t);
    }
}

// ---- Experiment 8: errors per clock from 160 MHz down, with the failing bits and columns ----
static void experiment8(size_t size) {
    temperature_sensor_handle_t ts = NULL;
    temperature_sensor_config_t tc = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
    if (temperature_sensor_install(&tc, &ts) == ESP_OK) temperature_sensor_enable(ts);
    static const speed_t sp[] = {{400, 2}, {320, 2}, {300, 2}, {280, 2}, {260, 2}, {240, 2}, {400, 4}, {300, 2}};
    for (int i = 0; i < (int)(sizeof(sp) / sizeof(sp[0])); i++) {
        set_clock(&sp[i]);
        uint32_t total = 0, up = 0, bits[32] = {0}, col[32] = {0};
        int      passes = 0;
        int64_t  t0     = esp_timer_get_time();
        while (esp_timer_get_time() - t0 < 25LL * 1000000) {
            for (size_t off = 0; off < size; off += 1024 * 1024) {
                ecount = 0;
                total += test_addrs(PSRAM_BASE + off / 4, 1024 * 1024, 0x88 + passes * 7907 + off + i, passes & 1);
                for (int k = 0; k < ecount; k++) {
                    for (int b = 0; b < 32; b++) bits[b] += (exor[k] >> b) & 1;
                    col[(eaddr[k] & 0x7ff) >> 6]++;
                    if (ewant[k] & exor[k]) up++;
                }
            }
            passes++;
        }
        float c = 0;
        if (ts) temperature_sensor_get_celsius(ts, &c);
        printf("PSRAMTEST8 %u MHz: %u errors in %dx%u MB, chip %d C, 1->0 %u; bits", (unsigned)(sp[i].mpll_mhz / sp[i].div),
               (unsigned)total, passes, (unsigned)(size >> 20), (int)c, (unsigned)up);
        for (int b = 0; b < 32; b++) if (bits[b]) printf(" %d:%u", b, (unsigned)bits[b]);
        printf("; column");
        for (int b = 0; b < 32; b++) if (col[b]) printf(" %x:%u", b << 6, (unsigned)col[b]);
        printf("\n");
    }
}

// ---- Experiment 9: writes by DMA instead of by the CPU's cache, per clock and burst size ----
#include "esp_async_memcpy.h"
#include "esp_heap_caps.h"
#include "freertos/semphr.h"

#define DMA_CHUNK (32 * 1024)

static bool dma_done(async_memcpy_handle_t h, async_memcpy_event_t* e, void* arg) {
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR((SemaphoreHandle_t)arg, &woken);
    return woken;
}

static void experiment9(size_t size) {
    uint32_t*         src  = heap_caps_aligned_alloc(128, DMA_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    if (!src || !done) {
        printf("PSRAMTEST9 no memory\n");
        return;
    }
    static const speed_t sp[]     = {{400, 2}, {320, 2}, {300, 2}, {280, 2}, {260, 2}, {240, 2}, {400, 4}};
    static const int     bursts[] = {16, 32, 64, 128};
    for (int axi = 0; axi < 2; axi++) {
        for (int b = 0; b < 4; b++) {
            async_memcpy_config_t cfg = ASYNC_MEMCPY_DEFAULT_CONFIG();
            cfg.dma_burst_size        = bursts[b];
            async_memcpy_handle_t h   = NULL;
            esp_err_t res = axi ? esp_async_memcpy_install_gdma_axi(&cfg, &h) : esp_async_memcpy_install_gdma_ahb(&cfg, &h);
            if (res != ESP_OK) {
                printf("PSRAMTEST9 %s burst %d: not possible (%x)\n", axi ? "AXI" : "AHB", bursts[b], res);
                continue;
            }
            for (int i = 0; i < (int)(sizeof(sp) / sizeof(sp[0])); i++) {
                set_clock(&sp[i]);
                uint32_t total = 0, bits[32] = {0}, col[32] = {0}, lo = 0xffffffff, hi = 0, bad = 0;
                int64_t  t0     = esp_timer_get_time();
                int      passes = 0;
                for (; passes < 3 || esp_timer_get_time() - t0 < 4LL * 1000000; passes++) {
                    for (size_t off = 0; off < size; off += DMA_CHUNK) {
                        uint32_t* dst  = PSRAM_BASE + off / 4;
                        uint32_t  seed = 0x99 + passes * 7907 + off + i, x = seed;
                        for (int k = 0; k < DMA_CHUNK / 4; k++) src[k] = next(&x);
                        if (esp_async_memcpy(h, dst, src, DMA_CHUNK, dma_done, done) != ESP_OK ||
                            xSemaphoreTake(done, pdMS_TO_TICKS(1000)) != pdTRUE) {
                            bad++;
                            continue;
                        }
                        esp_cache_msync(dst, DMA_CHUNK, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
                        for (int k = 0; k < DMA_CHUNK / 4; k++) {
                            uint32_t d = dst[k] ^ src[k];
                            if (!d) continue;
                            total++;
                            for (int c = 0; c < 32; c++) bits[c] += (d >> c) & 1;
                            uint32_t a = (uint32_t)&dst[k] - (uint32_t)PSRAM_BASE;
                            col[(a & 0x7ff) >> 6]++;
                            if (a < lo) lo = a;
                            if (a > hi) hi = a;
                        }
                    }
                }
                printf("PSRAMTEST9 %s burst %d, %u MHz: %u errors in %dx32 MB", axi ? "AXI" : "AHB", bursts[b],
                       (unsigned)(sp[i].mpll_mhz / sp[i].div), (unsigned)total, passes);
                if (bad) printf(", %u transfers failed", (unsigned)bad);
                if (total) {
                    printf(", %x..%x; bits", (unsigned)lo, (unsigned)hi);
                    for (int c = 0; c < 32; c++) if (bits[c]) printf(" %d:%u", c, (unsigned)bits[c]);
                    printf("; column");
                    for (int c = 0; c < 32; c++) if (col[c]) printf(" %x:%u", c << 6, (unsigned)col[c]);
                }
                printf("\n");
            }
            esp_async_memcpy_uninstall(h);
        }
    }
}

// ---- Experiment 10: long soak of DMA writes (AHB, as the SD card's) to the weak area, 2-5 MB ----
static void experiment10(void) {
    uint32_t*         src  = heap_caps_aligned_alloc(128, DMA_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    async_memcpy_config_t cfg = ASYNC_MEMCPY_DEFAULT_CONFIG();
    cfg.dma_burst_size        = 64;
    async_memcpy_handle_t h   = NULL;
    if (!src || !done || esp_async_memcpy_install_gdma_ahb(&cfg, &h) != ESP_OK) return;
    static const speed_t sp[] = {{300, 2}, {280, 2}, {260, 2}, {240, 2}};
    for (int i = 0; i < 4; i++) {
        set_clock(&sp[i]);
        uint32_t total = 0, bad = 0, mb = 0, x = 0x1010 + i;
        int64_t  t0 = esp_timer_get_time(), limit = (i == 0 ? 20LL : 75LL) * 1000000;
        while (esp_timer_get_time() - t0 < limit) {
            for (size_t off = 2 << 20; off < 5 << 20; off += DMA_CHUNK) {
                uint32_t* dst = PSRAM_BASE + off / 4;
                for (int k = 0; k < DMA_CHUNK / 4; k++) src[k] = next(&x);
                if (esp_async_memcpy(h, dst, src, DMA_CHUNK, dma_done, done) != ESP_OK ||
                    xSemaphoreTake(done, pdMS_TO_TICKS(1000)) != pdTRUE) {
                    bad++;
                    continue;
                }
                esp_cache_msync(dst, DMA_CHUNK, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
                for (int k = 0; k < DMA_CHUNK / 4; k++) total += dst[k] != src[k];
            }
            mb += 3;
        }
        printf("PSRAMTEST10 AHB DMA to 2-5 MB, %u MHz: %u errors in %u MB (%u transfers failed)\n",
               (unsigned)(sp[i].mpll_mhz / sp[i].div), (unsigned)total, (unsigned)mb, (unsigned)bad);
    }
}

// ---- Experiment 11: is this chip good? CPU and DMA writes to all of the PSRAM, per clock, with a verdict ----
#include "esp_chip_info.h"
#include "esp_mac.h"

static void experiment11(size_t size) {
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_BASE);
    // Only the last two bytes of the MAC: enough to tell boards apart in the results.
    printf("PSRAMTEST11 ESP32-P4 rev v%d.%d, board %02x%02x, %u MB\n", chip.revision / 100, chip.revision % 100, mac[4],
           mac[5], (unsigned)(size >> 20));
    uint32_t*             src  = heap_caps_aligned_alloc(128, DMA_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    SemaphoreHandle_t     done = xSemaphoreCreateBinary();
    async_memcpy_config_t cfg  = ASYNC_MEMCPY_DEFAULT_CONFIG();
    cfg.dma_burst_size         = 64;
    async_memcpy_handle_t h    = NULL;
    if (!src || !done || esp_async_memcpy_install_gdma_ahb(&cfg, &h) != ESP_OK) {
        printf("PSRAMTEST11 no DMA\n");
        return;
    }
    static const speed_t sp[] = {{400, 2}, {360, 2}, {320, 2}, {300, 2}, {280, 2}, {260, 2}, {240, 2}};
    unsigned             good = 0;
    for (int i = 0; i < (int)(sizeof(sp) / sizeof(sp[0])); i++) {
        unsigned mhz = sp[i].mpll_mhz / sp[i].div;
        set_clock(&sp[i]);
        uint32_t cpu = 0, dma = 0, bad = 0, bits[32] = {0}, col[32] = {0}, lo = 0xffffffff, hi = 0;
        for (int pass = 0; pass < 4; pass++) {
            for (size_t off = 0; off < size; off += 1024 * 1024)
                cpu += test_region(PSRAM_BASE + off / 4, 1024 * 1024, 0x11 + pass * 7907 + off + i, NULL, NULL);
        }
        for (int pass = 0; pass < 10; pass++) {
            for (size_t off = 0; off < size; off += DMA_CHUNK) {
                uint32_t* dst = PSRAM_BASE + off / 4;
                uint32_t  x   = 0x1234 + pass * 7907 + off + i;
                for (int k = 0; k < DMA_CHUNK / 4; k++) src[k] = next(&x);
                if (esp_async_memcpy(h, dst, src, DMA_CHUNK, dma_done, done) != ESP_OK ||
                    xSemaphoreTake(done, pdMS_TO_TICKS(1000)) != pdTRUE) {
                    bad++;
                    continue;
                }
                esp_cache_msync(dst, DMA_CHUNK, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
                for (int k = 0; k < DMA_CHUNK / 4; k++) {
                    uint32_t d = dst[k] ^ src[k];
                    if (!d) continue;
                    dma++;
                    for (int c = 0; c < 32; c++) bits[c] += (d >> c) & 1;
                    uint32_t a = (uint32_t)&dst[k] - (uint32_t)PSRAM_BASE;
                    col[(a & 0x7ff) >> 6]++;
                    if (a < lo) lo = a;
                    if (a > hi) hi = a;
                }
            }
        }
        bool ok = !cpu && !dma && !bad;
        printf("PSRAMTEST11 %u MHz: %s, CPU %u errors in 8x32 MB, DMA %u in 10x32 MB", mhz, ok ? "good" : "BAD", (unsigned)cpu,
               (unsigned)dma);
        if (bad) printf(", %u transfers failed", (unsigned)bad);
        if (dma) {
            printf(", at %x..%x; bits", (unsigned)lo, (unsigned)hi);
            for (int c = 0; c < 32; c++) if (bits[c]) printf(" %d:%u", c, (unsigned)bits[c]);
            printf("; column");
            for (int c = 0; c < 32; c++) if (col[c]) printf(" %x:%u", c << 6, (unsigned)col[c]);
        }
        printf("\n");
        if (!ok) good = 0;
        else if (!good) good = mhz;
    }
    if (good) printf("PSRAMTEST11 verdict: no errors from %u MHz down\n", good);
    else printf("PSRAMTEST11 verdict: errors even at the lowest clock\n");
}

void app_main(void) {
    vTaskDelay(pdMS_TO_TICKS(500));
    size_t size = esp_psram_get_size();
    int    phase0, dqs0, data0;
    read_tuning(&phase0, &dqs0, &data0);
    printf("\nPSRAMTEST start: %u MB, IDF 200 MHz tuning: phase %d, dqs delay %d, data delay %d\n",
           (unsigned)(size >> 20), phase0, dqs0, data0);

#if PSRAMTEST_EXPERIMENT == 11
    experiment11(size);
    printf("PSRAMTEST done\n");
    for (;;) vTaskDelay(portMAX_DELAY);
#endif
#if PSRAMTEST_EXPERIMENT == 10
    experiment10();
    printf("PSRAMTEST done\n");
    for (;;) vTaskDelay(portMAX_DELAY);
#endif
#if PSRAMTEST_EXPERIMENT == 9
    experiment9(size);
    printf("PSRAMTEST done\n");
    for (;;) vTaskDelay(portMAX_DELAY);
#endif
#if PSRAMTEST_EXPERIMENT == 8
    experiment8(size);
    printf("PSRAMTEST done\n");
    for (;;) vTaskDelay(portMAX_DELAY);
#endif
#if PSRAMTEST_EXPERIMENT == 7
    experiment7(size);
    printf("PSRAMTEST done\n");
    for (;;) vTaskDelay(portMAX_DELAY);
#endif
#if PSRAMTEST_EXPERIMENT == 6
    experiment6(size);
    printf("PSRAMTEST done\n");
    for (;;) vTaskDelay(portMAX_DELAY);
#endif
#if PSRAMTEST_EXPERIMENT == 5
    experiment5(size);
    printf("PSRAMTEST done\n");
    for (;;) vTaskDelay(portMAX_DELAY);
#endif
#if PSRAMTEST_EXPERIMENT == 4
    experiment4(size);
    printf("PSRAMTEST done\n");
    for (;;) vTaskDelay(portMAX_DELAY);
#endif
#if PSRAMTEST_EXPERIMENT == 3
    experiment3();
    printf("PSRAMTEST done\n");
    for (;;) vTaskDelay(portMAX_DELAY);
#endif
#if PSRAMTEST_EXPERIMENT == 2
    experiment2(phase0, dqs0, data0);
    printf("PSRAMTEST done\n");
    for (;;) vTaskDelay(portMAX_DELAY);
#endif
    for (size_t s = 0; s < sizeof(speeds) / sizeof(speeds[0]); s++) {
        const speed_t* sp  = &speeds[s];
        uint32_t       mhz = sp->mpll_mhz / sp->div;
        set_clock(sp);

        // Eye map: one row per DQS phase, one column per delay setting.
        int best_phase = -1, best_start = 0, best_len = 0;
        for (int ph = 0; ph < 4; ph++) {
            char row[DELAYS + 1];
            int  run = 0;
            for (int d = 0; d < DELAYS; d++) {
                set_timing(ph, d);
                uint32_t e = test_region(PSRAM_BASE, EYE_BYTES, 0x1234567u + d * 77 + ph, NULL, NULL);
                row[d]     = e == 0 ? '.' : (e < 10 ? '0' + e : (e < 1000 ? 'x' : 'X'));
                if (e == 0) {
                    run++;
                    if (run > best_len) {
                        best_len   = run;
                        best_start = d - run + 1;
                        best_phase = ph;
                    }
                } else {
                    run = 0;
                }
            }
            row[DELAYS] = 0;
            printf("PSRAMTEST %3" PRIu32 " MHz phase %d |%s|\n", mhz, ph, row);
        }

        if (best_phase < 0) {
            printf("PSRAMTEST %3" PRIu32 " MHz: no working setting\n", mhz);
            continue;
        }
        int mid = best_start + best_len / 2;
        set_timing(best_phase, mid);

        // Long test of the middle of the widest eye: all of the PSRAM, three passes.
        uint32_t total = 0, first_addr = 0, first_xor = 0;
        int64_t  t0    = esp_timer_get_time();
        for (int pass = 0; pass < 3; pass++) {
            for (size_t off = 0; off < size; off += 1024 * 1024) {
                uint32_t fa = 0, fx = 0;
                uint32_t e  = test_region(PSRAM_BASE + off / 4, 1024 * 1024, 0xc0ffee + pass * 1000003u + off, &fa, &fx);
                if (e && total == 0) {
                    first_addr = fa;
                    first_xor  = fx;
                }
                total += e;
            }
        }
        int64_t rd = bandwidth_read(PSRAM_BASE, 8 * 1024 * 1024);
        int64_t wr = bandwidth_write(PSRAM_BASE, 8 * 1024 * 1024);
        printf("PSRAMTEST %3" PRIu32 " MHz: eye phase %d delays %d..%d (%d wide), middle %d (dqs %u data %u): "
               "%" PRIu32 " errors in 3x%u MB (%u s), first @%08" PRIx32 " xor %08" PRIx32
               ", read %u MB/s, write %u MB/s\n",
               mhz, best_phase, best_start, best_start + best_len - 1, best_len, mid, delay_table[mid][0],
               delay_table[mid][1], total, (unsigned)(size >> 20), (unsigned)((esp_timer_get_time() - t0) / 1000000),
               first_addr, first_xor, (unsigned)(8000000 / rd), (unsigned)(8000000 / wr));
    }
    printf("PSRAMTEST done\n");
    for (;;) {
        vTaskDelay(portMAX_DELAY);
    }
}
