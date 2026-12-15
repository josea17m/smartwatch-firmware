#include <esp_heap_caps.h>
// Hardware layer for Waveshare ESP32-S3-Touch-AMOLED-1.75 (466x466 round AMOLED).
// Pin map and driver setup adapted from github.com/mathcampbell/Smartwatch-V5.
#include "watch.h"
#include <Wire.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <sys/time.h>
#include <esp_sleep.h>
#include <esp_pm.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/gpio.h>
#include "disp.h"
#include "steps.h"
#include "ble.h"
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>
#include "SensorPCF85063.hpp"
#include "SensorQMI8658.hpp"
#include "TouchDrvCSTXXX.hpp"

#define TOUCH_INT 11
#define TOUCH_RST 40
#define BTN_BOOT 0
#define IMU_INT2 21   // QMI8658 INT2, wired straight to a GPIO (INT1 goes through the TCA9554 expander)
#define PA_CTRL 46    // NS4150B speaker amplifier enable, active high (Waveshare BSP)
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
// Battery calibration test (see calStart): screen pinned on at a fixed brightness, one record a minute in flash.
static bool calRunning = false;
#define CAL_BRIGHTNESS 140
static inline uint8_t faceBrightness() { return calRunning ? CAL_BRIGHTNESS : cfg.brightness; }
static inline bool awakeLocked() { return keepAwake || calRunning; }   // hwKeepAwake() callers (flashlight, find-my-watch...) must not release the test
static uint32_t lastInteraction = 0;
static bool swallowTouch = false;
static volatile bool chargeExitReq = false;   // a touch on the charging screen: back to the face
#define CHARGE_BRIGHTNESS 28                  // dim, always-on charging screen
static bool clockValid = false;
static bool touchAsleep = false;   // CST9217 in sleep mode (night, screen off): no tap to wake
static void touchSleepSet(bool sleep);
static uint32_t statTouchInts = 0, statTouchStale = 0;
static uint32_t statFrames = 0, statFrameUs = 0, statTouchUs = 0, statRefrStart = 0, statLvUs = 0, statLoopUs = 0, statLoops = 0, statGapUs = 0, statDelayUs = 0, lastLoopEnd = 0;

// ---------- settings ----------
void cfgLoad() {
  Preferences p;
  p.begin("watch", true);
  cfg.brightness = p.getUChar("bri", 140);
  cfg.screenTimeoutS = p.getUShort("tmo", 15);
  cfg.h24 = p.getBool("h24", false);
  cfg.stepGoal = p.getUShort("goal", 8000);
  const uint8_t ver = p.getUChar("cfgv", 1);
  cfg.accent = p.getUChar("acc", 0);
  cfg.face = p.getUChar("face", 0);
  cfg.bluetooth = p.getBool("bt", true);
  p.end();
  if (ver < 2) cfg.h24 = false;                   // v0.3: the user asked for 12-hour time
  if (ver < 3 && cfg.brightness == 200) cfg.brightness = 140;   // v3: new default 140 (200 was the old default; custom values stay)
  if (ver < 3) cfgSave();
}

void cfgSave() {
  Preferences p;
  p.begin("watch", false);
  p.putUChar("bri", cfg.brightness);
  p.putUShort("tmo", cfg.screenTimeoutS);
  p.putBool("h24", cfg.h24);
  p.putUChar("acc", cfg.accent);
  p.putUChar("face", cfg.face);
  p.putBool("bt", cfg.bluetooth);
  p.putUShort("goal", cfg.stepGoal);
  p.putUChar("cfgv", 3);
  p.end();
}

// ---------- I2C ----------
static bool probe(int sda, int scl) {
  Wire.end();
  Wire.begin(sda, scl);
  Wire.beginTransmission(AXP2101_SLAVE_ADDRESS);
  return Wire.endTransmission() == 0;
}

static int i2cReadReg(uint8_t addr, uint8_t reg) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return -1;
  Wire.requestFrom(addr, (uint8_t)1);
  return Wire.available() ? Wire.read() : -1;
}
static bool i2cWriteReg(uint8_t addr, uint8_t reg, uint8_t val) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  Wire.write(val);
  return Wire.endTransmission() == 0;
}
static int axpReg(uint8_t reg) { return i2cReadReg(AXP2101_SLAVE_ADDRESS, reg); }
static void logRails(const char *when);

// The audio chips are unused but powered: ES8311 codec (0x18) and ES7210 mic ADC (0x40, also drives the mic
// bias). Put both into power-down, and pull the I2S lines down so their clock/data inputs never float (a floating
// CMOS input can draw current). Register sequences: the stop/suspend writes of Espressif's esp-adf drivers for
// these chips, not checked against the datasheets; the values read back are logged.
#define I2S_MCLK 42
#define I2S_SCLK 9
#define I2S_LRCK 45
#define I2S_DSDIN 8
#define I2S_ASDOUT 10
static void audioPowerDown() {
  for (int p : {I2S_MCLK, I2S_SCLK, I2S_LRCK, I2S_DSDIN, I2S_ASDOUT}) pinMode(p, INPUT_PULLDOWN);
  // (esp-adf also writes 0x00 = 0x07 last; on this chip that reset the registers back to 06=00 01=20, so it is left out)
  static const uint8_t es7210[][2] = {{0x4B, 0xFF}, {0x4C, 0xFF}, {0x06, 0x07}, {0x40, 0x80}, {0x01, 0x7F}};
  static const uint8_t es8311[][2] = {{0x32, 0x00}, {0x17, 0x00}, {0x0E, 0xFF}, {0x12, 0x02}, {0x14, 0x00},
                                      {0x0D, 0xFA}, {0x15, 0x00}, {0x37, 0x08}, {0x45, 0x01}};
  int ok7210 = 0, ok8311 = 0;
  for (auto &w : es7210) ok7210 += i2cWriteReg(0x40, w[0], w[1]);
  for (auto &w : es8311) ok8311 += i2cWriteReg(0x18, w[0], w[1]);
  Serial.printf("[audio] ES7210 %d/%d writes ok (06=%02x 40=%02x 01=%02x), ES8311 %d/%d writes ok (0D=%02x 0E=%02x)\n",
                ok7210, (int)(sizeof es7210 / 2), i2cReadReg(0x40, 0x06) & 0xFF, i2cReadReg(0x40, 0x40) & 0xFF,
                i2cReadReg(0x40, 0x01) & 0xFF, ok8311, (int)(sizeof es8311 / 2), i2cReadReg(0x18, 0x0D) & 0xFF,
                i2cReadReg(0x18, 0x0E) & 0xFF);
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
// RTC holds UTC once set from the iPhone (BLE); local time = UTC + net.utcOffset.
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
  pmu.disableTSPinMeasure();   // no battery thermistor; Waveshare's own example does the same
  pmu.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
  pmu.clearIrqStatus();
  pmu.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ);
  // Charge current: the chip comes up at 200 mA. The EEMB LP402535 (~320 mAh) allows up to 1C, and the
  // user chose 300 mA (~0.94C) for faster charging (~75 min instead of ~2 h). The battery has no
  // thermistor, so only the AXP2101's die-temperature limit backs this off.
  const uint8_t cur = pmu.getChargerConstantCurr();
  pmu.setChargerConstantCurr(XPOWERS_AXP2101_CHG_CUR_300MA);
  Serial.printf("[pmu] charge current step %u -> %u (8 = 200 mA, 9 = 300 mA)\n", cur, pmu.getChargerConstantCurr());
  // Rails, from Waveshare's schematic (ESP32-S3-Touch-AMOLED-1.75.pdf): DCDC1 = VCC3V3 feeds everything (ESP32,
  // flash/PSRAM, display, touch, IMU, RTC, SD, ES8311 digital, speaker amp); ALDO1 = A3V3 feeds the ES7210 mic ADC
  // (all its supplies) and the ES8311 analog supply. DCDC2-4, ALDO2-4, BLDO1-2, DLDO1-2 and CPUSLDO drive nothing:
  // switch them off. ALDO1 stays on: the ES7210 runs its I2C pads from it, and an unpowered chip on the shared
  // I2C bus could clamp SDA/SCL (PMU, touch and IMU live on the same bus). The audio chips are put to sleep over
  // I2C instead (audioPowerDown). DCDC5 is left alone.
  logRails("before");
  pmu.disableDC2(); pmu.disableDC3(); pmu.disableDC4();
  pmu.disableALDO2(); pmu.disableALDO3(); pmu.disableALDO4();
  pmu.disableBLDO1(); pmu.disableBLDO2();
  pmu.disableDLDO1(); pmu.disableDLDO2();
  pmu.disableCPUSLDO();
  // DCDC1 at light load: forced PWM (0x81 bit2) or CCM (0x80 bit6) keep the converter switching at full rate,
  // which costs mA when the load is a sleeping ESP32. Let it drop to its light-load mode.
  const int r80 = axpReg(0x80), r81 = axpReg(0x81);
  pmu.settDC1WorkModeToPwm(0);
  pmu.disableCCM();
  Serial.printf("[pmu] 0x80 %02x -> %02x, 0x81 %02x -> %02x (DC1 forced PWM = 0x81 bit2, CCM = 0x80 bit6)\n",
                r80, axpReg(0x80), r81, axpReg(0x81));
  logRails("after");
}

