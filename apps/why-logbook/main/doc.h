// The text of one note, with cursor, selection and undo; and its lines as the source view shows them
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "gfx.h"

typedef struct {
    char*    buf;  // NUL-terminated
    int      len, cap;
    int      cur, anchor;  // byte offsets; anchor < 0: nothing selected
    uint32_t version;      // goes up with every change
    struct edit* undo;
    int      undo_count, undo_at, undo_cap;
    bool     joined;       // the next typed character may join the last undo step
} doc_t;

bool doc_set(doc_t* d, const char* text, int len);  // new text, no undo
void doc_free(doc_t* d);
bool doc_replace(doc_t* d, int from, int to, const char* s, int len);  // cursor after it
void doc_type(doc_t* d, const char* s, int len);                       // replaces the selection
bool doc_undo(doc_t* d);
bool doc_redo(doc_t* d);
bool doc_selection(const doc_t* d, int* from, int* to);
int  doc_prev(const doc_t* d, int pos);  // a character back / ahead
int  doc_next(const doc_t* d, int pos);
int  doc_word_left(const doc_t* d, int pos);
int  doc_word_right(const doc_t* d, int pos);
int  doc_line_start(const doc_t* d, int pos);
int  doc_line_end(const doc_t* d, int pos);
int  words_in(const char* s, int len);

typedef struct {
    int  start, end;  // without the newline
    int  line;        // line number, from 0
    bool first;       // the first piece of that line
} vline_t;
typedef struct {
    vline_t* v;
    int      n, cap;
} lines_t;
void lines_wrap(lines_t* l, const doc_t* d, font_t f, int width);
int  lines_find(const lines_t* l, int pos);  // the piece with this offset
