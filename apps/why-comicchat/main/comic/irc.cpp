#include "../device.h"
#include "irc.h"
#include "irc_internal.h"
#include "comic.h"
#include "art.h"
#include <vector>
#include <map>
#include <sys/select.h>
#include <time.h>
#include "esp_crt_bundle.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

// WHY2025 badge: the CYD's WiFiClientSecure is replaced by esp-tls (CA bundle) and
// the client runs in its own task. Lines are handled with the comic engine locked
// (ccLock); outgoing lines are queued and written by the IRC task only, so the TLS
// session is never used from two tasks.
extern "C" bool net_is_connected(void);

SemaphoreHandle_t ccLock;
static IrcConfig cfg;
static esp_tls_t *tls;
static int sockfd = -1;
static std::vector<String> outbox;   // under ccLock
static volatile bool stopReq, taskRunning;

static String host, wantNick;
String g_curNick;
uint32_t g_postTime;
bool g_inHistory;
void (*ircOnSelfLook)(int character);
static uint16_t port;
static String lastError;

static bool connOpen() {
  esp_tls_cfg_t c = {};
  c.timeout_ms = 20000;
  if (cfg.tls) c.crt_bundle_attach = esp_crt_bundle_attach;
  else c.is_plain_tcp = true;
  tls = esp_tls_init();
  if (!tls) return false;
  if (esp_tls_conn_new_sync(host.c_str(), host.length(), port, &c, tls) != 1) {
    esp_tls_error_handle_t eh = nullptr;
    int code = 0, flags = 0;
    if (esp_tls_get_error_handle(tls, &eh) == ESP_OK && eh)
      esp_tls_get_and_clear_last_error(eh, &code, &flags);
    lastError = flags ? String("TLS/certificate error") : String("cannot connect");
    esp_tls_conn_destroy(tls);
    tls = nullptr;
    return false;
  }
  esp_tls_get_conn_sockfd(tls, &sockfd);
  return true;
}

static void connClose() {
  if (tls) esp_tls_conn_destroy(tls);
  tls = nullptr;
  sockfd = -1;
}

static void connWrite(const String &s) {
  if (!tls) return;
  const char *d = s.c_str();
  size_t n = s.length(), off = 0;
  while (off < n) {
    int w = esp_tls_conn_write(tls, d + off, n - off);
    if (w == ESP_TLS_ERR_SSL_WANT_WRITE || w == ESP_TLS_ERR_SSL_WANT_READ) continue;
    if (w <= 0) return;
    off += w;
  }
}

// Wait up to ms for data; returns bytes read (0 none, -1 closed/error)
static int connRead(char *buf, int len, int ms) {
  if (!tls) return -1;
  if (!(cfg.tls && esp_tls_get_bytes_avail(tls) > 0)) {
    fd_set rf;
    FD_ZERO(&rf);
    FD_SET(sockfd, &rf);
    struct timeval tv = {ms / 1000, (ms % 1000) * 1000};
    int r = select(sockfd + 1, &rf, nullptr, nullptr, &tv);
    if (r < 0) return -1;
    if (r == 0) return 0;
  }
  int n = esp_tls_conn_read(tls, buf, len);
  if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) return 0;
  return n > 0 ? n : -1;
}

enum State { S_WIFI, S_WAIT, S_REG, S_ON };
static State st = S_WIFI;
static bool everConnected = false, announcedDown = false;
static uint32_t nextTry = 0, backoff = 5000, lastRx = 0, lastPing = 0;
static int nickTries = 0;
static String capList;

static char line[1024];
static size_t len = 0;
static bool overflow = false;

// ------------------------------------------------------------ channels

std::vector<Chan *> g_chans;
static bool lounge;   // backend: The Lounge instead of a direct IRC connection
bool ircIsLounge() { return lounge; }
int g_active = -1;
uint32_t g_revision;
uint32_t ircRevision() { return g_revision; }

const char *ircNick() { return g_curNick.c_str(); }
bool ircConnected() { return lounge ? loungeConnected() : st == S_ON; }
int ircChanCount() { return g_chans.size(); }
Chan *ircChan(int i) { return i >= 0 && i < (int)g_chans.size() ? g_chans[i] : nullptr; }
int ircActive() { return g_active; }

