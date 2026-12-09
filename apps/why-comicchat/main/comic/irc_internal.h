#pragma once
// Shared by the two backends: irc.cpp (a direct IRC connection) and lounge.cpp
// (The Lounge's web socket). All with ccLock held.
#include "irc.h"

extern std::vector<Chan *> g_chans;
extern int g_active;
extern uint32_t g_revision;
extern String g_curNick;    // our nick (The Lounge: on the network of the channel being handled)
extern uint32_t g_postTime; // when set: the time for chanPost (history), else now
extern bool g_inHistory;    // replaying history (The Lounge)

Chan *chanFind(const char *name);
Chan *chanAdd(const char *name, bool query = false);
void chanRemove(int i);
Chan *chanQuery(const char *nick);
void chanPost(Chan *c, LogKind kind, const char *nick, const String &text, bool self = false, bool comic = true);
void chanPostActive(LogKind kind, const String &text);
String ircStripFormatting(const char *s);   // mIRC colours, bold, ... removed
// "# Appears as SAGE": the character (look set), -1 unknown one, -2 not such a line
int ircAppearsAs(const char *nick, const char *text);

// The Lounge backend (lounge.cpp)
void loungeStart(const LoungeConfig &c);
void loungeStop();
bool loungeConnected();
String loungeStatus();
void loungeOpen(Chan *c);                    // tell the server we're looking at it
bool loungeInput(Chan *c, const char *text); // a line typed in c (commands too)
Chan *loungeLobby(Chan *c);                  // the network's lobby of c
