// One note: the page, the source, or both at the same time
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"
#include "doc.h"
#include "md.h"

#define TOP  BAR_H
#define BOT  (GFX_H - BAR_H)
#define INFO 26  // the bar between the panes

typedef struct {
    int x, y, w, h;
} box_t;

static struct {
    char     path[PATH_MAX_];
    doc_t    d;
    lines_t  l;
    md_t     m;
    uint32_t laid_lines, laid_page;  // d.version + 1 they were made for
    int      lines_w, page_w;
    int      scroll;                 // source: the first line shown
    int      page_y;                 // page: the y at the top
    int      focus;                  // page: task or link, -1 = none
    int      goal;                   // x the cursor wants to keep, -1 = its own
    uint32_t saved;                  // d.version on the card
    bool     failed;
    int64_t  typed;                  // when
    bool     finding;
    char     query[64];
} e;
static char* clip;
static int   clip_len;

static bool untouched;  // a new note without any typing: not written

// ---- files ----

static bool load(const char* path, const char* start_text) {
    char* text;
    int   len;
    untouched = false;
    if (store_read(path, &text, &len)) {
        bool ok = doc_set(&e.d, text, len);
        free(text);
        if (!ok) return false;
    } else {
        if (store_exists(path) || !start_text) return false;  // unreadable: leave it alone
        if (!doc_set(&e.d, start_text, strlen(start_text))) return false;
        untouched = true;
    }
    snprintf(e.path, sizeof(e.path), "%s", path);
    e.d.cur  = e.d.len;
    e.saved  = e.d.version;
    e.failed = false;
    e.scroll = e.page_y = 0;
    e.focus = e.goal = -1;
    return true;
}

static bool save(void) {
    if (e.saved == e.d.version) return true;
    e.failed = !store_write(e.path, e.d.buf, e.d.len);
    if (!e.failed) e.saved = e.d.version, untouched = false;
    e.typed = plat_ms();  // after a failure: again in a while
    return !e.failed;
}

// ---- layout ----

static font_t source_font(void) { return (font_t){FAM_SOURCE, 0, settings.size * 9 / 10}; }
static int    source_line(void) { return settings.size * 9 / 10 * 138 / 100 * settings.spacing / 100; }

// The panes for the current view; h = 0: not shown
static void panes(box_t* page, box_t* src, box_t* info) {
    *page = *src = (box_t){0};
    *info        = (box_t){0, BOT - INFO, GFX_W, INFO};
    int h        = BOT - TOP - INFO;
    if (settings.view == VIEW_SOURCE) *src = (box_t){0, TOP, GFX_W, h};
    else if (settings.view == VIEW_READ) *page = (box_t){0, TOP, GFX_W, h};
    else if (settings.beside) {
        int w = GFX_W * settings.split / 100;
        *src  = (box_t){0, TOP, w, h};
        *page = (box_t){w, TOP, GFX_W - w, h};
    } else {
        int a = h * settings.split / 100;
        *page = (box_t){0, TOP, GFX_W, a};
        *info = (box_t){0, TOP + a, GFX_W, INFO};
        *src  = (box_t){0, TOP + a + INFO, GFX_W, h - a};
    }
}

static int gutter(void) {
    if (!settings.numbers || (settings.view == VIEW_SPLIT && settings.beside)) return 14;
    int lines = e.l.n ? e.l.v[e.l.n - 1].line + 1 : 1, digits = lines > 999 ? 4 : lines > 99 ? 3 : 2;
    return 20 + digits * glyph_w(source_font(), '0') + 12;
}

static void relayout(const box_t* page, const box_t* src) {
    if (src->h) {
        int w = src->w - gutter() - 16;
        if (e.laid_lines != e.d.version + 1 || e.lines_w != w) {
            lines_wrap(&e.l, &e.d, source_font(), w);
            if (src->w - gutter() - 16 != w) lines_wrap(&e.l, &e.d, source_font(), w = src->w - gutter() - 16);
            e.laid_lines = e.d.version + 1;
            e.lines_w    = w;
        }
    }
    if (page->h) {
        int w = page->w - 48;
        if (e.laid_page != e.d.version + 1 || e.page_w != w) {
            md_layout(&e.m, e.d.buf, e.d.len, w, settings.size, settings.spacing);
            e.laid_page = e.d.version + 1;
            e.page_w    = w;
            if (e.focus >= e.m.focus_n) e.focus = e.m.focus_n - 1;
        }
    }
}
static void layout_reset(void) { e.laid_lines = e.laid_page = 0; }

