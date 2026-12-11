#pragma once
#include <stdbool.h>
#include <stdint.h>

#define API_BASE "https://api.media.ccc.de/public/"

typedef struct {
    char* slug;
    char* title;
    char* date;  // YYYY-MM-DD of the last release
    char* url;   // the API URL with its talks
} conf_t;

typedef struct {
    char  guid[40];
    char* title;
    char* subtitle;
    char* persons;  // comma separated
    char* desc;
    char* conf;     // conference title
    char* date;     // YYYY-MM-DD
    char* lang;     // original language, e.g. "deu"
    char* url;      // API URL of the talk (recordings)
    char* thumb_url;
    char* timeline_url;
    char* thumbs_url;  // WebVTT with the sprite tiles
    char* slug;
    int   duration;    // seconds
    int   views;
} event_t;

typedef struct {
    char    url[384];
    char    lang[24];  // "deu-eng": two audio tracks
    int     height;
    int     size_mb;
} rec_t;

typedef struct {
    bool  has_video;  // an MP4 the badge can play (720x576); else video is the HD one, audio only
    bool  hd_only;
    rec_t video;
    int   nsubs;
    rec_t subs[8];    // WebVTT subtitles
} recs_t;

void api_init(void);  // cJSON in PSRAM
int  api_conferences(conf_t** out);                      // newest first; count, or -1
int  api_events(const char* url, event_t** out, bool sort_by_date);  // a conference, recent, popular, search
bool api_recordings(const char* event_url, recs_t* r);
void api_free_conferences(conf_t* c, int n);
void api_free_events(event_t* e, int n);

// For downloaded talks: the talk as JSON and back
char* api_event_to_json(const event_t* e, const recs_t* r);
bool  api_event_from_json(const char* json, event_t* e, recs_t* r);
