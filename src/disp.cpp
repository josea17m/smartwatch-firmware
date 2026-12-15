// CO5300 AMOLED over QSPI with ESP-IDF esp_lcd: asynchronous DMA transfers.
// The flush callback queues the transfer and returns at once, so LVGL renders the
// next chunk into the other buffer while the previous one is still being sent.
// Init sequence and column offset (6) taken from Arduino_GFX's Arduino_CO5300.
#include "disp.h"
#include <driver/spi_master.h>
#include <driver/gpio.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_io_spi.h>

#define LCD_HOST SPI2_HOST
#define PIN_CS 12
#define PIN_SCK 38
#define PIN_D0 4
#define PIN_D1 5
#define PIN_D2 6
#define PIN_D3 7
#define PIN_RST 39
#define COL_OFFSET 6
#define PCLK_HZ (80 * 1000 * 1000)

static esp_lcd_panel_io_handle_t io = nullptr;
static lv_display_t *disp = nullptr;
volatile uint32_t dispFlushUs = 0;
static uint32_t flushStart = 0;
static volatile uint32_t dmaSent = 0, dmaDone = 0;
static uint16_t *bufs[2] = {nullptr, nullptr};
static size_t bufLinesG = 0;
static uint16_t *shadow = nullptr;   // copy of what is on the panel (PSRAM), used as the "from" image of transitions

static void cmd(uint8_t c, const uint8_t *data = nullptr, size_t len = 0) {
  esp_lcd_panel_io_tx_param(io, (0x02u << 24) | ((uint32_t)c << 8), data, len);
}
static void cmd1(uint8_t c, uint8_t v) { cmd(c, &v, 1); }

static bool IRAM_ATTR colorDone(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t *, void *) {
  dispFlushUs += micros() - flushStart;
  dmaDone = dmaDone + 1;
  lv_display_flush_ready(disp);
  return false;
}

static void flushCb(lv_display_t *d, const lv_area_t *a, uint8_t *px) {
  const int32_t w = lv_area_get_width(a), h = lv_area_get_height(a);
  const uint16_t x1 = a->x1 + COL_OFFSET, x2 = a->x2 + COL_OFFSET;
  const uint8_t col[] = {(uint8_t)(x1 >> 8), (uint8_t)x1, (uint8_t)(x2 >> 8), (uint8_t)x2};
  const uint8_t row[] = {(uint8_t)(a->y1 >> 8), (uint8_t)a->y1, (uint8_t)(a->y2 >> 8), (uint8_t)a->y2};
  if (shadow) {
    const uint16_t *src = (const uint16_t *)px;
    for (int32_t r = 0; r < h; r++) memcpy(shadow + (a->y1 + r) * DISP_W + a->x1, src + r * w, w * 2);
  }
  cmd(0x2A, col, 4);   // waits for the previous colour transfer before sending
  cmd(0x2B, row, 4);
  flushStart = micros();
  dmaSent = dmaSent + 1;
  esp_lcd_panel_io_tx_color(io, (0x32u << 24) | (0x2Cu << 8), px, w * h * 2);
}

static void setWindow(int x1, int y1, int x2, int y2) {
  x1 += COL_OFFSET; x2 += COL_OFFSET;
  const uint8_t col[] = {(uint8_t)(x1 >> 8), (uint8_t)x1, (uint8_t)(x2 >> 8), (uint8_t)x2};
  const uint8_t row[] = {(uint8_t)(y1 >> 8), (uint8_t)y1, (uint8_t)(y2 >> 8), (uint8_t)y2};
  cmd(0x2A, col, 4);
  cmd(0x2B, row, 4);
}

// One frame of a slide between two full-screen snapshots (already in panel byte order).
// Old screen moves by `shift` px in direction (-dx,-dy); new one follows from (dx,dy).
void dispSlide(const uint16_t *oldImg, const uint16_t *newImg, int dx, int dy, int shift) {
  const int W = DISP_W, H = DISP_H;
  const int band = (int)bufLinesG;
  int k = 0;
  for (int y0 = 0; y0 < H; y0 += band, k ^= 1) {
    const int n = min(band, H - y0);
    while (dmaSent - dmaDone >= 2) { }        // buffer k still being sent
    uint16_t *dst = bufs[k];
    for (int r = 0; r < n; r++, dst += W) {
      const int y = y0 + r;
      if (dy != 0) {                           // vertical slide: whole rows from one image
        const int ys = y + dy * shift;         // row in old image
        const uint16_t *src = (ys >= 0 && ys < H) ? oldImg + ys * W : newImg + (y - dy * (H - shift)) * W;
        memcpy(dst, src, W * 2);
      } else if (dx > 0) {                     // old leaves to the left, new enters from the right
        memcpy(dst, oldImg + y * W + shift, (W - shift) * 2);
        memcpy(dst + (W - shift), newImg + y * W, shift * 2);
      } else {                                 // old leaves to the right, new enters from the left
        memcpy(dst, newImg + y * W + (W - shift), shift * 2);
        memcpy(dst + shift, oldImg + y * W, (W - shift) * 2);
      }
    }
    setWindow(0, y0, W - 1, y0 + n - 1);       // waits for the previous band's transfer
    dmaSent = dmaSent + 1;
    esp_lcd_panel_io_tx_color(io, (0x32u << 24) | (0x2Cu << 8), bufs[k], W * n * 2);
  }
}

