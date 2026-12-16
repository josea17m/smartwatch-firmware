// Watch UI simulator: the real ui.cpp/apps.cpp in a 466x466 SDL window with sample data.
// Mouse = finger (drag to swipe). Keys: Space = crown button, R = raise (go to face),
// S = sample notifications, P = arrival card, N = Notification Center, W = run a fake weather update, D = toggle day/night, H = toggle 12/24 h, C = plug/unplug charger, Esc = quit.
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
void fmtAgo(char *b, size_t n, uint32_t ms) { snprintf(b, n, ms < 60000 ? "just now" : "%lu min ago", (unsigned long)(ms / 60000)); }
void netBegin() {}
void netSetUtcOffset(int32_t) {}

// ---- BLE stubs: a connected iPhone with the WatchLink app, sample music and calendar ----
#include "../src/ble.h"
void hwKickLoop() {}
bool bleConnected() { return true; }
bool bleAppLinked() { return true; }
bool bleUp() { return true; }
int bleBondCount() { return 1; }
void bleForget() {}
void bleSetEnabled(bool) {}
void bleAskPhone(uint8_t what) { if (what & NEED_WEATHER) fakeSyncUntil = millis() + 1500; }
void bleAskPhoneIfStale(uint8_t) {}
bool bleFindPhone() { return true; }
uint32_t bleFindPhoneSentAt() { return 0; }
bool hwNightQuiet() { return false; }
bool hwScreenOn() { return true; }
// Notification store with the same semantics as ble.cpp (newest first, ids, unread, revision), filled by simSampleNotifs().
static Notif simStore[NOTIF_MAX];
static int simN = 0;
static uint32_t simNextId = 1, simRev = 0;
int notifCount() { return simN; }
const Notif *notifAt(int i) { return i >= 0 && i < simN ? &simStore[i] : nullptr; }
int notifIndexOfId(uint32_t id) { for (int i = 0; i < simN; i++) if (simStore[i].id == id) return i; return -1; }
uint32_t notifRevision() { return simRev; }
int notifUnread() { int n = 0; for (int i = 0; i < simN; i++) n += simStore[i].unread; return n; }
void notifMarkRead(uint32_t id) { for (int i = 0; i < simN; i++) if (!id || simStore[i].id == id) simStore[i].unread = false; }
void notifClear() { simN = 0; simRev++; }
void notifRemoveAt(int i) { if (i < 0 || i >= simN) return; memmove(&simStore[i], &simStore[i + 1], (simN - i - 1) * sizeof(Notif)); simN--; simRev++; }
void notifClearAt(int i) { notifRemoveAt(i); }
void notifClearAll() { notifClear(); }
static void simAdd(const char *appId, const char *app, const char *title, const char *sub, const char *body, int agoS, bool unread = true) {
  if (simN == NOTIF_MAX) simN--;
  memmove(&simStore[1], &simStore[0], simN * sizeof(Notif));
  Notif &n = simStore[0];
  n = {};
  n.id = simNextId++;
  n.when = (uint32_t)time(nullptr) - agoS;
  n.unread = unread;
  strlcpy(n.appId, appId, sizeof n.appId); strlcpy(n.app, app, sizeof n.app);
  strlcpy(n.title, title, sizeof n.title); strlcpy(n.sub, sub, sizeof n.sub); strlcpy(n.body, body, sizeof n.body);
  simN++; simRev++;
}
// Oldest first (each add goes to the front).
static void simSampleNotifs() {
  simN = 0;
  simAdd("com.apple.mobilemail", "Mail", "Factura de diciembre", "Iberdrola", "Su factura de diciembre ya est\xc3\xa1 disponible. Importe: 48,20 \xe2\x82\xac. Fecha de cargo: 3 de enero.", 26 * 3600);
  simAdd("com.apple.MobileSMS", "Messages", "Banco Sabadell", "", "Tu c\xc3\xb3""digo de verificaci\xc3\xb3n es 482913. No lo compartas con nadie.", 3 * 3600);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "Equipo Piscinas", "Luis", "Ma\xc3\xb1""ana a las 9 estamos en la obra de Pozuelo.", 70 * 60);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "Equipo Piscinas", "Marta", "\xc2\xbf""Alguien tiene el presupuesto de la depuradora?", 52 * 60);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "Pap\xc3\xa1", "", "Llama cuando puedas, no es urgente \xe2\x80\x93 solo quer\xc3\xad""a saber c\xc3\xb3mo vas.", 9 * 60);
  simAdd("com.apple.MobileSMS", "Messages", "Mar\xc3\xad""a L\xc3\xb3pez", "", "Nos vemos a las 8 en el restaurante, \xc2\xa1no llegues tarde!", 2 * 60);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "Jos\xc3\xa9 Garc\xc3\xad""a", "Mam\xc3\xa1",
         "\xc2\xbf""C\xc3\xb3mo est\xc3\xa1s? Te escribo porque ma\xc3\xb1""ana por la ma\xc3\xb1""ana tengo que llevar el coche al taller y no s\xc3\xa9 si podr\xc3\xa1s "
         "recoger a la ni\xc3\xb1""a del colegio a la salida, sobre las cinco y media. Si no puedes, no pasa nada, se lo digo a la abuela; "
         "pero av\xc3\xadsame hoy antes de las nueve para organizarlo todo. Adem\xc3\xa1s, ayer vi unas \xe2\x80\x9czapatillas\xe2\x80\x9d que te van a "
         "encantar, cuestan solo 39,95 \xe2\x82\xac en la tienda de la esquina... \xc2\xa1Un beso enorme y gracias por todo! "
         "P.D.: el domingo comemos todos en casa de los t\xc3\xados, as\xc3\xad que reserva la tarde.", 20);
}

