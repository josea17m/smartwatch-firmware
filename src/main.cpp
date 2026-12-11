#include <esp_heap_caps.h>
// Hardware layer for Waveshare ESP32-S3-Touch-AMOLED-1.75 (466x466 round AMOLED).
// Pin map and driver setup adapted from github.com/mathcampbell/Smartwatch-V5.
#include "watch.h"
#include <Wire.h>
#include <Preferences.h>
#include <sys/time.h>
#include "disp.h"
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>
#include "SensorPCF85063.hpp"
#include "SensorQMI8658.hpp"
#include "TouchDrvCSTXXX.hpp"

#define TOUCH_INT 11
#define TOUCH_RST 40
#define BTN_BOOT 0
#define W DISP_W
#define H DISP_H

static XPowersAXP2101 pmu;
static SensorPCF85063 rtc;
static SensorQMI8658 imu;
static TouchDrvCSTXXX touch;

Settings cfg;
HwState hw;

static bool screenOn = true;
static bool keepAwake = false;
static uint32_t lastInteraction = 0;
static bool swallowTouch = false;
static bool clockValid = false;
static uint32_t statTouchInts = 0, statTouchStale = 0;
static uint32_t statFrames = 0, statFrameUs = 0, statTouchUs = 0, statRefrStart = 0, statLvUs = 0, statLoopUs = 0, statLoops = 0, statGapUs = 0, statDelayUs = 0, lastLoopEnd = 0;

// ---------- settings ----------
void cfgLoad() {
  Preferences p;
  p.begin("watch", true);
  cfg.brightness = p.getUChar("bri", 200);
  cfg.screenTimeoutS = p.getUShort("tmo", 15);
  cfg.h24 = p.getBool("h24", true);
  cfg.accent = p.getUChar("acc", 0);
  cfg.face = p.getUChar("face", 0);
  p.end();
}

void cfgSave() {
  Preferences p;
  p.begin("watch", false);
  p.putUChar("bri", cfg.brightness);
  p.putUShort("tmo", cfg.screenTimeoutS);
  p.putBool("h24", cfg.h24);
  p.putUChar("acc", cfg.accent);
  p.putUChar("face", cfg.face);
  p.end();
}

// ---------- I2C ----------
static bool probe(int sda, int scl) {
  Wire.end();
  Wire.begin(sda, scl);
  Wire.beginTransmission(AXP2101_SLAVE_ADDRESS);
  return Wire.endTransmission() == 0;
}

static void i2cInit() {
  const int pairs[][2] = {{15, 14}, {11, 10}};
  for (auto &p : pairs)
    if (probe(p[0], p[1])) { hw.i2cSda = p[0]; hw.i2cScl = p[1]; break; }
  if (hw.i2cSda < 0) { probe(15, 14); hw.i2cSda = 15; hw.i2cScl = 14; }
  Serial.printf("[I2C] SDA=%d SCL=%d:", hw.i2cSda, hw.i2cScl);
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) Serial.printf(" 0x%02X", a);
  }
  Serial.println();
}

// ---------- clock ----------
// RTC holds UTC once synced over Wi-Fi; local time = UTC + net.utcOffset.
static int monthFromBuild(const char *m) {
  const char *names = "JanFebMarAprMayJunJulAugSepOctNovDec";
  return (strstr(names, m) - names) / 3 + 1;
}

static void rtcInit() {
  hw.rtcOk = rtc.begin(Wire, hw.i2cSda, hw.i2cScl);
  if (!hw.rtcOk) return;
  RTC_DateTime dt = rtc.getDateTime();
  if (dt.getYear() < 2026 || dt.getYear() > 2100) {
    char mon[4] = {0}; int d, y, hh, mm, ss;
    sscanf(__DATE__, "%3s %d %d", mon, &d, &y);
    sscanf(__TIME__, "%d:%d:%d", &hh, &mm, &ss);
    rtc.setDateTime(y, monthFromBuild(mon), d, hh, mm, ss);
    dt = rtc.getDateTime();
  }
  struct tm t = {};
  t.tm_year = dt.getYear() - 1900; t.tm_mon = dt.getMonth() - 1; t.tm_mday = dt.getDay();
  t.tm_hour = dt.getHour(); t.tm_min = dt.getMinute(); t.tm_sec = dt.getSecond();
  setenv("TZ", "UTC0", 1); tzset();
  struct timeval tv = {mktime(&t), 0};
  settimeofday(&tv, nullptr);
  clockValid = true;
}

