// watchOS-style "Modular" face for Waveshare ESP32-S3-Touch-AMOLED-1.75 (466x466 round AMOLED).
// Hardware init adapted from github.com/mathcampbell/Smartwatch-V5.
#include <Arduino.h>
#include <Wire.h>
#include <lvgl.h>
#include <Arduino_GFX_Library.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>
#include "SensorPCF85063.hpp"
#include "TouchDrvCSTXXX.hpp"

// ---- Pins (from Smartwatch-V5) ----
#define LCD_CS 12
#define LCD_SCK 38
#define LCD_D0 4
#define LCD_D1 5
#define LCD_D2 6
#define LCD_D3 7
#define LCD_RST 39
#define TOUCH_INT 11
#define TOUCH_RST 40
#define W 466
#define H 466

static Arduino_DataBus *bus = new Arduino_ESP32QSPI(LCD_CS, LCD_SCK, LCD_D0, LCD_D1, LCD_D2, LCD_D3);
static Arduino_CO5300 *gfx = new Arduino_CO5300(bus, LCD_RST, 0, W, H, 6, 0, 0, 0);

static XPowersAXP2101 pmu;
static SensorPCF85063 rtc;
static TouchDrvCSTXXX touch;
static bool pmuOk = false, rtcOk = false, touchOk = false;
static int i2cSda = -1, i2cScl = -1;

// ---- I2C: the reference project is ambiguous about pins, so probe for the PMU (0x34) ----
static bool probe(int sda, int scl) {
  Wire.end();
  Wire.begin(sda, scl);
  Wire.beginTransmission(AXP2101_SLAVE_ADDRESS);
  return Wire.endTransmission() == 0;
}

static void i2cInit() {
  const int pairs[][2] = {{15, 14}, {11, 10}};
  for (auto &p : pairs) {
    if (probe(p[0], p[1])) { i2cSda = p[0]; i2cScl = p[1]; break; }
  }
  if (i2cSda < 0) { Serial.println("[I2C] PMU not found on known pins"); probe(15, 14); i2cSda = 15; i2cScl = 14; }
  Serial.printf("[I2C] SDA=%d SCL=%d. Devices:", i2cSda, i2cScl);
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) Serial.printf(" 0x%02X", a);
  }
  Serial.println();
}

// ---- RTC: seed from build time if it holds nothing sane ----
static int monthFromBuild(const char *m) {
  const char *names = "JanFebMarAprMayJunJulAugSepOctNovDec";
  return (strstr(names, m) - names) / 3 + 1;
}

static void rtcInit() {
  rtcOk = rtc.begin(Wire, i2cSda, i2cScl);
  if (!rtcOk) { Serial.println("[RTC] not found"); return; }
  RTC_DateTime dt = rtc.getDateTime();
  if (dt.getYear() < 2026 || dt.getYear() > 2100) {
    char mon[4] = {0}; int d, y, hh, mm, ss;
    sscanf(__DATE__, "%3s %d %d", mon, &d, &y);
    sscanf(__TIME__, "%d:%d:%d", &hh, &mm, &ss);
    rtc.setDateTime(y, monthFromBuild(mon), d, hh, mm, ss);
    Serial.println("[RTC] seeded from build time");
  }
}

static void pmuInit() {
  pmuOk = pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, i2cSda, i2cScl);
  if (!pmuOk) { Serial.println("[PMU] not found"); return; }
  pmu.enableBattDetection();
  pmu.enableBattVoltageMeasure();
  pmu.enableVbusVoltageMeasure();
  pmu.enableTemperatureMeasure();
}

// ---- LVGL glue ----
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

// CO5300 needs even-aligned areas
static void rounderCb(lv_event_t *e) {
  lv_area_t *a = (lv_area_t *)lv_event_get_param(e);
  a->x1 &= ~1; a->y1 &= ~1; a->x2 |= 1; a->y2 |= 1;
}