static int x_of(const vline_t* v, int pos) { return text_w(source_font(), e.d.buf + v->start, pos - v->start); }

// The offset in a line nearest to x
static int pos_at(const vline_t* v, int x) {
    font_t f   = source_font();
    int    pos = v->start, at = 0;
    bool   more = v->end < e.d.len && e.d.buf[v->end] != '\n';  // the line goes on: its end is the next one's start
    while (pos < v->end) {
        const char* q = e.d.buf + pos;
        int         w = glyph_w(f, utf8_next(&q)), next = q - e.d.buf;
        if (at + w / 2 >= x || (more && next >= v->end)) break;
        at += w;
        pos = next;
    }
    return pos;
}

// ---- drawing ----

static void draw_source(const box_t* b) {
    font_t    f = source_font();
    int       lh = source_line(), g = gutter(), rows = b->h / lh, cur = lines_find(&e.l, e.d.cur), from, to;
    bool      sel = doc_selection(&e.d, &from, &to);
    if (rows < 1) rows = 1;
    int margin = rows > 6 ? 2 : 0;
    if (cur < e.scroll + margin) e.scroll = cur - margin;
    if (cur >= e.scroll + rows - margin) e.scroll = cur - rows + 1 + margin;
    if (e.scroll > e.l.n - rows) e.scroll = e.l.n - rows;
    if (e.scroll < 0) e.scroll = 0;
    clip_set(b->x, b->y, b->w, b->h);
    bool code = false;
    int  scan = 0;
    for (int i = e.scroll; i <= e.scroll + rows && i < e.l.n; i++) {
        const vline_t* v = &e.l.v[i];
        for (; scan < i; scan++)
            if (e.l.v[scan].first && md_is_fence(e.d.buf + e.l.v[scan].start)) code = !code;
        int y = b->y + (i - e.scroll) * lh, ty = y + (lh - font_height(f)) / 2;
        if (e.l.v[i].line == e.l.v[cur].line) fill(b->x, y, b->w, lh, T.active_bg);
        if (v->first && g > 14) {
            char num[12];
            snprintf(num, sizeof(num), "%d", v->line + 1);
            text_right(b->x + g - 14, ty, f, num, T.dim);
        }
        if (sel && from < v->end + (v->end == to ? 0 : 1) && to > v->start) {
            int a = from > v->start ? x_of(v, from) : 0, z = to <= v->end ? x_of(v, to) : x_of(v, v->end) + 6;
            fill(b->x + g + a, y, z - a, lh, mix(T.bg, T.primary, 110));
        }
        md_source_line(b->x + g, ty, f, &e.d, v, code);
        if (i == cur) fill(b->x + g + x_of(v, e.d.cur) - 1, y + 2, 2, lh - 4, T.h2);
    }
    clip_none();
}

static void draw_page(const box_t* b, bool follow) {
    int max = e.m.height - b->h + 40, block = -1;
    if (follow) {
        block = md_block_at(&e.m, e.d.cur);
        if (block >= 0) {
            const md_block_t* k = &e.m.blocks[block];
            int               y = k->y, h = k->h;
            if (h > b->h - 40 && k->to > k->from) {  // as far into the block as the cursor is
                y += (long)h * (e.d.cur - k->from) / (k->to - k->from) - b->h / 3;
                h = b->h * 2 / 3;
            }
            if (y < e.page_y + 8) e.page_y = y - 20;
            if (y + h > e.page_y + b->h - 30) e.page_y = y + h - b->h + 30;
        }
    }
    if (e.page_y > max) e.page_y = max;
    if (e.page_y < 0) e.page_y = 0;
    clip_set(b->x, b->y, b->w, b->h);
    md_draw(&e.m, b->x + 24, b->y + 14, b->h, e.page_y, block, follow ? -1 : e.focus);
    clip_none();
    if (max > 0) {
        int h = b->h * b->h / (b->h + max), y = (b->h - h) * (long)e.page_y / max;
        fill(b->x + b->w - 5, b->y + y, 3, h, T.dim);
    }
}

