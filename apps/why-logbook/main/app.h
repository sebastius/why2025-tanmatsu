// The parts of the app: files, settings, screens, sync, screenshots
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "gfx.h"
#include "plat.h"

#define VERSION "0.1.0"

// ---- settings (settings.txt in the internal flash) ----

enum { VIEW_SPLIT, VIEW_SOURCE, VIEW_READ };
typedef struct {
    int  lang;                              // 0 English, 1 Dutch
    int  theme, accent, pattern, strength;  // see theme_apply()
    int  size, spacing;                     // text: px and percent
    int  smooth, numbers;
    int  view;                              // VIEW_*
    int  beside;                            // split side by side instead of above and below
    int  split;                             // percent of the first pane
    char read_font[40], source_font[40];
    int  dav_auto;
    char dav_url[200], dav_user[64], dav_pass[128];
} settings_t;
extern settings_t settings;

// ---- lang.c ----
const char* tr(const char* english) __attribute__((format_arg(1)));
#define _(s) tr(s)
extern const char* const lang_names[2];
const char* month_name(int month);      // from 0
const char* day_short(int from_monday);
void date_text(char* out, size_t size, const char* format, const struct tm* tm);

void settings_load(void);
void settings_save(void);
void settings_apply(void);  // theme and fonts
void settings_reset_look(void);

// ---- notes: journal/2025-08-09.md and notes/Anything.md, under plat_notes_dir() ----

#define PATH_MAX_ 200  // "notes/<name>.md"
typedef struct {
    char   path[PATH_MAX_];
    char   title[80];
    time_t mtime;
    bool   journal;
} note_t;
bool store_init(void);
int  store_scan(note_t** out);  // newest first; the caller frees it
bool store_valid(const char* path);                    // one of ours: nothing outside the two folders
bool store_exists(const char* path);
bool store_read(const char* path, char** out, int* len);  // the caller frees it
bool store_write(const char* path, const char* text, int len);
bool store_trash(const char* path);                    // to trash/
bool store_rename(const char* from, const char* to);
bool store_name(const char* title, char* path, size_t size);  // a free "notes/<title>.md"
void store_day(time_t day, char* path, size_t size);   // "journal/2025-08-09.md"
bool store_join(const char* path, char* out, size_t size);  // the full path

bool clock_ok(void);  // the clock is set (the WHY2025 badge has none that runs without power)

// ---- ui.c ----

typedef struct {
    const char* label[6];  // for K_CROSS .. K_DIAMOND; NULL = not used
} hints_t;
void ui_frame(const char* path, const char* title, const char* status, const hints_t* hints);  // all but the middle
void ui_show(void);
bool ui_key(key_ev_t* k, int timeout_ms);  // plat_key, and the keys that work everywhere (Ctrl + P)
bool ui_back(const key_ev_t* k);

typedef struct {
    const char* text;
    const char* detail;
} item_t;
// Returns K_ENTER, a symbol key from hints, or K_CROSS for back
int  ui_list(const char* path, const char* title, const item_t* items, int n, int* selected, const hints_t* hints,
             const char* empty);
bool ui_input(const char* title, const char* prompt, char* buf, int size, bool secret);
bool ui_confirm(const char* title, const char* question, const char* yes);
void ui_message(const char* title, const char* text);
void ui_toast(const char* text);  // in the header, for a moment
int  ui_edit_key(const key_ev_t* k, char* buf, int size);  // types k into buf; true when it changed

// ---- screens ----

void screen_home(void);
void screen_edit(const char* path, const char* start_text);
void screen_look(void);
void screen_sync(void);
bool screen_clock(void);  // ask for the date; false = not set

// ---- WebDAV (dav.c) ----

typedef struct {
    bool   running;
    bool   failed;
    char   message[120];
    time_t last;            // of the last complete sync, 0 = never
    int    sent, received, conflicts, removed;
} dav_status_t;
extern dav_status_t dav;
void dav_load(void);               // the time of the last sync
bool dav_configured(void);
void dav_sync_start(void);         // in the background; starts WiFi when needed
int  dav_waiting(void);            // notes changed since the last sync
void dav_set_open(const char* path);  // the note in the editor: left alone; NULL = none
bool dav_sync_now(void);           // the work itself (dav_sync_start runs it in a task)

// ---- screenshots (shot.c) ----

// PNG of the next picture shown, for other tasks than the app's own; the caller frees it
bool shot_png(uint8_t** out, size_t* len);
bool shot_save(char* name, size_t size);  // to screenshots/, name = the file's name
void shot_serial(void);                   // over the serial console, for tools/logbook_test.py
void shot_remember(void);                 // called with every picture