void dispSprites(const DispSprite *s, int n) {
  const int W = DISP_W, H = DISP_H;
  const int band = (int)bufLinesG;
  int k = 0;
  for (int y0 = 0; y0 < H; y0 += band, k ^= 1) {
    const int nl = min(band, H - y0), y1 = y0 + nl;
    while (dmaSent - dmaDone >= 2) { }
    uint16_t *dst = bufs[k];
    memset(dst, 0, W * nl * 2);
    for (int i = 0; i < n; i++) {
      const DispSprite &p = s[i];
      const int ya = max<int>(p.y, y0), yb = min<int>(p.y + p.h, y1);
      if (ya >= yb) continue;
      const int xa = max<int>(p.x, 0), xb = min<int>(p.x + p.w, W);
      if (xa >= xb) continue;
      for (int y = ya; y < yb; y++)
        memcpy(dst + (y - y0) * W + xa, p.px + (y - p.y) * p.stride + (xa - p.x), (xb - xa) * 2);
    }
    setWindow(0, y0, W - 1, y1 - 1);
    dmaSent = dmaSent + 1;
    esp_lcd_panel_io_tx_color(io, (0x32u << 24) | (0x2Cu << 8), bufs[k], W * nl * 2);
  }
}

const uint16_t *dispShadow() { return shadow; }

void dispWaitIdle() { while (dmaSent != dmaDone) { } }

static void rounderCb(lv_event_t *e) {   // CO5300 needs even-aligned areas
  lv_area_t *a = (lv_area_t *)lv_event_get_param(e);
  a->x1 &= ~1; a->y1 &= ~1; a->x2 |= 1; a->y2 |= 1;
}

lv_display_t *dispBegin(uint8_t brightness) {
  // Biggest double buffer that fits in internal RAM while keeping ~90 KB free for the BLE controller and other
  // internal allocations (BLE up: ~108 KB internal still free with the NimBLE host in PSRAM, 2026-12-14).
  size_t freeInt = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
  int bufLines = 48;   // 48 lines: frees ~60 KB of internal RAM at no measurable fps cost
  while (bufLines > 24 && (size_t)DISP_W * bufLines * 2 * 2 + 90 * 1024 > heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)) bufLines -= 8;
  const size_t bufBytes = DISP_W * bufLines * 2;
  Serial.printf("[disp] internal free %u (largest %u) -> %d lines\n",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA), (unsigned)freeInt, bufLines);

  spi_bus_config_t bus = {};
  bus.data0_io_num = PIN_D0;
  bus.data1_io_num = PIN_D1;
  bus.data2_io_num = PIN_D2;
  bus.data3_io_num = PIN_D3;
  bus.sclk_io_num = PIN_SCK;
  bus.data4_io_num = bus.data5_io_num = bus.data6_io_num = bus.data7_io_num = -1;
  bus.max_transfer_sz = bufBytes + 8;
  bus.flags = SPICOMMON_BUSFLAG_QUAD;
  ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO));

  esp_lcd_panel_io_spi_config_t ioc = {};
  ioc.cs_gpio_num = PIN_CS;
  ioc.dc_gpio_num = -1;
  ioc.spi_mode = 0;
  ioc.pclk_hz = PCLK_HZ;
  ioc.trans_queue_depth = 10;
  ioc.on_color_trans_done = colorDone;
  ioc.lcd_cmd_bits = 32;
  ioc.lcd_param_bits = 8;
  ioc.flags.quad_mode = 1;
  ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &ioc, &io));

  pinMode(PIN_RST, OUTPUT);
  digitalWrite(PIN_RST, LOW);
  delay(10);
  digitalWrite(PIN_RST, HIGH);
  delay(150);

  cmd(0x11);              // sleep out
  delay(120);
  cmd1(0xFE, 0x00);
  cmd1(0xC4, 0x80);       // SPI mode control
  cmd1(0x3A, 0x55);       // 16-bit colour
  cmd1(0x53, 0x20);
  cmd1(0x63, 0xFF);       // HBM brightness
  cmd(0x29);              // display on
  cmd1(0x51, brightness);
  cmd1(0x58, 0x00);       // sunlight enhancement off

  void *b1 = heap_caps_malloc(bufBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
  void *b2 = heap_caps_malloc(bufBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
  bufs[0] = (uint16_t *)b1; bufs[1] = (uint16_t *)b2; bufLinesG = bufLines;
  shadow = (uint16_t *)heap_caps_calloc(DISP_W * DISP_H, 2, MALLOC_CAP_SPIRAM);
  Serial.printf("[disp] buffers %u B x2 %s\n", (unsigned)bufBytes, (b1 && b2) ? "ok" : "FAILED");

  disp = lv_display_create(DISP_W, DISP_H);
  lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565_SWAPPED);   // render in the panel's byte order
  lv_display_set_flush_cb(disp, flushCb);
  lv_display_set_buffers(disp, b1, b2, bufBytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
  lv_display_add_event_cb(disp, rounderCb, LV_EVENT_INVALIDATE_AREA, NULL);
  return disp;
}

void dispBrightness(uint8_t v) { cmd1(0x51, v); }
// Off = display off + sleep in (the panel then draws ~0 instead of keeping its scan running); the frame
// memory is kept. The DCS rule is 120 ms between sleep in and sleep out, and 5 ms after sleep out.
void dispPower(bool on) {
  static uint32_t lastSlp = 0;
  const uint32_t since = millis() - lastSlp;
  if (lastSlp && since < 120) delay(120 - since);
  dispWaitIdle();
  if (on) { cmd(0x11); delay(6); cmd(0x29); }   // DCS minimum after sleep out is 5 ms
  else { cmd(0x28); cmd(0x10); }
  lastSlp = millis();
}
