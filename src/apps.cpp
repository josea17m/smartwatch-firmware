// Built-in apps. State that must survive leaving the app (stopwatch, timer) is global.
#include "apps.h"
#include "ble.h"

// Visual language (matches the faces): pure black, one colour per app, big thin numbers (Inter),
// round buttons with no borders, dark "pill" rows.
LV_FONT_DECLARE(inter_thin_80);
LV_FONT_DECLARE(inter_light_48);
LV_FONT_DECLARE(inter_light_34);

static const lv_color_t GREY = lv_color_hex(0x8E8E93);
static const lv_color_t DARK = lv_color_hex(0x2C2C2E);
static const lv_color_t PILL = lv_color_hex(0x1C1C1E);
static const lv_color_t ORANGE = lv_color_hex(0xFF9F0A);
static const lv_color_t GREEN = lv_color_hex(0x30D158);
static const lv_color_t RED = lv_color_hex(0xFF453A);
static const lv_color_t BLUE = lv_color_hex(0x64D2FF);

static lv_color_t dim(lv_color_t c) { return lv_color_mix(c, lv_color_black(), 70); }   // tinted button bg

static lv_obj_t *roundBtn(lv_obj_t *p, const char *txt, lv_color_t fg, int d, lv_event_cb_t cb, void *ud = nullptr) {
  lv_obj_t *b = uiButton(p, txt, dim(fg), fg, d, d, cb, ud);
  lv_obj_set_style_bg_color(b, lv_color_mix(fg, lv_color_black(), 110), LV_STATE_PRESSED);
  lv_obj_set_style_text_font(lv_obj_get_child(b, 0), &lv_font_montserrat_16, 0);
  return b;
}

// Per-screen refresh timer, deleted together with its screen.
static void timerDeleteCb(lv_event_t *e) { lv_timer_delete((lv_timer_t *)lv_event_get_user_data(e)); }
static lv_timer_t *screenTimer(lv_obj_t *scr, lv_timer_cb_t cb, uint32_t period) {
  lv_timer_t *t = lv_timer_create(cb, period, nullptr);
  lv_obj_add_event_cb(scr, timerDeleteCb, LV_EVENT_DELETE, t);
  return t;
}

static lv_obj_t *title(lv_obj_t *scr, const char *txt, lv_color_t c) {
  lv_obj_t *l = uiLabel(scr, &lv_font_montserrat_16, c, txt);
  lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 46);
  return l;
}

// ================= Stopwatch =================
static bool swRunning = false;
static uint32_t swStart = 0, swAcc = 0, swLastLap = 0;
static int swLaps = 0;
static lv_obj_t *swLbl, *swCs, *swLapLbl, *swBtnL, *swBtnR;

static uint32_t swElapsed() { return swAcc + (swRunning ? millis() - swStart : 0); }

static void fmtMs(char *b, size_t n, uint32_t ms) {
  snprintf(b, n, "%02lu:%02lu.%02lu", (unsigned long)(ms / 60000), (unsigned long)(ms / 1000 % 60), (unsigned long)(ms / 10 % 100));
}

static void swRefreshButtons() {
  const lv_color_t c = swRunning ? RED : GREEN;
  lv_label_set_text(lv_obj_get_child(swBtnR, 0), swRunning ? "Stop" : "Start");
  lv_obj_set_style_bg_color(swBtnR, dim(c), 0);
  lv_obj_set_style_text_color(lv_obj_get_child(swBtnR, 0), c, 0);
  lv_label_set_text(lv_obj_get_child(swBtnL, 0), swRunning || swElapsed() == 0 ? "Lap" : "Reset");
}

static void swTimer(lv_timer_t *) {
  const uint32_t ms = swElapsed();
  lv_label_set_text_fmt(swLbl, "%02lu:%02lu", (unsigned long)(ms / 60000), (unsigned long)(ms / 1000 % 60));
  lv_label_set_text_fmt(swCs, ".%02lu", (unsigned long)(ms / 10 % 100));
}

static void swStartStop(lv_event_t *) {
  if (swRunning) { swAcc += millis() - swStart; swRunning = false; }
  else { swStart = millis(); swRunning = true; }
  swRefreshButtons();
}

static void swLapReset(lv_event_t *) {
  if (swRunning) {
    uint32_t e = swElapsed();
    char b[16], t[40];
    fmtMs(b, sizeof b, e - swLastLap);
    snprintf(t, sizeof t, "Lap %d    %s", ++swLaps, b);
    lv_label_set_text(swLapLbl, t);
    swLastLap = e;
  } else {
    swAcc = 0; swLaps = 0; swLastLap = 0;
    lv_label_set_text(swLapLbl, "");
    swTimer(nullptr);
  }
  swRefreshButtons();
}

lv_obj_t *appStopwatch() {
  lv_obj_t *s = uiScreen();
  title(s, "Stopwatch", ORANGE);
  lv_obj_t *row = lv_obj_create(s);   // "01:23" thin + ".45" smaller, centred as one unit
  lv_obj_remove_style_all(row);
  lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
  lv_obj_add_flag(row, LV_OBJ_FLAG_GESTURE_BUBBLE);
  lv_obj_align(row, LV_ALIGN_CENTER, 0, -48);
  swLbl = uiLabel(row, &inter_thin_80, lv_color_white(), "");
  swCs = uiLabel(row, &inter_light_34, ORANGE, "");
  lv_obj_set_style_pad_bottom(swCs, 12, 0);
  swLapLbl = uiLabel(s, &lv_font_montserrat_16, GREY, "");
  lv_obj_align(swLapLbl, LV_ALIGN_CENTER, 0, 14);
  swBtnL = roundBtn(s, "Lap", lv_color_white(), 100, swLapReset);
  lv_obj_set_style_bg_color(swBtnL, DARK, 0);
  lv_obj_align(swBtnL, LV_ALIGN_CENTER, -64, 108);
  swBtnR = roundBtn(s, "Start", GREEN, 100, swStartStop);
  lv_obj_align(swBtnR, LV_ALIGN_CENTER, 64, 108);
  swRefreshButtons();
  swTimer(nullptr);
  screenTimer(s, swTimer, 33);
  return s;
}

// ================= Timer =================
static bool tmRunning = false, tmPaused = false, tmFired = false;
static uint32_t tmEnd = 0, tmTotal = 0, tmLeftWhenPaused = 0;
static lv_obj_t *tmScr, *tmArc, *tmLbl, *tmPauseBtn;

static uint32_t tmLeft() {
  if (tmPaused) return tmLeftWhenPaused;
  int32_t l = (int32_t)(tmEnd - millis());
  return l > 0 ? l : 0;
}

static void tmBuild();

static void tmPreset(lv_event_t *e) {
  tmTotal = (uint32_t)(uintptr_t)lv_event_get_user_data(e) * 60000UL;
  tmEnd = millis() + tmTotal;
  tmRunning = true; tmPaused = false; tmFired = false;
  tmBuild();
}

static void tmCancel(lv_event_t *) { tmRunning = tmPaused = tmFired = false; tmBuild(); }

