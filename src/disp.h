#pragma once
#include <Arduino.h>
#include <lvgl.h>

#define DISP_W 466
#define DISP_H 466

lv_display_t *dispBegin(uint8_t brightness);   // also creates the LVGL display
void dispBrightness(uint8_t v);
void dispPower(bool on);
extern volatile uint32_t dispFlushUs;          // time spent in DMA transfers (stats)

// Fast full-screen slide between two snapshots (RGB565, panel byte order), bypassing LVGL.
// Only call while LVGL is not rendering.
void dispSlide(const uint16_t *oldImg, const uint16_t *newImg, int dx, int dy, int shift);
void dispWaitIdle();
const uint16_t *dispShadow();   // current panel contents (panel byte order), or nullptr

// Opaque sprites on a black screen, composed band by band straight into DMA (bypassing LVGL).
struct DispSprite { int16_t x, y, w, h; uint16_t stride; const uint16_t *px; };   // stride in pixels
void dispSprites(const DispSprite *s, int n);
