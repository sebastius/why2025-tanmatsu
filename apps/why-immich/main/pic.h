#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "jpg.h"

// Decode a JPEG (the P4's JPEG engine) or a WebP (libwebp) into an RGB565 picture
bool pic_decode(const uint8_t* data, size_t len, picture_t* out);

// Draw the picture into the canvas: the part (sx, sy, sw, sh) scaled to (x, y, w, h), each target pixel the average
// of the source pixels under it (so a photo made smaller keeps its detail instead of flickering into noise).
void pic_draw(const picture_t* p, int sx, int sy, int sw, int sh, int x, int y, int w, int h);
// Fit the whole picture inside the box, centred, keeping its shape
void pic_draw_fit(const picture_t* p, int x, int y, int w, int h);
// Fill the box with the middle of the picture (cut off what sticks out), as in a grid of thumbnails
void pic_draw_fill(const picture_t* p, int x, int y, int w, int h);
// The same into a separate w x h RGB565 buffer (for the thumbnail cache)
void pic_render_fill(const picture_t* p, uint16_t* dst, int w, int h);