static void rtcWriteFromSystem() {
  time_t now = time(nullptr);
  struct tm u; gmtime_r(&now, &u);
  if (hw.rtcOk) rtc.setDateTime(u.tm_year + 1900, u.tm_mon + 1, u.tm_mday, u.tm_hour, u.tm_min, u.tm_sec);
  clockValid = true;
}

bool clockNow(struct tm &out) {
  time_t t = time(nullptr) + net.utcOffset;
  gmtime_r(&t, &out);
  return clockValid;
}

// ---------- power / sensors ----------
static void pmuInit() {
  hw.pmuOk = pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, hw.i2cSda, hw.i2cScl);
  if (!hw.pmuOk) return;
  pmu.enableBattDetection();
  pmu.enableBattVoltageMeasure();
  pmu.enableVbusVoltageMeasure();
  pmu.enableTemperatureMeasure();
  pmu.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
  pmu.clearIrqStatus();
  pmu.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ);
}

static void pmuRead() {
  if (!hw.pmuOk) return;
  hw.battPresent = pmu.isBatteryConnect();
  hw.charging = pmu.isCharging();
  hw.usb = pmu.isVbusIn();
  hw.battPercent = hw.battPresent ? pmu.getBatteryPercent() : 0;
  hw.battMv = pmu.getBattVoltage();
  hw.chipTemp = (int)pmu.getTemperature();
}

static void imuInit() {
  for (uint8_t addr : {(uint8_t)QMI8658_L_SLAVE_ADDRESS, (uint8_t)QMI8658_H_SLAVE_ADDRESS}) {
    if (imu.begin(Wire, addr, hw.i2cSda, hw.i2cScl)) { hw.imuOk = true; break; }
  }
  if (!hw.imuOk) return;
  imu.configAccelerometer(SensorQMI8658::ACC_RANGE_4G, SensorQMI8658::ACC_ODR_62_5Hz, SensorQMI8658::LPF_MODE_0);
  imu.enableAccelerometer();
}

// Raise-to-wake: screen-facing axis goes from sideways to dominant.
static bool raiseDetected() {
  if (!hw.imuOk) return false;
  static float hist[8] = {0};
  static uint8_t idx = 0;
  float x, y, z;
  if (!imu.getDataReady() || !imu.getAccelerometer(x, y, z)) return false;
  float mag = sqrtf(x * x + y * y + z * z);
  if (mag < 0.5f) return false;
  float face = fabsf(z) / mag;
  float old = hist[idx];
  hist[idx] = face; idx = (idx + 1) % 8;   // ~0.8 s of history at 100 ms
  return face > 0.85f && old < 0.55f;
}

// ---------- display ----------
void hwSetBrightness(uint8_t v) { if (screenOn) dispBrightness(v); }
void hwKeepAwake(bool on) { keepAwake = on; hwPoke(); }
void hwPoke() { lastInteraction = millis(); }

static void screenSet(bool on) {
  if (on == screenOn) return;
  screenOn = on;
  if (on) { dispPower(true); dispBrightness(cfg.brightness); }
  else { dispBrightness(0); dispPower(false); }
  hwPoke();
}

