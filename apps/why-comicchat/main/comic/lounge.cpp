// The Lounge (thelounge.chat) as a backend: The Lounge stays connected to IRC for us;
// we talk to it like its web page does: socket.io v4 (Engine.IO 4) over a web socket.
//
//   -> 0{"sid":...}               Engine.IO open          <- 40           connect to "/"
//   -> 2                          ping                    <- 3            pong
//   -> 42["auth:start",hash]                              <- 42["auth:perform",{user,password|token,...}]
//   -> 42["init",{networks:[{uuid,name,nick,channels:[{id,name,type,state,topic,messages}]}],token}]
//   -> 42["msg",{chan,msg}]  join  part  quit  nick  topic  names  users  more  channel:state ...
//   <- 42["input",{target,text}]  open  names  more
//
// Messages typed here go to The Lounge as "input" (it runs /join, /me, ... itself) and
// come back as "msg" events, like for every other client of the same account.
#include <map>
#include <string>
#include <time.h>
#include "art.h"
#include "comic.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "irc_internal.h"

static LoungeConfig lc;
static esp_websocket_client_handle_t ws;
static std::string rxBuf;                 // a message arriving in several parts
static std::vector<std::string> wsOut;    // under ccLock; written by the lounge task
static volatile bool stopReq, taskRunning;

enum LState { L_CONNECTING, L_AUTH, L_ON, L_FAILED };
static LState lst = L_CONNECTING;
static String lError;
static bool usingToken;
static bool everInit;
static int lastMsgId = -1;                // newest message id seen (ids count up over all channels)

struct Net {
  String name, nick;
  bool connected = true;
};
static std::map<std::string, Net> nets;   // by uuid

// channels still loading their history: live messages wait until it is there
static std::map<int, std::vector<cJSON *>> pending;
static std::map<int, std::pair<int, bool>> unreadAtInit;   // lid -> (unread, highlighted)

// ---------------------------------------------------------------- helpers

static void *psMalloc(size_t n) {
  void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : malloc(n);
}

static const char *jstr(const cJSON *o, const char *k, const char *def = "") {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsString(v) && v->valuestring ? v->valuestring : def;
}
static int jint(const cJSON *o, const char *k, int def = 0) {
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsNumber(v) ? v->valueint : def;
}
static bool jbool(const cJSON *o, const char *k) { return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, k)); }
static const char *nickOf(const cJSON *o, const char *k) {
  return jstr(cJSON_GetObjectItemCaseSensitive(o, k), "nick");
}

