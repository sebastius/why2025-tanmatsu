// Screen size per device: the WHY2025 badge (720x720) and the Tanmatsu (800x480).
#pragma once
#include "sdkconfig.h"

#if CONFIG_BSP_TARGET_TANMATSU
#define CC_TANMATSU 1
#define DEV_NAME    "Tanmatsu"  // in texts: "the " DEV_NAME
#define DEV_HOST    "tanmatsu"
#define GFX_W       800
#define GFX_H       480
#else
#define CC_TANMATSU 0
#define DEV_NAME    "badge"
#define DEV_HOST    "why2025-badge"
#define GFX_W       720
#define GFX_H       720
#endif

// This app's key for its own automatic rotation switch (NVS, at most 15 characters)
#define GFX_APP_ID "sshterm"
