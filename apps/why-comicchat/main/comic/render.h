#pragma once
#include <TFT_eSPI.h>
#include "comic.h"

// Draws one complete panel (backdrop, characters, balloons, border) into s.
// The sprite must be PW x PH.
void renderPanel(TFT_eSprite &s, const Panel &p);
void renderEmptyPanel(TFT_eSprite &s, const char *msg);

// Room background (index into ART_BGS); Comic Chat uses one per room.
void renderSetBackground(int i);
int renderBackground();

// Would all balloons of p fit (Comic Chat's balloon layout)? The comic engine
// starts a new panel when not.
bool renderFits(const Panel &p);
