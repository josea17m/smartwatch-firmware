#include <esp_heap_caps.h>
// Hardware layer for Waveshare ESP32-S3-Touch-AMOLED-1.75 (466x466 round AMOLED).
// Pin map and driver setup adapted from github.com/mathcampbell/Smartwatch-V5.
#include "watch.h"
#include <Wire.h>
#include <Preferences.h>
#include <sys/time.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include "disp.h"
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
static uint32_t lastInteraction = 0;
static bool swallowTouch = false;
static volatile bool chargeExitReq = false;   // a touch on the charging screen: back to the face
#define CHARGE_BRIGHTNESS 28                  // dim, always-on charging screen
static bool clockValid = false;
static uint32_t statTouchInts = 0, statTouchStale = 0;
static uint32_t statFrames = 0, statFrameUs = 0, statTouchUs = 0, statRefrStart = 0, statLvUs = 0, statLoopUs = 0, statLoops = 0, statGapUs = 0, statDelayUs = 0, lastLoopEnd = 0;

// ---------- settings ----------
void cfgLoad() {
  Preferences p;
  p.begin("watch", true);
  cfg.brightness = p.getUChar("bri", 200);
  cfg.screenTimeoutS = p.getUShort("tmo", 15);
  cfg.h24 = p.getBool("h24", false);
  cfg.stepGoal = p.getUShort("goal", 8000);
  const uint8_t ver = p.getUChar("cfgv", 1);
  cfg.accent = p.getUChar("acc", 0);
  cfg.face = p.getUChar("face", 0);
  p.end();
  if (ver < 2) { cfg.h24 = false; cfgSave(); }   // v0.3: the user asked for 12-hour time
}

