// Settings and starred talks of the Fahrplan app, in the internal flash (/int/fahrplan).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STORE_DIR "/int/fahrplan"

// Time of day filter
enum { TIME_ALL = 0, TIME_UPCOMING, TIME_MORNING, TIME_AFTERNOON, TIME_EVENING, TIME_NIGHT, TIME_COUNT };

typedef struct {
    int  theme;        // UI theme, index in themes[]
    int  day;          // 0 = all days, else the day index of the Fahrplan (1..)
    char room[48];     // "" = all rooms
    char language[8];  // "" = all, else "en" or "de"
    char track[64];    // "" = all tracks
    int  time;         // TIME_*
} settings_t;

// A starred talk, with what it looked like when it was starred (or last seen): it stays in the list even
// when the talk leaves the Fahrplan, and a change of time or room is noticed.
typedef struct {
    char   guid[40];
    time_t start;
    char   room[48];
    char   title[160];
} star_t;

extern settings_t settings;
extern star_t*    stars;
extern int        stars_count;

bool store_init(void);  // mount /int, load everything
void settings_save(void);
void stars_save(void);

int  star_find(const char* guid);  // index in stars, or -1
void star_add(const char* guid, time_t start, const char* room, const char* title);
void star_remove(const char* guid);

#ifdef __cplusplus
}
#endif