int ircFindChan(const char *name) {
  for (size_t i = 0; i < g_chans.size(); i++)
    if (!strcasecmp(g_chans[i]->name.c_str(), name)) return i;
  return -1;
}

Chan *chanFind(const char *name) { return ircChan(ircFindChan(name)); }

void ircSetActive(int i) {
  if (i < 0 || i >= (int)g_chans.size()) return;
  g_active = i;
  g_revision++;
  if (lounge) loungeOpen(g_chans[i]);
  g_chans[i]->unread = 0;
  g_chans[i]->mention = false;
  comicUse(g_chans[i]->book);
}

Chan *chanAdd(const char *name, bool query) {
  Chan *c = chanFind(name);
  if (c || g_chans.size() >= MAX_CHANNELS) return c;
  c = new Chan();
  c->name = name;
  c->query = query;
  c->book = comicNewBook();
  g_chans.push_back(c);
  if (g_active < 0) ircSetActive(0);
  return c;
}

// The private conversation with nick, opened when needed
Chan *chanQuery(const char *nick) {
  Chan *c = chanFind(nick);
  if (c) return c;
  c = chanAdd(nick, true);
  if (!c) return nullptr;
  c->in = st == S_ON;
  c->members.push_back(g_curNick);
  c->members.push_back(nick);
  return c;
}

void chanRemove(int i) {
  Chan *c = g_chans[i];
  comicFreeBook(c->book);
  delete c;
  g_chans.erase(g_chans.begin() + i);
  g_revision++;
  if (g_active >= (int)g_chans.size()) g_active = (int)g_chans.size() - 1;
  if (g_active >= 0) ircSetActive(g_active);
  else comicUse(nullptr);
}

static int memberIndex(Chan *c, const char *nick) {
  for (size_t i = 0; i < c->members.size(); i++) if (!strcasecmp(c->members[i].c_str(), nick)) return i;
  return -1;
}
bool ircIsMember(const char *nick) {
  Chan *c = ircChan(g_active);
  return c && memberIndex(c, nick) >= 0;
}
bool ircIsMemberAnywhere(const char *nick) {
  for (auto c : g_chans) if (memberIndex(c, nick) >= 0) return true;
  return false;
}
static void addMember(Chan *c, const char *nick) { if (memberIndex(c, nick) < 0 && c->members.size() < 1000) c->members.push_back(nick); }
static bool removeMember(Chan *c, const char *nick) {
  int i = memberIndex(c, nick);
  if (i < 0) return false;
  c->members.erase(c->members.begin() + i);
  return true;
}

static bool isMe(const char *n) { return n && !strcasecmp(n, g_curNick.c_str()); }

static bool mentions(const char *text) {
  size_t n = g_curNick.length();
  if (!n) return false;
  for (const char *p = strcasestr(text, g_curNick.c_str()); p; p = strcasestr(p + 1, g_curNick.c_str())) {
    bool before = p == text || !isalnum((unsigned char)p[-1]);
    bool after = !isalnum((unsigned char)p[n]);
    if (before && after) return true;
  }
  return false;
}

// One line into a channel: its text log and its comic.
// mIRC formatting: ^B bold, ^C colour (with digits), ^O reset, ^R reverse, ^] italic, ^_ underline, ...
String ircStripFormatting(const char *s) {
  String out;
  for (const char *p = s; *p; p++) {
    unsigned char ch = *p;
    if (ch == 3) {   // ^C[fg[,bg]]
      int n = 0;
      while (n < 2 && isdigit((unsigned char)p[1])) { p++; n++; }
      if (n && p[1] == ',' && isdigit((unsigned char)p[2])) {
        p++;
        n = 0;
        while (n < 2 && isdigit((unsigned char)p[1])) { p++; n++; }
      }
      continue;
    }
    if (ch == 4) {   // ^D hex colour
      int n = 0;
      while (n < 6 && isxdigit((unsigned char)p[1])) { p++; n++; }
      continue;
    }
    if (ch == 2 || ch == 0x0F || ch == 0x16 || ch == 0x1D || ch == 0x1E || ch == 0x1F || ch == 0x11) continue;
    out += (char)ch;
  }
  return out;
}

