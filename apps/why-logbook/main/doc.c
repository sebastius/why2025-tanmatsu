#include "doc.h"
#include <stdlib.h>
#include <string.h>
#include "plat.h"

#define MAX_UNDO 400

typedef struct edit {
    int   pos, removed, added;  // data: the removed text, then the added text
    char* data;
    int   cur;
} edit_t;

static void undo_drop(doc_t* d, int from) {
    for (int i = from; i < d->undo_count; i++) free(d->undo[i].data);
    d->undo_count = from;
}

bool doc_set(doc_t* d, const char* text, int len) {
    char* b = plat_realloc(d->buf, len + 4096);
    if (!b) return false;
    d->buf = b;
    d->cap = len + 4096;
    // Windows line ends are kept out of the editor
    d->len = 0;
    for (int i = 0; i < len; i++)
        if (text[i] && text[i] != '\r') b[d->len++] = text[i];
    b[d->len] = 0;
    d->cur    = 0;
    d->anchor = -1;
    d->joined = false;
    d->version++;
    undo_drop(d, 0);
    d->undo_at = 0;
    return true;
}

void doc_free(doc_t* d) {
    undo_drop(d, 0);
    free(d->undo);
    free(d->buf);
    memset(d, 0, sizeof(*d));
}

static bool splice(doc_t* d, int pos, int removed, const char* s, int added) {
    int len = d->len - removed + added;
    if (len + 1 > d->cap) {
        int   cap = len + 1 + len / 4 + 4096;
        char* b   = plat_realloc(d->buf, cap);
        if (!b) return false;
        d->buf = b;
        d->cap = cap;
    }
    memmove(d->buf + pos + added, d->buf + pos + removed, d->len - pos - removed + 1);
    memcpy(d->buf + pos, s, added);
    d->len = len;
    d->version++;
    return true;
}

bool doc_replace(doc_t* d, int from, int to, const char* s, int len) {
    if (from < 0) from = 0;
    if (to > d->len) to = d->len;
    if (to < from || (to == from && !len)) return false;
    undo_drop(d, d->undo_at);
    edit_t* last = d->undo_count ? &d->undo[d->undo_count - 1] : NULL;
    // Typing on: one undo step per word
    if (d->joined && last && from == to && !last->removed && last->pos + last->added == from && len <= 4 &&
        !strchr(" \n", *s)) {
        char* n = plat_realloc(last->data, last->added + len);
        if (!n || !splice(d, from, 0, s, len)) return false;
        memcpy(n + last->added, s, len);
        last->data = n;
        last->added += len;
        d->cur    = from + len;
        d->anchor = -1;
        return true;
    }
    if (d->undo_count == MAX_UNDO) {
        free(d->undo[0].data);
        memmove(d->undo, d->undo + 1, (--d->undo_count) * sizeof(edit_t));
    }
    if (d->undo_count == d->undo_cap) {
        edit_t* n = plat_realloc(d->undo, (d->undo_cap + 64) * sizeof(edit_t));
        if (!n) return false;
        d->undo = n;
        d->undo_cap += 64;
    }
    edit_t e = {.pos = from, .removed = to - from, .added = len, .cur = d->cur};
    e.data   = plat_alloc(e.removed + e.added + 1);
    if (!e.data) return false;
    memcpy(e.data, d->buf + from, e.removed);
    memcpy(e.data + e.removed, s, len);
    if (!splice(d, from, to - from, s, len)) {
        free(e.data);
        return false;
    }
    d->undo[d->undo_count++] = e;
    d->undo_at               = d->undo_count;
    d->cur                   = from + len;
    d->anchor                = -1;
    d->joined                = false;
    return true;
}

void doc_type(doc_t* d, const char* s, int len) {
    int from = d->cur, to = d->cur;
    doc_selection(d, &from, &to);
    doc_replace(d, from, to, s, len);
    d->joined = len > 0 && *s != '\n';
}

