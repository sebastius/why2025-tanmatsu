// The app on a PC, without a window: keys come from a script on stdin, screenshots go to files. See test.py.
//   type <text>     key <name> [ctrl] [shift] [alt]     shot <file>     wait <ms>     waitsync     net <0|1>
#include <arpa/inet.h>
#include <netdb.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "app.h"

bool shot_now(uint8_t** out, size_t* len);

static pthread_mutex_t lock;
static char            dir[300], conf[300];
static net_state_t     net;
static bool            online;
static int             bright[2] = {-2, -2};

bool plat_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&lock, &a);
    snprintf(dir, sizeof(dir), "%s/notes", getenv("LOGBOOK_HOME"));
    snprintf(conf, sizeof(conf), "%s/config", getenv("LOGBOOK_HOME"));
    mkdir(conf, 0755);
    online = !getenv("LOGBOOK_OFFLINE");
    return true;
}
void plat_present(const uint16_t* c) { (void)c; }
int64_t plat_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000ll + t.tv_nsec / 1000000;
}
void     plat_sleep(int ms) { usleep(ms * 1000); }
uint32_t plat_random(void) {
    const char* fixed = getenv("LOGBOOK_RANDOM");
    return fixed ? (uint32_t)atoi(fixed) : arc4random();
}
void* plat_alloc(size_t n) { return calloc(1, n); }
void* plat_realloc(void* p, size_t n) { return realloc(p, n); }
void  plat_lock(void) { pthread_mutex_lock(&lock); }
void  plat_unlock(void) { pthread_mutex_unlock(&lock); }
typedef struct { void (*fn)(void*); } start_t;
static void* go(void* p) {
    start_t s = *(start_t*)p;
    free(p);
    s.fn(NULL);
    return NULL;
}
bool plat_task(void (*fn)(void*), const char* name, int stack) {
    (void)name, (void)stack;
    pthread_t t;
    start_t*  s = malloc(sizeof(*s));
    s->fn       = fn;
    return pthread_create(&t, NULL, go, s) == 0 && pthread_detach(t) == 0;
}
int         plat_battery(void) { return 80; }
static long offset;
bool        plat_set_time(int64_t t) { offset = t; return true; }  // the test's clock: see clock_gettime below
time_t      time(time_t* out) {
    const char* fixed = getenv("LOGBOOK_TIME");
    time_t      t     = offset ? offset : fixed ? atol(fixed) : 1767225000;
    if (!fixed && !offset) {
        struct timespec s;
        clock_gettime(CLOCK_REALTIME, &s);
        t = s.tv_sec;
    }
    if (out) *out = t;
    return t;
}
const char* plat_notes_dir(void) { return dir; }
const char* plat_config_dir(void) { return conf; }
bool        plat_on_sd(void) { return true; }
int         plat_brightness_get(bool keyboard) { return bright[keyboard]; }
void        plat_brightness_prepare(void) { bright[0] = bright[1] = 60; }
bool        plat_brightness_set(bool keyboard, int p) { bright[keyboard] = p; return true; }
void        plat_launcher_theme(launcher_theme_t* t) {
    *t = (launcher_theme_t){.dark = true, .style = ON_TANMATSU ? 0 : 1, .pattern = ON_TANMATSU ? 1 : 4};
}
void plat_exit(void) { exit(0); }

static const char* const names[] = {"none", "char", "esc", "enter", "tab", "backspace", "delete", "left", "right", "up", "down", "home",
                                    "end", "pgup", "pgdn", "cross", "triangle", "square", "circle", "cloud", "diamond"};