// ---- find ----

static char lower(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
int find_text(const char* hay, int len, int from, const char* needle) {
    int n = strlen(needle);
    for (int i = from; n && i + n <= len; i++) {
        int k = 0;
        while (k < n && lower(hay[i + k]) == lower(needle[k])) k++;
        if (k == n) return i;
    }
    return -1;
}

static void find_go(int from) {
    int at = find_text(e.d.buf, e.d.len, from, e.query);
    if (at < 0) at = find_text(e.d.buf, e.d.len, 0, e.query);
    if (at < 0) return;
    e.d.anchor = at;
    e.d.cur    = at + strlen(e.query);
}
static void find_back(void) {
    int last = -1, start = e.d.anchor < 0 ? e.d.cur : e.d.anchor;
    for (int at = -1; (at = find_text(e.d.buf, e.d.len, at + 1, e.query)) >= 0;) {
        if (at >= start && last >= 0 && last < start) break;
        last = at;
    }
    if (last >= 0) find_go(last);
}

static void draw_info(const box_t* b) {
    const font_t f = UI(14);
    int          ty = b->y + (INFO - font_height(f)) / 2;
    char         s[160];
    fill(b->x, b->y, b->w, b->h, T.bar);
    fill(b->x, b->y, b->w, 1, T.primary);
    if (e.finding) {
        int n = 0, at = 0, here = 0;
        for (int p = -1; (p = find_text(e.d.buf, e.d.len, p + 1, e.query)) >= 0;) {
            n++;
            if (p == e.d.anchor) here = n;
        }
        at = text(20, ty, f, _("Find: "), -1, T.h2);
        at = text(at, ty, f, e.query, -1, T.fg);
        fill(at + 1, b->y + 5, 2, INFO - 10, T.h2);
        if (!e.query[0]) snprintf(s, sizeof(s), _("type a word"));
        else if (!n) snprintf(s, sizeof(s), _("not found"));
        else snprintf(s, sizeof(s), _("%d of %d    Up, Down: previous, next"), here, n);
        text_right(GFX_W - 20, ty, f, s, T.dim);
        return;
    }
    text(20, ty, f, settings.view == VIEW_READ ? _("page") : settings.view == VIEW_SOURCE ? _("source") : _("split"), -1, T.dim);
    int words = words_in(e.d.buf, e.d.len);
    if (settings.view == VIEW_READ) {
        snprintf(s, sizeof(s), _("%d words"), words);
    } else {
        int start = doc_line_start(&e.d, e.d.cur), line = 1, col = 1;
        for (int i = 0; i < start; i++) line += e.d.buf[i] == '\n';
        for (const char* p = e.d.buf + start; p < e.d.buf + e.d.cur; col++) utf8_next(&p);
        snprintf(s, sizeof(s), _("line %d : %d   %d words"), line, col, words);
    }
    text((GFX_W - text_w(f, s, -1)) / 2, ty, f, s, -1, T.dim);
    if (settings.view == VIEW_SPLIT) {
        snprintf(s, sizeof(s), "%d / %d", settings.split, 100 - settings.split);
        text_right(GFX_W - 20, ty, f, s, T.dim);
    } else if (settings.view == VIEW_READ && e.m.focus_n) {
        text_right(GFX_W - 20, ty, f, _("Tab: next task or link"), T.dim);
    }
}

static void draw(void) {
    static const hints_t hints      = {{"Back", "Insert", "Find", "View", "Sync", "Settings"}};
    static const hints_t read_hints = {{"Back", NULL, "Find", "View", "Sync", "Settings"}};
    static const hints_t find_hints = {{"Close"}};
    box_t                page, src, info;
    char                 path[PATH_MAX_ + 8], name[PATH_MAX_];
    panes(&page, &src, &info);
    relayout(&page, &src);
    snprintf(name, sizeof(name), "%.*s", (int)strlen(e.path) - 3, e.path);
    snprintf(path, sizeof(path), ":~/%s", name);
    const char* state = e.failed ? _("NOT SAVED") : e.saved != e.d.version ? "..." : untouched ? _("New") : _("Saved");
    ui_frame(path, strchr(name, '/') + 1, state,
             e.finding ? &find_hints : settings.view == VIEW_READ ? &read_hints : &hints);
    if (page.h) draw_page(&page, src.h > 0 || e.finding);
    if (src.h) draw_source(&src);
    if (page.h && src.h && settings.beside) fill(src.w, TOP, 1, page.h, T.rule);
    draw_info(&info);
    ui_show();
}

// ---- editing ----

static void move(int pos, bool select) {
    if (select && e.d.anchor < 0) e.d.anchor = e.d.cur;
    if (!select) e.d.anchor = -1;
    e.d.cur    = pos;
    e.d.joined = false;
}

static void move_lines(int by, bool select) {
    int i = lines_find(&e.l, e.d.cur), goal = e.goal >= 0 ? e.goal : x_of(&e.l.v[i], e.d.cur), to = i + by;
    if (to < 0) move(0, select);
    else if (to >= e.l.n) move(e.d.len, select);
    else move(pos_at(&e.l.v[to], goal), select);
    e.goal = goal;
}

static void wrap_with(const char* a, const char* b) {
    int from = e.d.cur, to = e.d.cur, la = strlen(a), lb = strlen(b);
    doc_selection(&e.d, &from, &to);
    char* s = plat_alloc(to - from + la + lb + 1);
    if (!s) return;
    memcpy(s, a, la);
    memcpy(s + la, e.d.buf + from, to - from);
    memcpy(s + la + to - from, b, lb);
    doc_replace(&e.d, from, to, s, to - from + la + lb);
    free(s);
    if (from == to) e.d.cur = from + la;
}

// At the start of the line: put it there, or take it away when it is there
static void line_prefix(const char* p) {
    int start = doc_line_start(&e.d, e.d.cur), n = strlen(p), cur = e.d.cur;
    if (!strncmp(e.d.buf + start, p, n)) {
        doc_replace(&e.d, start, start + n, "", 0);
        e.d.cur = cur - n > start ? cur - n : start;
    } else {
        doc_replace(&e.d, start, start, p, n);
        e.d.cur = cur + n;
    }
}

static void task_toggle(int at) {  // at the "[ ]"
    int cur = e.d.cur;
    doc_replace(&e.d, at + 1, at + 2, e.d.buf[at + 1] == ' ' ? "x" : " ", 1);
    e.d.cur = cur;
}

// The list marker of this line: its indent, and the length of "- [ ] " and the like
static int list_marker(int start, int end, int* indent) {
    const char* s = e.d.buf;
    int         a = start;
    while (a < end && s[a] == ' ') a++;
    *indent = a - start;
    int n   = 0;
    if (a + 1 < end && strchr("-*+", s[a]) && s[a + 1] == ' ') n = 2;
    else {
        while (a + n < end && s[a + n] >= '0' && s[a + n] <= '9') n++;
        n = n && a + n + 1 < end && (s[a + n] == '.' || s[a + n] == ')') && s[a + n + 1] == ' ' ? n + 2 : 0;
    }
    if (!n) return a < end && s[a] == '>' ? (a + 1 < end && s[a + 1] == ' ' ? 2 : 1) : 0;
    if (a + n + 2 < end && s[a + n] == '[' && s[a + n + 2] == ']') n += a + n + 3 < end && s[a + n + 3] == ' ' ? 4 : 3;
    return n;
}

static void toggle_task_here(void) {
    int start = doc_line_start(&e.d, e.d.cur), end = doc_line_end(&e.d, e.d.cur), in, cur = e.d.cur;
    int n = list_marker(start, end, &in), a = start + in;
    for (int i = a; i + 2 < a + n + 1 && i + 2 < end; i++)
        if (e.d.buf[i] == '[' && e.d.buf[i + 2] == ']') {
            task_toggle(i);
            return;
        }
    const char* add = n ? "[ ] " : "- [ ] ";
    doc_replace(&e.d, a + n, a + n, add, strlen(add));
    e.d.cur = cur + strlen(add);
}

static void enter(void) {
    int  start = doc_line_start(&e.d, e.d.cur), end = doc_line_end(&e.d, e.d.cur), in, from, to;
    int  n = list_marker(start, end, &in);
    char s[80];
    if (!n || e.d.cur < start + in + n || doc_selection(&e.d, &from, &to) || in + n > 60) {
        doc_type(&e.d, "\n", 1);
        return;
    }
    if (start + in + n >= end) {  // nothing in this item: the list ends, and a new paragraph starts
        doc_replace(&e.d, start, end, "\n", 1);
        return;
    }
    int k = snprintf(s, sizeof(s), "\n%.*s", in + n, e.d.buf + start);
    char* box = strchr(s, '[');
    if (box && box[2] == ']') box[1] = ' ';
    int num = atoi(s + 1 + in);
    if (num) {
        const char* rest = s + 1 + in;
        while (*rest >= '0' && *rest <= '9') rest++;
        char tail[40];
        snprintf(tail, sizeof(tail), "%s", rest);
        k = 1 + in + snprintf(s + 1 + in, sizeof(s) - 1 - in, "%d%s", num + 1, tail);
    }
    doc_type(&e.d, s, k);
}

static void indent(bool back) {
    int start = doc_line_start(&e.d, e.d.cur), end = doc_line_end(&e.d, e.d.cur), in, cur = e.d.cur;
    int n = list_marker(start, end, &in);
    if (back) {
        int k = in < 2 ? in : 2;
        if (!k) return;
        doc_replace(&e.d, start, start + k, "", 0);
        e.d.cur = cur - k > start ? cur - k : start;
    } else if (n) {
        doc_replace(&e.d, start, start, "  ", 2);
        e.d.cur = cur + 2;
    } else {
        doc_type(&e.d, "  ", 2);
    }
}

static void copy(bool cut) {
    int from, to;
    if (!doc_selection(&e.d, &from, &to)) {  // nothing selected: the line
        from = doc_line_start(&e.d, e.d.cur);
        to   = doc_line_end(&e.d, e.d.cur);
        if (to < e.d.len) to++;
    }
    if (from == to) return;
    char* p = plat_alloc(to - from + 1);
    if (!p) return;
    memcpy(p, e.d.buf + from, to - from);
    free(clip);
    clip     = p;
    clip_len = to - from;
    if (cut) doc_replace(&e.d, from, to, "", 0);
    else ui_toast(_("Copied"));
}

static void insert_time(const char* format) {
    if (!clock_ok() && !screen_clock()) return;
    char      s[40];
    time_t    now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    doc_type(&e.d, s, strftime(s, sizeof(s), format, &tm));
}

static void insert_note_link(void) {
    note_t* notes;
    int     n     = store_scan(&notes), sel = 0;
    item_t* items = plat_alloc((n + 1) * sizeof(item_t));
    for (int i = 0; items && i < n; i++) items[i] = (item_t){notes[i].title, notes[i].journal ? _("journal") : NULL};
    static const hints_t hints = {{"Back"}};
    if (items && ui_list(":~/link", _("Link to a note"), items, n, &sel, &hints, _("No notes yet.")) == K_ENTER) {
        const char* name = strchr(notes[sel].path, '/') + 1;
        char        s[PATH_MAX_ + 8];
        doc_type(&e.d, s, snprintf(s, sizeof(s), "[[%.*s]]", (int)strlen(name) - 3, name));
    }
    free(items);
    free(notes);
}

static void insert_menu(void) {
    static const item_t items[] = {
        {"Task", "Ctrl + D"},     {"Heading", "## "},        {"Bold", "Ctrl + B"},     {"Italic", "Ctrl + I"},
        {"List item", "- "},      {"Link to a note", "[[ ]]"}, {"Link", "Ctrl + K"},     {"Quote", "> "},
        {"Code", "`code`"},       {"Code block", "```"},     {"Table", "| |"},         {"Line", "---"},
        {"Time", "Ctrl + T"},     {"Date", NULL},            {"Strike out", "~~ ~~"},
    };
    static int           sel;
    static const hints_t hints = {{"Back"}};
    item_t               shown[sizeof(items) / sizeof(items[0])];
    for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) shown[i] = (item_t){_(items[i].text), items[i].detail};
    if (ui_list(":~/insert", _("Insert"), shown, sizeof(items) / sizeof(items[0]), &sel, &hints, NULL) != K_ENTER) return;
    bool fresh = e.d.cur == doc_line_start(&e.d, e.d.cur);
    switch (sel) {
        case 0: toggle_task_here(); break;
        case 1: line_prefix("## "); break;
        case 2: wrap_with("**", "**"); break;
        case 3: wrap_with("*", "*"); break;
        case 4: line_prefix("- "); break;
        case 5: insert_note_link(); break;
        case 6: wrap_with("[", "](https://)"); break;
        case 7: line_prefix("> "); break;
        case 8: wrap_with("`", "`"); break;
        case 9: wrap_with(fresh ? "```\n" : "\n```\n", "\n```\n"); break;
        case 10: {
            const char* t = fresh ? "| A | B |\n|---|---|\n| 1 | 2 |\n" : "\n\n| A | B |\n|---|---|\n| 1 | 2 |\n";
            doc_type(&e.d, t, strlen(t));
            break;
        }
        case 11: doc_type(&e.d, fresh ? "\n---\n\n" : "\n\n---\n\n", fresh ? 6 : 7); break;
        case 12: insert_time("%H:%M"); break;
        case 13: insert_time("%Y-%m-%d"); break;
        case 14: wrap_with("~~", "~~"); break;
    }
}

