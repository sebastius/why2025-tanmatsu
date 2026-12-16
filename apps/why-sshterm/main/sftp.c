// SFTP file browser: walk the remote folders, download files to the SD card (SD_EXPORT_DIR/downloads) and upload
// files from the SD card, make folders, rename and delete. Over an open SSH session or a connection of its own.
#include "esp_attr.h"
#include "sftp.h"
// Paths that do not fit are cut short (and then fail on the server): no need for the compiler to warn.
#pragma GCC diagnostic ignored "-Wformat-truncation"
#include <dirent.h>
#include <fcntl.h>
#include <libssh/libssh.h>
#include <libssh/sftp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "sshconn.h"
#include "ui.h"

#define MAX_ENTRIES 400
#define CHUNK       16384
#define DL_DIR      SD_EXPORT_DIR "/downloads"

typedef struct {
    char     name[128];
    bool     dir;
    uint64_t size;
} entry_t;

static const char* sftp_err(sftp_session sf) {
    static const char* const codes[] = {"OK", "end of file", "no such file or folder", "permission denied",
                                        "failure", "bad message", "no connection", "connection lost",
                                        "not supported", "invalid handle", "no such path", "already exists",
                                        "write protected", "no media"};
    int e = sftp_get_error(sf);
    if (e > 0 && e < (int)(sizeof(codes) / sizeof(codes[0]))) return codes[e];
    return ssh_get_error(sf->session);
}

static int cmp_entry(const void* a, const void* b) {
    const entry_t *x = a, *y = b;
    if (x->dir != y->dir) return x->dir ? -1 : 1;
    return strcasecmp(x->name, y->name);
}

static void human_size(uint64_t n, char* out, size_t len) {
    if (n < 1024) snprintf(out, len, "%u B", (unsigned)n);
    else if (n < 1024 * 1024) snprintf(out, len, "%.1f KB", n / 1024.0);
    else if (n < 1024ull * 1024 * 1024) snprintf(out, len, "%.1f MB", n / 1048576.0);
    else snprintf(out, len, "%.2f GB", n / 1073741824.0);
}

static void join(char* out, size_t len, const char* dir, const char* name) {
    if (!strcmp(name, "..")) {
        strlcpy(out, dir, len);
        char* slash = strrchr(out, '/');
        if (slash && slash != out) *slash = 0;
        else strlcpy(out, "/", len);
        return;
    }
    snprintf(out, len, "%s%s%s", dir, dir[strlen(dir) - 1] == '/' ? "" : "/", name);
}

// Progress screen; false when Esc was pressed.
static bool progress(const char* title, const char* name, uint64_t done, uint64_t total, int64_t start) {
    static int64_t last;
    int64_t        now = esp_timer_get_time();
    if (now - last > 250000 || done == total) {
        last = now;
        char   a[16], b[16], text[256];
        double secs = (now - start) / 1e6;
        human_size(done, a, sizeof(a));
        human_size(total, b, sizeof(b));
        snprintf(text, sizeof(text), "%s\n\n%s of %s (%d%%), %.0f KB/s\n\nEsc: stop", name, a, b,
                 total ? (int)(done * 100 / total) : 100, secs > 0 ? done / 1024.0 / secs : 0.0);
        ui_busy(title, text);
    }
    ukey_t k;
    return !(ui_get_key(&k, 0) && ui_is_back(&k));
}

// ---------- local files (SD card) ----------

