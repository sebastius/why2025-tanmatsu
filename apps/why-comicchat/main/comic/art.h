#pragma once
// Imported art (generated into src/art_data.cpp by tools/import_art.py).
// When ART_NCHARS == 0 the built-in drawn characters are used; when
// ART_NBGS == 0 the built-in backdrop is used.
#include <TFT_eSPI.h>

// One layer of a character: a face, a torso, or (single-image characters) a
// whole body, positioned in the character's own frame (neck point = 0,0).
struct ArtImage {
  uint16_t w, h;
  int16_t x, y;            // top-left in the character's frame
  int16_t faceX;           // where a balloon tail points (frame x)
  int16_t headY;           // bottom of the head (frame y; limits the camera zoom)
  const uint16_t *pal;     // RGB565; index 0 = transparent, 1 = aura (white halo)
  const uint8_t *rle;      // (count, index) pairs; runs never cross a row
  uint32_t len;            // bytes in rle
};

enum { ART_SIMPLE = 1, ART_TORSOFIRST = 2 };

struct ArtChar {
  const char *name;
  int16_t face[8];         // per emotion: face (or body for ART_SIMPLE), index in ART_IMAGES, -1 none
  int16_t torsoE[8];       // per emotion: torso that goes with it, -1 none
  int16_t torsoG[6];       // per gesture: torso (or body); [0] = neutral
  int16_t icon;            // index in ART_IMAGES, -1 = none
  uint8_t flags;
  int16_t box[4];          // x, y, w, h of the neutral pose in the frame: sets the scale
};

// The layers of one pose, in drawing order (Comic Chat's CBodyDouble).
struct ArtPose {
  const ArtChar *ch;
  const ArtImage *part[2];
  int n;
  int16_t faceX, headY;    // frame coordinates
};
// gestFirst: the gesture rule was stronger than the emotion rule (GetBodyFromEmotion)
void artResolve(int c, int emo, int gest, bool gestFirst, ArtPose &out);
// Draw pose with the neutral box mapped to (x, y, w, h): auras first, then the parts.
void artDrawPose(TFT_eSprite &s, const ArtPose &p, int x, int y, int w, int h, bool mirror);

struct ArtBackground {
  const char *name;
  uint16_t w, h;           // stored at 2x the panel size
  const uint8_t *jpg;
  uint32_t len;
};

extern const ArtImage ART_IMAGES[];
extern const ArtChar ART_CHARS[];
extern const int ART_NCHARS;
extern int ART_SELF;          // character for ourselves, -1 = the first one (set by the app)
extern const ArtBackground ART_BGS[];
extern const int ART_NBGS;
extern const int ART_BG_DEFAULT;

// Draw img scaled to dw x dh with its top-left at (x, y); mirror flips horizontally.
enum ArtLayer : uint8_t { LAYER_ALL, LAYER_AURA, LAYER_PART };
void artDrawScaled(TFT_eSprite &s, const ArtImage &img, int x, int y, int dw, int dh, bool mirror,
                   ArtLayer layer = LAYER_ALL);

// Draw background bg into the whole sprite, zoomed by zoom (>= 1) with panel
// row fixedY staying in place (CUnitPanel::AdjustArtToCoord). Returns false
// if decoding failed.
bool artDrawBackground(TFT_eSprite &s, const ArtBackground &bg, float zoom, int fixedY);
// Decode bg into the flash cache if it isn't there yet (takes a second or two).
bool artPrepareBackground(const ArtBackground &bg);
