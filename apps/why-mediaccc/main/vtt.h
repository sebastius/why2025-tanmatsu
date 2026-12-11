#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int32_t start, end;  // ms
    char*   text;        // lines joined with '\n', tags removed
} cue_t;

typedef struct {
    cue_t* cues;
    int    n;
} vtt_t;

bool        vtt_parse(const char* data, vtt_t* v);  // WebVTT, cues sorted by start
const char* vtt_at(const vtt_t* v, int32_t ms);     // the text shown at ms, or NULL
void        vtt_free(vtt_t* v);

// Thumbnail cues ("x.thumbnails-03.jpg?xywh=160,0,160,90"): the sprite file name and the tile at ms
bool vtt_tile_at(const vtt_t* v, int32_t ms, char* file, int file_len, int* x, int* y, int* w, int* h);
