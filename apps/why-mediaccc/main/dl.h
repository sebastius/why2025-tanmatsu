#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "api.h"

#define DL_ROOT "/sd/mediaccc"

typedef enum { DL_NONE, DL_QUEUED, DL_ACTIVE, DL_PARTIAL, DL_DONE } dl_state_t;

void       dl_init(void);  // scans what is on the card; starts the download task
bool       dl_add(const event_t* e, const recs_t* r);  // queue a talk (all its files)
dl_state_t dl_state(const char* guid, int* percent);
bool       dl_delete(const char* guid);
void       dl_cancel(const char* guid);
void       dl_dir(const char* guid, char* out, int len);   // its folder
int        dl_count_active(void);
const char* dl_current(int* percent, int* kbps);           // title of what is downloading now, or NULL

// The talks on the card (with meta.json), newest download first
typedef struct {
    char guid[40];
    char title[160];
    char conf[96];
    bool complete;
} dl_item_t;
int dl_list(dl_item_t** out);