void cfgSave() {
  Preferences p;
  p.begin("watch", false);
  p.putUChar("bri", cfg.brightness);
  p.putUShort("tmo", cfg.screenTimeoutS);
  p.putBool("h24", cfg.h24);
  p.putUChar("acc", cfg.accent);
  p.putUChar("face", cfg.face);
  p.putUShort("goal", cfg.stepGoal);
  p.putUChar("cfgv", 2);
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
  // Rail map for future power work (Waveshare documents none of them): logged, never changed.
  Serial.printf("[pmu] rails mV: DC1 %d/%d DC2 %d/%d DC3 %d/%d DC4 %d/%d DC5 %d/%d ALDO %d/%d %d/%d %d/%d %d/%d BLDO %d/%d %d/%d CPUS %d/%d DLDO %d/%d %d/%d\n",
                pmu.isEnableDC1(), pmu.getDC1Voltage(), pmu.isEnableDC2(), pmu.getDC2Voltage(), pmu.isEnableDC3(), pmu.getDC3Voltage(),
                pmu.isEnableDC4(), pmu.getDC4Voltage(), pmu.isEnableDC5(), pmu.getDC5Voltage(),
                pmu.isEnableALDO1(), pmu.getALDO1Voltage(), pmu.isEnableALDO2(), pmu.getALDO2Voltage(), pmu.isEnableALDO3(), pmu.getALDO3Voltage(),
                pmu.isEnableALDO4(), pmu.getALDO4Voltage(), pmu.isEnableBLDO1(), pmu.getBLDO1Voltage(), pmu.isEnableBLDO2(), pmu.getBLDO2Voltage(),
                pmu.isEnableCPUSLDO(), pmu.getCPUSLDOVoltage(), pmu.isEnableDLDO1(), pmu.getDLDO1Voltage(), pmu.isEnableDLDO2(), pmu.getDLDO2Voltage());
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

static void imuInit() {
  for (uint8_t addr : {(uint8_t)QMI8658_L_SLAVE_ADDRESS, (uint8_t)QMI8658_H_SLAVE_ADDRESS}) {
    if (imu.begin(Wire, addr, hw.i2cSda, hw.i2cScl)) { hw.imuOk = true; imuAddr = addr; break; }
  }
  if (!hw.imuOk) return;
  imu.configAccelerometer(SensorQMI8658::ACC_RANGE_4G, SensorQMI8658::ACC_ODR_62_5Hz, SensorQMI8658::LPF_MODE_0);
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
  // Any motion on any axis: 80 mg slope for 2 samples. No-motion is not used (thresholds unused).
  imu.configMotion(SensorQMI8658::ANY_MOTION_EN_X | SensorQMI8658::ANY_MOTION_EN_Y | SensorQMI8658::ANY_MOTION_EN_Z,
                   50, 50, 50, 1, 1, 1, 1, 1, 1, 1);   // 50 mg, 1 sample: flags a raise as soon as it starts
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
  stepsChipStart = imu.getPedometerCounter();
  if (stepsMagic != 0x57E95u) { stepsMagic = 0x57E95u; stepsDayKey = 0; stepsBase = 0; }
}

static void imuDebug() {   // serial 'P'
  float x = 0, y = 0, z = 0;
  const bool ok = imu.getAccelerometer(x, y, z);
  const float mag = sqrtf(x * x + y * y + z * z);
  Serial.printf("[imu] ok=%d acc %.2f %.2f %.2f |%.2f| face=%.2f steps chip=%lu today=%lu ctrl1=%02x ctrl2=%02x ctrl7=%02x ctrl8=%02x status0=%02x int2=%d motionAge=%lu\n",
                ok, x, y, z, mag, mag > 0 ? fabsf(z) / mag : 0, (unsigned long)imu.getPedometerCounter(), (unsigned long)hw.steps,
                imuReg(0x02), imuReg(0x03), imuReg(0x08), imuReg(0x09), imuReg(0x2E), digitalRead(IMU_INT2), (unsigned long)(millis() - lastMotionMs));
}

static void stepsUpdate() {
  if (!hw.imuOk) return;
  struct tm t;
  if (!clockNow(t)) return;
  const uint32_t chip = imu.getPedometerCounter();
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

// Raise to wake: within the last 1.5 s the watch turned by more than ~35 degrees (arm hanging, resting
// on a desk, typing...) and now it is still, with the screen facing up/towards you (screen normal at
// least ~45 degrees above the horizon). Samples carry timestamps, so 50 ms or 500 ms polling both work.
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
  // One sample is enough: nearly still (the arm has stopped) with the screen at least ~37 degrees
  // above the horizon. The old version waited for a second steady sample (~50 ms more).
  if (fabsf(mag - 1.0f) > 0.15f || fabsf(cur.z) < 0.6f) return false;
  float minDot = 1;
  for (uint8_t i = 0; i < raiseN; i++) {
    const RaiseSample &r = raiseHist[i];
    const uint32_t age = now - r.t;
    if (age < 60 || age > 1500) continue;
    minDot = min(minDot, r.x * cur.x + r.y * cur.y + r.z * cur.z);
  }
  if (minDot > 0.92f) return false;                                     // turned less than ~23 degrees
  Serial.printf("[raise] z=%.2f turned=%.0f deg, motion seen %lu ms ago\n", cur.z, acosf(max(-1.0f, minDot)) * 57.3f,
                (unsigned long)(now - lastMotionMs));
  return true;
}

// ---------- display ----------
void hwSetBrightness(uint8_t v) { if (screenOn) { dimmed = false; dispBrightness(v); } }
void hwKeepAwake(bool on) { keepAwake = on; hwPoke(); }
void hwPoke() { lastInteraction = millis(); }

// Screen off: CPU 80 MHz (the SPI/I2C clocks come from the 80 MHz APB, so nothing else changes).
// Screen on: 240 MHz for smooth animation.

static void screenSet(bool on, const char *why) {
  if (on == screenOn) return;
  screenOn = on;
  if (on) screenOnCount++;
  Serial.printf("[screen] %s (%s)\n", on ? "on" : "off", why);
  lv_display_t *d = lv_display_get_default();
  dimmed = false;
  if (on) {
    setCpuFrequencyMhz(240);
    dispPower(true); dispBrightness(uiChargeActive() ? CHARGE_BRIGHTNESS : cfg.brightness);   // light first: the panel still holds the last frame
    lv_display_enable_invalidation(d, true);
    uiTick();                                  // fresh time/battery now, not at the next 1 s tick
    lv_obj_invalidate(lv_screen_active());   // redraw whatever changed while it was dark
  } else {
    dispBrightness(0); dispPower(false);
    raiseReset();
    lv_display_enable_invalidation(d, false);   // no rendering while nobody can see it
    Serial.flush();
    setCpuFrequencyMhz(80);
  }
  hwPoke();
}

// ---------- light sleep while the screen is off ----------
// Between checks the CPU sits in light sleep. Wake sources: touch INT (low), BOOT button (low), the IMU
// INT2 line changing level, and a timer: 1 s normally (power key + alarms), 50 ms while the IMU says the
// watch is moving (to catch a raise quickly), 100 ms if the IMU interrupt is not available.
// Never while on USB (the USB serial would drop) or while the net task has work.
static uint32_t napMsTotal = 0, napWakes = 0;
static void IRAM_ATTR touchIsr();
// Night mode (23:00-07:00 by the watch clock): no raise to wake, no IMU wake-ups, 1 s naps. Turning over in
// bed otherwise keeps the CPU in 35 ms naps and can light the panel. Touch, crown and power key still wake it.
static bool nightQuiet() {
  struct tm t;
  if (!clockNow(t)) return false;
  return t.tm_hour >= 23 || t.tm_hour < 7;
}
static uint32_t napPeriodMs() {
  if (nightQuiet()) return 1000;
  if (!imuIntOk) return 100;
  return millis() - lastMotionMs < 1500 ? 35 : 300;   // 35 ms while moving; 300 ms idle also bounds raise latency if an IMU interrupt is missed
}
static void lightNap() {
  dispWaitIdle();
  Serial.flush();
  if (hw.touchOk) detachInterrupt(digitalPinToInterrupt(TOUCH_INT));
  gpio_wakeup_enable((gpio_num_t)TOUCH_INT, GPIO_INTR_LOW_LEVEL);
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
  gpio_wakeup_disable((gpio_num_t)TOUCH_INT);
  gpio_wakeup_disable((gpio_num_t)BTN_BOOT);
  if (imuWake) {
    gpio_wakeup_disable((gpio_num_t)IMU_INT2);
    if (digitalRead(IMU_INT2) != imuLevel) lastMotionMs = millis();
  }
  if (hw.touchOk) attachInterrupt(digitalPinToInterrupt(TOUCH_INT), touchIsr, FALLING);
}

// Battery log: one sample a minute for the last 12 h, dumped with the serial command 'B'.
struct BattSample { uint16_t minute, mv; uint8_t pct, sleptPct; bool usb, screen; uint16_t wakes; uint8_t syncs, screenOns; };
static BattSample *battLog = nullptr;   // PSRAM: internal RAM is reserved for Wi-Fi/TLS
static uint16_t battLogN = 0, battLogHead = 0;
static void battLogTick() {
  static uint32_t lastMs = 0, lastNap = 0, lastWakes = 0, lastSyncs = 0, lastOns = 0;
  const uint32_t now = millis();
  if (!battLog) battLog = (BattSample *)heap_caps_calloc(720, sizeof(BattSample), MALLOC_CAP_SPIRAM);
  if (!battLog || (lastMs && now - lastMs < 60000)) return;
  const uint32_t span = lastMs ? now - lastMs : 1;
  BattSample s = {(uint16_t)(now / 60000), (uint16_t)hw.battMv, (uint8_t)hw.battPercent,
                  (uint8_t)min<uint32_t>(100, (napMsTotal - lastNap) * 100 / span), hw.usb, screenOn,
                  (uint16_t)min<uint32_t>(65535, napWakes - lastWakes),
                  (uint8_t)min<uint32_t>(255, netSyncAttempts() - lastSyncs), (uint8_t)min<uint32_t>(255, screenOnCount - lastOns)};
  lastSyncs = netSyncAttempts(); lastOns = screenOnCount;
  lastMs = now; lastNap = napMsTotal; lastWakes = napWakes;
  battLog[battLogHead] = s;
  battLogHead = (battLogHead + 1) % 720;
  if (battLogN < 720) battLogN++;
}
static void battLogDump() {
  Serial.printf("[batt] %u samples: minute mV %% slept%% usb screen wakes wifiTries screenOns\n", battLogN);
  for (uint16_t i = 0; battLog && i < battLogN; i++) {
    const BattSample &s = battLog[(battLogHead + 720 - battLogN + i) % 720];
    Serial.printf("[batt] %u %u %u %u %u %u %u %u %u\n", s.minute, s.mv, s.pct, s.sleptPct, s.usb, s.screen, s.wakes, s.syncs, s.screenOns);
  }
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
  if (down && !screenOn) { screenSet(true, "touch"); swallowTouch = true; }
  if (down && !swallowTouch && uiChargeActive()) { chargeExitReq = true; swallowTouch = true; }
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
  Serial.printf("[watch] boot " FW_VERSION " reset reason %d\n", (int)esp_reset_reason());
  pinMode(BTN_BOOT, INPUT_PULLUP);
  pinMode(PA_CTRL, OUTPUT);
  digitalWrite(PA_CTRL, LOW);   // speaker amplifier off (it is unused and draws quiescent current)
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
  lv_indev_set_gesture_min_distance(indev, 70);   // px; LVGL default 50 let short brushes count as swipes
  lv_indev_set_gesture_min_velocity(indev, 4);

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
      if (pmu.isPekeyShortPressIrq()) screenSet(!screenOn, "power key");
      pmu.clearIrqStatus();
    }
    uiTimerCheck();
  }
  // Raise to wake: sampled at the nap period (50 ms while moving), not on the 100 ms UI tick.
  // The IMU INT2 line toggles on motion/steps: any change means "moving" (also caught while awake on USB).
  static int imuLevel = -1;
  if (imuIntOk) {
    const int lv = digitalRead(IMU_INT2);
    if (lv != imuLevel) { if (imuLevel >= 0) lastMotionMs = now; imuLevel = lv; }
  }
  if (!screenOn && !nightQuiet()) {
    static uint32_t tRaise = 0;
    const bool moving = !imuIntOk || now - lastMotionMs < 1500;
    if (now - tRaise >= 30 && (moving || now - tRaise >= 280)) {   // fast while moving, slow fallback otherwise
      tRaise = now;
      if (raiseDetected()) screenSet(true, "raise");
    }
  }

  if (now - tSec >= 1000) {
    tSec = now;
    pmuRead();
    stepsUpdate();
    battLogTick();
    statsPrint();
    if (net.rtcNeedsWrite) { rtcWriteFromSystem(); net.rtcNeedsWrite = false; }
    uiTick();
  }

  // Debug navigation over serial (used for FPS benchmarks): see uiDebugCmd()
  while (Serial.available()) {
    const int c = Serial.read();
    if (c == 'B') { battLogDump(); continue; }
    if (c == 'P') { imuDebug(); continue; }   // battery log, leaves the screen alone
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
    dispWaitIdle();
    setCpuFrequencyMhz(240);   // the comets redraw ~45 times a second: 80 MHz gave 6 fps, 240 MHz ~45
    dispBrightness(chargeLit ? CHARGE_BRIGHTNESS : cfg.brightness);
  }

  const int32_t idleMs = (int32_t)(millis() - lastInteraction);
  if (screenOn && !keepAwake && idleMs > (int32_t)(cfg.screenTimeoutS * 1000UL)) {
    if (!onCharger) screenSet(false, "timeout");
    else if (!uiChargeActive()) uiChargeView(true);
  }
  if (screenOn && !keepAwake && !uiChargeActive() && !dimmed && idleMs > DIM_AFTER_MS && cfg.screenTimeoutS * 1000UL > DIM_AFTER_MS + 2000) {
    dimmed = true;   // nobody is touching it: dimmer panel, slower CPU (the face only changes once a second)
    dispBrightness(max<int>(12, cfg.brightness / 3));
    dispWaitIdle();
    setCpuFrequencyMhz(80);
  } else if (screenOn && dimmed && idleMs < DIM_AFTER_MS) {
    dimmed = false;
    dispWaitIdle();
    setCpuFrequencyMhz(240);
    dispBrightness(cfg.brightness);
  }

  const uint32_t lvT0 = micros();
  uint32_t idle = (uiTransitionStep() || uiCombStep()) ? 0 : lv_timer_handler();
  statLvUs += micros() - lvT0;
  statLoops++;
  statLoopUs += micros() - loopT0;
  const uint32_t dT0 = micros();
  if (!screenOn) {
    if (!hw.usb && !keepAwake && !netNeedsAwake()) lightNap();
    else delay(30);
  }
  else if (idle > 1) delay(min<uint32_t>(idle, 5));
  statDelayUs += micros() - dT0;
  lastLoopEnd = micros();
}

// Allow UI to wake the screen (timer alarm)
void hwWakeScreen() { screenSet(true, "app"); }
