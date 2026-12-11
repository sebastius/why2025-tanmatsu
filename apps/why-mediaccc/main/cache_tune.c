// The cache's automatic preload: on a miss in the PSRAM, it also fetches the next lines. The H.264 decoder and the
// picture copies read the PSRAM mostly in rows, so the next line is usually the one they need next. About 7% off
// the decoding time. It only helped when switched on from the core that decodes (the video task's), and flash
// operations switch it off again: the video task switches it on when it starts.
#include "cache_tune.h"
#include "esp32p4/rom/cache.h"
#include "esp_log.h"
#include "soc/cache_reg.h"
#include "soc/soc.h"

void cache_tune_report(void) {
    ESP_LOGI("cache", "autoload: L1 D %s, L2 %s (L2 ctrl 0x%08lx, L1D ctrl 0x%08lx)",
             REG_GET_BIT(CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG, CACHE_L1_DCACHE_AUTOLOAD_ENA) ? "on" : "off",
             REG_GET_BIT(CACHE_L2_CACHE_AUTOLOAD_CTRL_REG, CACHE_L2_CACHE_AUTOLOAD_ENA) ? "on" : "off",
             (unsigned long)REG_READ(CACHE_L2_CACHE_AUTOLOAD_CTRL_REG), (unsigned long)REG_READ(CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG));
}

void cache_tune_autoload(bool l1, bool l2) {
    struct l1_dcache_l2_autoload_config c = {
        .order   = 0,  // forwards
        .trigger = 0,  // on a miss
        .ena0    = 1,
        .addr0   = SOC_EXTRAM_LOW,
        .size0   = SOC_EXTRAM_SIZE,
    };
    Cache_Disable_L1_DCache_Autoload();
    Cache_Disable_L2_Cache_Autoload();
    if (l1) {
        Cache_Config_L1_DCache_Autoload(&c);
        Cache_Enable_L1_DCache_Autoload();
    }
    if (l2) {
        Cache_Config_L2_Cache_Autoload(&c);
        Cache_Enable_L2_Cache_Autoload();
    }
    cache_tune_report();
}

