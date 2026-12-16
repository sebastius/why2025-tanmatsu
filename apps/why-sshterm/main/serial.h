// Serial ports for terminal sessions (serial.c).
#pragma once
#include "store.h"

// USB serial adapters connected now, as "1: CH34x (1a86:7523)"; returns how many.
int serial_usb_list(char lines[][64], int max);

// The addon connector at the top of the badge: its pins and their ESP32-P4 GPIO numbers.
typedef struct {
    const char* label;
    int         gpio;
} top_pin_t;
static const top_pin_t serial_top_pins[] = {
    {"Addon GPIO0 (P4 GPIO7)", 7},  {"Addon GPIO1 (P4 GPIO5)", 5},  {"Addon GPIO2 (P4 GPIO3)", 3},
    {"Addon GPIO3 (P4 GPIO8)", 8},  {"Addon GPIO4 (P4 GPIO10)", 10},
};
#define SERIAL_TOP_PINS (int)(sizeof(serial_top_pins) / sizeof(serial_top_pins[0]))