// Thread samples (replace the store). 'T': others + "José García" with 3 WhatsApp messages. 'G': WhatsApp group "Familia".
static void simThreadNotifs() {
  simN = 0;
  simAdd("com.apple.mobilemail", "Mail", "Factura de diciembre", "Iberdrola", "Su factura de diciembre ya est\xc3\xa1 disponible. Importe: 48,20 \xe2\x82\xac.", 26 * 3600, false);
  simAdd("com.apple.MobileSMS", "Messages", "Banco Sabadell", "", "Tu c\xc3\xb3""digo de verificaci\xc3\xb3n es 482913. No lo compartas con nadie.", 3 * 3600, false);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "Equipo Piscinas", "Luis", "Ma\xc3\xb1""ana a las 9 estamos en la obra de Pozuelo.", 70 * 60, false);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "Equipo Piscinas", "Marta", "\xc2\xbf""Alguien tiene el presupuesto de la depuradora?", 52 * 60, false);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "Pap\xc3\xa1", "", "Llama cuando puedas, no es urgente.", 9 * 60);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "José García", "", "Hola, \xc2\xbfsigues por Madrid esta semana?", 14 * 60);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", " JOSÉ GARCÍA ", "", "Estoy libre el jueves por la tarde. \xc2\xbfQuedamos para tomar un caf\xc3\xa9?", 6 * 60);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "José García", "", "Te dejo la direcci\xc3\xb3n del sitio nuevo, est\xc3\xa1 cerca de Atocha. \xc2\xa1Te va a encantar!", 40);
}
static void simGroupNotifs() {
  simN = 0;
  simAdd("com.apple.MobileSMS", "Messages", "María López", "", "Nos vemos a las 8 en el restaurante.", 2 * 3600, false);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "Familia", "Mamá", "¿Quién trae el postre el domingo?", 25 * 60);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "Familia", "Tía Carmen", "Yo hago la tarta de queso, como siempre.", 11 * 60);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "Familia", "Mamá", "Yo ya tengo el pan y el vino.", 5 * 60);
  simAdd("net.whatsapp.WhatsApp", "WhatsApp", "familia", "Tía Carmen", "Llego sobre las dos, no empecéis sin mí.", 20);
}

static CalEvent calSample[3];
int calCount() { return 3; }
const CalEvent *calAt(int i) { return i >= 0 && i < 3 ? &calSample[i] : nullptr; }
bool calKnown() { return true; }
uint32_t calUpdatedAt() { return 1; }
static MusicState musicSample = {true, true, true, "Music", "Blinding Lights", "The Weeknd", 200, 65, 83, 1.0f, 0, 1};
const MusicState &musicState() { return musicSample; }
float musicElapsed() { return 83 + millis() / 1000.0f; }
void musicCommand(MusicCmd c) { if (c == MC_TOGGLE) musicSample.playing = !musicSample.playing; }
static void fillCalendar() {
  const time_t now = time(nullptr), day = now - now % 86400;
  calSample[0] = {(uint32_t)(now - 600), (uint32_t)(now + 1800), false, "Standup", "Room 2"};
  calSample[1] = {(uint32_t)(day + 15 * 3600), (uint32_t)(day + 16 * 3600), false, "Dentist appointment, long title", ""};
  calSample[2] = {(uint32_t)(day + 86400), (uint32_t)(day + 2 * 86400), true, "Maria's birthday", ""};
}

// --shot out.bmp CMDS: run UI commands (uiDebugCmd letters, '+' scrolls down 300 px, 'n' night), save a BMP, quit.
static void saveShot(const char *path) {
  // active screen + lv_layer_top() (notification cards, the round mask) composed like the display does
  lv_draw_buf_t *b = lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_XRGB8888);
  lv_draw_buf_t *t = lv_snapshot_take(lv_layer_top(), LV_COLOR_FORMAT_ARGB8888);
  if (!b) return;
  if (t) {
    for (int y = 0; y < 466; y++) {
      uint8_t *d = (uint8_t *)b->data + y * b->header.stride;
      const uint8_t *s = (const uint8_t *)t->data + y * t->header.stride;
      for (int x = 0; x < 466; x++, d += 4, s += 4) {
        const int a = s[3];
        for (int k = 0; k < 3; k++) d[k] = (uint8_t)((s[k] * a + d[k] * (255 - a)) / 255);
      }
    }
    lv_draw_buf_destroy(t);
  }
  SDL_Surface *sf = SDL_CreateRGBSurfaceWithFormatFrom(b->data, 466, 466, 32, b->header.stride, SDL_PIXELFORMAT_ARGB8888);
  SDL_SaveBMP(sf, path);
  SDL_FreeSurface(sf);
  lv_draw_buf_destroy(b);
}

