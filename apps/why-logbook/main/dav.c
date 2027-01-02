// Two-way sync with a folder on a WebDAV server (Nextcloud, a NAS, Apache ...).
//
// The file .sync next to the notes holds, for each note, its ETag on the server and a hash of its text as they were
// after the last sync. What differs from that changed since. A note changed on both sides is kept twice: the server's
// text under its own name, ours as "<name> (conflict ...).md". Nothing is ever deleted here, only moved to trash/.
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app.h"

dav_status_t dav;

#define BIG_DELETE 5  // more than this many at once, and more than half: something else is wrong

typedef struct {
    char     path[PATH_MAX_];
    char     etag[96];    // in the last sync; "" = was not there
    uint64_t hash;
    char     remote[96];  // now on the server; "" = not there
    uint64_t local;       // now here; 0 = not there
    bool     gone;        // no longer in either
} entry_t;

typedef struct {
    entry_t* e;
    int      n, cap;
} table_t;

static char open_note[PATH_MAX_];
void dav_set_open(const char* path) {
    plat_lock();
    snprintf(open_note, sizeof(open_note), "%s", path ? path : "");
    plat_unlock();
}

static uint64_t hash_of(const char* s, int len) {  // FNV-1a; never 0
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < len; i++) h = (h ^ (uint8_t)s[i]) * 0x100000001b3ull;
    return h ? h : 1;
}

static entry_t* get(table_t* t, const char* path, bool add) {
    for (int i = 0; i < t->n; i++)
        if (!strcasecmp(t->e[i].path, path)) return &t->e[i];  // the card does not tell a from A
    if (!add) return NULL;
    if (t->n == t->cap) {
        entry_t* p = plat_realloc(t->e, (t->cap + 128) * sizeof(entry_t));
        if (!p) return NULL;
        t->e = p;
        t->cap += 128;
    }
    entry_t* e = &t->e[t->n++];
    memset(e, 0, sizeof(*e));
    snprintf(e->path, sizeof(e->path), "%s", path);
    return e;
}

// ---- the state of the last sync ----

static uint64_t server_id(void) {
    char s[300];
    return hash_of(s, snprintf(s, sizeof(s), "%s|%s", settings.dav_url, settings.dav_user));
}

static bool state_load(table_t* t) {  // false: none for this server
    char path[300], line[400];
    store_join(".sync", path, sizeof(path));
    FILE* f = fopen(path, "r");
    if (!f) return false;
    unsigned long long id = 0, last = 0;
    bool               ok = fgets(line, sizeof(line), f) && sscanf(line, "logbook1 %llx %llu", &id, &last) == 2 &&
              id == server_id();
    if (ok) dav.last = last;
    while (ok && t && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = 0;
        char *a = strchr(line, '\t'), *b = a ? strchr(a + 1, '\t') : NULL;
        if (!b) continue;
        *a = *b = 0;
        entry_t* e = store_valid(b + 1) ? get(t, b + 1, true) : NULL;
        if (!e) continue;
        e->hash = strtoull(line, NULL, 16);
        snprintf(e->etag, sizeof(e->etag), "%s", a + 1);
    }
    fclose(f);
    return ok;
}