// ---- links ----

void draw_qr(const char* s, int x, int y, int size);  // sync.c

static void open_link(const char* to, int len) {
    char link[300], path[PATH_MAX_ + 40];
    snprintf(link, sizeof(link), "%.*s", len, to);
    if (strstr(link, "://") || !strncmp(link, "mailto:", 7)) {
        static const hints_t hints = {{"Back"}};
        for (;;) {  // no browser here: a phone can read it
            ui_frame(":~/link", "Link", NULL, &hints);
            int size = GFX_H - 2 * BAR_H - 150;
            draw_qr(link, (GFX_W - size) / 2, BAR_H + 30, size);
            text_wrap(40, BAR_H + 50 + size, GFX_W - 80, UI(18), link, T.link, 26);
            ui_show();
            key_ev_t k;
            if (ui_key(&k, 1000) && (ui_back(&k) || k.code == K_ENTER)) return;
        }
    }
    char* name = link;
    while (!strncmp(name, "./", 2) || !strncmp(name, "../", 3)) name = strchr(name, '/') + 1;
    bool has_ext = strlen(name) > 3 && !strcasecmp(name + strlen(name) - 3, ".md");
    const char* ext = has_ext ? "" : ".md";
    const char* folders[] = {"", "notes/", "journal/"};
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s%s%s", folders[i], name, ext);
        if (store_valid(path) && store_exists(path)) break;
        path[0] = 0;
    }
    if (!path[0]) {
        char q[400];
        snprintf(path, sizeof(path), "notes/%s%s", name, ext);
        if (!store_valid(path)) {
            ui_toast(_("Cannot open this link"));
            return;
        }
        snprintf(q, sizeof(q), _("There is no note \"%s\" yet."), name);
        if (!ui_confirm("link", q, _("make it"))) return;
    }
    if (!save()) return;
    char start[120];
    snprintf(start, sizeof(start), "# %.100s\n\n", has_ext ? "" : name);
    if (!load(path, start)) ui_toast(_("Cannot open this note"));
    dav_set_open(e.path);
    layout_reset();
}

