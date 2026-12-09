#include "comic.h"
#include "irc.h"
#include <map>
#include "art.h"
#include "ccfont.h"
#include "hyph.h"

#ifndef EXTRA_EMOTION_RULES
#define EXTRA_EMOTION_RULES 1   // a few extra, weaker rules for faces Comic Chat never picked from text
#endif
#include "render.h"

// WHY2025 badge: one comic per channel. The functions below work on the selected book
// (comicUse); the looks of people are shared by all channels.
struct ComicBook {
  Panel panels[MAX_PANELS];
  int head, count;
  uint32_t seqCounter;
};
static ComicBook *book;
static std::vector<ComicBook *> allBooks;
static std::map<String, uint8_t> looks;   // lowercase nick -> look

ComicBook *comicNewBook() {
  static uint32_t books = 0;
  ComicBook *b = (ComicBook *)calloc(1, sizeof(ComicBook));
  if (!b) return nullptr;
  for (auto &p : b->panels) p.lastSpeaker = -1;
  b->seqCounter = ++books << 20;   // panel numbers are unique over all books
  allBooks.push_back(b);
  return b;
}

void comicFreeBook(ComicBook *b) {
  if (!b) return;
  for (auto &p : b->panels)
    for (int i = 0; i < p.nb; i++) free(p.b[i].text);
  if (book == b) book = nullptr;
  for (size_t i = 0; i < allBooks.size(); i++)
    if (allBooks[i] == b) { allBooks.erase(allBooks.begin() + i); break; }
  free(b);
}

void comicUse(ComicBook *b) { book = b; }

void comicTouchNewest() {
  for (auto b : allBooks)
    if (b->count) b->panels[(b->head + b->count - 1) % MAX_PANELS].rev++;
}

// The newest panel of every channel: give nick its new look
static void relookNewest(const char *nick, uint8_t look) {
  for (auto b : allBooks) {
    if (!b->count) continue;
    Panel *p = &b->panels[(b->head + b->count - 1) % MAX_PANELS];
    for (int i = 0; i < p->nActors; i++)
      if (!strcasecmp(p->actors[i].nick, nick)) { p->actors[i].look = look; p->rev++; }
  }
}

#define panels (book->panels)
#define head (book->head)
#define count (book->count)
#define seqCounter (book->seqCounter)

// ---------------------------------------------------------------- panels

static Panel *at(int i) { return &panels[(head + i) % MAX_PANELS]; }
int comicCount() { return book ? count : 0; }
const Panel *comicPanel(int i) { return (book && i >= 0 && i < count) ? at(i) : nullptr; }
int comicIndexOfSeq(uint32_t seq) {
  if (!book || !count) return -1;
  int i = (int)(seq - at(0)->seq);
  return (i >= 0 && i < count) ? i : -1;
}

static void clearPanel(Panel *p) {
  for (int i = 0; i < p->nb; i++) free(p->b[i].text);
  uint16_t rev = p->rev;
  memset(p, 0, sizeof(*p));
  p->rev = rev + 1;
  p->used = BAL_TOP;
  p->lastSpeaker = -1;
}

static Panel *newPanel() {
  Panel *prev = count ? at(count - 1) : nullptr;
  Panel *p;
  if (count < MAX_PANELS) p = at(count++);
  else { p = at(0); head = (head + 1) % MAX_PANELS; }
  clearPanel(p);
  p->seq = ++seqCounter;
  // Comic Chat's establishing shot: the first panels of a page are not zoomed in
  p->establishing = !prev || prev->kind == P_TITLE;
  return p;
}

static Panel *current() { return count ? at(count - 1) : nullptr; }

void comicInit() { looks.clear(); }

uint8_t balloonFont(uint8_t kind) {
  if (kind == K_WHISPER) return FONT_WHISPER;   // Comic Chat: whisper = italic balloon font
  if (kind == K_SHOUT) return FONT_BOLD;
  return FONT_BALLOON;
}

int balloonStackH(uint8_t kind, int lines) {
  int lh = fontLineH(balloonFont(kind));
  if (kind == K_CAPTION || kind == K_ACTION) return lines * lh + 6 + BAL_GAP;
  return lines * lh + 2 * BAL_PAD_Y + BAL_GAP;
}