static void state_save(const table_t* t) {
    char path[300], tmp[310];
    store_join(".sync", path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    plat_lock();
    FILE* f = fopen(tmp, "w");
    if (f) {
        fprintf(f, "logbook1 %llx %llu\n", (unsigned long long)server_id(), (unsigned long long)dav.last);
        for (int i = 0; i < t->n; i++)
            if (!t->e[i].gone && t->e[i].etag[0])
                fprintf(f, "%llx\t%s\t%s\n", (unsigned long long)t->e[i].hash, t->e[i].etag, t->e[i].path);
        bool ok = !ferror(f);
        if (fclose(f) == 0 && ok) {
            remove(path);
            rename(tmp, path);
        }
    }
    plat_unlock();
}

void dav_load(void) { state_load(NULL); }
bool dav_configured(void) { return settings.dav_url[0] != 0; }

static bool scan_local(table_t* t) {
    note_t* notes;
    int     n  = store_scan(&notes);
    bool    ok = true;
    for (int i = 0; i < n && ok; i++) {
        char* s;
        int   len;
        if (!store_read(notes[i].path, &s, &len)) {
            ok = false;  // not "deleted": stop, and try again later
            break;
        }
        entry_t* e = get(t, notes[i].path, true);
        if (e) e->local = hash_of(s, len);
        else ok = false;
        free(s);
    }
    free(notes);
    return ok;
}

int dav_waiting(void) {
    table_t t = {0};
    int     n = 0;
    state_load(&t);
    if (scan_local(&t))
        for (int i = 0; i < t.n; i++) n += t.e[i].local != t.e[i].hash;
    free(t.e);
    return n;
}

// ---- requests ----

static char auth[300];

static void make_auth(void) {
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char              s[200];
    int               n = snprintf(s, sizeof(s), "%s:%s", settings.dav_user, settings.dav_pass), o;
    o                   = snprintf(auth, sizeof(auth), "Basic ");
    for (int i = 0; i < n; i += 3) {
        uint32_t v = (uint8_t)s[i] << 16 | (i + 1 < n ? (uint8_t)s[i + 1] << 8 : 0) | (i + 2 < n ? (uint8_t)s[i + 2] : 0);
        auth[o++]  = b64[v >> 18];
        auth[o++]  = b64[v >> 12 & 63];
        auth[o++]  = i + 1 < n ? b64[v >> 6 & 63] : '=';
        auth[o++]  = i + 2 < n ? b64[v & 63] : '=';
    }
    auth[o] = 0;
    memset(s, 0, sizeof(s));
}

static bool url_of(const char* path, char* out, size_t size) {
    size_t n = strlen(settings.dav_url);
    while (n && settings.dav_url[n - 1] == '/') n--;
    if (n + 2 + 3 * strlen(path) + 1 > size) return false;
    memcpy(out, settings.dav_url, n);
    out[n++] = '/';
    for (const uint8_t* p = (const uint8_t*)path; *p; p++) {
        if (isalnum(*p) || strchr("-._~/", *p)) out[n++] = *p;
        else n += sprintf(out + n, "%%%02X", *p);
    }
    out[n] = 0;
    return true;
}

static int call(http_req_t* r, const char* method, const char* path, const char* name, const char* value) {
    static char url[1024];  // one sync at a time
    if (!url_of(path, url, sizeof(url))) return -1;
    r->method = method;
    r->url    = url;
    int h     = 0;
    if (settings.dav_user[0]) r->headers[h++] = "Authorization", r->headers[h++] = auth;
    if (name) r->headers[h++] = name, r->headers[h++] = value;
    if (h < 6) r->headers[h] = NULL;
    if (!r->max_reply) r->max_reply = 64 * 1024;
    return http_request(r);
}

static bool fail(const char* what, int status) {
    dav.failed = true;
    if (status == 401 || status == 403) snprintf(dav.message, sizeof(dav.message), _("The server refuses the name or password"));
    else if (status < 0) snprintf(dav.message, sizeof(dav.message), _("%s: no connection to the server"), what);
    else if (status == 507) snprintf(dav.message, sizeof(dav.message), _("The server is full"));
    else snprintf(dav.message, sizeof(dav.message), _("%s: the server says %d"), what, status);
    return false;
}

// ---- the list of files on the server ----

// The next element with this local name ("href" finds <d:href>), between p and end. The name must match in full.
static const char* element(const char* p, const char* end, const char* name, const char** body, const char** body_end) {
    size_t n = strlen(name);
    while (p < end && (p = memchr(p, '<', end - p))) {
        const char* t = ++p;
        if (*t == '/' || *t == '?' || *t == '!') continue;
        const char* stop = t;
        while (stop < end && !strchr(" \t\r\n/>", *stop)) stop++;
        const char* local = t;
        for (const char* c = t; c < stop; c++)
            if (*c == ':') local = c + 1;
        if ((size_t)(stop - local) != n || memcmp(local, name, n)) continue;
        const char* gt = memchr(stop, '>', end - stop);
        if (!gt) return NULL;
        *body = gt + 1;
        if (gt[-1] == '/') return *body_end = *body, *body;
        // Its end: none of the elements asked for contains itself
        for (const char* c = gt; c < end && (c = memchr(c, '<', end - c)); c++) {
            if (c[1] != '/' || c + 2 + (stop - t) >= end || memcmp(c + 2, t, stop - t) || !strchr("> \t\r\n", c[2 + (stop - t)]))
                continue;
            *body_end = c;
            return c + 2;
        }
        return NULL;
    }
    return NULL;
}

static void unescape(const char* s, const char* end, char* out, size_t size) {
    static const struct {
        const char* name;
        char        c;
    } names[] = {{"&amp;", '&'}, {"&quot;", '"'}, {"&apos;", '\''}, {"&lt;", '<'}, {"&gt;", '>'}, {"&#34;", '"'}, {"&#39;", '\''}, {"&#38;", '&'}};
    size_t n = 0;
    while (s < end && isspace((uint8_t)*s)) s++;
    while (end > s && isspace((uint8_t)end[-1])) end--;
    while (s < end && n + 1 < size) {
        int found = -1;
        for (int i = 0; *s == '&' && i < 8; i++)
            if ((size_t)(end - s) >= strlen(names[i].name) && !memcmp(s, names[i].name, strlen(names[i].name))) found = i;
        if (found >= 0) s += strlen(names[found].name), out[n++] = names[found].c;
        else out[n++] = *s++;
    }
    out[n] = 0;
}

static void percent_decode(char* s) {
    char* o = s;
    for (; *s; s++) {
        unsigned v;
        if (*s == '%' && isxdigit((uint8_t)s[1]) && isxdigit((uint8_t)s[2]) && sscanf(s + 1, "%2x", &v) == 1) {
            *o++ = v;
            s += 2;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

// etag: "..." as the server gives it, or ~<date and size> from a server without them
static void parse_list(const char* xml, size_t len, const char* folder, table_t* t) {
    const char *end = xml + len, *r = xml, *b, *be;
    while ((r = element(r, end, "response", &b, &be))) {
        const char *x, *xe;
        char        href[700], path[PATH_MAX_ + 1], etag[96] = "";
        if (!element(b, be, "href", &x, &xe)) continue;
        unescape(x, xe, href, sizeof(href));
        if (element(b, be, "collection", &x, &xe)) continue;
        size_t n = strlen(href);
        if (!n || href[n - 1] == '/') continue;
        char* name = strrchr(href, '/');
        name       = name ? name + 1 : href;
        percent_decode(name);
        if (snprintf(path, sizeof(path), "%s/%s", folder, name) >= (int)sizeof(path) || !store_valid(path)) continue;
        if (element(b, be, "getetag", &x, &xe)) unescape(x, xe, etag, sizeof(etag));
        if (!etag[0]) {
            char date[50] = "", size[20] = "";
            if (element(b, be, "getlastmodified", &x, &xe)) unescape(x, xe, date, sizeof(date));
            if (element(b, be, "getcontentlength", &x, &xe)) unescape(x, xe, size, sizeof(size));
            snprintf(etag, sizeof(etag), "~%s %s", date, size);
        }
        for (char* c = etag; *c; c++)
            if ((uint8_t)*c < 32) *c = ' ';
        entry_t* e = get(t, path, true);
        if (e && !e->remote[0]) snprintf(e->remote, sizeof(e->remote), "%s", etag);
    }
}

static const char PROPS[] = "<?xml version=\"1.0\"?><d:propfind xmlns:d=\"DAV:\"><d:prop><d:getetag/><d:resourcetype/>"
                            "<d:getlastmodified/><d:getcontentlength/></d:prop></d:propfind>";

static bool list(const char* folder, table_t* t) {
    char dir[40];
    snprintf(dir, sizeof(dir), "%s/", folder);
    for (int turn = 0; turn < 2; turn++) {
        http_req_t r  = {.body = PROPS, .body_len = sizeof(PROPS) - 1, .max_reply = 6 * 1024 * 1024};
        int        st = call(&r, "PROPFIND", dir, "Depth", "1");
        if (st == 207 && r.reply) {
            // Half a list would look like deleted notes
            bool whole = false;
            for (size_t i = r.reply_len > 64 ? r.reply_len - 64 : 0; i < r.reply_len; i++)
                whole |= !strncmp(r.reply + i, "multistatus>", 12);
            if (whole) parse_list(r.reply, r.reply_len, folder, t);
            free(r.reply);
            return whole ? true : fail(_("List"), 0);
        }
        free(r.reply);
        if (turn || (st != 404 && st != 409)) return fail(_("List"), st);
        // The first time: make the folders
        http_req_t m = {0};
        st           = call(&m, "MKCOL", "", NULL, NULL);
        free(m.reply);
        m  = (http_req_t){0};
        st = call(&m, "MKCOL", dir, NULL, NULL);
        free(m.reply);
        if (st != 201 && st != 405) return fail(_("Make folder"), st);
    }
    return false;
}

// ---- one note ----

static bool is_open(const char* path) { return !strcasecmp(open_note, path); }

static bool upload(entry_t* e) {
    char* s;
    int   len;
    if (!store_read(e->path, &s, &len)) return fail(_("Read"), 0);
    uint64_t   hash = hash_of(s, len);
    http_req_t r    = {.body = s, .body_len = len};
    // Only over the text we know: someone else may have been there just now
    const char *name = "If-None-Match", *value = "*";
    if (e->remote[0]) {
        bool strong = e->remote[0] == '"';
        name        = strong ? "If-Match" : NULL;
        value       = e->remote;
    }
    int st = call(&r, "PUT", e->path, name, value);
    free(r.reply);
    free(s);
    if (st == 412) return true;  // next time
    if (st != 200 && st != 201 && st != 204) return fail(_("Send"), st);
    dav.sent++;
    e->hash = e->local = hash;
    snprintf(e->etag, sizeof(e->etag), "%s", r.etag);
    if (!e->etag[0]) {  // ask for it
        table_t    one = {0};
        http_req_t q   = {.body = PROPS, .body_len = sizeof(PROPS) - 1};
        st             = call(&q, "PROPFIND", e->path, "Depth", "0");
        if (st == 207 && q.reply) {
            char folder[16];
            snprintf(folder, sizeof(folder), "%.*s", (int)strcspn(e->path, "/"), e->path);
            parse_list(q.reply, q.reply_len, folder, &one);
            if (one.n) snprintf(e->etag, sizeof(e->etag), "%s", one.e[0].remote);
        }
        free(one.e);
        free(q.reply);
        if (!e->etag[0]) strcpy(e->etag, "?");  // differs: the next sync compares the texts
    }
    return true;
}

static bool conflict_name(const char* path, char* out, size_t size) {
    char      when[32] = "";
    time_t    now      = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (clock_ok()) strftime(when, sizeof(when), " %Y-%m-%d %H%M", &tm);
    for (int i = 1; i < 1000; i++) {
        char num[8] = "";
        if (i > 1) snprintf(num, sizeof(num), " %d", i);
        // Keeps within the length of a name, without cutting a letter in two
        int n = strlen(path) - 3;
        if (n > PATH_MAX_ - 50) n = PATH_MAX_ - 50;
        while (n && ((uint8_t)path[n] & 0xC0) == 0x80) n--;
        snprintf(out, size, "%.*s (conflict%s%s).md", n, path, when, num);
        if (!store_exists(out)) return true;
    }
    return false;
}

static bool download(table_t* t, entry_t* e, bool both) {
    http_req_t r  = {.max_reply = 2 * 1024 * 1024};
    int        st = call(&r, "GET", e->path, NULL, NULL);
    if (st == 404) {
        free(r.reply);
        return true;
    }
    if (st != 200) {
        free(r.reply);
        return fail(_("Get"), st);
    }
    const char* text = r.reply ? r.reply : "";
    uint64_t    hash = hash_of(text, r.reply_len);
    char        kept[PATH_MAX_ + 60] = "";
    bool        ok = true;
    // The text here may have changed while the server was sending: look again, and write in the same breath
    plat_lock();
    if (!is_open(e->path) || hash == e->local) {
        char*    mine = NULL;
        int      len;
        uint64_t now = store_read(e->path, &mine, &len) ? hash_of(mine, len) : 0;
        if (now != hash) {
            if (now && (both || now != e->hash)) {
                ok = conflict_name(e->path, kept, sizeof(kept)) && store_write(kept, mine, len);
                if (!ok) kept[0] = 0;
            }
            ok = ok && store_write(e->path, text, r.reply_len);
            if (ok && kept[0]) dav.conflicts++;
            if (ok) dav.received++;
        }
        if (ok) {
            e->hash = e->local = hash;
            snprintf(e->etag, sizeof(e->etag), "%s", r.etag[0] ? r.etag : e->remote);
            // Servers may leave the quotes or the W/ off in one of the two: the list is what we compare with
            if (e->remote[0]) snprintf(e->etag, sizeof(e->etag), "%s", e->remote);
        }
        free(mine);
    }
    plat_unlock();
    free(r.reply);
    if (!ok) {
        dav.failed = true;
        snprintf(dav.message, sizeof(dav.message), _("Cannot write on the card"));
        return false;
    }
    if (kept[0]) {  // our version, to the server too
        entry_t* k = get(t, kept, true);
        if (k) return upload(k);
    }
    return true;
}

// Another ETag need not be another text: some servers give one after PUT and another in the list
static bool unchanged(const entry_t* e) {
    http_req_t r    = {.max_reply = 2 * 1024 * 1024};
    bool       same = call(&r, "GET", e->path, NULL, NULL) == 200 && hash_of(r.reply ? r.reply : "", r.reply_len) == e->hash;
    free(r.reply);
    return same;
}

static bool sync_one(table_t* t, int i) {
    entry_t* e = &t->e[i];
    bool     here = e->local != 0, there = e->remote[0] != 0, known = e->etag[0] != 0;
    bool     mine = e->local != e->hash, theirs = strcmp(e->remote, e->etag) != 0;
    if (here && there) {
        if (known && !mine && !theirs) return true;
        if (known && !theirs) return upload(e);
        return download(t, e, !known || mine);  // the same text: nothing is written
    }
    if (here) {
        if (known && !mine) {  // deleted on the server
            bool ok = true;
            plat_lock();
            if (!is_open(e->path)) {
                ok = store_trash(e->path);
                if (ok) e->gone = true, dav.removed++;
            }
            plat_unlock();
            return ok ? true : fail(_("Delete"), 0);
        }
        return upload(e);
    }
    if (there) {
        if (known && (!theirs || unchanged(e))) {  // deleted here
            http_req_t r  = {0};
            int        st = call(&r, "DELETE", e->path, e->remote[0] == '"' ? "If-Match" : NULL, e->remote);
            free(r.reply);
            if (st == 412) return true;
            if (st != 200 && st != 204 && st != 404) return fail(_("Delete"), st);
            e->gone = true;
            return true;
        }
        return download(t, e, false);
    }
    e->gone = true;
    return true;
}

bool dav_sync_now(void) {
    table_t t = {0};
    dav.failed     = false;
    dav.message[0] = 0;
    dav.sent = dav.conflicts = 0;
    if (!dav_configured()) return false;
    make_auth();
    bool ok = net_wait(20000) || fail("WiFi", -1);
    if (!ok) snprintf(dav.message, sizeof(dav.message), _("No WiFi"));
    if (ok) {
        state_load(&t);
        ok = scan_local(&t) || fail(_("Read"), 0);
        ok = ok && list(_("journal"), &t) && list("notes", &t);
    }
    if (ok) {
        int known = 0, here = 0, there = 0;
        for (int i = 0; i < t.n; i++) {
            const entry_t* e = &t.e[i];
            if (!e->etag[0]) continue;
            known++;
            here += !e->local && e->remote[0];
            there += e->local && !e->remote[0];
        }
        int most = here > there ? here : there;
        if (most > BIG_DELETE && most > known / 2) {
            fail("", 0);
            snprintf(dav.message, sizeof(dav.message), _("%d notes are gone %s. Nothing was deleted: see Server"), most,
                     here > there ? _("from the badge") : _("from the server"));
            ok = false;
        }
    }
    if (ok) {
        int n = t.n;  // conflicts add to the table while we go
        for (int i = 0; i < n && ok; i++) ok = sync_one(&t, i);
        if (ok) dav.last = time(NULL);
        state_save(&t);  // also after a failure: what was done is done
    }
    free(t.e);
    memset(auth, 0, sizeof(auth));
    return ok;
}

static void task(void* arg) {
    dav_sync_now();
    dav.running = false;
}

void dav_sync_start(void) {
    if (dav.running || !dav_configured()) return;
    dav.running = true;
    net_start();
    if (!plat_task(task, "dav", 12288)) dav.running = false;
}

void dav_forget(void) {
    char path[300];
    store_join(".sync", path, sizeof(path));
    remove(path);
    dav.last = 0;
}
