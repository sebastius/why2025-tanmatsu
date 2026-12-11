#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// GET a URL into a buffer in PSRAM (NUL terminated), following redirects. HTTP status, or -1 without a connection.
// *out must be freed. max: the most bytes to accept.
int http_get(const char* url, char** out, size_t* len, size_t max);

// A GET that streams: open at a byte offset (Range), then read in parts. Follows redirects.
typedef struct http_stream http_stream_t;
// NULL when it fails; *status gets the HTTP status (or -1). *total: the size of the whole file, or -1.
http_stream_t* http_open(const char* url, int64_t offset, int* status, int64_t* total);
int            http_read(http_stream_t* s, void* buf, int len);  // > 0 bytes, 0 at the end, < 0 on an error
void           http_close(http_stream_t* s);