// Synthetic finger for --shot scripts: SDL mouse events through the real LVGL pointer driver.
static void simPump(int n) { for (int i = 0; i < n; i++) { uiTick(); uiCombStep(); lv_timer_handler(); delay(12); } }
static void simMouse(Uint32 type, int x, int y) {
  SDL_Event e = {};
  e.type = type;
  static Uint32 wid = 0; if (!wid) for (Uint32 i = 1; i < 20 && !wid; i++) if (SDL_GetWindowFromID(i)) wid = i;
  e.button.windowID = wid;
  if (type == SDL_MOUSEMOTION) { e.motion.x = x; e.motion.y = y; e.motion.windowID = e.button.windowID; }
  else { e.button.button = SDL_BUTTON_LEFT; e.button.x = x; e.button.y = y; e.button.state = type == SDL_MOUSEBUTTONDOWN ? SDL_PRESSED : SDL_RELEASED; }
  SDL_PushEvent(&e);
}
static void simDrag(int x0, int y0, int x1, int y1, int steps = 3) {
  simMouse(SDL_MOUSEMOTION, x0, y0); simPump(2);
  simMouse(SDL_MOUSEBUTTONDOWN, x0, y0); simPump(2);
  for (int i = 1; i <= steps; i++) { simMouse(SDL_MOUSEMOTION, x0 + (x1 - x0) * i / steps, y0 + (y1 - y0) * i / steps); simPump(1); }
  simMouse(SDL_MOUSEBUTTONUP, x1, y1); simPump(3);
}

int main(int argc, char **argv) {
  lv_init();
  lv_tick_set_cb([]() -> uint32_t { return millis(); });   // animations need a clock
  lv_display_t *d = lv_sdl_window_create(466, 466);
  lv_sdl_window_set_title(d, "Watch simulator");
  lv_sdl_mouse_create();

  cfg.face = 1;   // start on the Modular face
  hw.battPresent = true; hw.battPercent = 82; hw.imuOk = hw.touchOk = hw.rtcOk = hw.pmuOk = true;
  fillCalendar();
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
      else if (*c == 'S') simSampleNotifs();                    // 7 sample notifications from 4 apps
      else if (*c == '<') simDrag(330, 190, 100, 190);          // swipe left on the first card
      else if (*c == '>') simDrag(100, 300, 380, 300);          // swipe right: back / close
      else if (*c == '^') simDrag(233, 380, 233, 120);          // swipe up
      else if (*c == '_') simDrag(233, 120, 233, 380);          // swipe down
      else if (*c == '1') simDrag(233, 200, 233, 200, 1);       // tap
      else if (*c == '2') simDrag(233, 322, 233, 322, 1);       // tap on the stack strip
      else if (*c == '3') simDrag(233, 405, 233, 405, 1);       // tap on the pager pill / low button
      else if (*c == 'T') simThreadNotifs();                    // thread sample: 3 messages from "José García" + others
      else if (*c == 'G') simGroupNotifs();                     // thread sample: group chat with 2 senders
      else if (*c == 'Z') notifClear();                         // empty store
      else if (*c == 'x') { simAdd("com.apple.MobileSMS", "Messages", "Ana", "", "Ya llegu\xc3\xa9", 5); }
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
    if (pressed(SDL_SCANCODE_W)) bleAskPhone(NEED_WEATHER);
    if (pressed(SDL_SCANCODE_S)) simSampleNotifs();          // fill the store with sample notifications
    if (pressed(SDL_SCANCODE_P)) uiDebugCmd('R');            // pop up the next stored notification (arrival card)
    if (pressed(SDL_SCANCODE_N)) uiDebugCmd('U');            // Notification Center (or swipe down on the face)
    if (pressed(SDL_SCANCODE_D)) { nightMode = !nightMode; fillWeather(); }
    if (pressed(SDL_SCANCODE_H)) cfg.h24 = !cfg.h24;
    if (pressed(SDL_SCANCODE_C)) { hw.charging = hw.usb = !hw.usb; uiChargeView(hw.usb); }   // plug / unplug
    { static bool down = false;   // a tap on the charging screen brings back the face, like on the watch
      const bool d = SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON(SDL_BUTTON_LEFT);
      if (d && !down && uiChargeActive()) uiChargeView(false);
      down = d; }
    if (pressed(SDL_SCANCODE_ESCAPE)) break;
    if (fakeSyncUntil && millis() > fakeSyncUntil) { fakeSyncUntil = 0; fillWeather(); }
    if (millis() - tSec >= 1000) { tSec = millis(); uiTick(); }
    uiTimerCheck();
    uiCombStep();
    uiTransitionStep();
    uint32_t idle = lv_timer_handler();
    delay(idle > 5 ? 5 : idle);
  }
  return 0;
}
