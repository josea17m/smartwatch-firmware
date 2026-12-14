// Watch UI simulator: the real ui.cpp/apps.cpp in a 466x466 SDL window with sample data.
// Mouse = finger (drag to swipe). Keys: Space = crown button, R = raise (go to face),
// W = run a fake weather update, D = toggle day/night, H = toggle 12/24 h, C = plug/unplug charger, Esc = quit.
#include <SDL2/SDL.h>
#include <sys/time.h>
#include <unistd.h>
#include "../src/watch.h"
#include "../src/disp.h"

SimSerial Serial;
Settings cfg;
HwState hw;
NetState net;
volatile uint32_t dispFlushUs = 0;

static uint64_t t0Us() { timeval tv; gettimeofday(&tv, nullptr); return (uint64_t)tv.tv_sec * 1000000 + tv.tv_usec; }
static const uint64_t START = t0Us();
uint32_t millis() { return (uint32_t)((t0Us() - START) / 1000); }
uint32_t micros() { return (uint32_t)(t0Us() - START); }
void delay(uint32_t ms) { usleep(ms * 1000); }

// ---- hardware stubs ----
void cfgLoad() {}
void cfgSave() {}
void hwSetBrightness(uint8_t) {}
void hwKeepAwake(bool) {}
void hwPoke() {}
CalStart calStart() { return CAL_OK; }
void calStop(const char *) {}
bool calActive() { return false; }
uint32_t calRecords() { return 0; }
void hwWakeScreen() {}
bool clockNow(struct tm &out) { time_t t = time(nullptr); localtime_r(&t, &out); return true; }
void dispBrightness(uint8_t) {}
void dispPower(bool) {}
void dispSlide(const uint16_t *, const uint16_t *, int, int, int) {}
void dispWaitIdle() {}
const uint16_t *dispShadow() { return nullptr; }
void dispSprites(const DispSprite *, int) {}

// ---- network stubs with sample weather (Houston, °F) ----
static uint32_t fakeSyncUntil = 0;
static bool nightMode = false;
const char *weatherText(int c) {
  if (c < 0) return "--";
  if (c == 0) return "Clear";
  if (c <= 2) return "Partly cloudy";
  if (c == 3) return "Cloudy";
  if (c <= 48) return "Fog";
  if (c <= 57) return "Drizzle";
  if (c <= 67) return "Rain";
  if (c <= 77) return "Snow";
  if (c <= 82) return "Showers";
  if (c <= 86) return "Snow showers";
  return "Thunderstorm";
}
static void fillWeather() {
  struct tm t; clockNow(t);
  net.weatherOk = true;
  net.temp = 68; net.feels = 66; net.tmax = 74; net.tmin = 55; net.humidity = 62; net.wind = 9; net.uv = 5; net.rainPct = 20;
  net.wcode = 2; net.isDay = !nightMode; net.sunrise = 7 * 60 + 4; net.sunset = 17 * 60 + 25;
  static const int8_t codes[] = {2, 2, 1, 0, 0, 3, 61, 61, 3, 2, 0, 0};
  for (int i = 0; i < 12; i++) net.hours[i] = {(int8_t)((t.tm_hour + i) % 24), (int16_t)(68 + (i < 4 ? i : 7 - i)), codes[i], (uint8_t)(i * 7 % 60)};
  net.nHours = 12;
  static const int8_t dc[] = {2, 61, 95, 0, 3};
  static const int16_t hi[] = {74, 66, 63, 71, 77}, lo[] = {55, 52, 49, 50, 58};
  for (int i = 0; i < 5; i++) net.days[i] = {(int8_t)((t.tm_wday + i) % 7), hi[i], lo[i], dc[i], (uint8_t)(i * 23 % 90)};
  net.nDays = 5;
  net.updatedAt = millis() | 1;
}
void netBegin() {}
void netRequestSync() { fakeSyncUntil = millis() + 2500; net.syncing = true; }
void netStartPortal() { strcpy(net.apPass, "demo1234"); net.portalActive = true; }
void netStopPortal() { net.portalActive = false; }
void netForget() { net.ssid[0] = 0; }
bool netNeedsAwake() { return false; }
bool netBusy() { return net.syncing; }

// --shot out.bmp CMDS: run UI commands (uiDebugCmd letters, '+' scrolls down 300 px, 'n' night), save a BMP, quit.
static void saveShot(const char *path) {
  lv_draw_buf_t *b = lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_XRGB8888);
  if (!b) return;
  SDL_Surface *sf = SDL_CreateRGBSurfaceWithFormatFrom(b->data, 466, 466, 32, b->header.stride, SDL_PIXELFORMAT_ARGB8888);
  SDL_SaveBMP(sf, path);
  SDL_FreeSurface(sf);
  lv_draw_buf_destroy(b);
}

