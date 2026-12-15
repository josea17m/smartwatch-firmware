// Notifications, modelled on watchOS (behaviour and layout only, Inter fonts, no Apple assets).
//   Detail card ("long look"): full screen on lv_layer_top(), slides up when a notification arrives. App badge, name,
//     relative time, bold title, subtitle, the WHOLE message in a vertically scrolling body, Dismiss at the end of the
//     scroll. Several arrivals stack ("1 of 3"): swipe up/down/left, tap Next or the pill. Swipe right / crown closes.
//   Notification Center: a screen (swipe down on the face, or the Notifications app) with a scrolling list of dark
//     rounded cards, newest first, grouped by app (one stack per app that expands on tap). Tap = detail, swipe left =
//     clear, Clear All at the end, "No Notifications" when empty.
// Data lives in ble.cpp (store, ANCS); this file only draws. Slide transitions use the DMA snapshot path of ui.cpp.
#include "apps.h"
#include "ble.h"
LV_FONT_DECLARE(inter_reg_22);
LV_FONT_DECLARE(inter_reg_26);
LV_FONT_DECLARE(inter_semi_22);
LV_FONT_DECLARE(inter_semi_26);
LV_FONT_DECLARE(inter_semi_30);

static const uint32_t C_CARD = 0x1C1C1E, C_CARD_PRESSED = 0x2C2C2E, C_GREY = 0x8E8E93, C_LIGHT_GREY = 0xAEAEB2;
static const uint32_t C_BODY = 0xF2F2F7, C_RED = 0xFF453A, C_STACK = 0x151517;
static const int LS = 3;   // extra line spacing for body text

// ---------- app look ----------
static uint32_t appColor(const char *app) {
  struct AC { const char *name; uint32_t color; };
  static const AC T[] = {
      {"WhatsApp", 0x25D366}, {"Messages", 0x30D158}, {"Phone", 0x30D158}, {"FaceTime", 0x30D158}, {"Mail", 0x0A84FF},
      {"Telegram", 0x2AABEE}, {"Instagram", 0xC13584}, {"Calendar", 0xFF453A}, {"Reminders", 0xFF9F0A}, {"Gmail", 0xEA4335},
      {"Slack", 0x8E4EC6},
  };
  for (const AC &a : T) if (!strcmp(app, a.name)) return a.color;
  return 0x8E8E93;
}

// "now" / "5m" / "2h" / "Yesterday" / "Mon" / "9d"
static void relTime(const Notif *n, char *b, size_t cap) {
  b[0] = 0;
  const time_t now = time(nullptr);
  if (!n->when || now < 1767225600) return;
  const int64_t diff = (int64_t)now - (int64_t)n->when;
  if (diff < 60) { strlcpy(b, "now", cap); return; }
  if (diff < 3600) { snprintf(b, cap, "%dm", (int)(diff / 60)); return; }
  const int64_t dn = ((int64_t)now + net.utcOffset) / 86400, dw = ((int64_t)n->when + net.utcOffset) / 86400;
  if (dn == dw) { snprintf(b, cap, "%dh", (int)(diff / 3600)); return; }
  if (dn - dw == 1) { strlcpy(b, "Yesterday", cap); return; }
  if (dn - dw < 7) {
    static const char *WD[] = {"Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed"};   // day 0 of the unix epoch was a Thursday
    strlcpy(b, WD[dw % 7], cap);
    return;
  }
  snprintf(b, cap, "%dd", (int)(dn - dw));
}