// ---------------------------------------------------------------- looks

uint8_t comicLookFor(const char *nick) {
  if (!strcasecmp(nick, ircNick())) return LOOK_SELF;
  const int n = ART_NCHARS > 0 ? min(ART_NCHARS, 250) : NLOOKS;
  String k(nick); k.toLowerCase();
  auto it = looks.find(k);
  if (it != looks.end()) return it->second;
  if (looks.size() >= 400)                       // forget people who left (panels keep their own copy)
    for (auto i = looks.begin(); i != looks.end();)
      i = ircIsMemberAnywhere(i->first.c_str()) ? std::next(i) : looks.erase(i);
  uint32_t h = 2166136261u;
  for (char c : k) h = (h ^ (uint8_t)c) * 16777619u;
  // spread nicks evenly over the available characters
  static int used[250];
  memset(used, 0, sizeof(used));
  for (auto &e : looks) if (e.second < n) used[e.second]++;
  int best = h % n;
  for (int i = 0; i < n; i++) {
    int c = (h + i) % n;
    if (c == ART_SELF) continue;
    if (used[c] < used[best] || best == ART_SELF) best = c;
  }
  looks[k] = best;
  return best;
}

int comicSetLook(const char *nick, const char *charName) {
  if (!strcasecmp(nick, ircNick()) || ART_NCHARS <= 0) return -1;
  for (int c = 0; c < ART_NCHARS && c < 250; c++)
    if (!strcasecmp(ART_CHARS[c].name, charName)) {
      String k(nick); k.toLowerCase();
      looks[k] = c;
      relookNewest(nick, c);   // WHY2025 badge: change at once, also where they stand now
      return c;
    }
  return -1;
}

void comicRename(const char *oldNick, const char *newNick) {
  String o(oldNick), n(newNick); o.toLowerCase(); n.toLowerCase();
  auto it = looks.find(o);
  if (it != looks.end()) { looks[n] = it->second; looks.erase(o); }
}

// ---------------------------------------------------------------- text

// UTF-8 -> plain ASCII for the GLCD font. A few emoji become emoticons so the
// mood analysis sees them too.
static String sanitize(const char *s) {
  static const char *latin = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
  String out;
  const uint8_t *p = (const uint8_t *)s;
  while (*p) {
    uint8_t c = *p;
    // mIRC formatting
    if (c == 3) {
      p++;
      for (int i = 0; i < 2 && isdigit(*p); i++) p++;
      if (*p == ',' && isdigit(p[1])) { p++; for (int i = 0; i < 2 && isdigit(*p); i++) p++; }
      continue;
    }
    if (c == 4) { p++; for (int i = 0; i < 6 && isxdigit(*p); i++) p++; continue; }
    if (c < 32) { if (c == '\t') out += ' '; p++; continue; }
    if (c < 128) { out += (char)c; p++; continue; }
    uint32_t cp; int n;
    if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 1; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 2; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 3; }
    else { p++; continue; }
    p++;
    bool bad = false;
    for (int i = 0; i < n; i++) {
      if ((*p & 0xC0) != 0x80) { bad = true; break; }
      cp = (cp << 6) | (*p++ & 0x3F);
    }
    if (bad) continue;
    if (cp >= 0xC0 && cp <= 0xFF) out += latin[cp - 0xC0];
    else if (cp == 0xDF) out += "ss";
    else if (cp == 0x2018 || cp == 0x2019 || cp == 0xB4) out += '\'';
    else if (cp == 0x201C || cp == 0x201D || cp == 0xAB || cp == 0xBB) out += '"';
    else if (cp == 0x2013 || cp == 0x2014) out += '-';
    else if (cp == 0x2026) out += "...";
    else if (cp == 0x20AC) out += "EUR";
    else if (cp == 0xB0) out += "deg";
    else if (cp == 0xA0) out += ' ';
    else if (cp == 0x2764 || cp == 0x2665) out += "<3";
    else if (cp == 0x1F44D) out += "(y)";
    else if (cp == 0x2639 || cp == 0x1F641 || cp == 0x1F622 || cp == 0x1F62D || cp == 0x1F61E) out += ":(";
    else if (cp == 0x1F602 || cp == 0x1F923 || cp == 0x1F606 || cp == 0x1F601 || cp == 0x1F604) out += ":D";
    else if (cp == 0x1F609 || cp == 0x1F61C || cp == 0x1F61B) out += ";)";
    else if (cp == 0x1F62E || cp == 0x1F632 || cp == 0x1F631) out += ":o";
    else if (cp == 0x1F620 || cp == 0x1F621 || cp == 0x1F92C) out += ">:(";
    else if (cp == 0x1F610 || cp == 0x1F611 || cp == 0x1F644) out += ":|";
    else if (cp >= 0x1F600 && cp <= 0x1F64F) out += ":)";
    else if (cp == 0xFE0F || cp == 0x200D) {}
    else if (cp >= 0x1F000) out += '*';
    else out += '?';
  }
  out.trim();
  return out;
}

