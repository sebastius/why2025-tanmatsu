// WebVTT: subtitles from media.ccc.de (c3subtitles) and the thumbnail sprites for the seek preview
#include "vtt.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"

// "01:02:03.456" or "02:03.456" -> ms; -1 if not a time
static int32_t parse_time(const char* s, const char** end) {
    int  part[3] = {0}, n = 0;
    while (n < 3) {
        if (!isdigit((unsigned char)*s)) return -1;
        part[n] = 0;
        while (isdigit((unsigned char)*s)) part[n] = part[n] * 10 + (*s++ - '0');
        n++;
        if (*s != ':') break;
        s++;
    }
    if (*s != '.' && *s != ',') return -1;
    s++;
    int ms = 0, digits = 0;
    while (isdigit((unsigned char)*s)) {
        if (digits++ < 3) ms = ms * 10 + (*s - '0');
        s++;
    }
    while (digits++ < 3) ms *= 10;
    *end = s;
    int32_t secs = n == 3 ? part[0] * 3600 + part[1] * 60 + part[2] : part[0] * 60 + part[1];
    return secs * 1000 + ms;
}

static void clean(char* t) {  // remove <tags>, decode the common entities, trim
    char* o = t;
    for (char* s = t; *s;) {
        if (*s == '<') {
            char* e = strchr(s, '>');
            if (e) {
                s = e + 1;
                continue;
            }
        }
        if (*s == '&') {
            static const struct { const char* e; char c; } ent[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'},
                                                                   {"&quot;", '"'}, {"&#39;", '\''}, {"&nbsp;", ' '}};
            bool done = false;
            for (size_t i = 0; i < sizeof(ent) / sizeof(ent[0]); i++) {
                size_t l = strlen(ent[i].e);
                if (strncmp(s, ent[i].e, l) == 0) {
                    *o++ = ent[i].c;
                    s += l;
                    done = true;
                    break;
                }
            }
            if (done) continue;
        }
        *o++ = *s++;
    }
    *o = 0;
    while (o > t && (o[-1] == '\n' || o[-1] == ' ')) *--o = 0;
}

static int cmp_cue(const void* a, const void* b) { return ((const cue_t*)a)->start - ((const cue_t*)b)->start; }

bool vtt_parse(const char* data, vtt_t* v) {
    v->cues = NULL;
    v->n    = 0;
    int cap = 0;
    const char* p = data;
    while (*p) {
        const char* eol = strchr(p, '\n');
        size_t      len = eol ? (size_t)(eol - p) : strlen(p);
        const char* arrow = memmem(p, len, "-->", 3);
        if (arrow) {
            const char* e;
            int32_t     a = parse_time(p, &e);
            const char* q = arrow + 3;
            while (*q == ' ') q++;
            int32_t b = parse_time(q, &e);
            p = eol ? eol + 1 : p + len;
            // the text: until an empty line
            const char* t0 = p;
            while (*p) {
                const char* l = strchr(p, '\n');
                size_t      ll = l ? (size_t)(l - p) : strlen(p);
                if (ll == 0 || (ll == 1 && p[0] == '\r')) break;
                p = l ? l + 1 : p + ll;
            }
            if (a < 0 || b < 0) continue;
            if (v->n == cap) {
                cap        = cap ? cap * 2 : 256;
                cue_t* nc  = heap_caps_realloc(v->cues, cap * sizeof(cue_t), MALLOC_CAP_SPIRAM);
                if (!nc) break;
                v->cues = nc;
            }
            size_t tl = p - t0;
            char*  t  = heap_caps_malloc(tl + 1, MALLOC_CAP_SPIRAM);
            if (!t) break;
            memcpy(t, t0, tl);
            t[tl] = 0;
            for (char* c = t; *c; c++)
                if (*c == '\r') *c = ' ';
            clean(t);
            v->cues[v->n++] = (cue_t){a, b, t};
            continue;
        }
        p = eol ? eol + 1 : p + len;
    }
    if (v->n) qsort(v->cues, v->n, sizeof(cue_t), cmp_cue);
    return v->n > 0;
}

static int find(const vtt_t* v, int32_t ms) {  // the last cue that starts at or before ms
    int lo = 0, hi = v->n - 1, r = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (v->cues[mid].start <= ms) {
            r  = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return r;
}

const char* vtt_at(const vtt_t* v, int32_t ms) {
    int i = find(v, ms);
    // cues can overlap: also look at the one before
    for (int k = i; k >= 0 && k >= i - 1; k--)
        if (ms < v->cues[k].end && v->cues[k].text[0]) return v->cues[k].text;
    return NULL;
}

bool vtt_tile_at(const vtt_t* v, int32_t ms, char* file, int file_len, int* x, int* y, int* w, int* h) {
    int i = find(v, ms);
    if (i < 0) i = 0;
    if (i >= v->n) return false;
    const char* t = v->cues[i].text;
    const char* q = strstr(t, "#xywh=");
    if (!q) q = strstr(t, "?xywh=");
    if (!q) return false;
    snprintf(file, file_len, "%.*s", (int)(q - t), t);
    return sscanf(q + 6, "%d,%d,%d,%d", x, y, w, h) == 4;
}

void vtt_free(vtt_t* v) {
    for (int i = 0; i < v->n; i++) free(v->cues[i].text);
    free(v->cues);
    v->cues = NULL;
    v->n    = 0;
}
