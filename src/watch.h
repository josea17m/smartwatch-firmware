#pragma once
#include <Arduino.h>
#include <lvgl.h>
#include <time.h>

#define FW_VERSION "0.4.0"

// ---- Persistent settings (NVS) ----
struct Settings {
  uint8_t brightness = 200;
  uint16_t screenTimeoutS = 15;
  bool h24 = false;            // 12-hour clock by default
  uint16_t stepGoal = 8000;
  uint8_t accent = 0;
  uint8_t face = 0;   // 0 = analog, 1 = modular
  bool bluetooth = true;   // BLE: iPhone notifications, time, app link
};
extern Settings cfg;
void cfgLoad();
void cfgSave();

// ---- Hardware (main.cpp) ----
struct HwState {
  bool battPresent = false, charging = false, usb = false;
  int battPercent = 0, battMv = 0, chipTemp = 0;   // battPercent: smoothed, shown in the UI
  int battPercentRaw = 0;                          // AXP2101 gauge as read
  uint32_t steps = 0;           // today, from the IMU's step counter
  uint16_t stepsHour[24] = {};  // steps per hour today
  bool imuOk = false, pmuOk = false, rtcOk = false, touchOk = false;
  int i2cSda = -1, i2cScl = -1;
};
extern HwState hw;
void hwSetBrightness(uint8_t v);   // applies immediately (does not save)
void hwKeepAwake(bool on);         // flashlight, setup portal...
void hwPoke();                     // user interaction: reset sleep timer
void hwWakeScreen();
void hwKickLoop();                 // any task: end the main loop's sleep now (BLE data arrived)
bool clockNow(struct tm &out);     // local time; false if clock never set

// Battery calibration test (main.cpp): screen pinned on at brightness 140, one flash record a minute.
enum CalStart { CAL_OK, CAL_ON_USB, CAL_NO_BATT, CAL_FS_ERROR };
CalStart calStart();                // refuses on USB
void calStop(const char *why);
bool calActive();
uint32_t calRecords();              // records written by the running test

// ---- Weather and clock state (net.cpp) ----
// There is no Wi-Fi: everything here is filled by ble.cpp from the iPhone (WatchLink app weather packet,
// CTS time). net.cpp only owns the struct and remembers the UTC offset across reboots.
struct NetState {
  volatile bool weatherOk = false;
  volatile bool rtcNeedsWrite = false;
  char city[25] = "";                     // "place" of the weather packet (max 24 chars)
  // Weather, all in °F / mph
  float temp = 0, tmax = 0, tmin = 0, feels = 0, wind = 0, uv = 0;
  int wcode = -1, humidity = 0, rainPct = 0;
  bool isDay = true;
  int sunrise = -1, sunset = -1;          // minutes after local midnight
  struct Hour { int8_t hour; int16_t temp; int8_t code; uint8_t rain; } hours[12];
  int nHours = 0;
  struct Day { int8_t wday; int16_t hi, lo; int8_t code; uint8_t rain; } days[5];
  int nDays = 0;
  uint32_t updatedAt = 0;                 // millis() when the last weather packet arrived (0 = never)
  int32_t utcOffset = 0;
};
extern NetState net;
void netBegin();                          // loads the saved UTC offset
void netSetUtcOffset(int32_t seconds);    // from BLE time / weather: remembers it across reboots
const char *weatherText(int code);
void fmtAgo(char *b, size_t n, uint32_t sinceMs);   // "just now" / "5 min ago" / "2 h ago"

// ---- UI (ui.cpp) ----
void uiBegin();
void uiTick();        // once per second
void uiCrown();       // BOOT button
void uiTimerCheck();  // called from loop
void uiDebugCmd(char c);
bool uiTransitionStep();
bool uiCombStep();   // true while a screen transition is being drawn
lv_color_t accentColor();
void uiChargeView(bool on);   // charging screen in place of the face
bool uiChargeActive();
uint32_t uiNotifMinTimeoutMs();   // screen timeout floor while a notification card is open (reading), else 0
void uiFoundWatch();          // "Found!" card: the iPhone app asked where the watch is (findWatch command)