// Language of the message being wrapped (for hyphenation).
static HyphLang wrapLang = HYPH_NL;
static bool wrapHardBroke;     // last wrapAt had to cut a word where it may not be hyphenated
static int wrapHyphens;        // hyphens the last wrapAt inserted
static bool wrapFill;          // also hyphenate to fill a line that would stay half empty

// Longest prefix piece of w (a hyphenation point, or k = 0) whose "piece-" fits in room.
static int hyphenFit(const String &w, uint8_t font, int room) {
  int a = 0, b = w.length();                     // letter core: no leading/trailing punctuation
  while (a < b && !isalpha((unsigned char)w[a])) a++;
  while (b > a && !isalpha((unsigned char)w[b - 1])) b--;
  if (b - a < 6 || b - a > 40) return 0;
  bool ok[48];
  if (!hyphenate(wrapLang, w.c_str() + a, b - a, ok)) return 0;
  for (int k = b - a - 3; k >= 3; k--)          // at least 3 letters on both sides
    if (ok[k]) {
      String piece = w.substring(0, a + k) + "-";
      if (fontWidth(font, piece.c_str()) <= room) return a + k;
    }
  return 0;
}

// Greedy word wrap at maxW pixels; returns text with '\n' between lines.
// Words are hyphenated (Dutch or English rules) when that saves a lot of
// space on a line, or when a word is wider than the balloon.
static String wrapAt(const String &s, uint8_t font, int maxW, int &lines, int &widest) {
  String out, line;
  lines = 0; widest = 0;
  wrapHardBroke = false;
  wrapHyphens = 0;
  int i = 0, n = s.length();
  auto width = [&](const String &t) { return fontWidth(font, t.c_str()); };
  auto flush = [&]() {
    if (lines) out += '\n';
    out += line; widest = max(widest, width(line)); line = ""; lines++;
  };
  const int spaceW = fontWidth(font, " ");
  while (i < n) {
    while (i < n && s[i] == ' ') i++;
    int j = i;
    while (j < n && s[j] != ' ') j++;
    if (j == i) break;
    String w = s.substring(i, j);
    i = j;
    while (true) {
      int lineW = line.length() ? width(line) + spaceW : 0;
      if (lineW + width(w) <= maxW) break;       // fits as it is
      int room = maxW - lineW;
      // hyphenate only if the word can't fit on a line at all, or (wrapFill) the line would stay half empty
      if (width(w) > maxW || (wrapFill && room >= maxW / 2)) {
        int k = hyphenFit(w, font, room);
        if (k > 0) {
          wrapHyphens++;
          if (line.length()) line += ' ';
          line += w.substring(0, k) + "-";
          w = w.substring(k);
          flush();
          continue;
        }
      }
      if (line.length()) { flush(); continue; }
      if (width(w) <= maxW) break;
      int k = w.length() - 1;                    // no hyphenation point: cut it
      while (k > 1 && fontWidth(font, w.c_str(), k) > maxW) k--;
      line = w.substring(0, k);
      w = w.substring(k);
      flush();
      wrapHardBroke = true;
    }
    if (!w.length()) continue;
    if (line.length()) line += ' ';
    line += w;
  }
  if (line.length() || !lines) flush();
  return out;
}