// "2024-05-01T12:34:56.789Z" -> unix time
static uint32_t parseTime(const char *s) {
  int y, mo, d, h, mi, se;
  if (sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
  y -= mo <= 2;
  int era = y / 400, yoe = y - era * 400;
  int doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  long days = (long)era * 146097 + doe - 719468;
  return (uint32_t)(days * 86400 + h * 3600 + mi * 60 + se);
}

static void emit(const char *event, cJSON *data) {
  cJSON *arr = cJSON_CreateArray();
  cJSON_AddItemToArray(arr, cJSON_CreateString(event));
  if (data) cJSON_AddItemToArray(arr, data);
  char *s = cJSON_PrintUnformatted(arr);
  cJSON_Delete(arr);
  if (s) {
    wsOut.push_back(std::string("42") + s);
    cJSON_free(s);
  }
}

static Chan *byLid(int lid) {
  for (auto c : g_chans) if (c->lid == lid) return c;
  return nullptr;
}
static int indexOf(Chan *c) {
  for (size_t i = 0; i < g_chans.size(); i++) if (g_chans[i] == c) return i;
  return -1;
}

static void useNickOf(Chan *c) {
  auto it = nets.find(c->net.c_str());
  if (it != nets.end()) g_curNick = it->second.nick;
}

static void requestNames(Chan *c) {
  cJSON *d = cJSON_CreateObject();
  cJSON_AddNumberToObject(d, "target", c->lid);
  emit("names", d);
}

static void requestHistory(Chan *c) {
  pending[c->lid];   // from now on live messages wait
  cJSON *d = cJSON_CreateObject();
  cJSON_AddNumberToObject(d, "target", c->lid);
  cJSON_AddNumberToObject(d, "lastId", -1);
  cJSON_AddBoolToObject(d, "condensed", false);
  emit("more", d);
}

// ---------------------------------------------------------------- messages

static void showMsg(Chan *c, const cJSON *m, bool history) {
  int id = jint(m, "id", -1);
  if (id >= 0 && id <= c->lastId) return;
  if (id > c->lastId) c->lastId = id;
  if (id > lastMsgId) lastMsgId = id;
  useNickOf(c);
  g_postTime = parseTime(jstr(m, "time"));
  String type = jstr(m, "type"), text = jstr(m, "text"), from = nickOf(m, "from");
  bool self = jbool(m, "self");
  const char *f = from.c_str();

  if (type == "message") {
    g_inHistory = history;
    int look = ircAppearsAs(f, text.c_str());
    g_inHistory = false;
    if (look >= 0) {
      String who = ART_CHARS[look].name;
      if (who.length()) who = String((char)toupper((unsigned char)who[0])) + who.substring(1);
      chanPost(c, L_EVENT, f, from + " appears as " + who, false, false);
    } else if (look == -2) {
      chanPost(c, L_MSG, f, text, self);
    }
  } else if (type == "action") {
    chanPost(c, L_ACTION, f, text, self);
  } else if (type == "notice") {
    chanPost(c, L_NOTICE, f, text, self);
  } else if (type == "join") {
    if (!history) { bool have = false; for (auto &n : c->members) if (!strcasecmp(n.c_str(), f)) have = true; if (!have) c->members.push_back(f); }
    chanPost(c, L_EVENT, f, from + " joins", false, !history);
  } else if (type == "part" || type == "quit") {
    if (!history)
      for (size_t i = 0; i < c->members.size(); i++)
        if (!strcasecmp(c->members[i].c_str(), f)) { c->members.erase(c->members.begin() + i); break; }
    String why = ircStripFormatting(text.c_str());
    if (why.length() > 40) why = why.substring(0, 37) + "...";
    chanPost(c, L_EVENT, f, from + (type == "part" ? " leaves" : " quits") + (why.length() ? " (" + why + ")" : ""), false, !history);
  } else if (type == "kick") {
    chanPost(c, L_EVENT, f, from + " kicks " + nickOf(m, "target") + (text.length() ? " (" + text + ")" : ""));
  } else if (type == "nick") {
    String nn = jstr(m, "new_nick");
    if (!history) {
      comicRename(f, nn.c_str());
      for (auto &n : c->members) if (!strcasecmp(n.c_str(), f)) n = nn;
    }
    chanPost(c, L_EVENT, nn.c_str(), self ? "You are now " + nn : from + " is now " + nn, false, !history);
  } else if (type == "topic") {
    if (text.length()) {
      if (!history) c->topic = text;
      chanPost(c, L_EVENT, f, from.length() ? from + " sets the topic: " + text : "Topic: " + text);
    }
  } else if (type == "mode" || type == "mode_channel") {
    chanPost(c, L_EVENT, f, (from.length() ? from + " sets mode " : String("Mode ")) + text, false, false);
  } else if (type == "error") {
    String e = text.length() ? text : String(jstr(m, "error"));
    chanPost(c, L_ERROR, nullptr, e.length() ? e : String("error"), false, false);
  } else if (type == "invite") {
    chanPost(c, L_EVENT, f, from + " invites " + nickOf(m, "target") + " to " + jstr(m, "channel"), false, false);
  } else if (type == "ctcp" || type == "ctcp_request" || type == "away" || type == "back" || type == "chghost" ||
             type == "topic_set_by" || type == "login" || type == "logout" || type == "whois") {
    // not shown
  } else if (text.length()) {   // server messages, MOTD, ...
    chanPost(c, L_EVENT, nullptr, text, false, false);
  }
  g_postTime = 0;
}

static void flushPending(Chan *c) {
  auto it = pending.find(c->lid);
  if (it == pending.end()) return;
  for (auto m : it->second) {
    showMsg(c, m, false);
    cJSON_Delete(m);
  }
  pending.erase(it);
}

// ---------------------------------------------------------------- channels

static String displayName(const cJSON *ch, const Net &n) {
  String type = jstr(ch, "type"), name = jstr(ch, "name");
  if (type == "lobby") return n.name.length() ? n.name : name;
  return name;
}

// A channel from init / join / network events
static Chan *addFromJson(const cJSON *ch, const char *uuid, bool wantHistory) {
  int lid = jint(ch, "id", -1);
  String type = jstr(ch, "type");
  if (lid < 0 || type == "special") return nullptr;
  Net &n = nets[uuid];
  Chan *c = byLid(lid);
  bool isNew = !c;
  if (isNew) {
    String name = displayName(ch, n);
    if (chanFind(name.c_str())) name = name + "@" + n.name;
    if (chanFind(name.c_str())) name = name + "#" + String(lid);
    c = chanAdd(name.c_str(), type == "query");
    if (!c) return nullptr;
    c->lid = lid;
    c->net = uuid;
    c->lobby = type == "lobby";
    if (c->query) { c->members.push_back(n.nick); c->members.push_back(jstr(ch, "name")); }
  }
  c->in = type != "channel" || jint(ch, "state") == 1;
  c->topic = jstr(ch, "topic");
  if (isNew) unreadAtInit[lid] = {jint(ch, "unread"), jint(ch, "highlight") > 0};
  if (isNew && type == "channel") requestNames(c);
  if (isNew && wantHistory) {
    requestHistory(c);
  } else {
    const cJSON *msgs = cJSON_GetObjectItemCaseSensitive(ch, "messages");
    const cJSON *m;
    cJSON_ArrayForEach(m, msgs) showMsg(c, m, true);
  }
  g_revision++;
  return c;
}

static void addNetwork(const cJSON *net, bool wantHistory) {
  const char *uuid = jstr(net, "uuid");
  Net &n = nets[uuid];
  n.name = jstr(net, "name");
  n.nick = jstr(net, "nick");
  const cJSON *st = cJSON_GetObjectItemCaseSensitive(net, "status");
  if (st) n.connected = jbool(st, "connected");
  const cJSON *ch;
  cJSON_ArrayForEach(ch, cJSON_GetObjectItemCaseSensitive(net, "channels")) addFromJson(ch, uuid, wantHistory);
}

static void removeLid(int lid) {
  Chan *c = byLid(lid);
  int i = c ? indexOf(c) : -1;
  if (i < 0) return;
  auto it = pending.find(lid);
  if (it != pending.end()) {
    for (auto m : it->second) cJSON_Delete(m);
    pending.erase(it);
  }
  chanRemove(i);
}

// ---------------------------------------------------------------- events

static void sendAuth() {
  cJSON *d = cJSON_CreateObject();
  cJSON_AddStringToObject(d, "user", lc.user);
  usingToken = lc.token[0] != 0;
  if (usingToken) {
    cJSON_AddStringToObject(d, "token", lc.token);
    cJSON_AddNumberToObject(d, "lastMessage", everInit ? lastMsgId : -1);
    Chan *a = ircChan(g_active);
    if (a) cJSON_AddNumberToObject(d, "openChannel", a->lid);
    else cJSON_AddNullToObject(d, "openChannel");
    cJSON_AddBoolToObject(d, "hasConfig", true);
  } else {
    cJSON_AddStringToObject(d, "password", lc.password);
  }
  emit("auth:perform", d);
  lst = L_AUTH;
}

static void onInit(const cJSON *d) {
  const char *token = jstr(d, "token", nullptr);
  if (token && *token) {
    strlcpy(lc.token, token, sizeof(lc.token));
    if (lc.onToken) lc.onToken(token);
  }
  int activeLid = jint(d, "active", -1);
  bool first = !everInit;
  // channels that are gone (closed in another client while we were away)
  std::vector<int> seen;
  const cJSON *net;
  cJSON_ArrayForEach(net, cJSON_GetObjectItemCaseSensitive(d, "networks")) {
    const cJSON *ch;
    cJSON_ArrayForEach(ch, cJSON_GetObjectItemCaseSensitive(net, "channels")) seen.push_back(jint(ch, "id", -1));
  }
  for (size_t i = g_chans.size(); i-- > 0;) {
    bool keep = false;
    for (int s : seen) if (s == g_chans[i]->lid) keep = true;
    if (!keep) removeLid(g_chans[i]->lid);
  }
  cJSON_ArrayForEach(net, cJSON_GetObjectItemCaseSensitive(d, "networks")) addNetwork(net, true);
  if (first) {
    // start in the channel The Lounge last had open, unless that's a lobby
    Chan *a = byLid(activeLid);
    if (!a || a->lobby)
      for (auto c : g_chans) if (!c->lobby) { a = c; break; }
    if (a) ircSetActive(indexOf(a));
  }
  everInit = true;
  lst = L_ON;
  lError = "";
}

static void onEvent(const char *name, const cJSON *d) {
  String ev = name;
  if (ev == "auth:start") { sendAuth(); return; }
  if (ev == "auth:success") return;
  if (ev == "auth:failed") {
    if (usingToken) {   // the session is gone: log in again with the password, if we have one
      lc.token[0] = 0;
      if (lc.onToken) lc.onToken("");
      if (lc.password[0]) { sendAuth(); return; }
    }
    lst = L_FAILED;
    lError = lc.password[0] ? "login failed: check user and password" : "login needed: set the password";
    chanPostActive(L_ERROR, "The Lounge: " + lError);
    return;
  }
  if (ev == "init") { onInit(d); return; }
  if (ev == "sign-out") {
    lc.token[0] = 0;
    if (lc.onToken) lc.onToken("");
    lst = L_FAILED;
    lError = "signed out";
    return;
  }
  if (ev == "msg") {
    Chan *c = byLid(jint(d, "chan", -1));
    const cJSON *m = cJSON_GetObjectItemCaseSensitive(d, "msg");
    if (!c || !m) return;
    auto it = pending.find(c->lid);
    if (it != pending.end()) it->second.push_back(cJSON_Duplicate(m, true));
    else showMsg(c, m, false);
    return;
  }
  if (ev == "more") {
    Chan *c = byLid(jint(d, "chan", -1));
    if (!c) return;
    // Comic Chat starts the page with a title panel: room name and the cast
    if (!c->lobby && !c->query) {
      std::vector<const char *> cast;
      useNickOf(c);
      cast.push_back(g_curNick.c_str());
      for (auto &n : c->members) if (strcasecmp(n.c_str(), g_curNick.c_str())) cast.push_back(n.c_str());
      Chan *a = ircChan(g_active);
      comicUse(c->book);
      comicTitle(c->name.c_str(), cast.data(), cast.size());
      comicUse(a ? a->book : nullptr);
    }
    const cJSON *m;
    cJSON_ArrayForEach(m, cJSON_GetObjectItemCaseSensitive(d, "messages")) showMsg(c, m, true);
    flushPending(c);
    auto u = unreadAtInit.find(c->lid);
    if (u != unreadAtInit.end()) {   // history isn't new: The Lounge knows what's unread
      bool act = ircChan(g_active) == c;
      c->unread = act ? 0 : u->second.first;
      c->mention = !act && u->second.second;
      unreadAtInit.erase(u);
    }
    g_revision++;
    return;
  }
  if (ev == "join") {
    const cJSON *ch = cJSON_GetObjectItemCaseSensitive(d, "chan");
    Chan *c = ch ? addFromJson(ch, jstr(d, "network"), false) : nullptr;
    if (c && jbool(d, "shouldOpen")) ircSetActive(indexOf(c));
    return;
  }
  if (ev == "part") { removeLid(jint(d, "chan", -1)); return; }
  if (ev == "quit") {   // a network was removed
    String uuid = jstr(d, "network");
    for (size_t i = g_chans.size(); i-- > 0;)
      if (g_chans[i]->net == uuid) removeLid(g_chans[i]->lid);
    nets.erase(uuid.c_str());
    return;
  }
  if (ev == "network") {
    const cJSON *net;
    cJSON_ArrayForEach(net, cJSON_GetObjectItemCaseSensitive(d, "networks")) addNetwork(net, false);
    return;
  }
  if (ev == "nick") { nets[jstr(d, "network")].nick = jstr(d, "nick"); g_revision++; return; }
  if (ev == "topic") {
    Chan *c = byLid(jint(d, "chan", -1));
    if (c) c->topic = jstr(d, "topic");
    return;
  }
  if (ev == "names") {
    Chan *c = byLid(jint(d, "id", -1));
    if (!c) return;
    c->members.clear();
    const cJSON *u;
    cJSON_ArrayForEach(u, cJSON_GetObjectItemCaseSensitive(d, "users")) {
      const char *n = jstr(u, "nick");
      if (*n && c->members.size() < 2000) c->members.push_back(n);
    }
    g_revision++;
    return;
  }
  if (ev == "users") {   // the user list changed: fetch it again for the channel being looked at
    Chan *c = byLid(jint(d, "chan", -1));
    if (c && c == ircChan(g_active) && !c->query && !c->lobby) requestNames(c);
    return;
  }
  if (ev == "channel:state") {
    Chan *c = byLid(jint(d, "chan", -1));
    if (c) { c->in = jint(d, "state") == 1; g_revision++; }
    return;
  }
  if (ev == "network:status") {
    String uuid = jstr(d, "network");
    nets[uuid.c_str()].connected = jbool(d, "connected");
    g_revision++;
    return;
  }
  if (ev == "network:name") { nets[jstr(d, "uuid")].name = jstr(d, "name"); return; }
  // configuration, commands, open, mentions, settings, previews: not needed
}

static void onMessage(const std::string &s) {
  if (s.empty()) return;
  char t = s[0];
  if (t == '0') { wsOut.push_back("40"); return; }   // Engine.IO open: connect to the "/" namespace
  if (t == '2') { wsOut.push_back("3"); return; }    // ping -> pong
  if (t != '4' || s.size() < 2) return;
  char st = s[1];
  if (st == '0') { lst = L_AUTH; return; }            // namespace connected; auth:start follows
  if (st == '4') { lst = L_FAILED; lError = "refused by the server"; return; }
  if (st != '2') return;
  size_t j = 2;
  while (j < s.size() && isdigit((unsigned char)s[j])) j++;   // ack id (not used)
  cJSON *arr = cJSON_ParseWithLength(s.c_str() + j, s.size() - j);
  if (!arr) return;
  const cJSON *name = cJSON_GetArrayItem(arr, 0);
  if (cJSON_IsString(name)) onEvent(name->valuestring, cJSON_GetArrayItem(arr, 1));
  cJSON_Delete(arr);
}

// ---------------------------------------------------------------- web socket

static void wsHandler(void *, esp_event_base_t, int32_t id, void *data) {
  auto *e = (esp_websocket_event_data_t *)data;
  xSemaphoreTakeRecursive(ccLock, portMAX_DELAY);
  switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
      printf("lounge: connected\n");
      rxBuf.clear();
      lst = L_CONNECTING;
      break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
      printf("lounge: disconnected\n");
      if (lst != L_FAILED) { lst = L_CONNECTING; lError = "connection lost, reconnecting"; }
      for (auto &p : pending) for (auto m : p.second) cJSON_Delete(m);
      pending.clear();
      g_revision++;
      break;
    case WEBSOCKET_EVENT_ERROR:
      if (lst != L_FAILED) lError = "cannot connect";
      g_revision++;
      break;
    case WEBSOCKET_EVENT_DATA:
      if (e->op_code == 1 || e->op_code == 0) {
        if (e->payload_offset == 0 && e->op_code == 1) rxBuf.clear();
        rxBuf.append(e->data_ptr, e->data_len);
        if (e->fin && e->payload_offset + e->data_len >= e->payload_len) {
          onMessage(rxBuf);
          rxBuf.clear();
          g_revision++;
        }
      }
      break;
  }
  xSemaphoreGiveRecursive(ccLock);
}

