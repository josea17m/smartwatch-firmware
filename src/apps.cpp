// Built-in apps. State that must survive leaving the app (stopwatch, timer) is global.
#include "apps.h"

static const lv_color_t GREY = lv_color_hex(0x8E8E93);
static const lv_color_t DARK = lv_color_hex(0x2C2C2E);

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
static lv_obj_t *swLbl, *swLapLbl, *swBtnL, *swBtnR;

static uint32_t swElapsed() { return swAcc + (swRunning ? millis() - swStart : 0); }

static void fmtMs(char *b, size_t n, uint32_t ms) {
  snprintf(b, n, "%02lu:%02lu.%02lu", (unsigned long)(ms / 60000), (unsigned long)(ms / 1000 % 60), (unsigned long)(ms / 10 % 100));
}

static void swRefreshButtons() {
  lv_label_set_text(lv_obj_get_child(swBtnR, 0), swRunning ? "Stop" : "Start");
  lv_obj_set_style_bg_color(swBtnR, swRunning ? lv_color_hex(0x5C1E1B) : lv_color_hex(0x1E4D2B), 0);
  lv_obj_set_style_text_color(lv_obj_get_child(swBtnR, 0), swRunning ? lv_color_hex(0xFF453A) : lv_color_hex(0x30D158), 0);
  lv_label_set_text(lv_obj_get_child(swBtnL, 0), swRunning || swElapsed() == 0 ? "Lap" : "Reset");
}

static void swTimer(lv_timer_t *) {
  char b[16];
  fmtMs(b, sizeof b, swElapsed());
  lv_label_set_text(swLbl, b);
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
    snprintf(t, sizeof t, "Lap %d   %s", ++swLaps, b);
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
  title(s, "Stopwatch", lv_color_hex(0xFF9F0A));
  swLbl = uiLabel(s, &lv_font_montserrat_48, lv_color_white(), "");
  lv_obj_align(swLbl, LV_ALIGN_CENTER, 0, -50);
  swLapLbl = uiLabel(s, &lv_font_montserrat_20, GREY, "");
  lv_obj_align(swLapLbl, LV_ALIGN_CENTER, 0, 10);
  swBtnL = uiButton(s, "Lap", DARK, lv_color_white(), 110, 110, swLapReset, nullptr);
  lv_obj_align(swBtnL, LV_ALIGN_CENTER, -70, 110);
  swBtnR = uiButton(s, "Start", DARK, lv_color_white(), 110, 110, swStartStop, nullptr);
  lv_obj_align(swBtnR, LV_ALIGN_CENTER, 70, 110);
  swRefreshButtons();
  swTimer(nullptr);
  screenTimer(s, swTimer, 47);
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
  lv_label_set_text(lv_obj_get_child(tmPauseBtn, 0), tmPaused ? "Resume" : "Pause");
}