// Like Comic Chat's balloons: as many lines as needed at full width, but the
// lines evened out so the balloon gets a rounder shape.
static String wrap(const String &s, uint8_t font, int maxW, int &lines, int &widest) {
  String best = wrapAt(s, font, maxW, lines, widest);
  if (lines < 2) return best;
  int lo = 20, hi = maxW, want = lines, hy = wrapHyphens;
  while (lo < hi) {                              // narrowest width with as many lines and no extra hyphens
    int mid = (lo + hi) / 2, l, w;
    wrapAt(s, font, mid, l, w);
    if (l <= want && wrapHyphens <= hy && !wrapHardBroke) hi = mid; else lo = mid + 1;
  }
  String t = wrapAt(s, font, lo, lines, widest);
  return t;
}

// ---------------------------------------------------------------- mood

struct Mood { Emo emo; Gest gest; Kind kind; String target; bool gestFirst; };

// Comic Chat 2.5's rule engine (textpose.cpp) with its rule table (chat.rc
// ID_RULE_*), plus the same rules in Dutch, the way localised versions of
// Comic Chat shipped translated rule strings. The strongest matching rule
// picks the face, the strongest gesture rule picks the torso; no match =
// neutral (avatar.cpp GetBodyFromEmotion).

enum RuleFn : uint8_t { FIND, FIND_I, WORD, WORD_I, START_I };
enum RuleEm : uint8_t { R_SHOUT, R_LAUGH, R_HAPPY, R_SAD, R_POINTOTHER, R_POINTSELF, R_WAVE, R_COY,
                        R_ANGRY, R_SCARED, R_BORED, R_SHRUG, R_DOUBLEPOINT };
struct Rule { RuleFn fn; const char *arg; uint8_t strength; RuleEm em; };