static void tmPause(lv_event_t *) {
  if (tmPaused) { tmEnd = millis() + tmLeftWhenPaused; tmPaused = false; }
  else { tmLeftWhenPaused = tmLeft(); tmPaused = true; }
  lv_label_set_text(lv_obj_get_child(tmPauseBtn, 0), tmPaused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
}

static void tmTimer(lv_timer_t *) {
  if (!tmRunning || !tmArc) return;
  uint32_t l = tmLeft();
  uint32_t s = (l + 999) / 1000;
  lv_label_set_text_fmt(tmLbl, "%lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
  lv_arc_set_value(tmArc, tmTotal ? (int32_t)(l * 1000 / tmTotal) : 0);
}

static lv_obj_t *tmOf;

static void tmBuild() {
  lv_obj_clean(tmScr);
  tmArc = nullptr;
  if (tmFired) {
    lv_obj_set_style_bg_color(tmScr, ORANGE, 0);
    lv_obj_t *l = uiLabel(tmScr, &inter_light_48, lv_color_black(), "0:00");
    lv_obj_align(l, LV_ALIGN_CENTER, 0, -60);
    lv_obj_t *t = uiLabel(tmScr, &lv_font_montserrat_20, lv_color_black(), "Time's up");
    lv_obj_align(t, LV_ALIGN_CENTER, 0, -10);
    lv_obj_t *b = uiButton(tmScr, "Dismiss", lv_color_black(), ORANGE, 200, 64, tmCancel, nullptr);
    lv_obj_align(b, LV_ALIGN_CENTER, 0, 80);
    return;
  }
  lv_obj_set_style_bg_color(tmScr, lv_color_black(), 0);
  title(tmScr, "Timer", ORANGE);
  if (!tmRunning) {
    static const uintptr_t mins[] = {1, 3, 5, 10, 15, 30};
    for (int i = 0; i < 6; i++) {
      char t[8];
      snprintf(t, sizeof t, "%u", (unsigned)mins[i]);
      lv_obj_t *b = uiButton(tmScr, t, PILL, ORANGE, 98, 98, tmPreset, (void *)mins[i]);
      lv_obj_set_style_bg_color(b, DARK, LV_STATE_PRESSED);
      lv_obj_set_style_text_font(lv_obj_get_child(b, 0), &inter_light_34, 0);
      lv_obj_align(b, LV_ALIGN_CENTER, (i % 3 - 1) * 110, i < 3 ? -52 : 58);
    }
    lv_obj_t *m = uiLabel(tmScr, &lv_font_montserrat_14, GREY, "minutes");
    lv_obj_align(m, LV_ALIGN_BOTTOM_MID, 0, -66);
    return;
  }
  tmArc = lv_arc_create(tmScr);            // thin ring that empties as time runs out
  lv_obj_set_size(tmArc, 430, 430);
  lv_obj_center(tmArc);
  lv_arc_set_bg_angles(tmArc, 0, 360);
  lv_arc_set_rotation(tmArc, 270);
  lv_arc_set_range(tmArc, 0, 1000);
  lv_obj_remove_style(tmArc, NULL, LV_PART_KNOB);
  lv_obj_remove_flag(tmArc, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_arc_width(tmArc, 8, LV_PART_MAIN);
  lv_obj_set_style_arc_width(tmArc, 8, LV_PART_INDICATOR);
  lv_obj_set_style_arc_rounded(tmArc, true, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(tmArc, dim(ORANGE), LV_PART_MAIN);
  lv_obj_set_style_arc_color(tmArc, ORANGE, LV_PART_INDICATOR);
  tmLbl = uiLabel(tmScr, &inter_thin_80, lv_color_white(), "");
  lv_obj_align(tmLbl, LV_ALIGN_CENTER, 0, -40);
  tmOf = uiLabel(tmScr, &lv_font_montserrat_16, GREY, "");
  lv_label_set_text_fmt(tmOf, "of %lu min", (unsigned long)(tmTotal / 60000));
  lv_obj_align(tmOf, LV_ALIGN_CENTER, 0, 14);
  lv_obj_t *c = roundBtn(tmScr, LV_SYMBOL_CLOSE, lv_color_white(), 84, tmCancel);
  lv_obj_set_style_bg_color(c, DARK, 0);
  lv_obj_align(c, LV_ALIGN_CENTER, -56, 100);
  tmPauseBtn = roundBtn(tmScr, tmPaused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE, ORANGE, 84, tmPause);
  lv_obj_align(tmPauseBtn, LV_ALIGN_CENTER, 56, 100);
  tmTimer(nullptr);
}

static void tmScrDeleted(lv_event_t *) { tmScr = nullptr; tmArc = nullptr; }

lv_obj_t *appTimer() {
  tmScr = uiScreen();
  lv_obj_add_event_cb(tmScr, tmScrDeleted, LV_EVENT_DELETE, nullptr);
  tmBuild();
  screenTimer(tmScr, tmTimer, 200);
  return tmScr;
}

void uiTimerCheck() {
  if (tmRunning && !tmPaused && (int32_t)(millis() - tmEnd) >= 0) {
    tmRunning = false;
    tmFired = true;
    hwWakeScreen();
    if (tmScr && lv_screen_active() == tmScr) tmBuild();
    else uiOpenApp(appTimer());
  }
}

// ================= Calculator =================
static char calcBuf[24] = "0";
static double calcAcc = 0;
static char calcOp = 0;
static bool calcNew = true;
static lv_obj_t *calcLbl;
struct CalcKey { const char *key, *label; uint8_t kind; };   // kind: 0 digit, 1 function, 2 operator
static const CalcKey CALC_KEYS[5][4] = {
    {{"C", "C", 1}, {"+/-", "+/-", 1}, {"%", "%", 1}, {"/", "\xC3\xB7", 2}},
    {{"7", "7", 0}, {"8", "8", 0}, {"9", "9", 0}, {"x", "\xC3\x97", 2}},
    {{"4", "4", 0}, {"5", "5", 0}, {"6", "6", 0}, {"-", "\xE2\x88\x92", 2}},
    {{"1", "1", 0}, {"2", "2", 0}, {"3", "3", 0}, {"+", "+", 2}},
    {{"0", "0", 0}, {nullptr, nullptr, 0}, {".", ".", 0}, {"=", "=", 2}},   // "0" spans two columns
};

static void calcSet(double v) {
  if (isnan(v) || isinf(v)) strcpy(calcBuf, "Error");
  else snprintf(calcBuf, sizeof calcBuf, "%.10g", v);
}

static double calcApply(double a, char op, double b) {
  switch (op) {
    case '+': return a + b;
    case '-': return a - b;
    case 'x': return a * b;
    case '/': return b == 0 ? NAN : a / b;
  }
  return b;
}

static void calcPress(lv_event_t *e) {
  const char *k = ((const CalcKey *)lv_event_get_user_data(e))->key;
  if (isdigit((unsigned char)k[0])) {
    if (calcNew || !strcmp(calcBuf, "0") || !strcmp(calcBuf, "Error")) { strcpy(calcBuf, k); calcNew = false; }
    else if (strlen(calcBuf) < 12) strcat(calcBuf, k);
  } else if (!strcmp(k, ".")) {
    if (calcNew) { strcpy(calcBuf, "0."); calcNew = false; }
    else if (!strchr(calcBuf, '.')) strcat(calcBuf, ".");
  } else if (!strcmp(k, "C")) {
    strcpy(calcBuf, "0"); calcAcc = 0; calcOp = 0; calcNew = true;
  } else if (!strcmp(k, "+/-")) {
    if (calcBuf[0] == '-') memmove(calcBuf, calcBuf + 1, strlen(calcBuf));
    else if (strcmp(calcBuf, "0") && strlen(calcBuf) < sizeof(calcBuf) - 1) { memmove(calcBuf + 1, calcBuf, strlen(calcBuf) + 1); calcBuf[0] = '-'; }
  } else if (!strcmp(k, "%")) {
    calcSet(atof(calcBuf) / 100);
  } else if (!strcmp(k, "=")) {
    if (calcOp) { calcAcc = calcApply(calcAcc, calcOp, atof(calcBuf)); calcSet(calcAcc); calcOp = 0; calcNew = true; }
  } else {   // operator
    if (calcOp && !calcNew) { calcAcc = calcApply(calcAcc, calcOp, atof(calcBuf)); calcSet(calcAcc); }
    else calcAcc = atof(calcBuf);
    calcOp = k[0];
    calcNew = true;
  }
  lv_label_set_text(calcLbl, calcBuf);
  lv_obj_set_style_text_font(calcLbl, strlen(calcBuf) > 8 ? &inter_light_34 : &inter_light_48, 0);
}

lv_obj_t *appCalculator() {
  lv_obj_t *s = uiScreen();
  calcLbl = uiLabel(s, &inter_light_48, lv_color_white(), calcBuf);
  lv_obj_set_width(calcLbl, 230);
  lv_obj_set_style_text_align(calcLbl, LV_TEXT_ALIGN_RIGHT, 0);
  lv_obj_align(calcLbl, LV_ALIGN_TOP_MID, 0, 50);
  const int D = 56, G = 6, X0 = 233 - (4 * D + 3 * G) / 2, Y0 = 116;
  for (int r = 0; r < 5; r++) {
    for (int c = 0; c < 4; c++) {
      const CalcKey &k = CALC_KEYS[r][c];
      if (!k.key) continue;
      const bool wide = r == 4 && c == 0;
      const lv_color_t bg = k.kind == 2 ? ORANGE : k.kind == 1 ? lv_color_hex(0x5A5A5E) : lv_color_hex(0x333335);
      lv_obj_t *b = uiButton(s, k.label, bg, lv_color_white(), wide ? 2 * D + G : D, D, calcPress, (void *)&k);
      lv_obj_set_style_bg_color(b, lv_color_mix(lv_color_white(), bg, 90), LV_STATE_PRESSED);
      lv_obj_set_style_text_font(lv_obj_get_child(b, 0), k.kind == 1 ? &lv_font_montserrat_20 : &inter_light_34, 0);
      lv_obj_set_pos(b, X0 + c * (D + G), Y0 + r * (D + G));
    }
  }
  return s;
}

// ================= Shared drawing helpers =================
static lv_obj_t *blob(lv_obj_t *p, int x, int y, int w, int h, lv_color_t c) {
  lv_obj_t *o = lv_obj_create(p);
  lv_obj_remove_style_all(o);
  lv_obj_set_pos(o, x, y);
  lv_obj_set_size(o, w, h);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(o, c, 0);
  lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
  lv_obj_remove_flag(o, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  lv_obj_add_flag(o, (lv_obj_flag_t)(LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_EVENT_BUBBLE));
  return o;
}

static lv_obj_t *plainBox(lv_obj_t *p, int w, int h) {
  lv_obj_t *o = lv_obj_create(p);
  lv_obj_remove_style_all(o);
  lv_obj_set_size(o, w, h);
  lv_obj_remove_flag(o, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  lv_obj_add_flag(o, (lv_obj_flag_t)(LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_EVENT_BUBBLE | LV_OBJ_FLAG_SCROLL_CHAIN));
  return o;
}

WxKind wxKind(int c) {
  if (c <= 0) return WX_CLEAR;
  if (c <= 2) return WX_PARTLY;
  if (c == 3) return WX_CLOUDY;
  if (c <= 48) return WX_FOG;
  if (c <= 67 || (c >= 80 && c <= 82)) return WX_RAIN;
  if (c <= 77 || c == 85 || c == 86) return WX_SNOW;
  return WX_STORM;
}

static void cloudShape(lv_obj_t *p, int x, int y, int w, lv_color_t c) {   // ~0.6 w tall
  blob(p, x, y + w * 27 / 100, w, w * 33 / 100, c);
  blob(p, x + w * 12 / 100, y + w * 13 / 100, w * 42 / 100, w * 42 / 100, c);
  blob(p, x + w * 38 / 100, y, w * 50 / 100, w * 50 / 100, c);
}

static void sunShape(lv_obj_t *p, int x, int y, int d) {
  lv_obj_t *glow = blob(p, x - d / 8, y - d / 8, d + d / 4, d + d / 4, lv_color_hex(0xFFD60A));
  lv_obj_set_style_bg_opa(glow, LV_OPA_30, 0);
  blob(p, x, y, d, d, lv_color_hex(0xFFD60A));
}

static void moonShape(lv_obj_t *p, int x, int y, int d) {
  lv_obj_t *a = lv_arc_create(p);
  lv_obj_set_size(a, d, d);
  lv_obj_set_pos(a, x, y);
  lv_obj_remove_style(a, NULL, LV_PART_KNOB);
  lv_obj_remove_flag(a, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(a, LV_OBJ_FLAG_GESTURE_BUBBLE);
  lv_obj_set_style_arc_opa(a, LV_OPA_TRANSP, LV_PART_MAIN);
  lv_obj_set_style_arc_width(a, max(2, d * 26 / 100), LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(a, lv_color_hex(0xE5E5EA), LV_PART_INDICATOR);
  lv_obj_set_style_arc_rounded(a, true, LV_PART_INDICATOR);
  lv_arc_set_bg_angles(a, 0, 360);
  lv_arc_set_angles(a, 75, 285);   // a "C" opening to the right reads as a crescent
}

lv_obj_t *wxIcon(lv_obj_t *p, int code, bool day, int s) {
  lv_obj_t *c = plainBox(p, s, s);
  const WxKind k = wxKind(code);
  const lv_color_t white = lv_color_hex(0xF2F2F7), grey = lv_color_hex(0xC7C7CC), dark = lv_color_hex(0x8E8E93);
  switch (k) {
    case WX_CLEAR:
      if (day) sunShape(c, s * 22 / 100, s * 22 / 100, s * 56 / 100);
      else moonShape(c, s * 18 / 100, s * 18 / 100, s * 64 / 100);
      break;
    case WX_PARTLY:
      if (day) sunShape(c, s * 44 / 100, s * 8 / 100, s * 44 / 100);
      else moonShape(c, s * 44 / 100, s * 4 / 100, s * 48 / 100);
      cloudShape(c, s * 2 / 100, s * 36 / 100, s * 80 / 100, white);
      break;
    case WX_CLOUDY:
      cloudShape(c, s * 5 / 100, s * 20 / 100, s * 90 / 100, grey);
      break;
    case WX_FOG:
      for (int i = 0; i < 3; i++) blob(c, s * (10 + i * 6) / 100, s * (26 + i * 18) / 100, s * (80 - i * 12) / 100, max(2, s / 10), grey);
      break;
    case WX_RAIN:
    case WX_SNOW:
    case WX_STORM: {
      cloudShape(c, s * 8 / 100, s * 6 / 100, s * 84 / 100, k == WX_STORM ? dark : grey);
      for (int i = 0; i < 3; i++) {
        const int x = s * (24 + i * 22) / 100, y = s * 68 / 100;
        if (k == WX_RAIN) blob(c, x, y, max(2, s * 8 / 100), max(4, s * 22 / 100), lv_color_hex(0x64D2FF));
        else if (k == WX_SNOW) blob(c, x, y + s / 20, max(3, s * 12 / 100), max(3, s * 12 / 100), white);
      }
      if (k == WX_STORM) {
        lv_obj_t *l = uiLabel(c, s >= 56 ? &lv_font_montserrat_24 : s >= 32 ? &lv_font_montserrat_16 : &lv_font_montserrat_10,
                              lv_color_hex(0xFFD60A), LV_SYMBOL_CHARGE);
        lv_obj_align(l, LV_ALIGN_BOTTOM_MID, 0, 0);
      }
      break;
    }
  }
  return c;
}

void fmtThousands(char *b, size_t n, uint32_t v) {
  if (v >= 1000000) snprintf(b, n, "%lu,%03lu,%03lu", (unsigned long)(v / 1000000), (unsigned long)(v / 1000 % 1000), (unsigned long)(v % 1000));
  else if (v >= 1000) snprintf(b, n, "%lu,%03lu", (unsigned long)(v / 1000), (unsigned long)(v % 1000));
  else snprintf(b, n, "%lu", (unsigned long)v);
}

void fmtClock(char *b, size_t n, int m) {
  const int h = m / 60 % 24, mm = m % 60;
  if (cfg.h24) snprintf(b, n, "%d:%02d", h, mm);
  else snprintf(b, n, "%d:%02d %s", h % 12 ? h % 12 : 12, mm, h < 12 ? "AM" : "PM");
}

static void fmtHour(char *b, size_t n, int h) {
  if (cfg.h24) snprintf(b, n, "%02d", h);
  else snprintf(b, n, "%d%s", h % 12 ? h % 12 : 12, h < 12 ? "AM" : "PM");
}

lv_color_t tempColor(int f) {
  if (f < 40) return lv_color_hex(0x5AC8FA);
  if (f < 60) return lv_color_hex(0x63E6BE);
  if (f < 75) return lv_color_hex(0xFFD60A);
  if (f < 88) return lv_color_hex(0xFF9F0A);
  return lv_color_hex(0xFF453A);
}

// Rounded tile. On the weather sky it is translucent white, elsewhere the dark pill grey.
static lv_obj_t *tile(lv_obj_t *p, int w, int h, bool onSky) {
  lv_obj_t *c = plainBox(p, w, h);
  lv_obj_set_style_bg_opa(c, onSky ? LV_OPA_20 : LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(c, onSky ? lv_color_white() : PILL, 0);
  lv_obj_set_style_radius(c, 24, 0);
  return c;
}

static void detailTile(lv_obj_t *p, const char *cap, const char *val, bool onSky) {
  lv_obj_t *t = tile(p, 164, 84, onSky);
  lv_obj_t *c = uiLabel(t, &lv_font_montserrat_12, lv_color_white(), cap);
  lv_obj_set_style_text_opa(c, LV_OPA_70, 0);
  lv_obj_set_pos(c, 16, 14);
  lv_obj_t *v = uiLabel(t, &lv_font_montserrat_26, lv_color_white(), val);
  lv_obj_set_pos(v, 16, 38);
}

static lv_obj_t *tileGrid(lv_obj_t *p) {   // two columns of detail tiles
  lv_obj_t *g = plainBox(p, 340, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(g, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_set_style_pad_column(g, 12, 0);
  lv_obj_set_style_pad_row(g, 12, 0);
  return g;
}

static void scrollPage(lv_obj_t *s, int padTop) {   // vertical list, swipe right still goes back
  lv_obj_add_flag(s, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(s, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(s, LV_SCROLLBAR_MODE_OFF);
  lv_obj_set_flex_flow(s, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(s, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_top(s, padTop, 0);
  lv_obj_set_style_pad_bottom(s, 120, 0);
  lv_obj_set_style_pad_row(s, 10, 0);
}

// ================= Weather =================
// Sky-coloured background, big temperature, hourly strip, detail tiles, 5-day list. Fahrenheit.
static const char *WDAY[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static lv_obj_t *wxScr, *wxFoot;
static uint32_t wxShownAt = 0;
static bool wxShownOk = false, wxShownLinked = false;
static uint32_t wxShownAgoMin = 0;

static void skyColors(uint32_t &top, uint32_t &bottom) {
  if (!net.weatherOk) { top = 0x2C2C2E; bottom = 0x000000; return; }
  if (!net.isDay) { top = 0x172447; bottom = 0x000000; return; }
  switch (wxKind(net.wcode)) {
    case WX_CLEAR: case WX_PARTLY: top = 0x2F7BE0; bottom = 0x0B2A5C; break;
    case WX_RAIN: case WX_STORM: top = 0x4A5A70; bottom = 0x0E1218; break;
    case WX_SNOW: top = 0x8496AD; bottom = 0x26303D; break;
    default: top = 0x627285; bottom = 0x1B222B; break;
  }
}

static void wxUpdate(lv_event_t *) { bleAskPhone(NEED_WEATHER); }

// Footer: where the data came from and how old it is, plus a refresh button while the iPhone app is linked.
static void wxBuildFoot() {
  lv_obj_clean(wxFoot);
  wxShownLinked = bleAppLinked();
  wxShownAgoMin = net.weatherOk ? (millis() - net.updatedAt) / 60000 : 0;
  if (net.weatherOk) {
    char a[24], b[48];
    fmtAgo(a, sizeof a, millis() - net.updatedAt);
    snprintf(b, sizeof b, "From iPhone, %s", a);
    lv_obj_t *l = uiLabel(wxFoot, &lv_font_montserrat_14, lv_color_white(), b);
    lv_obj_set_style_text_opa(l, LV_OPA_70, 0);
  }
  if (wxShownLinked) {
    lv_obj_t *b = uiButton(wxFoot, LV_SYMBOL_REFRESH "  Refresh", lv_color_white(), lv_color_white(), 180, 52, wxUpdate, nullptr);
    lv_obj_set_style_bg_opa(b, LV_OPA_20, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_40, LV_STATE_PRESSED);
    lv_obj_set_style_text_font(lv_obj_get_child(b, 0), &lv_font_montserrat_16, 0);
  } else if (net.weatherOk) {
    lv_obj_t *l = uiLabel(wxFoot, &lv_font_montserrat_12, lv_color_white(), bleConnected() ? "Open WatchLink to refresh" : "iPhone not connected");
    lv_obj_set_style_text_opa(l, LV_OPA_50, 0);
  }
}

static void wxBuild() {
  lv_obj_clean(wxScr);
  wxShownAt = net.updatedAt;
  wxShownOk = net.weatherOk;
  uint32_t top, bottom;
  skyColors(top, bottom);
  lv_obj_set_style_bg_color(wxScr, lv_color_hex(top), 0);
  lv_obj_set_style_bg_grad_color(wxScr, lv_color_hex(bottom), 0);
  lv_obj_set_style_bg_grad_dir(wxScr, LV_GRAD_DIR_VER, 0);
  char b[48];

  lv_obj_t *city = uiLabel(wxScr, &lv_font_montserrat_16, lv_color_white(), net.city[0] ? net.city : "Weather");
  lv_label_set_long_mode(city, LV_LABEL_LONG_DOT);
  lv_obj_set_style_max_width(city, 240, 0);

  if (!net.weatherOk) {
    wxIcon(wxScr, 3, true, 96);
    uiLabel(wxScr, &inter_thin_80, lv_color_white(), "--");
    lv_obj_t *m = uiLabel(wxScr, &lv_font_montserrat_16, lv_color_white(),
                          !cfg.bluetooth ? "Bluetooth is off" : !bleConnected() ? "iPhone not connected\nPair the watch in Settings > Bluetooth"
                                                                                : "Open WatchLink on your iPhone\nto get the weather");
    lv_obj_set_style_text_align(m, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_opa(m, LV_OPA_70, 0);
  } else {
    wxIcon(wxScr, net.wcode, net.isDay, 60);
    snprintf(b, sizeof b, "%d°", (int)lroundf(net.temp));
    lv_obj_t *t = uiLabel(wxScr, &inter_thin_80, lv_color_white(), b);
    lv_obj_set_style_translate_x(t, 12, 0);   // the degree sign makes the number look left-heavy
    uiLabel(wxScr, &lv_font_montserrat_20, lv_color_white(), weatherText(net.wcode));
    snprintf(b, sizeof b, "H:%d°   L:%d°", (int)lroundf(net.tmax), (int)lroundf(net.tmin));
    uiLabel(wxScr, &lv_font_montserrat_16, lv_color_white(), b);

    // Hourly strip: now + next 5 hours
    if (net.nHours > 0) {
      lv_obj_t *h = tile(wxScr, 340, 112, true);
      lv_obj_set_flex_flow(h, LV_FLEX_FLOW_ROW);
      lv_obj_set_flex_align(h, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
      for (int i = 0; i < min(6, net.nHours); i++) {
        lv_obj_t *col = plainBox(h, 50, 96);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(col, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        if (i == 0) strcpy(b, "Now");
        else fmtHour(b, sizeof b, net.hours[i].hour);
        lv_obj_t *hl = uiLabel(col, &lv_font_montserrat_12, lv_color_white(), b);
        lv_obj_set_style_text_opa(hl, LV_OPA_80, 0);
        const bool day = net.sunrise < 0 || (net.hours[i].hour * 60 >= net.sunrise && net.hours[i].hour * 60 < net.sunset);
        wxIcon(col, net.hours[i].code, day, 30);
        snprintf(b, sizeof b, "%d°", net.hours[i].temp);
        uiLabel(col, &lv_font_montserrat_16, lv_color_white(), b);
      }
    }

    // Details
    lv_obj_t *g = tileGrid(wxScr);
    snprintf(b, sizeof b, "%d°", (int)lroundf(net.feels));
    detailTile(g, "FEELS LIKE", b, true);
    snprintf(b, sizeof b, "%d%%", net.humidity);
    detailTile(g, "HUMIDITY", b, true);
    snprintf(b, sizeof b, "%d mph", (int)lroundf(net.wind));
    detailTile(g, "WIND", b, true);
    snprintf(b, sizeof b, "%d", (int)lroundf(net.uv));
    detailTile(g, "UV INDEX", b, true);
    snprintf(b, sizeof b, "%d%%", net.rainPct);
    detailTile(g, "CHANCE OF RAIN", b, true);
    struct tm now;
    const int nowMin = clockNow(now) ? now.tm_hour * 60 + now.tm_min : 0;
    const bool beforeSunset = net.sunrise >= 0 && nowMin >= net.sunrise && nowMin < net.sunset;
    if (net.sunrise >= 0) {
      fmtClock(b, sizeof b, beforeSunset ? net.sunset : net.sunrise);
      detailTile(g, beforeSunset ? "SUNSET" : "SUNRISE", b, true);
    }

    // 5-day forecast with Apple-style temperature range bars
    if (net.nDays > 0) {
      int wmin = 999, wmax = -999;
      for (int i = 0; i < net.nDays; i++) { wmin = min<int>(wmin, net.days[i].lo); wmax = max<int>(wmax, net.days[i].hi); }
      const int range = max(1, wmax - wmin), BAR = 92;
      lv_obj_t *d = tile(wxScr, 340, net.nDays * 46 + 16, true);
      for (int i = 0; i < net.nDays; i++) {
        const auto &dy = net.days[i];
        const int y = 8 + i * 46;
        lv_obj_t *n = uiLabel(d, &lv_font_montserrat_16, lv_color_white(), i == 0 ? "Today" : WDAY[dy.wday % 7]);
        lv_obj_set_pos(n, 20, y + 13);
        lv_obj_t *ic = wxIcon(d, dy.code, true, 28);
        lv_obj_set_pos(ic, 88, y + 9);
        snprintf(b, sizeof b, "%d°", dy.lo);
        lv_obj_t *lo = uiLabel(d, &lv_font_montserrat_16, lv_color_white(), b);
        lv_obj_set_style_text_opa(lo, LV_OPA_60, 0);
        lv_obj_set_width(lo, 44);
        lv_obj_set_style_text_align(lo, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_pos(lo, 124, y + 13);
        lv_obj_t *track = blob(d, 178, y + 20, BAR, 6, lv_color_black());
        lv_obj_set_style_bg_opa(track, LV_OPA_30, 0);
        const int x0 = (dy.lo - wmin) * BAR / range, w = max(8, (dy.hi - dy.lo) * BAR / range);
        lv_obj_t *seg = blob(track, min(x0, BAR - w), 0, w, 6, tempColor(dy.lo));
        lv_obj_set_style_bg_grad_color(seg, tempColor(dy.hi), 0);
        lv_obj_set_style_bg_grad_dir(seg, LV_GRAD_DIR_HOR, 0);
        snprintf(b, sizeof b, "%d°", dy.hi);
        lv_obj_t *hi = uiLabel(d, &lv_font_montserrat_16, lv_color_white(), b);
        lv_obj_set_pos(hi, 282, y + 13);
      }
    }
  }
  wxFoot = plainBox(wxScr, 300, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(wxFoot, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(wxFoot, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_row(wxFoot, 8, 0);
  wxBuildFoot();
}

static void wxTimer(lv_timer_t *) {
  if (net.updatedAt != wxShownAt || net.weatherOk != wxShownOk) wxBuild();
  else if (bleAppLinked() != wxShownLinked || (net.weatherOk && (millis() - net.updatedAt) / 60000 != wxShownAgoMin)) wxBuildFoot();
}

static void wxDeleted(lv_event_t *) { wxScr = nullptr; }

lv_obj_t *appWeather() {
  wxScr = uiScreen();
  scrollPage(wxScr, 40);
  bleAskPhoneIfStale(NEED_WEATHER);   // data older than 15 min (or none): ask the iPhone app for a fresh packet
  lv_obj_add_event_cb(wxScr, wxDeleted, LV_EVENT_DELETE, nullptr);
  wxBuild();
  screenTimer(wxScr, wxTimer, 500);
  return wxScr;
}

// ================= Steps =================
// Activity-style ring towards the daily goal, then distance, calories and an hourly chart.
static const lv_color_t LIME = lv_color_hex(0x9BE22D);
static lv_obj_t *spArc, *spCount, *spGoal, *spSub, *spBars[24], *spDist, *spCal, *spBest;
static const uint16_t GOALS[] = {5000, 6000, 8000, 10000, 12000, 15000};

static void spRefresh(lv_timer_t *) {
  char b[40], c[24];
  const uint32_t st = hw.steps;
  fmtThousands(b, sizeof b, st);
  lv_label_set_text(spCount, b);
  fmtThousands(c, sizeof c, cfg.stepGoal);
  snprintf(b, sizeof b, "of %s", c);
  lv_label_set_text(spGoal, b);
  const uint32_t pct = st * 100 / max<uint16_t>(1, cfg.stepGoal);
  lv_arc_set_value(spArc, min<uint32_t>(pct, 100));
  if (pct >= 100) lv_label_set_text(spSub, "Goal reached");
  else lv_label_set_text_fmt(spSub, "%lu%%", (unsigned long)pct);
  const float miles = st * 0.000473f;   // ~2.5 ft average stride
  snprintf(b, sizeof b, "%.1f mi", miles);
  lv_label_set_text(spDist, b);
  snprintf(b, sizeof b, "%lu cal", (unsigned long)(st * 4 / 100));   // ~0.04 kcal per step
  lv_label_set_text(spCal, b);
  uint16_t mx = 1, best = 0;
  for (int h = 0; h < 24; h++) if (hw.stepsHour[h] > mx) { mx = hw.stepsHour[h]; best = h; }
  for (int h = 0; h < 24; h++) {
    const int ht = hw.stepsHour[h] ? max(4, (int)hw.stepsHour[h] * 96 / mx) : 3;
    lv_obj_set_height(spBars[h], ht);
    lv_obj_set_style_bg_color(spBars[h], hw.stepsHour[h] ? LIME : DARK, 0);
  }
  if (mx > 1) { char hb[12]; snprintf(hb, sizeof hb, "%d%s", best % 12 ? best % 12 : 12, best < 12 ? " AM" : " PM"); lv_label_set_text(spBest, hb); }
  else lv_label_set_text(spBest, "--");
}

static void spGoalTap(lv_event_t *) {
  int i = 0;
  while (i < 6 && GOALS[i] <= cfg.stepGoal) i++;
  cfg.stepGoal = GOALS[i % 6];
  cfgSave();
  spRefresh(nullptr);
}

lv_obj_t *appSteps() {
  lv_obj_t *s = uiScreen();
  scrollPage(s, 0);
  lv_obj_set_style_pad_row(s, 12, 0);

  lv_obj_t *page = plainBox(s, 466, 466);   // first screenful: the ring
  lv_obj_add_flag(page, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(page, spGoalTap, LV_EVENT_CLICKED, nullptr);
  spArc = lv_arc_create(page);
  lv_obj_set_size(spArc, 392, 392);
  lv_obj_center(spArc);
  lv_arc_set_bg_angles(spArc, 0, 360);
  lv_arc_set_rotation(spArc, 270);
  lv_arc_set_range(spArc, 0, 100);
  lv_obj_remove_style(spArc, NULL, LV_PART_KNOB);
  lv_obj_remove_flag(spArc, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_flag(spArc, (lv_obj_flag_t)(LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_EVENT_BUBBLE));
  lv_obj_set_style_arc_width(spArc, 34, LV_PART_MAIN);
  lv_obj_set_style_arc_width(spArc, 34, LV_PART_INDICATOR);
  lv_obj_set_style_arc_rounded(spArc, true, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(spArc, lv_color_mix(LIME, lv_color_black(), 60), LV_PART_MAIN);
  lv_obj_set_style_arc_color(spArc, LIME, LV_PART_INDICATOR);
  lv_obj_t *cap = uiLabel(page, &lv_font_montserrat_16, LIME, "STEPS");
  lv_obj_align(cap, LV_ALIGN_CENTER, 0, -74);
  spCount = uiLabel(page, &inter_light_48, lv_color_white(), "");
  lv_obj_align(spCount, LV_ALIGN_CENTER, 0, -22);
  spGoal = uiLabel(page, &lv_font_montserrat_16, GREY, "");
  lv_obj_align(spGoal, LV_ALIGN_CENTER, 0, 28);
  spSub = uiLabel(page, &lv_font_montserrat_20, LIME, "");
  lv_obj_align(spSub, LV_ALIGN_CENTER, 0, 70);

  lv_obj_t *g = tileGrid(s);
  detailTile(g, "DISTANCE", "", false);
  spDist = lv_obj_get_child(lv_obj_get_child(g, 0), 1);
  detailTile(g, "ACTIVE ENERGY", "", false);
  spCal = lv_obj_get_child(lv_obj_get_child(g, 1), 1);

  lv_obj_t *chart = tile(s, 340, 196, false);
  lv_obj_t *ct = uiLabel(chart, &lv_font_montserrat_12, GREY, "TODAY BY HOUR");
  lv_obj_set_pos(ct, 20, 16);
  spBest = uiLabel(chart, &lv_font_montserrat_12, LIME, "");
  lv_obj_align(spBest, LV_ALIGN_TOP_RIGHT, -20, 16);
  for (int h = 0; h < 24; h++) {
    spBars[h] = blob(chart, 22 + h * 12, 0, 8, 3, DARK);
    lv_obj_set_style_radius(spBars[h], 3, 0);
    lv_obj_set_align(spBars[h], LV_ALIGN_BOTTOM_LEFT);
    lv_obj_set_pos(spBars[h], 22 + h * 12, -40);
  }
  static const char *axis12[] = {"12A", "6A", "12P", "6P"}, *axis24[] = {"0", "6", "12", "18"};
  for (int i = 0; i < 4; i++) {
    lv_obj_t *l = uiLabel(chart, &lv_font_montserrat_12, GREY, cfg.h24 ? axis24[i] : axis12[i]);
    lv_obj_set_align(l, LV_ALIGN_BOTTOM_LEFT);
    lv_obj_set_pos(l, 20 + i * 72, -16);
  }
  lv_obj_t *hint = uiLabel(s, &lv_font_montserrat_12, GREY, "Tap the ring to change your goal");
  lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);

  spRefresh(nullptr);
  screenTimer(s, spRefresh, 1000);
  return s;
}

// ================= Flashlight =================
static void flTap(lv_event_t *) { uiBackToGrid(); }
static void flDeleted(lv_event_t *) { hwSetBrightness(cfg.brightness); hwKeepAwake(false); }

lv_obj_t *appFlashlight() {
  lv_obj_t *s = uiScreen();
  lv_obj_set_style_bg_color(s, lv_color_white(), 0);
  lv_obj_add_event_cb(s, flTap, LV_EVENT_CLICKED, nullptr);
  lv_obj_add_event_cb(s, flDeleted, LV_EVENT_DELETE, nullptr);
  lv_obj_set_style_bg_color(s, lv_color_hex(0xF2F2F7), 0);
  lv_obj_t *l = uiLabel(s, &lv_font_montserrat_14, lv_color_hex(0x8E8E93), "Tap to turn off");
  lv_obj_center(l);
  hwKeepAwake(true);
  hwSetBrightness(255);
  return s;
}

// ================= Notifications =================
// The app grid entry opens the same Notification Center as the swipe down on the face (notif.cpp).
lv_obj_t *appNotifications() { return notifCenterScreen(); }

// ================= Music (Apple Media Service) =================
// What the iPhone is playing (Music, Spotify, a podcast, a video...), with transport and volume buttons. All of it
// comes from ble.cpp over AMS; the watch needs no app on the phone. Text is filtered to the Inter notification fonts there (same as notifications).
static const lv_color_t PINK = lv_color_hex(0xFA2D48);
static lv_obj_t *muScr, *muBarFill, *muPos, *muLeft, *muPlayBtn, *muVolLbl, *muBar;
static bool muShownShow = false;
static uint32_t muShownSig = 0;
static int muShownEmpty = -1;
static bool muShownPlaying = false;

static uint32_t muSignature(const MusicState &m) {   // changes when the text or the length changes: rebuild then
  uint32_t h = m.durationS * 2654435761u;
  for (const char *p : {m.player, m.title, m.artist}) for (; *p; p++) h = h * 31 + (uint8_t)*p;
  return h;
}
static void fmtMmSs(char *b, size_t n, int sec) {
  if (sec < 0) sec = 0;
  if (sec >= 3600) snprintf(b, n, "%d:%02d:%02d", sec / 3600, sec / 60 % 60, sec % 60);
  else snprintf(b, n, "%d:%02d", sec / 60, sec % 60);
}
static void muCmd(lv_event_t *e) { musicCommand((MusicCmd)(uintptr_t)lv_event_get_user_data(e)); }
static lv_obj_t *muBtn(const char *sym, lv_color_t fg, int d, MusicCmd cmd, int x, int y, const lv_font_t *f) {
  lv_obj_t *b = uiButton(muScr, sym, DARK, fg, d, d, muCmd, (void *)(uintptr_t)cmd);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x48484A), LV_STATE_PRESSED);
  lv_obj_set_style_text_font(lv_obj_get_child(b, 0), f, 0);
  lv_obj_align(b, LV_ALIGN_CENTER, x, y);
  return b;
}
static const char *muEmptyText(int &why) {
  why = !cfg.bluetooth ? 0 : !bleConnected() ? 1 : !musicState().linked ? 2 : 3;
  static const char *T[] = {"Bluetooth is off", "iPhone not connected", "Music control starts a moment\nafter the iPhone connects", "Play something on your iPhone"};
  return T[why];
}

static void muBuild() {
  lv_obj_clean(muScr);
  const MusicState &m = musicState();
  muShownShow = m.linked && m.known;
  muShownSig = muSignature(m);
  muShownPlaying = m.playing;
  muShownEmpty = -1;
  if (!muShownShow) {
    lv_obj_t *ic = uiLabel(muScr, &lv_font_montserrat_28, PINK, LV_SYMBOL_AUDIO);
    lv_obj_align(ic, LV_ALIGN_CENTER, 0, -70);
    lv_obj_t *t = uiLabel(muScr, &lv_font_montserrat_20, lv_color_white(), muEmptyText(muShownEmpty));
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(t, 330);
    lv_obj_align(t, LV_ALIGN_CENTER, 0, -10);
    return;
  }
  lv_obj_t *pl = uiLabel(muScr, &lv_font_montserrat_16, PINK, m.player[0] ? m.player : "Now Playing");
  lv_label_set_long_mode(pl, LV_LABEL_LONG_DOT);
  lv_obj_set_width(pl, 220);
  lv_obj_set_style_text_align(pl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(pl, LV_ALIGN_TOP_MID, 0, 46);
  lv_obj_t *t = uiLabel(muScr, &lv_font_montserrat_26, lv_color_white(), m.title[0] ? m.title : "Not playing");
  lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
  lv_obj_set_size(t, 340, 64);
  lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(t, LV_ALIGN_CENTER, 0, -112);
  lv_obj_t *ar = uiLabel(muScr, &lv_font_montserrat_20, GREY, m.artist);
  lv_label_set_long_mode(ar, LV_LABEL_LONG_DOT);
  lv_obj_set_width(ar, 320);
  lv_obj_set_style_text_align(ar, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(ar, LV_ALIGN_CENTER, 0, -58);

  muBar = blob(muScr, 0, 0, 300, 6, DARK);
  lv_obj_align(muBar, LV_ALIGN_CENTER, 0, -14);
  muBarFill = blob(muBar, 0, 0, 0, 6, PINK);
  muPos = uiLabel(muScr, &lv_font_montserrat_12, GREY, "");
  lv_obj_align(muPos, LV_ALIGN_CENTER, -118, 6);
  muLeft = uiLabel(muScr, &lv_font_montserrat_12, GREY, "");
  lv_obj_align(muLeft, LV_ALIGN_CENTER, 118, 6);
  if (!m.durationS) { lv_obj_add_flag(muBar, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(muPos, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(muLeft, LV_OBJ_FLAG_HIDDEN); }

  muBtn(LV_SYMBOL_PREV, lv_color_white(), 76, MC_PREV, -94, 64, &lv_font_montserrat_20);
  muPlayBtn = muBtn(m.playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY, PINK, 92, MC_TOGGLE, 0, 64, &lv_font_montserrat_28);
  muBtn(LV_SYMBOL_NEXT, lv_color_white(), 76, MC_NEXT, 94, 64, &lv_font_montserrat_20);
  muBtn(LV_SYMBOL_MINUS, lv_color_white(), 56, MC_VOL_DOWN, -90, 158, &lv_font_montserrat_16);
  muVolLbl = uiLabel(muScr, &lv_font_montserrat_16, GREY, "");
  lv_obj_align(muVolLbl, LV_ALIGN_CENTER, 0, 158);
  muBtn(LV_SYMBOL_PLUS, lv_color_white(), 56, MC_VOL_UP, 90, 158, &lv_font_montserrat_16);
}

static void muTick(lv_timer_t *) {
  const MusicState &m = musicState();
  int why = -1;
  if (!(m.linked && m.known)) muEmptyText(why);
  if (((m.linked && m.known) != muShownShow) || muSignature(m) != muShownSig || (!muShownShow && why != muShownEmpty)) { muBuild(); }
  if (!muShownShow) return;
  if (m.playing != muShownPlaying) {
    muShownPlaying = m.playing;
    lv_label_set_text(lv_obj_get_child(muPlayBtn, 0), m.playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
  }
  if (m.durationS) {
    const float el = musicElapsed();
    lv_obj_set_width(muBarFill, (int)(300 * min(1.0f, el / m.durationS)));
    char a[16], b[16];
    fmtMmSs(a, sizeof a, (int)el);
    fmtMmSs(b + 1, sizeof b - 1, (int)m.durationS - (int)el);
    b[0] = '-';
    lv_label_set_text(muPos, a);
    lv_label_set_text(muLeft, b);
  }
  if (m.volume >= 0) lv_label_set_text_fmt(muVolLbl, LV_SYMBOL_VOLUME_MID " %d%%", m.volume);
  else lv_label_set_text(muVolLbl, LV_SYMBOL_VOLUME_MID);
}
static void muDeleted(lv_event_t *) { muScr = nullptr; }

lv_obj_t *appMusic() {
  muScr = uiScreen();
  lv_obj_add_event_cb(muScr, muDeleted, LV_EVENT_DELETE, nullptr);
  muBuild();
  muTick(nullptr);
  screenTimer(muScr, muTick, 500);
  return muScr;
}

// ================= Calendar =================
// Today's and tomorrow's events sent by the WatchLink app (characteristic 08), refreshed by "need" events.
static lv_obj_t *caScr;
static uint32_t caShownUpd = 0;
static int caShownN = -1, caShownWhy = -1;

static int64_t caLocalDay(uint32_t utc) { return ((int64_t)utc + net.utcOffset) / 86400; }
static int caLocalMin(uint32_t utc) { return (int)((((int64_t)utc + net.utcOffset) % 86400 + 86400) % 86400 / 60); }

static void caBuild() {
  lv_obj_clean(caScr);
  caShownUpd = calUpdatedAt();
  caShownN = calCount();
  caShownWhy = !cfg.bluetooth ? 0 : !bleConnected() ? 1 : 2;
  uiLabel(caScr, &lv_font_montserrat_16, GREY, "Calendar");
  if (!calKnown() || caShownN == 0) {
    lv_obj_t *l = uiLabel(caScr, &lv_font_montserrat_20, lv_color_white(), calKnown() ? "No more events" : "Open WatchLink on your iPhone");
    lv_obj_set_width(l, 320);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(l, 56, 0);
    lv_obj_t *h = uiLabel(caScr, &lv_font_montserrat_14, GREY,
                          calKnown() ? "today or tomorrow" : caShownWhy == 0 ? "Bluetooth is off" : caShownWhy == 1 ? "iPhone not connected" : "to see your events");
    lv_obj_set_style_text_align(h, LV_TEXT_ALIGN_CENTER, 0);
    return;
  }
  const time_t nowT = time(nullptr);
  const int64_t today = caLocalDay((uint32_t)nowT);
  int lastDay = -1;
  for (int i = 0; i < caShownN; i++) {
    const CalEvent *e = calAt(i);
    if (!e) break;
    const int day = (int)constrain(caLocalDay(e->start) - today, 0, 1);   // an all-day event that began yesterday still counts as today
    if (day != lastDay) {
      lastDay = day;
      lv_obj_t *hd = uiLabel(caScr, &lv_font_montserrat_12, GREY, day == 0 ? "TODAY" : "TOMORROW");
      lv_obj_set_style_pad_top(hd, i ? 8 : 4, 0);
    }
    lv_obj_t *r = lv_obj_create(caScr);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, 330, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(r, PILL, 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(r, 24, 0);
    lv_obj_set_style_pad_all(r, 14, 0);
    lv_obj_set_style_pad_row(r, 3, 0);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(r, (lv_obj_flag_t)(LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_SCROLL_CHAIN));
    lv_obj_remove_flag(r, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    char tm[48], a[12], b[12];
    const bool now = nowT >= (time_t)e->start && nowT < (time_t)e->end;
    if (e->allDay) snprintf(tm, sizeof tm, "All day");
    else {
      fmtClock(a, sizeof a, caLocalMin(e->start));
      fmtClock(b, sizeof b, caLocalMin(e->end));
      snprintf(tm, sizeof tm, "%s - %s", a, b);
    }
    if (now && !e->allDay) strlcat(tm, "   Now", sizeof tm);
    uiLabel(r, &lv_font_montserrat_14, now ? GREEN : RED, tm);
    lv_obj_t *t = uiLabel(r, &lv_font_montserrat_20, lv_color_white(), e->title[0] ? e->title : "(no title)");
    lv_obj_set_width(t, 302);
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    if (e->loc[0]) {
      char lc[40];
      snprintf(lc, sizeof lc, LV_SYMBOL_GPS " %s", e->loc);
      lv_obj_t *l = uiLabel(r, &lv_font_montserrat_14, GREY, lc);
      lv_obj_set_width(l, 302);
      lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    }
  }
}
static void caTimer(lv_timer_t *) {
  const int why = !cfg.bluetooth ? 0 : !bleConnected() ? 1 : 2;
  if (calUpdatedAt() != caShownUpd || calCount() != caShownN || (!calKnown() && why != caShownWhy)) caBuild();
}
static void caDeleted(lv_event_t *) { caScr = nullptr; }

lv_obj_t *appCalendar() {
  caScr = uiScreen();
  scrollPage(caScr, 48);
  lv_obj_add_event_cb(caScr, caDeleted, LV_EVENT_DELETE, nullptr);
  bleAskPhoneIfStale(NEED_CALENDAR);
  caBuild();
  screenTimer(caScr, caTimer, 1000);
  return caScr;
}

// ================= Settings =================
// A list of dark pills. Tapping a pill cycles its value, like a watch: no tiny sliders.
static const uint16_t TIMEOUTS[] = {10, 15, 30, 60};
static const uint8_t LEVELS[] = {64, 128, 191, 255};   // 25/50/75/100 %

struct StRow { lv_obj_t *value; };
static StRow stBright, stTimeoutRow, stGoalRow, stCalRow, stBtRow;
static const char *stBtMsg = nullptr;
static uint32_t stBtMsgUntil = 0;
static const char *stCalMsg = nullptr;   // short refusal text shown in the Battery test row
static uint32_t stCalMsgUntil = 0;

static void stShow() {
  lv_label_set_text_fmt(stBright.value, "%d%%", (cfg.brightness * 100 + 127) / 255);
  lv_label_set_text_fmt(stTimeoutRow.value, "%u s", (unsigned)cfg.screenTimeoutS);
  char b[16];
  fmtThousands(b, sizeof b, cfg.stepGoal);
  lv_label_set_text(stGoalRow.value, b);
  if (stBtMsg && millis() < stBtMsgUntil) lv_label_set_text(stBtRow.value, stBtMsg);
  else lv_label_set_text(stBtRow.value, !cfg.bluetooth ? "Off" : bleBondCount() ? "Paired" : "None");
  if (calActive()) lv_label_set_text_fmt(stCalRow.value, "On %lu min", (unsigned long)calRecords());
  else if (stCalMsg && millis() < stCalMsgUntil) lv_label_set_text(stCalRow.value, stCalMsg);
  else lv_label_set_text(stCalRow.value, "Off");
}
static void stTimer(lv_timer_t *) { stShow(); }
// Battery test: tap to start (off USB only), tap again to stop. The test also ends with the power key or on USB.
static void stCal(lv_event_t *) {
  if (calActive()) { calStop("settings"); stCalMsg = nullptr; stShow(); return; }
  const CalStart r = calStart();
  if (r == CAL_OK) { uiBackToFace(); return; }   // run it on the normal face
  stCalMsg = r == CAL_ON_USB ? "Unplug USB" : r == CAL_NO_BATT ? "No battery" : "Flash error";
  stCalMsgUntil = millis() + 3000;
  stShow();
}
static void stGoal(lv_event_t *) {
  static const uint16_t g[] = {5000, 6000, 8000, 10000, 12000, 15000};
  int i = 0;
  while (i < 6 && g[i] <= cfg.stepGoal) i++;
  cfg.stepGoal = g[i % 6];
  cfgSave();
  stShow();
}
static void stBrightness(lv_event_t *) {
  int i = 0;
  while (i < 4 && LEVELS[i] <= cfg.brightness) i++;
  cfg.brightness = LEVELS[i % 4];
  hwSetBrightness(cfg.brightness);
  cfgSave();
  stShow();
}
static void stTimeout(lv_event_t *) {
  int i = 0;
  while (i < 4 && TIMEOUTS[i] <= cfg.screenTimeoutS) i++;
  cfg.screenTimeoutS = TIMEOUTS[i % 4];
  cfgSave();
  stShow();
}
static void st24h(lv_event_t *e) {
  cfg.h24 = lv_obj_has_state((lv_obj_t *)lv_event_get_target(e), LV_STATE_CHECKED);
  cfgSave();
}
static void stBt(lv_event_t *e) {
  cfg.bluetooth = lv_obj_has_state((lv_obj_t *)lv_event_get_target(e), LV_STATE_CHECKED);
  cfgSave();
  bleSetEnabled(cfg.bluetooth);
  stShow();
}
static void stBtForget(lv_event_t *) {
  bleForget();
  stBtMsg = "Forgotten";
  stBtMsgUntil = millis() + 3000;
  stShow();
}

static lv_obj_t *pill(lv_obj_t *p, const char *name, lv_event_cb_t cb, lv_obj_t **valueOut, const char *value = "") {
  lv_obj_t *r = lv_button_create(p);
  lv_obj_set_size(r, 330, 64);
  lv_obj_set_style_radius(r, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(r, PILL, 0);
  lv_obj_set_style_bg_color(r, DARK, LV_STATE_PRESSED);
  lv_obj_set_style_shadow_width(r, 0, 0);
  lv_obj_set_style_pad_hor(r, 26, 0);
  lv_obj_add_flag(r, (lv_obj_flag_t)(LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_SCROLL_CHAIN));
  lv_obj_t *n = uiLabel(r, &lv_font_montserrat_20, lv_color_white(), name);
  lv_obj_align(n, LV_ALIGN_LEFT_MID, 0, 0);
  if (valueOut) {
    *valueOut = uiLabel(r, &lv_font_montserrat_20, GREY, value);
    lv_obj_align(*valueOut, LV_ALIGN_RIGHT_MID, 0, 0);
  }
  if (cb) lv_obj_add_event_cb(r, cb, LV_EVENT_CLICKED, nullptr);
  return r;
}

lv_obj_t *appSettings() {
  lv_obj_t *s = uiScreen();
  lv_obj_add_flag(s, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(s, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(s, LV_SCROLLBAR_MODE_OFF);
  lv_obj_set_flex_flow(s, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(s, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_top(s, 48, 0);
  lv_obj_set_style_pad_bottom(s, 110, 0);
  lv_obj_set_style_pad_row(s, 10, 0);

  uiLabel(s, &lv_font_montserrat_16, GREY, "Settings");
  pill(s, "Brightness", stBrightness, &stBright.value);
  pill(s, "Screen off", stTimeout, &stTimeoutRow.value);
  pill(s, "Step goal", stGoal, &stGoalRow.value);
  lv_obj_t *r = pill(s, "24-hour time", nullptr, nullptr);
  lv_obj_remove_flag(r, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_t *sw = lv_switch_create(r);
  lv_obj_set_size(sw, 58, 34);
  lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(sw, DARK, LV_PART_MAIN);
  lv_obj_set_style_bg_color(sw, GREEN, LV_PART_INDICATOR | LV_STATE_CHECKED);
  if (cfg.h24) lv_obj_add_state(sw, LV_STATE_CHECKED);
  lv_obj_add_event_cb(sw, st24h, LV_EVENT_VALUE_CHANGED, nullptr);
  pill(s, "Battery test", stCal, &stCalRow.value);
  lv_obj_t *br = pill(s, "Bluetooth", nullptr, nullptr);
  lv_obj_remove_flag(br, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_t *bsw = lv_switch_create(br);
  lv_obj_set_size(bsw, 58, 34);
  lv_obj_align(bsw, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(bsw, DARK, LV_PART_MAIN);
  lv_obj_set_style_bg_color(bsw, GREEN, LV_PART_INDICATOR | LV_STATE_CHECKED);
  if (cfg.bluetooth) lv_obj_add_state(bsw, LV_STATE_CHECKED);
  lv_obj_add_event_cb(bsw, stBt, LV_EVENT_VALUE_CHANGED, nullptr);
  pill(s, "Forget iPhone", stBtForget, &stBtRow.value);
  stShow();
  screenTimer(s, stTimer, 1000);

  lv_obj_t *ab = uiLabel(s, &lv_font_montserrat_12, GREY, "Version " FW_VERSION);
  lv_obj_set_style_pad_top(ab, 12, 0);
  return s;
}

// ================= Motion test (animation smoothness) =================
static void animArc(void *obj, int32_t v) { lv_arc_set_value((lv_obj_t *)obj, v); }
static void animOrbit(void *obj, int32_t deg) {
  float r = deg * 3.14159265f / 1800.0f;   // deg is tenths of a degree
  lv_obj_set_pos((lv_obj_t *)obj, 233 - 14 + (int)(196 * cosf(r)), 233 - 14 + (int)(196 * sinf(r)));
}

lv_obj_t *appMotion() {
  lv_obj_t *s = uiScreen();
  const uint32_t colors[] = {0xFA114F, 0x92E82A, 0x1EEAEF};
  const int sizes[] = {330, 256, 182};
  for (int i = 0; i < 3; i++) {
    lv_obj_t *a = lv_arc_create(s);
    lv_obj_set_size(a, sizes[i], sizes[i]);
    lv_obj_center(a);
    lv_arc_set_bg_angles(a, 0, 360);
    lv_arc_set_rotation(a, 270);
    lv_arc_set_range(a, 0, 1000);
    lv_obj_remove_style(a, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(a, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(a, 30, LV_PART_MAIN);
    lv_obj_set_style_arc_width(a, 30, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(a, lv_color_hex(colors[i]), LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(a, lv_color_mix(lv_color_hex(colors[i]), lv_color_black(), 55), LV_PART_MAIN);
    lv_anim_t an;
    lv_anim_init(&an);
    lv_anim_set_var(&an, a);
    lv_anim_set_exec_cb(&an, animArc);
    lv_anim_set_values(&an, 0, 1000);
    lv_anim_set_duration(&an, 1400 + i * 250);
    lv_anim_set_playback_duration(&an, 1400 + i * 250);
    lv_anim_set_path_cb(&an, lv_anim_path_ease_in_out);
    lv_anim_set_repeat_count(&an, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&an);
  }
  lv_obj_t *dot = lv_obj_create(s);
  lv_obj_set_size(dot, 28, 28);
  lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(dot, lv_color_white(), 0);
  lv_obj_set_style_border_width(dot, 0, 0);
  lv_obj_remove_flag(dot, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  lv_anim_t ad;
  lv_anim_init(&ad);
  lv_anim_set_var(&ad, dot);
  lv_anim_set_exec_cb(&ad, animOrbit);
  lv_anim_set_values(&ad, 0, 3600);
  lv_anim_set_duration(&ad, 2000);
  lv_anim_set_repeat_count(&ad, LV_ANIM_REPEAT_INFINITE);
  lv_anim_start(&ad);
  return s;   // LVGL deletes these animations together with their objects
}

void appsTick() {}