bool doc_undo(doc_t* d) {
    if (d->undo_at == 0) return false;
    edit_t* e = &d->undo[d->undo_at - 1];
    if (!splice(d, e->pos, e->added, e->data, e->removed)) return false;
    d->undo_at--;
    d->cur    = e->cur <= d->len ? e->cur : d->len;
    d->anchor = -1;
    d->joined = false;
    return true;
}

bool doc_redo(doc_t* d) {
    if (d->undo_at == d->undo_count) return false;
    edit_t* e = &d->undo[d->undo_at];
    if (!splice(d, e->pos, e->removed, e->data + e->removed, e->added)) return false;
    d->undo_at++;
    d->cur    = e->pos + e->added;
    d->anchor = -1;
    d->joined = false;
    return true;
}

bool doc_selection(const doc_t* d, int* from, int* to) {
    if (d->anchor < 0 || d->anchor == d->cur) return false;
    *from = d->anchor < d->cur ? d->anchor : d->cur;
    *to   = d->anchor < d->cur ? d->cur : d->anchor;
    return true;
}

int doc_prev(const doc_t* d, int p) {
    if (p > 0) p--;
    while (p > 0 && (d->buf[p] & 0xC0) == 0x80) p--;
    return p;
}
int doc_next(const doc_t* d, int p) {
    if (p < d->len) p++;
    while (p < d->len && (d->buf[p] & 0xC0) == 0x80) p++;
    return p;
}
static bool space(char c) { return c == ' ' || c == '\n' || c == '\t'; }
int doc_word_left(const doc_t* d, int p) {
    while (p > 0 && space(d->buf[p - 1])) p--;
    while (p > 0 && !space(d->buf[p - 1])) p--;
    return p;
}
int doc_word_right(const doc_t* d, int p) {
    while (p < d->len && !space(d->buf[p])) p++;
    while (p < d->len && space(d->buf[p])) p++;
    return p;
}
int doc_line_start(const doc_t* d, int p) {
    while (p > 0 && d->buf[p - 1] != '\n') p--;
    return p;
}
int doc_line_end(const doc_t* d, int p) {
    while (p < d->len && d->buf[p] != '\n') p++;
    return p;
}

int words_in(const char* s, int len) {  // only what has a letter or digit in it: not "#", "-" or "**"
    int  n  = 0;
    bool in = false;
    for (int i = 0; i < len; i++) {
        unsigned char c = s[i];
        bool w = (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z') || c >= 0x80;
        if (w && !in) n++, in = true;
        if (space(c)) in = false;
    }
    return n;
}

static void add(lines_t* l, vline_t v) {
    if (l->n == l->cap) {
        vline_t* n = plat_realloc(l->v, (l->cap + 256) * sizeof(vline_t));
        if (!n) return;
        l->v = n;
        l->cap += 256;
    }
    l->v[l->n++] = v;
}

void lines_wrap(lines_t* l, const doc_t* d, font_t f, int width) {
    l->n     = 0;
    int line = 0;
    for (int p = 0;; line++) {
        bool first = true;
        int  start = p, used = 0, brk = -1;
        while (p < d->len && d->buf[p] != '\n') {
            const char* q = d->buf + p;
            int         w = glyph_w(f, utf8_next(&q)), next = q - d->buf;
            if (used + w > width && p > start) {
                int end = d->buf[p] == ' ' ? p + 1 : brk > start ? brk : p;  // a space may hang over the edge
                add(l, (vline_t){start, end, line, first});
                first = false;
                start = p = end;
                used = 0, brk = -1;
                continue;
            }
            used += w;
            if (d->buf[p] == ' ') brk = next;
            p = next;
        }
        add(l, (vline_t){start, p, line, first});
        if (p >= d->len) break;
        p++;
    }
}

int lines_find(const lines_t* l, int pos) {
    int lo = 0, hi = l->n - 1;
    while (lo < hi) {
        int m = (lo + hi + 1) / 2;
        if (l->v[m].start <= pos) lo = m;
        else hi = m - 1;
    }
    return lo;
}