static const Rule RULES[] = {
  // --- original (English) rules, in Comic Chat's order
  {WORD_I, "rotfl", 11, R_LAUGH}, {WORD_I, "lol", 11, R_LAUGH}, {FIND_I, "hehe", 11, R_LAUGH},
  {FIND, ":)", 10, R_HAPPY}, {FIND, ":-)", 10, R_HAPPY},
  {FIND, ":(", 10, R_SAD}, {FIND, ":-(", 10, R_SAD},
  {START_I, "you", 4, R_POINTOTHER}, {WORD_I, "are you", 8, R_POINTOTHER}, {WORD_I, "will you", 8, R_POINTOTHER},
  {WORD_I, "did you", 8, R_POINTOTHER}, {WORD_I, "aren't you", 8, R_POINTOTHER}, {WORD_I, "don't you", 8, R_POINTOTHER},
  {START_I, "i", 3, R_POINTSELF}, {WORD_I, "i'm", 7, R_POINTSELF}, {WORD_I, "i will", 7, R_POINTSELF},
  {WORD_I, "i'll", 7, R_POINTSELF}, {WORD_I, "i am", 7, R_POINTSELF},
  {START_I, "hi", 2, R_WAVE}, {START_I, "bye", 3, R_WAVE}, {START_I, "hello", 5, R_WAVE},
  {START_I, "welcome", 5, R_WAVE}, {START_I, "howdy", 5, R_WAVE},
  {FIND, ";-)", 10, R_COY}, {FIND, ";)", 10, R_COY},
  // --- the same rules in Dutch
  {FIND_I, "haha", 11, R_LAUGH}, {FIND_I, "hihi", 11, R_LAUGH},
  {START_I, "jij", 4, R_POINTOTHER}, {START_I, "jullie", 4, R_POINTOTHER},
  {WORD_I, "ben jij", 8, R_POINTOTHER}, {WORD_I, "ben je", 8, R_POINTOTHER}, {WORD_I, "heb jij", 8, R_POINTOTHER},
  {WORD_I, "heb je", 8, R_POINTOTHER}, {WORD_I, "wil jij", 8, R_POINTOTHER}, {WORD_I, "wil je", 8, R_POINTOTHER},
  {WORD_I, "kun jij", 8, R_POINTOTHER}, {WORD_I, "kun je", 8, R_POINTOTHER}, {WORD_I, "ga jij", 8, R_POINTOTHER},
  {WORD_I, "ga je", 8, R_POINTOTHER}, {WORD_I, "weet jij", 8, R_POINTOTHER}, {WORD_I, "weet je", 8, R_POINTOTHER},
  {START_I, "ik", 3, R_POINTSELF}, {WORD_I, "ik ben", 7, R_POINTSELF}, {WORD_I, "ik zal", 7, R_POINTSELF},
  {WORD_I, "ik ga", 7, R_POINTSELF}, {WORD_I, "ik heb", 7, R_POINTSELF},
  {START_I, "hoi", 3, R_WAVE}, {START_I, "hallo", 5, R_WAVE}, {START_I, "hey", 3, R_WAVE}, {START_I, "doei", 4, R_WAVE},
  {START_I, "dag", 3, R_WAVE}, {START_I, "welkom", 5, R_WAVE}, {START_I, "goedemorgen", 5, R_WAVE},
  {START_I, "goedemiddag", 5, R_WAVE}, {START_I, "goedenavond", 5, R_WAVE}, {START_I, "moi", 3, R_WAVE},
#if EXTRA_EMOTION_RULES
  // --- not in Comic Chat (its ANGRY/SCARED/BORED rules are empty and shrug/double point
  // were only on the emotion wheel). Weaker than every original rule, so they only fill gaps.
  {FIND_I, ":d", 2, R_LAUGH}, {FIND_I, "xd", 2, R_LAUGH},
  {FIND, ":-p", 2, R_COY}, {FIND, ":p", 2, R_COY}, {FIND, ";p", 2, R_COY},
  {FIND, ":'(", 2, R_SAD}, {WORD_I, "jammer", 1, R_SAD}, {WORD_I, "helaas", 1, R_SAD},
  {FIND, ">:(", 2, R_ANGRY}, {WORD_I, "grr", 2, R_ANGRY}, {WORD_I, "wtf", 2, R_ANGRY}, {WORD_I, "argh", 2, R_ANGRY},
  {FIND_I, ":o", 2, R_SCARED}, {WORD_I, "wow", 2, R_SCARED}, {WORD_I, "omg", 2, R_SCARED},
  {FIND, ":|", 2, R_BORED}, {WORD_I, "meh", 2, R_BORED}, {WORD_I, "zzz", 2, R_BORED}, {WORD_I, "zucht", 2, R_BORED},
  {FIND, "\\o/", 2, R_DOUBLEPOINT}, {WORD_I, "yay", 1, R_DOUBLEPOINT}, {WORD_I, "hoera", 1, R_DOUBLEPOINT},
  {WORD_I, "idk", 1, R_SHRUG}, {WORD_I, "geen idee", 1, R_SHRUG}, {WORD_I, "misschien", 1, R_SHRUG},
#endif
};

// textpose.cpp CheckWord: substr starting a word (after a space) and ending at a space/punctuation
static bool checkWord(const char *buff, const char *sub) {
  int len = strlen(sub);
  for (const char *loc = buff; (loc = strstr(loc, sub)); loc++)
    if (loc == buff || isspace((unsigned char)loc[-1])) {
      char after = loc[len];
      if (!after || isspace((unsigned char)after) || ispunct((unsigned char)after)) return true;
    }
  return false;
}

// textpose.cpp CheckForUppers: no lowercase letter and more than one capital
static bool checkForUppers(const char *b) {
  int n = 0;
  for (; *b; b++) {
    if (islower((unsigned char)*b)) return false;
    if (isupper((unsigned char)*b)) n++;
  }
  return n > 1;
}

static bool isFace(RuleEm e) { return e <= R_SAD || e == R_COY || (e >= R_ANGRY && e <= R_BORED); }

