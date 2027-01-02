// The web page: the notes in a browser on the same WiFi. Runs only while the Sync screen is open. Small enough to be
// its own server on plain sockets, so the same code runs in the tests on a PC.
//
//   GET  /                     the page (web.html)
//   POST /api/login            the code in the body -> a token, which all other requests carry in X-Token
//   GET  /api/list             [{path, title, mtime, size}]
//   GET, PUT, DELETE /api/note?path=journal/2025-08-09.md    PUT takes If-Match with the ETag of the GET
//   GET  /api/zip              all notes
//   GET  /api/screenshot       the badge's screen, as a PNG
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include "app.h"

extern const char web_html[] asm("_binary_web_html_start");
extern const char web_html_end[] asm("_binary_web_html_end");

#ifndef WEB_PORT
#define WEB_PORT 80
#endif
#define MAX_NOTE (1024 * 1024)
#define CONNS    5

static volatile bool stop, running;
static char          code[8], token[33];
static int           wrong;
static int64_t       locked_until;
static volatile int  changes;

const char* web_code(void) { return code; }
int         web_changes(void) { return changes; }

typedef struct {
    int    fd;
    char   head[4096];
    int    head_len;
    char   method[8], path[32], query[3 * PATH_MAX_ + 20];
    char   token[40], match[40];
    char*  body;
    size_t body_len;
} req_t;

static bool send_all(int fd, const void* data, size_t n) {
    const char* p = data;
    while (n) {
        int k = send(fd, p, n > 8192 ? 8192 : n, MSG_NOSIGNAL);
        if (k <= 0) return false;
        p += k;
        n -= k;
    }
    return true;
}

static void reply(req_t* r, int status, const char* type, const char* extra, const void* body, size_t len) {
    char h[700];
    int  n = snprintf(h, sizeof(h),
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\nConnection: close\r\n"
                      "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\n"
                      "Referrer-Policy: no-referrer\r\n"
                      "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; "
                      "connect-src 'self'; img-src blob:\r\n%s\r\n",
                     status, status < 300 ? "OK" : "Error", type, (unsigned)len, extra ? extra : "");
    if (send_all(r->fd, h, n)) send_all(r->fd, body, len);
}
static void say(req_t* r, int status, const char* s) { reply(r, status, "text/plain; charset=utf-8", NULL, s, strlen(s)); }

// A header's value from the request
static bool header(const req_t* r, const char* name, char* out, size_t size) {
    size_t n = strlen(name);
    for (const char* l = strstr(r->head, "\r\n"); l && l[2] != '\r'; l = strstr(l + 2, "\r\n")) {
        if (strncasecmp(l + 2, name, n) || l[2 + n] != ':') continue;
        const char* v = l + 3 + n;
        while (*v == ' ') v++;
        size_t k = strcspn(v, "\r");
        if (k >= size) return false;
        memcpy(out, v, k);
        out[k] = 0;
        return true;
    }
    return false;
}

static bool equal(const char* a, const char* b) {  // takes as long for a near miss as for a far one
    size_t n = strlen(b);
    int    d = strlen(a) != n;
    for (size_t i = 0; i < n && !d; i++) d = 0;
    for (size_t i = 0; i < n && strlen(a) == n; i++) d |= a[i] ^ b[i];
    return d == 0;
}

static bool note_path(const req_t* r, char* out, size_t size) {
    const char* q = r->query;
    if (strncmp(q, "path=", 5)) return false;
    size_t n = 0;
    for (q += 5; *q && *q != '&'; q++) {
        unsigned v = (uint8_t)*q;
        if (*q == '%') {
            if (!isxdigit((uint8_t)q[1]) || !isxdigit((uint8_t)q[2]) || sscanf(q + 1, "%2x", &v) != 1) return false;
            q += 2;
        }
        if (!v || n + 1 >= size) return false;
        out[n++] = v;
    }
    out[n] = 0;
    return store_valid(out);
}

static void etag_of(const char* s, int len, char out[24]) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < len; i++) h = (h ^ (uint8_t)s[i]) * 0x100000001b3ull;
    snprintf(out, 24, "\"%016llx\"", (unsigned long long)h);
}