void chanPost(Chan *c, LogKind kind, const char *nick, const String &rawText, bool self, bool comic) {
  if (!c) return;
  String text = ircStripFormatting(rawText.c_str());
  LogLine l;
  time_t now = time(nullptr);
  l.time = g_postTime ? g_postTime : now > 1700000000 ? (uint32_t)now : 0;
  l.kind = kind;
  l.self = self;
  l.mention = !self && (kind == L_MSG || kind == L_ACTION || kind == L_NOTICE) && mentions(text.c_str());
  l.nick = nick ? nick : "";
  l.text = text;
  g_revision++;
  c->log.push_back(l);
  if (c->log.size() > LOG_LINES) c->log.pop_front();
  if (c->textBack) c->textBack = min<int>(c->textBack + 1, (int)c->log.size() - 1);   // keep a scrolled-back view still

  Chan *a = ircChan(g_active);
  ComicBook *was = a ? a->book : nullptr;
  if (comic) {
    comicUse(c->book);
    if (kind == L_MSG) comicSay(nick, text.c_str());
    else if (kind == L_ACTION) comicSay(nick, text.c_str(), true);
    else if (kind == L_NOTICE) comicEvent(String(nick) + ": " + text);
    else comicEvent(text);
    comicUse(was);
  }

  if (c != a && !self && (kind == L_MSG || kind == L_ACTION || kind == L_NOTICE)) {
    c->unread++;
    if (l.mention || c->query) c->mention = true;
  }
}

void chanPostActive(LogKind kind, const String &text) {
  Chan *a = ircChan(g_active);
  if (a) chanPost(a, kind, nullptr, text);
}

void ircNote(const String &text, bool error) { chanPostActive(error ? L_ERROR : L_EVENT, text); }

String ircStatus() {
  if (lounge) return loungeStatus();
  switch (st) {
    case S_WIFI: return "waiting for WiFi";
    case S_WAIT: return lastError.length() ? "offline: " + lastError : String("connecting...");
    case S_REG: return "logging in...";
    case S_ON: {
      Chan *c = ircChan(g_active);
      if (!c) return g_curNick;
      if (c->query) return g_curNick + "  private";
      return c->in ? g_curNick + "  " + String((int)c->members.size()) + " people" : String("joining...");
    }
  }
  return "";
}

// Called with ccLock held: queued, the IRC task writes it.
static void sendRaw(const String &s) {
  printf("> %s\n", s.c_str());
  if (outbox.size() < 64) outbox.push_back(s + "\r\n");
}

static void disconnected(const char *why) {
  connClose();
  for (auto c : g_chans) { c->in = false; c->members.clear(); }
  outbox.clear();
  st = S_WAIT;
  lastError = why;
  nextTry = millis() + backoff;
  backoff = min<uint32_t>(backoff * 2, 120000);
  printf("disconnected: %s (retry in %u ms)\n", why, (unsigned)(nextTry - millis()));
  if (everConnected && !announcedDown) {
    for (auto c : g_chans) chanPost(c, L_ERROR, nullptr, String("Connection lost: ") + why);
    announcedDown = true;
  }
}

// Runs without ccLock (it blocks while connecting)
static bool connectNow() {
  printf("connecting %s:%u (%s)\n", host.c_str(), port, cfg.tls ? "TLS" : "plain");
  bool ok = connOpen();
  xSemaphoreTakeRecursive(ccLock, portMAX_DELAY);
  if (!ok) {
    disconnected(lastError.c_str());
    xSemaphoreGiveRecursive(ccLock);
    return false;
  }
  st = S_REG;
  lastError = "";
  len = 0; overflow = false;
  capList = "";
  nickTries = 0;
  g_curNick = wantNick;
  lastRx = lastPing = millis();
  if (cfg.password[0]) sendRaw(String("PASS ") + cfg.password);
  sendRaw("CAP LS 302");
  sendRaw("NICK " + wantNick);
  sendRaw(String("USER comicchat 0 * :") + (cfg.realname[0] ? cfg.realname : "Comic Chat on a " CC_DEVICE));
  xSemaphoreGiveRecursive(ccLock);
  return true;
}