static Mood analyze(const String &text, const char *speaker) {
  Mood m{E_NEUTRAL, G_NONE, K_SAY, "", false};
  String low = text; low.toLowerCase();
  const char *buff = text.c_str(), *lower = low.c_str();
  while (isspace((unsigned char)*buff)) { buff++; lower++; }

  int bestFace = 0, bestGest = 0;
  RuleEm face = R_HAPPY, gest = R_WAVE;
  auto add = [&](RuleEm e, int strength) {
    if (isFace(e)) { if (strength > bestFace) { bestFace = strength; face = e; } }
    else if (strength > bestGest) { bestGest = strength; gest = e; }
  };
  if (checkForUppers(buff)) add(R_SHOUT, 9);                     // AllCaps("");9
  if (strstr(buff, "!!!")) add(R_SHOUT, 9);                      // FindString("!!!");9
  for (const Rule &r : RULES) {
    bool hit = false;
    switch (r.fn) {
      case FIND: hit = strstr(buff, r.arg); break;
      case FIND_I: hit = strstr(lower, r.arg); break;
      case WORD: hit = checkWord(buff, r.arg); break;
      case WORD_I: hit = checkWord(lower, r.arg); break;
      case START_I: {                                            // StartCompare2
        // (Comic Chat meant to test every sentence start, but compares the
        // first one each time, so effectively only the start of the message.)
        int n = strlen(r.arg);
        hit = !strncmp(lower, r.arg, n) && !isalnum((unsigned char)lower[n]);
        break;
      }
    }
    if (hit) add(r.em, r.strength);
  }
  static const Emo faceOf[] = {E_SURPRISED, E_LAUGH, E_HAPPY, E_SAD, E_NEUTRAL, E_NEUTRAL, E_NEUTRAL, E_WINK,
                               E_ANGRY, E_SURPRISED, E_BORED};
  if (bestFace) m.emo = faceOf[face];
  m.gestFirst = bestGest > bestFace;
  if (bestGest) m.gest = gest == R_POINTOTHER ? G_POINT : gest == R_POINTSELF ? G_SELF : gest == R_WAVE ? G_WAVE
                       : gest == R_SHRUG ? G_SHRUG : G_ARMSUP;

  // Addressed to someone ("nick: ...")? Not a Comic Chat rule (it had a
  // talk-to annotation instead), so only as the weakest gesture.
  int sep = -1;
  for (int i = 0; i < (int)text.length() && i < 32; i++) {
    char c = text[i];
    if (c == ':' || c == ',') { sep = i; break; }
    if (c == ' ') break;
  }
  if (sep > 0) {
    String who = text.substring(0, sep);
    if (strcasecmp(who.c_str(), speaker) && ircIsMember(who.c_str())) m.target = who;
  }
#if EXTRA_EMOTION_RULES
  if (!bestGest && m.target.length()) m.gest = G_POINT;
#endif

  // Balloon type: (text) = thought; shouting gets a bold balloon (2.5 has no shout balloon)
  int letters = 0, upper = 0;
  for (char c : text)
    if (isalpha((unsigned char)c)) { letters++; if (isupper((unsigned char)c)) upper++; }
  if (text.length() > 2 && text[0] == '(' && text[text.length() - 1] == ')' && text.indexOf(')') == (int)text.length() - 1)
    m.kind = K_THINK;
  else if ((letters >= 6 && upper * 100 >= letters * 85) || text.indexOf("!!!") >= 0) m.kind = K_SHOUT;
  return m;
}

// ---------------------------------------------------------------- placement

static int findActor(const Panel *p, const char *nick) {
  for (int i = 0; i < p->nActors; i++) if (!strcasecmp(p->actors[i].nick, nick)) return i;
  return -1;
}

static int setActor(Panel *p, int i, const char *nick) {
  Actor &a = p->actors[i];
  memset(&a, 0, sizeof(a));
  strlcpy(a.nick, nick, sizeof(a.nick));
  a.look = comicLookFor(nick);
  return i;
}

static void addBalloon(Panel *p, uint8_t kind, int actor, const String &text, int lines, int w) {
  if (p->nb >= MAX_BALLOONS) return;
  Balloon &b = p->b[p->nb++];
  b.kind = kind; b.actor = actor; b.lines = lines; b.w = min(w, 255);
  b.text = strdup(text.c_str());
  p->used += balloonStackH(kind, lines);
  p->rev++;
}