static lv_obj_t *plain(lv_obj_t *p) {   // transparent container that lets touches through to its parent
  lv_obj_t *o = lv_obj_create(p);
  lv_obj_remove_style_all(o);
  lv_obj_remove_flag(o, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
  return o;
}

static lv_obj_t *badge(lv_obj_t *p, const Notif *n, int d, const lv_font_t *f) {
  lv_obj_t *b = plain(p);
  lv_obj_set_size(b, d, d);
  lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(b, lv_color_hex(appColor(n->app)), 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
  char ini[3] = {n->app[0], 0, 0};
  if (ini[0] >= 'a' && ini[0] <= 'z') ini[0] -= 32;
  else if ((uint8_t)ini[0] >= 0xC0 && n->app[1]) ini[1] = n->app[1];   // 2-byte UTF-8 initial
  if (!ini[0]) ini[0] = '?';
  lv_obj_center(uiLabel(b, f, lv_color_white(), ini));
  return b;
}

static lv_obj_t *txt(lv_obj_t *p, const lv_font_t *f, uint32_t col, const char *s, int w) {
  lv_obj_t *l = uiLabel(p, f, lv_color_hex(col), s);
  lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
  if (w) lv_obj_set_width(l, w);
  return l;
}

// Label of at most `lines` lines: ends with "..." when the text is longer.
static lv_obj_t *preview(lv_obj_t *p, const lv_font_t *f, uint32_t col, const char *s, int w, int lines) {
  lv_obj_t *l = txt(p, f, col, s, w);
  lv_obj_set_style_text_line_space(l, 2, 0);
  const int lh = lv_font_get_line_height(f), maxH = lines * lh + (lines - 1) * 2;
  lv_point_t sz;
  lv_text_get_size(&sz, s, f, 0, 2, w, LV_TEXT_FLAG_NONE);
  if (sz.y > maxH) {
    lv_obj_set_height(l, maxH);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
  }
  return l;
}

// App badge + app name + relative time. spread: time pushed to the right edge (list cards); else centred (detail).
static lv_obj_t *headerRow(lv_obj_t *p, const Notif *n, int badgeD, bool spread) {
  lv_obj_t *r = plain(p);
  lv_obj_set_height(r, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(r, spread ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(r, 10, 0);
  if (spread) lv_obj_set_width(r, LV_PCT(100)); else lv_obj_set_width(r, LV_SIZE_CONTENT);
  badge(r, n, badgeD, spread ? &inter_semi_22 : &inter_semi_26);
  lv_obj_t *name = uiLabel(r, &inter_semi_22, lv_color_hex(appColor(n->app)), n->app);
  lv_label_set_long_mode(name, LV_LABEL_LONG_CLIP);
  if (spread) lv_obj_set_flex_grow(name, 1);
  char tm[16];
  relTime(n, tm, sizeof tm);
  if (tm[0]) uiLabel(r, &inter_reg_22, lv_color_hex(C_GREY), tm);
  return r;
}

static lv_obj_t *pill(lv_obj_t *p, const char *label, uint32_t fg, int w, int h, lv_event_cb_t cb, void *ud) {
  lv_obj_t *b = uiButton(p, label, lv_color_hex(C_CARD_PRESSED), lv_color_hex(fg), w, h, cb, ud);
  lv_obj_set_style_bg_color(b, lv_color_hex(0x3A3A3C), LV_STATE_PRESSED);
  lv_obj_set_style_text_font(lv_obj_get_child(b, 0), &inter_semi_26, 0);
  return b;
}

static uint32_t hashId(const char *s) { uint32_t h = 2166136261u; while (*s) h = (h ^ (uint8_t)*s++) * 16777619u; return h; }

// =====================================================================================================================
// Detail card
// =====================================================================================================================
#define D_MAX 8
static struct {
  lv_obj_t *root = nullptr, *scroll = nullptr, *pager = nullptr;
  uint32_t ids[D_MAX];
  int n = 0, cur = 0;
  bool fromCenter = false;   // opened from the Notification Center (slides in from the right, offers Clear)
} D;

static void detailBuild(bool keepScroll);

uint32_t uiNotifMinTimeoutMs() { return D.root ? 15000 : 0; }   // keep the screen on while a message is being read
bool uiNotifOverlayOpen() { return D.root != nullptr; }

static void detailClose() {
  if (!D.root) return;
  lv_obj_t *r = D.root;
  D.root = D.scroll = D.pager = nullptr;
  D.n = 0;
  if (D.fromCenter) uiOverlayOut(r, -1, 0); else uiOverlayOut(r, 0, -1);
}

void uiNotifBack() { detailClose(); }

void uiNotifDismiss() {   // instant, no slide: crown from elsewhere, the app sent "clear", screen off
  if (!D.root) return;
  lv_obj_delete_async(D.root);
  D.root = D.scroll = D.pager = nullptr;
  D.n = 0;
}

static void detailStep(int dir) {
  const int to = D.cur + dir;
  if (to < 0 || to >= D.n) return;
  D.cur = to;
  detailBuild(false);
}

static void detailGesture(lv_event_t *) {
  switch (lv_indev_get_gesture_dir(lv_indev_active())) {
    case LV_DIR_RIGHT: detailClose(); break;
    case LV_DIR_LEFT: case LV_DIR_TOP: detailStep(1); break;
    case LV_DIR_BOTTOM: detailStep(-1); break;
    default: break;
  }
}
static void detailDismissCb(lv_event_t *) { detailClose(); }
static void detailNextCb(lv_event_t *) { detailStep(1); }
static void ncRefreshNow();
static void detailClearCb(lv_event_t *) {
  if (D.n) { const int i = notifIndexOfId(D.ids[D.cur]); if (i >= 0) notifClearAt(i); }
  detailBuild(false);   // shows the next one of the stack, or closes
  ncRefreshNow();
}

static void detailBuild(bool keepScroll) {
  if (!D.root) return;
  // forget notifications that were removed meanwhile (cleared on the iPhone or here), keep showing the same one if possible
  const uint32_t curId = D.ids[D.cur];
  int w = 0, at = -1;
  for (int i = 0; i < D.n; i++) {
    if (notifIndexOfId(D.ids[i]) < 0) continue;
    if (D.ids[i] == curId) at = w;
    D.ids[w++] = D.ids[i];
  }
  const bool curGone = at < 0;
  D.n = w;
  if (D.n == 0) { detailClose(); return; }
  D.cur = at >= 0 ? at : min(D.cur, D.n - 1);
  (void)curGone;
  const Notif *n = notifAt(notifIndexOfId(D.ids[D.cur]));
  notifMarkRead(n->id);

  const int sy = keepScroll ? lv_obj_get_scroll_y(D.scroll) : 0;
  lv_obj_clean(D.scroll);
  if (D.pager) { lv_obj_delete(D.pager); D.pager = nullptr; }
  const bool multi = D.n > 1;
  lv_obj_set_style_pad_bottom(D.scroll, 80, 0);
  lv_obj_set_style_pad_top(D.scroll, multi ? 62 : 52, 0);

  lv_obj_t *h = headerRow(D.scroll, n, 44, false);
  lv_obj_set_style_margin_bottom(h, 6, 0);
  const int W = 350;
  if (n->title[0]) txt(D.scroll, &inter_semi_30, 0xFFFFFF, n->title, W);
  if (n->sub[0]) txt(D.scroll, &inter_semi_26, C_LIGHT_GREY, n->sub, W);
  if (n->body[0]) {
    lv_obj_t *b = txt(D.scroll, &inter_reg_26, C_BODY, n->body, W);
    lv_obj_set_style_text_line_space(b, LS, 0);
    lv_obj_set_style_margin_top(b, 4, 0);
  }
  lv_obj_t *sp = plain(D.scroll);
  lv_obj_set_size(sp, 10, 10);
  if (multi && D.cur < D.n - 1) pill(D.scroll, "Next", 0xFFFFFF, 300, 62, detailNextCb, nullptr);
  pill(D.scroll, "Dismiss", 0xFFFFFF, 300, 62, detailDismissCb, nullptr);
  if (D.fromCenter || n->canClear) pill(D.scroll, "Clear", C_RED, 300, 62, detailClearCb, nullptr);

  if (multi) {   // stacked-cards hint: "1 of 3", tap = next
    char b[16];
    snprintf(b, sizeof b, "%d of %d", D.cur + 1, D.n);
    D.pager = lv_button_create(D.root);
    lv_obj_remove_style_all(D.pager);
    lv_obj_set_size(D.pager, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(D.pager, lv_color_hex(C_CARD_PRESSED), 0);
    lv_obj_set_style_bg_opa(D.pager, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(D.pager, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(D.pager, 18, 0);
    lv_obj_set_style_pad_ver(D.pager, 5, 0);
    lv_obj_add_flag(D.pager, LV_OBJ_FLAG_GESTURE_BUBBLE);
    uiLabel(D.pager, &inter_reg_22, lv_color_white(), b);
    lv_obj_align(D.pager, LV_ALIGN_TOP_MID, 0, 14);
    lv_obj_add_event_cb(D.pager, [](lv_event_t *) { if (D.cur < D.n - 1) detailStep(1); else { D.cur = 0; detailBuild(false); } }, LV_EVENT_CLICKED, nullptr);
  }
  lv_obj_update_layout(D.scroll);
  if (sy) lv_obj_scroll_to_y(D.scroll, sy, LV_ANIM_OFF);
}

static void openDetail(uint32_t id, bool fromCenter) {
  if (D.root) {   // already reading something: add to the stack, do not replace
    for (int i = 0; i < D.n; i++) if (D.ids[i] == id) return;
    if (D.n < D_MAX) D.ids[D.n++] = id; else D.ids[D.n - 1] = id;
    detailBuild(true);
    return;
  }
  D.n = 1; D.cur = 0; D.ids[0] = id; D.fromCenter = fromCenter;
  lv_obj_t *r = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(r);
  lv_obj_set_size(r, 466, 466);
  lv_obj_set_style_bg_color(r, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
  lv_obj_remove_flag(r, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE));   // gestures end here (children are bubble-on by default)
  lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(r, detailGesture, LV_EVENT_GESTURE, nullptr);
  D.root = r;

  lv_obj_t *s = lv_obj_create(r);   // the scrolling page
  lv_obj_remove_style_all(s);
  lv_obj_set_size(s, 466, 466);
  lv_obj_add_flag(s, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE));
  lv_obj_remove_flag(s, LV_OBJ_FLAG_SCROLL_ELASTIC);   // so a swipe past either end is a gesture (previous / next)
  lv_obj_set_scroll_dir(s, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(s, LV_SCROLLBAR_MODE_OFF);
  lv_obj_set_flex_flow(s, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(s, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_top(s, 52, 0);
  lv_obj_set_style_pad_row(s, 8, 0);
  lv_obj_add_event_cb(s, detailGesture, LV_EVENT_GESTURE, nullptr);
  D.scroll = s;
  detailBuild(false);
  lv_obj_update_layout(r);
  if (fromCenter) uiOverlayIn(r, 1, 0); else uiOverlayIn(r, 0, 1);
}

void uiNotifPopup(uint32_t id) {
  if (uiChargeActive()) uiChargeView(false);   // the card is shown over the face, not over the charging screen
  openDetail(id, false);
}

// =====================================================================================================================
// Notification Center
// =====================================================================================================================
static lv_obj_t *ncScr = nullptr;
static uint32_t ncRev = 0, ncBuiltAt = 0, ncIgnoreClickUntil = 0;
static uint32_t ncOpenGroups[6];
static int ncNOpen = 0;

static bool ncIsOpen(const char *appId) {
  const uint32_t h = hashId(appId);
  for (int i = 0; i < ncNOpen; i++) if (ncOpenGroups[i] == h) return true;
  return false;
}
static void ncToggleHash(uint32_t h) {
  for (int i = 0; i < ncNOpen; i++) if (ncOpenGroups[i] == h) { ncOpenGroups[i] = ncOpenGroups[--ncNOpen]; return; }
  if (ncNOpen == 6) ncNOpen = 5;
  ncOpenGroups[ncNOpen++] = h;
}
static void ncToggle(const char *appId) { ncToggleHash(hashId(appId)); }

static void ncBuild();
static void ncRefreshNow() { if (ncScr) ncBuild(); }

static void cardClickCb(lv_event_t *e) {
  if ((int32_t)(millis() - ncIgnoreClickUntil) < 0) return;
  openDetail((uint32_t)(uintptr_t)lv_event_get_user_data(e), true);
}
static void swipeDoneCb(lv_anim_t *a) {
  const int i = notifIndexOfId((uint32_t)(uintptr_t)a->user_data);
  if (i >= 0) notifClearAt(i);
  ncRefreshNow();
}
static void cardGestureCb(lv_event_t *e) {
  if (lv_indev_get_gesture_dir(lv_indev_active()) != LV_DIR_LEFT) {   // not ours: the screen handles it (right = back)
    if (ncScr) lv_obj_send_event(ncScr, LV_EVENT_GESTURE, lv_indev_active());
    return;
  }
  lv_obj_t *c = lv_event_get_target_obj(e);
  ncIgnoreClickUntil = millis() + 400;
  lv_anim_t a;
  lv_anim_init(&a);
  lv_anim_set_var(&a, c);
  lv_anim_set_values(&a, 0, -470);
  lv_anim_set_duration(&a, 170);
  lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
  lv_anim_set_exec_cb(&a, [](void *o, int32_t v) { lv_obj_set_style_translate_x((lv_obj_t *)o, v, 0); });
  a.user_data = lv_event_get_user_data(e);
  lv_anim_set_completed_cb(&a, swipeDoneCb);
  lv_anim_start(&a);
}

static void ncCard(const Notif *n) {
  lv_obj_t *c = lv_obj_create(ncScr);
  lv_obj_remove_style_all(c);
  lv_obj_set_size(c, 340, LV_SIZE_CONTENT);
  lv_obj_set_style_bg_color(c, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_color(c, lv_color_hex(C_CARD_PRESSED), LV_STATE_PRESSED);
  lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(c, 24, 0);
  lv_obj_set_style_pad_all(c, 14, 0);
  lv_obj_set_style_pad_row(c, 4, 0);
  lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
  // No GESTURE_BUBBLE on purpose: LVGL delivers a gesture to the first ancestor without it, so the card gets its own
  // swipe-left (clear) and forwards everything else to the screen (swipe right = back) in cardGestureCb.
  lv_obj_add_flag(c, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLL_CHAIN));
  lv_obj_remove_flag(c, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE));
  const int W = 312;
  headerRow(c, n, 36, true);
  if (n->title[0]) preview(c, &inter_semi_26, 0xFFFFFF, n->title, W, 1);
  if (n->sub[0] || n->body[0]) {
    char buf[700];
    if (n->sub[0] && n->body[0]) snprintf(buf, sizeof buf, "%s: %s", n->sub, n->body);
    else snprintf(buf, sizeof buf, "%s", n->sub[0] ? n->sub : n->body);
    preview(c, &inter_reg_22, 0xC7C7CC, buf, W, n->title[0] ? 3 : 4);
  }
  lv_obj_add_event_cb(c, cardClickCb, LV_EVENT_CLICKED, (void *)(uintptr_t)n->id);
  lv_obj_add_event_cb(c, cardGestureCb, LV_EVENT_GESTURE, (void *)(uintptr_t)n->id);
}

static void stripCb(lv_event_t *e) {   // expand / collapse a group
  ncToggleHash((uint32_t)(uintptr_t)lv_event_get_user_data(e));
  ncBuild();
}

// The stack under the newest card of an app: "3 more from WhatsApp" (or "Show less" once expanded).
static void ncStrip(const char *appId, const char *label) {
  lv_obj_t *s = lv_obj_create(ncScr);
  lv_obj_remove_style_all(s);
  lv_obj_set_size(s, 296, 46);
  lv_obj_set_style_bg_color(s, lv_color_hex(C_CARD), 0);
  lv_obj_set_style_bg_color(s, lv_color_hex(C_CARD_PRESSED), LV_STATE_PRESSED);
  lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(s, 23, 0);
  lv_obj_set_style_margin_top(s, -4, 0);
  lv_obj_add_flag(s, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_SCROLL_CHAIN));
  lv_obj_remove_flag(s, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_center(uiLabel(s, &inter_semi_22, lv_color_hex(C_LIGHT_GREY), label));
  lv_obj_add_event_cb(s, stripCb, LV_EVENT_CLICKED, (void *)(uintptr_t)hashId(appId));
}
static void ncPeek() {   // thin edge of the card below the strip: reads as a pile
  lv_obj_t *s = plain(ncScr);
  lv_obj_set_size(s, 250, 10);
  lv_obj_set_style_bg_color(s, lv_color_hex(C_STACK), 0);
  lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(s, 5, 0);
  lv_obj_set_style_margin_top(s, -10, 0);
}

static void clearAllCb(lv_event_t *) { notifClearAll(); ncBuild(); }

static void ncBuild() {
  if (!ncScr) return;
  const int sy = lv_obj_get_scroll_y(ncScr);
  lv_obj_clean(ncScr);
  ncRev = notifRevision();
  ncBuiltAt = millis();
  const int n = notifCount();
  lv_obj_t *head = uiLabel(ncScr, &inter_semi_22, lv_color_hex(C_GREY), "Notifications");
  lv_obj_set_style_margin_bottom(head, 4, 0);
  if (n == 0) {
    lv_obj_t *l = uiLabel(ncScr, &inter_semi_30, lv_color_hex(C_GREY), "No Notifications");
    lv_obj_set_style_margin_top(l, 90, 0);
    lv_obj_t *h = uiLabel(ncScr, &inter_reg_22, lv_color_hex(0x636366),
                          !cfg.bluetooth ? "Bluetooth is off" : bleConnected() ? "iPhone connected" : "Pair the watch in iPhone\nSettings > Bluetooth");
    lv_obj_set_style_text_align(h, LV_TEXT_ALIGN_CENTER, 0);
    return;
  }
  static bool done[NOTIF_MAX];
  memset(done, 0, sizeof done);
  for (int i = 0; i < n; i++) {
    if (done[i]) continue;
    const Notif *first = notifAt(i);
    int idx[NOTIF_MAX], cnt = 0;
    for (int j = i; j < n; j++) {
      if (done[j] || strcmp(notifAt(j)->appId, first->appId)) continue;
      done[j] = true;
      idx[cnt++] = j;
    }
    const bool open = ncIsOpen(first->appId);
    if (cnt == 1 || open) {
      for (int k = 0; k < cnt; k++) ncCard(notifAt(idx[k]));
      if (cnt > 1) ncStrip(first->appId, "Show less");
    } else {
      char lab[48];
      snprintf(lab, sizeof lab, "%d more from %s", cnt - 1, first->app);
      ncCard(first);
      ncStrip(first->appId, lab);
      ncPeek();
    }
  }
  lv_obj_t *c = pill(ncScr, "Clear All", C_RED, 300, 62, clearAllCb, nullptr);
  lv_obj_set_style_margin_top(c, 14, 0);
  lv_obj_update_layout(ncScr);
  if (sy) lv_obj_scroll_to_y(ncScr, sy, LV_ANIM_OFF);
}

static void ncTimer(lv_timer_t *) {
  if (!ncScr) return;
  if (notifUnread()) notifMarkRead(0);   // everything on this list has been seen
  lv_indev_t *in = lv_indev_get_next(nullptr);
  if (in && lv_indev_get_state(in) == LV_INDEV_STATE_PRESSED) return;   // never rebuild under a finger
  if (D.root) return;                                                    // the detail card is on top
  if (notifRevision() != ncRev || millis() - ncBuiltAt > 30000) ncBuild();   // changes, and the "2m" labels
}
static void ncDeleted(lv_event_t *e) {
  lv_timer_delete((lv_timer_t *)lv_event_get_user_data(e));
  ncScr = nullptr;
}

lv_obj_t *notifCenterScreen() {
  ncScr = uiScreen();
  lv_obj_add_flag(ncScr, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_scroll_dir(ncScr, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(ncScr, LV_SCROLLBAR_MODE_OFF);
  lv_obj_set_flex_flow(ncScr, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_flex_align(ncScr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_top(ncScr, 58, 0);
  lv_obj_set_style_pad_bottom(ncScr, 100, 0);
  lv_obj_set_style_pad_row(ncScr, 10, 0);
  lv_timer_t *t = lv_timer_create(ncTimer, 1000, nullptr);
  lv_obj_add_event_cb(ncScr, ncDeleted, LV_EVENT_DELETE, t);
  notifMarkRead(0);
  ncBuild();
  return ncScr;
}

// ---------- ui.cpp hooks ----------
void notifTick() {   // once a second
  if (D.root && !hwScreenOn()) uiNotifDismiss();
}

// Serial / simulator hooks: U (opened by ui.cpp) R popup of the next stored notification, O open the newest one from the
// list, H expand the first group, Q scroll the detail, J close the detail.
void notifDebugCmd(char c) {
  static int next = 0;
  switch (c) {
    case 'R': if (notifCount()) { uiNotifPopup(notifAt(next % notifCount())->id); next++; } break;
    case 'O': if (notifCount()) openDetail(notifAt(0)->id, true); break;
    case 'H':
      for (int i = 0; i < notifCount(); i++) {
        int same = 0;
        for (int j = 0; j < notifCount(); j++) same += !strcmp(notifAt(j)->appId, notifAt(i)->appId);
        if (same > 1) { ncToggle(notifAt(i)->appId); ncRefreshNow(); break; }
      }
      break;
    case 'Q': if (D.scroll) lv_obj_scroll_by(D.scroll, 0, -300, LV_ANIM_OFF); break;
    case 'J': detailClose(); break;
  }
}