// ------------------------------------------------------------ parsing

struct Msg { char *nick; char *cmd; char *p[16]; int np; };

static void parse(char *s, Msg &m) {
  memset(&m, 0, sizeof(m));
  if (*s == '@') {                       // IRCv3 tags: not used
    s = strchr(s, ' ');
    if (!s) return;
    while (*s == ' ') s++;
  }
  if (*s == ':') {
    char *pre = s + 1;
    s = strchr(s, ' ');
    if (!s) return;
    *s++ = 0;
    char *bang = strpbrk(pre, "!@");
    if (bang) *bang = 0;
    m.nick = pre;
    while (*s == ' ') s++;
  }
  m.cmd = s;
  s = strchr(s, ' ');
  if (s) *s++ = 0;
  while (s && *s && m.np < 16) {
    while (*s == ' ') s++;
    if (!*s) break;
    if (*s == ':') { m.p[m.np++] = s + 1; break; }
    m.p[m.np++] = s;
    s = strchr(s, ' ');
    if (s) *s++ = 0;
  }
}

static const char *P(const Msg &m, int i) { return i < m.np ? m.p[i] : ""; }
static String clip(const char *s, int n) {
  String r(s);
  if ((int)r.length() > n) r = r.substring(0, n - 3) + "...";
  return r;
}

static void handleCap(const Msg &m) {
  String sub = P(m, 1);
  if (sub == "LS") {
    bool more = m.np >= 4 && !strcmp(P(m, 2), "*");
    capList += " ";
    capList += more ? P(m, 3) : P(m, 2);
    if (more) return;
    static const char *wanted[] = {"multi-prefix", "away-notify", nullptr};
    String req;
    for (const char **w = wanted; *w; w++) {
      String needle = String(" ") + *w;
      int k = capList.indexOf(needle);
      if (k >= 0) {
        char after = capList[k + needle.length()];
        if (after == ' ' || after == '=' || after == 0) { if (req.length()) req += ' '; req += *w; }
      }
    }
    if (req.length()) sendRaw("CAP REQ :" + req);
    else sendRaw("CAP END");
  } else if (sub == "ACK" || sub == "NAK") {
    sendRaw("CAP END");
  }
}

// Comic Chat's "# Appears as ANNA." (protsupp.cpp ChatAnnounceNewAvatar): other
// people pick their character with it. We only draw it, we never send it.
// Returns the character, -1 for an unknown one, -2 when text is something else
int ircAppearsAs(const char *nick, const char *text) {
  const char *p = text;
  if (*p != '#') return -2;
  p++;
  while (*p == ' ') p++;
  if (strncasecmp(p, "appears as ", 11)) return -2;
  p += 11;
  while (*p == ' ') p++;
  char name[24];
  int n = 0;
  while (*p && *p != '.' && *p != ' ' && *p != ',' && *p != ')' && n < 23) name[n++] = *p++;
  name[n] = 0;
  int c = -1;
  if (n && !strcasecmp(nick, g_curNick.c_str())) {
    // ourselves, from another client (The Lounge's history, a second connection): our own character
    for (int i = 0; i < ART_NCHARS && c < 0; i++)
      if (!strcasecmp(ART_CHARS[i].name, name)) c = i;
    // from history only when no character was chosen on the badge (it would undo a later choice)
    if (c >= 0 && (!g_inHistory || ART_SELF < 0)) {
      ART_SELF = c;
      comicTouchNewest();
      if (ircOnSelfLook) ircOnSelfLook(c);
    }
  } else if (n) {
    c = comicSetLook(nick, name);
  }
  printf("appears as: %s -> %s (%d)\n", nick, name, c);
  return c;
}