// Speaker slot in p for nick: present, a free slot, or a silent listener replaced; -1 if full.
static int speakerSlot(Panel *p, const char *nick) {
  int a = findActor(p, nick);
  if (a >= 0) return a;
  if (p->nActors < MAX_ACTORS) return setActor(p, p->nActors++, nick);
  int listener = -1;
  for (int i = 0; i < p->nActors; i++) if (!p->actors[i].spoke) listener = i;
  return listener >= 0 ? setActor(p, listener, nick) : -1;
}

static void say(Panel *p, int a, const Mood &m, const char *text, int lines, int w) {
  Actor &ac = p->actors[a];
  ac.emo = m.emo; ac.gest = m.gest; ac.gestFirst = m.gestFirst; ac.spoke = true;
  p->lastSpeaker = a;
  Balloon &b = p->b[p->nb++];
  b.kind = m.kind; b.actor = a; b.lines = lines; b.w = min(w, 255);
  b.text = (char *)text;
  p->used += balloonStackH(m.kind, lines);
  p->rev++;
}

static void place(const char *nick, const Mood &m, const String &chunk, int lines, int w) {
  Panel *p = current();
  if (p && p->kind == P_TITLE) p = nullptr;
  if (p && p->nb < MAX_BALLOONS) {
    int a = findActor(p, nick);
    // already spoke here, and someone else spoke after: next panel
    bool fresh = a >= 0 && p->actors[a].spoke && p->lastSpeaker != a;
    if (!fresh) {
      // Try it on a copy; Comic Chat starts a new panel when the balloons don't
      // fit, but first tries narrower, taller balloons (GetCloudEstimate).
      static Panel tmp;
      String flat = chunk;
      flat.replace('\n', ' ');
      const uint8_t font = balloonFont(m.kind);
      static const int widths[] = {0, 110, 90, 72, 56};
      // first without extra hyphenation, then allowing one hyphen per balloon
      for (int wi = 0; wi < 9; wi++) {
        String text = chunk;
        int tl = lines, tw = w;
        if (wi) {
          int width = widths[1 + (wi - 1) % 4];
          if (width >= w) continue;
          wrapFill = wi >= 5;
          text = wrapAt(flat, font, width, tl, tw);
          wrapFill = false;
          if (wrapHardBroke || wrapHyphens > 1) continue;   // only at real hyphenation points
          if (tl > MAX_LINES) continue;
        }
        tmp = *p;
        int ta = speakerSlot(&tmp, nick);
        if (ta < 0) break;
        say(&tmp, ta, m, text.c_str(), tl, tw);
        if (renderFits(tmp)) {
          *p = tmp;
          p->b[p->nb - 1].text = strdup(text.c_str());
          return;
        }
      }
    }
  }
  // Like Comic Chat (CUnitPanel::IsSpeaker) a panel only shows who speaks in it.
  p = newPanel();
  int a = setActor(p, 0, nick);
  p->nActors = 1;
  say(p, a, m, nullptr, lines, w);
  p->b[p->nb - 1].text = strdup(chunk.c_str());
}

// Comic Chat clients prefix their lines with "(#G..E..M.) "; strip it and use the mode.
static int8_t stripComicChatPrefix(String &s) {
  if (!s.startsWith("(#")) return -1;
  int end = s.indexOf(") ");
  if (end < 0) return -1;
  int8_t mode = -1;
  int mi = s.indexOf('M');
  if (mi > 0 && mi < end && isdigit(s[mi + 1])) mode = s[mi + 1] - '0';
  s = s.substring(end + 2);
  return mode;
}