bool plat_key_waiting(void) { return false; }
bool plat_key(key_ev_t* k, int timeout_ms) {
    static char line[4000], *typing;
    (void)timeout_ms;
    if (typing && *typing) {
        *k = (key_ev_t){.code = K_CHAR};
        if (*typing == '\n') k->code = K_ENTER, typing++;
        else {
            const char* p = typing;
            k->cp         = utf8_next(&p);
            typing        = (char*)p;
        }
        return true;
    }
    typing = NULL;
    if (!fgets(line, sizeof(line), stdin)) {
        fprintf(stderr, "end of script\n");
        exit(0);
    }
    line[strcspn(line, "\n")] = 0;
    char* arg                 = strchr(line, ' ');
    if (arg) *arg++ = 0;
    if (!strcmp(line, "type")) {
        char* o = arg;
        for (char* p = arg; *p; p++) *o++ = p[0] == '\\' && p[1] == 'n' ? (p++, '\n') : *p;
        *o     = 0;
        typing = arg;
        return false;
    }
    if (!strcmp(line, "wait")) {
        usleep(atoi(arg) * 1000);
        return false;
    }
    if (!strcmp(line, "waitsync")) {
        for (int i = 0; i < 1000 && dav.running; i++) usleep(10000);
        printf("sync failed=%d sent=%d received=%d conflicts=%d removed=%d %s\n", dav.failed, dav.sent, dav.received,
               dav.conflicts, dav.removed, dav.message);
        fflush(stdout);
        return false;
    }
    if (!strcmp(line, "code")) {
        printf("code %s\n", web_code());
        fflush(stdout);
        return false;
    }
    if (!strcmp(line, "shot")) {
        uint8_t* png;
        size_t   len;
        FILE*    f = shot_now(&png, &len) ? fopen(arg, "wb") : NULL;
        if (!f) return false;
        fwrite(png, 1, len, f);
        fclose(f);
        free(png);
        printf("shot %s\n", arg);
        fflush(stdout);
        return false;
    }
    if (!strcmp(line, "key")) {
        char* mod = strchr(arg, ' ');
        if (mod) *mod++ = 0;
        *k = (key_ev_t){0};
        if (mod && strstr(mod, "ctrl")) k->mods |= MOD_CTRL;
        if (mod && strstr(mod, "shift")) k->mods |= MOD_SHIFT;
        if (strlen(arg) == 1) k->code = K_CHAR, k->cp = *arg;
        for (int i = 0; i < (int)(sizeof(names) / sizeof(*names)); i++)
            if (!strcmp(names[i], arg)) k->code = i;
        if (k->code) return true;
    }
    if (*line) fprintf(stderr, "? %s\n", line), exit(2);
    return false;
}

net_state_t net_state(void) { return net; }
void        net_start(void) { net = online ? NET_CONNECTED : NET_FAILED; }
bool        net_wait(int ms) { (void)ms; return net == NET_CONNECTED; }
bool        net_own_start(void) { net = NET_OWN; return true; }
void        net_own_stop(void) { net = NET_OFF; }
const char* net_own_ssid(void) { return "logbook-4821"; }
const char* net_own_password(void) { return "kqmvtrsa"; }
const char* net_address(void) { return net == NET_OWN ? "192.168.4.1" : "192.168.1.23"; }

int http_request(http_req_t* r) {  // http:// only
    char host[100], port[8] = "80", head[3000];
    r->reply = NULL, r->reply_len = 0, r->etag[0] = 0;
    if (strncmp(r->url, "http://", 7)) return -1;
    const char* path = strchr(r->url + 7, '/');
    snprintf(host, sizeof(host), "%.*s", (int)(path - r->url - 7), r->url + 7);
    char* c = strchr(host, ':');
    if (c) *c = 0, snprintf(port, sizeof(port), "%s", c + 1);
    struct addrinfo *ai, hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
    if (getaddrinfo(host, port, &hints, &ai)) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(fd, ai->ai_addr, ai->ai_addrlen)) return close(fd), freeaddrinfo(ai), -1;
    freeaddrinfo(ai);
    int n = snprintf(head, sizeof(head), "%s %s HTTP/1.0\r\nHost: %s:%s\r\nContent-Length: %zu\r\n", r->method, path, host, port, r->body_len);
    for (int i = 0; i < 6 && r->headers[i]; i += 2) n += snprintf(head + n, sizeof(head) - n, "%s: %s\r\n", r->headers[i], r->headers[i + 1]);
    n += snprintf(head + n, sizeof(head) - n, "\r\n");
    if (write(fd, head, n) != n || write(fd, r->body ? r->body : "", r->body_len) != (ssize_t)r->body_len) return close(fd), -1;
    char*  all = NULL;
    size_t len = 0;
    for (ssize_t k = 1; k > 0; len += k) {
        all = realloc(all, len + 65537);
        k   = read(fd, all + len, 65536);
        if (k < 0) k = 0;
    }
    close(fd);
    all[len]   = 0;
    char* body = strstr(all, "\r\n\r\n");
    int   st   = -1;
    if (!body || sscanf(all, "HTTP/%*s %d", &st) != 1) return free(all), -1;
    *body = 0;
    char* e = strcasestr(all, "\r\netag:");
    if (e) {
        e += 7;
        while (*e == ' ') e++;
        snprintf(r->etag, sizeof(r->etag), "%.*s", (int)strcspn(e, "\r"), e);
    }
    r->reply_len = len - (body + 4 - all);
    r->reply     = malloc(r->reply_len + 1);
    memcpy(r->reply, body + 4, r->reply_len + 1);
    free(all);
    return st;
}
