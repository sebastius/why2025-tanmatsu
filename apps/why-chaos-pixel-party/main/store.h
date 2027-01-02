#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "app.h"

// Settings live in NVS namespace "cpc" (the launcher's own keys are never touched or erased).
void settings_defaults(settings_t* s);
void settings_load(settings_t* s);
void settings_save(const settings_t* s);
uint32_t store_device_id(void);  // stable per badge (from the factory MAC)

// Artwork in the internal FAT partition, mounted by the app at /int: /int/cpc/<venue>_<zone>.bin
bool store_mount(void);
bool store_load_zone(uint32_t venue_token, const char* zone, cpc_authority_t* out);
bool store_save_zone(uint32_t venue_token, const char* zone, const uint8_t* blob, size_t len);
void store_append_log(uint32_t venue_token, const char* zone, const cpc_event_t* ev, int n);
// After a restart: re-applies logged events newer than the snapshot. Returns how many.
int  store_replay_log(uint32_t venue_token, const char* zone, cpc_authority_t* a);
// After a snapshot is safely written, the log it contains is no longer needed.
void store_clear_log(uint32_t venue_token, const char* zone);
// Painter: last canvas seen per beacon zone, so the screen is not empty while reconnecting
bool store_load_view(uint32_t venue_token, const char* zone, cpc_canvas_t* out, uint32_t* last_seq);
void store_save_view(uint32_t venue_token, const char* zone, const cpc_canvas_t* c, uint32_t last_seq);
// Copies the beacon's last SAVED drawing (the snapshot file, exactly as saved; not the live canvas) to the SD
// card as /sd/cpc/<venue>_<zone>.cpcz, for the installer page's read-only "Current Drawing Status" view.
// Checks the snapshot (magic, CRC32) first. Never formats the card. Returns a short result text.
typedef enum { EXPORT_OK = 0, EXPORT_NO_SD, EXPORT_NO_SAVED, EXPORT_DAMAGED, EXPORT_WRITE_FAILED } export_result_t;
export_result_t store_export_snapshot(uint32_t venue_token, const char* zone, char* out_path, size_t n);

// Bluetooth start trace (/int/cpc/bt_trace.txt, one short line, overwritten at every step): after a crash or a
// hang, the next start can say where the previous one stopped.
void store_bt_trace(const char* line);
bool store_bt_trace_read(char* out, size_t n);