static void logRails(const char *when) {
  Serial.printf("[pmu] rails %s, on/mV: DC1 %d/%d DC2 %d/%d DC3 %d/%d DC4 %d/%d DC5 %d/%d ALDO %d/%d %d/%d %d/%d %d/%d BLDO %d/%d %d/%d CPUS %d/%d DLDO %d/%d %d/%d\n", when,
                pmu.isEnableDC1(), pmu.getDC1Voltage(), pmu.isEnableDC2(), pmu.getDC2Voltage(), pmu.isEnableDC3(), pmu.getDC3Voltage(),
                pmu.isEnableDC4(), pmu.getDC4Voltage(), pmu.isEnableDC5(), pmu.getDC5Voltage(),
                pmu.isEnableALDO1(), pmu.getALDO1Voltage(), pmu.isEnableALDO2(), pmu.getALDO2Voltage(), pmu.isEnableALDO3(), pmu.getALDO3Voltage(),
                pmu.isEnableALDO4(), pmu.getALDO4Voltage(), pmu.isEnableBLDO1(), pmu.getBLDO1Voltage(), pmu.isEnableBLDO2(), pmu.getBLDO2Voltage(),
                pmu.isEnableCPUSLDO(), pmu.getCPUSLDOVoltage(), pmu.isEnableDLDO1(), pmu.getDLDO1Voltage(), pmu.isEnableDLDO2(), pmu.getDLDO2Voltage());
}

// ---- Displayed battery percentage ----
// hw.battPercentRaw is the voltage-table estimate (battPctFromMv, below); hw.battPercent (what the UI shows) is
// rate-limited and one-directional per mode, so load spikes and plugging/unplugging never make it jump:
//   discharging: only down, 1 % per 30 s. Up only if raw > shown + 4 for 2 min (wrong seed after a reboot).
//   charging (TRI/PRE/CC/CV): only up, 1 % per 20 s, never past raw.
//   charger done: ramp to 100 at 1 % per 10 s regardless of raw.
// Mode changes keep the shown value and restart the step timers, so plugging/unplugging never jumps.
enum PctMode : uint8_t { PM_DISCHARGE, PM_CHARGE, PM_DONE };
static void battSmooth(bool present, int raw, bool charging, bool chgDone) {
  static bool seeded = false;
  static uint8_t mode = PM_DISCHARGE;
  static uint32_t lastStep = 0, riseSince = 0;
  const uint32_t now = millis();
  if (!present || raw < 0) {
    if (!present) { seeded = false; hw.battPercent = hw.battPercentRaw = 0; }
    return;
  }
  hw.battPercentRaw = raw = min(raw, 100);
  const uint8_t m = chgDone ? PM_DONE : charging ? PM_CHARGE : PM_DISCHARGE;
  if (!seeded) {   // boot (or battery just connected): start from the gauge
    seeded = true; mode = m; hw.battPercent = raw; lastStep = now; riseSince = 0;
    return;
  }
  if (m != mode) { mode = m; lastStep = now; riseSince = 0; }
  const int before = hw.battPercent;
  int &shown = hw.battPercent;
  if (mode == PM_DISCHARGE) {
    if (raw < shown && now - lastStep >= 30000) { shown--; lastStep = now; }
    if (raw - shown >= 5) {
      if (!riseSince) riseSince = now;
      else if (now - riseSince >= 120000) { shown = raw; riseSince = 0; }
    } else riseSince = 0;
  } else if (mode == PM_CHARGE) {
    if (raw > shown && now - lastStep >= 20000) { shown++; lastStep = now; }
  } else if (shown < 100 && now - lastStep >= 10000) { shown++; lastStep = now; }
  shown = constrain(shown, 0, 100);
  if (shown != before) Serial.printf("[batt] shown %d%% raw %d%% (%s)\n", shown, raw, mode == PM_DISCHARGE ? "discharge" : mode == PM_CHARGE ? "charge" : "charge done");
}

// Percent from battery voltage, measured on this cell (EEMB LP402535, 320 mAh): Settings > Battery test on 2026-12-14,
// full charge to cutoff at a constant load (screen on, brightness 140), 8.2 h, true % = share of the run time left.
// The AXP2101 gauge read far low mid-range on that run (26 % when 51 % was left, 16 % at 39 %), so it is not used.
// Load sag is small at these currents (~40 mA x ~0.2 ohm = ~8 mV, about 1 %).
static const uint16_t BATT_MV[] = {4097, 4049, 3996, 3948, 3895, 3840, 3791, 3745, 3703, 3669, 3645,
                                   3626, 3610, 3594, 3575, 3555, 3526, 3492, 3450, 3380, 3302, 3138, 3083};
static const uint8_t BATT_PCT[] = {100, 95, 90, 85, 80, 75, 70, 65, 60, 55, 50, 45, 40, 35, 30, 25, 20, 15, 10, 5, 3, 1, 0};
static int battPctFromMv(int mv) {
  if (mv >= BATT_MV[0]) return 100;
  for (uint8_t i = 1; i < sizeof(BATT_MV) / sizeof(BATT_MV[0]); i++)
    if (mv >= BATT_MV[i])
      return BATT_PCT[i] + (BATT_PCT[i - 1] - BATT_PCT[i]) * (mv - BATT_MV[i]) / (BATT_MV[i - 1] - BATT_MV[i]);
  return 0;
}
// While charging the charger lifts the cell voltage: plugging in raised it ~180 mV at once (3736 -> 3914 mV on
// 2026-12-13), so the CC/pre-charge phases subtract that. In CV the cell is held at 4.20 V; the same offset gives
// ~93 % and the "done" ramp takes it to 100. Charging values are an estimate; discharging is the measured curve.
#define BATT_CHG_OFFSET_MV 170