// ---- frame statistics (printed over serial once per second while rendering) ----
static void refrStartCb(lv_event_t *) { statRefrStart = micros(); }
extern uint32_t uiLastSnapUs;
static uint32_t traceUntil = 0, traceFrames = 0, traceStart = 0, traceWorst = 0;
static void refrReadyCb(lv_event_t *) {
  const uint32_t dt = micros() - statRefrStart;
  statFrames++; statFrameUs += dt;
  if (traceUntil && (int32_t)(millis() - traceUntil) < 0) { traceFrames++; if (dt > traceWorst) traceWorst = dt; }
}
static void statsPrint() {
  if (!statFrames) return;
  Serial.printf("[fps] %lu  frame=%.1fms  dma=%.1fms  touch=%.1fms/s  lv=%.0fms/s  loop=%.0fms/s gap=%.0fms/s delay=%.0fms/s n=%lu int=%lu stale=%lu\n", (unsigned long)statFrames,
                statFrameUs / 1000.0f / statFrames, dispFlushUs / 1000.0f / statFrames, statTouchUs / 1000.0f,
                statLvUs / 1000.0f, statLoopUs / 1000.0f, statGapUs / 1000.0f, statDelayUs / 1000.0f, (unsigned long)statLoops,
                (unsigned long)statTouchInts, (unsigned long)statTouchStale);
  statTouchInts = statTouchStale = 0;
  statFrames = statFrameUs = statTouchUs = statLvUs = statLoopUs = statLoops = statGapUs = statDelayUs = 0;
  dispFlushUs = 0;
}

// The CST9217 sometimes drops the "finger lifted" report: it then keeps answering with the last
// pressed frame until the next touch, and LVGL sees one endless press (the UI looks frozen).
// Every fresh report pulses the INT line, so a press that brings no new INT pulse and no new
// coordinates for TOUCH_STALE_MS is stale: treat it as released until the controller reports again.
#define TOUCH_STALE_MS 150
static volatile uint32_t touchIntCount = 0;
static void IRAM_ATTR touchIsr() { touchIntCount++; }

static void touchRead(lv_indev_t *, lv_indev_data_t *data) {
  int16_t x[5], y[5];
  const uint32_t t0 = micros();
  bool down = hw.touchOk && touch.getPoint(x, y, 1) > 0;
  statTouchUs += micros() - t0;
  static uint32_t seenInts = 0, freshMs = 0;
  static int16_t lastX = -1, lastY = -1;
  static bool stale = false;
  const uint32_t ints = touchIntCount, now = millis();
  const bool newInt = ints != seenInts;
  if (newInt) { statTouchInts += ints - seenInts; seenInts = ints; }
  if (down) {
    const bool moved = x[0] != lastX || y[0] != lastY;
    if (newInt || moved) { freshMs = now; stale = false; }
    lastX = x[0]; lastY = y[0];
    // Only trust the INT line once it has been seen working, so a board without it keeps plain polling.
    if (!stale && ints && now - freshMs > TOUCH_STALE_MS) { stale = true; statTouchStale++; Serial.println("[touch] stale press dropped"); }
    if (stale) down = false;
  } else {
    lastX = lastY = -1; stale = false; freshMs = now;
  }
  if (down && !screenOn) { screenSet(true); swallowTouch = true; }
  static bool wasDown = false;
  if (down != wasDown) { Serial.printf("[touch] %s %d,%d\n", down ? "down" : "up", down ? x[0] : 0, down ? y[0] : 0); wasDown = down; }
  if (!down) swallowTouch = false;
  if (down && !swallowTouch) {
    data->state = LV_INDEV_STATE_PRESSED;
    data->point.x = x[0];
    data->point.y = y[0];
    hwPoke();
  } else {
    data->state = LV_INDEV_STATE_RELEASED;
  }
}

static uint32_t tickCb() { return millis(); }

