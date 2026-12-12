// The Immich server's REST API, over one kept-alive HTTP(S) connection (a TLS handshake costs the badge about a
// second, so the thumbnails of a page all come through the same connection).
#include "immich.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char* TAG = "immich";

im_account_t im_account;

// ---- the account ----

static void get_str(nvs_handle_t h, const char* key, char* out, size_t len) {
    size_t n = len;
    if (nvs_get_str(h, key, out, &n) != ESP_OK) out[0] = 0;
}

void im_load(void) {
    memset(&im_account, 0, sizeof(im_account));
    nvs_handle_t h;
    if (nvs_open("immich", NVS_READONLY, &h) != ESP_OK) return;
    get_str(h, "server", im_account.server, sizeof(im_account.server));
    get_str(h, "key", im_account.key, sizeof(im_account.key));
    get_str(h, "token", im_account.token, sizeof(im_account.token));
    get_str(h, "email", im_account.email, sizeof(im_account.email));
    nvs_close(h);
}

void im_save(void) {
    nvs_handle_t h;
    if (nvs_open("immich", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "server", im_account.server);
    nvs_set_str(h, "key", im_account.key);
    nvs_set_str(h, "token", im_account.token);
    nvs_set_str(h, "email", im_account.email);
    nvs_commit(h);
    nvs_close(h);
}

bool im_configured(void) { return im_account.server[0] && (im_account.key[0] || im_account.token[0]); }

void im_set_server(const char* typed) {
    while (*typed == ' ') typed++;
    char s[sizeof(im_account.server)];
    if (strstr(typed, "://")) snprintf(s, sizeof(s), "%s", typed);
    else snprintf(s, sizeof(s), "http://%s", typed);
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '/')) s[--n] = 0;
    if (n >= 4 && strcmp(s + n - 4, "/api") == 0) s[n -= 4] = 0;
    while (n && s[n - 1] == '/') s[--n] = 0;
    snprintf(im_account.server, sizeof(im_account.server), "%s", s);
}

// ---- HTTP ----

static esp_http_client_handle_t client;
static SemaphoreHandle_t        lock;

typedef struct {
    char*  buf;
    size_t len, cap, max;
    bool   overflow;
    char*  ctype;
    size_t ctype_len;
} sink_t;

static esp_err_t on_event(esp_http_client_event_t* e) {
    sink_t* s = e->user_data;
    if (!s) return ESP_OK;
    if (e->event_id == HTTP_EVENT_ON_HEADER && s->ctype && strcasecmp(e->header_key, "Content-Type") == 0) {
        snprintf(s->ctype, s->ctype_len, "%s", e->header_value);
    } else if (e->event_id == HTTP_EVENT_ON_DATA && e->data_len > 0) {
        if (s->len + e->data_len + 1 > s->cap) {
            size_t ncap = s->cap ? s->cap : 16384;
            while (ncap < s->len + e->data_len + 1) ncap *= 2;
            if (ncap > s->max + 1) ncap = s->max + 1;
            if (s->len + e->data_len + 1 > ncap) {
                s->overflow = true;
                return ESP_OK;
            }
            char* nb = heap_caps_realloc(s->buf, ncap, MALLOC_CAP_SPIRAM);
            if (!nb) {
                s->overflow = true;
                return ESP_OK;
            }
            s->buf = nb;
            s->cap = ncap;
        }
        memcpy(s->buf + s->len, e->data, e->data_len);
        s->len += e->data_len;
    }
    return ESP_OK;
}

static void drop_client(void) {
    if (client) esp_http_client_cleanup(client);
    client = NULL;
}

