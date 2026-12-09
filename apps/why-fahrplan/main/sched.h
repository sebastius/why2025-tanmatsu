// The Fahrplan: downloaded from the congress API, kept as a file, read into memory.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCHED_URL "https://api.events.ccc.de/congress/2026/schedule.json"

typedef struct {
    const char* guid;
    const char* title;
    const char* subtitle;
    const char* room;
    const char* language;  // "en", "de", "en, de"
    const char* track;     // "" when none
    const char* type;      // Talk, live performance, ...
    const char* persons;   // names, comma separated
    const char* abstract;
    const char* description;
    const char* url;
    time_t      start, end;
    int         day;    // day index of the Fahrplan (1..)
    uint32_t    color;  // of the track, RGB888
} event_t;

typedef struct {
    const char* name;
    const char* hall;  // e.g. "Hall A4", or ""
} room_t;

typedef struct {
    const char* name;
    uint32_t    color;
} track_t;

typedef struct {
    int    index;
    time_t start, end;  // day_start .. day_end
    time_t date;        // midnight of the date
} day_t;

extern event_t* events;  // sorted by start, then room
extern int      events_count;
extern room_t   rooms[32];
extern int      rooms_count;
extern track_t  tracks[32];
extern int      tracks_count;
extern day_t    days[16];
extern int      days_count;
extern char     sched_version[96];
extern char     sched_title[96];

void sched_init(void);
bool sched_load(void);         // read the saved Fahrplan (main task); false when there is none or it is broken
const char* sched_dir(void);   // where the Fahrplan file is kept
int  sched_find(const char* guid);  // index in events, or -1
const room_t* sched_room(const char* name);

// Update check in the background: at start and on request.
typedef enum { UPD_IDLE, UPD_WAIT_WIFI, UPD_BUSY, UPD_NEW, UPD_SAME, UPD_FAILED, UPD_NO_WIFI } upd_state_t;
void        sched_update_start(void);    // start the background task (checks once right away)
void        sched_update_request(void);  // check again now
upd_state_t sched_update_state(void);
bool        sched_update_take_new(void);  // true once after a new Fahrplan was saved: call sched_load
const char* sched_update_error(void);

#ifdef __cplusplus
}
#endif