static void pmuRead() {
  if (!hw.pmuOk) return;
  hw.battPresent = pmu.isBatteryConnect();
  hw.charging = pmu.isCharging();
  hw.usb = pmu.isVbusIn();
  hw.battMv = pmu.getBattVoltage();
  hw.chipTemp = (int)pmu.getTemperature();
  // STATUS2 bits 2:0: 0 tri-charge, 1 pre-charge, 2 CC, 3 CV, 4 done, 5 not charging (XPowersLib getChargerStatus()).
  // isCharging() is the battery-current direction bit, which reads "standby" once the charger terminates.
  const xpowers_chg_status_t st = pmu.getChargerStatus();
  const bool done = hw.usb && st == XPOWERS_AXP2101_CHG_DONE_STATE;
  const bool charging = hw.charging || (hw.usb && st <= XPOWERS_AXP2101_CHG_CV_STATE);
  // Load correction: the table was measured at the screen-on load (~39 mA), so every reading is moved to that load:
  // V39 = V + (I - 39 mA) * R. I comes from the state (no current ADC on the AXP2101): screen on ~39 mA (the 8.2 h
  // test), screen off ~6 mA (2026-12-13 log). R ~0.5 ohm from that log: the screen turning on dropped the cell
  // ~16-22 mV for ~33 mA more. So a screen-off reading counts ~16 mV lower than it reads.
  // Rest: after the screen turns on/off the cell voltage relaxes for tens of seconds; those readings are skipped
  // (BATT_SETTLE_MS) and the average then follows slowly. Voltage readings also jump with load spikes: the
  // average spans ~20 readings (one a second while awake).
  #define BATT_LOAD_ON_MA 39
  #define BATT_LOAD_OFF_MA 6
  #define BATT_R_MOHM 500
  #define BATT_SETTLE_MS 30000
  static float mvAvg = 0;
  static bool lastScreen = screenOn;
  static uint32_t settleUntil = 0;
  if (screenOn != lastScreen) { lastScreen = screenOn; settleUntil = millis() + BATT_SETTLE_MS; }
  const int loadMa = screenOn ? BATT_LOAD_ON_MA : BATT_LOAD_OFF_MA;
  const float mvLoaded = hw.battMv + (float)(loadMa - BATT_LOAD_ON_MA) * BATT_R_MOHM / 1000.0f;
  if (hw.battPresent && hw.battMv > 2500) {
    if (mvAvg <= 0) mvAvg = mvLoaded;   // first reading: seed even if not settled
    else if (charging || (int32_t)(millis() - settleUntil) >= 0) mvAvg += (mvLoaded - mvAvg) * 0.05f;
  }
  const int mvEff = (int)mvAvg - (charging && !done ? BATT_CHG_OFFSET_MV : 0);
  battSmooth(hw.battPresent, hw.battPresent && mvAvg > 0 ? battPctFromMv(mvEff) : 0, charging, done);
}

static bool dimmed = false;
static uint32_t screenOnCount = 0;   // for the battery log
#define DIM_AFTER_MS 8000   // like a watch: dim after a few seconds without touch, full brightness on touch

// ---------- motion: step counter + raise to wake ----------
// The QMI8658 counts steps by itself and raises INT2 (GPIO21) on any motion or every 4 steps, so with
// the screen off the CPU can sleep ~1 s at a time and only samples the accelerometer quickly (every
// 50 ms) for 1.5 s after the IMU reports movement. The INT line toggles instead of pulsing a fixed
// level (SensorLib's examples say the same), so wake-up is "level differs from before sleep".
static bool imuIntOk = false;               // INT2 seen working at boot (data-ready self-test)
static uint32_t lastMotionMs = 0;
RTC_NOINIT_ATTR static uint32_t stepsMagic, stepsDayKey, stepsBase;   // survive a software reset
static uint32_t stepsChipStart = 0;
static StepCounter stepCtr;
// Walk recorder for tuning the step counter: the last 4096 |a| samples taken for it (time, mg), dumped with 'W'.
struct WalkSample { uint32_t t; uint16_t mg; };
static WalkSample *walkRec = nullptr;
static uint16_t walkN = 0, walkHead = 0;
static void walkRecord(uint32_t t, float mag) {
  if (!walkRec) walkRec = (WalkSample *)heap_caps_calloc(4096, sizeof(WalkSample), MALLOC_CAP_SPIRAM);
  if (!walkRec) return;
  walkRec[walkHead] = {t, (uint16_t)min(65535.0f, mag * 1000)};
  walkHead = (walkHead + 1) % 4096;
  if (walkN < 4096) walkN++;
}
static void walkDump() {
  Serial.printf("[w] %u samples: ms mg (steps now %lu)\n", walkN, (unsigned long)stepCtr.total);
  for (uint16_t i = 0; walkRec && i < walkN; i++) {
    const WalkSample &w = walkRec[(walkHead + 4096 - walkN + i) % 4096];
    Serial.printf("[w] %lu %u\n", (unsigned long)w.t, w.mg);
  }
}   // the chip's own pedometer never counts on this board (QMI8658C rev 0x7C)

static uint32_t dayKey(const struct tm &t) { return (t.tm_year + 1900) * 1000 + t.tm_yday; }

static uint8_t imuAddr = 0x6B;
static uint8_t imuReg(uint8_t r) {
  Wire.beginTransmission(imuAddr);
  Wire.write(r);
  if (Wire.endTransmission(false) != 0) return 0xEE;
  Wire.requestFrom(imuAddr, (uint8_t)1);
  return Wire.available() ? Wire.read() : 0xEE;
}
static void imuWrite(uint8_t r, uint8_t v) {
  Wire.beginTransmission(imuAddr);
  Wire.write(r);
  Wire.write(v);
  Wire.endTransmission();
}

// CTRL9 command with the STATUSINT.bit7 handshake (CTRL8.bit7 = 1, set by SensorLib's begin()).
static bool imuCtrl9(uint8_t cmd) {
  imuWrite(0x0A, cmd);
  uint32_t t0 = millis();
  uint8_t s;
  while ((s = imuReg(0x2D)) == 0xEE || !(s & 0x80)) { if (millis() - t0 > 200) return false; delay(1); }
  imuWrite(0x0A, 0x00);   // ack
  t0 = millis();
  while ((s = imuReg(0x2D)) == 0xEE || (s & 0x80)) { if (millis() - t0 > 200) return false; delay(1); }
  return true;
}

// Any-motion setup, written here instead of SensorLib's configMotion(): its mgToBytes() puts the 5 fraction bits
// in bits 7:3, but the thresholds are U3.5 (bits 7:5 integer g, bits 4:0 = 1/32 g), so "50 mg" became 0x10 = 0.5 g
// per sample and no normal arm movement ever crossed it. thrRaw is the U3.5 byte (2 = 62.5 mg).
static uint8_t imuMotionThr = 2;
static bool imuConfigMotion(uint8_t thrRaw) {
  const uint8_t c7 = imuReg(0x08);
  imuWrite(0x08, c7 & ~0x03);   // accelerometer and gyro off while the motion engine is configured
  imuWrite(0x0B, thrRaw); imuWrite(0x0C, thrRaw); imuWrite(0x0D, thrRaw);   // any-motion X, Y, Z
  imuWrite(0x0E, 0xFF); imuWrite(0x0F, 0xFF); imuWrite(0x10, 0xFF);         // no-motion thresholds (not enabled)
  imuWrite(0x11, 0x07);   // any-motion on X | Y | Z (OR); no-motion axes off
  imuWrite(0x12, 0x01);   // first page
  bool ok = imuCtrl9(0x0E);
  imuWrite(0x0B, 1);                     // any-motion window: 1 sample
  imuWrite(0x0C, 1);                     // no-motion window
  imuWrite(0x0D, 1); imuWrite(0x0E, 0);  // significant-motion wait window
  imuWrite(0x0F, 1); imuWrite(0x10, 0);  // significant-motion confirm window
  imuWrite(0x12, 0x02);   // second page
  ok = imuCtrl9(0x0E) && ok;
  imuWrite(0x08, c7);
  imuMotionThr = thrRaw;
  return ok;
}

// Motion engine events (STATUS1 0x2F, cleared by reading it): 0x20 any-motion, 0x10 pedometer (as SensorLib maps them).
static uint32_t imuEvents = 0, imuAnyMotion = 0, imuPedoEvents = 0;
static uint8_t imuLastStatus1 = 0;
// Returns STATUS1 (0 if nothing). The engine raises a new event only after the last one was read, so this is
// called on every INT2 wake and on every step sample while moving: without it, a walk produced one or two events
// and the CPU went back to long naps after ~2 s (walk recording 2026-12-13: 4.5 s of samples in a 49 s walk).
static uint8_t imuReadEvents() {
  const uint8_t s1 = imuReg(0x2F);
  if (s1 == 0xEE || !s1) return 0;
  imuLastStatus1 = s1;
  imuEvents++;
  if (s1 & 0x20) imuAnyMotion++;
  if (s1 & 0x10) imuPedoEvents++;
  return s1;
}