// ---- a growing buffer ----

typedef struct {
    char*  p;
    size_t n, cap;
    bool   bad;
} buf_t;
static void add(buf_t* b, const void* s, size_t n) {
    if (b->bad) return;
    if (b->n + n > b->cap) {
        size_t cap = b->cap + b->cap / 2 + n + 8192;
        char*  p   = plat_realloc(b->p, cap);
        if (!p) {
            b->bad = true;
            return;
        }
        b->p   = p;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
}
static void add_json(buf_t* b, const char* s) {
    add(b, "\"", 1);
    for (; *s; s++) {
        char u[8];
        if (*s == '"' || *s == '\\') add(b, "\\", 1), add(b, s, 1);
        else if ((uint8_t)*s < 32) add(b, u, snprintf(u, sizeof(u), "\\u%04x", *s));
        else add(b, s, 1);
    }
    add(b, "\"", 1);
}

static void api_list(req_t* r) {
    note_t* notes;
    int     n = store_scan(&notes);
    buf_t   b = {0};
    add(&b, "[", 1);
    for (int i = 0; i < n; i++) {
        char s[60];
        add(&b, i ? ",{\"path\":" : "{\"path\":", i ? 9 : 8);
        add_json(&b, notes[i].path);
        add(&b, ",\"title\":", 9);
        add_json(&b, notes[i].title);
        add(&b, s, snprintf(s, sizeof(s), ",\"mtime\":%lld}", (long long)notes[i].mtime));
    }
    add(&b, "]", 1);
    if (b.bad) say(r, 500, "out of memory");
    else reply(r, 200, "application/json", NULL, b.p, b.n);
    free(b.p);
    free(notes);
}

static void api_note(req_t* r) {
    char path[PATH_MAX_], etag[24], extra[60];
    if (!note_path(r, path, sizeof(path))) {
        say(r, 400, "not a note");
        return;
    }
    char* now = NULL;
    int   len = 0;
    if (!strcmp(r->method, "GET")) {
        if (!store_read(path, &now, &len)) {
            say(r, 404, "no such note");
            return;
        }
        etag_of(now, len, etag);
        snprintf(extra, sizeof(extra), "ETag: %s\r\n", etag);
        reply(r, 200, "text/plain; charset=utf-8", extra, now, len);
        free(now);
        return;
    }
    // Changes: only to the text the browser has seen. "*" = there is no note with this name yet.
    plat_lock();
    bool have = store_read(path, &now, &len), ok = false;
    if (have) etag_of(now, len, etag);
    else strcpy(etag, "*");
    free(now);
    if (!equal(r->match, etag) || (!have && store_exists(path))) {
        plat_unlock();
        say(r, 412, "changed on the badge");
        return;
    }
    bool del = !strcmp(r->method, "DELETE");
    if (del) ok = store_trash(path);
    else if (!strcmp(r->method, "PUT")) ok = store_write(path, r->body ? r->body : "", r->body_len);
    plat_unlock();
    if (!ok) {
        say(r, 500, "the card does not take it");
        return;
    }
    changes++;
    etag_of(r->body ? r->body : "", r->body_len, etag);
    snprintf(extra, sizeof(extra), "ETag: %s\r\n", etag);
    reply(r, 200, "text/plain", extra, "ok", 2);
}

// ---- a zip with all notes, not compressed ----

static uint32_t crc32_of(const uint8_t* p, size_t n) {
    uint32_t c = ~0u;
    while (n--) {
        c ^= *p++;
        for (int i = 0; i < 8; i++) c = c >> 1 ^ (c & 1 ? 0xedb88320 : 0);
    }
    return ~c;
}
static void le(uint8_t* p, uint32_t v, int n) { while (n--) *p++ = v, v >>= 8; }

static void api_zip(req_t* r) {
    note_t* notes;
    int     n = store_scan(&notes), files = 0;
    buf_t   b = {0}, dir = {0};
    for (int i = 0; i < n && !b.bad && !dir.bad; i++) {
        char* s;
        int   len;
        if (!store_read(notes[i].path, &s, &len)) continue;
        uint8_t   h[46] = {0};
        struct tm tm;
        localtime_r(&notes[i].mtime, &tm);
        int      name = strlen(notes[i].path);
        uint32_t crc = crc32_of((uint8_t*)s, len), at = b.n;
        int      year = tm.tm_year < 80 ? 0 : tm.tm_year - 80;
        uint32_t when = (uint32_t)(year << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday) << 16 | tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2;
        // The central directory's header; the local one is a part of it
        le(h, 0x02014b50, 4), le(h + 4, 20, 2), le(h + 6, 20, 2), le(h + 8, 0x800, 2);  // names in UTF-8
        le(h + 12, when, 4), le(h + 16, crc, 4), le(h + 20, len, 4), le(h + 24, len, 4), le(h + 28, name, 2);
        le(h + 42, at, 4);
        add(&dir, h, 46), add(&dir, notes[i].path, name);
        uint8_t l[30];
        le(l, 0x04034b50, 4);
        memcpy(l + 4, h + 6, 26);
        add(&b, l, 30), add(&b, notes[i].path, name), add(&b, s, len);
        free(s);
        files++;
    }
    uint8_t  z[22] = {0};
    uint32_t at    = b.n;
    add(&b, dir.p, dir.n);
    le(z, 0x06054b50, 4), le(z + 8, files, 2), le(z + 10, files, 2), le(z + 12, dir.n, 4), le(z + 16, at, 4);
    add(&b, z, 22);
    if (b.bad || dir.bad) say(r, 500, "out of memory");
    else reply(r, 200, "application/zip", NULL, b.p, b.n);
    free(b.p);
    free(dir.p);
    free(notes);
}

// ---- requests ----

static void handle(req_t* r) {
    if (!strcmp(r->path, "/") && !strcmp(r->method, "GET")) {
        size_t n = web_html_end - web_html;
        while (n && !web_html[n - 1]) n--;  // ESP-IDF adds a NUL to embedded text
        char* page = plat_alloc(n);
        if (!page) return;
        memcpy(page, web_html, n);
        char* lang = memchr(page, '"', n);  // <html lang="en">: the page has both languages in it
        if (settings.lang == 1 && lang) memcpy(lang + 1, "nl", 2);
        reply(r, 200, "text/html; charset=utf-8", NULL, page, n);
        free(page);
        return;
    }
    if (!strcmp(r->path, "/api/login") && !strcmp(r->method, "POST")) {
        if (plat_ms() < locked_until) {
            say(r, 429, "too many wrong codes: wait half a minute");
        } else if (r->body && equal(r->body, code)) {
            wrong = 0;
            say(r, 200, token);
        } else {
            if (++wrong % 5 == 0) locked_until = plat_ms() + 30000;
            say(r, 403, "wrong code");
        }
        return;
    }
    if (!equal(r->token, token)) {
        say(r, 401, "log in first");
        return;
    }
    bool get = !strcmp(r->method, "GET");
    if (!strcmp(r->path, "/api/note")) api_note(r);
    else if (get && !strcmp(r->path, "/api/list")) api_list(r);
    else if (get && !strcmp(r->path, "/api/zip")) api_zip(r);
    else if (get && !strcmp(r->path, "/api/screenshot")) {
        uint8_t* png;
        size_t   len;
        if (!shot_png(&png, &len)) {
            say(r, 500, "no screenshot");
            return;
        }
        reply(r, 200, "image/png", NULL, png, len);
        free(png);
    } else say(r, 404, "nothing here");
}

static void serve(req_t* r, int fd) {
    memset(r, 0, sizeof(*r));
    r->fd = fd;
    struct timeval tv = {.tv_sec = 5};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    char* end = NULL;
    while (!end) {
        int k = recv(fd, r->head + r->head_len, sizeof(r->head) - 1 - r->head_len, 0);
        if (k <= 0) return;
        r->head_len += k;
        r->head[r->head_len] = 0;
        end                  = strstr(r->head, "\r\n\r\n");
        if (!end && r->head_len == sizeof(r->head) - 1) {
            say(r, 431, "too long");
            return;
        }
    }
    int   have = r->head + r->head_len - (end + 4);
    char  target[sizeof(r->path) + sizeof(r->query)], num[16] = "0";
    char* body = end + 4;
    if (sscanf(r->head, "%7s %600s", r->method, target) != 2) return;
    char saved = end[2];
    end[2]     = '\r';  // stays: the end of the headers
    (void)saved;
    char* q = strchr(target, '?');
    if (q) *q++ = 0;
    snprintf(r->path, sizeof(r->path), "%s", target);
    snprintf(r->query, sizeof(r->query), "%s", q ? q : "");
    header(r, "X-Token", r->token, sizeof(r->token));
    header(r, "If-Match", r->match, sizeof(r->match));
    header(r, "Content-Length", num, sizeof(num));
    long want = atol(num);
    // Before the code: no more than a code
    long max = equal(r->token, token) ? MAX_NOTE : 64;
    if (want < 0 || want > max || have > want) {
        say(r, 413, "too large");
        return;
    }
    if (want) {
        r->body = plat_alloc(want + 1);
        if (!r->body) {
            say(r, 500, "out of memory");
            return;
        }
        memcpy(r->body, body, have);
        r->body_len = have;
        while (r->body_len < (size_t)want) {
            int k = recv(fd, r->body + r->body_len, want - r->body_len, 0);
            if (k <= 0) {  // half a note is no note
                free(r->body);
                r->body = NULL;
                return;
            }
            r->body_len += k;
        }
    }
    handle(r);
    free(r->body);
    r->body = NULL;
}

static void task(void* arg) {
    req_t* r  = plat_alloc(sizeof(req_t));
    int    ls = socket(AF_INET, SOCK_STREAM, 0), one = 1, conn[CONNS];
    int64_t since[CONNS];
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(WEB_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
    for (int i = 0; i < CONNS; i++) conn[i] = -1;
    if (ls >= 0) setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (!r || ls < 0 || bind(ls, (struct sockaddr*)&a, sizeof(a)) || listen(ls, 4)) stop = true;
    while (!stop) {
        // Browsers open connections ahead and leave them: only serve the one that has something to say
        fd_set set;
        int    top = ls, room = -1;
        FD_ZERO(&set);
        for (int i = 0; i < CONNS; i++) {
            if (conn[i] >= 0 && plat_ms() - since[i] > 10000) close(conn[i]), conn[i] = -1;
            if (conn[i] < 0) room = i;
            else {
                FD_SET(conn[i], &set);
                if (conn[i] > top) top = conn[i];
            }
        }
        if (room >= 0) FD_SET(ls, &set);
        struct timeval tv = {.tv_usec = 200000};
        if (select(top + 1, &set, NULL, NULL, &tv) <= 0) continue;
        for (int i = 0; i < CONNS; i++)
            if (conn[i] >= 0 && FD_ISSET(conn[i], &set)) {
                serve(r, conn[i]);
                shutdown(conn[i], SHUT_WR);
                close(conn[i]);
                conn[i] = -1;
            }
        if (room >= 0 && FD_ISSET(ls, &set)) {
            conn[room]  = accept(ls, NULL, NULL);
            since[room] = plat_ms();
        }
    }
    for (int i = 0; i < CONNS; i++)
        if (conn[i] >= 0) close(conn[i]);
    if (ls >= 0) close(ls);
    free(r);
    running = false;
}

bool web_start(void) {
    if (running) return true;
    snprintf(code, sizeof(code), "%06u", (unsigned)(plat_random() % 1000000));
    for (int i = 0; i < 4; i++) snprintf(token + 8 * i, 9, "%08x", (unsigned)plat_random());
    wrong        = 0;
    locked_until = 0;
    stop         = false;
    running      = true;
    if (!plat_task(task, "web", 16384)) running = false;
    return running;
}

void web_stop(void) {
    stop = true;
    for (int i = 0; i < 600 && running; i++) plat_sleep(10);
    code[0] = 0;
}
