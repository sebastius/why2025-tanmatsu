// Just enough of the Arduino core for the Comic Chat engine (from the CYD port) on ESP-IDF.
#pragma once
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <string>
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"

using std::max;
using std::min;

#ifndef DEG_TO_RAD
#define DEG_TO_RAD 0.017453292519943295f
#endif
#ifndef PI
#define PI 3.14159265358979f
#endif

static inline uint32_t millis(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static inline uint32_t micros(void) { return (uint32_t)esp_timer_get_time(); }
template <class T, class L, class H>
static inline T constrain(T x, L lo, H hi) { return x < (T)lo ? (T)lo : (x > (T)hi ? (T)hi : x); }
static inline long random(long hi) { return hi > 0 ? (long)(esp_random() % (uint32_t)hi) : 0; }
static inline long random(long lo, long hi) { return hi > lo ? lo + random(hi - lo) : lo; }

class String {
 public:
  String() {}
  String(const char *s) : s_(s ? s : "") {}
  String(const char *s, size_t n) : s_(s, n) {}
  String(const std::string &s) : s_(s) {}
  String(char c) : s_(1, c) {}
  String(int v) : s_(std::to_string(v)) {}
  String(unsigned v) : s_(std::to_string(v)) {}
  String(long v) : s_(std::to_string(v)) {}
  String(unsigned long v) : s_(std::to_string(v)) {}

  const char *c_str() const { return s_.c_str(); }
  std::string::const_iterator begin() const { return s_.begin(); }
  std::string::const_iterator end() const { return s_.end(); }
  unsigned length() const { return (unsigned)s_.size(); }
  char operator[](unsigned i) const { return i < s_.size() ? s_[i] : 0; }
  char &operator[](unsigned i) { return s_[i]; }
  char charAt(unsigned i) const { return (*this)[i]; }

  String substring(unsigned from) const { return from < s_.size() ? String(s_.substr(from)) : String(); }
  String substring(unsigned from, unsigned to) const {
    if (from > to) std::swap(from, to);
    if (from >= s_.size()) return String();
    return String(s_.substr(from, to - from));
  }
  int indexOf(char c, unsigned from = 0) const { return pos(s_.find(c, from)); }
  int indexOf(const String &t, unsigned from = 0) const { return pos(s_.find(t.s_, from)); }
  int indexOf(const char *t, unsigned from = 0) const { return pos(s_.find(t, from)); }
  int lastIndexOf(char c) const { return pos(s_.rfind(c)); }
  int lastIndexOf(char c, int from) const { return from < 0 ? -1 : pos(s_.rfind(c, (size_t)from)); }
  int lastIndexOf(const String &t) const { return pos(s_.rfind(t.s_)); }
  bool startsWith(const String &t) const { return s_.compare(0, t.s_.size(), t.s_) == 0; }
  bool endsWith(const String &t) const {
    return s_.size() >= t.s_.size() && s_.compare(s_.size() - t.s_.size(), t.s_.size(), t.s_) == 0;
  }
  void remove(unsigned i) { if (i < s_.size()) s_.erase(i); }
  void remove(unsigned i, unsigned n) { if (i < s_.size()) s_.erase(i, n); }
  void replace(const String &a, const String &b) {
    if (a.s_.empty()) return;
    for (size_t p = 0; (p = s_.find(a.s_, p)) != std::string::npos; p += b.s_.size()) s_.replace(p, a.s_.size(), b.s_);
  }
  void toLowerCase() { for (auto &c : s_) c = (char)tolower((unsigned char)c); }
  void toUpperCase() { for (auto &c : s_) c = (char)toupper((unsigned char)c); }
  void trim() {
    size_t a = 0, b = s_.size();
    while (a < b && isspace((unsigned char)s_[a])) a++;
    while (b > a && isspace((unsigned char)s_[b - 1])) b--;
    s_ = s_.substr(a, b - a);
  }
  void reserve(unsigned n) { s_.reserve(n); }
  bool isEmpty() const { return s_.empty(); }
  bool equalsIgnoreCase(const String &t) const { return strcasecmp(c_str(), t.c_str()) == 0; }

  String &operator+=(const String &t) { s_ += t.s_; return *this; }
  String &operator+=(const char *t) { s_ += t ? t : ""; return *this; }
  String &operator+=(char c) { s_ += c; return *this; }
  friend String operator+(const String &a, const String &b) { return String(a.s_ + b.s_); }
  friend String operator+(const String &a, const char *b) { return String(a.s_ + (b ? b : "")); }
  friend String operator+(const char *a, const String &b) { return String((a ? a : "") + b.s_); }
  friend String operator+(const String &a, char c) { return String(a.s_ + c); }
  bool operator==(const String &t) const { return s_ == t.s_; }
  bool operator==(const char *t) const { return s_ == (t ? t : ""); }
  bool operator!=(const String &t) const { return s_ != t.s_; }
  bool operator!=(const char *t) const { return !(*this == t); }
  bool operator<(const String &t) const { return s_ < t.s_; }

 private:
  static int pos(size_t p) { return p == std::string::npos ? -1 : (int)p; }
  std::string s_;
};

// Serial: log output only (the badge's serial port is the console).
struct SerialLog {
  template <class... A>
  void printf(const char *fmt, A... a) { ::printf(fmt, a...); }
  void print(const String &s) { fputs(s.c_str(), stdout); }
  void print(const char *s) { fputs(s, stdout); }
  void println(const String &s) { puts(s.c_str()); }
  void println(const char *s = "") { puts(s); }
};
extern SerialLog Serial;

struct EspInfo {
  uint32_t getFreeHeap() { return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_DEFAULT); }
};
extern EspInfo ESP;
