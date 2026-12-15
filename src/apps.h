#pragma once
#include "watch.h"

// Shared UI helpers (ui.cpp)
lv_obj_t *uiScreen();
lv_obj_t *uiLabel(lv_obj_t *p, const lv_font_t *f, lv_color_t c, const char *txt);
lv_obj_t *uiButton(lv_obj_t *p, const char *txt, lv_color_t bg, lv_color_t fg, int w, int h, lv_event_cb_t cb, void *ud);
void uiOpenApp(lv_obj_t *scr);
void uiBackToGrid();
void uiBackToFace();

// Apps (apps.cpp): each returns a new screen, deleted when the user leaves it.
lv_obj_t *appStopwatch();
lv_obj_t *appTimer();
lv_obj_t *appCalculator();
lv_obj_t *appWeather();
lv_obj_t *appFlashlight();
lv_obj_t *appSettings();
lv_obj_t *appMotion();
lv_obj_t *appSteps();
lv_obj_t *appNotifications();   // = the Notification Center (notif.cpp)

// Notifications (notif.cpp). The store and ANCS live in ble.cpp (ble.h).
lv_obj_t *notifCenterScreen();      // list of grouped notification cards; a new screen each call, deleted when left
void uiOpenNotifCenter();           // swipe down on the face (ui.cpp)
void notifTick();                   // once a second from uiTick
bool uiNotifOverlayOpen();          // a detail card is showing
void uiNotifBack();                 // close it with a slide (crown)
void notifDebugCmd(char c);         // serial / simulator hooks
// Full-screen objects on lv_layer_top() slide in/out with the DMA transition path (ui.cpp)
void uiOverlayIn(lv_obj_t *root, int dx, int dy);
void uiOverlayOut(lv_obj_t *root, int dx, int dy);
lv_obj_t *appMusic();
lv_obj_t *appCalendar();

// Drawing helpers shared by the face, the app grid and the apps (apps.cpp)
enum WxKind { WX_CLEAR, WX_PARTLY, WX_CLOUDY, WX_FOG, WX_RAIN, WX_SNOW, WX_STORM };
WxKind wxKind(int code);
lv_obj_t *wxIcon(lv_obj_t *p, int code, bool day, int size);   // drawn from shapes, no image assets
void fmtThousands(char *b, size_t n, uint32_t v);               // 12345 -> "12,345"
void fmtClock(char *b, size_t n, int minutes);                  // minutes after midnight -> "6:42 AM" / "18:42"
lv_color_t tempColor(int f);
void appsTick();
