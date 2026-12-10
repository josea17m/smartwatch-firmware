#include <esp_heap_caps.h>
// watchOS-style UI: Modular face, app honeycomb, Control Center, navigation.
// Navigation: face --swipe left / crown--> apps; face --swipe up--> Control Center;
// app --swipe right--> apps; crown from anywhere --> face.
#include "watch.h"
#include "apps.h"

static const uint32_t ACCENTS[] = {0xFF9F0A, 0xFF453A, 0x30D158, 0x0A84FF, 0xBF5AF2, 0xFFD60A, 0x64D2FF};
static const int N_ACCENTS = sizeof(ACCENTS) / sizeof(ACCENTS[0]);
lv_color_t accentColor() { return lv_color_hex(ACCENTS[cfg.accent % N_ACCENTS]); }

enum View { V_FACE, V_GRID, V_CC, V_APP };
static View view = V_FACE;
static lv_obj_t *scrFace, *scrGrid, *scrCC;

// ---------- helpers shared with apps ----------
lv_obj_t *uiLabel(lv_obj_t *p, const lv_font_t *f, lv_color_t c, const char *txt) {
  lv_obj_t *l = lv_label_create(p);
  lv_obj_set_style_text_font(l, f, 0);
  lv_obj_set_style_text_color(l, c, 0);
  if (txt) lv_label_set_text(l, txt);
  return l;
}

lv_obj_t *uiButton(lv_obj_t *p, const char *txt, lv_color_t bg, lv_color_t fg, int w, int h, lv_event_cb_t cb, void *ud) {
  lv_obj_t *b = lv_button_create(p);
  lv_obj_set_size(b, w, h);
  lv_obj_set_style_bg_color(b, bg, 0);
  lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_add_flag(b, LV_OBJ_FLAG_GESTURE_BUBBLE);
  lv_obj_t *l = uiLabel(b, &lv_font_montserrat_20, fg, txt);
  lv_obj_center(l);
  if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ud);
  return b;
}

static void gestureCb(lv_event_t *);

lv_obj_t *uiScreen() {
  lv_obj_t *s = lv_obj_create(NULL);
  lv_obj_set_style_bg_color(s, lv_color_black(), 0);
  lv_obj_set_style_text_color(s, lv_color_white(), 0);
  lv_obj_remove_flag(s, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(s, gestureCb, LV_EVENT_GESTURE, NULL);
  return s;
}

// ---- Transitions ----
// Moving two live screens means re-rendering both every frame, too slow in software.
// Instead: render source and target once into PSRAM snapshots (the static app grid is cached),
// then let dispSlide() compose each frame straight into the DMA buffers, bypassing LVGL.
#include "disp.h"
static lv_draw_buf_t *snapA = nullptr, *snapB = nullptr, *snapGrid = nullptr;
static bool gridSnapValid = false;
uint32_t uiLastSnapUs = 0;

static struct {
  bool active = false;
  const uint16_t *a = nullptr, *b = nullptr;
  int dx = 0, dy = 0;
  uint32_t start = 0, frames = 0;
  lv_obj_t *target = nullptr, *deleteOld = nullptr;
} tr;

static void transInit() {
  snapA = lv_draw_buf_create(466, 466, LV_COLOR_FORMAT_RGB565, 0);
  snapB = lv_draw_buf_create(466, 466, LV_COLOR_FORMAT_RGB565, 0);
  snapGrid = lv_draw_buf_create(466, 466, LV_COLOR_FORMAT_RGB565, 0);
  bool ok = snapA && snapB && snapGrid && snapA->header.stride == 466 * 2;
  Serial.printf("[ui] snapshot buffers %s\n", ok ? "ok" : "FAILED");
  if (!ok) snapA = snapB = snapGrid = nullptr;
}

// Snapshot `obj` into `buf` and convert to the panel's byte order.
static bool snap(lv_obj_t *obj, lv_draw_buf_t *buf) {
  if (lv_snapshot_take_to_draw_buf(obj, LV_COLOR_FORMAT_RGB565_SWAPPED, buf) == LV_RESULT_OK) return true;
  if (lv_snapshot_take_to_draw_buf(obj, LV_COLOR_FORMAT_RGB565, buf) != LV_RESULT_OK) return false;
  lv_draw_sw_rgb565_swap(buf->data, 466 * 466);
  return true;
}

static const uint16_t *snapOf(lv_obj_t *obj, lv_draw_buf_t *scratch, bool &ok) {
  if (obj == scrGrid) {
    if (!gridSnapValid) gridSnapValid = snap(scrGrid, snapGrid);
    ok = ok && gridSnapValid;
    return (const uint16_t *)snapGrid->data;
  }
  ok = ok && snap(obj, scratch);
  return (const uint16_t *)scratch->data;
}

static void transFinish() {
  tr.active = false;
  lv_screen_load(tr.target);
  if (tr.deleteOld) lv_obj_delete(tr.deleteOld);
  tr.target = tr.deleteOld = nullptr;
}

// Called from loop() instead of lv_timer_handler() while a transition runs.
bool uiTransitionStep() {
  if (!tr.active) return false;
  const uint32_t el = millis() - tr.start;
  const float t = el >= 260 ? 1.0f : el / 260.0f;
  const float e = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);   // ease-out cubic
  dispSlide(tr.a, tr.b, tr.dx, tr.dy, (int)(e * 466 + 0.5f));
  tr.frames++;
  if (t >= 1.0f) {
    dispWaitIdle();
    Serial.printf("[trans] %lu frames in %lums = %lu fps, snapshots %.1fms\n", (unsigned long)tr.frames,
                  (unsigned long)el, (unsigned long)(tr.frames * 1000 / (el ? el : 1)), uiLastSnapUs / 1000.0f);
    transFinish();
  }
  return true;
}