// Writes what was queued (never with ccLock held: the web socket task needs it)
static void loungeTask(void *) {
  while (!stopReq) {
    std::vector<std::string> out;
    xSemaphoreTakeRecursive(ccLock, portMAX_DELAY);
    out.swap(wsOut);
    xSemaphoreGiveRecursive(ccLock);
    for (auto &m : out) {
      if (!esp_websocket_client_is_connected(ws)) break;
      esp_websocket_client_send_text(ws, m.c_str(), m.size(), pdMS_TO_TICKS(10000));
    }
    vTaskDelay(pdMS_TO_TICKS(30));
  }
  taskRunning = false;
  vTaskDelete(nullptr);
}

void loungeStart(const LoungeConfig &c) {
  static bool hooks;
  if (!hooks) {
    cJSON_Hooks h = {psMalloc, free};
    cJSON_InitHooks(&h);
    hooks = true;
  }
  lc = c;
  lst = L_CONNECTING;
  lError = "";
  everInit = false;
  lastMsgId = -1;
  nets.clear();
  wsOut.clear();
  static std::string uri, headers;
  String path = lc.path;
  if (!path.startsWith("/")) path = "/" + path;
  if (!path.endsWith("/")) path += "/";
  bool tls = lc.port != 80 && lc.port != 9000;
  uri = std::string(tls ? "wss://" : "ws://") + lc.host + ":" + std::to_string(lc.port) + path.c_str() +
        "socket.io/?EIO=4&transport=websocket";
  headers = std::string("Origin: ") + (tls ? "https://" : "http://") + lc.host + "\r\n";
  printf("lounge: %s\n", uri.c_str());
  esp_websocket_client_config_t cfg = {};
  cfg.uri = uri.c_str();
  cfg.headers = headers.c_str();
  if (tls) cfg.crt_bundle_attach = esp_crt_bundle_attach;
  cfg.buffer_size = 8192;
  cfg.task_stack = 12288;
  cfg.reconnect_timeout_ms = 5000;
  cfg.network_timeout_ms = 20000;
  cfg.ping_interval_sec = 20;
  cfg.pingpong_timeout_sec = 60;
  ws = esp_websocket_client_init(&cfg);
  esp_websocket_register_events(ws, WEBSOCKET_EVENT_ANY, wsHandler, nullptr);
  esp_websocket_client_start(ws);
  stopReq = false;
  taskRunning = true;
  xTaskCreatePinnedToCore(loungeTask, "lounge", 6144, nullptr, 5, nullptr, 1);
}