static void tmTimer(lv_timer_t *) {
  if (!tmRunning || !tmArc) return;
  uint32_t l = tmLeft();
  uint32_t s = (l + 999) / 1000;
  lv_label_set_text_fmt(tmLbl, "%lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
  lv_arc_set_value(tmArc, tmTotal ? (int32_t)(l * 1000 / tmTotal) : 0);
}

static void tmBuild() {
  lv_obj_clean(tmScr);
  tmArc = nullptr;
  if (tmFired) {
    lv_obj_set_style_bg_color(tmScr, accentColor(), 0);
    lv_obj_t *l = uiLabel(tmScr, &lv_font_montserrat_48, lv_color_black(), "Time's up");
    lv_obj_align(l, LV_ALIGN_CENTER, 0, -40);
    lv_obj_t *b = uiButton(tmScr, "Dismiss", lv_color_black(), lv_color_white(), 200, 70, tmCancel, nullptr);
    lv_obj_align(b, LV_ALIGN_CENTER, 0, 70);
    return;
  }
  lv_obj_set_style_bg_color(tmScr, lv_color_black(), 0);
  title(tmScr, "Timer", lv_color_hex(0xFF9F0A));
  if (!tmRunning) {
    static const uintptr_t mins[] = {1, 3, 5, 10, 15, 30};
    for (int i = 0; i < 6; i++) {
      char t[8];
      snprintf(t, sizeof t, "%u", (unsigned)mins[i]);
      lv_obj_t *b = uiButton(tmScr, t, DARK, lv_color_hex(0xFF9F0A), 96, 96, tmPreset, (void *)mins[i]);
      lv_obj_set_style_text_font(lv_obj_get_child(b, 0), &lv_font_montserrat_28, 0);
      lv_obj_align(b, LV_ALIGN_CENTER, (i % 3 - 1) * 108, i < 3 ? -55 : 55);
    }
    lv_obj_t *m = uiLabel(tmScr, &lv_font_montserrat_14, GREY, "minutes");
    lv_obj_align(m, LV_ALIGN_BOTTOM_MID, 0, -62);
    return;
  }
  tmArc = lv_arc_create(tmScr);
  lv_obj_set_size(tmArc, 300, 300);
  lv_obj_align(tmArc, LV_ALIGN_CENTER, 0, -10);
  lv_arc_set_bg_angles(tmArc, 0, 360);
  lv_arc_set_rotation(tmArc, 270);
  lv_arc_set_range(tmArc, 0, 1000);
  lv_obj_remove_style(tmArc, NULL, LV_PART_KNOB);
  lv_obj_remove_flag(tmArc, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_arc_width(tmArc, 12, LV_PART_MAIN);
  lv_obj_set_style_arc_width(tmArc, 12, LV_PART_INDICATOR);
  lv_obj_set_style_arc_color(tmArc, DARK, LV_PART_MAIN);
  lv_obj_set_style_arc_color(tmArc, lv_color_hex(0xFF9F0A), LV_PART_INDICATOR);
  tmLbl = uiLabel(tmScr, &lv_font_montserrat_48, lv_color_white(), "");
  lv_obj_align(tmLbl, LV_ALIGN_CENTER, 0, -30);
  lv_obj_t *c = uiButton(tmScr, "Cancel", DARK, lv_color_white(), 100, 56, tmCancel, nullptr);
  lv_obj_align(c, LV_ALIGN_CENTER, -58, 50);
  tmPauseBtn = uiButton(tmScr, tmPaused ? "Resume" : "Pause", lv_color_hex(0x4A3000), lv_color_hex(0xFF9F0A), 100, 56, tmPause, nullptr);
  lv_obj_align(tmPauseBtn, LV_ALIGN_CENTER, 58, 50);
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
static const char *calcMap[] = {"C", "+/-", "%", "/", "\n", "7", "8", "9", "x", "\n", "4", "5", "6", "-", "\n",
                                "1", "2", "3", "+", "\n", "0", ".", "=", ""};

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
  lv_obj_t *bm = (lv_obj_t *)lv_event_get_target(e);
  const char *k = lv_buttonmatrix_get_button_text(bm, lv_buttonmatrix_get_selected_button(bm));
  if (!k) return;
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
}

lv_obj_t *appCalculator() {
  lv_obj_t *s = uiScreen();
  calcLbl = uiLabel(s, &lv_font_montserrat_36, lv_color_white(), calcBuf);
  lv_obj_set_width(calcLbl, 280);
  lv_obj_set_style_text_align(calcLbl, LV_TEXT_ALIGN_RIGHT, 0);
  lv_obj_align(calcLbl, LV_ALIGN_TOP_MID, 0, 62);
  lv_obj_t *bm = lv_buttonmatrix_create(s);
  lv_buttonmatrix_set_map(bm, calcMap);
  lv_buttonmatrix_set_button_width(bm, 20, 2);   // "0" is double width
  lv_obj_set_size(bm, 300, 290);
  lv_obj_align(bm, LV_ALIGN_TOP_MID, 0, 112);
  lv_obj_set_style_bg_opa(bm, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(bm, 0, 0);
  lv_obj_set_style_pad_all(bm, 0, 0);
  lv_obj_set_style_pad_gap(bm, 8, 0);
  lv_obj_set_style_radius(bm, LV_RADIUS_CIRCLE, LV_PART_ITEMS);
  lv_obj_set_style_bg_color(bm, lv_color_hex(0x333335), LV_PART_ITEMS);
  lv_obj_set_style_bg_color(bm, lv_color_hex(0x737373), LV_PART_ITEMS | LV_STATE_PRESSED);
  lv_obj_set_style_text_color(bm, lv_color_white(), LV_PART_ITEMS);
  lv_obj_set_style_text_font(bm, &lv_font_montserrat_20, LV_PART_ITEMS);
  lv_obj_set_style_shadow_width(bm, 0, LV_PART_ITEMS);
  lv_obj_add_flag(bm, LV_OBJ_FLAG_GESTURE_BUBBLE);
  lv_obj_add_event_cb(bm, calcPress, LV_EVENT_VALUE_CHANGED, nullptr);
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
    snprintf(b, sizeof b, "H:%d°  L:%d°", (int)lroundf(net.tmax), (int)lroundf(net.tmin));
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
  lv_obj_set_style_bg_color(s, lv_color_hex(0x0A2A4A), 0);
  wxCity = uiLabel(s, &lv_font_montserrat_20, lv_color_white(), "");
  lv_obj_align(wxCity, LV_ALIGN_TOP_MID, 0, 58);
  wxTemp = uiLabel(s, &lv_font_montserrat_48, lv_color_white(), "");
  lv_obj_align(wxTemp, LV_ALIGN_CENTER, 0, -70);
  wxDesc = uiLabel(s, &lv_font_montserrat_20, lv_color_hex(0xD0E4FF), "");
  lv_obj_align(wxDesc, LV_ALIGN_CENTER, 0, -20);
  wxHL = uiLabel(s, &lv_font_montserrat_20, lv_color_white(), "");
  lv_obj_align(wxHL, LV_ALIGN_CENTER, 0, 15);
  lv_obj_t *b = uiButton(s, LV_SYMBOL_REFRESH " Update", lv_color_hex(0x1E4A7A), lv_color_white(), 190, 56, wxUpdate, nullptr);
  lv_obj_align(b, LV_ALIGN_CENTER, 0, 85);
  wxStatus = uiLabel(s, &lv_font_montserrat_14, lv_color_hex(0x9FB8D8), "");
  lv_obj_align(wxStatus, LV_ALIGN_BOTTOM_MID, 0, -60);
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
  lv_obj_t *l = uiLabel(s, &lv_font_montserrat_14, lv_color_hex(0xAAAAAA), "tap to turn off");
  lv_obj_align(l, LV_ALIGN_BOTTOM_MID, 0, -50);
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
  lv_obj_set_width(n, 320);
  lv_obj_set_style_text_align(n, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);
  lv_obj_align(n, LV_ALIGN_CENTER, 0, -95);
  lv_obj_t *st = uiLabel(wfScr, &lv_font_montserrat_16, GREY, net.status);
  lv_obj_align(st, LV_ALIGN_CENTER, 0, -58);
  lv_obj_t *b1 = uiButton(wfScr, net.ssid[0] ? "Change network" : "Set up Wi-Fi", lv_color_hex(0x1E4D2B), lv_color_hex(0x30D158), 260, 56, wfSetup, nullptr);
  lv_obj_align(b1, LV_ALIGN_CENTER, 0, 5);
  if (net.ssid[0]) {
    lv_obj_t *b2 = uiButton(wfScr, LV_SYMBOL_REFRESH " Sync now", DARK, lv_color_white(), 260, 56, wfSync, nullptr);
    lv_obj_align(b2, LV_ALIGN_CENTER, 0, 72);
    lv_obj_t *b3 = uiButton(wfScr, "Forget", DARK, lv_color_hex(0xFF453A), 150, 48, wfForget, nullptr);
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
static const uint16_t TIMEOUTS[] = {10, 15, 30, 60};
static const char *tmoMap[] = {"10s", "15s", "30s", "60s", ""};

static void stBrightness(lv_event_t *e) {
  cfg.brightness = lv_slider_get_value((lv_obj_t *)lv_event_get_target(e));
  hwSetBrightness(cfg.brightness);
  if (lv_event_get_code(e) == LV_EVENT_RELEASED) cfgSave();
}
static void stTimeout(lv_event_t *e) {
  lv_obj_t *bm = (lv_obj_t *)lv_event_get_target(e);
  cfg.screenTimeoutS = TIMEOUTS[lv_buttonmatrix_get_selected_button(bm)];
  cfgSave();
}
static void st24h(lv_event_t *e) {
  cfg.h24 = lv_obj_has_state((lv_obj_t *)lv_event_get_target(e), LV_STATE_CHECKED);
  cfgSave();
}

lv_obj_t *appSettings() {
  lv_obj_t *s = uiScreen();
  lv_obj_add_flag(s, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(s, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(s, LV_SCROLLBAR_MODE_OFF);
  lv_obj_set_flex_flow(s, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(s, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_top(s, 50, 0);
  lv_obj_set_style_pad_bottom(s, 90, 0);
  lv_obj_set_style_pad_row(s, 14, 0);

  uiLabel(s, &lv_font_montserrat_16, GREY, "Settings");

  uiLabel(s, &lv_font_montserrat_16, lv_color_white(), "Brightness");
  lv_obj_t *sl = lv_slider_create(s);
  lv_obj_set_size(sl, 280, 26);
  lv_slider_set_range(sl, 10, 255);
  lv_slider_set_value(sl, cfg.brightness, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(sl, DARK, LV_PART_MAIN);
  lv_obj_set_style_bg_color(sl, accentColor(), LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(sl, LV_OPA_TRANSP, LV_PART_KNOB);
  lv_obj_add_event_cb(sl, stBrightness, LV_EVENT_VALUE_CHANGED, nullptr);
  lv_obj_add_event_cb(sl, stBrightness, LV_EVENT_RELEASED, nullptr);

  uiLabel(s, &lv_font_montserrat_16, lv_color_white(), "Screen off after");
  lv_obj_t *bm = lv_buttonmatrix_create(s);
  lv_buttonmatrix_set_map(bm, tmoMap);
  lv_buttonmatrix_set_button_ctrl_all(bm, LV_BUTTONMATRIX_CTRL_CHECKABLE);
  lv_buttonmatrix_set_one_checked(bm, true);
  for (int i = 0; i < 4; i++)
    if (TIMEOUTS[i] == cfg.screenTimeoutS) lv_buttonmatrix_set_button_ctrl(bm, i, LV_BUTTONMATRIX_CTRL_CHECKED);
  lv_obj_set_size(bm, 300, 56);
  lv_obj_set_style_bg_opa(bm, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(bm, 0, 0);
  lv_obj_set_style_pad_all(bm, 0, 0);
  lv_obj_set_style_radius(bm, 14, LV_PART_ITEMS);
  lv_obj_set_style_bg_color(bm, DARK, LV_PART_ITEMS);
  lv_obj_set_style_bg_color(bm, accentColor(), LV_PART_ITEMS | LV_STATE_CHECKED);
  lv_obj_set_style_text_color(bm, lv_color_white(), LV_PART_ITEMS);
  lv_obj_set_style_shadow_width(bm, 0, LV_PART_ITEMS);
  lv_obj_add_flag(bm, LV_OBJ_FLAG_GESTURE_BUBBLE);
  lv_obj_add_event_cb(bm, stTimeout, LV_EVENT_VALUE_CHANGED, nullptr);

  lv_obj_t *row = lv_obj_create(s);
  lv_obj_set_size(row, 300, 50);
  lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
  lv_obj_set_style_border_width(row, 0, 0);
  lv_obj_set_style_pad_all(row, 0, 0);
  lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(row, LV_OBJ_FLAG_GESTURE_BUBBLE);
  lv_obj_t *rl = uiLabel(row, &lv_font_montserrat_16, lv_color_white(), "24-hour time");
  lv_obj_align(rl, LV_ALIGN_LEFT_MID, 0, 0);
  lv_obj_t *sw = lv_switch_create(row);
  lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(sw, lv_color_hex(0x30D158), LV_PART_INDICATOR | LV_STATE_CHECKED);
  if (cfg.h24) lv_obj_add_state(sw, LV_STATE_CHECKED);
  lv_obj_add_event_cb(sw, st24h, LV_EVENT_VALUE_CHANGED, nullptr);

  char about[160];
  snprintf(about, sizeof about,
           "Firmware " FW_VERSION "\nBattery %s %d mV\nIMU %s  Touch %s  RTC %s",
           hw.battPresent ? "" : "(none)", hw.battMv, hw.imuOk ? "ok" : "--", hw.touchOk ? "ok" : "--", hw.rtcOk ? "ok" : "--");
  lv_obj_t *ab = uiLabel(s, &lv_font_montserrat_14, GREY, about);
  lv_obj_set_style_text_align(ab, LV_TEXT_ALIGN_CENTER, 0);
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