static void imuInit() {
  for (uint8_t addr : {(uint8_t)QMI8658_L_SLAVE_ADDRESS, (uint8_t)QMI8658_H_SLAVE_ADDRESS}) {
    if (imu.begin(Wire, addr, hw.i2cSda, hw.i2cScl)) { hw.imuOk = true; imuAddr = addr; break; }
  }
  if (!hw.imuOk) return;
  Serial.printf("[imu] chip id %02x revision %02x\n", imuReg(0x00), imuReg(0x01));
  // LPF mode 3 (13.37 % of ODR, ~7.5 Hz): mode 0 (2.66 %, ~1.5 Hz) smoothed away the footfalls, leaving only the
  // arm swing, and starved the any-motion engine of slope.
  imu.configAccelerometer(SensorQMI8658::ACC_RANGE_4G, SensorQMI8658::ACC_ODR_62_5Hz, SensorQMI8658::LPF_MODE_3);
  imu.enableAccelerometer();

  // Self-test: route data-ready (62.5 Hz) to INT2 and count edges on GPIO21 for 100 ms.
  pinMode(IMU_INT2, INPUT);
  imu.enableINT(SensorQMI8658::INTERRUPT_PIN_2, true);
  imu.enableDataReadyINT(true);
  int edges = 0, prev = digitalRead(IMU_INT2);
  for (uint32_t t0 = millis(); millis() - t0 < 100;) {
    int v = digitalRead(IMU_INT2);
    if (v != prev) { edges++; prev = v; }
    delayMicroseconds(200);
  }
  imu.enableDataReadyINT(false);
  imuIntOk = edges >= 4;

  // Step counter, tuned like SensorLib's example for ~62.5 Hz (windows are in samples).
  imu.configPedometer(50, 200, 100, 200, 20, 10, 0, 4);
  // Any motion on any axis: 62.5 mg slope for 1 sample, so a raise is flagged as soon as it starts.
  const bool motionOk = imuConfigMotion(imuMotionThr);
  Serial.printf("[imu] motion config %s, threshold byte %u\n", motionOk ? "ok" : "CTRL9 timeout", imuMotionThr);
  imu.enablePedometer(SensorQMI8658::INTERRUPT_PIN_2);
  imu.enableMotionDetect(SensorQMI8658::INTERRUPT_PIN_2);
  // enableMotionDetect() also turns on no-motion and significant-motion (CTRL8 bits 2, 3). No-motion
  // with these tiny thresholds fires on every sample and floods INT2: keep only any-motion + pedometer.
  {
    uint8_t c8 = imuReg(0x09);
    if (c8 != 0xEE) imuWrite(0x09, c8 & ~0x0C);
    Serial.printf("[imu] CTRL8 %02x -> %02x\n", c8, imuReg(0x09));
  }
  Serial.printf("[imu] INT2 self-test %d edges -> %s\n", edges, imuIntOk ? "interrupt wake" : "polling fallback");

  // Steps today = what the chip counted since boot + what was counted earlier today (kept in RTC RAM).
  stepsChipStart = stepCtr.total;
  if (stepsMagic != 0x57E95u) { stepsMagic = 0x57E95u; stepsDayKey = 0; stepsBase = 0; }
}

static void imuDebug() {   // serial 'P'
  float x = 0, y = 0, z = 0;
  const bool ok = imu.getAccelerometer(x, y, z);
  const float mag = sqrtf(x * x + y * y + z * z);
  const uint8_t s1 = imuReg(0x2F);   // reading clears it
  Serial.printf("[imu] ok=%d acc %.2f %.2f %.2f |%.2f| face=%.2f steps chip=%lu sw=%lu today=%lu ctrl1=%02x ctrl2=%02x ctrl7=%02x ctrl8=%02x status0=%02x status1=%02x int2=%d motionAge=%lu events=%lu any=%lu pedo=%lu last=%02x thr=%u rev=%02x\n",
                ok, x, y, z, mag, mag > 0 ? fabsf(z) / mag : 0, (unsigned long)imu.getPedometerCounter(), (unsigned long)stepCtr.total, (unsigned long)hw.steps,
                imuReg(0x02), imuReg(0x03), imuReg(0x08), imuReg(0x09), imuReg(0x2E), s1, digitalRead(IMU_INT2), (unsigned long)(millis() - lastMotionMs),
                (unsigned long)imuEvents, (unsigned long)imuAnyMotion, (unsigned long)imuPedoEvents, imuLastStatus1, imuMotionThr, imuReg(0x01));
}

static void stepsUpdate() {
  if (!hw.imuOk) return;
  struct tm t;
  if (!clockNow(t)) return;
  const uint32_t chip = stepCtr.total;
  const uint32_t key = dayKey(t);
  if (key != stepsDayKey) {   // new day (or first valid clock): start from zero
    stepsDayKey = key; stepsBase = 0; stepsChipStart = chip;
    memset(hw.stepsHour, 0, sizeof hw.stepsHour);
  }
  const uint32_t today = stepsBase + (chip >= stepsChipStart ? chip - stepsChipStart : 0);
  static bool first = true;   // after a reset the per-hour split is unknown: don't pile it on this hour
  if (today > hw.steps && !first) hw.stepsHour[t.tm_hour] += today - hw.steps;
  first = false;
  hw.steps = today;
  // keep the running total in RTC RAM so a reset (flashing, crash) does not lose today's steps
  stepsBase = today; stepsChipStart = chip;
}

// Raise to wake: within the last 1.5 s the watch turned by more than ~30 degrees (arm hanging, resting
// on a desk, typing...) and now it is still, with the screen facing up/towards you (screen normal at
// least ~45 degrees above the horizon). Samples carry timestamps, so 100 ms or 500 ms polling both work.
struct RaiseSample { uint32_t t; float x, y, z; };
static RaiseSample raiseHist[32];
static uint8_t raiseN = 0, raiseHead = 0;
static uint32_t raiseCooldownUntil = 0;
static void raiseReset() { raiseN = 0; raiseHead = 0; raiseCooldownUntil = millis() + 1000; }

static bool raiseDetected() {
  if (!hw.imuOk) return false;
  float x, y, z;
  if (!imu.getAccelerometer(x, y, z)) return false;
  const float mag = sqrtf(x * x + y * y + z * z);
  if (mag < 0.3f) return false;
  const uint32_t now = millis();
  RaiseSample cur = {now, x / mag, y / mag, z / mag};
  raiseHist[raiseHead] = cur;
  raiseHead = (raiseHead + 1) % 32;
  if (raiseN < 32) raiseN++;
  if (raiseN < 2 || (int32_t)(now - raiseCooldownUntil) < 0) return false;
  // One sample is enough: nearly still (|a| within 0.10 g of 1 g, the arm has stopped) with the screen at
  // least ~44 degrees above the horizon (|z| >= 0.7). Stricter than before (0.15 g, 0.6) to cut false wakes.
  if (fabsf(mag - 1.0f) > 0.10f || fabsf(cur.z) < 0.7f) return false;
  float minDot = 1;
  for (uint8_t i = 0; i < raiseN; i++) {
    const RaiseSample &r = raiseHist[i];
    const uint32_t age = now - r.t;
    if (age < 60 || age > 1500) continue;
    minDot = min(minDot, r.x * cur.x + r.y * cur.y + r.z * cur.z);
  }
  if (minDot > 0.87f) return false;                                     // turned less than ~30 degrees
  Serial.printf("[raise] z=%.2f turned=%.0f deg, motion seen %lu ms ago\n", cur.z, acosf(max(-1.0f, minDot)) * 57.3f,
                (unsigned long)(now - lastMotionMs));
  return true;
}

// ---------- display ----------
void hwSetBrightness(uint8_t v) { if (screenOn) { dimmed = false; dispBrightness(calRunning ? CAL_BRIGHTNESS : v); } }
void hwKeepAwake(bool on) { keepAwake = on; hwPoke(); }
void hwPoke() { lastInteraction = millis(); }