static void touchRead(lv_indev_t *, lv_indev_data_t *data) {
  int16_t x[5], y[5];
  if (touchOk && touch.getPoint(x, y, 1) > 0) {
    data->state = LV_INDEV_STATE_PRESSED;
    data->point.x = x[0];
    data->point.y = y[0];
  } else {
    data->state = LV_INDEV_STATE_RELEASED;
  }
}

static uint32_t tickCb() { return millis(); }

// ---- Modular face ----
static const uint32_t ACCENTS[] = {0xFF9F0A, 0xFF453A, 0x30D158, 0x0A84FF, 0xBF5AF2, 0xFFD60A, 0x64D2FF};
static uint8_t accentIdx = 0;
static lv_obj_t *lblDate, *lblTime, *boxTitle, *lblBatt, *barBatt, *lblBattState;
static lv_obj_t *arcSec, *arcDay, *arcTemp, *lblSec, *lblDay, *lblTemp;
static const char *DAYS[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};

static lv_color_t accent() { return lv_color_hex(ACCENTS[accentIdx]); }

static lv_obj_t *label(lv_obj_t *p, const lv_font_t *f, lv_color_t c) {
  lv_obj_t *l = lv_label_create(p);
  lv_obj_set_style_text_font(l, f, 0);
  lv_obj_set_style_text_color(l, c, 0);
  return l;
}

