#include "md.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "plat.h"

// ---- growing lists ----

static void* push(void** list, int* n, int* cap, size_t size) {
    if (*n == *cap) {
        void* p = plat_realloc(*list, (*cap + 128) * size);
        if (!p) return NULL;
        *list = p;
        *cap += 128;
    }
    void* at = (char*)*list + (*n)++ * size;
    memset(at, 0, size);
    return at;
}
#define PUSH(m, name) push((void**)&(m)->name, &(m)->name##_n, &(m)->name##_cap, sizeof(*(m)->name))

static int put(md_t* m, const char* s, int len) {
    if (m->text_n + len + 1 > m->text_cap) {
        int   cap = m->text_cap + len + 4096 + m->text_cap / 2;
        char* p   = plat_realloc(m->text, cap);
        if (!p) return 0;
        m->text     = p;
        m->text_cap = cap;
    }
    int at = m->text_n;
    memcpy(m->text + at, s, len);
    m->text_n += len;
    m->text[m->text_n] = 0;
    return at;
}

// ---- running text ----

typedef struct {
    font_t  f;
    rgb_t   color;
    uint8_t deco;
    int     link;  // index in focus + 1
} style_t;

#define PIECES 24
typedef struct {
    md_t* m;
    int   left, right, x, y;
    int   size, line_h, spacing;
    bool  space;  // a space before the next word
    style_t space_style;
    struct {
        style_t s;
        int     off, len, w;
    } piece[PIECES];
    int pieces, word_w;
} flow_t;

static bool same(const style_t* a, const style_t* b) {
    return !memcmp(&a->f, &b->f, sizeof(a->f)) && a->color == b->color && a->deco == b->deco && a->link == b->link;
}

static void newline(flow_t* fl) {
    fl->x = fl->left;
    fl->y += fl->line_h;
    fl->space = false;
}

static void place(flow_t* fl, const style_t* s, int off, int len, int w) {
    md_t*     m    = fl->m;
    md_run_t* last = m->runs_n ? &m->runs[m->runs_n - 1] : NULL;
    if (last && last->y == fl->y && last->x + last->w == fl->x && last->off + last->len == off &&
        !memcmp(&last->f, &s->f, sizeof(font_t)) && last->color == s->color && last->deco == s->deco) {
        last->len += len;
        last->w += w;
    } else {
        md_run_t* r = PUSH(m, runs);
        if (!r) return;
        *r = (md_run_t){fl->x, fl->y, w, s->f, s->color, s->deco, off, len};
    }
    if (s->link) {
        md_focus_t* k = &m->focus[s->link - 1];
        if (!k->h) k->x = fl->x, k->y = fl->y, k->h = fl->line_h;
        if (k->y == fl->y) k->w = fl->x + w - k->x;
    }
    fl->x += w;
}

static void flush(flow_t* fl) {
    if (!fl->pieces) return;
    int sw = fl->space && fl->x > fl->left ? glyph_w(fl->space_style.f, ' ') : 0;
    if (fl->x > fl->left && fl->x + sw + fl->word_w > fl->right) newline(fl);
    else if (sw) {
        int off = fl->piece[0].off - 1;
        if (off >= 0 && fl->m->text[off] == ' ') place(fl, &fl->space_style, off, 1, sw);
        else fl->x += sw;
    }
    for (int i = 0; i < fl->pieces; i++)
        place(fl, &fl->piece[i].s, fl->piece[i].off, fl->piece[i].len, fl->piece[i].w);
    fl->pieces = fl->word_w = 0;
    fl->space               = false;
}

static void emit(flow_t* fl, const style_t* s, const char* c, int len) {
    if (*c == ' ' || *c == '\t') {
        flush(fl);
        if (!fl->space) put(fl->m, " ", 1);
        fl->space       = true;
        fl->space_style = *s;
        return;
    }
    const char* q = c;
    int         w = glyph_w(s->f, utf8_next(&q));
    if (fl->word_w + w > fl->right - fl->left) flush(fl);  // longer than a line: cut it
    int off = put(fl->m, c, len);
    if (fl->pieces && same(&fl->piece[fl->pieces - 1].s, s)) {
        fl->piece[fl->pieces - 1].len += len;
        fl->piece[fl->pieces - 1].w += w;
    } else {
        if (fl->pieces == PIECES) flush(fl);
        fl->piece[fl->pieces].s   = *s;
        fl->piece[fl->pieces].off = off;
        fl->piece[fl->pieces].len = len;
        fl->piece[fl->pieces].w   = w;
        fl->pieces++;
    }
    fl->word_w += w;
}

