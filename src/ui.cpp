#include <esp_heap_caps.h>
// watchOS-style UI: Modular face, app honeycomb, Control Center, navigation.
// Navigation: face --swipe left / crown--> apps; face --swipe up--> Control Center;
// app --swipe right--> apps; crown from anywhere --> face.
#include "watch.h"
#include "apps.h"
#include "ble.h"
LV_FONT_DECLARE(inter_light_48);

static const uint32_t ACCENTS[] = {0xFF9F0A, 0xFF453A, 0x30D158, 0x0A84FF, 0xBF5AF2, 0xFFD60A, 0x64D2FF};
static const int N_ACCENTS = sizeof(ACCENTS) / sizeof(ACCENTS[0]);
lv_color_t accentColor() { return lv_color_hex(ACCENTS[cfg.accent % N_ACCENTS]); }

enum View { V_FACE, V_GRID, V_CC, V_APP, V_CHARGE };
static View view = V_FACE;
static lv_obj_t *scrFace, *scrGrid, *scrCC, *scrCharge;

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
void uiOpenNotifCenter();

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
#ifdef WATCH_SIM
  ok = false;   // the simulator has no DMA slide: switch screens instantly
#endif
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
  if (tr.target) lv_screen_load(tr.target);
  else lv_obj_invalidate(lv_screen_active());   // overlay slide: the screen under it stays loaded
#ifdef WATCH_SIM
  if (tr.deleteOld) lv_obj_delete_async(tr.deleteOld);   // no slide here: we may be inside an event of that very screen
#else
  if (tr.deleteOld) lv_obj_delete(tr.deleteOld);
#endif
  tr.target = tr.deleteOld = nullptr;
  lv_obj_invalidate(lv_layer_top());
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

// Full-screen cards that live on lv_layer_top() (notification detail) slide with the same DMA snapshot path.
// In: `root` is already built and visible; it slides in from (dx,dy). Out: it slides away, the screen under it
// comes back from (dx,dy) and `root` is deleted when the slide ends. Without snapshots (simulator): instant.
void uiOverlayIn(lv_obj_t *root, int dx, int dy) {
  if (tr.active) transFinish();
  if (!snapA) return;
  lv_obj_update_layout(root);
  bool ok = true;
  const uint32_t t0 = micros();
  tr.a = dispShadow() ? dispShadow() : snapOf(lv_screen_active(), snapA, ok);
  tr.b = snapOf(root, snapB, ok);
  uiLastSnapUs = micros() - t0;
  if (!ok) return;
  tr.target = tr.deleteOld = nullptr;
  tr.dx = dx; tr.dy = dy;
  tr.start = millis();
  tr.frames = 0;
  tr.active = true;
}
void uiOverlayOut(lv_obj_t *root, int dx, int dy) {
  if (tr.active) transFinish();
  bool ok = snapA != nullptr;
  if (ok) {
    const uint32_t t0 = micros();
    tr.a = dispShadow() ? dispShadow() : snapOf(root, snapA, ok);   // the card, as it is on the panel now
    lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_update_layout(lv_screen_active());
    tr.b = snapOf(lv_screen_active(), snapB, ok);
    uiLastSnapUs = micros() - t0;
  }
  if (!ok) { lv_obj_delete_async(root); return; }
  tr.target = nullptr;
  tr.deleteOld = root;
  tr.dx = dx; tr.dy = dy;
  tr.start = millis();
  tr.frames = 0;
  tr.active = true;
}

static bool appFromFace = false;   // the Notification Center was opened from the face (swipe down): back goes to the face
void uiOpenApp(lv_obj_t *s) { appFromFace = false; go(s, 1, 0, V_APP); }
void uiBackToGrid() { go(scrGrid, -1, 0, V_GRID); }
void uiBackToFace() {
  const bool fromNc = view == V_APP && appFromFace;
  go(scrFace, view == V_CC ? 0 : fromNc ? 0 : -1, view == V_CC ? -1 : fromNc ? 1 : 0, V_FACE);
}
void uiOpenNotifCenter() { go(notifCenterScreen(), 0, -1, V_APP); appFromFace = true; }   // slides down from the top

static void gestureCb(lv_event_t *) {
  lv_dir_t d = lv_indev_get_gesture_dir(lv_indev_active());
  { lv_point_t p; lv_indev_get_point(lv_indev_active(), &p);
    Serial.printf("[nav] gesture %s at %d,%d (view %d)\n", d == LV_DIR_LEFT ? "left" : d == LV_DIR_RIGHT ? "right" : d == LV_DIR_TOP ? "up" : "down", (int)p.x, (int)p.y, (int)view); }
  switch (view) {
    case V_FACE:
      if (d == LV_DIR_TOP) go(scrCC, 0, 1, V_CC);                 // swipe up: Control Center
      else if (d == LV_DIR_BOTTOM) uiOpenNotifCenter();           // swipe down: Notification Center
      else if (d == LV_DIR_LEFT) go(scrGrid, 1, 0, V_GRID);
      break;
    case V_CC:
      if (d == LV_DIR_BOTTOM) go(scrFace, 0, -1, V_FACE);
      break;
    case V_GRID:
      if (d == LV_DIR_RIGHT) go(scrFace, -1, 0, V_FACE);
      break;
    case V_APP:
      if (d == LV_DIR_RIGHT) { if (appFromFace) uiBackToFace(); else uiBackToGrid(); }
      break;
    case V_CHARGE:   // touches here only bring back the normal face (main.cpp)
      break;
  }
}

void uiCrown() {
  if (uiNotifOverlayOpen()) { uiNotifBack(); return; }   // the crown closes a notification card, nothing more
  if (view == V_FACE) go(scrGrid, 1, 0, V_GRID);
  else uiBackToFace();
}

