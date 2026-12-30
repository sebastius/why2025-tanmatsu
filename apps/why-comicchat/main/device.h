// Screen layout per device: the WHY2025 badge (720x720) and the Tanmatsu (800x480).
#pragma once
#include "sdkconfig.h"

#if CONFIG_BSP_TARGET_TANMATSU
#define CC_TANMATSU 1
#define CC_DEVICE   "Tanmatsu"
#define GFX_W       800
#define GFX_H       480
#define CC_SCALE    1.4f  // comic panels: 156x224 panel units -> 218x314 px
#define CC_PANELS   3     // panels side by side
#else
#define CC_TANMATSU 0
#define CC_DEVICE   "WHY2025 badge"
#define GFX_W       720
#define GFX_H       720
#define CC_SCALE    2.25f  // 351x504 px
#define CC_PANELS   2
#endif

// This app's key for its own automatic rotation switch (NVS, at most 15 characters)
#define GFX_APP_ID "comicchat"