// dx/dy: direction the new screen comes from (1,0 = from the right, 0,1 = from below)
static void go(lv_obj_t *s, int dx, int dy, View v) {
  if (tr.active) transFinish();            // a transition is still running: complete it now
  lv_obj_t *old = lv_screen_active();
  if (old == s) return;
  const bool leavingApp = view == V_APP;
  view = v;

  const uint32_t t0 = micros();
  lv_obj_update_layout(s);
  bool ok = snapA != nullptr;
  if (ok) {
    tr.a = dispShadow() ? dispShadow() : snapOf(old, snapA, ok);   // "from" = what is on the panel now
    tr.b = snapOf(s, snapB, ok);
  }
  uiLastSnapUs = micros() - t0;

  tr.target = s;
  tr.deleteOld = leavingApp ? old : nullptr;
  if (!ok) { transFinish(); return; }       // no snapshots: switch instantly
  tr.dx = dx; tr.dy = dy;
  tr.start = millis();
  tr.frames = 0;
  tr.active = true;                        // target is loaded when the slide ends
}

void uiOpenApp(lv_obj_t *s) { go(s, 1, 0, V_APP); }
void uiBackToGrid() { go(scrGrid, -1, 0, V_GRID); }
void uiBackToFace() { go(scrFace, view == V_CC ? 0 : -1, view == V_CC ? -1 : 0, V_FACE); }

static void gestureCb(lv_event_t *) {
  lv_dir_t d = lv_indev_get_gesture_dir(lv_indev_active());
  switch (view) {
    case V_FACE:
      if (d == LV_DIR_TOP) go(scrCC, 0, 1, V_CC);
      else if (d == LV_DIR_LEFT) go(scrGrid, 1, 0, V_GRID);
      break;
    case V_CC:
      if (d == LV_DIR_BOTTOM) go(scrFace, 0, -1, V_FACE);
      break;
    case V_GRID:
      if (d == LV_DIR_RIGHT) go(scrFace, -1, 0, V_FACE);
      break;
    case V_APP:
      if (d == LV_DIR_RIGHT) uiBackToGrid();
      break;
  }
}

void uiCrown() {
  if (view == V_FACE) go(scrGrid, 1, 0, V_GRID);
  else uiBackToFace();
}

// ---------- Modular face ----------
static lv_obj_t *lblDate, *lblTime, *lblAmPm, *boxTitle, *lblBatt, *barBatt, *lblBattState;
static lv_obj_t *arcSec, *arcDay, *arcWx, *lblSec, *lblDay, *lblWx, *capWx;
static const char *DAYS[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};

static lv_obj_t *ring(lv_obj_t *scr, int cx, lv_obj_t **valueLbl, lv_obj_t **capLbl, const char *caption) {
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
  *valueLbl = uiLabel(a, &lv_font_montserrat_20, lv_color_white(), "");
  lv_obj_align(*valueLbl, LV_ALIGN_CENTER, 0, -4);
  lv_obj_t *cap = uiLabel(a, &lv_font_montserrat_10, lv_color_hex(0x8E8E93), caption);
  lv_obj_align(cap, LV_ALIGN_CENTER, 0, 16);
  if (capLbl) *capLbl = cap;
  return a;
}

