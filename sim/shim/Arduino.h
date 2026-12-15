// Minimal Arduino API for running the watch UI on a Mac (simulator only).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <cmath>
#include <ctime>
#include <algorithm>
using std::max;
using std::min;
#define constrain(x, lo, hi) ((x) < (lo) ? (lo) : (x) > (hi) ? (hi) : (x))

uint32_t millis();
uint32_t micros();
void delay(uint32_t ms);

struct SimSerial {
  template <typename... A> void printf(const char *f, A... a) { std::printf(f, a...); }
  void println(const char *s = "") { std::printf("%s\n", s); }
  void print(const char *s) { std::printf("%s", s); }
  void flush() { fflush(stdout); }
  void write(const uint8_t *, size_t) {}
  int available() { return 0; }
  int read() { return -1; }
};
extern SimSerial Serial;