void comicSay(const char *nick, const char *raw, bool action) {
  if (!book) return;
  String t = sanitize(raw);
  int8_t ccMode = stripComicChatPrefix(t);
  if (!t.length()) return;
  Mood m = analyze(t, nick);
  if (ccMode == 2) m.kind = K_WHISPER;
  else if (ccMode == 3) m.kind = K_THINK;
  else if (ccMode == 4) m.kind = K_SHOUT;
  else if (ccMode == 5) action = true;
  if (action) { m.kind = K_ACTION; t = String(nick) + " " + t; }
  else if (m.kind == K_THINK && ccMode != 3) { t = t.substring(1, t.length() - 1); t.trim(); }   // (thought)
  t.toUpperCase();     // Comic Chat letters every balloon in capitals

  int lines, widest;
  wrapLang = hyphGuessLang(t.c_str());
  uint8_t font = balloonFont(m.kind);
  int maxW = m.kind == K_ACTION ? PW - 2 * BORDER - 12 : TEXT_MAX_W;
  String wrapped = wrap(t, font, maxW, lines, widest);
  // split into chunks of MAX_LINES lines
  String chunk;
  int n = 0, pos = 0;
  while (pos <= (int)wrapped.length()) {
    int nl = wrapped.indexOf('\n', pos);
    if (nl < 0) nl = wrapped.length();
    if (n) chunk += '\n';
    chunk += wrapped.substring(pos, nl);
    pos = nl + 1;
    if (++n == MAX_LINES || pos > (int)wrapped.length()) {
      int cw = 0, from = 0;
      while (from <= (int)chunk.length()) {
        int e = chunk.indexOf('\n', from);
        if (e < 0) e = chunk.length();
        cw = max(cw, fontWidth(font, chunk.c_str() + from, e - from));
        from = e + 1;
      }
      place(nick, m, chunk, n, cw);
      chunk = ""; n = 0;
    }
  }
}

void comicEvent(const String &text) {
  if (!book) return;
  int lines, widest;
  String t = sanitize(text.c_str());
  t.toUpperCase();
  String w = wrapAt(t, FONT_BALLOON, PW - 2 * BORDER - 12, lines, widest);
  if (lines > MAX_LINES) {                       // too long: keep the first lines
    int cut = -1;
    for (int i = 0; i < MAX_LINES; i++) cut = w.indexOf('\n', cut + 1);
    String last = w.substring(w.lastIndexOf('\n', cut - 1) + 1, cut);
    while (last.length() && fontWidth(FONT_BALLOON, (last + "...").c_str()) > PW - 2 * BORDER - 12)
      last.remove(last.length() - 1);
    w = w.substring(0, w.lastIndexOf('\n', cut - 1) + 1) + last + "...";
    lines = MAX_LINES;
  }
  const int lh = fontLineH(FONT_BALLOON);
  Panel *p = current();
  if (p && p->kind == P_TITLE) p = nullptr;
  if (p && p->nb) {
    Balloon &last = p->b[p->nb - 1];
    // merge with a directly preceding caption when it fits
    bool fits = false;
    if (last.kind == K_CAPTION && last.lines + lines <= MAX_LINES) {
      static Panel tmp;
      tmp = *p;
      String merged = String(last.text) + "\n" + w;
      Balloon &tl = tmp.b[tmp.nb - 1];
      tl.text = (char *)merged.c_str(); tl.lines += lines; tl.w = min(max((int)tl.w, widest), 255);
      fits = renderFits(tmp);
    }
    if (fits) {
      String merged = String(last.text) + "\n" + w;
      free(last.text);
      last.text = strdup(merged.c_str());
      last.lines += lines;
      last.w = max((int)last.w, widest);
      p->used += lines * lh;
      p->rev++;
      return;
    }
  }
  if (p && p->nb < MAX_BALLOONS) {
    static Panel tmp;
    tmp = *p;
    Balloon &b = tmp.b[tmp.nb++];
    b.kind = K_CAPTION; b.actor = -1; b.lines = lines; b.w = min(widest, 255); b.text = (char *)w.c_str();
    if (!renderFits(tmp)) p = nullptr;
  } else p = nullptr;
  if (!p) p = newPanel();
  addBalloon(p, K_CAPTION, -1, w, lines, widest);
}

void comicTitle(const char *channel, const char *const *nicks, int n) {
  if (!book) return;
  Panel *p = newPanel();
  p->kind = P_TITLE;
  p->establishing = false;
  strlcpy(p->title, channel, sizeof(p->title));
  for (int i = 0; i < n && p->nStars < MAX_STARS; i++) {
    strlcpy(p->stars[p->nStars], nicks[i], sizeof(p->stars[0]));
    p->starLook[p->nStars] = comicLookFor(nicks[i]);
    p->nStars++;
  }
  p->rev++;
}
