#pragma once
#include <stdbool.h>

void        net_start(void);  // background: start the radio and connect to a saved network
bool        net_is_connected(void);
bool        net_wait_connected(int timeout_ms);
const char* net_status(void);  // short text for the header