static void emit_all(flow_t* fl, const style_t* s, const char* t, int n) {
    for (const char* end = t + n; t < end;) {
        const char* q = t;
        utf8_next(&q);
        emit(fl, s, *t == '\n' ? " " : t, *t == '\n' ? 1 : q - t);
        t = q;
    }
}

static bool word_char(char c) {
    return (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z') || (c & 0x80);
}

static int find(const char* t, int from, int n, const char* what) {
    int k = strlen(what);
    for (int i = from; i + k <= n; i++) {
        if (t[i] == '\\') {
            i++;
            continue;
        }
        if (!memcmp(t + i, what, k)) return i;
    }
    return -1;
}

static style_t link_style(flow_t* fl, style_t s, const char* url, int n) {
    int         off = put(fl->m, url, n);
    md_focus_t* k   = PUSH(fl->m, focus);
    if (k) {
        k->off = off;
        k->len = n;
        s.link = fl->m->focus_n;
    }
    put(fl->m, "\n", 1);
    s.color = T.link;
    s.deco |= MD_UNDERLINE;
    return s;
}

static void inlines(flow_t* fl, const char* t, int n, style_t s, int depth) {
    for (int i = 0; i < n;) {
        char c = t[i];
        int  e;
        if (c == '\\' && i + 1 < n && strchr("\\`*_{}[]()#+-.!~>|<", t[i + 1])) {
            emit(fl, &s, t + i + 1, 1);
            i += 2;
            continue;
        }
        if (c == '\n') {
            if (i >= 2 && t[i - 1] == ' ' && t[i - 2] == ' ') flush(fl), newline(fl);
            else emit(fl, &s, " ", 1);
            i++;
            continue;
        }
        if (c == '`') {
            int k = 1;
            while (i + k < n && t[i + k] == '`') k++;
            char mark[8] = "```````";
            if (k < 7) {
                mark[k] = 0;
                if ((e = find(t, i + k, n, mark)) > 0) {
                    style_t code = s;
                    code.f       = (font_t){FAM_SOURCE, 0, fl->size * 88 / 100};
                    code.deco |= MD_CODE;
                    emit_all(fl, &code, t + i + k, e - i - k);
                    i = e + k;
                    continue;
                }
            }
        }
        if (depth < 6 && (c == '*' || c == '_' || c == '~') && i + 1 < n) {
            bool two      = t[i + 1] == c;
            char mark[3]  = {c, two ? c : 0, 0};
            int  k        = two ? 2 : 1;
            bool opens    = i + k < n && t[i + k] != ' ' && t[i + k] != '\n' && !(c == '_' && i && word_char(t[i - 1])) &&
                         (c != '~' || two);
            e = opens ? find(t, i + k, n, mark) : -1;
            while (e > 0 && !two && e + 1 < n && t[e + 1] == c) e = find(t, e + 2, n, mark);  // not half of a "**"
            if (e > i + k && t[e - 1] != ' ' && !(c == '_' && e + k < n && word_char(t[e + k]))) {
                style_t in = s;
                if (c == '~') in.deco |= MD_STRIKE;
                else in.f.style |= two ? BOLD : ITALIC;
                inlines(fl, t + i + k, e - i - k, in, depth + 1);
                i = e + k;
                continue;
            }
        }
        if (c == '[' && i + 1 < n && t[i + 1] == '[' && (e = find(t, i + 2, n, "]]")) > 0) {
            style_t l = link_style(fl, s, t + i + 2, e - i - 2);
            emit_all(fl, &l, t + i + 2, e - i - 2);
            i = e + 2;
            continue;
        }
        bool image = c == '!' && i + 1 < n && t[i + 1] == '[';
        if ((c == '[' || image) && depth < 6) {
            int o = i + (image ? 2 : 1), close = find(t, o, n, "]("), end = close > 0 ? find(t, close + 2, n, ")") : -1;
            if (end > 0 && !memchr(t + o, '\n', close - o)) {
                style_t l = link_style(fl, s, t + close + 2, end - close - 2);
                if (image) emit_all(fl, &l, "image: ", 7);
                if (close > o) inlines(fl, t + o, close - o, l, 6);
                else emit_all(fl, &l, t + close + 2, end - close - 2);
                i = end + 1;
                continue;
            }
        }
        if ((c == 'h' || c == '<') && !s.link && !(i && word_char(t[i - 1]))) {
            int o = i + (c == '<');
            if (o + 8 < n && (!memcmp(t + o, "http://", 7) || !memcmp(t + o, "https://", 8))) {
                e = o;
                while (e < n && !strchr(" \n\t<>", t[e])) e++;
                int stop = e;
                if (c != '<')
                    while (stop > o && strchr(".,;:!?)", t[stop - 1])) stop--;
                style_t l = link_style(fl, s, t + o, stop - o);
                emit_all(fl, &l, t + o, stop - o);
                i = c == '<' && e < n && t[e] == '>' ? e + 1 : stop;
                continue;
            }
        }
        const char* q = t + i;
        utf8_next(&q);
        int k = q - (t + i);
        if (k > n - i) k = n - i;
        emit(fl, &s, t + i, k);
        i += k;
    }
}

// ---- blocks ----

static int line_end(const char* s, int p, int len) {
    while (p < len && s[p] != '\n') p++;
    return p;
}
static bool blank(const char* s, int a, int b) {
    for (; a < b; a++)
        if (s[a] != ' ' && s[a] != '\t') return false;
    return true;
}
static int indent_of(const char* s, int a, int b, int* text) {
    int n = 0;
    for (; a < b && (s[a] == ' ' || s[a] == '\t'); a++) n += s[a] == '\t' ? 4 : 1;
    *text = a;
    return n;
}
bool md_is_fence(const char* l) {
    for (int i = 0; i < 3 && *l == ' '; i++) l++;
    return !strncmp(l, "```", 3) || !strncmp(l, "~~~", 3);
}
static int heading(const char* s, int a, int b) {  // the level, 0 = none
    int n = 0;
    while (a + n < b && s[a + n] == '#') n++;
    return n >= 1 && n <= 6 && (a + n == b || s[a + n] == ' ') ? n : 0;
}
static bool rule(const char* s, int a, int b) {
    char c = 0;
    int  n = 0;
    for (; a < b; a++) {
        if (s[a] == ' ') continue;
        if (!strchr("-*_", s[a]) || (c && s[a] != c)) return false;
        c = s[a];
        n++;
    }
    return n >= 3;
}
static int marker(const char* s, int a, int b) {  // the length of "- " or "12. ", 0 = no list item
    if (a < b && strchr("-*+", s[a])) return a + 1 < b && s[a + 1] == ' ' ? 2 : 0;
    int n = 0;
    while (a + n < b && n < 9 && s[a + n] >= '0' && s[a + n] <= '9') n++;
    return n && a + n + 1 < b && (s[a + n] == '.' || s[a + n] == ')') && s[a + n + 1] == ' ' ? n + 2 : 0;
}
static bool table_rule(const char* s, int a, int b) {
    bool dash = false, bar = false;
    for (; a < b; a++) {
        if (!strchr("|-: ", s[a])) return false;
        dash |= s[a] == '-';
        bar |= s[a] == '|';
    }
    return dash && bar;
}
static bool starts_block(const char* s, int a, int b) {
    int t;
    indent_of(s, a, b, &t);
    return blank(s, a, b) || heading(s, t, b) || s[t] == '>' || marker(s, t, b) || rule(s, t, b) || md_is_fence(s + a);
}

#define COLS 12
static int cells(const char* s, int a, int b, int from[COLS], int to[COLS]) {
    int n = 0;
    while (a < b && s[a] == ' ') a++;
    while (b > a && s[b - 1] == ' ') b--;
    if (a < b && s[a] == '|') a++;
    if (b > a && s[b - 1] == '|') b--;
    while (n < COLS) {
        int e = a;
        while (e < b && s[e] != '|') e += s[e] == '\\' && e + 1 < b ? 2 : 1;
        int x = a, y = e;
        while (x < y && s[x] == ' ') x++;
        while (y > x && s[y - 1] == ' ') y--;
        from[n] = x;
        to[n++] = y;
        if (e >= b) break;
        a = e + 1;
    }
    return n;
}

static int table(flow_t* fl, const char* s, int p, int len, style_t st) {
    int from[COLS], to[COLS], width[COLS] = {0}, n = 0, sum = 0, end = p;
    const int pad = fl->size / 2, left = fl->left, right = fl->right;
    for (int row = 0; end < len; row++) {
        int e = line_end(s, end, len);
        if (!memchr(s + end, '|', e - end)) break;
        if (row != 1) {
            int k = cells(s, end, e, from, to);
            if (k > n) n = k;
            for (int i = 0; i < k; i++) {
                int w = text_w(st.f, s + from[i], to[i] - from[i]) * 105 / 100 + 2 * pad + 4;
                if (w > width[i]) width[i] = w;
            }
        }
        end = e + 1;
    }
    for (int i = 0; i < n; i++) sum += width[i];
    if (sum > right - left) {  // the narrow columns keep their width, the wide ones share what is left
        int  room = right - left, wide = n;
        bool fits[COLS] = {false};
        for (bool more = true; more && wide;) {
            more = false;
            for (int i = 0; i < n && wide; i++)
                if (!fits[i] && width[i] <= room / wide) fits[i] = more = true, room -= width[i], wide--;
        }
        for (int i = 0; i < n; i++)
            if (!fits[i]) width[i] = room / wide;
    }
    for (int row = 0, a = p; a < end && a < len; row++) {
        int e = line_end(s, a, len), top = fl->y, bottom = top + fl->line_h;
        if (row != 1) {
            int     k = cells(s, a, e, from, to), x = left;
            style_t cs = st;
            if (row == 0) cs.f.style |= BOLD;
            for (int i = 0; i < k; i++) {
                fl->left = fl->x = x + pad;
                fl->right        = x + width[i] - pad;
                fl->y            = top + 3;
                if (fl->right < fl->left + fl->size) fl->right = fl->left + fl->size;
                inlines(fl, s + from[i], to[i] - from[i], cs, 0);
                flush(fl);
                if (fl->y + fl->line_h + 3 > bottom) bottom = fl->y + fl->line_h + 3;
                x += width[i];
            }
            md_shape_t* r = PUSH(fl->m, shapes);
            if (r) *r = (md_shape_t){left, bottom, x - left, row ? 1 : 2, row ? T.rule : T.primary, -1};
            fl->y = bottom + 1;
        }
        a = e + 1;
    }
    fl->left = fl->x = left;
    fl->right        = right;
    return end > len ? len : end;
}

static void blocks(flow_t* fl, const char* s, int len, style_t st, int depth) {
    md_t*     m   = fl->m;
    const int gap = fl->size * fl->spacing / 200;
    for (int p = 0; p < len;) {
        int e = line_end(s, p, len), from = p, top = fl->y, t;
        if (blank(s, p, e)) {
            p = e + 1;
            continue;
        }
        int in = indent_of(s, p, e, &t), level = heading(s, t, e), mk = marker(s, t, e);
        fl->x = fl->left;
        fl->space = false;
        if (md_is_fence(s + p)) {
            int a = e + 1, q = a;
            while (q < len && !md_is_fence(s + q)) q = line_end(s, q, len) + 1;
            int         close = q > len ? len : q;
            int         shape = m->shapes_n;
            md_shape_t* bx    = PUSH(m, shapes);
            md_shape_t* ol    = PUSH(m, shapes);
            style_t     code  = {.f = {FAM_SOURCE, 0, fl->size * 85 / 100}, .color = T.fg};
            int         lh = fl->line_h, left = fl->left, right = fl->right;
            fl->y += gap / 2 + 2;
            fl->line_h = code.f.size * 3 / 2;
            fl->left += 12;
            fl->right -= 12;
            for (int l = a; l < close;) {
                int le = line_end(s, l, close);
                // Cut at the edge, not at spaces
                int x = fl->left, off = l;
                for (const char* c = s + l; c < s + le;) {
                    const char* c0 = c;
                    int         w  = glyph_w(code.f, utf8_next(&c));
                    if (x + w > fl->right) {
                        fl->x = fl->left;
                        place(fl, &code, put(m, s + off, c0 - s - off), c0 - s - off, x - fl->left);
                        fl->y += fl->line_h;
                        off = c0 - s;
                        x   = fl->left;
                    }
                    x += w;
                }
                fl->x = fl->left;
                if (le > off) place(fl, &code, put(m, s + off, le - off), le - off, x - fl->left);
                put(m, "\n", 1);
                fl->y += fl->line_h;
                l = le + 1;
            }
            fl->y += 8;
            if (bx && ol) {
                m->shapes[shape]     = (md_shape_t){left, top, right - left, fl->y - top, T.active_bg, -1};
                m->shapes[shape + 1] = (md_shape_t){left, top, right - left, fl->y - top, T.rule, -2};
            }
            fl->line_h = lh;
            fl->left   = left;
            fl->right  = right;
            p          = close < len ? line_end(s, close, len) + 1 : len;
        } else if (level) {
            static const uint8_t scale[7] = {100, 170, 128, 112, 100, 100, 100};
            int     a = t + level, b = e, lh = fl->line_h;
            style_t h = st;
            while (a < b && s[a] == ' ') a++;
            while (b > a && (s[b - 1] == '#' || s[b - 1] == ' ')) b--;
            h.f.size = fl->size * scale[level] / 100;
            h.f.style |= BOLD;
            h.color    = level == 1 ? T.h1 : level == 2 ? T.h2 : st.color;
            fl->line_h = h.f.size * 125 / 100;
            if (fl->y > 0) fl->y += gap / 2;
            inlines(fl, s + a, b - a, h, 0);
            flush(fl);
            fl->y += fl->line_h;
            fl->line_h = lh;
            fl->y -= gap / 2;
            p = e + 1;
        } else if (rule(s, t, e)) {
            md_shape_t* r = PUSH(m, shapes);
            if (r) *r = (md_shape_t){fl->left, fl->y + gap, fl->right - fl->left, 2, T.rule, -1};
            fl->y += 2 * gap;
            p = e + 1;
        } else if (s[t] == '>' && depth < 4) {
            char* q = plat_alloc(len - p + 2);
            int   n = 0;
            for (; p < len; p = e + 1) {
                e = line_end(s, p, len);
                int a;
                indent_of(s, p, e, &a);
                if (blank(s, p, e) || (s[a] != '>' && starts_block(s, p, e))) break;
                if (s[a] == '>') a += a + 1 < e && s[a + 1] == ' ' ? 2 : 1;
                if (q) memcpy(q + n, s + a, e - a), n += e - a, q[n++] = '\n';
            }
            int     shape = m->shapes_n, left = fl->left;
            style_t qs = st;
            PUSH(m, shapes);
            qs.f.style |= ITALIC;
            fl->left += fl->size;
            if (q) blocks(fl, q, n, qs, depth + 1);
            free(q);
            fl->y -= gap;
            fl->left = left;
            if (shape < m->shapes_n) m->shapes[shape] = (md_shape_t){left, top, 3, fl->y - top, T.secondary, -1};
        } else if (mk) {
            int level_ = in / 2 > 5 ? 5 : in / 2, left = fl->left, a = t + mk, b = e;
            int x = left + level_ * fl->size * 12 / 10, step = fl->size * 14 / 10;
            // Lines that belong to the item
            while (b < len) {
                int n0 = b + 1, n1 = line_end(s, n0, len);
                if (n0 >= len || starts_block(s, n0, n1)) break;
                b = n1;
            }
            style_t is   = st;
            bool    task = a + 3 <= b && s[a] == '[' && s[a + 2] == ']' && strchr(" xX", s[a + 1]) &&
                        (a + 3 == b || s[a + 3] == ' ');
            int cy = fl->y + (fl->line_h - fl->size) / 2;
            if (task) {
                bool        done = s[a + 1] != ' ';
                md_shape_t* r    = PUSH(m, shapes);
                if (r) *r = (md_shape_t){x, cy, fl->size, fl->size, T.primary, done ? IC_BOX_DONE : IC_BOX};
                if (!depth) {
                    md_focus_t* k = PUSH(m, focus);
                    if (k) *k = (md_focus_t){.task = true, .src = a, .x = x, .y = fl->y, .w = fl->size, .h = fl->line_h};
                }
                if (done) is.color = T.dim;
                a += a + 3 < b ? 4 : 3;
            } else if (mk == 2 && strchr("-*+", s[t])) {
                md_shape_t* r = PUSH(m, shapes);
                if (r) *r = (md_shape_t){x, cy, fl->size, fl->size, T.primary, IC_BULLET};
            } else {
                style_t num = st;
                num.color   = T.h1;
                fl->x       = x;
                int w       = text_w(num.f, s + t, mk - 1);
                place(fl, &num, put(m, s + t, mk - 1), mk - 1, w);
                put(m, "\n", 1);
                if (w + fl->size / 3 > step) step = w + fl->size / 3;
            }
            fl->left = fl->x = x + step;
            fl->space        = false;
            inlines(fl, s + a, b - a, is, 0);
            flush(fl);
            fl->left = left;
            fl->y += fl->line_h + fl->size * fl->spacing / 1000;
            p = b + 1;
            // Room only after the last item
            int n1, t1;
            if (p < len && (n1 = line_end(s, p, len), indent_of(s, p, n1, &t1), marker(s, t1, n1))) fl->y -= gap;
        } else {
            int next = e + 1, ne = next < len ? line_end(s, next, len) : next;
            if (memchr(s + p, '|', e - p) && next < len && table_rule(s, next, ne)) {
                p = table(fl, s, p, len, st);
            } else {
                while (e < len) {
                    int n0 = e + 1, n1 = line_end(s, n0, len);
                    if (n0 >= len || starts_block(s, n0, n1)) break;
                    e = n1;
                }
                inlines(fl, s + t, e - t, st, 0);
                flush(fl);
                fl->y += fl->line_h;
                p = e + 1;
            }
        }
        if (!depth) {
            md_block_t* b = PUSH(m, blocks);
            if (b) *b = (md_block_t){from, p > len ? len : p, top, fl->y - top};
        }
        fl->y += gap;
    }
}

void md_layout(md_t* m, const char* src, int len, int width, int size, int spacing) {
    m->text_n = m->runs_n = m->shapes_n = m->blocks_n = m->focus_n = 0;
    flow_t* fl = plat_alloc(sizeof(flow_t));
    if (!fl) return;
    *fl        = (flow_t){.m = m, .right = width, .size = size, .line_h = size * 142 * spacing / 10000, .spacing = spacing};
    style_t st = {.f = {FAM_READ, 0, size}, .color = T.fg};
    blocks(fl, src, len, st, 0);
    m->height = fl->y;
    free(fl);
}

int md_block_at(const md_t* m, int pos) {
    int best = -1;
    for (int i = 0; i < m->blocks_n && m->blocks[i].from <= pos; i++) best = i;
    return best;
}

void md_draw(const md_t* m, int x, int y, int h, int scroll, int block, int focus) {
    int oy = y - scroll;
    if (block >= 0 && block < m->blocks_n) {
        const md_block_t* b = &m->blocks[block];
        int               w = 0, cx, cy, x1, y1;
        void              clip_get(int*, int*, int*, int*);
        clip_get(&cx, &cy, &x1, &y1);
        w = x1 - x + 8;
        fill(x - 8, oy + b->y, w, b->h, T.active_bg);
    }
    for (int i = 0; i < m->shapes_n; i++) {
        const md_shape_t* s = &m->shapes[i];
        if (oy + s->y + s->h < y || oy + s->y > y + h) continue;
        if (s->icon == -1) fill(x + s->x, oy + s->y, s->w, s->h, s->color);
        else if (s->icon == -2) rect(x + s->x, oy + s->y, s->w, s->h, s->color);
        else icon((icon_t)s->icon, x + s->x, oy + s->y, s->w, s->color);
    }
    for (int i = 0; i < m->runs_n; i++) {
        const md_run_t* r = &m->runs[i];
        int             ry = oy + r->y, fh = font_height(r->f);
        if (ry + 3 * r->f.size < y || ry > y + h) continue;
        // In the middle of a line of 1.42 em, roughly
        int ty = ry + (r->f.size * 142 / 100 - fh) / 2;
        if (r->deco & MD_CODE) fill(x + r->x - 2, ty, r->w + 4, fh, mix(T.bg, T.fg, 40));
        text(x + r->x, ty, r->f, m->text + r->off, r->len, r->color);
        int base = ty + font_ascent(r->f);
        if (r->deco & MD_UNDERLINE) fill(x + r->x, base + 2, r->w, 1, r->color);
        if (r->deco & MD_STRIKE) fill(x + r->x, base - r->f.size / 4, r->w, 1 + r->f.size / 20, r->color);
    }
    if (focus >= 0 && focus < m->focus_n) {
        const md_focus_t* k = &m->focus[focus];
        rect(x + k->x - 4, oy + k->y, k->w + 8, k->h, T.primary);
        brackets(x + k->x - 5, oy + k->y - 1, k->w + 10, k->h + 2, T.primary);
    }
}

// ---- source ----

void md_source_line(int x, int y, font_t f, const doc_t* d, const vline_t* v, bool code) {
    const char* s  = d->buf;
    int         a0 = v->start, b0 = doc_line_end(d, v->start), t;
    while (a0 > 0 && s[a0 - 1] != '\n') a0--;  // the whole line, also when only a later piece is drawn
    indent_of(s, a0, b0, &t);
    int   level = code ? 0 : heading(s, t, b0);
    rgb_t base  = level == 1 ? T.h1 : level ? T.h2 : T.fg;
    if (!code && (md_is_fence(s + a0) || (t < b0 && s[t] == '>'))) base = T.dim;
    if (level) f.style |= BOLD;
    int  mk = code || level ? 0 : marker(s, t, b0);
    int  i  = a0;
    bool bold = false, ital = false, tick = false;
    int  link_to = -1, url_from = -1, url_to = -1;
    // Walk the whole line for its state, draw only this piece
    while (i < v->end) {
        font_t gf = f;
        rgb_t  c  = base;
        int    k  = 1;
        if (!code && base == T.fg && !level) {
            if (i < t + mk && i >= t) c = T.h1;
            else if (mk && i >= t + mk && i < t + mk + 3 && s[t + mk] == '[' && t + mk + 2 < b0 && s[t + mk + 2] == ']' &&
                     strchr(" xX", s[t + mk + 1]))
                c = T.h1;
            else if (s[i] == '`') tick = !tick, c = T.dim;
            else if (tick) c = T.h2;
            else if (s[i] == '*' || (s[i] == '_' && (i == a0 || !word_char(s[i - 1]) || !word_char(s[i + 1])))) {
                if (i + 1 < b0 && s[i + 1] == s[i]) k = 2;
                if (k == 2) bold = !bold;
                else ital = !ital;
                c = T.dim;
            } else {
                if (s[i] == '[' && link_to < i) {
                    int e = i;
                    while (e < b0 && s[e] != ']') e++;
                    if (e < b0) {
                        link_to = e;
                        if (s[e + 1] == '(') {
                            url_from = e + 1;
                            url_to   = e + 1;
                            while (url_to < b0 && s[url_to] != ')') url_to++;
                        }
                    }
                }
                if (i <= link_to && s[i] != '[' && s[i] != ']') c = T.link;
                if (i >= url_from && i <= url_to && url_from >= 0) c = T.dim;
            }
            if (bold) gf.style |= BOLD;
            if (ital) gf.style |= ITALIC;
        }
        if (k == 1) {
            const char* q = s + i;
            utf8_next(&q);
            k = q - s - i;
        }
        if (i >= v->start) {
            // The width of the plain font, which the cursor and the wrapping count with
            const char* q  = s + i;
            int         ax = x;
            for (int n = 0; q < s + i + k; n++) ax += glyph_w((font_t){f.fam, 0, f.size}, utf8_next(&q));
            if (s[i] != '\t') text(x, y, gf, s + i, k, c);
            x = ax;
        }
        i += k;
    }
}