// ---------- power management (esp_pm: DFS + automatic light sleep) ----------
// The Arduino libs are built with CONFIG_PM_ENABLE + tickless idle (platformio.ini custom_sdkconfig), and
// esp_pm_configure() lets the idle task put the CPU into light sleep whenever no PM lock is held. That is the only
// way a BLE connection survives: the controller schedules its connection events and the IDF wakes the chip for them
// (a manual esp_light_sleep_start() would lose the link timing). Locks we hold:
//   pmNoLs  (NO_LIGHT_SLEEP)   screen on, charger/USB (the USB serial would drop), flashlight/battery test
//   pmApb   (APB_FREQ_MAX)     screen on: CPU never below 80 MHz (LVGL, SPI DMA, I2C clocks)
//   pmCpu   (CPU_FREQ_MAX)     240 MHz only while a finger is down, an animation runs or the charging comet draws
// Screen off with nothing held: CPU 40 MHz, light sleep between BLE events / IMU / touch wake-ups. If the build has
// no PM (esp_pm_configure fails) the old manual path is used: setCpuFrequencyMhz + lightNap() while BLE is off.
static bool pmOn = false;
static esp_pm_lock_handle_t pmCpu = nullptr, pmApb = nullptr, pmNoLs = nullptr;
static bool pmCpuHeld = false, pmApbHeld = false, pmNoLsHeld = false;
static TaskHandle_t loopTaskH = nullptr;
static volatile uint32_t lsUsTotal = 0, lsCount = 0;   // real time spent in automatic light sleep (exit callback)
// USB serial: its PHY clock comes from the PLL, which DFS switches off at 40 MHz, and light sleep drops the port. So
// a cable (hw.usb) keeps both the awake and the apb lock. Serial 'L' lifts that for 20 s (screen off) to test sleeping
// on the bench: the port disappears meanwhile and comes back when the test ends.
static uint32_t lsTestUntil = 0;
static bool usbHeld() { return hw.usb && (int32_t)(millis() - lsTestUntil) >= 0; }

static void pmHold(esp_pm_lock_handle_t h, bool &held, bool want) {
  if (!h || held == want) return;
  if (want) esp_pm_lock_acquire(h); else esp_pm_lock_release(h);
  held = want;
}
static esp_err_t IRAM_ATTR pmSleepExit(int64_t sleepUs, void *) {
  lsUsTotal += (uint32_t)sleepUs;
  lsCount = lsCount + 1;
  return ESP_OK;
}
static void pmInit() {
  esp_pm_config_t c = {};
  c.max_freq_mhz = 240;
  c.min_freq_mhz = 40;
  c.light_sleep_enable = true;
  const esp_err_t e = esp_pm_configure(&c);
  if (e != ESP_OK) { Serial.printf("[pm] esp_pm_configure failed (%s): built without CONFIG_PM_ENABLE, manual light sleep\n", esp_err_to_name(e)); return; }
  esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "cpu", &pmCpu);
  esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "apb", &pmApb);
  esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "awake", &pmNoLs);
  pmOn = pmCpu && pmApb && pmNoLs;
  if (!pmOn) return;
  pmHold(pmCpu, pmCpuHeld, true);    // boot state: screen on, fast (loop() drops it after CPU_HOLD_MS)
  pmHold(pmApb, pmApbHeld, true);
  pmHold(pmNoLs, pmNoLsHeld, true);
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
  esp_pm_sleep_cbs_register_config_t cb = {};
  cb.exit_cb = pmSleepExit;
  esp_pm_light_sleep_register_cbs(&cb);
#endif
  Serial.println("[pm] auto light sleep on: 240/40 MHz, locks cpu/apb/awake");
}
void hwKickLoop() { if (loopTaskH) xTaskNotifyGive(loopTaskH); }

// CPU clock: 80 MHz whenever nothing moves (the SPI/I2C clocks come from the 80 MHz APB, so nothing else
// changes), 240 MHz only while a finger is down, a transition/animation runs or the charging comets draw.
// Always go through cpuFast() so the state stays consistent. With PM it takes/releases the CPU_FREQ_MAX lock
// (the PM switches the clock safely around SPI/I2C transfers); without PM it waits for the display DMA first.
static bool cpuIsFast = true;       // the Arduino core boots at 240 MHz
static uint32_t cpuBusyMs = 0;      // last time something moved
static volatile bool touchDownNow = false;   // a finger is on the panel (set by touchRead)
#define CPU_HOLD_MS 600             // hysteresis before dropping back to 80 MHz
static void cpuFast(bool fast) {
  if (fast == cpuIsFast) return;
  if (pmOn) { pmHold(pmCpu, pmCpuHeld, fast); cpuIsFast = fast; return; }
  dispWaitIdle();
  setCpuFrequencyMhz(fast ? 240 : 80);
  cpuIsFast = fast;
}

// Why the screen woke: a raise with no touch/button since then gets a short 5 s timeout (false wakes).
#define RAISE_TIMEOUT_MS 5000
static bool wokeByRaise = false;
static uint32_t raiseWokeAt = 0;   // lastInteraction as set by screenSet: any later hwPoke() differs

static void screenSet(bool on, const char *why) {
  if (on == screenOn) return;
  screenOn = on;
  if (on) screenOnCount++;
  Serial.printf("[screen] %s (%s)\n", on ? "on" : "off", why);
  lv_display_t *d = lv_display_get_default();
  dimmed = false;
  if (on) {
    touchSleepSet(false);
    cpuBusyMs = millis(); cpuFast(true);       // fast for the wake redraw; loop() drops to 80 MHz after CPU_HOLD_MS
    dispPower(true); dispBrightness(uiChargeActive() ? CHARGE_BRIGHTNESS : faceBrightness());   // light first: the panel still holds the last frame
    lv_display_enable_invalidation(d, true);
    uiTick();                                  // fresh time/battery now, not at the next 1 s tick
    lv_obj_invalidate(lv_screen_active());   // redraw whatever changed while it was dark
  } else {
    dispBrightness(0); dispPower(false);
    raiseReset();
    lv_display_enable_invalidation(d, false);   // no rendering while nobody can see it
    Serial.flush();
    cpuFast(false);
  }
  hwPoke();
  wokeByRaise = on && !strcmp(why, "raise");
  raiseWokeAt = lastInteraction;
}

// ---------- light sleep while the screen is off ----------
// Between checks the CPU sits in light sleep. Wake sources: touch INT (low), BOOT button (low), the IMU
// INT2 line changing level, BLE data (hwKickLoop) and a timer: 1 s normally (power key + alarms), 100 ms while
// the IMU says the watch is moving (to catch a raise quickly), 100 ms if the IMU interrupt is not available.
// Never while on USB (the USB serial would drop).
// pmNap() is the esp_pm path (BLE stays connected); lightNap() is the old manual esp_light_sleep_start() path, only
// used when the build has no PM and BLE is off.
static uint32_t napMsTotal = 0, napWakes = 0;
static volatile uint32_t touchIntCount = 0;
static void touchIsr();
// Night mode (23:00-07:00 by the watch clock): no raise to wake, no IMU wake-ups, 1 s naps. Turning over in
// bed otherwise keeps the CPU in short naps and can light the panel. Touch, crown and power key still wake it.
static bool nightOff = false;   // serial 'N': no night mode until the next reset (for tests at night)
static bool nightQuiet() {
  struct tm t;
  if (nightOff || !clockNow(t)) return false;
  return t.tm_hour >= 23 || t.tm_hour < 7;
}
bool hwNightQuiet() { return nightQuiet(); }
bool hwScreenOn() { return screenOn; }
// Night with the screen off: the touch controller sleeps instead of scanning the panel (it then cannot wake the
// watch; crown and power key still do). The library's sleep() leaves INT and RST as open-drain outputs: INT goes
// back to a pulled-up input and RST is driven high so it cannot float into a reset. Waking it is a reset pulse.
static void touchSleepSet(bool sleep) {
  if (!hw.touchOk || sleep == touchAsleep) return;
  touchAsleep = sleep;
  if (sleep) {
    detachInterrupt(digitalPinToInterrupt(TOUCH_INT));
    touch.sleep();
    pinMode(TOUCH_INT, INPUT_PULLUP);
    pinMode(TOUCH_RST, OUTPUT);
    digitalWrite(TOUCH_RST, HIGH);
  } else {
    touch.wakeup();
    pinMode(TOUCH_INT, INPUT);
    attachInterrupt(digitalPinToInterrupt(TOUCH_INT), touchIsr, FALLING);
  }
  Serial.printf("[touch] %s\n", sleep ? "sleep" : "wake");
}

