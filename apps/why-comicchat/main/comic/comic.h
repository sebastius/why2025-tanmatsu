#pragma once
// Comic engine: turns chat lines into comic panels (in the spirit of Microsoft
// Comic Chat): per message an emotion, a gesture and a balloon type are derived
// from the text, speakers are placed in panels and a new panel starts when the
// conversation flow or the available space requires it.
#include <Arduino.h>

// Panel geometry (pixels). Two panels side by side on the 320x240 screen.
// Tanmatsu: wider panels (same height), so three of them fill the 800 px screen.
#include "device.h"
#if CC_TANMATSU
#define PW 182
#else
#define PW 156
#endif
#define PH 224
#define BORDER 2           // panel border width (CUnitPanel::m_borderWidth)
#define BAL_TOP 6          // first balloon y
#define BAL_BOTTOM (PH / 2 - 4)  // balloons stay in the top half (CUnitPanel::GetBalloonRect)
#define BAL_PAD_X 10       // text inset in a balloon
#define BAL_PAD_Y 6
#define BAL_GAP 4          // vertical space between balloons
#define TEXT_MAX_W (PW - 2 * BORDER - 2 * BAL_PAD_X - 8)
#define MAX_LINES 7        // longer messages are split over several balloons
#define MAX_STARS 7        // rows in the "Starring" list of a title panel
#define MAX_ACTORS 3        // Comic Chat allows 5; our panel is narrow
#define MAX_BALLOONS 8
#define MAX_PANELS 40
#define NLOOKS 12          // built-in looks for other users
#define LOOK_SELF 255      // Actor.look value for ourselves

enum Emo : uint8_t { E_NEUTRAL, E_HAPPY, E_LAUGH, E_SAD, E_ANGRY, E_SURPRISED, E_WINK, E_BORED, E_COUNT };
enum Gest : uint8_t { G_NONE, G_WAVE, G_SELF, G_POINT, G_SHRUG, G_ARMSUP, G_COUNT };
enum Kind : uint8_t { K_SAY, K_THINK, K_SHOUT, K_WHISPER, K_ACTION, K_CAPTION };

struct Actor {
  char nick[17];
  uint8_t look;
  uint8_t emo, gest;
  bool gestFirst;   // the gesture rule was stronger than the emotion rule
  bool spoke;
};

struct Balloon {
  uint8_t kind;
  int8_t actor;     // -1 for captions
  uint8_t lines;
  uint8_t w;        // widest text line in px
  char *text;       // wrapped, lines separated by '\n', ASCII only
};

enum PanelKind : uint8_t { P_NORMAL, P_TITLE };

struct Panel {
  uint32_t seq;     // increasing panel number
  uint16_t rev;     // bumped on every change (for redraw)
  uint8_t kind;     // PanelKind
  bool establishing;  // first panel after the title: wide shot, no zoom
  char title[24];   // P_TITLE: room name
  char stars[MAX_STARS][17];
  uint8_t starLook[MAX_STARS];
  uint8_t nStars;
  Actor actors[MAX_ACTORS];
  uint8_t nActors;
  Balloon b[MAX_BALLOONS];
  uint8_t nb;
  int16_t used;     // y where the next balloon would go
  int8_t lastSpeaker;
};

struct ComicBook;
ComicBook *comicNewBook();          // an empty comic (one per channel)
void comicFreeBook(ComicBook *b);
void comicUse(ComicBook *b);        // the comic the functions below work on
void comicInit();                   // forget everybody's looks
void comicTouchNewest();            // redraw the newest panel of every comic (our own look changed)
void comicSay(const char *nick, const char *raw, bool action = false);
void comicEvent(const String &text);
// Title panel ("#chan / Starring ...") as Comic Chat starts every page with.
void comicTitle(const char *channel, const char *const *nicks, int n);
uint8_t comicLookFor(const char *nick);
// "# Appears as <name>": nick from now on looks like that character. Returns
// its index, or -1 when there is no such character.
int comicSetLook(const char *nick, const char *charName);
uint8_t balloonFont(uint8_t kind);
void comicRename(const char *oldNick, const char *newNick);
int comicCount();
const Panel *comicPanel(int i);   // 0 = oldest
int comicIndexOfSeq(uint32_t seq); // -1 if gone

// Helpers shared with the renderer
int balloonStackH(uint8_t kind, int lines);
