// Screen size per device: the WHY2025 badge (720x720) and the Tanmatsu (800x480).
#pragma once
#ifndef HOST
#include "sdkconfig.h"
#endif

#if CONFIG_BSP_TARGET_TANMATSU || defined(HOST_TANMATSU)
#define ON_TANMATSU 1
#define GFX_W       800
#define GFX_H       480
#else
#define ON_TANMATSU 0
#define GFX_W       720
#define GFX_H       720
#endif

// Header and footer, as in the launcher
#define BAR_H 46
