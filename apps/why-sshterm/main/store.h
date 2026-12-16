#pragma once
#include <stdbool.h>
#include <stddef.h>

#define STORE_DIR        "/int/sshterm"
#define STORE_KEYS_DIR   STORE_DIR "/keys"
#define STORE_KNOWNHOSTS STORE_DIR "/known_hosts"
#define SD_EXPORT_DIR    "/sd/sshterm"

#define MAX_HOSTS 64
#define MAX_KEYS  16
#define NAME_LEN  32

enum { HOST_SSH = 0, HOST_SERIAL = 1 };
enum { HOST_VIA_AUTO = 0, HOST_VIA_DIRECT = 1, HOST_VIA_TAILSCALE = 2, HOST_VIA_WIREGUARD = 3 };
#define HOST_VIA_COUNT 4

// Serial ports
enum { SER_UART_TOP = 0, SER_UART_CH340 = 1, SER_USB = 2 };
#define SER_PORT_COUNT 3
enum { PAR_NONE = 0, PAR_ODD = 1, PAR_EVEN = 2, PAR_MARK = 3, PAR_SPACE = 4 };
enum { STOP_1 = 0, STOP_1_5 = 1, STOP_2 = 2 };
enum { FLOW_NONE = 0, FLOW_RTSCTS = 1, FLOW_XONXOFF = 2 };
enum { NL_CR = 0, NL_LF = 1, NL_CRLF = 2 };               // what Enter sends
enum { RXNL_ASIS = 0, RXNL_LF_CRLF = 1, RXNL_CR_CRLF = 2 }; // incoming line ends
enum { BS_DEL = 0, BS_BS = 1 };                           // what Backspace sends

typedef struct {
    int  port;        // SER_*
    int  baud;
    int  data_bits;   // 5..8
    int  parity;      // PAR_*
    int  stop_bits;   // STOP_*
    int  flow;        // FLOW_*
    int  tx_pin, rx_pin, rts_pin, cts_pin;  // SER_UART_TOP: ESP32-P4 GPIO numbers, -1 = not used
    bool invert_tx, invert_rx;              // SER_UART_TOP: inverted levels
    int  enter;       // NL_*
    int  rx_newline;  // RXNL_*
    int  backspace;   // BS_*
    bool local_echo;
    bool hex;         // show incoming bytes as a hex dump
    bool dtr, rts;    // modem lines when opening (USB; RTS also without flow control on the UART)
    int  usb_device;  // SER_USB: 0 = the first serial adapter found, 1 = the second, ...
    int  char_delay;  // ms between characters sent (slow devices), 0 = none
} serial_cfg_t;

typedef struct {
    int  type;           // HOST_SSH / HOST_SERIAL
    char name[NAME_LEN];
    // SSH
    char user[NAME_LEN];
    char host[64];
    int  port;
    char key[NAME_LEN];  // key name, "" = password only
    int  via;            // HOST_VIA_*
    char jump[NAME_LEN]; // name of another host in the address book to connect through, "" = none
    char command[128];   // startup command, "" = none
    bool command_exec;   // run it instead of the shell (ssh host command), else type it into the shell
    char mac[18];        // Wake-on-LAN: "aa:bb:cc:dd:ee:ff", "" = none
    char wol_bcast[16];  // broadcast address for the magic packet, "" = 255.255.255.255
    int  wol_wait;       // seconds to wait after waking before connecting (0: do not wake automatically)
    // both
    bool log;            // write the session to the SD card (SD_EXPORT_DIR/logs)
    serial_cfg_t ser;
} host_t;

#define MAX_SNIPPETS 32
typedef struct {
    char name[NAME_LEN];
    char text[192];  // with escapes: \n \r \t \e \xNN \\ (see snippet_decode)
} snippet_t;

enum { BELL_FLASH = 1, BELL_BEEP = 2, BELL_KBD = 4 };  // settings.bell bits

typedef struct {
    int  theme;
    int  font;
    bool status_bar;
    int  scrollback;  // lines
    bool tailscale;
    char ts_name[NAME_LEN];  // device name on the tailnet
    bool wireguard;          // the tunnel in wgnet.h (config in its own file)
    int  keepalive;          // seconds between SSH keepalives, 0 = off
    bool auto_reconnect;     // reconnect by itself when an SSH connection drops
    int  bell;               // BELL_* bits
} settings_t;

void host_defaults(host_t* h, int type);
extern host_t     hosts[MAX_HOSTS];
extern int        hosts_count;
extern settings_t settings;
extern snippet_t  snippets[MAX_SNIPPETS];
extern int        snippets_count;

bool store_init(void);  // mount /int, create the folders, load everything
void hosts_save(void);
const host_t* host_find(const char* name);  // by name, NULL if none
void settings_save(void);
void snippets_save(void);
// Snippet text with its escapes resolved into out; returns the length.
int  snippet_decode(const char* text, char* out, int out_len);

// Keys: STORE_KEYS_DIR/<name> (OpenSSH private key) and <name>.pub
int  keys_list(char names[][NAME_LEN], int max);
bool key_exists(const char* name);
void key_path(const char* name, char* out, size_t len, bool pub);
bool key_read_pub(const char* name, char* out, size_t len);  // "ssh-ed25519 AAAA... comment"
bool key_is_encrypted(const char* name);
bool key_delete(const char* name);
bool name_valid(const char* name);

// SD card (never formatted; only the folder SD_EXPORT_DIR is written)
bool sd_mount(void);
