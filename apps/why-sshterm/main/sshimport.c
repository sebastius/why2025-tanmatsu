// Import an OpenSSH client config (~/.ssh/config) from the SD card into the address book.
// Used: Host (the first name without wildcards), HostName, User, Port, IdentityFile (the badge key with the same
// file name), ProxyJump (another imported or existing entry), RemoteCommand. Other keywords are skipped.
#include "sshimport.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "store.h"

static void trim(char* s) {
    char* p = s;
    while (isspace((unsigned char)*p)) p++;
    memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

typedef struct {
    host_t h;
    bool   valid;
    char   jump_raw[64];
} imp_t;

int ssh_config_import(const char* path, char* report, size_t report_len) {
    FILE* f = fopen(path, "r");
    if (!f) {
        snprintf(report, report_len, "Cannot open %s.", path);
        return -1;
    }
    imp_t* list = heap_caps_calloc(MAX_HOSTS, sizeof(imp_t), MALLOC_CAP_SPIRAM);
    if (!list) {
        fclose(f);
        snprintf(report, report_len, "Out of memory.");
        return -1;
    }
    int   n = 0, missing_keys = 0;
    imp_t* cur = NULL;
    char  line[300];
    while (fgets(line, sizeof(line), f)) {
        char* hash = strchr(line, '#');
        if (hash) *hash = 0;
        trim(line);
        if (!line[0]) continue;
        // "Key value" or "Key=value"
        char* sep = line;
        while (*sep && !isspace((unsigned char)*sep) && *sep != '=') sep++;
        char* val = sep;
        if (*val) *val++ = 0;
        while (*val == '=' || isspace((unsigned char)*val)) val++;
        trim(val);
        if (val[0] == '"') {
            memmove(val, val + 1, strlen(val));
            char* q = strchr(val, '"');
            if (q) *q = 0;
        }
        if (!strcasecmp(line, "Match")) {
            cur = NULL;
            continue;
        }
        if (!strcasecmp(line, "Host")) {
            cur = NULL;
            char* name = strtok(val, " \t");
            for (; name; name = strtok(NULL, " \t"))
                if (!strpbrk(name, "*?!")) break;
            if (!name || n >= MAX_HOSTS) continue;
            cur = &list[n++];
            host_defaults(&cur->h, HOST_SSH);
            strlcpy(cur->h.name, name, sizeof(cur->h.name));
            strlcpy(cur->h.host, name, sizeof(cur->h.host));
            cur->valid = true;
            continue;
        }
        if (!cur) continue;
        if (!strcasecmp(line, "HostName")) strlcpy(cur->h.host, val, sizeof(cur->h.host));
        else if (!strcasecmp(line, "User")) strlcpy(cur->h.user, val, sizeof(cur->h.user));
        else if (!strcasecmp(line, "Port") && atoi(val) > 0) cur->h.port = atoi(val);
        else if (!strcasecmp(line, "ProxyJump") && strcasecmp(val, "none")) strlcpy(cur->jump_raw, val, sizeof(cur->jump_raw));
        else if (!strcasecmp(line, "RemoteCommand")) {
            strlcpy(cur->h.command, val, sizeof(cur->h.command));
            cur->h.command_exec = true;
        } else if (!strcasecmp(line, "IdentityFile") && !cur->h.key[0]) {
            const char* base = strrchr(val, '/');
            base             = base ? base + 1 : val;
            char name[NAME_LEN];
            strlcpy(name, base, sizeof(name));
            if (key_exists(name)) strlcpy(cur->h.key, name, sizeof(cur->h.key));
            else missing_keys++;
        }
    }
    fclose(f);
    // ProxyJump: the first hop, if it is an entry (imported or already in the address book)
    int added = 0, skipped = 0, jumps_dropped = 0;
    for (int i = 0; i < n; i++) {
        imp_t* x = &list[i];
        if (x->jump_raw[0]) {
            char hop[64];
            strlcpy(hop, x->jump_raw, sizeof(hop));
            hop[strcspn(hop, ",")] = 0;
            char* at   = strchr(hop, '@');
            char* name = at ? at + 1 : hop;
            name[strcspn(name, ":")] = 0;
            bool found = host_find(name) != NULL;
            for (int k = 0; k < n && !found; k++) found = !strcmp(list[k].h.name, name);
            if (found) strlcpy(x->h.jump, name, sizeof(x->h.jump));
            else jumps_dropped++;
        }
        if (host_find(x->h.name)) {
            skipped++;
            continue;
        }
        if (hosts_count >= MAX_HOSTS) break;
        hosts[hosts_count++] = x->h;
        added++;
    }
    free(list);
    if (added) hosts_save();
    int o = snprintf(report, report_len, "%d host%s added", added, added == 1 ? "" : "s");
    if (skipped) o += snprintf(report + o, report_len - o, ", %d already in the address book (skipped)", skipped);
    o += snprintf(report + o, report_len - o, ".");
    if (missing_keys)
        o += snprintf(report + o, report_len - o,
                      "\n\n%d IdentityFile key%s not on the badge: import them in Keys (same file name) and choose "
                      "them in the host.",
                      missing_keys, missing_keys == 1 ? " is" : "s are");
    if (jumps_dropped)
        snprintf(report + o, report_len - o, "\n\n%d ProxyJump host%s not in the config: set the jump host by hand.",
                 jumps_dropped, jumps_dropped == 1 ? " is" : "s are");
    return added;
}