void setup() {
  // Internal RAM is scarce (Wi-Fi + TLS need ~90 KB of it): any plain malloc() of 512 B or more goes to
  // PSRAM first. Code that needs internal/DMA memory asks for it explicitly with heap_caps_malloc().
  heap_caps_malloc_extmem_enable(512);
  Serial.begin(115200);
  delay(200);
  Serial.println("[watch] boot " FW_VERSION);
  pinMode(BTN_BOOT, INPUT_PULLUP);
  cfgLoad();

  i2cInit();
  pmuInit();
  pmuRead();
  rtcInit();
  imuInit();
  touch.setPins(TOUCH_RST, TOUCH_INT);
  hw.touchOk = touch.begin(Wire, 0x5A, hw.i2cSda, hw.i2cScl);
  if (hw.touchOk) {
    touch.setMaxCoordinates(W, H); touch.setMirrorXY(true, true);
    attachInterrupt(digitalPinToInterrupt(TOUCH_INT), touchIsr, FALLING);
  }
  Serial.printf("[init] pmu=%d rtc=%d imu=%d touch=%d\n", hw.pmuOk, hw.rtcOk, hw.imuOk, hw.touchOk);

  // I2C stays at 100 kHz: at 400 kHz the touch controller stopped reporting touches.

  lv_init();
  lv_tick_set_cb(tickCb);
  lv_display_t *disp = dispBegin(cfg.brightness);
  lv_display_add_event_cb(disp, refrStartCb, LV_EVENT_REFR_START, NULL);
  lv_display_add_event_cb(disp, refrReadyCb, LV_EVENT_REFR_READY, NULL);
  lv_indev_t *indev = lv_indev_create();
  lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(indev, touchRead);

  netBegin();
  uiBegin();
  hwPoke();
}

void loop() {
  const uint32_t loopT0 = micros();
  if (lastLoopEnd) statGapUs += loopT0 - lastLoopEnd;
  const uint32_t now = millis();
  static uint32_t tSec = 0, tFast = 0;

  // Buttons + motion every 100 ms
  if (now - tFast >= 100) {
    tFast = now;
    static bool bootPrev = true;
    bool boot = digitalRead(BTN_BOOT);
    if (!boot && bootPrev) {
      if (!screenOn) screenSet(true);
      else { uiCrown(); hwPoke(); }
    }
    bootPrev = boot;

    if (hw.pmuOk) {
      pmu.getIrqStatus();
      if (pmu.isPekeyShortPressIrq()) screenSet(!screenOn);
      pmu.clearIrqStatus();
    }
    if (!screenOn && raiseDetected()) screenSet(true);
    uiTimerCheck();
  }

  if (now - tSec >= 1000) {
    tSec = now;
    pmuRead();
    statsPrint();
    if (net.rtcNeedsWrite) { rtcWriteFromSystem(); net.rtcNeedsWrite = false; }
    uiTick();
  }

  // Debug navigation over serial (used for FPS benchmarks): see uiDebugCmd()
  while (Serial.available()) {
    screenSet(true); uiDebugCmd(Serial.read()); hwPoke();
    traceStart = millis(); traceUntil = traceStart + 240; traceFrames = 0; traceWorst = 0;   // transitions last 220 ms
  }
  if (traceUntil && (int32_t)(millis() - traceUntil) >= 0) {
    Serial.printf("[anim] %lu frames in 240ms = %lu fps, worst frame %.1fms, snapshots %.1fms\n", (unsigned long)traceFrames,
                  (unsigned long)(traceFrames * 1000 / 240), traceWorst / 1000.0f, uiLastSnapUs / 1000.0f);
    traceUntil = 0;
  }

  // fresh millis(): lastInteraction may be newer than `now` (button/serial this iteration)
  if (screenOn && !keepAwake && (int32_t)(millis() - lastInteraction) > (int32_t)(cfg.screenTimeoutS * 1000UL)) screenSet(false);

  const uint32_t lvT0 = micros();
  uint32_t idle = (uiTransitionStep() || uiCombStep()) ? 0 : lv_timer_handler();
  statLvUs += micros() - lvT0;
  statLoops++;
  statLoopUs += micros() - loopT0;
  const uint32_t dT0 = micros();
  if (!screenOn) delay(30);
  else if (idle > 1) delay(min<uint32_t>(idle, 5));
  statDelayUs += micros() - dT0;
  lastLoopEnd = micros();
}

// Allow UI to wake the screen (timer alarm)
void hwWakeScreen() { screenSet(true); }