static lv_obj_t *ring(lv_obj_t *scr, int cx, lv_obj_t **valueLbl, const char *caption) {
  lv_obj_t *a = lv_arc_create(scr);
  lv_obj_set_size(a, 84, 84);
  lv_obj_set_pos(a, cx - 42, 318);
  lv_arc_set_bg_angles(a, 0, 360);
  lv_arc_set_rotation(a, 270);
  lv_arc_set_range(a, 0, 100);
  lv_obj_remove_style(a, NULL, LV_PART_KNOB);
  lv_obj_remove_flag(a, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_arc_width(a, 7, LV_PART_MAIN);
  lv_obj_set_style_arc_width(a, 7, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(a, lv_color_hex(0x2C2C2E), LV_PART_MAIN);
  *valueLbl = label(a, &lv_font_montserrat_20, lv_color_white());
  lv_obj_align(*valueLbl, LV_ALIGN_CENTER, 0, -4);
  lv_obj_t *cap = label(a, &lv_font_montserrat_10, lv_color_hex(0x8E8E93));
  lv_label_set_text(cap, caption);
  lv_obj_align(cap, LV_ALIGN_CENTER, 0, 16);
  return a;
}

static void applyAccent() {
  lv_obj_set_style_text_color(lblDate, accent(), 0);
  lv_obj_set_style_text_color(boxTitle, accent(), 0);
  lv_obj_set_style_bg_color(barBatt, accent(), LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(arcSec, accent(), LV_PART_INDICATOR);
}

static void onTap(lv_event_t *) {
  accentIdx = (accentIdx + 1) % (sizeof(ACCENTS) / sizeof(ACCENTS[0]));
  applyAccent();
}

static void buildFace() {
  lv_obj_t *scr = lv_screen_active();
  lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
  lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(scr, onTap, LV_EVENT_CLICKED, NULL);

  // Top row: date (accent, left) + time (white, right)
  lblDate = label(scr, &lv_font_montserrat_20, accent());
  lv_obj_set_pos(lblDate, 84, 80);
  lblTime = label(scr, &lv_font_montserrat_48, lv_color_white());
  lv_obj_align(lblTime, LV_ALIGN_TOP_RIGHT, -80, 58);

  // Large complication
  lv_obj_t *box = lv_obj_create(scr);
  lv_obj_set_size(box, 330, 170);
  lv_obj_align(box, LV_ALIGN_TOP_MID, 0, 130);
  lv_obj_set_style_bg_color(box, lv_color_hex(0x1C1C1E), 0);
  lv_obj_set_style_border_width(box, 0, 0);
  lv_obj_set_style_radius(box, 26, 0);
  lv_obj_set_style_pad_all(box, 18, 0);
  lv_obj_remove_flag(box, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

  boxTitle = label(box, &lv_font_montserrat_16, accent());
  lv_label_set_text(boxTitle, "BATTERY");
  lblBatt = label(box, &lv_font_montserrat_48, lv_color_white());
  lv_obj_align(lblBatt, LV_ALIGN_TOP_LEFT, 0, 24);
  lblBattState = label(box, &lv_font_montserrat_16, lv_color_hex(0x8E8E93));
  lv_obj_align(lblBattState, LV_ALIGN_TOP_RIGHT, 0, 4);
  barBatt = lv_bar_create(box);
  lv_obj_set_size(barBatt, 294, 12);
  lv_obj_align(barBatt, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_bg_color(barBatt, lv_color_hex(0x3A3A3C), LV_PART_MAIN);

  // Small complications
  arcSec = ring(scr, 143, &lblSec, "SEC");
  arcDay = ring(scr, 233, &lblDay, "DAY");
  lv_obj_set_style_arc_color(arcDay, lv_color_hex(0x64D2FF), LV_PART_INDICATOR);
  arcTemp = ring(scr, 323, &lblTemp, "TEMP");
  lv_obj_set_style_arc_color(arcTemp, lv_color_hex(0xFF375F), LV_PART_INDICATOR);
  lv_arc_set_range(arcTemp, 20, 70);

  applyAccent();
}

static void updateFace() {
  if (rtcOk) {
    RTC_DateTime dt = rtc.getDateTime();
    int wd = rtc.getDayOfWeek(dt.getDay(), dt.getMonth(), dt.getYear());
    lv_label_set_text_fmt(lblDate, "%s %d", DAYS[wd % 7], dt.getDay());
    lv_label_set_text_fmt(lblTime, "%d:%02d", dt.getHour(), dt.getMinute());
    lv_arc_set_value(arcSec, dt.getSecond() * 100 / 59);
    lv_label_set_text_fmt(lblSec, "%02d", dt.getSecond());
    int dayPct = (dt.getHour() * 60 + dt.getMinute()) * 100 / 1440;
    lv_arc_set_value(arcDay, dayPct);
    lv_label_set_text_fmt(lblDay, "%d%%", dayPct);
  } else {
    lv_label_set_text(lblTime, "--:--");
  }

  if (pmuOk) {
    bool hasBatt = pmu.isBatteryConnect();
    bool usb = pmu.isVbusIn();
    int pct = hasBatt ? pmu.getBatteryPercent() : 0;
    if (hasBatt) lv_label_set_text_fmt(lblBatt, "%d%%", pct);
    else lv_label_set_text(lblBatt, "USB");
    lv_bar_set_value(barBatt, hasBatt ? pct : 100, LV_ANIM_ON);
    lv_label_set_text(lblBattState, !hasBatt ? "no battery" : pmu.isCharging() ? LV_SYMBOL_CHARGE " charging" : usb ? "plugged in" : "");
    int t = (int)pmu.getTemperature();
    lv_arc_set_value(arcTemp, t);
    lv_label_set_text_fmt(lblTemp, "%d°", t);
  }
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("[watch] boot");

  i2cInit();
  pmuInit();
  rtcInit();

  touch.setPins(TOUCH_RST, TOUCH_INT);
  touchOk = touch.begin(Wire, 0x5A, i2cSda, i2cScl);
  if (touchOk) { touch.setMaxCoordinates(W, H); touch.setMirrorXY(true, true); }
  Serial.printf("[init] pmu=%d rtc=%d touch=%d\n", pmuOk, rtcOk, touchOk);

  gfx->begin(30000000);
  gfx->setBrightness(200);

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

  buildFace();
  updateFace();
}

void loop() {
  static uint32_t last = 0;
  if (millis() - last >= 1000) { last = millis(); updateFace(); }
  lv_timer_handler();
  delay(5);
}
