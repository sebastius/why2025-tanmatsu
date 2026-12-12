// The Immich server's REST API (https://immich.app/docs/api), over one kept-alive HTTP(S) connection
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"

// The account, kept in NVS (namespace "immich")
typedef struct {
    char server[160];  // e.g. http://192.168.1.10:2283 (without /api)
    char key[128];     // API key, or empty
    char token[160];   // access token from logging in with e-mail and password, or empty
    char email[96];    // the e-mail address used to log in (to fill in again)
} im_account_t;
extern im_account_t im_account;

void im_load(void);
void im_save(void);
bool im_configured(void);  // a server and a key or a token
// Normalise what the user typed: add http:// when no scheme is given, drop a trailing / and /api
void im_set_server(const char* typed);

// A request to <server>/api<path>. body: JSON for POST/PUT, or NULL. Returns the HTTP status, or -1 without a
// connection. *out (when not NULL) gets the response in PSRAM, NUL terminated; free it. ctype (optional) gets the
// Content-Type.
int im_request(const char* method, const char* path, const char* body, char** out, size_t* len, size_t max,
               char* ctype, size_t ctype_len);
// The same, the response parsed as JSON (NULL on any failure; *status gets the HTTP status)
cJSON* im_json(const char* method, const char* path, cJSON* body, int* status);

// Log in with e-mail and password: stores the access token. Returns NULL or an error text.
const char* im_login(const char* email, const char* password);
// Check the account: returns NULL and the user's name, or an error text
const char* im_check(char* name, size_t name_len);
// A short text for an HTTP status
const char* im_status_text(int status);