// Choose a file on the SD card; path gets it. Starts in SD_EXPORT_DIR (or the card's root).
static bool pick_local_file(char* path, size_t len) {
    static char dir[256] = SD_EXPORT_DIR;
    struct stat st;
    if (stat(dir, &st) != 0) strlcpy(dir, "/sd", sizeof(dir));
    entry_t* e = heap_caps_malloc(sizeof(entry_t) * MAX_ENTRIES, MALLOC_CAP_SPIRAM);
    if (!e) return false;
    bool picked = false;
    for (;;) {
        int  n  = 0;
        DIR* d  = opendir(dir);
        if (strcmp(dir, "/sd")) e[n++] = (entry_t){"..", true, 0};
        struct dirent* de;
        while (d && (de = readdir(d)) && n < MAX_ENTRIES) {
            char full[400];
            snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
            if (stat(full, &st) != 0) continue;
            entry_t* x = &e[n++];
            strlcpy(x->name, de->d_name, sizeof(x->name));
            x->dir  = S_ISDIR(st.st_mode);
            x->size = st.st_size;
        }
        if (d) closedir(d);
        qsort(e + (strcmp(dir, "/sd") ? 1 : 0), n - (strcmp(dir, "/sd") ? 1 : 0), sizeof(entry_t), cmp_entry);
        ui_item_t*   items   = heap_caps_malloc(sizeof(ui_item_t) * (n + 1), MALLOC_CAP_SPIRAM);
        EXT_RAM_BSS_ATTR static char  sizes[MAX_ENTRIES][16];
        for (int i = 0; i < n; i++) {
            if (e[i].dir) strlcpy(sizes[i], "folder", sizeof(sizes[i]));
            else human_size(e[i].size, sizes[i], sizeof(sizes[i]));
            items[i] = (ui_item_t){e[i].name, sizes[i]};
        }
        int         sel      = 0;
        const char* hints[6] = {"Back", NULL, NULL, NULL, NULL, NULL};
        char        title[64];
        snprintf(title, sizeof(title), "Upload: %.50s", dir);
        int r = ui_list(title, items, n, &sel, hints, "Choose", "Empty folder.");
        free(items);
        if (r != 'E' || n == 0) break;
        if (e[sel].dir) {
            char next[256];
            if (!strcmp(e[sel].name, "..")) join(next, sizeof(next), dir, "..");
            else snprintf(next, sizeof(next), "%s/%s", dir, e[sel].name);
            if (strncmp(next, "/sd", 3)) strlcpy(next, "/sd", sizeof(next));
            strlcpy(dir, next, sizeof(dir));
            continue;
        }
        snprintf(path, len, "%s/%s", dir, e[sel].name);
        picked = true;
        break;
    }
    free(e);
    return picked;
}

// ---------- transfers ----------

static void download(sftp_session sf, const char* rpath, const char* name, uint64_t size) {
    if (!sd_mount()) {
        ui_message("Download", "No SD card.");
        return;
    }
    mkdir(SD_EXPORT_DIR, 0700);
    mkdir(DL_DIR, 0700);
    char        lpath[300];
    struct stat st;
    snprintf(lpath, sizeof(lpath), DL_DIR "/%s", name);
    if (stat(lpath, &st) == 0 && !ui_confirm("Download", "The file is already in the downloads folder. Replace it?"))
        return;
    sftp_file rf = sftp_open(sf, rpath, O_RDONLY, 0);
    if (!rf) {
        ui_message("Download", sftp_err(sf));
        return;
    }
    FILE* lf  = fopen(lpath, "wb");
    char* buf = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    if (!lf || !buf) {
        ui_message("Download", "Cannot write to the SD card.");
        if (lf) fclose(lf);
        free(buf);
        sftp_close(rf);
        return;
    }
    uint64_t done  = 0;
    int64_t  start = esp_timer_get_time();
    bool     ok = true, stopped = false;
    for (;;) {
        ssize_t n = sftp_read(rf, buf, CHUNK);
        if (n < 0) ok = false;
        if (n <= 0) break;
        if (fwrite(buf, 1, n, lf) != (size_t)n) {
            ok = false;
            break;
        }
        done += n;
        if (!progress("Download", name, done, size, start)) {
            stopped = true;
            break;
        }
    }
    sftp_close(rf);
    ok &= fclose(lf) == 0;
    free(buf);
    if (stopped || !ok) unlink(lpath);
    char text[400];
    if (stopped) snprintf(text, sizeof(text), "Stopped.");
    else if (ok) snprintf(text, sizeof(text), "Saved as %s", lpath);
    else snprintf(text, sizeof(text), "The download failed: %s", sftp_err(sf));
    ui_message("Download", text);
}