int im_request(const char* method, const char* path, const char* body, char** out, size_t* len, size_t max,
               char* ctype, size_t ctype_len) {
    if (out) *out = NULL;
    if (len) *len = 0;
    if (ctype && ctype_len) ctype[0] = 0;
    if (!im_account.server[0]) return -1;
    if (!lock) lock = xSemaphoreCreateMutex();
    xSemaphoreTake(lock, portMAX_DELAY);

    char url[sizeof(im_account.server) + 300];
    snprintf(url, sizeof(url), "%s/api%s", im_account.server, path);
    int status = -1;
    for (int attempt = 0; attempt < 3 && status < 0; attempt++) {
        if (attempt) vTaskDelay(pdMS_TO_TICKS(attempt == 1 ? 200 : 1000));  // a kept-alive connection the server
                                                                            // closed, or DNS just after WiFi came up
        sink_t s = {.max = max ? max : (8 << 20), .ctype = ctype, .ctype_len = ctype_len};
        if (!client) {
            esp_http_client_config_t cfg = {
                .url               = url,
                .crt_bundle_attach = esp_crt_bundle_attach,
                .timeout_ms        = 20000,
                .buffer_size       = 8192,
                .buffer_size_tx    = 2048,
                .user_agent        = "why2025-badge-immich",
                .keep_alive_enable = true,
                .event_handler     = on_event,
            };
            client = esp_http_client_init(&cfg);
            if (!client) break;
        } else {
            esp_http_client_set_url(client, url);
        }
        esp_http_client_set_user_data(client, &s);
        esp_http_client_set_method(client, strcmp(method, "POST") == 0  ? HTTP_METHOD_POST
                                           : strcmp(method, "PUT") == 0 ? HTTP_METHOD_PUT
                                                                        : HTTP_METHOD_GET);
        esp_http_client_delete_header(client, "x-api-key");
        esp_http_client_delete_header(client, "Authorization");
        if (im_account.key[0]) {
            esp_http_client_set_header(client, "x-api-key", im_account.key);
        } else if (im_account.token[0]) {
            char auth[sizeof(im_account.token) + 8];
            snprintf(auth, sizeof(auth), "Bearer %s", im_account.token);
            esp_http_client_set_header(client, "Authorization", auth);
        }
        esp_http_client_set_header(client, "Accept", "application/json, image/*");
        if (body) {
            esp_http_client_set_header(client, "Content-Type", "application/json");
            esp_http_client_set_post_field(client, body, strlen(body));
        } else {
            esp_http_client_set_post_field(client, NULL, 0);
        }
        esp_err_t err = esp_http_client_perform(client);
        if (err == ESP_OK) {
            status = esp_http_client_get_status_code(client);
            if (s.overflow) {
                ESP_LOGW(TAG, "%s: more than %u bytes", path, (unsigned)s.max);
                status = -2;
            }
        } else {
            ESP_LOGW(TAG, "%s %s: %s", method, path, esp_err_to_name(err));
            drop_client();
        }
        if (status >= 0 && out && s.buf) {
            s.buf[s.len] = 0;
            *out         = s.buf;
            if (len) *len = s.len;
            s.buf = NULL;
        } else if (status >= 0 && out) {
            *out = heap_caps_calloc(1, 1, MALLOC_CAP_SPIRAM);  // an empty body
        }
        free(s.buf);
        if (status == -2) break;
    }
    if (client) esp_http_client_set_user_data(client, NULL);
    xSemaphoreGive(lock);
    ESP_LOGD(TAG, "%s %s: %d", method, path, status);
    return status;
}

cJSON* im_json(const char* method, const char* path, cJSON* body, int* status) {
    char* b  = body ? cJSON_PrintUnformatted(body) : NULL;
    char* o  = NULL;
    int   st = im_request(method, path, b, &o, NULL, 8 << 20, NULL, 0);
    cJSON_free(b);
    if (status) *status = st;
    cJSON* j = st >= 200 && st < 300 && o ? cJSON_Parse(o) : NULL;
    if (st >= 300 && o) ESP_LOGW(TAG, "%s %s: HTTP %d %.200s", method, path, st, o);
    free(o);
    return j;
}

const char* im_status_text(int status) {
    switch (status) {
        case -1: return "No connection to the server. Check the address and the WiFi.";
        case 401: return "The server did not accept the API key or the login (401).";
        case 403: return "The API key lacks a permission this app needs (403).";
        case 404: return "Not found (404). Is the address that of an Immich server?";
        default: {
            static char s[48];
            snprintf(s, sizeof(s), "The server answered HTTP %d.", status);
            return s;
        }
    }
}

const char* im_login(const char* email, const char* password) {
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "email", email);
    cJSON_AddStringToObject(body, "password", password);
    char saved_key[sizeof(im_account.key)];
    snprintf(saved_key, sizeof(saved_key), "%s", im_account.key);
    im_account.key[0]   = 0;
    im_account.token[0] = 0;
    int    st;
    cJSON* r = im_json("POST", "/auth/login", body, &st);
    cJSON_Delete(body);
    const cJSON* t = cJSON_GetObjectItem(r, "accessToken");
    if (!cJSON_IsString(t)) {
        cJSON_Delete(r);
        snprintf(im_account.key, sizeof(im_account.key), "%s", saved_key);
        return st == 401 ? "Wrong e-mail address or password." : im_status_text(st);
    }
    snprintf(im_account.token, sizeof(im_account.token), "%s", t->valuestring);
    snprintf(im_account.email, sizeof(im_account.email), "%s", email);
    cJSON_Delete(r);
    return NULL;
}

const char* im_check(char* name, size_t name_len) {
    int    st;
    cJSON* r = im_json("GET", "/users/me", NULL, &st);
    if (!r) return im_status_text(st);
    const cJSON* n = cJSON_GetObjectItem(r, "name");
    snprintf(name, name_len, "%s", cJSON_IsString(n) ? n->valuestring : "?");
    cJSON_Delete(r);
    return NULL;
}