static void handleCtcp(const Msg &m, const char *target, char *body) {
  char *end = strchr(body, 1);
  if (end) *end = 0;
  char *arg = strchr(body, ' ');
  if (arg) *arg++ = 0; else arg = (char *)"";
  Chan *c = chanFind(target);
  if (!strcmp(body, "ACTION")) {
    if (c && !c->query) chanPost(c, L_ACTION, m.nick, arg);
    else if (isMe(target) && m.nick) chanPost(chanQuery(m.nick), L_ACTION, m.nick, arg);
  } else if (!c && m.nick) {
    if (!strcmp(body, "VERSION"))
      sendRaw(String("NOTICE ") + m.nick + " :\001VERSION Comic Chat for the " CC_DEVICE "\001");
    else if (!strcmp(body, "PING"))
      sendRaw(String("NOTICE ") + m.nick + " :\001PING " + arg + "\001");
  }
}

static void sendJoin(Chan *c) { sendRaw("JOIN " + c->name); }

static void handle(char *raw) {
  printf("< %s\n", raw);
  g_revision++;
  Msg m;
  parse(raw, m);
  if (!m.cmd || !*m.cmd) return;
  String cmd = m.cmd;

  if (cmd == "PING") { sendRaw(String("PONG :") + P(m, 0)); return; }
  if (cmd == "CAP") { handleCap(m); return; }
  if (cmd == "ERROR") { disconnected(clip(P(m, 0), 40).c_str()); return; }

  if (cmd == "001") {
    g_curNick = P(m, 0);
    st = S_ON;
    backoff = 5000;
    String hello = (everConnected ? String("Reconnected as ") : "Connected to " + host + " as ") + g_curNick;
    for (auto c : g_chans) chanPost(c, L_EVENT, nullptr, hello);
    everConnected = true;
    announcedDown = false;
    for (auto c : g_chans) {
      if (c->query) c->in = true;
      else sendJoin(c);
    }
    return;
  }
  if ((cmd == "433" || cmd == "432" || cmd == "436") && st == S_REG) {
    nickTries++;
    g_curNick = wantNick.substring(0, 14) + (nickTries == 1 ? String("_") : String(random(10, 99)));
    sendRaw("NICK " + g_curNick);
    return;
  }
  if (cmd == "433" || cmd == "432") {             // /nick refused
    chanPostActive(L_ERROR, String("Nick ") + P(m, 1) + ": " + P(m, m.np - 1));
    return;
  }
  if (cmd == "JOIN") {
    Chan *c = isMe(m.nick) ? chanAdd(P(m, 0)) : chanFind(P(m, 0));
    if (!c) return;
    if (isMe(m.nick)) {
      c->in = true;
      c->members.clear();
    } else {
      addMember(c, m.nick);
      chanPost(c, L_EVENT, m.nick, String(m.nick) + " joins");
    }
    return;
  }
  if (cmd == "PART") {
    Chan *c = chanFind(P(m, 0));
    if (!c) return;
    if (isMe(m.nick)) { c->in = false; return; }
    if (removeMember(c, m.nick)) chanPost(c, L_EVENT, m.nick, String(m.nick) + " leaves");
    return;
  }
  if (cmd == "QUIT") {
    String r = clip(P(m, 0), 30);
    for (auto c : g_chans)
      if (removeMember(c, m.nick)) chanPost(c, L_EVENT, m.nick, String(m.nick) + " quits" + (r.length() ? " (" + r + ")" : ""));
    return;
  }
  if (cmd == "NICK") {
    const char *nn = P(m, 0);
    bool me = isMe(m.nick);
    if (me) g_curNick = nn;
    comicRename(m.nick, nn);
    Chan *q = chanFind(m.nick);
    if (q && q->query && !chanFind(nn)) { q->name = nn; g_revision++; }
    for (auto c : g_chans)
      if (removeMember(c, m.nick)) {
        addMember(c, nn);
        chanPost(c, L_EVENT, nn, me ? String("You are now ") + nn : String(m.nick) + " is now " + nn);
      }
    return;
  }
  if (cmd == "KICK") {
    Chan *c = chanFind(P(m, 0));
    if (!c) return;
    const char *who = P(m, 1);
    chanPost(c, L_EVENT, m.nick, String(m.nick) + " kicks " + who + " (" + clip(P(m, 2), 30) + ")");
    if (isMe(who)) { c->in = false; c->members.clear(); c->rejoinAt = millis() + 10000; }
    else removeMember(c, who);
    return;
  }
  if (cmd == "353") {                       // NAMES
    Chan *c = chanFind(P(m, m.np - 2));
    if (!c) return;
    char *list = (char *)P(m, m.np - 1);
    for (char *tok = strtok(list, " "); tok; tok = strtok(nullptr, " ")) {
      while (*tok && strchr("~&@%+", *tok)) tok++;
      if (*tok) addMember(c, tok);
    }
    return;
  }
  if (cmd == "366") {
    Chan *c = chanFind(P(m, 1));
    if (!c) return;
    // Comic Chat starts the page with a title panel: room name and the cast
    std::vector<const char *> cast;
    cast.push_back(g_curNick.c_str());
    for (auto &n : c->members) if (!isMe(n.c_str())) cast.push_back(n.c_str());
    Chan *a = ircChan(g_active);
    comicUse(c->book);
    comicTitle(c->name.c_str(), cast.data(), cast.size());
    comicUse(a ? a->book : nullptr);
    chanPost(c, L_EVENT, nullptr, String((int)c->members.size()) + " people in " + c->name);
    return;
  }
  if (cmd == "332") {
    Chan *c = chanFind(P(m, 1));
    if (c) { c->topic = P(m, 2); chanPost(c, L_EVENT, nullptr, String("Topic: ") + clip(P(m, 2), 300)); }
    return;
  }
  if (cmd == "TOPIC") {
    Chan *c = chanFind(P(m, 0));
    if (c) { c->topic = P(m, 1); chanPost(c, L_EVENT, m.nick, String(m.nick) + " sets the topic: " + clip(P(m, 1), 300)); }
    return;
  }
  if (cmd == "403" || cmd == "405" || cmd == "471" || cmd == "473" || cmd == "474" || cmd == "475" || cmd == "477") {
    Chan *c = chanFind(P(m, 1));
    String msg = String("Cannot join ") + P(m, 1) + ": " + P(m, m.np - 1);
    if (c) chanPost(c, L_ERROR, nullptr, msg); else chanPostActive(L_ERROR, msg);
    return;
  }
  if (cmd == "401" || cmd == "404" || cmd == "482") {   // no such nick, cannot send, not an op
    chanPostActive(L_ERROR, String(P(m, 1)) + ": " + P(m, m.np - 1));
    return;
  }

  if ((cmd == "PRIVMSG" || cmd == "NOTICE") && m.nick && m.np >= 2) {
    const char *target = P(m, 0);
    char *text = m.p[1];
    if (cmd == "PRIVMSG" && text[0] == 1) { handleCtcp(m, target, text + 1); return; }
    Chan *c = isMe(target) ? nullptr : chanFind(target);
    if (!c && isMe(target) && cmd == "PRIVMSG") c = chanQuery(m.nick);   // a private message: its own tab
    if (c && cmd == "PRIVMSG") {
      int look = ircAppearsAs(m.nick, text);
      if (look >= 0) {
        String who = ART_CHARS[look].name;
        if (who.length()) who = String((char)toupper((unsigned char)who[0])) + who.substring(1);
        chanPost(c, L_EVENT, m.nick, String(m.nick) + " appears as " + who, false, false);   // only in the text view
        return;
      }
      if (look == -1) return;
    }
    if (c) chanPost(c, cmd == "NOTICE" ? L_NOTICE : L_MSG, m.nick, text);   // bots' notices: a caption box
    else if (isMe(target) && cmd == "NOTICE" && st == S_ON) chanPostActive(L_NOTICE, String(m.nick) + ": " + clip(text, 300));
    return;
  }
}