// ---- keys ----

static void after_other_screen(void) {  // the page in the browser or the sync may have changed the note
    char* text;
    int   len;
    dav_set_open(e.path);
    if (e.saved == e.d.version && store_read(e.path, &text, &len)) {
        if (len != e.d.len || memcmp(text, e.d.buf, len)) {
            int cur = e.d.cur;
            if (doc_set(&e.d, text, len)) {
                e.d.cur = cur < e.d.len ? cur : e.d.len;
                while (e.d.cur > 0 && (e.d.buf[e.d.cur] & 0xC0) == 0x80) e.d.cur--;
                e.saved = e.d.version;
                ui_toast(_("Changed by the sync"));
            }
        }
        free(text);
    }
    layout_reset();
}

static void key_find(const key_ev_t* k) {
    if (ui_back(k) || k->code == K_SQUARE) e.finding = false;
    else if (k->code == K_ENTER || k->code == K_DOWN) find_go(e.d.cur);
    else if (k->code == K_UP) find_back();
    else if (ui_edit_key(k, e.query, sizeof(e.query))) {
        int from = e.d.anchor >= 0 ? e.d.anchor : e.d.cur;
        e.d.anchor = -1;
        find_go(from);
    }
}

static void key_ctrl(const key_ev_t* k) {
    bool shift = k->mods & MOD_SHIFT;
    switch (k->cp | 32) {
        case 'z': shift ? doc_redo(&e.d) : doc_undo(&e.d); break;
        case 'y': doc_redo(&e.d); break;
        case 's': if (save()) ui_toast(_("Saved")); break;
        case 'f': e.finding = true; break;
        case 'a': e.d.anchor = 0; e.d.cur = e.d.len; break;
        case 'c': copy(false); break;
        case 'x': copy(true); break;
        case 'v': if (clip) doc_type(&e.d, clip, clip_len); break;
        case 'b': wrap_with("**", "**"); break;
        case 'i': wrap_with("*", "*"); break;
        case 'k': wrap_with("[", "](https://)"); break;
        case 'd': toggle_task_here(); break;
        case 't': insert_time("%H:%M"); break;
    }
}

