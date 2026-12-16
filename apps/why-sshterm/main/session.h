// Terminal sessions: an SSH connection or a serial port with its own terminal. Up to MAX_SESSIONS are open at
// once; the one on screen is read in session_run, the others in the background (sessions_poll, via ui_idle).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "store.h"
#include "term.h"

#define MAX_SESSIONS 4

typedef struct session session_t;

// What a connection type (sshconn.c, serial.c) provides.
typedef struct {
    // >0: bytes read, 0: nothing now, <0: the connection ended (s->reason, s->lost set by the backend)
    int (*read)(session_t* s, char* buf, int len);
    bool (*write)(session_t* s, const char* data, int len);
    void (*resize)(session_t* s, int cols, int rows);  // may be NULL
    void (*tick)(session_t* s);                        // about every 100 ms (keepalives); may be NULL
    bool (*reconnect)(session_t* s);                   // may use the UI; NULL = not possible
    void (*send_break)(session_t* s);                  // NULL = not possible
    void (*close)(session_t* s);                       // frees s->conn
    const char* (*status)(session_t* s);               // short text for the status bar; may be NULL
} conn_ops_t;

struct session {
    host_t            h;
    const conn_ops_t* ops;
    void*             conn;
    term_t*           t;
    int               cols, rows, x0, y0;
    int               scroll;
    bool              ended;       // the connection is gone
    bool              lost;        // ...by an error (dropped connection), not because the other side ended it
    char              reason[160];
    bool              echo;        // local echo of what is typed (serial option)
    bool              typing;      // output now comes from the keyboard or a snippet
    bool              bell;        // the bell rang (not yet signalled)
    bool              unseen;      // output arrived while it was in the background
    bool              busy;        // the backend is in a dialog: no background reads
    int               retries;     // automatic reconnects since it dropped
    int64_t           next_retry;  // time of the next automatic reconnect, 0 = none
    int64_t           flash_until;
    FILE*             log;
    char              out[1024];
    int               out_len;
    char              echo_buf[256];
    int               echo_len;
};

// Open a session for the host (asks what it must: passwords, host keys); NULL after telling the user why not.
session_t* session_open(const host_t* h);
void       session_close(session_t* s);
// Show the session full screen until you leave it: returns the session to show next, NULL for the host list.
session_t* session_run(session_t* s);
int        sessions_count(void);
session_t* sessions_get(int i);
void       sessions_poll(void);
void       sessions_close_all(void);

// Terminal size for the current font (and status bar).
void session_geometry(int* cols, int* rows, int* x0, int* y0);
// A line from the app in the terminal, e.g. "[Connection lost]" (dim, on a line of its own).
void session_print(session_t* s, const char* text);
// Send bytes as if typed (snippets, special keys).
void session_send(session_t* s, const char* data, int len);
bool session_log(session_t* s, bool on);  // start/stop writing the session to the SD card

// Connection types
bool ssh_conn_open(session_t* s);     // sshconn.c
bool serial_conn_open(session_t* s);  // serial.c