// ------------------------------------------------------------ main loop (own task)

static void ircTask(void *) {
  static char rx[1024];
  while (!stopReq) {
    uint32_t now = millis();
    if (!net_is_connected()) {
      xSemaphoreTakeRecursive(ccLock, portMAX_DELAY);
      if (st == S_REG || st == S_ON) disconnected("WiFi lost");
      st = S_WIFI;
      xSemaphoreGiveRecursive(ccLock);
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if (st == S_WIFI) { st = S_WAIT; nextTry = now; }
    if (st == S_WAIT) {
      if ((int32_t)(now - nextTry) >= 0) connectNow();
      else vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }

    // write what the UI queued
    std::vector<String> out;
    xSemaphoreTakeRecursive(ccLock, portMAX_DELAY);
    out.swap(outbox);
    xSemaphoreGiveRecursive(ccLock);
    for (auto &l : out) connWrite(l);

    int n = connRead(rx, sizeof(rx), 100);
    xSemaphoreTakeRecursive(ccLock, portMAX_DELAY);
    if (n < 0) {
      disconnected("server closed the connection");
    } else {
      if (n > 0) lastRx = now;
      for (int i = 0; i < n && st != S_WAIT; i++) {
        char c = rx[i];
        if (c == '\n') {
          if (len && line[len - 1] == '\r') len--;
          line[len] = 0;
          if (len) handle(line);
          len = 0; overflow = false;
        } else if (len < sizeof(line) - 1) {
          line[len++] = c;
        } else overflow = true;          // truncate over-long lines (huge tag blocks)
      }
      if (st == S_ON)
        for (auto c : g_chans)
          if (!c->query && !c->in && c->rejoinAt && (int32_t)(now - c->rejoinAt) >= 0) {
            c->rejoinAt = 0;
            sendJoin(c);
          }
      if (st != S_WAIT && now - lastRx > 90000 && now - lastPing > 90000) {
        lastPing = now;
        sendRaw("PING :keepalive");
      }
      if (st != S_WAIT && now - lastRx > 240000) disconnected("time-out");
    }
    xSemaphoreGiveRecursive(ccLock);
  }
  xSemaphoreTakeRecursive(ccLock, portMAX_DELAY);
  if (tls) {
    connWrite("QUIT :Comic Chat on a " CC_DEVICE "\r\n");
    connClose();
  }
  st = S_WIFI;
  outbox.clear();
  while (!g_chans.empty()) chanRemove(g_chans.size() - 1);
  g_active = -1;
  xSemaphoreGiveRecursive(ccLock);
  taskRunning = false;
  vTaskDelete(nullptr);
}

void ircStartLounge(const LoungeConfig &c) {
  ircStop();
  if (!ccLock) ccLock = xSemaphoreCreateRecursiveMutex();
  lounge = true;
  loungeStart(c);
}

bool ircInput(const char *line) {
  Chan *c = ircChan(g_active);
  if (!lounge) return false;
  if (!c) c = g_chans.empty() ? nullptr : g_chans[0];
  return c && loungeInput(c, line);
}

void ircStart(const IrcConfig &c) {
  ircStop();
  lounge = false;
  if (!ccLock) ccLock = xSemaphoreCreateRecursiveMutex();
  xSemaphoreTakeRecursive(ccLock, portMAX_DELAY);
  cfg = c;
  host = c.host; port = c.port; wantNick = c.nick; g_curNick = c.nick;
  char list[sizeof(c.channels)];
  strlcpy(list, c.channels, sizeof(list));
  for (char *tok = strtok(list, ", "); tok; tok = strtok(nullptr, ", ")) {
    String name = (tok[0] == '#' || tok[0] == '&') ? String(tok) : String("#") + tok;
    chanAdd(name.c_str());
  }
  st = S_WIFI;
  everConnected = announcedDown = false;
  backoff = 5000;
  lastError = "";
  stopReq = false;
  taskRunning = true;
  xSemaphoreGiveRecursive(ccLock);
  xTaskCreatePinnedToCore(ircTask, "irc", 12288, nullptr, 5, nullptr, 1);
}

void ircStop() {
  if (lounge) {
    loungeStop();
    xSemaphoreTakeRecursive(ccLock, portMAX_DELAY);
    while (!g_chans.empty()) chanRemove(g_chans.size() - 1);
    g_active = -1;
    xSemaphoreGiveRecursive(ccLock);
    lounge = false;
    return;
  }
  if (!taskRunning) return;
  stopReq = true;
  while (taskRunning) vTaskDelay(pdMS_TO_TICKS(20));
}

static String oneLine(const char *text) {
  String t(text);
  t.replace("\r", " ");
  t.replace("\n", " ");
  return t;
}

// With ccLock held (the UI takes it around everything that touches the comic).
bool ircSend(const char *text) {
  Chan *c = ircChan(g_active);
  if (lounge) {
    if (!c || !*text) return false;
    String t = oneLine(text);
    return loungeInput(c, (t[0] == '/' ? "/" + t : t).c_str());   // "/x" typed as text: "//x"
  }
  if (st != S_ON || !c || !c->in) return false;
  String t = oneLine(text);
  if (t.length() > 400) t = t.substring(0, 400);
  sendRaw("PRIVMSG " + c->name + " :" + t);
  chanPost(c, L_MSG, g_curNick.c_str(), t, true);
  return true;
}

bool ircAction(const char *text) {
  Chan *c = ircChan(g_active);
  if (lounge) return c && loungeInput(c, (String("/me ") + oneLine(text)).c_str());
  if (st != S_ON || !c || !c->in) return false;
  String t = oneLine(text).substring(0, 400);
  sendRaw("PRIVMSG " + c->name + " :\001ACTION " + t + "\001");
  chanPost(c, L_ACTION, g_curNick.c_str(), t, true);
  return true;
}

bool ircRaw(const char *l) {
  if (lounge) return ircInput((String("/quote ") + oneLine(l)).c_str());
  if (st != S_ON) return false;
  sendRaw(oneLine(l).substring(0, 480));
  return true;
}

bool ircPrivmsg(const char *target, const char *text) {
  if (lounge) return ircInput((String("/msg ") + target + " " + oneLine(text)).c_str());
  if (st != S_ON) return false;
  String t = oneLine(text).substring(0, 400);
  sendRaw(String("PRIVMSG ") + target + " :" + t);
  Chan *c = chanFind(target);
  if (!c && !strchr("#&", target[0])) c = chanQuery(target);
  if (c) chanPost(c, L_MSG, g_curNick.c_str(), t, true);
  else chanPostActive(L_NOTICE, String("(to ") + target + ") " + t);
  return true;
}

void ircQuery(const char *nick) {
  if (lounge) { ircInput((String("/query ") + nick).c_str()); return; }
  if (!*nick || strchr("#&", nick[0])) return;
  if (!chanFind(nick) && g_chans.size() >= MAX_CHANNELS) { chanPostActive(L_ERROR, "Too many tabs: close one first (/part)."); return; }
  chanQuery(nick);
  ircSetActive(ircFindChan(nick));
}

void ircJoin(const char *channel) {
  if (!*channel) return;
  if (lounge) {
    int i = ircFindChan(channel);
    if (i >= 0) ircSetActive(i);
    else ircInput((String("/join ") + channel).c_str());
    return;
  }
  String name = (channel[0] == '#' || channel[0] == '&') ? String(channel) : String("#") + channel;
  int i = ircFindChan(name.c_str());
  if (i < 0) {
    if (g_chans.size() >= MAX_CHANNELS) { chanPostActive(L_ERROR, "Too many channels: leave one first (/part)."); return; }
    Chan *c = chanAdd(name.c_str());
    if (st == S_ON) sendJoin(c);
    i = ircFindChan(name.c_str());
  } else if (!g_chans[i]->in && st == S_ON) {
    sendJoin(g_chans[i]);
  }
  ircSetActive(i);
}

void ircPart(int i, const char *reason) {
  Chan *c = ircChan(i);
  if (!c) return;
  if (lounge) {   // The Lounge: /part closes a query too; never close a network's lobby from here
    if (c->lobby) { chanPostActive(L_ERROR, "That's the network's server window: remove networks in The Lounge itself."); return; }
    loungeInput(c, (String("/part") + (reason && *reason ? String(" ") + reason : String(""))).c_str());
    return;
  }
  if (st == S_ON && c->in && !c->query) sendRaw("PART " + c->name + (reason && *reason ? String(" :") + reason : String("")));
  chanRemove(i);
}

void ircNickChange(const char *nick) {
  if (lounge) { ircInput((String("/nick ") + nick).c_str()); return; }
  wantNick = nick;
  if (st == S_ON || st == S_REG) sendRaw(String("NICK ") + nick);
}