static void applyAnalogAccent();
static void applyAccent() {
  applyAnalogAccent();
  lv_obj_set_style_text_color(lblDate, accentColor(), 0);
  lv_obj_set_style_text_color(boxTitle, accentColor(), 0);
  lv_obj_set_style_bg_color(barBatt, accentColor(), LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(arcSec, accentColor(), LV_PART_INDICATOR);
}

static void faceTap(lv_event_t *) {
  cfg.accent = (cfg.accent + 1) % N_ACCENTS;
  applyAccent();
  cfgSave();
}

static void buildFace() {
  scrFace = uiScreen();
  lv_obj_add_event_cb(scrFace, faceTap, LV_EVENT_SHORT_CLICKED, NULL);   // long press switches face

  lblDate = uiLabel(scrFace, &lv_font_montserrat_20, accentColor(), "");
  lv_obj_set_pos(lblDate, 84, 80);
  lblTime = uiLabel(scrFace, &lv_font_montserrat_48, lv_color_white(), "");
  lv_obj_align(lblTime, LV_ALIGN_TOP_RIGHT, -80, 58);
  lblAmPm = uiLabel(scrFace, &lv_font_montserrat_12, lv_color_hex(0x8E8E93), "");
  lv_obj_align(lblAmPm, LV_ALIGN_TOP_RIGHT, -80, 112);

  lv_obj_t *box = lv_obj_create(scrFace);
  lv_obj_set_size(box, 330, 170);
  lv_obj_align(box, LV_ALIGN_TOP_MID, 0, 130);
  lv_obj_set_style_bg_color(box, lv_color_hex(0x1C1C1E), 0);
  lv_obj_set_style_border_width(box, 0, 0);
  lv_obj_set_style_radius(box, 26, 0);
  lv_obj_set_style_pad_all(box, 18, 0);
  lv_obj_remove_flag(box, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

  boxTitle = uiLabel(box, &lv_font_montserrat_16, accentColor(), "BATTERY");
  lblBatt = uiLabel(box, &lv_font_montserrat_48, lv_color_white(), "");
  lv_obj_align(lblBatt, LV_ALIGN_TOP_LEFT, 0, 24);
  lblBattState = uiLabel(box, &lv_font_montserrat_16, lv_color_hex(0x8E8E93), "");
  lv_obj_align(lblBattState, LV_ALIGN_TOP_RIGHT, 0, 4);
  barBatt = lv_bar_create(box);
  lv_obj_set_size(barBatt, 294, 12);
  lv_obj_align(barBatt, LV_ALIGN_BOTTOM_MID, 0, 0);
  lv_obj_set_style_bg_color(barBatt, lv_color_hex(0x3A3A3C), LV_PART_MAIN);

  arcSec = ring(scrFace, 143, &lblSec, nullptr, "SEC");
  arcDay = ring(scrFace, 233, &lblDay, nullptr, "DAY");
  lv_obj_set_style_arc_color(arcDay, lv_color_hex(0x64D2FF), LV_PART_INDICATOR);
  arcWx = ring(scrFace, 323, &lblWx, &capWx, "TEMP");
  lv_obj_set_style_arc_color(arcWx, lv_color_hex(0xFF375F), LV_PART_INDICATOR);
  lv_arc_set_range(arcWx, -10, 40);

  applyAccent();
}


// ---------- Analog face ("Analógica pura"): only indices, slim hands, orange seconds ----------
static lv_obj_t *anaRoot, *anaHour, *anaMin, *anaSec, *anaDate, *anaDot;
static lv_point_precise_t ptHour[2], ptMin[2], ptSec[2];
static lv_point_precise_t ptTicks[12][2];

static void polar(lv_point_precise_t &p, float deg, float r) {
  float a = deg * 3.14159265f / 180.0f;
  p.x = 233 + sinf(a) * r;
  p.y = 233 - cosf(a) * r;
}

static lv_obj_t *anaLine(lv_point_precise_t *pts, int w, lv_color_t c) {
  lv_obj_t *l = lv_line_create(anaRoot);
  lv_line_set_points(l, pts, 2);
  lv_obj_set_style_line_width(l, w, 0);
  lv_obj_set_style_line_color(l, c, 0);
  lv_obj_set_style_line_rounded(l, true, 0);
  lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
  return l;
}

static void buildAnalog() {
  anaRoot = lv_obj_create(scrFace);
  lv_obj_remove_style_all(anaRoot);
  lv_obj_set_size(anaRoot, 466, 466);
  lv_obj_remove_flag(anaRoot, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  lv_obj_add_flag(anaRoot, LV_OBJ_FLAG_GESTURE_BUBBLE);
  for (int i = 0; i < 12; i++) {
    bool major = i % 3 == 0;
    polar(ptTicks[i][0], i * 30, 214);
    polar(ptTicks[i][1], i * 30, major ? 182 : 198);
    anaLine(ptTicks[i], major ? 7 : 3, major ? lv_color_white() : lv_color_hex(0x6E6E73));
  }
  anaDate = uiLabel(anaRoot, &lv_font_montserrat_28, accentColor(), "");
  lv_obj_align(anaDate, LV_ALIGN_CENTER, 105, 0);
  anaHour = anaLine(ptHour, 12, lv_color_white());
  anaMin = anaLine(ptMin, 8, lv_color_white());
  anaSec = anaLine(ptSec, 3, accentColor());
  anaDot = lv_obj_create(anaRoot);
  lv_obj_remove_style_all(anaDot);
  lv_obj_set_size(anaDot, 16, 16);
  lv_obj_center(anaDot);
  lv_obj_set_style_radius(anaDot, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_opa(anaDot, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(anaDot, accentColor(), 0);
}

static void updateAnalog(const struct tm &t) {
  const float sec = t.tm_sec, min = t.tm_min + sec / 60.0f, hr = (t.tm_hour % 12) + min / 60.0f;
  polar(ptHour[0], hr * 30, 0);   polar(ptHour[1], hr * 30, 118);
  polar(ptMin[0], min * 6, 0);    polar(ptMin[1], min * 6, 178);
  polar(ptSec[0], sec * 6 + 180, 34); polar(ptSec[1], sec * 6, 196);
  lv_line_set_points(anaHour, ptHour, 2);
  lv_line_set_points(anaMin, ptMin, 2);
  lv_line_set_points(anaSec, ptSec, 2);
  lv_label_set_text_fmt(anaDate, "%d", t.tm_mday);
}

static void applyFaceStyle() {
  const bool analog = cfg.face == 0;
  for (uint32_t i = 0; i < lv_obj_get_child_count(scrFace); i++) {
    lv_obj_t *c = lv_obj_get_child(scrFace, i);
    if ((c == anaRoot) == analog) lv_obj_remove_flag(c, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
  }
}

static void faceLongPress(lv_event_t *) {
  cfg.face = cfg.face ? 0 : 1;
  applyFaceStyle();
  cfgSave();
  extern void updateFaceFwd(); updateFaceFwd();
}

void updateFaceFwd();
static void updateFace() {
  struct tm t;
  if (cfg.face == 0) {
    clockNow(t);
    updateAnalog(t);
    return;
  }
  if (clockNow(t)) {
    lv_label_set_text_fmt(lblDate, "%s %d", DAYS[t.tm_wday], t.tm_mday);
    int h = t.tm_hour;
    if (!cfg.h24) { h = h % 12; if (h == 0) h = 12; }
    lv_label_set_text_fmt(lblTime, "%d:%02d", h, t.tm_min);
    lv_label_set_text(lblAmPm, cfg.h24 ? "" : (t.tm_hour < 12 ? "AM" : "PM"));
    lv_arc_set_value(arcSec, t.tm_sec * 100 / 59);
    lv_label_set_text_fmt(lblSec, "%02d", t.tm_sec);
    int dayPct = (t.tm_hour * 60 + t.tm_min) * 100 / 1440;
    lv_arc_set_value(arcDay, dayPct);
    lv_label_set_text_fmt(lblDay, "%d%%", dayPct);
  } else {
    lv_label_set_text(lblTime, "--:--");
  }

  if (hw.battPresent) lv_label_set_text_fmt(lblBatt, "%d%%", hw.battPercent);
  else lv_label_set_text(lblBatt, "USB");
  lv_bar_set_value(barBatt, hw.battPresent ? hw.battPercent : 100, LV_ANIM_ON);
  lv_label_set_text(lblBattState, !hw.battPresent ? "no battery" : hw.charging ? LV_SYMBOL_CHARGE " charging" : hw.usb ? "plugged in" : "");

  if (net.weatherOk) {
    int t10 = (int)lroundf(net.temp);
    lv_arc_set_range(arcWx, -10, 40);
    lv_arc_set_value(arcWx, t10);
    lv_label_set_text_fmt(lblWx, "%d°", t10);
    lv_label_set_text(capWx, "WEATHER");
  } else {
    lv_arc_set_range(arcWx, 20, 70);
    lv_arc_set_value(arcWx, hw.chipTemp);
    lv_label_set_text_fmt(lblWx, "%d°", hw.chipTemp);
    lv_label_set_text(capWx, "CHIP");
  }
}

// ---------- App honeycomb ----------
struct AppDef { const char *name; const char *icon; uint32_t color; lv_obj_t *(*build)(); };
static const AppDef APPS[] = {
    {"Stopwatch", LV_SYMBOL_PLAY, 0xFF9F0A, appStopwatch},
    {"Timer", LV_SYMBOL_BELL, 0xFF9F0A, appTimer},
    {"Calculator", "+-", 0x636366, appCalculator},
    {"Weather", LV_SYMBOL_IMAGE, 0x0A84FF, appWeather},
    {"Flashlight", LV_SYMBOL_EYE_OPEN, 0xF2F2F7, appFlashlight},
    {"Wi-Fi", LV_SYMBOL_WIFI, 0x30D158, appWifi},
    {"Settings", LV_SYMBOL_SETTINGS, 0x8E8E93, appSettings},
    {"Motion", LV_SYMBOL_SHUFFLE, 0xFA114F, appMotion},
};

static void appTap(lv_event_t *e) {
  const AppDef *a = (const AppDef *)lv_event_get_user_data(e);
  if (!a->build) { uiBackToFace(); return; }
  uiOpenApp(a->build());
}

// Honeycomb (watchOS style): icons shrink towards the round edge; drag up/down to move the comb.
// Each icon is pre-rendered at several sizes into opaque RGB565 sprites (black corners on a black
// screen), so scrolling only copies pixels instead of re-drawing anti-aliased circles and glyphs.
static const int N_APPS = sizeof(APPS) / sizeof(APPS[0]);
static const int SIZES[] = {88, 84, 80, 76, 72, 68, 64, 60, 56, 52, 48, 44, 40, 36, 32, 28, 24, 20};   // 4 px steps = smooth shrink
static const int N_SIZES = sizeof(SIZES) / sizeof(SIZES[0]);
static lv_draw_buf_t *sprites[sizeof(APPS) / sizeof(APPS[0])][sizeof(SIZES) / sizeof(SIZES[0])];
static lv_obj_t *gridIcons[sizeof(APPS) / sizeof(APPS[0])];
static int8_t gridBucket[sizeof(APPS) / sizeof(APPS[0])];

static void renderSprites() {
  lv_obj_t *tmp = lv_obj_create(NULL);
  lv_obj_set_style_bg_color(tmp, lv_color_black(), 0);
  for (int i = 0; i < N_APPS; i++) {
    for (int k = 0; k < N_SIZES; k++) {
      const int sz = SIZES[k];
      lv_obj_t *box = lv_obj_create(tmp);   // black square holding the round icon
      lv_obj_remove_style_all(box);
      lv_obj_set_size(box, sz, sz);
      lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
      lv_obj_set_style_bg_color(box, lv_color_black(), 0);
      lv_color_t fg = APPS[i].color == 0xF2F2F7 ? lv_color_black() : lv_color_white();
      lv_obj_t *b = uiButton(box, APPS[i].icon, lv_color_hex(APPS[i].color), fg, sz, sz, nullptr, nullptr);
      lv_obj_set_style_text_font(lv_obj_get_child(b, 0),
                                 sz >= 72 ? &lv_font_montserrat_28 : sz >= 54 ? &lv_font_montserrat_20 : sz >= 34 ? &lv_font_montserrat_14 : &lv_font_montserrat_12, 0);
      lv_obj_center(b);
      lv_obj_update_layout(box);
      // Render with LVGL's own buffer, then move it to PSRAM: 216 small buffers would otherwise eat
      // the internal RAM Wi-Fi needs (that crashed the watch in a boot loop).
      // Snapshots can't render RGB565_SWAPPED directly: take RGB565 and swap to panel byte order.
      lv_draw_buf_t *tmpBuf = lv_snapshot_create_draw_buf(box, LV_COLOR_FORMAT_RGB565);
      if (tmpBuf && lv_snapshot_take_to_draw_buf(box, LV_COLOR_FORMAT_RGB565, tmpBuf) != LV_RESULT_OK) {
        lv_draw_buf_destroy(tmpBuf);
        tmpBuf = nullptr;
      }
      if (tmpBuf) lv_draw_sw_rgb565_swap(tmpBuf->data, tmpBuf->header.h * tmpBuf->header.stride / 2);
      if (tmpBuf) {
        const lv_image_header_t &h = tmpBuf->header;
        lv_draw_buf_t *db = (lv_draw_buf_t *)heap_caps_calloc(1, sizeof(lv_draw_buf_t), MALLOC_CAP_SPIRAM);
        void *px = heap_caps_malloc(tmpBuf->data_size, MALLOC_CAP_SPIRAM);
        if (db && px) {
          memcpy(px, tmpBuf->data, tmpBuf->data_size);
          lv_draw_buf_init(db, h.w, h.h, LV_COLOR_FORMAT_RGB565_SWAPPED, h.stride, px, tmpBuf->data_size);
          sprites[i][k] = db;
        } else {
          heap_caps_free(px); heap_caps_free(db);
        }
        lv_draw_buf_destroy(tmpBuf);
      }
      if (!sprites[i][k]) Serial.printf("[ui] sprite %d/%d failed (snap=%d) int=%u psram=%u\n", i, sz, tmpBuf != nullptr,
                                        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
      lv_obj_delete(box);
    }
  }
  lv_obj_delete(tmp);
  Serial.printf("[ui] sprites done, internal free %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

// Comb state. off = how far the comb is scrolled (0 = centred). While dragging or coasting the frame
// is composed directly into DMA from the sprites (~80 fps); LVGL objects are moved only once it stops.
static const int COMB_RANGE = 150, STEP_X = 104, STEP_Y = 92;
static int16_t combX[sizeof(APPS) / sizeof(APPS[0])], combY[sizeof(APPS) / sizeof(APPS[0])];
static float combOff = 0, combVel = 0;   // px, px/ms
static bool combDrag = false, combMoved = false, combCoast = false, combDirty = false;
static uint32_t combT = 0;
static int32_t combPressY = 0;

// Size so the icon always stays inside the round glass: shrinks as it nears the rim, gone at the edge.
static int bucketFor(int cx, int cy) {
  const float dx = cx - 233.0f, dy = cy - 233.0f;
  const float d = sqrtf(dx * dx + dy * dy);
  const float want = 1.6f * (228.0f - d) - 10.0f;
  if (want < SIZES[N_SIZES - 1]) return -1;
  for (int j = 0; j < N_SIZES; j++) if (SIZES[j] <= want) return j;
  return N_SIZES - 1;
}

static uint32_t combFrames = 0, combStartMs = 0;
static void combRender() {
  combFrames++;
  DispSprite sp[sizeof(APPS) / sizeof(APPS[0])];
  int n = 0;
  const int off = (int)lroundf(combOff);
  for (int i = 0; i < N_APPS; i++) {
    const int cx = combX[i], cy = combY[i] - off;
    if (cy < -60 || cy > 526) continue;
    const int bk = bucketFor(cx, cy);
    if (bk < 0) continue;
    lv_draw_buf_t *b = sprites[i][bk];
    if (!b) continue;
    const int sz = b->header.w;
    sp[n++] = {(int16_t)(cx - sz / 2), (int16_t)(cy - sz / 2), (int16_t)sz, (int16_t)b->header.h,
               (uint16_t)(b->header.stride / 2), (const uint16_t *)b->data};
  }
  dispSprites(sp, n);
  combDirty = false;
}

static void combSyncLvgl() {   // move the real (tappable) objects to where the comb stopped
  const int off = (int)lroundf(combOff);
  for (int i = 0; i < N_APPS; i++) {
    const int cy = combY[i] - off;
    lv_obj_set_pos(gridIcons[i], combX[i] - 48, cy - 48);
    const int bk = bucketFor(combX[i], cy);
    if (bk < 0) lv_obj_add_flag(gridIcons[i], LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(gridIcons[i], LV_OBJ_FLAG_HIDDEN);
    if (bk >= 0 && bk != gridBucket[i] && sprites[i][bk]) { gridBucket[i] = bk; lv_image_set_src(gridIcons[i], sprites[i][bk]); }
  }
  dispWaitIdle();
  lv_obj_invalidate(scrGrid);   // one LVGL frame so the shadow framebuffer matches the panel again
  gridSnapValid = false;
}

static void combPress(lv_event_t *e) {
  const lv_event_code_t c = lv_event_get_code(e);
  lv_point_t p;
  lv_indev_get_point(lv_indev_active(), &p);
  if (c == LV_EVENT_PRESSED) {
    combCoast = false; combMoved = false; combDrag = true; combVel = 0;
    combPressY = p.y; combT = millis();
  } else if (c == LV_EVENT_PRESSING && combDrag) {
    lv_point_t v;
    lv_indev_get_vect(lv_indev_active(), &v);
    if (!combMoved && abs(p.y - combPressY) > 10) combMoved = true;
    if (!combMoved || v.y == 0) return;
    float dy = -v.y;
    if (combOff < -COMB_RANGE || combOff > COMB_RANGE) dy *= 0.4f;   // rubber band past the ends
    combOff += dy;
    const uint32_t now = millis(), dt = max<uint32_t>(1, now - combT);
    combVel = 0.6f * combVel + 0.4f * (dy / dt);
    combT = now;
    combDirty = true;
  } else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) {
    combDrag = false;
    if (combMoved) { combCoast = true; combT = millis(); }
  }
}

bool uiCombStep() {   // called from the main loop; true while the comb owns the panel
  if (view != V_GRID) return false;
  if (combDrag) {
    if (combDirty) combRender();
    return false;   // keep LVGL running so it keeps delivering touch moves
  }
  if (!combCoast) return false;
  const uint32_t now = millis();
  const float dt = (float)max<uint32_t>(1, now - combT);
  combT = now;
  combOff += combVel * dt;
  combVel *= powf(0.995f, dt);   // friction
  const float lim = combOff < -COMB_RANGE ? -COMB_RANGE : combOff > COMB_RANGE ? COMB_RANGE : combOff;
  if (lim != combOff) {          // spring back inside the range
    combVel *= powf(0.9f, dt);
    combOff += (lim - combOff) * min(1.0f, dt * 0.015f);
  }
  combRender();
  if (fabsf(combVel) < 0.02f && fabsf(lim - combOff) < 0.5f) {
    combOff = lim;
    combCoast = false;
    Serial.printf("[comb] %lu frames in %lums = %lu fps\n", (unsigned long)combFrames, (unsigned long)(now - combStartMs), (unsigned long)(combFrames * 1000 / max<uint32_t>(1, now - combStartMs)));
    combRender();
    combSyncLvgl();
  }
  return true;
}

static void appTapComb(lv_event_t *e) {
  if (combMoved) return;   // the touch was a drag, not a tap
  appTap(e);
}

static void buildGrid() {
  renderSprites();
  scrGrid = uiScreen();
  lv_obj_remove_flag(scrGrid, LV_OBJ_FLAG_SCROLLABLE);
  const int rows[] = {3, 2, 3};
  int i = 0;
  for (int r = 0; r < 3; r++) {
    for (int c = 0; c < rows[r] && i < N_APPS; c++, i++) {
      combX[i] = 233 + (int)((c - (rows[r] - 1) / 2.0f) * STEP_X);
      combY[i] = 233 + (r - 1) * STEP_Y;
      lv_obj_t *img = lv_image_create(scrGrid);   // 96x96 slot, sprite centred inside
      lv_obj_set_size(img, 96, 96);
      lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CENTER);
      lv_obj_add_flag(img, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_EVENT_BUBBLE));
      lv_obj_add_event_cb(img, appTapComb, LV_EVENT_CLICKED, (void *)&APPS[i]);
      gridIcons[i] = img;
      gridBucket[i] = -1;
    }
  }
  lv_obj_add_event_cb(scrGrid, combPress, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(scrGrid, combPress, LV_EVENT_PRESSING, nullptr);
  lv_obj_add_event_cb(scrGrid, combPress, LV_EVENT_RELEASED, nullptr);
  lv_obj_add_event_cb(scrGrid, combPress, LV_EVENT_PRESS_LOST, nullptr);
  combSyncLvgl();
}

// ---------- Control Center ----------
static lv_obj_t *ccBatt, *ccStatus, *ccSlider;

static void ccBrightness(lv_event_t *e) {
  cfg.brightness = lv_slider_get_value((lv_obj_t *)lv_event_get_target(e));
  hwSetBrightness(cfg.brightness);
  if (lv_event_get_code(e) == LV_EVENT_RELEASED) cfgSave();
}

static void ccFlash(lv_event_t *) { uiOpenApp(appFlashlight()); }
static void ccWifi(lv_event_t *) { uiOpenApp(appWifi()); }
static void ccSync(lv_event_t *) { netRequestSync(); }

static void buildCC() {
  scrCC = uiScreen();
  lv_obj_set_style_bg_color(scrCC, lv_color_hex(0x0B0B0C), 0);
  ccBatt = uiLabel(scrCC, &lv_font_montserrat_28, lv_color_white(), "");
  lv_obj_align(ccBatt, LV_ALIGN_TOP_MID, 0, 70);
  ccStatus = uiLabel(scrCC, &lv_font_montserrat_14, lv_color_hex(0x8E8E93), "");
  lv_obj_align(ccStatus, LV_ALIGN_TOP_MID, 0, 108);

  lv_obj_t *b1 = uiButton(scrCC, LV_SYMBOL_EYE_OPEN, lv_color_hex(0x2C2C2E), lv_color_white(), 80, 80, ccFlash, nullptr);
  lv_obj_align(b1, LV_ALIGN_CENTER, -100, -20);
  lv_obj_t *b2 = uiButton(scrCC, LV_SYMBOL_WIFI, lv_color_hex(0x2C2C2E), lv_color_white(), 80, 80, ccWifi, nullptr);
  lv_obj_align(b2, LV_ALIGN_CENTER, 0, -20);
  lv_obj_t *b3 = uiButton(scrCC, LV_SYMBOL_REFRESH, lv_color_hex(0x2C2C2E), lv_color_white(), 80, 80, ccSync, nullptr);
  lv_obj_align(b3, LV_ALIGN_CENTER, 100, -20);

  lv_obj_t *sun = uiLabel(scrCC, &lv_font_montserrat_16, lv_color_hex(0x8E8E93), "Brightness");
  lv_obj_align(sun, LV_ALIGN_CENTER, 0, 60);
  ccSlider = lv_slider_create(scrCC);
  lv_obj_set_size(ccSlider, 280, 28);
  lv_obj_align(ccSlider, LV_ALIGN_CENTER, 0, 100);
  lv_slider_set_range(ccSlider, 10, 255);
  lv_slider_set_value(ccSlider, cfg.brightness, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(ccSlider, lv_color_hex(0x2C2C2E), LV_PART_MAIN);
  lv_obj_set_style_bg_color(ccSlider, lv_color_white(), LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(ccSlider, LV_OPA_TRANSP, LV_PART_KNOB);
  lv_obj_add_event_cb(ccSlider, ccBrightness, LV_EVENT_VALUE_CHANGED, nullptr);
  lv_obj_add_event_cb(ccSlider, ccBrightness, LV_EVENT_RELEASED, nullptr);

  lv_obj_t *hint = uiLabel(scrCC, &lv_font_montserrat_12, lv_color_hex(0x48484A), LV_SYMBOL_DOWN " swipe down to close");
  lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -60);
}

static void updateCC() {
  if (hw.battPresent) lv_label_set_text_fmt(ccBatt, "%s %d%%", hw.charging ? LV_SYMBOL_CHARGE : LV_SYMBOL_BATTERY_FULL, hw.battPercent);
  else lv_label_set_text(ccBatt, LV_SYMBOL_USB " USB power");
  lv_label_set_text(ccStatus, net.status);
}

// ---------- entry points ----------
void uiBegin() {
  transInit();
  buildFace();
  buildAnalog();
  lv_obj_add_event_cb(scrFace, faceLongPress, LV_EVENT_LONG_PRESSED, NULL);
  applyFaceStyle();
  buildGrid();
  buildCC();
  lv_screen_load(scrFace);
  updateFace();
}

// Serial debug navigation: f=face g=apps u=control center m/c/s/w/t/p = apps
void uiDebugCmd(char c) {
  switch (c) {
    case 'f': uiBackToFace(); break;
    case 'g': go(scrGrid, view == V_APP ? -1 : 1, 0, V_GRID); break;
    case 'u': go(scrCC, 0, 1, V_CC); break;
    case 'm': uiOpenApp(appMotion()); break;
    case 'c': uiOpenApp(appCalculator()); break;
    case 's': uiOpenApp(appSettings()); break;
    case 'y': netRequestSync(); break;   // force a Wi-Fi sync
    case 'w': uiOpenApp(appWeather()); break;
    case 'k': uiOpenApp(appCalculator()); break;
    case 'l': uiOpenApp(appFlashlight()); break;
    case 'i': uiOpenApp(appWifi()); break;
    case 'D': {   // screenshot: raw panel-order RGB565 of the shadow framebuffer
      const uint16_t *fb = dispShadow();
      if (!fb) break;
      dispWaitIdle();
      Serial.printf("[shot] %d %d\n", 466, 466);
      Serial.flush();
      Serial.write((const uint8_t *)fb, 466 * 466 * 2);
      Serial.flush();
      break;
    }
    case 't': uiOpenApp(appTimer()); break;
    case 'p': uiOpenApp(appStopwatch()); break;
    case 'v': combFrames = 0; combStartMs = millis(); combVel = 1.2f; combCoast = true; combT = millis(); break;   // scroll benchmark (fling)
    case 'V': combFrames = 0; combStartMs = millis(); combVel = -1.2f; combCoast = true; combT = millis(); break;
    case 'r': lv_obj_invalidate(lv_screen_active()); break;   // full redraw benchmark
    case 'b': { lv_obj_t *b = uiScreen(); lv_screen_load(b); view = V_APP; break; }   // blank screen
  }
}

void uiTick() {
  if (view == V_FACE) updateFace();
  else if (view == V_CC) updateCC();
  appsTick();
}

void updateFaceFwd() { updateFace(); }

static void applyAnalogAccent() {
  if (!anaRoot) return;
  lv_obj_set_style_line_color(anaSec, accentColor(), 0);
  lv_obj_set_style_bg_color(anaDot, accentColor(), 0);
  lv_obj_set_style_text_color(anaDate, accentColor(), 0);
}
