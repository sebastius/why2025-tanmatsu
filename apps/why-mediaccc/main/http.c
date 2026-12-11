// HTTP(S) for the media.ccc.de API, pictures, subtitles and the videos (cdn.media.ccc.de redirects to a mirror)
#include "http.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char* TAG = "http";

struct http_stream {
    esp_http_client_handle_t c;
    int64_t                  left;  // bytes still to come, -1 unknown
};

static esp_http_client_handle_t new_client(const char* url) {
    esp_http_client_config_t cfg = {
        .url                   = url,
        .crt_bundle_attach     = esp_crt_bundle_attach,
        .timeout_ms            = 15000,
        .buffer_size           = 8192,
        .buffer_size_tx        = 2048,
        .user_agent            = "why2025-badge-mediaccc",
        .disable_auto_redirect = true,  // done below: also for the streaming reads
        .keep_alive_enable     = true,
    };
    return esp_http_client_init(&cfg);
}

static http_stream_t* open_once(const char* url, int64_t offset, int* status, int64_t* total);

// With retries: right after WiFi connects, the first DNS lookups sometimes fail
http_stream_t* http_open(const char* url, int64_t offset, int* status, int64_t* total) {
    for (int attempt = 0;; attempt++) {
        http_stream_t* s = open_once(url, offset, status, total);
        if (s || *status != -1 || attempt == 2) return s;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static http_stream_t* open_once(const char* url, int64_t offset, int* status, int64_t* total) {
    *status = -1;
    if (total) *total = -1;
    esp_http_client_handle_t c = new_client(url);
    if (!c) return NULL;
    for (int hop = 0; hop < 6; hop++) {
        char range[48];
        snprintf(range, sizeof(range), "bytes=%lld-", (long long)offset);
        esp_http_client_set_header(c, "Range", range);
        esp_err_t oe = esp_http_client_open(c, 0);
        if (oe != ESP_OK) {
            ESP_LOGW(TAG, "open %s: %s", url, esp_err_to_name(oe));
            break;
        }
        int64_t len = esp_http_client_fetch_headers(c);
        int     st  = esp_http_client_get_status_code(c);
        ESP_LOGI(TAG, "hop %d: HTTP %d, length %lld, offset %lld", hop, st, (long long)len, (long long)offset);
        if (st == 301 || st == 302 || st == 303 || st == 307 || st == 308) {
            char* loc = NULL;
            esp_http_client_get_header(c, "Location", &loc);
            ESP_LOGI(TAG, "redirect to %s", loc ? loc : "?");
            esp_http_client_set_redirection(c);  // takes the Location
            esp_http_client_close(c);
            continue;
        }
        *status = st;
        if (st != 200 && st != 206) break;
        if (st == 200 && offset > 0) {  // no ranges on this server: skip to the offset
            char    skip[1024];
            int64_t todo = offset;
            while (todo > 0) {
                int n = esp_http_client_read(c, skip, todo < (int64_t)sizeof(skip) ? (int)todo : (int)sizeof(skip));
                if (n <= 0) break;
                todo -= n;
            }
            if (todo > 0) break;
            if (len > 0) len -= offset;
        }
        if (total) {
            char* cr = NULL;
            if (st == 206 && esp_http_client_get_header(c, "Content-Range", &cr) == ESP_OK && cr) {
                const char* slash = strchr(cr, '/');
                if (slash && slash[1] != '*') *total = atoll(slash + 1);
            } else if (len >= 0) {
                *total = offset + len;
            }
        }
        http_stream_t* s = calloc(1, sizeof(*s));
        if (!s) break;
        s->c    = c;
        s->left = len;
        return s;
    }
    esp_http_client_cleanup(c);
    return NULL;
}

int http_read(http_stream_t* s, void* buf, int len) {
    if (s->left == 0) return 0;
    int n = esp_http_client_read(s->c, buf, len);
    if (n > 0) {
        if (s->left > 0) s->left -= n;
        return n;
    }
    if (n == 0 && s->left < 0) return 0;  // no length given: the end
    return -1;                            // an error, or the connection ended early
}

void http_close(http_stream_t* s) {
    if (!s) return;
    esp_http_client_close(s->c);
    esp_http_client_cleanup(s->c);
    free(s);
}

int http_get(const char* url, char** out, size_t* len, size_t max) {
    *out = NULL;
    *len = 0;
    int            status;
    int64_t        total;
    http_stream_t* s = http_open(url, 0, &status, &total);
    if (!s) return status;
    size_t cap = total > 0 && (size_t)total < max ? (size_t)total + 1 : 65536;
    char*  buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    size_t n   = 0;
    while (buf) {
        if (n + 4096 + 1 > cap) {
            if (cap >= max + 1) break;
            size_t ncap = cap * 2 > max + 1 ? max + 1 : cap * 2;
            char*  nb   = heap_caps_realloc(buf, ncap, MALLOC_CAP_SPIRAM);
            if (!nb) break;
            buf = nb, cap = ncap;
        }
        size_t room = cap - n - 1;
        int    r    = http_read(s, buf + n, room > 4096 ? 4096 : (int)room);
        if (r < 0) {
            status = -1;
            break;
        }
        if (r == 0) break;
        n += r;
        if (n >= max) break;
    }
    http_close(s);
    if (!buf || status < 0) {
        free(buf);
        return status < 0 ? -1 : status;
    }
    buf[n] = 0;
    *out   = buf;
    *len   = n;
    ESP_LOGD(TAG, "%s: %d, %u bytes", url, status, (unsigned)n);
    return status == 206 ? 200 : status;
}