// ---------- Modular face ----------
// Symmetric layout, everything on the vertical axis: battery, date, big time, one weather line,
// then two matching round complications (UV index, chance of rain). Labels are only touched when their text changes, so
// a static face redraws about once a minute instead of every second.
static lv_obj_t *lblDate, *lblTime, *wxRow, *wxIconHolder, *wxTempLbl, *wxDescLbl, *wxHLLbl;
static lv_obj_t *arcUv, *arcRain, *lblUv, *lblRain;
static const char *MONTHS[] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
LV_FONT_DECLARE(inter_thin_80);

// Phone-style battery at the top of the face: small outlined battery with its fill, % in small text.
struct BattBadge { lv_obj_t *root, *fill, *pct; };
static BattBadge badgeMod, badgeAna;

static BattBadge battBadge(lv_obj_t *p, int y, const lv_font_t *font = &lv_font_montserrat_12) {
  BattBadge b;
  b.root = lv_obj_create(p);
  lv_obj_remove_style_all(b.root);
  lv_obj_set_size(b.root, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(b.root, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(b.root, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(b.root, 5, 0);
  lv_obj_remove_flag(b.root, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  if (y >= 0) lv_obj_align(b.root, LV_ALIGN_TOP_MID, 0, y);
  b.pct = uiLabel(b.root, font, lv_color_hex(0xC7C7CC), "");
  lv_obj_t *body = lv_obj_create(b.root);
  lv_obj_remove_style_all(body);
  lv_obj_set_size(body, 25, 12);
  lv_obj_set_style_border_width(body, 1, 0);
  lv_obj_set_style_border_color(body, lv_color_hex(0x8E8E93), 0);
  lv_obj_set_style_radius(body, 3, 0);
  lv_obj_set_style_pad_all(body, 2, 0);
  lv_obj_remove_flag(body, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  b.fill = lv_obj_create(body);
  lv_obj_remove_style_all(b.fill);
  lv_obj_set_size(b.fill, 19, 6);
  lv_obj_set_style_bg_opa(b.fill, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(b.fill, 1, 0);
  lv_obj_t *nub = lv_obj_create(b.root);
  lv_obj_remove_style_all(nub);
  lv_obj_set_size(nub, 2, 5);
  lv_obj_set_style_bg_opa(nub, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(nub, lv_color_hex(0x8E8E93), 0);
  lv_obj_set_style_pad_left(nub, 0, 0);
  lv_obj_set_style_translate_x(nub, -4, 0);   // sits right against the body
  return b;
}

static void battBadgeUpdate(BattBadge &b) {
  char t[16];
  const int pct = hw.battPresent ? hw.battPercent : 100;
  if (!hw.battPresent) snprintf(t, sizeof t, LV_SYMBOL_USB);
  else if (hw.charging) snprintf(t, sizeof t, LV_SYMBOL_CHARGE " %d%%", pct);
  else snprintf(t, sizeof t, "%d%%", pct);
  if (strcmp(lv_label_get_text(b.pct), t)) lv_label_set_text(b.pct, t);
  const int w = max(2, 19 * pct / 100);
  if (lv_obj_get_width(b.fill) != w) lv_obj_set_width(b.fill, w);
  const lv_color_t c = hw.charging || !hw.battPresent ? lv_color_hex(0x30D158) : pct <= 20 ? lv_color_hex(0xFF453A) : lv_color_white();
  lv_obj_set_style_bg_color(b.fill, c, 0);
}
static int wxIconCode = -99;
static bool wxIconDay = true;
static const char *DAYS[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
static const lv_color_t GREY = lv_color_hex(0x8E8E93);

static void setText(lv_obj_t *l, const char *t) {
  if (strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}

// Small ring with its value inside and a caption next to it, for the weather panel.
static lv_obj_t *miniRing(lv_obj_t *p, lv_color_t c, int range, lv_obj_t **valueLbl, const char *caption) {
  lv_obj_t *item = lv_obj_create(p);
  lv_obj_remove_style_all(item);
  lv_obj_set_size(item, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(item, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(item, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(item, 8, 0);
  lv_obj_remove_flag(item, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
  lv_obj_t *a = lv_arc_create(item);
  lv_obj_set_size(a, 50, 50);
  lv_arc_set_bg_angles(a, 0, 360);
  lv_arc_set_rotation(a, 270);
  lv_arc_set_range(a, 0, range);
  lv_obj_remove_style(a, NULL, LV_PART_KNOB);
  lv_obj_remove_flag(a, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_arc_width(a, 5, LV_PART_MAIN);
  lv_obj_set_style_arc_width(a, 5, LV_PART_INDICATOR);
  lv_obj_set_style_arc_rounded(a, true, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(a, lv_color_mix(c, lv_color_black(), 70), LV_PART_MAIN);
  lv_obj_set_style_arc_color(a, c, LV_PART_INDICATOR);
  *valueLbl = uiLabel(a, &lv_font_montserrat_14, lv_color_white(), "");
  lv_obj_center(*valueLbl);
  uiLabel(item, &lv_font_montserrat_12, c, caption);
  return a;
}


static void applyAnalogAccent();
static void applyAccent() {
  applyAnalogAccent();
  lv_obj_set_style_text_color(lblDate, accentColor(), 0);
}

static void faceTap(lv_event_t *) {
  cfg.accent = (cfg.accent + 1) % N_ACCENTS;
  applyAccent();
  cfgSave();
}

static void buildFace() {
  scrFace = uiScreen();
  lv_obj_add_event_cb(scrFace, faceTap, LV_EVENT_SHORT_CLICKED, NULL);   // long press switches face

  // Top row: date on the left, battery on the right, same font, one baseline
  lv_obj_t *top = lv_obj_create(scrFace);
  lv_obj_remove_style_all(top);
  lv_obj_set_size(top, 262, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(top, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_remove_flag(top, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
  lv_obj_add_flag(top, LV_OBJ_FLAG_EVENT_BUBBLE);
  lv_obj_align(top, LV_ALIGN_TOP_MID, 0, 70);
  lblDate = uiLabel(top, &lv_font_montserrat_16, accentColor(), "");
  badgeMod = battBadge(top, -1, &lv_font_montserrat_16);
  lblTime = uiLabel(scrFace, &inter_thin_80, lv_color_white(), "");
  lv_obj_align(lblTime, LV_ALIGN_TOP_MID, 0, 98);

  // Weather panel: icon, temperature, condition over high/low; below it UV and rain as small rings
  lv_obj_t *panel = lv_obj_create(scrFace);
  lv_obj_remove_style_all(panel);
  lv_obj_set_size(panel, 330, LV_SIZE_CONTENT);
  lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(panel, lv_color_hex(0x1C1C1E), 0);
  lv_obj_set_style_radius(panel, 30, 0);
  lv_obj_set_style_pad_ver(panel, 16, 0);
  lv_obj_set_style_pad_row(panel, 12, 0);
  lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_remove_flag(panel, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
  lv_obj_add_flag(panel, LV_OBJ_FLAG_EVENT_BUBBLE);
  lv_obj_align(panel, LV_ALIGN_TOP_MID, 0, 216);

  wxRow = lv_obj_create(panel);
  lv_obj_remove_style_all(wxRow);
  lv_obj_set_size(wxRow, LV_SIZE_CONTENT, 48);
  lv_obj_set_flex_flow(wxRow, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(wxRow, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(wxRow, 12, 0);
  lv_obj_remove_flag(wxRow, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
  wxIconHolder = lv_obj_create(wxRow);
  lv_obj_remove_style_all(wxIconHolder);
  lv_obj_set_size(wxIconHolder, 44, 44);
  lv_obj_remove_flag(wxIconHolder, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
  wxTempLbl = uiLabel(wxRow, &lv_font_montserrat_36, lv_color_white(), "");
  lv_obj_t *col = lv_obj_create(wxRow);
  lv_obj_remove_style_all(col);
  lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(col, 2, 0);
  lv_obj_remove_flag(col, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
  wxDescLbl = uiLabel(col, &lv_font_montserrat_16, lv_color_white(), "");
  wxHLLbl = uiLabel(col, &lv_font_montserrat_14, GREY, "");

  lv_obj_t *rings = lv_obj_create(panel);
  lv_obj_remove_style_all(rings);
  lv_obj_set_size(rings, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(rings, LV_FLEX_FLOW_ROW);
  lv_obj_set_style_pad_column(rings, 36, 0);
  lv_obj_remove_flag(rings, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
  arcUv = miniRing(rings, lv_color_hex(0xFFD60A), 11, &lblUv, "UV");
  arcRain = miniRing(rings, lv_color_hex(0x64D2FF), 100, &lblRain, "RAIN");

  applyAccent();
}


// ---------- Analog face: indices, slim hands, accent seconds, date, temperature and steps ----------
static lv_obj_t *anaRoot, *anaHour, *anaMin, *anaSec, *anaDate, *anaDot, *anaTemp, *anaSteps;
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
  anaTemp = uiLabel(anaRoot, &lv_font_montserrat_22, lv_color_white(), "");
  lv_obj_align(anaTemp, LV_ALIGN_CENTER, 0, -100);
  anaSteps = uiLabel(anaRoot, &lv_font_montserrat_16, lv_color_hex(0x9BE22D), "");
  lv_obj_align(anaSteps, LV_ALIGN_CENTER, 0, 100);
  badgeAna = battBadge(anaRoot, 64);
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
  char b[24];
  snprintf(b, sizeof b, "%d", t.tm_mday);
  setText(anaDate, b);
  if (net.weatherOk) snprintf(b, sizeof b, "%d°", (int)lroundf(net.temp));
  else b[0] = 0;
  setText(anaTemp, b);
  fmtThousands(b, sizeof b, hw.steps);
  setText(anaSteps, hw.steps ? b : "");
  battBadgeUpdate(badgeAna);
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
static lv_obj_t *unreadDot = nullptr;   // red dot at the top centre of the face while notifications are unread
static void updateUnreadDot() {
  const bool want = notifUnread() > 0;
  if (want != !lv_obj_has_flag(unreadDot, LV_OBJ_FLAG_HIDDEN)) {
    if (want) lv_obj_remove_flag(unreadDot, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(unreadDot, LV_OBJ_FLAG_HIDDEN);
  }
}
static void buildUnreadDot() {   // last child of the face screen: above both faces
  unreadDot = lv_obj_create(scrFace);
  lv_obj_remove_style_all(unreadDot);
  lv_obj_set_size(unreadDot, 12, 12);
  lv_obj_set_style_radius(unreadDot, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(unreadDot, lv_color_hex(0xFF453A), 0);
  lv_obj_set_style_bg_opa(unreadDot, LV_OPA_COVER, 0);
  lv_obj_remove_flag(unreadDot, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  lv_obj_align(unreadDot, LV_ALIGN_TOP_MID, 0, 26);
  lv_obj_add_flag(unreadDot, LV_OBJ_FLAG_HIDDEN);
}

static void updateFace() {
  struct tm t;
  updateUnreadDot();
  if (cfg.face == 0) {
    clockNow(t);
    updateAnalog(t);
    return;
  }
  char b[40];
  if (clockNow(t)) {
    snprintf(b, sizeof b, "%s, %s %d", DAYS[t.tm_wday], MONTHS[t.tm_mon % 12], t.tm_mday);
    setText(lblDate, b);
    int h = t.tm_hour;
    if (!cfg.h24) { h = h % 12; if (h == 0) h = 12; }
    snprintf(b, sizeof b, "%d:%02d", h, t.tm_min);
    setText(lblTime, b);
  } else {
    setText(lblTime, "--:--");
  }

  // Weather line
  if (net.weatherOk) {
    snprintf(b, sizeof b, "%d°", (int)lroundf(net.temp));
    setText(wxTempLbl, b);
    setText(wxDescLbl, weatherText(net.wcode));
    snprintf(b, sizeof b, "H:%d°  L:%d°", (int)lroundf(net.tmax), (int)lroundf(net.tmin));
    setText(wxHLLbl, b);
  } else {
    setText(wxTempLbl, "--");
    setText(wxDescLbl, "Open WatchLink");
    setText(wxHLLbl, "for the weather");
  }
  const int code = net.weatherOk ? net.wcode : 3;
  const bool day = net.weatherOk ? net.isDay : true;
  if (code != wxIconCode || day != wxIconDay) {
    wxIconCode = code; wxIconDay = day;
    lv_obj_clean(wxIconHolder);
    lv_obj_t *ic = wxIcon(wxIconHolder, code, day, 44);
    lv_obj_set_style_opa(ic, net.weatherOk ? LV_OPA_COVER : LV_OPA_40, 0);
  }

  // Battery (top) and UV index
  battBadgeUpdate(badgeMod);
  if (net.weatherOk) snprintf(b, sizeof b, "%d", (int)lroundf(net.uv));
  else strcpy(b, "--");
  setText(lblUv, b);
  lv_arc_set_value(arcUv, net.weatherOk ? (int)lroundf(net.uv) : 0);

  // Chance of rain today
  if (net.weatherOk) snprintf(b, sizeof b, "%d%%", net.rainPct);
  else strcpy(b, "--");
  setText(lblRain, b);
  lv_arc_set_value(arcRain, net.weatherOk ? net.rainPct : 0);
}

// ---------- App honeycomb ----------
// Icons are either a symbol or a small drawing (art) on a coloured disc.
static void artWeather(lv_obj_t *b, int sz) { lv_obj_center(wxIcon(b, 2, true, sz * 62 / 100)); }
static void artSteps(lv_obj_t *b, int sz) {
  lv_obj_t *a = lv_arc_create(b);
  const int d = sz * 64 / 100;
  lv_obj_set_size(a, d, d);
  lv_obj_center(a);
  lv_arc_set_bg_angles(a, 0, 360);
  lv_arc_set_rotation(a, 270);
  lv_arc_set_angles(a, 0, 270);
  lv_obj_remove_style(a, NULL, LV_PART_KNOB);
  const int w = max(3, sz * 13 / 100);
  lv_obj_set_style_arc_width(a, w, LV_PART_MAIN);
  lv_obj_set_style_arc_width(a, w, LV_PART_INDICATOR);
  lv_obj_set_style_arc_rounded(a, true, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(a, lv_color_hex(0x2E4A12), LV_PART_MAIN);
  lv_obj_set_style_arc_color(a, lv_color_hex(0x9BE22D), LV_PART_INDICATOR);
}

static void artCalendar(lv_obj_t *b, int sz) {   // white page with a red header band and two grey lines
  const int w = sz * 56 / 100, h = sz * 58 / 100;
  lv_obj_t *pg = lv_obj_create(b);
  lv_obj_remove_style_all(pg);
  lv_obj_set_size(pg, w, h);
  lv_obj_center(pg);
  lv_obj_set_style_bg_opa(pg, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(pg, lv_color_hex(0xF2F2F7), 0);
  lv_obj_set_style_radius(pg, max(2, sz / 12), 0);
  lv_obj_set_style_clip_corner(pg, true, 0);
  lv_obj_remove_flag(pg, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  lv_obj_t *band = lv_obj_create(pg);
  lv_obj_remove_style_all(band);
  lv_obj_set_size(band, w, h * 32 / 100);
  lv_obj_set_style_bg_opa(band, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(band, lv_color_hex(0xFF453A), 0);
  lv_obj_set_pos(band, 0, 0);
  for (int i = 0; i < 2; i++) {
    lv_obj_t *ln = lv_obj_create(pg);
    lv_obj_remove_style_all(ln);
    lv_obj_set_size(ln, w * (i ? 45 : 70) / 100, max(2, sz / 18));
    lv_obj_set_style_bg_opa(ln, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(ln, lv_color_hex(0x8E8E93), 0);
    lv_obj_set_style_radius(ln, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_pos(ln, w * 15 / 100, h * (52 + i * 20) / 100);
  }
}

struct AppDef { const char *name; const char *icon; uint32_t color; lv_obj_t *(*build)(); void (*art)(lv_obj_t *, int); };
static const AppDef APPS[] = {
    {"Steps", "", 0x1C1C1E, appSteps, artSteps},
    {"Weather", "", 0x1E78E6, appWeather, artWeather},
    {"Notifications", LV_SYMBOL_ENVELOPE, 0xFF453A, appNotifications, nullptr},
    {"Music", LV_SYMBOL_AUDIO, 0xFA2D48, appMusic, nullptr},
    {"Calendar", "", 0xF2F2F7, appCalendar, artCalendar},
    {"Timer", LV_SYMBOL_BELL, 0xFF9F0A, appTimer, nullptr},
    {"Stopwatch", LV_SYMBOL_PLAY, 0xFF9F0A, appStopwatch, nullptr},
    {"Calculator", "+-", 0x636366, appCalculator, nullptr},
    {"Flashlight", LV_SYMBOL_EYE_OPEN, 0xF2F2F7, appFlashlight, nullptr},
    {"Settings", LV_SYMBOL_SETTINGS, 0x8E8E93, appSettings, nullptr},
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
      if (APPS[i].art) APPS[i].art(b, sz);
      lv_obj_update_layout(box);
      // Render with LVGL's own buffer, then move it to PSRAM: 216 small buffers would otherwise eat
      // the internal RAM Wi-Fi needs (that crashed the watch in a boot loop).
      // Snapshots can't render RGB565_SWAPPED directly: take RGB565 and swap to panel byte order.
      lv_draw_buf_t *tmpBuf = lv_snapshot_create_draw_buf(box, LV_COLOR_FORMAT_RGB565);
      if (tmpBuf && lv_snapshot_take_to_draw_buf(box, LV_COLOR_FORMAT_RGB565, tmpBuf) != LV_RESULT_OK) {
        lv_draw_buf_destroy(tmpBuf);
        tmpBuf = nullptr;
      }
#ifndef WATCH_SIM   // the simulator window uses plain RGB565
      if (tmpBuf) lv_draw_sw_rgb565_swap(tmpBuf->data, tmpBuf->header.h * tmpBuf->header.stride / 2);
#endif
      if (tmpBuf) {
        const lv_image_header_t &h = tmpBuf->header;
        lv_draw_buf_t *db = (lv_draw_buf_t *)heap_caps_calloc(1, sizeof(lv_draw_buf_t), MALLOC_CAP_SPIRAM);
        void *px = heap_caps_malloc(tmpBuf->data_size, MALLOC_CAP_SPIRAM);
        if (db && px) {
          memcpy(px, tmpBuf->data, tmpBuf->data_size);
#ifdef WATCH_SIM
          lv_draw_buf_init(db, h.w, h.h, LV_COLOR_FORMAT_RGB565, h.stride, px, tmpBuf->data_size);
#else
          lv_draw_buf_init(db, h.w, h.h, LV_COLOR_FORMAT_RGB565_SWAPPED, h.stride, px, tmpBuf->data_size);
#endif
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
#ifdef WATCH_SIM
  (void)n;
  void combSyncLvgl();
  combSyncLvgl();   // no DMA sprite path in the simulator: move the real objects instead
#else
  dispSprites(sp, n);
#endif
  combDirty = false;
}

void combSyncLvgl() {   // move the real (tappable) objects to where the comb stopped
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
  const int rows[] = {3, 2, 3, 2};   // 10 apps: the last row is reached by dragging the comb up
  int i = 0;
  for (int r = 0; r < 4; r++) {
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
// Round toggles like a watch: tinted when on. No status text: the sync button spins while busy.
static lv_obj_t *ccBatt, *ccSlider, *ccFindBtn, *ccSyncBtn;
static uint32_t ccFindUntil = 0, ccFindFailUntil = 0, ccSyncUntil = 0;   // millis() until the button feedback ends
static int ccShownKey = -1;

static void ccBrightness(lv_event_t *e) {
  cfg.brightness = lv_slider_get_value((lv_obj_t *)lv_event_get_target(e));
  hwSetBrightness(cfg.brightness);
  if (lv_event_get_code(e) == LV_EVENT_RELEASED) cfgSave();
}

static void ccFlash(lv_event_t *) { uiOpenApp(appFlashlight()); }
// Find iPhone: the WatchLink app gets {"ev":"findPhone"} and rings / notifies. Blue = app linked, orange = sent.
static void ccFind(lv_event_t *) {
  if (bleFindPhone()) ccFindUntil = millis() + 2500; else ccFindFailUntil = millis() + 1500;
  ccShownKey = -1;
}
static void ccSync(lv_event_t *) { bleAskPhone(NEED_WEATHER | NEED_CALENDAR); ccSyncUntil = millis() + 2000; ccShownKey = -1; }
static void ccSettings(lv_event_t *) { uiOpenApp(appSettings()); }

static lv_obj_t *ccToggle(const char *sym, int x, int y, lv_event_cb_t cb) {
  lv_obj_t *b = uiButton(scrCC, sym, lv_color_hex(0x2C2C2E), lv_color_white(), 88, 88, cb, nullptr);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x48484A), LV_STATE_PRESSED);
  lv_obj_set_style_text_font(lv_obj_get_child(b, 0), &lv_font_montserrat_26, 0);
  lv_obj_align(b, LV_ALIGN_CENTER, x, y);
  return b;
}

static int ccKey() {
  const uint32_t now = millis();
  return (bleAppLinked() ? 1 : 0) | (ccFindUntil > now ? 2 : 0) | (ccFindFailUntil > now ? 4 : 0) | (ccSyncUntil > now ? 8 : 0);
}
static void ccPaint() {
  ccShownKey = ccKey();
  lv_obj_set_style_bg_color(ccFindBtn, (ccShownKey & 4) ? lv_color_hex(0xFF453A) : (ccShownKey & 2) ? lv_color_hex(0xFF9F0A) : (ccShownKey & 1) ? lv_color_hex(0x0A84FF) : lv_color_hex(0x2C2C2E), 0);
  lv_obj_set_style_bg_color(ccSyncBtn, (ccShownKey & 8) ? lv_color_hex(0x30D158) : lv_color_hex(0x2C2C2E), 0);
}

static void buildCC() {
  scrCC = uiScreen();
  lv_obj_set_style_bg_color(scrCC, lv_color_hex(0x0B0B0C), 0);
  ccBatt = uiLabel(scrCC, &lv_font_montserrat_20, lv_color_white(), "");
  lv_obj_align(ccBatt, LV_ALIGN_TOP_MID, 0, 62);

  ccToggle(LV_SYMBOL_EYE_OPEN, -100, -54, ccFlash);
  ccFindBtn = ccToggle(LV_SYMBOL_VOLUME_MAX, 0, -54, ccFind);
  ccSyncBtn = ccToggle(LV_SYMBOL_REFRESH, 100, -54, ccSync);
  ccToggle(LV_SYMBOL_SETTINGS, 0, 46, ccSettings);

  ccSlider = lv_slider_create(scrCC);
  lv_obj_set_size(ccSlider, 260, 44);
  lv_obj_align(ccSlider, LV_ALIGN_CENTER, 0, 136);
  lv_slider_set_range(ccSlider, 10, 255);
  lv_slider_set_value(ccSlider, cfg.brightness, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(ccSlider, lv_color_hex(0x2C2C2E), LV_PART_MAIN);
  lv_obj_set_style_bg_color(ccSlider, lv_color_white(), LV_PART_INDICATOR);
  lv_obj_set_style_radius(ccSlider, 22, LV_PART_MAIN);
  lv_obj_set_style_radius(ccSlider, 22, LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(ccSlider, LV_OPA_TRANSP, LV_PART_KNOB);
  lv_obj_add_event_cb(ccSlider, ccBrightness, LV_EVENT_VALUE_CHANGED, nullptr);
  lv_obj_add_event_cb(ccSlider, ccBrightness, LV_EVENT_RELEASED, nullptr);
  lv_obj_t *sun = uiLabel(ccSlider, &lv_font_montserrat_16, lv_color_hex(0x636366), LV_SYMBOL_EYE_OPEN);
  lv_obj_align(sun, LV_ALIGN_RIGHT_MID, -16, 0);
  ccPaint();
}

static void updateCC() {
  char b[32];
  const char *bt = bleConnected() ? "  " LV_SYMBOL_BLUETOOTH : "";   // iPhone connected
  if (hw.battPresent) snprintf(b, sizeof b, "%s %d%%%s", hw.charging ? LV_SYMBOL_CHARGE : LV_SYMBOL_BATTERY_FULL, hw.battPercent, bt);
  else snprintf(b, sizeof b, LV_SYMBOL_USB "  Plugged in%s", bt);
  setText(ccBatt, b);
  if (ccKey() != ccShownKey) ccPaint();
}

// ---------- Charging screen ----------
// Replaces the face while on the charger. A ring around the whole glass is filled to the battery level
// (calm green) and the rest stays almost black. A comet of small dots runs round the whole ring non-stop
// (one linear lap every 3.4 s, no pause): it shines over the charged part and fades to a faint ghost over
// the uncharged part. A bulb breathes at the end of the charge
// and the bolt breathes. Shown dimmed and always on (main.cpp); the centre content shifts a few pixels
// each minute against burn-in.
static lv_obj_t *chRoot, *chRing, *chPct, *chTime, *chState, *chBolt, *chTip;
static int chFillDeg = 0;                    // charged part of the ring, 0..360 degrees
static const lv_color_t CH_GREEN = lv_color_hex(0x30D158);
static const float CH_R = 218.0f;            // ring centre line: 452 px ring, 16 px wide
#define CH_TAIL 26                           // dots in the comet (head first)
#define CH_LAP_MS 3400
// LVGL redraws each dirty rectangle separately (a fixed cost each) and the whole screen once more than
// 32 are pending, so the comet is drawn by ONE object and only ONE rectangle is invalidated per frame.
static lv_obj_t *chFx;
struct ChDot { int16_t x, y; uint8_t d; lv_opa_t opa; };
static ChDot chDots[CH_TAIL];
static lv_area_t chAreaOld;
static bool chAreaOldOk = false;

static int chDia(int i) { return 20 - i * 12 / CH_TAIL; }    // 20 px head (wider than the ring) tapering to ~8 px

static lv_obj_t *chDot(lv_obj_t *p, int d, lv_color_t c) {
  lv_obj_t *o = lv_obj_create(p);
  lv_obj_remove_style_all(o);
  lv_obj_set_size(o, d, d);
  lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(o, c, 0);
  lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
  lv_obj_remove_flag(o, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  return o;
}

static void chPlace(lv_obj_t *o, float deg, float r) {   // deg clockwise from 12 o'clock
  const float a = deg * 0.0174533f;
  lv_obj_align(o, LV_ALIGN_CENTER, (int)lroundf(r * sinf(a)), -(int)lroundf(r * cosf(a)));
}

// 1.0 on the charged part of the ring, 0.18 on the rest, with a soft 6 degree edge.
static float chLit(float deg) {
  if (chFillDeg >= 360) return 1.0f;
  float k = (chFillDeg - deg) / 6.0f + 0.5f;
  k = k < 0 ? 0 : (k > 1 ? 1 : k);
  return 0.18f + 0.82f * k;
}

static void chDotArea(const ChDot &c, lv_area_t *a) {
  a->x1 = c.x - c.d / 2; a->y1 = c.y - c.d / 2;
  a->x2 = a->x1 + c.d - 1; a->y2 = a->y1 + c.d - 1;
}

static bool chHit(const lv_area_t &a, const lv_area_t &c) { return a.x1 <= c.x2 && a.x2 >= c.x1 && a.y1 <= c.y2 && a.y2 >= c.y1; }

static void chFxDraw(lv_event_t *e) {
  lv_layer_t *layer = lv_event_get_layer(e);
  lv_draw_rect_dsc_t d;
  lv_draw_rect_dsc_init(&d);
  d.radius = LV_RADIUS_CIRCLE;
  d.bg_color = lv_color_hex(0xF2FFF6);
  lv_area_t a;
  const lv_area_t clip = layer->_clip_area;
  for (int i = CH_TAIL - 1; i >= 0; i--) {   // tail first, head on top
    if (chDots[i].opa < 4) continue;
    chDotArea(chDots[i], &a);
    if (!chHit(a, clip)) continue;
    d.bg_opa = chDots[i].opa;
    lv_draw_rect(layer, &d, &a);
  }
}

static void chJoin(lv_area_t *u, const lv_area_t &a, bool &have) {
  if (!have) { *u = a; have = true; return; }
  u->x1 = LV_MIN(u->x1, a.x1); u->y1 = LV_MIN(u->y1, a.y1);
  u->x2 = LV_MAX(u->x2, a.x2); u->y2 = LV_MAX(u->y2, a.y2);
}

static void chLapCb(void *, int32_t v) {   // v: 0..3599, one lap
  const float head = v * 0.1f;
  lv_area_t u, a;
  bool have = false;
  for (int i = 0; i < CH_TAIL; i++) {
    const float deg = fmodf(head - i * 1.7f + 720.0f, 360.0f), r = deg * 0.0174533f, t = 1.0f - (float)i / CH_TAIL;
    chDots[i].x = 233 + (int)lroundf(CH_R * sinf(r));
    chDots[i].y = 233 - (int)lroundf(CH_R * cosf(r));
    chDots[i].d = chDia(i);
    chDots[i].opa = (lv_opa_t)(255.0f * powf(t, 1.25f) * chLit(deg));
    chDotArea(chDots[i], &a);
    chJoin(&u, a, have);
  }
  lv_area_t inv = u;   // old and new positions joined into one dirty rectangle
  if (chAreaOldOk) { bool h2 = true; chJoin(&inv, chAreaOld, h2); }
  chAreaOld = u;
  chAreaOldOk = true;
  inv.x1 -= 1; inv.y1 -= 1; inv.x2 += 1; inv.y2 += 1;
  lv_obj_invalidate_area(chFx, &inv);
}

static void chBreatheCb(void *o, int32_t v) { lv_obj_set_style_opa((lv_obj_t *)o, (lv_opa_t)v, 0); }

static void chBreathe(lv_obj_t *o, int lo, int hi, int ms) {
  lv_anim_t an;
  lv_anim_init(&an);
  lv_anim_set_var(&an, o);
  lv_anim_set_exec_cb(&an, chBreatheCb);
  lv_anim_set_values(&an, lo, hi);
  lv_anim_set_duration(&an, ms);
  lv_anim_set_reverse_duration(&an, ms);
  lv_anim_set_repeat_count(&an, LV_ANIM_REPEAT_INFINITE);
  lv_anim_set_path_cb(&an, lv_anim_path_ease_in_out);
  lv_anim_start(&an);
}

static void chAnimate(bool on) {   // only while the charging screen is showing
  lv_anim_delete(chRing, NULL);   // (an animation on the screen object itself is dropped by lv_screen_load)
  lv_anim_delete(chTip, NULL);
  lv_anim_delete(chBolt, NULL);
  chAreaOldOk = false;
  if (!on) return;
  lv_anim_t an;
  lv_anim_init(&an);
  lv_anim_set_var(&an, chRing);
  lv_anim_set_exec_cb(&an, chLapCb);
  lv_anim_set_values(&an, 0, 3599);
  lv_anim_set_duration(&an, CH_LAP_MS);
  lv_anim_set_repeat_count(&an, LV_ANIM_REPEAT_INFINITE);
  lv_anim_set_path_cb(&an, lv_anim_path_linear);
  lv_anim_start(&an);
  chBreathe(chTip, 70, 255, 1500);
  chBreathe(chBolt, 110, 255, 1100);
}

static void buildCharge() {
  scrCharge = uiScreen();
  chRing = lv_arc_create(scrCharge);
  lv_obj_set_size(chRing, 452, 452);
  lv_obj_center(chRing);
  lv_arc_set_bg_angles(chRing, 0, 360);
  lv_arc_set_rotation(chRing, 270);
  lv_arc_set_range(chRing, 0, 100);
  lv_obj_remove_style(chRing, NULL, LV_PART_KNOB);
  lv_obj_remove_flag(chRing, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_arc_width(chRing, 16, LV_PART_MAIN);
  lv_obj_set_style_arc_width(chRing, 16, LV_PART_INDICATOR);
  lv_obj_set_style_arc_rounded(chRing, true, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(chRing, lv_color_hex(0x08140B), LV_PART_MAIN);   // uncharged: almost black
  lv_obj_set_style_arc_color(chRing, lv_color_hex(0x1C8F3C), LV_PART_INDICATOR);   // charged: calm green, the comet lights it up

  chTip = chDot(scrCharge, 24, lv_color_hex(0x7DFFA3));
  lv_obj_set_style_bg_opa(chTip, LV_OPA_COVER, 0);
  chFx = lv_obj_create(scrCharge);
  lv_obj_remove_style_all(chFx);
  lv_obj_set_size(chFx, 466, 466);
  lv_obj_set_pos(chFx, 0, 0);
  lv_obj_remove_flag(chFx, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  lv_obj_add_event_cb(chFx, chFxDraw, LV_EVENT_DRAW_MAIN, NULL);

  chRoot = lv_obj_create(scrCharge);   // centre content, moved as one for the pixel shift
  lv_obj_remove_style_all(chRoot);
  lv_obj_set_size(chRoot, 320, 320);
  lv_obj_center(chRoot);
  lv_obj_remove_flag(chRoot, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  chTime = uiLabel(chRoot, &inter_light_48, lv_color_white(), "");
  lv_obj_set_style_text_opa(chTime, LV_OPA_70, 0);
  lv_obj_align(chTime, LV_ALIGN_CENTER, 0, -98);
  chBolt = uiLabel(chRoot, &lv_font_montserrat_36, CH_GREEN, LV_SYMBOL_CHARGE);
  lv_obj_align(chBolt, LV_ALIGN_CENTER, 0, -34);
  chPct = uiLabel(chRoot, &inter_thin_80, lv_color_white(), "");
  lv_obj_align(chPct, LV_ALIGN_CENTER, 8, 34);
  chState = uiLabel(chRoot, &lv_font_montserrat_16, lv_color_hex(0x8E8E93), "");
  lv_obj_align(chState, LV_ALIGN_CENTER, 0, 100);
}

static void updateCharge() {
  char b[16];
  const int pct = hw.battPercent;
  lv_arc_set_value(chRing, pct);
  chFillDeg = pct * 360 / 100;
  if (chFillDeg > 2 && chFillDeg < 358) {   // bulb at the end of the charge
    lv_obj_remove_flag(chTip, LV_OBJ_FLAG_HIDDEN);
    chPlace(chTip, (float)chFillDeg, CH_R);
  } else {
    lv_obj_add_flag(chTip, LV_OBJ_FLAG_HIDDEN);
  }
  snprintf(b, sizeof b, "%d%%", pct);
  setText(chPct, b);
  setText(chState, hw.charging ? "Charging" : "Charged");
  struct tm t;
  if (clockNow(t)) {
    int h = t.tm_hour;
    if (!cfg.h24) { h = h % 12; if (h == 0) h = 12; }
    snprintf(b, sizeof b, "%d:%02d", h, t.tm_min);
    setText(chTime, b);
    static const int8_t SHIFT[][2] = {{0, 0}, {3, 2}, {-2, 3}, {-3, -2}, {2, -3}};
    const int k = t.tm_min % 5;
    lv_obj_align(chRoot, LV_ALIGN_CENTER, SHIFT[k][0], SHIFT[k][1]);
  }
}

bool uiChargeActive() { return view == V_CHARGE; }

void uiChargeView(bool on) {
  if (tr.active) transFinish();
  if (on == (view == V_CHARGE)) return;
  lv_obj_t *old = lv_screen_active();
  if (on) {
    updateCharge();
    chAnimate(true);
    lv_screen_load(scrCharge);
    if (view == V_APP) lv_obj_delete(old);   // apps are rebuilt when opened again
    view = V_CHARGE;
  } else {
    chAnimate(false);
    view = V_FACE;
    updateFace();
    lv_screen_load(scrFace);
  }
}

// ---------- entry points ----------
void uiBegin() {
  transInit();
  lv_obj_remove_flag(lv_layer_top(), LV_OBJ_FLAG_SCROLLABLE);   // cards on the top layer must never scroll it
  buildFace();
  buildAnalog();
  buildUnreadDot();
  lv_obj_add_event_cb(scrFace, faceLongPress, LV_EVENT_LONG_PRESSED, NULL);
  applyFaceStyle();
  buildGrid();
  buildCC();
  buildCharge();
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
    case 'T': uiOpenApp(appSteps()); break;   // (serial 'S' is the Bluetooth status, see main.cpp)
    case 'A': faceLongPress(nullptr); break;   // switch analog / modular face
    case 'C': uiChargeView(view != V_CHARGE); break;   // charging screen preview
    case 'c': uiOpenApp(appCalculator()); break;
    case 's': uiOpenApp(appSettings()); break;
    case 'y': uiOpenApp(appCalendar()); break;
    case 'w': uiOpenApp(appWeather()); break;
    case 'k': uiOpenApp(appCalculator()); break;
    case 'l': uiOpenApp(appFlashlight()); break;
    case 'i': uiOpenApp(appMusic()); break;
    case 'F': uiFoundWatch(); break;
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
    case 'U': uiOpenNotifCenter(); break;   // Notification Center (more notification hooks: notifDebugCmd)
    default: notifDebugCmd(c); break;
  }
}

// ---------- Find my watch ----------
// {"cmd":"findWatch"} from the iPhone app: wakes the screen, full brightness, big blinking "Found!" card for up to
// 30 s or until it is tapped. The board has an ES8311 codec + NS4150B amplifier but the codec is kept powered down
// (audioPowerDown in main.cpp) and a beep could not be verified without hearing it, so this is screen only.
static lv_obj_t *foundCard = nullptr;
static lv_timer_t *foundTimer = nullptr;
static uint32_t foundStart = 0;
static bool foundInv = false;

static void foundDismiss() {
  if (foundTimer) { lv_timer_delete(foundTimer); foundTimer = nullptr; }
  if (foundCard) { lv_obj_delete_async(foundCard); foundCard = nullptr; hwKeepAwake(false); hwSetBrightness(cfg.brightness); }
}
static void foundTapCb(lv_event_t *) { foundDismiss(); }
static void foundBlink(lv_timer_t *) {
  if (!foundCard) return;
  if (millis() - foundStart > 30000) { foundDismiss(); return; }
  foundInv = !foundInv;
  lv_obj_set_style_bg_color(foundCard, foundInv ? lv_color_white() : lv_color_black(), 0);
  lv_obj_set_style_text_color(lv_obj_get_child(foundCard, 0), foundInv ? lv_color_black() : lv_color_hex(0x30D158), 0);
  lv_obj_set_style_text_color(lv_obj_get_child(foundCard, 1), foundInv ? lv_color_hex(0x3A3A3C) : lv_color_hex(0xAEAEB2), 0);
}
void uiFoundWatch() {
  foundStart = millis();
  if (foundCard) return;
  lv_obj_t *r = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(r);
  lv_obj_set_size(r, 466, 466);
  lv_obj_set_style_bg_color(r, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
  lv_obj_remove_flag(r, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(r, foundTapCb, LV_EVENT_CLICKED, nullptr);
  lv_obj_add_event_cb(r, foundTapCb, LV_EVENT_GESTURE, nullptr);
  lv_obj_t *t = uiLabel(r, &lv_font_montserrat_36, lv_color_hex(0x30D158), "Found!");
  lv_obj_align(t, LV_ALIGN_CENTER, 0, -20);
  lv_obj_t *h = uiLabel(r, &lv_font_montserrat_16, lv_color_hex(0xAEAEB2), "Your watch is here\nTap to dismiss");
  lv_obj_set_style_text_align(h, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(h, LV_ALIGN_CENTER, 0, 40);
  foundCard = r;
  foundInv = false;
  foundTimer = lv_timer_create(foundBlink, 450, nullptr);
  hwKeepAwake(true);
  hwSetBrightness(255);
}

void uiTick() {
  notifTick();
  if (foundCard && !hwScreenOn()) foundDismiss();
  if (view == V_FACE) updateFace();
  else if (view == V_CC) updateCC();
  else if (view == V_CHARGE) updateCharge();
  appsTick();
}

void updateFaceFwd() { updateFace(); }

static void applyAnalogAccent() {
  if (!anaRoot) return;
  lv_obj_set_style_line_color(anaSec, accentColor(), 0);
  lv_obj_set_style_bg_color(anaDot, accentColor(), 0);
  lv_obj_set_style_text_color(anaDate, accentColor(), 0);
}