void loungeStop() {
  if (!ws) return;
  stopReq = true;
  while (taskRunning) vTaskDelay(pdMS_TO_TICKS(20));
  esp_websocket_client_close(ws, pdMS_TO_TICKS(2000));
  esp_websocket_client_destroy(ws);
  ws = nullptr;
  xSemaphoreTakeRecursive(ccLock, portMAX_DELAY);
  for (auto &p : pending) for (auto m : p.second) cJSON_Delete(m);
  pending.clear();
  unreadAtInit.clear();
  wsOut.clear();
  xSemaphoreGiveRecursive(ccLock);
}

bool loungeConnected() { return lst == L_ON; }

String loungeStatus() {
  switch (lst) {
    case L_CONNECTING: return lError.length() ? lError : String("connecting...");
    case L_AUTH: return "logging in...";
    case L_FAILED: return lError;
    case L_ON: break;
  }
  Chan *c = ircChan(g_active);
  if (!c) return lc.user;
  auto it = nets.find(c->net.c_str());
  String nick = it != nets.end() ? it->second.nick : String(lc.user);
  if (it != nets.end() && !it->second.connected) return nick + "  network offline";
  if (c->lobby) return nick + "  server";
  if (c->query) return nick + "  private";
  return c->in ? nick + "  " + String((int)c->members.size()) + " people" : nick + "  not in channel";
}

void loungeOpen(Chan *c) {
  if (!c || c->lid < 0 || lst != L_ON) return;
  emit("open", cJSON_CreateNumber(c->lid));
  if (!c->query && !c->lobby) requestNames(c);
}

bool loungeInput(Chan *c, const char *text) {
  if (!c || c->lid < 0 || lst != L_ON) return false;
  cJSON *d = cJSON_CreateObject();
  cJSON_AddNumberToObject(d, "target", c->lid);
  cJSON_AddStringToObject(d, "text", text);
  emit("input", d);
  return true;
}

Chan *loungeLobby(Chan *c) {
  if (!c) return nullptr;
  for (auto x : g_chans) if (x->lobby && x->net == c->net) return x;
  return nullptr;
}
