// Wake-on-LAN: the magic packet (6 x 0xFF, 16 x the MAC address) as a UDP broadcast to port 9.
#pragma once
#include <stdbool.h>
#include "store.h"

bool wol_parse_mac(const char* text, unsigned char mac[6]);
bool wol_send(const char* mac, const char* broadcast);  // broadcast "" = 255.255.255.255
// Before connecting: if the host does not answer on its port, wake it and wait until it does (at most
// h->wol_wait seconds, Esc stops waiting).
void wol_wake(const host_t* h);
