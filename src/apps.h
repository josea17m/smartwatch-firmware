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
lv_obj_t *appWifi();
lv_obj_t *appSettings();
lv_obj_t *appMotion();
void appsTick();
