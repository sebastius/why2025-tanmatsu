// SPDX-License-Identifier: MIT
// The volume buttons in apps: the BSP turns the volume itself and keeps it where the launcher does
// (NVS system/speaker.volume, or hp.volume with headphones in), so every app has the same volume.
#pragma once
#include <stdbool.h>

void tanmatsu_volume_button(bool up);         // a press of volume up or down
void tanmatsu_volume_headphones(bool inside);  // the headphone jack: switch to its own volume