static void upload(sftp_session sf, const char* rdir) {
    char lpath[300];
    if (!sd_mount()) {
        ui_message("Upload", "No SD card.");
        return;
    }
    if (!pick_local_file(lpath, sizeof(lpath))) return;
    const char* name = strrchr(lpath, '/') + 1;
    char        rpath[512];
    join(rpath, sizeof(rpath), rdir, name);
    sftp_attributes a = sftp_stat(sf, rpath);
    if (a) {
        sftp_attributes_free(a);
        if (!ui_confirm("Upload", "A file with this name is already there. Replace it?")) return;
    }
    struct stat st;
    FILE*       lf = fopen(lpath, "rb");
    if (!lf || stat(lpath, &st) != 0) {
        ui_message("Upload", "Cannot read the file on the SD card.");
        if (lf) fclose(lf);
        return;
    }
    sftp_file rf = sftp_open(sf, rpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    char*     buf = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    if (!rf || !buf) {
        ui_message("Upload", rf ? "Out of memory." : sftp_err(sf));
        if (rf) sftp_close(rf);
        free(buf);
        fclose(lf);
        return;
    }
    uint64_t done  = 0;
    int64_t  start = esp_timer_get_time();
    bool     ok = true, stopped = false;
    size_t   n;
    while ((n = fread(buf, 1, CHUNK, lf)) > 0) {
        if (sftp_write(rf, buf, n) != (ssize_t)n) {
            ok = false;
            break;
        }
        done += n;
        if (!progress("Upload", name, done, st.st_size, start)) {
            stopped = true;
            break;
        }
    }
    fclose(lf);
    sftp_close(rf);
    free(buf);
    if (stopped || !ok) sftp_unlink(sf, rpath);
    ui_message("Upload", stopped ? "Stopped." : ok ? "Uploaded." : sftp_err(sf));
}

// Show the start of a (text) file.
static void view(sftp_session sf, const char* rpath, const char* name) {
    sftp_file rf = sftp_open(sf, rpath, O_RDONLY, 0);
    if (!rf) {
        ui_message("View", sftp_err(sf));
        return;
    }
    char*   buf = heap_caps_malloc(4097, MALLOC_CAP_SPIRAM);
    ssize_t n   = buf ? sftp_read(rf, buf, 4096) : -1;
    sftp_close(rf);
    if (n < 0) {
        ui_message("View", "Cannot read the file.");
        free(buf);
        return;
    }
    buf[n] = 0;
    for (ssize_t i = 0; i < n; i++)
        if ((unsigned char)buf[i] < 32 && buf[i] != '\n' && buf[i] != '\t') buf[i] = '.';
    ui_message(name, n ? buf : "(empty)");
    free(buf);
}

// ---------- the browser ----------

static void browse(sftp_session sf, const char* title_host) {
    char* cwd = sftp_canonicalize_path(sf, ".");
    char  dir[512];
    strlcpy(dir, cwd ? cwd : "/", sizeof(dir));
    ssh_string_free_char(cwd);
    entry_t* e = heap_caps_malloc(sizeof(entry_t) * MAX_ENTRIES, MALLOC_CAP_SPIRAM);
    if (!e) return;
    EXT_RAM_BSS_ATTR static char sizes[MAX_ENTRIES][16];
    int         sel = 0;
    bool        reload = true;
    int         n = 0;
    for (;;) {
        if (reload) {
            ui_busy("Files", "Reading the folder...");
            n = 0;
            if (strcmp(dir, "/")) e[n++] = (entry_t){"..", true, 0};
            sftp_dir d = sftp_opendir(sf, dir);
            if (!d) {
                char text[300];
                snprintf(text, sizeof(text), "Cannot open %s: %s", dir, sftp_err(sf));
                ui_message("Files", text);
                if (!strcmp(dir, "/")) break;
                join(dir, sizeof(dir), dir, "..");
                continue;
            }
            sftp_attributes a;
            while ((a = sftp_readdir(sf, d)) && n < MAX_ENTRIES) {
                if (strcmp(a->name, ".") && strcmp(a->name, "..")) {
                    entry_t* x = &e[n++];
                    strlcpy(x->name, a->name, sizeof(x->name));
                    x->dir  = a->type == SSH_FILEXFER_TYPE_DIRECTORY;
                    x->size = a->size;
                    if (a->type == SSH_FILEXFER_TYPE_SYMLINK) {  // a link to a folder counts as a folder
                        char full[640];
                        join(full, sizeof(full), dir, a->name);
                        sftp_attributes t = sftp_stat(sf, full);
                        if (t) {
                            x->dir  = t->type == SSH_FILEXFER_TYPE_DIRECTORY;
                            x->size = t->size;
                            sftp_attributes_free(t);
                        }
                    }
                }
                sftp_attributes_free(a);
            }
            sftp_closedir(d);
            int skip = strcmp(dir, "/") ? 1 : 0;
            qsort(e + skip, n - skip, sizeof(entry_t), cmp_entry);
            reload = false;
            if (sel >= n) sel = 0;
        }
        ui_item_t* items = heap_caps_malloc(sizeof(ui_item_t) * (n + 1), MALLOC_CAP_SPIRAM);
        for (int i = 0; i < n; i++) {
            if (e[i].dir) strlcpy(sizes[i], "folder", sizeof(sizes[i]));
            else human_size(e[i].size, sizes[i], sizeof(sizes[i]));
            items[i] = (ui_item_t){e[i].name, sizes[i]};
        }
        char title[96];
        snprintf(title, sizeof(title), "%s:%.70s", title_host, dir);
        const char* hints[6] = {"Back", "Upload", "New folder", "Delete", "Rename", "Download"};
        int         r        = ui_list(title, items, n, &sel, hints, "Open", "Empty folder.");
        free(items);
        if (r == -1 || r == 0) break;
        entry_t* x = n ? &e[sel] : NULL;
        char     full[640] = "";
        if (x) join(full, sizeof(full), dir, x->name);
        if (r == 'E' && x) {
            if (x->dir) {
                char* real = sftp_canonicalize_path(sf, full);
                strlcpy(dir, real ? real : full, sizeof(dir));
                ssh_string_free_char(real);
                sel    = 0;
                reload = true;
            } else {
                static int  asel  = 0;
                ui_item_t   acts[] = {{"Download to the SD card", DL_DIR}, {"View the start", NULL}};
                const char* ah[6]  = {"Back", NULL, NULL, NULL, NULL, NULL};
                if (ui_list(x->name, acts, 2, &asel, ah, "Select", NULL) == 'E') {
                    if (asel == 0) download(sf, full, x->name, x->size);
                    else view(sf, full, x->name);
                }
            }
        }
        if (r == 1) {
            upload(sf, dir);
            reload = true;
        }
        if (r == 2) {
            char name[128] = "";
            if (ui_input("New folder", "Name of the new folder:", name, sizeof(name), false) && name[0] && !strchr(name, '/')) {
                join(full, sizeof(full), dir, name);
                if (sftp_mkdir(sf, full, 0755) != SSH_OK) ui_message("New folder", sftp_err(sf));
                reload = true;
            }
        }
        if (r == 3 && x && strcmp(x->name, "..")) {
            char text[200];
            snprintf(text, sizeof(text), "Delete %s '%s' on the server?%s", x->dir ? "the folder" : "the file", x->name,
                     x->dir ? " (only when it is empty)" : "");
            if (ui_confirm("Delete", text)) {
                int rc = x->dir ? sftp_rmdir(sf, full) : sftp_unlink(sf, full);
                if (rc != SSH_OK) ui_message("Delete", sftp_err(sf));
                reload = true;
            }
        }
        if (r == 4 && x && strcmp(x->name, "..")) {
            char name[128];
            strlcpy(name, x->name, sizeof(name));
            if (ui_input("Rename", "New name:", name, sizeof(name), false) && name[0] && strcmp(name, x->name) &&
                !strchr(name, '/')) {
                char to[640];
                join(to, sizeof(to), dir, name);
                if (sftp_rename(sf, full, to) != SSH_OK) ui_message("Rename", sftp_err(sf));
                reload = true;
            }
        }
        if (r == 5 && x && !x->dir) download(sf, full, x->name, x->size);
    }
    free(e);
}

static void run(ssh_session ssh, const char* name) {
    ui_busy("Files", "Starting SFTP...");
    sftp_session sf = sftp_new(ssh);
    if (!sf || sftp_init(sf) != SSH_OK) {
        char text[256];
        snprintf(text, sizeof(text), "The server does not offer SFTP: %s", ssh_get_error(ssh));
        ui_message("Files", text);
        if (sf) sftp_free(sf);
        return;
    }
    browse(sf, name);
    sftp_free(sf);
}

void sftp_browse_session(session_t* s) {
    ssh_session ssh = ssh_conn_handle(s);
    if (ssh) run(ssh, s->h.name);
}

void sftp_browse_host(const host_t* h) {
    ssh_session ssh = ssh_open_plain(h);
    if (!ssh) return;
    run(ssh, h->name);
    ssh_disconnect(ssh);
    ssh_free(ssh);
}