static void key_source(const key_ev_t* k) {
    bool  shift = k->mods & MOD_SHIFT, ctrl = k->mods & MOD_CTRL;
    int   goal = e.goal, from, to;
    box_t page, src, info;
    panes(&page, &src, &info);
    int rows = src.h / source_line() - 1, line = lines_find(&e.l, e.d.cur);
    e.goal   = -1;
    switch (k->code) {
        case K_LEFT:
            if (!shift && !ctrl && doc_selection(&e.d, &from, &to)) move(from, false);
            else move(ctrl ? doc_word_left(&e.d, e.d.cur) : doc_prev(&e.d, e.d.cur), shift);
            break;
        case K_RIGHT:
            if (!shift && !ctrl && doc_selection(&e.d, &from, &to)) move(to, false);
            else move(ctrl ? doc_word_right(&e.d, e.d.cur) : doc_next(&e.d, e.d.cur), shift);
            break;
        case K_UP: case K_DOWN:
            if (ctrl && settings.view == VIEW_SPLIT) {  // the border between the panes
                settings.split += k->code == K_UP ? -5 : 5;
                if (settings.split < 20) settings.split = 20;
                if (settings.split > 80) settings.split = 80;
                layout_reset();
                break;
            }
            e.goal = goal;
            move_lines(k->code == K_UP ? -1 : 1, shift);
            break;
        case K_PGUP: e.goal = goal; move_lines(-rows, shift); break;
        case K_PGDN: e.goal = goal; move_lines(rows, shift); break;
        case K_HOME: move(ctrl ? 0 : e.l.v[line].start, shift); break;
        case K_END:
            if (ctrl) move(e.d.len, shift);
            else move(pos_at(&e.l.v[line], 1 << 20), shift);
            break;
        case K_ENTER: enter(); break;
        case K_TAB: indent(shift); break;
        case K_BACKSPACE:
            if (doc_selection(&e.d, &from, &to)) doc_replace(&e.d, from, to, "", 0);
            else if (e.d.cur) doc_replace(&e.d, ctrl ? doc_word_left(&e.d, e.d.cur) : doc_prev(&e.d, e.d.cur), e.d.cur, "", 0);
            break;
        case K_DELETE:
            if (doc_selection(&e.d, &from, &to)) doc_replace(&e.d, from, to, "", 0);
            else doc_replace(&e.d, e.d.cur, ctrl ? doc_word_right(&e.d, e.d.cur) : doc_next(&e.d, e.d.cur), "", 0);
            break;
        case K_CHAR: {
            char s[5];
            if (ctrl) key_ctrl(k);
            else doc_type(&e.d, s, utf8_put(s, k->cp));
            break;
        }
        default: break;
    }
}

