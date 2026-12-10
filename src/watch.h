#pragma once
#include <Arduino.h>
#include <lvgl.h>
#include <time.h>

#define FW_VERSION "0.2.0"

// ---- Persistent settings (NVS) ----
struct Settings {
  uint8_t brightness = 200;
  uint16_t screenTimeoutS = 15;
  bool h24 = true;
  uint8_t accent = 0;
  uint8_t face = 0;   // 0 = analog, 1 = modular
};
extern Settings cfg;
void cfgLoad();
void cfgSave();

// ---- Hardware (main.cpp) ----
struct HwState {
  bool battPresent = false, charging = false, usb = false;
  int battPercent = 0, battMv = 0, chipTemp = 0;
  bool imuOk = false, pmuOk = false, rtcOk = false, touchOk = false;
  int i2cSda = -1, i2cScl = -1;
};
extern HwState hw;
void hwSetBrightness(uint8_t v);   // applies immediately (does not save)
void hwKeepAwake(bool on);         // flashlight, setup portal...
void hwPoke();                     // user interaction: reset sleep timer
void hwWakeScreen();
bool clockNow(struct tm &out);     // local time; false if clock never set

// ---- Network (net.cpp) ----
struct NetState {
  volatile bool portalActive = false;
  volatile bool syncing = false;
  volatile bool weatherOk = false;
  volatile bool rtcNeedsWrite = false;
  char apPass[12] = "";
  char ssid[33] = "";
  char city[48] = "";
  char status[48] = "Wi-Fi not set up";
  float temp = 0, tmax = 0, tmin = 0;
  int wcode = -1;
  int32_t utcOffset = 0;
};
extern NetState net;
void netBegin();
void netRequestSync();
void netStartPortal();
void netStopPortal();
void netForget();
const char *weatherText(int code);

// ---- UI (ui.cpp) ----
void uiBegin();
void uiTick();        // once per second
void uiCrown();       // BOOT button
void uiTimerCheck();  // called from loop
void uiDebugCmd(char c);
bool uiTransitionStep();
bool uiCombStep();   // true while a screen transition is being drawn
lv_color_t accentColor();
