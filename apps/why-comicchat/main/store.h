// Settings and IRC servers of Comic Chat, in the internal flash (/int/comicchat).
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STORE_DIR   "/int/comicchat"
#define MAX_SERVERS 24

enum { SERVER_IRC = 0, SERVER_LOUNGE = 1 };

typedef struct {
    char name[32];
    char host[64];
    int  port;
    bool tls;
    char channel[128];  // comma separated: joined on connecting
    char password[64];  // IRC: server password; The Lounge: account password ("" = none)
    int  kind;          // SERVER_IRC or SERVER_LOUNGE
    char path[64];      // The Lounge: where it lives on the web server, e.g. "/"
    char user[48];      // The Lounge: account name
    char token[160];    // The Lounge: session token of an earlier login
} server_t;

typedef struct {
    int  theme;          // UI theme
    char nick[17];
    char realname[48];
    int  character;      // own character, -1 = automatic
    int  background;     // index in ART_BGS
    bool text_mode;      // start in the plain IRC view instead of the comic
    int  text_font;      // plain IRC view: index in fonts[]
    int  text_theme;     // both chat views (bars, input box, text view): index in themes[]
} settings_t;

extern server_t   servers[MAX_SERVERS];
extern int        servers_count;
extern settings_t settings;

bool store_init(void);  // mount /int, load everything (defaults on first start)
void servers_save(void);
void settings_save(void);

#ifdef __cplusplus
}
#endif