// Idle naps: 1 s once the IMU's any-motion interrupt has been seen working (a raise starts with motion, which
// wakes the CPU at once), 300 ms until then so a raise is still caught by polling.
static uint32_t napPeriodMs() {
  if (nightQuiet()) return 1000;
  if (!imuIntOk) return 100;
  // Plain motion (raise detection): 100 ms. The step counter filters (tau 40 ms) need ~25 Hz, so 35 ms only
  // while a walk is in progress (stepCtr.active).
  if (stepCtr.active(millis())) return 35;
  if (millis() - lastMotionMs < 1500) return 100;
  return imuAnyMotion ? 1000 : 300;
}
// Level interrupts that also wake the chip from light sleep (Arduino ONLOW_WE / ONHIGH_WE). The ISR switches itself
// off (a level interrupt would fire again at once) and unblocks the loop task, which parks in ulTaskNotifyTake().
static void IRAM_ATTR wakeIsr(void *arg) {
  gpio_intr_disable((gpio_num_t)(intptr_t)arg);
  BaseType_t hp = pdFALSE;
  if (loopTaskH) vTaskNotifyGiveFromISR(loopTaskH, &hp);
  if (hp) portYIELD_FROM_ISR();
}
static void pmNap(uint32_t ms) {
  dispWaitIdle();
  const bool touchWake = hw.touchOk && !touchAsleep;
  if (touchWake) { detachInterrupt(digitalPinToInterrupt(TOUCH_INT)); attachInterruptArg(TOUCH_INT, wakeIsr, (void *)TOUCH_INT, ONLOW_WE); }
  attachInterruptArg(BTN_BOOT, wakeIsr, (void *)BTN_BOOT, ONLOW_WE);
  const int imuLevel = digitalRead(IMU_INT2);
  const bool imuWake = imuIntOk && !nightQuiet();
  if (imuWake) attachInterruptArg(IMU_INT2, wakeIsr, (void *)IMU_INT2, imuLevel ? ONLOW_WE : ONHIGH_WE);   // wake on the opposite level
  esp_sleep_enable_gpio_wakeup();
  ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ms));   // the idle task light-sleeps here (no lock is held with the screen off)
  detachInterrupt(digitalPinToInterrupt(BTN_BOOT));
  if (imuWake) {
    detachInterrupt(digitalPinToInterrupt(IMU_INT2));
    if (digitalRead(IMU_INT2) != imuLevel) { lastMotionMs = millis(); imuReadEvents(); }
  }
  if (touchWake) {
    detachInterrupt(digitalPinToInterrupt(TOUCH_INT));
    attachInterrupt(digitalPinToInterrupt(TOUCH_INT), touchIsr, FALLING);
    if (!digitalRead(TOUCH_INT)) touchIntCount = touchIntCount + 1;   // INT woke us and is still low: no falling edge will come, count it
  }
}
static void lightNap() {
  dispWaitIdle();
  Serial.flush();
  const bool touchWake = hw.touchOk && !touchAsleep;
  if (touchWake) {
    detachInterrupt(digitalPinToInterrupt(TOUCH_INT));
    gpio_wakeup_enable((gpio_num_t)TOUCH_INT, GPIO_INTR_LOW_LEVEL);
  }
  gpio_wakeup_enable((gpio_num_t)BTN_BOOT, GPIO_INTR_LOW_LEVEL);
  const int imuLevel = digitalRead(IMU_INT2);
  const bool imuWake = imuIntOk && !nightQuiet();
  if (imuWake) gpio_wakeup_enable((gpio_num_t)IMU_INT2, imuLevel ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  esp_sleep_enable_timer_wakeup(napPeriodMs() * 1000ULL);
  const int64_t t0 = esp_timer_get_time();
  esp_light_sleep_start();
  napMsTotal += (esp_timer_get_time() - t0) / 1000;
  napWakes++;
  gpio_wakeup_disable((gpio_num_t)BTN_BOOT);
  if (imuWake) {
    gpio_wakeup_disable((gpio_num_t)IMU_INT2);
    if (digitalRead(IMU_INT2) != imuLevel) { lastMotionMs = millis(); imuReadEvents(); }
  }
  if (touchWake) {
    gpio_wakeup_disable((gpio_num_t)TOUCH_INT);
    attachInterrupt(digitalPinToInterrupt(TOUCH_INT), touchIsr, FALLING);
    if (!digitalRead(TOUCH_INT)) touchIntCount = touchIntCount + 1;   // INT woke us and is still low: no falling edge will come, count it
  }
}

// Battery log: one sample a minute for the last 48 h (2880 samples, PSRAM), dumped with the serial command 'B'.
// flags: bit0 touch asleep, bit1 night mode, bit2 IMU motion seen this minute.
struct BattSample { uint16_t minute, mv; uint8_t pct, sleptPct; bool usb, screen; uint16_t wakes; uint8_t bleConns, screenOns, flags; };
#define BATT_LOG_N 2880   // 48 h at one sample a minute (~50 KB of PSRAM)
static BattSample *battLog = nullptr;   // PSRAM: internal RAM is kept for BLE and DMA
static uint16_t battLogN = 0, battLogHead = 0;
static void battLogTick() {
  static uint32_t lastMs = 0, lastNap = 0, lastWakes = 0, lastConns = 0, lastOns = 0, lastEvents = 0;
  const uint32_t now = millis();
  if (!battLog) battLog = (BattSample *)heap_caps_calloc(BATT_LOG_N, sizeof(BattSample), MALLOC_CAP_SPIRAM);
  if (!battLog || (lastMs && now - lastMs < 60000)) return;
  const uint32_t span = lastMs ? now - lastMs : 1;
  // slept%: PM build = real automatic light sleep (exit callback, includes the BLE controller's own wake-ups, so a
  // connected phone shows less than 100 %); manual path = time inside esp_light_sleep_start().
  if (pmOn) { napMsTotal = lsUsTotal / 1000; napWakes = lsCount; }
  const uint8_t flags = (touchAsleep ? 1 : 0) | (nightQuiet() ? 2 : 0) | (imuEvents != lastEvents ? 4 : 0);
  BattSample s = {(uint16_t)(now / 60000), (uint16_t)hw.battMv, (uint8_t)hw.battPercent,
                  (uint8_t)min<uint32_t>(100, (napMsTotal - lastNap) * 100 / span), hw.usb, screenOn,
                  (uint16_t)min<uint32_t>(65535, napWakes - lastWakes),
                  (uint8_t)min<uint32_t>(255, bleConnectCount() - lastConns), (uint8_t)min<uint32_t>(255, screenOnCount - lastOns), flags};
  lastConns = bleConnectCount(); lastOns = screenOnCount; lastEvents = imuEvents;
  lastMs = now; lastNap = napMsTotal; lastWakes = napWakes;
  battLog[battLogHead] = s;
  battLogHead = (battLogHead + 1) % BATT_LOG_N;
  if (battLogN < BATT_LOG_N) battLogN++;
}
static void battLogDump() {
  Serial.printf("[batt] %u samples: minute mV %% slept%% usb screen wakes bleConnects screenOns flags(1 touchOff 2 night 4 motion)\n", battLogN);
  for (uint16_t i = 0; battLog && i < battLogN; i++) {
    const BattSample &s = battLog[(battLogHead + BATT_LOG_N - battLogN + i) % BATT_LOG_N];
    Serial.printf("[batt] %u %u %u %u %u %u %u %u %u %u\n", s.minute, s.mv, s.pct, s.sleptPct, s.usb, s.screen, s.wakes, s.bleConns, s.screenOns, s.flags);
  }
}

// ---- Battery calibration test ----
// Started from Settings > Battery test (off USB only). Keeps the screen on at CAL_BRIGHTNESS and appends one record a
// minute to /cal.bin on LittleFS, so the discharge curve survives the watch dying. Ends on: Settings row tapped again,
// power key, USB plugged in, or 48 h of records. A reset/brown-out never resumes it; the file stays until the next start.
// Filesystem: the default 16 MB table has a 3.4 MB "spiffs"-type data partition nothing else uses; LittleFS mounts it
// (formatting only that partition on first use). NVS (settings, UTC offset, BLE bonds) is a separate partition and is never touched.
#define CAL_FILE "/cal.bin"
#define CAL_MAX_RECORDS 2880   // 48 h
struct __attribute__((packed)) CalRecord { uint32_t sec; uint16_t mv; uint8_t raw, shown, flags; };   // 9 bytes; flags bit0 charging, bit1 screen on
static bool calFsOk = false;
static uint32_t calStartMs = 0, calCountN = 0;
static bool calMount() {
  if (!calFsOk) calFsOk = LittleFS.begin(true, "/littlefs", 5, "spiffs");
  return calFsOk;
}
static void calAppend() {
  CalRecord r = {(uint32_t)((millis() - calStartMs) / 1000), (uint16_t)hw.battMv, (uint8_t)max(0, hw.battPercentRaw),
                 (uint8_t)max(0, hw.battPercent), (uint8_t)((hw.charging ? 1 : 0) | (screenOn ? 2 : 0))};
  File f = LittleFS.open(CAL_FILE, FILE_APPEND);
  if (f) { f.write((const uint8_t *)&r, sizeof r); f.close(); calCountN++; }
  else Serial.println("[cal] ERROR: cannot append");
}
bool calActive() { return calRunning; }
uint32_t calRecords() { return calCountN; }
void calStop(const char *why) {
  if (!calRunning) return;
  calRunning = false;
  hwKeepAwake(false);
  if (screenOn && !uiChargeActive()) { dimmed = false; dispBrightness(cfg.brightness); }
  Serial.printf("[cal] stopped (%s) after %lu records\n", why, (unsigned long)calCountN);
}
CalStart calStart() {
  if (hw.usb) return CAL_ON_USB;
  if (!hw.battPresent) return CAL_NO_BATT;
  if (!calMount()) return CAL_FS_ERROR;
  LittleFS.remove(CAL_FILE);   // a new test replaces the old records
  calCountN = 0;
  calStartMs = millis();
  calRunning = true;
  hwKeepAwake(true);
  if (!screenOn) screenSet(true, "battery test");
  dimmed = false; dispBrightness(CAL_BRIGHTNESS);
  calAppend();
  Serial.printf("[cal] started: 1 record/min to " CAL_FILE ", brightness %d\n", CAL_BRIGHTNESS);
  return CAL_OK;
}
static void calTick() {   // once a second
  if (!calRunning) return;
  if (hw.usb) { calStop("USB plugged in"); return; }
  if (calCountN >= CAL_MAX_RECORDS) { calStop("48 h of records"); return; }
  if (millis() - calStartMs >= calCountN * 60000UL) calAppend();   // anchored to the start: no drift
}
static void calDump() {
  if (!calMount()) { Serial.println("[cal] ERROR: filesystem not available"); return; }
  File f = LittleFS.open(CAL_FILE, FILE_READ);
  const uint32_t n = f ? f.size() / sizeof(CalRecord) : 0;   // a record cut short by the battery dying is ignored
  Serial.printf("[cal] records=%lu max=%d active=%d\n", (unsigned long)n, CAL_MAX_RECORDS, calRunning);
  Serial.println("[cal] sec,mv,raw,shown,flags");
  CalRecord r;
  for (uint32_t i = 0; i < n && f.read((uint8_t *)&r, sizeof r) == sizeof r; i++)
    Serial.printf("[cal] %lu,%u,%u,%u,%u\n", (unsigned long)r.sec, r.mv, r.raw, r.shown, r.flags);
  if (f) f.close();
  Serial.printf("[cal] end (%lu records)\n", (unsigned long)n);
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
static void IRAM_ATTR touchIsr() { touchIntCount = touchIntCount + 1; }

static void touchRead(lv_indev_t *, lv_indev_data_t *data) {
  int16_t x[5], y[5];
  const uint32_t t0 = micros();
  static uint32_t seenInts = 0, freshMs = 0;
  static bool wasDown = false;
  // Skip the I2C read when the INT line is known to work, it has not pulsed since the last read and the
  // finger was not down: a new report always pulses INT. While down we keep polling (stale-press logic).
  const bool skipRead = touchIntCount > 0 && touchIntCount == seenInts && !wasDown;
  bool down = hw.touchOk && !touchAsleep && !skipRead && touch.getPoint(x, y, 1) > 0;
  statTouchUs += micros() - t0;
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
  if (down && !screenOn) { screenSet(true, "touch"); swallowTouch = true; }
  if (down && !swallowTouch && uiChargeActive()) { chargeExitReq = true; swallowTouch = true; }
  touchDownNow = down;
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

// Serial 'S' (after the Bluetooth lines): power management state.
static void pmReport() {
  Serial.printf("[pm] S: PM %s, CPU %u MHz, locks held: cpu %d apb %d awake %d, screen %d usb %d, light sleeps %lu totalling %lu ms, uptime %lu ms\n",
                pmOn ? "on" : "OFF (manual light sleep path)", (unsigned)getCpuFrequencyMhz(), pmCpuHeld, pmApbHeld, pmNoLsHeld, screenOn, hw.usb,
                (unsigned long)lsCount, (unsigned long)(lsUsTotal / 1000), (unsigned long)millis());
  if (!pmOn) return;
  char *buf = nullptr;
  size_t sz = 0;
  FILE *f = open_memstream(&buf, &sz);
  if (f) {
    esp_pm_dump_locks(f);
    fclose(f);
    if (buf) Serial.write((const uint8_t *)buf, sz);
    free(buf);
  }
}

void setup() {
  // Internal RAM is scarce (the BLE controller and the display DMA buffers need most of it): any plain malloc() of
  // 512 B or more goes to PSRAM first. Code that needs internal/DMA memory asks for it explicitly with heap_caps_malloc().
  heap_caps_malloc_extmem_enable(512);
  loopTaskH = xTaskGetCurrentTaskHandle();
  Serial.begin(115200);
  delay(200);
  Serial.printf("[watch] boot " FW_VERSION " reset reason %d\n", (int)esp_reset_reason());
  pmInit();
  pinMode(BTN_BOOT, INPUT_PULLUP);
  pinMode(PA_CTRL, OUTPUT);
  digitalWrite(PA_CTRL, LOW);   // speaker amplifier off (it is unused and draws quiescent current)
  cfgLoad();

  i2cInit();
  pmuInit();
  audioPowerDown();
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
  lv_indev_set_gesture_min_distance(indev, 70);   // px; LVGL default 50 let short brushes count as swipes
  lv_indev_set_gesture_min_velocity(indev, 4);

  netBegin();
  uiBegin();
  bleBegin();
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
    if (!boot && bootPrev) { delay(8); boot = digitalRead(BTN_BOOT); }   // ignore glitches on GPIO0
    if (!boot && bootPrev) {
      Serial.println("[nav] crown button");
      if (!screenOn) screenSet(true, "button");
      else if (uiChargeActive()) chargeExitReq = true;
      else { uiCrown(); hwPoke(); }
    }
    bootPrev = boot;

    if (hw.pmuOk) {
      pmu.getIrqStatus();
      if (pmu.isPekeyShortPressIrq()) { calStop("power key"); screenSet(!screenOn, "power key"); }
      pmu.clearIrqStatus();
    }
    uiTimerCheck();
  }
  bleTick();
  // Raise to wake: sampled at the nap period (100 ms while moving), not on the 100 ms UI tick.
  // The IMU INT2 line toggles on motion/steps: any change means "moving" (also caught while awake on USB).
  static int imuLevel = -1;
  if (imuIntOk) {
    const int lv = digitalRead(IMU_INT2);
    if (lv != imuLevel) { if (imuLevel >= 0) { lastMotionMs = now; imuReadEvents(); } imuLevel = lv; }
  }
  // Steps: sample |a| while the IMU reports motion (the CPU naps 35 ms while a walk is active, so ~25 Hz), not at night.
  if (hw.imuOk && !nightQuiet() && (now - lastMotionMs < 1500 || stepCtr.active(now))) {   // keep sampling mid-walk
    static uint32_t tStep = 0;
    if (now - tStep >= 30) {
      tStep = now;
      float x, y, z;
      if (imu.getAccelerometer(x, y, z)) {
        const float mag = sqrtf(x * x + y * y + z * z);
        stepCtr.feed(now, mag);
        if (imuReadEvents() & 0x20) lastMotionMs = now;   // still moving: keep the fast window open
        walkRecord(now, mag);
      }
    }
  }
  if (!screenOn && !nightQuiet()) {
    static uint32_t tRaise = 0;
    const bool moving = !imuIntOk || now - lastMotionMs < 1500;
    if (now - tRaise >= 100 && (moving || now - tRaise >= 280)) {   // fast while moving, slow fallback otherwise
      tRaise = now;
      if (raiseDetected()) screenSet(true, "raise");
    }
  }

  if (now - tSec >= 1000) {
    tSec = now;
    pmuRead();
    stepsUpdate();
    battLogTick();
    calTick();
    statsPrint();
    if (net.rtcNeedsWrite) { rtcWriteFromSystem(); net.rtcNeedsWrite = false; }
    uiTick();
  }

  // Debug navigation over serial (used for FPS benchmarks): see uiDebugCmd()
  while (Serial.available()) {
    const int c = Serial.read();
    if (c == 'B') { battLogDump(); continue; }
    if (c == 'K') { calDump(); continue; }   // calibration records as CSV
    if (c == 'P') { imuDebug(); continue; }   // battery log, leaves the screen alone
    if (c == 'W') { walkDump(); continue; }
    if (c == 'E' || c == 'X' || c == 'Z') { bleDebug(c); continue; }   // Bluetooth test hooks
    if (c == 'L') {   // light-sleep bench test: 20 s with the screen off and the USB locks lifted
      Serial.println("[pm] sleep test: 20 s, the USB port disappears; read 'S' afterwards");
      Serial.flush();
      lsTestUntil = millis() + 20000;
      screenSet(false, "sleep test");
      continue;
    }
    if (c == 'S') { bleDebug('S'); pmReport(); continue; }   // link / ANCS / AMS / heap / power status
    if (c == 'N') { nightOff = !nightOff; Serial.printf("[night] mode %s until reset\n", nightOff ? "OFF" : "on"); continue; }
    if (c == 'M') {   // 'M<n>': any-motion threshold byte (U3.5 g), e.g. M2 = 62.5 mg
      uint32_t v = 0, t0 = millis();
      while (millis() - t0 < 300) {
        const int d = Serial.read();
        if (d < 0) continue;
        if (d < '0' || d > '9') break;
        v = v * 10 + (d - '0');
      }
      v = constrain(v, 1u, 255u);
      Serial.printf("[imu] motion threshold %lu -> %s\n", (unsigned long)v, imuConfigMotion(v) ? "ok" : "CTRL9 timeout");
      continue;
    }
    screenSet(true, "serial"); uiDebugCmd(c); hwPoke();
    traceStart = millis(); traceUntil = traceStart + 240; traceFrames = 0; traceWorst = 0;   // transitions last 220 ms
  }
  if (traceUntil && (int32_t)(millis() - traceUntil) >= 0) {
    Serial.printf("[anim] %lu frames in 240ms = %lu fps, worst frame %.1fms, snapshots %.1fms\n", (unsigned long)traceFrames,
                  (unsigned long)(traceFrames * 1000 / 240), traceWorst / 1000.0f, uiLastSnapUs / 1000.0f);
    traceUntil = 0;
  }

  // fresh millis(): lastInteraction may be newer than `now` (button/serial this iteration)
  // Charger: the dim charging screen replaces the face. Plugging in shows it; a touch or the crown brings
  // back the normal face; after the usual screen timeout it returns instead of the screen turning off.
  const bool onCharger = hw.usb && hw.battPresent;
  static bool wasOnCharger = false;
  if (onCharger && !wasOnCharger) {
    Serial.println("[charge] plugged in");
    uiChargeView(true);
    if (!screenOn) screenSet(true, "charger");
  } else if (!onCharger && wasOnCharger) {
    Serial.println("[charge] unplugged");
    if (uiChargeActive()) uiChargeView(false);
    hwPoke();
  }
  wasOnCharger = onCharger;
  if (chargeExitReq) {
    chargeExitReq = false;
    if (uiChargeActive()) uiChargeView(false);
    hwPoke();
  }
  static bool chargeLit = false;   // panel at the charging-screen brightness
  if (screenOn && uiChargeActive() != chargeLit) {
    chargeLit = uiChargeActive();
    dimmed = false;
    dispBrightness(chargeLit ? CHARGE_BRIGHTNESS : faceBrightness());
  }

  const int32_t idleMs = (int32_t)(millis() - lastInteraction);
  uint32_t timeoutMs = cfg.screenTimeoutS * 1000UL;
  if (wokeByRaise && lastInteraction == raiseWokeAt && !onCharger) timeoutMs = RAISE_TIMEOUT_MS;   // untouched raise wake
  timeoutMs = max<uint32_t>(timeoutMs, uiNotifMinTimeoutMs());   // reading a notification: at least 15 s since the last touch
  if (screenOn && !awakeLocked() && idleMs > (int32_t)timeoutMs) {
    if (!onCharger) screenSet(false, "timeout");
    else if (!uiChargeActive()) uiChargeView(true);
  }
  if (screenOn && !awakeLocked() && !uiChargeActive() && !dimmed && idleMs > DIM_AFTER_MS && cfg.screenTimeoutS * 1000UL > DIM_AFTER_MS + 2000) {
    dimmed = true;   // nobody is touching it: dimmer panel (the CPU clock is handled by cpuFast below)
    dispBrightness(max<int>(12, cfg.brightness / 3));
  } else if (screenOn && dimmed && idleMs < DIM_AFTER_MS) {
    dimmed = false;
    dispBrightness(faceBrightness());
  }

  const uint32_t lvT0 = micros();
  const bool animStep = uiTransitionStep() || uiCombStep();
  uint32_t idle = animStep ? 0 : lv_timer_handler();
  // 240 MHz only while something moves; 80 MHz after CPU_HOLD_MS of a static face.
  if (screenOn) {
    const uint32_t cn = millis();
    if (touchDownNow || animStep || lv_anim_count_running() > 0 || uiChargeActive()) { cpuBusyMs = cn; cpuFast(true); }
    else if (cn - cpuBusyMs > CPU_HOLD_MS) cpuFast(false);
  } else cpuFast(false);
  statLvUs += micros() - lvT0;
  statLoops++;
  statLoopUs += micros() - loopT0;
  const uint32_t dT0 = micros();
  touchSleepSet(!screenOn && !usbHeld() && nightQuiet());
  if (pmOn) {
    // PM locks follow the state: nothing held = the idle task may light-sleep (see pmInit)
    pmHold(pmNoLs, pmNoLsHeld, screenOn || awakeLocked() || usbHeld() || chargeExitReq);
    pmHold(pmApb, pmApbHeld, screenOn || awakeLocked() || usbHeld());
    if (!screenOn) {
      if (usbHeld() || awakeLocked()) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30));
      else pmNap(min(napPeriodMs(), bleNextWorkMs()));
    } else if (idle > 1) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(min<uint32_t>(idle, 30)));   // BLE data ends it early
  } else if (!screenOn) {
    if (!hw.usb && !awakeLocked() && !bleUp()) lightNap();   // a manual sleep would lose the BLE link timing
    else delay(30);
  }
  else if (idle > 1) delay(min<uint32_t>(idle, 30));   // LVGL's next timer bounds it (refresh period 16 ms)
  statDelayUs += micros() - dT0;
  lastLoopEnd = micros();
}

// Allow UI to wake the screen (timer alarm)
void hwWakeScreen() { screenSet(true, "app"); }
