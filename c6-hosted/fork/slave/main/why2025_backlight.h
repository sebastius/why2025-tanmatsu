#pragma once
// WHY2025 badge: display and keyboard backlight, see why2025_backlight.c
void why2025_backlight_init(void);   // first thing in app_main(): without it the screen is black
void why2025_backlight_start(void);  // after nvs_flash_init(): the saved brightness, and listen to the P4
