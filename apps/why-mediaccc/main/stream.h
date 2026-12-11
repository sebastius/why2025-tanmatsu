#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "libavformat/avio.h"

// Where the demuxer reads from: a file on the SD card, or a URL that a task keeps fetching ahead into a ring buffer
typedef struct source source_t;

source_t*    source_open_file(const char* path);
source_t*    source_open_url(const char* url);
AVIOContext* source_avio(source_t* s);
int64_t      source_size(source_t* s);                         // -1 while unknown
void         source_status(source_t* s, int64_t* read_pos, int64_t* buffered_to, int* kbps, bool* stalled);
void         source_abort(source_t* s);                        // reads fail from now on (to stop the demuxer)
void         source_close(source_t* s);
