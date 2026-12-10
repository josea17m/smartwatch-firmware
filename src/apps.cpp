// Built-in apps. State that must survive leaving the app (stopwatch, timer) is global.
#include "apps.h"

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

// ================= Weather =================
static lv_obj_t *wxCity, *wxTemp, *wxDesc, *wxHL, *wxStatus;

static void wxTimer(lv_timer_t *) {
  lv_label_set_text(wxCity, net.city[0] ? net.city : "No city set");
  if (net.weatherOk) {
    char b[48];
    snprintf(b, sizeof b, "%d°", (int)lroundf(net.temp));
    lv_label_set_text(wxTemp, b);
    lv_label_set_text(wxDesc, weatherText(net.wcode));
    snprintf(b, sizeof b, "H %d°   L %d°", (int)lroundf(net.tmax), (int)lroundf(net.tmin));
    lv_label_set_text(wxHL, b);
  } else {
    lv_label_set_text(wxTemp, "--");
    lv_label_set_text(wxDesc, net.ssid[0] ? "Not loaded yet" : "Set up Wi-Fi first");
    lv_label_set_text(wxHL, "");
  }
  lv_label_set_text(wxStatus, net.status);
}

static void wxUpdate(lv_event_t *) { netRequestSync(); }

lv_obj_t *appWeather() {
  lv_obj_t *s = uiScreen();
  wxCity = uiLabel(s, &lv_font_montserrat_16, BLUE, "");
  lv_obj_align(wxCity, LV_ALIGN_TOP_MID, 0, 52);
  wxTemp = uiLabel(s, &inter_thin_80, lv_color_white(), "");
  lv_obj_align(wxTemp, LV_ALIGN_CENTER, 12, -60);   // the degree sign makes it look left-heavy
  wxDesc = uiLabel(s, &lv_font_montserrat_20, lv_color_white(), "");
  lv_obj_align(wxDesc, LV_ALIGN_CENTER, 0, 6);
  wxHL = uiLabel(s, &lv_font_montserrat_16, GREY, "");
  lv_obj_align(wxHL, LV_ALIGN_CENTER, 0, 40);
  lv_obj_t *b = uiButton(s, LV_SYMBOL_REFRESH, PILL, BLUE, 64, 64, wxUpdate, nullptr);
  lv_obj_align(b, LV_ALIGN_CENTER, 0, 112);
  wxStatus = uiLabel(s, &lv_font_montserrat_12, GREY, "");
  lv_obj_align(wxStatus, LV_ALIGN_BOTTOM_MID, 0, -48);
  wxTimer(nullptr);
  screenTimer(s, wxTimer, 500);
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

// ================= Wi-Fi =================
static lv_obj_t *wfScr;
static bool wfShowingPortal = false;
static char wfLastStatus[48] = "";
static void wfBuild();
static void wfSetup(lv_event_t *) { netStartPortal(); }
static void wfCancel(lv_event_t *) { netStopPortal(); }
static void wfSync(lv_event_t *) { netRequestSync(); }
static void wfForget(lv_event_t *) { netForget(); wfBuild(); }

static void wfBuild() {
  lv_obj_clean(wfScr);
  wfShowingPortal = net.portalActive;
  strlcpy(wfLastStatus, net.status, sizeof wfLastStatus);
  if (net.portalActive) {
    lv_obj_t *t = uiLabel(wfScr, &lv_font_montserrat_14, GREY, "Scan with your phone camera");
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 42);
    char qr[80];
    snprintf(qr, sizeof qr, "WIFI:T:WPA;S:Watch-Setup;P:%s;;", net.apPass);
    lv_obj_t *q = lv_qrcode_create(wfScr);
    lv_qrcode_set_size(q, 190);
    lv_qrcode_set_dark_color(q, lv_color_black());
    lv_qrcode_set_light_color(q, lv_color_white());
    lv_qrcode_update(q, qr, strlen(qr));
    lv_obj_set_style_border_color(q, lv_color_white(), 0);
    lv_obj_set_style_border_width(q, 8, 0);
    lv_obj_align(q, LV_ALIGN_CENTER, 0, -30);
    char info[96];
    snprintf(info, sizeof info, "Watch-Setup  /  %s\nthen open 192.168.4.1", net.apPass);
    lv_obj_t *i = uiLabel(wfScr, &lv_font_montserrat_14, lv_color_white(), info);
    lv_obj_set_style_text_align(i, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(i, LV_ALIGN_CENTER, 0, 100);
    lv_obj_t *c = uiButton(wfScr, "Cancel", DARK, lv_color_white(), 130, 48, wfCancel, nullptr);
    lv_obj_align(c, LV_ALIGN_BOTTOM_MID, 0, -30);
    return;
  }
  title(wfScr, "Wi-Fi", lv_color_hex(0x30D158));
  lv_obj_t *n = uiLabel(wfScr, &lv_font_montserrat_28, lv_color_white(), net.ssid[0] ? net.ssid : "Not set up");
  lv_obj_set_style_text_letter_space(n, 0, 0);
  lv_obj_set_width(n, 320);
  lv_obj_set_style_text_align(n, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);
  lv_obj_align(n, LV_ALIGN_CENTER, 0, -95);
  lv_obj_t *st = uiLabel(wfScr, &lv_font_montserrat_16, GREY, net.status);
  lv_obj_align(st, LV_ALIGN_CENTER, 0, -58);
  lv_obj_t *b1 = uiButton(wfScr, net.ssid[0] ? "Change network" : "Set up Wi-Fi", dim(GREEN), GREEN, 300, 60, wfSetup, nullptr);
  lv_obj_align(b1, LV_ALIGN_CENTER, 0, 5);
  if (net.ssid[0]) {
    lv_obj_t *b2 = uiButton(wfScr, LV_SYMBOL_REFRESH "  Sync now", PILL, lv_color_white(), 300, 60, wfSync, nullptr);
    lv_obj_align(b2, LV_ALIGN_CENTER, 0, 72);
    lv_obj_t *b3 = uiButton(wfScr, "Forget", PILL, RED, 160, 50, wfForget, nullptr);
    lv_obj_align(b3, LV_ALIGN_CENTER, 0, 135);
  }
}

static void wfTimer(lv_timer_t *) {
  if (net.portalActive != wfShowingPortal || strcmp(wfLastStatus, net.status)) wfBuild();
  hwKeepAwake(net.portalActive);
}

static void wfDeleted(lv_event_t *) { wfScr = nullptr; hwKeepAwake(false); }

lv_obj_t *appWifi() {
  wfScr = uiScreen();
  lv_obj_add_event_cb(wfScr, wfDeleted, LV_EVENT_DELETE, nullptr);
  wfBuild();
  screenTimer(wfScr, wfTimer, 400);
  return wfScr;
}

// ================= Settings =================
// A list of dark pills. Tapping a pill cycles its value, like a watch: no tiny sliders.
static const uint16_t TIMEOUTS[] = {10, 15, 30, 60};
static const uint8_t LEVELS[] = {64, 128, 191, 255};   // 25/50/75/100 %

struct StRow { lv_obj_t *value; };
static StRow stBright, stTimeoutRow;

static void stShow() {
  lv_label_set_text_fmt(stBright.value, "%d%%", (cfg.brightness * 100 + 127) / 255);
  lv_label_set_text_fmt(stTimeoutRow.value, "%u s", (unsigned)cfg.screenTimeoutS);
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
static void stWifi(lv_event_t *) { uiOpenApp(appWifi()); }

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
  lv_obj_t *r = pill(s, "24-hour time", nullptr, nullptr);
  lv_obj_remove_flag(r, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_t *sw = lv_switch_create(r);
  lv_obj_set_size(sw, 58, 34);
  lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(sw, DARK, LV_PART_MAIN);
  lv_obj_set_style_bg_color(sw, GREEN, LV_PART_INDICATOR | LV_STATE_CHECKED);
  if (cfg.h24) lv_obj_add_state(sw, LV_STATE_CHECKED);
  lv_obj_add_event_cb(sw, st24h, LV_EVENT_VALUE_CHANGED, nullptr);
  lv_obj_t *wv;
  pill(s, "Wi-Fi", stWifi, &wv, net.ssid[0] ? net.ssid : "Off");
  lv_label_set_long_mode(wv, LV_LABEL_LONG_DOT);
  lv_obj_set_style_max_width(wv, 150, 0);
  stShow();

  char about[160];
  snprintf(about, sizeof about, "Firmware " FW_VERSION "\nBattery %s %d mV\nIMU %s   Touch %s   RTC %s",
           hw.battPresent ? "" : "(none)", hw.battMv, hw.imuOk ? "ok" : "--", hw.touchOk ? "ok" : "--", hw.rtcOk ? "ok" : "--");
  lv_obj_t *ab = uiLabel(s, &lv_font_montserrat_12, GREY, about);
  lv_obj_set_style_text_align(ab, LV_TEXT_ALIGN_CENTER, 0);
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