int main(int argc, char **argv) {
  lv_init();
  lv_tick_set_cb([]() -> uint32_t { return millis(); });   // animations need a clock
  lv_display_t *d = lv_sdl_window_create(466, 466);
  lv_sdl_window_set_title(d, "Watch simulator");
  lv_sdl_mouse_create();

  cfg.face = 1;   // start on the Modular face
  hw.battPresent = true; hw.battPercent = 82; hw.imuOk = hw.touchOk = hw.rtcOk = hw.pmuOk = true;
  strcpy(net.ssid, "Home Wi-Fi");
  strcpy(net.city, "Houston");
  fillWeather();
  { struct tm t; clockNow(t);   // a plausible day of steps up to now
    static const uint16_t shape[] = {0, 0, 0, 0, 0, 0, 120, 640, 910, 300, 260, 410, 780, 520, 230, 260, 380, 900, 1100, 640, 300, 150, 60, 0};
    for (int h = 0; h <= t.tm_hour; h++) { hw.stepsHour[h] = shape[h]; hw.steps += shape[h]; } }

  uiBegin();

  // Round glass: a thick black ring on the top layer hides the square corners.
  lv_obj_t *mask = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(mask);
  lv_obj_set_size(mask, 466 + 400, 466 + 400);
  lv_obj_center(mask);
  lv_obj_set_style_radius(mask, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_border_width(mask, 200, 0);
  lv_obj_set_style_border_color(mask, lv_color_black(), 0);
  lv_obj_remove_flag(mask, LV_OBJ_FLAG_CLICKABLE);

  if (argc >= 3 && !strcmp(argv[1], "--shot")) {
    for (int i = 0; i < 30; i++) { lv_timer_handler(); delay(10); }
    for (const char *c = argc > 3 ? argv[3] : ""; *c; c++) {
      if (*c == '+') { lv_obj_t *sc = lv_screen_active(); lv_obj_scroll_by(sc, 0, -300, LV_ANIM_OFF); }
      else if (*c == 'n') { nightMode = true; fillWeather(); }
      else if (*c == 'a') { cfg.face = 0; }
      else if (*c == 'C') { hw.charging = hw.usb = true; uiChargeView(true); }
      else uiDebugCmd(*c);
      for (int i = 0; i < 60; i++) { uiTick(); uiCombStep(); lv_timer_handler(); delay(5); }
    }
    uiTick();
    for (int i = 0; i < 30; i++) { lv_timer_handler(); delay(5); }
    saveShot(argv[2]);
    return 0;
  }
  printf("Watch simulator. Mouse = finger. Space = crown, R = face, W = weather update, D = day/night, H = 12/24 h, C = charger\n");
  uint32_t tSec = 0;
  bool prev[SDL_NUM_SCANCODES] = {};
  for (;;) {
    const Uint8 *k = SDL_GetKeyboardState(nullptr);
    auto pressed = [&](SDL_Scancode s) { bool p = k[s] && !prev[s]; prev[s] = k[s]; return p; };
    if (pressed(SDL_SCANCODE_SPACE)) uiCrown();
    if (pressed(SDL_SCANCODE_R)) uiDebugCmd('f');
    if (pressed(SDL_SCANCODE_W)) netRequestSync();
    if (pressed(SDL_SCANCODE_D)) { nightMode = !nightMode; fillWeather(); }
    if (pressed(SDL_SCANCODE_H)) cfg.h24 = !cfg.h24;
    if (pressed(SDL_SCANCODE_C)) { hw.charging = hw.usb = !hw.usb; uiChargeView(hw.usb); }   // plug / unplug
    { static bool down = false;   // a tap on the charging screen brings back the face, like on the watch
      const bool d = SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON(SDL_BUTTON_LEFT);
      if (d && !down && uiChargeActive()) uiChargeView(false);
      down = d; }
    if (pressed(SDL_SCANCODE_ESCAPE)) break;
    if (net.syncing && millis() > fakeSyncUntil) { net.syncing = false; fillWeather(); }
    if (millis() - tSec >= 1000) { tSec = millis(); uiTick(); }
    uiTimerCheck();
    uiCombStep();
    uiTransitionStep();
    uint32_t idle = lv_timer_handler();
    delay(idle > 5 ? 5 : idle);
  }
  return 0;
}
