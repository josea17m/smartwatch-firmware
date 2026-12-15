// Weather / clock state. The watch has no Wi-Fi: ble.cpp fills `net` from the iPhone (WatchLink weather packet,
// iPhone clock over CTS). This file only owns the struct, the weather code names and the remembered UTC offset.
#include "watch.h"
#include <Preferences.h>

NetState net;

const char *weatherText(int c) {
  if (c < 0) return "--";
  if (c == 0) return "Clear";
  if (c <= 2) return "Partly cloudy";
  if (c == 3) return "Cloudy";
  if (c <= 48) return "Fog";
  if (c <= 57) return "Drizzle";
  if (c <= 67) return "Rain";
  if (c <= 77) return "Snow";
  if (c <= 82) return "Showers";
  if (c <= 86) return "Snow showers";
  return "Thunderstorm";
}

void fmtAgo(char *b, size_t n, uint32_t sinceMs) {
  const uint32_t min = sinceMs / 60000;
  if (min < 1) snprintf(b, n, "just now");
  else if (min < 60) snprintf(b, n, "%lu min ago", (unsigned long)min);
  else snprintf(b, n, "%lu h ago", (unsigned long)(min / 60));
}

void netBegin() {
  Preferences p;
  p.begin("net", true);   // namespace kept from the Wi-Fi days (it holds the UTC offset; old Wi-Fi keys are ignored)
  net.utcOffset = p.getInt("off", 0);
  p.end();
}

void netSetUtcOffset(int32_t seconds) {
  if (seconds == net.utcOffset) return;
  net.utcOffset = seconds;
  Preferences p;
  p.begin("net", false);
  p.putInt("off", seconds);
  p.end();
}
