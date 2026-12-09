// Hardware layer for Waveshare ESP32-S3-Touch-AMOLED-1.75 (466x466 round AMOLED).
// Pin map and driver setup adapted from github.com/mathcampbell/Smartwatch-V5.
#include "watch.h"
#include <Wire.h>
#include <Preferences.h>
#include <sys/time.h>
#include <Arduino_GFX_Library.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>
#include "SensorPCF85063.hpp"
#include "SensorQMI8658.hpp"
#include "TouchDrvCSTXXX.hpp"

#define LCD_CS 12
#define LCD_SCK 38
#define LCD_D0 4
#define LCD_D1 5
#define LCD_D2 6
#define LCD_D3 7
#define LCD_RST 39
#define TOUCH_INT 11
#define TOUCH_RST 40
#define BTN_BOOT 0
#define W 466
#define H 466

static Arduino_DataBus *bus = new Arduino_ESP32QSPI(LCD_CS, LCD_SCK, LCD_D0, LCD_D1, LCD_D2, LCD_D3);
static Arduino_CO5300 *gfx = new Arduino_CO5300(bus, LCD_RST, 0, W, H, 6, 0, 0, 0);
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

// ---------- settings ----------
void cfgLoad() {
  Preferences p;
  p.begin("watch", true);
  cfg.brightness = p.getUChar("bri", 200);
  cfg.screenTimeoutS = p.getUShort("tmo", 15);
  cfg.h24 = p.getBool("h24", true);
  cfg.accent = p.getUChar("acc", 0);
  p.end();
}

void cfgSave() {
  Preferences p;
  p.begin("watch", false);
  p.putUChar("bri", cfg.brightness);
  p.putUShort("tmo", cfg.screenTimeoutS);
  p.putBool("h24", cfg.h24);
  p.putUChar("acc", cfg.accent);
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
void hwSetBrightness(uint8_t v) { if (screenOn) gfx->setBrightness(v); }
void hwKeepAwake(bool on) { keepAwake = on; hwPoke(); }
void hwPoke() { lastInteraction = millis(); }

static void screenSet(bool on) {
  if (on == screenOn) return;
  screenOn = on;
  if (on) { gfx->displayOn(); gfx->setBrightness(cfg.brightness); }
  else { gfx->setBrightness(0); gfx->displayOff(); }
  hwPoke();
}

static void flushCb(lv_display_t *d, const lv_area_t *a, uint8_t *px) {
  const int32_t w = lv_area_get_width(a), h = lv_area_get_height(a);
  constexpr int32_t CHUNK = 20;
  static uint16_t *dma = (uint16_t *)heap_caps_malloc(W * CHUNK * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
  const uint16_t *src = (const uint16_t *)px;
  gfx->startWrite();
  for (int32_t y = 0; y < h; y += CHUNK) {
    const int32_t n = min(CHUNK, h - y);
    memcpy(dma, src + y * w, w * n * 2);
    gfx->draw16bitRGBBitmap(a->x1, a->y1 + y, dma, w, n);
  }
  gfx->endWrite();
  lv_display_flush_ready(d);
}

static void rounderCb(lv_event_t *e) {   // CO5300 needs even-aligned areas
  lv_area_t *a = (lv_area_t *)lv_event_get_param(e);
  a->x1 &= ~1; a->y1 &= ~1; a->x2 |= 1; a->y2 |= 1;
}

static void touchRead(lv_indev_t *, lv_indev_data_t *data) {
  int16_t x[5], y[5];
  bool down = hw.touchOk && touch.getPoint(x, y, 1) > 0;
  if (down && !screenOn) { screenSet(true); swallowTouch = true; }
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
  if (hw.touchOk) { touch.setMaxCoordinates(W, H); touch.setMirrorXY(true, true); }
  Serial.printf("[init] pmu=%d rtc=%d imu=%d touch=%d\n", hw.pmuOk, hw.rtcOk, hw.imuOk, hw.touchOk);

  gfx->begin(30000000);
  gfx->setBrightness(cfg.brightness);

  lv_init();
  lv_tick_set_cb(tickCb);
  const uint32_t bufBytes = W * 120 * sizeof(lv_color_t);
  void *buf = heap_caps_malloc(bufBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  lv_display_t *disp = lv_display_create(W, H);
  lv_display_set_flush_cb(disp, flushCb);
  lv_display_set_buffers(disp, buf, NULL, bufBytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
  lv_display_add_event_cb(disp, rounderCb, LV_EVENT_INVALIDATE_AREA, NULL);
  lv_indev_t *indev = lv_indev_create();
  lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(indev, touchRead);

  netBegin();
  uiBegin();
  hwPoke();
}

void loop() {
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
    if (net.rtcNeedsWrite) { rtcWriteFromSystem(); net.rtcNeedsWrite = false; }
    uiTick();
  }

  if (screenOn && !keepAwake && now - lastInteraction > cfg.screenTimeoutS * 1000UL) screenSet(false);

  lv_timer_handler();
  delay(screenOn ? 5 : 30);
}

// Allow UI to wake the screen (timer alarm)
void hwWakeScreen() { screenSet(true); }