static void key_page(const key_ev_t* k) {
    box_t page, src, info;
    panes(&page, &src, &info);
    int step = settings.size * 2, next = e.focus;
    switch (k->code) {
        case K_UP: e.page_y -= step; return;
        case K_DOWN: e.page_y += step; return;
        case K_PGUP: e.page_y -= page.h - step; return;
        case K_PGDN: e.page_y += page.h - step; return;
        case K_HOME: e.page_y = 0; return;
        case K_END: e.page_y = e.m.height; return;
        case K_TAB: next += k->mods & MOD_SHIFT ? -1 : 1; break;
        case K_LEFT: next--; break;
        case K_RIGHT: next++; break;
        case K_ENTER:
            if (e.focus < 0 || e.focus >= e.m.focus_n) return;
            if (e.m.focus[e.focus].task) task_toggle(e.m.focus[e.focus].src);
            else open_link(e.m.text + e.m.focus[e.focus].off, e.m.focus[e.focus].len);
            return;
        case K_CHAR:
            if (k->cp == ' ') e.page_y += page.h - step;
            else if (k->mods & MOD_CTRL) {
                if (strchr("zysf", k->cp | 32)) key_ctrl(k);
            } else {  // start typing: at the end, in the source
                settings.view = VIEW_SPLIT;
                layout_reset();
                box_t p, s, i;
                panes(&p, &s, &i);
                relayout(&p, &s);
                key_source(k);
            }
            return;
        default: return;
    }
    if (!e.m.focus_n) return;
    // From nothing: the first one in sight
    if (e.focus < 0 || e.m.focus[e.focus].y < e.page_y - page.h || e.m.focus[e.focus].y > e.page_y + 2 * page.h)
        for (next = 0; next < e.m.focus_n - 1 && e.m.focus[next].y < e.page_y; next++) {}
    if (next < 0) next = e.m.focus_n - 1;
    if (next >= e.m.focus_n) next = 0;
    e.focus = next;
    int y   = e.m.focus[next].y;
    if (y < e.page_y + 10) e.page_y = y - 30;
    if (y + 2 * step > e.page_y + page.h) e.page_y = y + 2 * step - page.h;
}

