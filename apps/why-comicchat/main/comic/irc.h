#pragma once
// Small IRCv3-aware client: TLS, CAP negotiation, nick collision handling,
// keepalive and automatic reconnect with backoff. Several channels, each with its
// own comic and text log.
// WHY2025 badge: runs in its own task; everything that touches the comic engine,
// the channels or calls the functions below holds ccLock (a recursive mutex).
#include <Arduino.h>
#include <deque>
#include <vector>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

struct ComicBook;

struct IrcConfig {
  char host[64];
  uint16_t port;
  bool tls;
  char nick[17];
  char channels[128];  // comma separated
  char password[64];   // server password, "" = none
  char realname[48];
};

enum LogKind : uint8_t { L_MSG, L_ACTION, L_NOTICE, L_EVENT, L_ERROR };

struct LogLine {
  uint32_t time;       // unix time, 0 = unknown
  uint8_t kind;        // LogKind
  bool self;           // we said it
  bool mention;        // our nick is in it
  String nick;
  String text;         // UTF-8
};

#define MAX_CHANNELS 40
#define LOG_LINES 400

struct Chan {
  String name;
  bool in = false;              // joined (a query: connected)
  bool query = false;           // private conversation with the nick in name
  // The Lounge
  int lid = -1;                 // its channel id
  String net;                   // its network uuid
  bool lobby = false;           // the network's server window
  int lastId = -1;              // newest message id shown
  std::vector<String> members;
  String topic;
  ComicBook *book = nullptr;
  std::deque<LogLine> log;
  int unread = 0;
  bool mention = false;
  uint32_t rejoinAt = 0;
  // view state of the user interface
  bool live = true;
  uint32_t viewSeq = 0;         // comic: right-hand panel when not live
  int textBack = 0;             // text: lines scrolled back from the newest
};

// The Lounge (thelounge.chat): a web IRC client that stays connected for us
struct LoungeConfig {
  char host[64];
  uint16_t port;
  char path[64];       // where The Lounge lives, e.g. "/" or "/irc/"
  char user[48];
  char password[64];   // only needed when there is no token (yet)
  char token[160];     // session token from an earlier login, "" = none
  void (*onToken)(const char *token);   // called (ccLock held) when the server gave a new token, "" = drop it
};

extern SemaphoreHandle_t ccLock;
// Called (ccLock held) when we announced "# Appears as X" ourselves from another client
extern void (*ircOnSelfLook)(int character);

void ircStart(const IrcConfig &c);   // (re)connects in the background
void ircStartLounge(const LoungeConfig &c);
bool ircIsLounge();
bool ircInput(const char *line);      // The Lounge: a typed line (commands too) for the active channel
void ircStop();                       // QUIT and stop the task
bool ircConnected();                  // registered with the server
uint32_t ircRevision();               // changes whenever something to show changed

int ircChanCount();
Chan *ircChan(int i);
int ircActive();                      // the channel being looked at, -1 none
void ircSetActive(int i);             // also selects its comic (comicUse)
int ircFindChan(const char *name);

bool ircSend(const char *text);       // PRIVMSG to the active channel (plain text)
bool ircAction(const char *text);     // /me
bool ircPrivmsg(const char *target, const char *text);
bool ircRaw(const char *line);        // /quote
void ircJoin(const char *channel);    // join (or switch to) a channel
void ircQuery(const char *nick);      // open (or switch to) a private conversation
void ircPart(int i, const char *reason);
void ircNickChange(const char *nick);
void ircNote(const String &text, bool error = false);   // a line in the active channel only

const char *ircNick();
String ircStatus();                   // short human-readable connection state
bool ircIsMember(const char *nick);   // in the active channel
bool ircIsMemberAnywhere(const char *nick);
