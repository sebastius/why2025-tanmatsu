#include "hyph.h"

static const int MAXW = 48;
static const uint8_t END = 31;

static int sym(char c) {
  if (c == '.') return 0;
  if (c == '\'') return 27;
  c = tolower((unsigned char)c);
  if (c >= 'a' && c <= 'z') return c - 'a' + 1;
  return -1;
}

// compare a pattern's symbols (encoded bytes up to END) with key[0..kn)
static int cmpKey(const uint8_t *e, const uint8_t *key, int kn) {
  for (int i = 0;; i++) {
    int s = e[i] & 31;
    if (s == END) return i == kn ? 0 : -1;
    if (i == kn) return 1;
    if (s != key[i]) return s < key[i] ? -1 : 1;
  }
}

// Find the pattern with exactly the letters key[0..kn); copies its encoded bytes to out.
static bool lookup(const HyphPatterns &P, const uint8_t *key, int kn, uint8_t *out) {
  int lo = 0, hi = P.nBlocks - 1;                // last block whose first pattern <= key
  while (lo < hi) {
    int mid = (lo + hi + 1) / 2;
    if (cmpKey(P.data + P.index[mid] + 1, key, kn) <= 0) lo = mid; else hi = mid - 1;
  }
  const uint8_t *p = P.data + P.index[lo];
  const uint8_t *end = lo + 1 < P.nBlocks ? P.data + P.index[lo + 1] : nullptr;
  uint8_t cur[16];
  int count = 0;
  while ((!end || p < end) && count < 32) {
    if (lo == P.nBlocks - 1 && count >= P.nPatterns - lo * 32) break;
    int shared = *p++, n = shared;
    while (n < 16) { cur[n] = *p++; if ((cur[n++] & 31) == END) break; }
    int c = cmpKey(cur, key, kn);
    if (c == 0) { memcpy(out, cur, n); return true; }
    if (c > 0) return false;                     // sorted: passed it
    count++;
  }
  return false;
}

static bool exceptionPoints(const HyphPatterns &P, const char *w, int n, bool *ok) {
  for (const char *const *e = P.exceptions; *e; e++) {
    const char *x = *e;
    int i = 0, k = 0;
    bool brk = false, match = true;
    static bool tmp[MAXW];
    memset(tmp, 0, n);
    for (; x[k]; k++) {
      if (x[k] == '-') { brk = true; continue; }
      if (i >= n || tolower((unsigned char)w[i]) != x[k]) { match = false; break; }
      if (brk && i) tmp[i] = true;
      brk = false;
      i++;
    }
    if (match && i == n) { memcpy(ok, tmp, n); return true; }
  }
  return false;
}

int hyphenate(HyphLang lang, const char *w, int n, bool *ok) {
  memset(ok, 0, n);
  if (n < 4 || n > MAXW - 2) return 0;
  for (int i = 0; i < n; i++) if (sym(w[i]) <= 0) return 0;
  const HyphPatterns &P = HYPH_LANGS[lang];
  const int leftMin = 2, rightMin = lang == HYPH_EN ? 3 : 2;
  if (!exceptionPoints(P, w, n, ok)) {
    uint8_t key[MAXW], val[MAXW + 1] = {0}, pat[16];
    int kn = n + 2;
    key[0] = 0; key[kn - 1] = 0;
    for (int i = 0; i < n; i++) key[i + 1] = sym(w[i]);
    for (int s = 0; s < kn; s++)
      for (int l = 1; l <= P.maxLen && s + l <= kn; l++)
        if (lookup(P, key + s, l, pat))
          for (int j = 0; j <= l; j++) {          // digit j sits before letter j of the pattern
            uint8_t d = pat[j] >> 5;
            if (d > val[s + j]) val[s + j] = d;
          }
    // val[k] is the value between key[k-1] and key[k]; key[k] = word[k-1]
    for (int i = 1; i < n; i++) ok[i] = val[i + 1] & 1;
  }
  int count = 0;
  for (int i = 0; i < n; i++) {
    if (i < leftMin || n - i < rightMin) ok[i] = false;
    if (w[i] == '\'' || (i && w[i - 1] == '\'')) ok[i] = false;
    count += ok[i];
  }
  return count;
}

HyphLang hyphGuessLang(const char *text) {
  static const char *const nl[] = {"de", "het", "een", "en", "van", "ik", "je", "jij", "niet", "dat", "die", "op", "te",
                                   "wat", "met", "voor", "maar", "ook", "nog", "er", "zijn", "ben", "heb", "wel", "naar",
                                   "als", "dan", "kan", "moet", "om", "bij", "uit", "hoe", "waar", "zo", "al", "nu", "even",
                                   "gewoon", "geen", "wie", "mijn", "we", "wij", "hebben", "deze", "dit", "toch", nullptr};
  static const char *const en[] = {"the", "a", "an", "and", "of", "i", "you", "not", "that", "this", "on", "to", "what",
                                   "with", "for", "but", "also", "it", "are", "have", "was", "be", "can", "just", "if",
                                   "how", "where", "now", "there", "my", "your", "they", "does", "don't", "it's", "i'm",
                                   "is", "anyone", "should", "would", nullptr};
  int score = 0;
  const char *p = text;
  while (*p) {
    while (*p && !isalpha((unsigned char)*p)) p++;
    const char *s = p;
    while (*p && (isalpha((unsigned char)*p) || *p == '\'')) p++;
    int n = p - s;
    if (!n || n > 8) continue;
    char w[9];
    for (int i = 0; i < n; i++) w[i] = tolower((unsigned char)s[i]);
    w[n] = 0;
    for (const char *const *x = nl; *x; x++) if (!strcmp(w, *x)) score++;
    for (const char *const *x = en; *x; x++) if (!strcmp(w, *x)) score--;
  }
  return score < 0 ? HYPH_EN : HYPH_NL;
}