void screen_edit_at(const char* path, const char* start_text, const char* query) {
    memset(&e, 0, sizeof(e));
    if (!load(path, start_text)) {
        doc_free(&e.d);
        ui_message("open", _("This note cannot be read."));
        return;
    }
    dav_set_open(e.path);
    if (query && *query) {
        snprintf(e.query, sizeof(e.query), "%s", query);
        find_go(0);
    }
    int old_view = settings.view, old_split = settings.split;
    int skipped = 0;
    for (;;) {
        if (plat_key_waiting() && skipped < 8) {  // typing faster than it draws
            skipped++;
            box_t page, src, info;  // the keys need the lines
            panes(&page, &src, &info);
            page.h = settings.view == VIEW_READ ? page.h : 0;
            relayout(&page, &src);
        } else {
            draw();
            skipped = 0;
        }
        bool     dirty = e.saved != e.d.version;
        key_ev_t k;
        uint32_t was = e.d.version;
        if (!ui_key(&k, dirty ? 300 : 1000)) {
            if (dirty && plat_ms() - e.typed > (e.failed ? 10000 : 1500)) save();
            continue;
        }
        if (e.finding) {
            key_find(&k);
        } else if (ui_back(&k)) {
            if (save()) break;
            if (ui_confirm("save", _("The note could not be saved: is the card full, or taken out?\n\nLeave, and lose what "
                                   "was typed since the last save?"), _("leave it")))
                break;
        } else if (k.code == K_CIRCLE) {
            settings.view = (settings.view + 1) % 3;
            e.focus       = -1;
            layout_reset();
        } else if (k.code == K_SQUARE) {
            e.finding = true;
        } else if (k.code == K_DIAMOND) {
            screen_look();
            layout_reset();
        } else if (k.code == K_CLOUD) {
            if (save()) {
                dav_set_open(NULL);
                screen_sync();
                after_other_screen();
            }
        } else if (k.code == K_TRIANGLE) {
            if (settings.view != VIEW_READ) insert_menu();
        } else if (settings.view == VIEW_READ) {
            key_page(&k);
        } else {
            key_source(&k);
        }
        if (e.d.version != was) e.typed = plat_ms();
    }
    dav_set_open(NULL);
    if (settings.view != old_view || settings.split != old_split) settings_save();
    doc_free(&e.d);
    free(e.l.v);
    free(e.m.text), free(e.m.runs), free(e.m.shapes), free(e.m.blocks), free(e.m.focus);
    memset(&e, 0, sizeof(e));
}

void screen_edit(const char* path, const char* start_text) { screen_edit_at(path, start_text, NULL); }
