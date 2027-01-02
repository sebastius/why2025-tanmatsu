// Markdown: laid out as a page (md_layout, md_draw) and coloured as source (md_source_line)
#pragma once
#include <stdbool.h>
#include "doc.h"
#include "gfx.h"

typedef struct {
    int     x, y, w;
    font_t  f;
    rgb_t   color;
    uint8_t deco;  // MD_*
    int     off, len;  // in text
} md_run_t;
enum { MD_UNDERLINE = 1, MD_STRIKE = 2, MD_CODE = 4 };

typedef struct {
    int   x, y, w, h;
    rgb_t color;
    int   icon;  // icon_t, or -1: a filled box, -2: an outline
} md_shape_t;

typedef struct {
    int from, to;  // in the source
    int y, h;
} md_block_t;

typedef struct {
    bool task;     // else a link
    int  src;      // task: where its "[ ]" is in the source
    int  x, y, w, h;
    int  off, len; // link: where it goes, in text
} md_focus_t;

#define MD_LIST(type, name) \
    type* name;             \
    int   name##_n, name##_cap
typedef struct {
    char* text;
    int   text_n, text_cap;
    MD_LIST(md_run_t, runs);
    MD_LIST(md_shape_t, shapes);
    MD_LIST(md_block_t, blocks);
    MD_LIST(md_focus_t, focus);
    int height;
} md_t;

void md_layout(md_t* m, const char* src, int len, int width, int size, int spacing);  // spacing in percent
// scroll: the y of the page at the top; block, focus: to mark, or -1
void md_draw(const md_t* m, int x, int y, int h, int scroll, int block, int focus);
int  md_block_at(const md_t* m, int pos);  // the block with this source offset

// One piece of a source line, in colour. code: inside a ``` block.
void md_source_line(int x, int y, font_t f, const doc_t* d, const vline_t* v, bool code);
bool md_is_fence(const char* line);  // starts or ends a ``` block
