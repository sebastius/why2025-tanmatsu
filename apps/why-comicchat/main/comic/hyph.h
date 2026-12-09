#pragma once
// Liang/TeX hyphenation for Dutch and English (patterns in src/hyph_data.cpp,
// made by tools/make_hyph.py).
#include <Arduino.h>

struct HyphPatterns {
  const uint8_t *data;
  const uint32_t *index;
  uint16_t nBlocks, nPatterns;
  uint8_t maxLen;
  const char *const *exceptions;   // "hy-phen-ation", nullptr-terminated
};
extern const HyphPatterns HYPH_LANGS[2];

enum HyphLang : uint8_t { HYPH_NL, HYPH_EN };

// Guess the language of a whole message from common function words (default Dutch).
HyphLang hyphGuessLang(const char *text);

// Hyphenation points of word[0..n): ok[i] true = a break may go before word[i].
// Only letters (and ') count; anything else gives no points. Case-insensitive.
// Returns the number of points.
int hyphenate(HyphLang lang, const char *word, int n, bool *ok);
