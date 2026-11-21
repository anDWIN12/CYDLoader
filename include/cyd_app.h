// cyd_app.h - CydLoader app API (header-only). Copy this file into your app project.
#pragma once
#include <Arduino.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "esp_partition.h"
#include "esp_system.h"

#ifndef ESP_ARDUINO_VERSION_MAJOR
#define ESP_ARDUINO_VERSION_MAJOR 2
#endif

// ---- CYD pins ----
#define CYD_PIN_BL   21
#define CYD_BL_CH    7
#define CYD_T_CLK    25
#define CYD_T_MOSI   32
#define CYD_T_MISO   39
#define CYD_T_CS     33

// Calibration reference points (screen px, TFT_eSPI rotation 1 = 320x240)
#define CYD_CAL_X0 20
#define CYD_CAL_X1 300
#define CYD_CAL_Y0 20
#define CYD_CAL_Y1 220

#define CYD_CFG_MAGIC   0x43594443u
#define CYD_CFG_VERSION 1
#define CYD_NSLOTS_MAX  3   // slot entries reserved in CydConfig (keeps the struct layout stable)
#define CYD_NSLOTS      1   // OTA slots actually present in partitions.csv

typedef struct {
  char     name[24];
  uint32_t size;
  uint32_t mtime;
  uint32_t used;
  uint8_t  valid;
  uint8_t  pad[3];
} CydSlot;

typedef struct {
  uint32_t magic;
  uint16_t version;
  uint16_t size;
  uint8_t  cal_valid;
  uint8_t  cal_swap;
  uint8_t  brightness;    // 5..100 (%)
  uint8_t  timeout_idx;   // 0 never, 1 30s, 2 60s, 3 5min
  uint8_t  autosync;      // launcher: save app data to SD whenever it starts
  uint8_t  orient;        // 0 landscape, 1 portrait, 2 landscape+180, 3 portrait+180
  uint8_t  reserved1[2];
  int16_t  cal_x0, cal_x1, cal_y0, cal_y1;
  char     data_owner[24];
  uint32_t data_crc;
  uint32_t use_counter;
  CydSlot  slots[CYD_NSLOTS_MAX];
  uint8_t  reserved[32];
  uint32_t crc;           // must stay last
} CydConfig;

static inline uint32_t cyd_crc32(uint32_t crc, const uint8_t* p, size_t n) {
  static const uint32_t t[16] = {
    0x00000000,0x1DB71064,0x3B6E20C8,0x26D930AC,0x76DC4190,0x6B6B51F4,0x4DB26158,0x5005713C,
    0xEDB88320,0xF00F9344,0xD6D6A3E8,0xCB61B38C,0x9B64C2B0,0x86D3D2D4,0xA00AE278,0xBDBDF21C };
  crc = ~crc;
  while (n--) {
    uint8_t b = *p++;
    crc = t[(crc ^ b) & 0x0F] ^ (crc >> 4);
    crc = t[(crc ^ (b >> 4)) & 0x0F] ^ (crc >> 4);
  }
  return ~crc;
}

static inline const esp_partition_t* cyd_part(const char* label) {
  return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
}
// Your 256 KB "virtual flash". Raw access, or mount LittleFS with label "appdata".
static inline const esp_partition_t* cyd_appdata_partition() { return cyd_part("appdata"); }

// ---- config ----
static inline void cyd_cfg_defaults(CydConfig* c) {
  memset(c, 0, sizeof(*c));
  c->magic = CYD_CFG_MAGIC; c->version = CYD_CFG_VERSION; c->size = sizeof(*c);
  c->brightness = 80; c->autosync = 1;
}
static inline bool cyd_cfg_read(CydConfig* c) {
  const esp_partition_t* p = cyd_part("cydcfg");
  if (!p || esp_partition_read(p, 0, c, sizeof(*c)) != ESP_OK) return false;
  if (c->magic != CYD_CFG_MAGIC || c->version != CYD_CFG_VERSION || c->size != sizeof(*c)) return false;
  return c->crc == cyd_crc32(0, (const uint8_t*)c, offsetof(CydConfig, crc));
}
// LAUNCHER ONLY - apps must treat the config as read-only.
static inline bool cyd_cfg_write(CydConfig* c) {
  const esp_partition_t* p = cyd_part("cydcfg");
  if (!p) return false;
  c->magic = CYD_CFG_MAGIC; c->version = CYD_CFG_VERSION; c->size = sizeof(*c);
  c->crc = cyd_crc32(0, (const uint8_t*)c, offsetof(CydConfig, crc));
  if (esp_partition_erase_range(p, 0, 4096) != ESP_OK) return false;
  return esp_partition_write(p, 0, c, sizeof(*c)) == ESP_OK;
}
// Cached read-only config for apps; nullptr if the launcher never wrote one.
static inline const CydConfig* cyd_cfg() {
  static CydConfig c; static int st = 0;
  if (!st) st = cyd_cfg_read(&c) ? 1 : 2;
  return st == 1 ? &c : nullptr;
}

// ---- backlight ----
static inline void cyd_backlight_apply(uint8_t pct) {
  if (pct > 100) pct = 100;
  uint32_t duty = (uint32_t)pct * 255 / 100;
  static bool attached = false;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  if (!attached) { ledcAttach(CYD_PIN_BL, 5000, 8); attached = true; }
  ledcWrite(CYD_PIN_BL, duty);
#else
  if (!attached) { ledcSetup(CYD_BL_CH, 5000, 8); ledcAttachPin(CYD_PIN_BL, CYD_BL_CH); attached = true; }
  ledcWrite(CYD_BL_CH, duty);
#endif
}

// ---- touch (XPT2046, bit-banged) ----
static inline void cyd_touch_begin() {
  pinMode(CYD_T_CLK, OUTPUT); pinMode(CYD_T_MOSI, OUTPUT);
  pinMode(CYD_T_CS, OUTPUT);  pinMode(CYD_T_MISO, INPUT);
  digitalWrite(CYD_T_CS, HIGH); digitalWrite(CYD_T_CLK, LOW);
}
static inline uint16_t cyd_xpt_xfer(uint8_t cmd) {
  digitalWrite(CYD_T_CS, LOW);
  for (int i = 7; i >= 0; i--) {
    digitalWrite(CYD_T_MOSI, (cmd >> i) & 1);
    digitalWrite(CYD_T_CLK, HIGH); delayMicroseconds(1); digitalWrite(CYD_T_CLK, LOW);
  }
  uint16_t v = 0;
  for (int i = 0; i < 16; i++) {
    digitalWrite(CYD_T_CLK, HIGH); delayMicroseconds(1);
    v = (v << 1) | (digitalRead(CYD_T_MISO) ? 1 : 0);
    digitalWrite(CYD_T_CLK, LOW);
  }
  digitalWrite(CYD_T_CS, HIGH);
  return (v >> 3) & 0x0FFF;
}
// Raw ADC values (axes unlabeled; calibration resolves swap/invert). false = not touched.
static inline bool cyd_touch_raw(int* a, int* b) {
  int z1 = cyd_xpt_xfer(0xB1), z2 = cyd_xpt_xfer(0xC1);
  if (z1 + 4095 - z2 < 400) { cyd_xpt_xfer(0x90); return false; }
  cyd_xpt_xfer(0x91); cyd_xpt_xfer(0xD1);               // dummy conversions
  long sa = 0, sb = 0;
  for (int i = 0; i < 4; i++) { sa += cyd_xpt_xfer(0x91); sb += cyd_xpt_xfer(0xD1); }
  cyd_xpt_xfer(0x90);
  *a = sa / 4; *b = sb / 4;
  return true;
}
// Raw -> screen coords. rotation: 1 or 3 (landscape). Returns false if uncalibrated.
static inline bool cyd_touch_xy(const CydConfig* c, int rotation, int ra, int rb, int* x, int* y) {
  if (!c || !c->cal_valid) return false;
  int rx = c->cal_swap ? rb : ra, ry = c->cal_swap ? ra : rb;
  int dx = c->cal_x1 - c->cal_x0, dy = c->cal_y1 - c->cal_y0;
  if (!dx || !dy) return false;
  long sx = CYD_CAL_X0 + (long)(rx - c->cal_x0) * (CYD_CAL_X1 - CYD_CAL_X0) / dx;
  long sy = CYD_CAL_Y0 + (long)(ry - c->cal_y0) * (CYD_CAL_Y1 - CYD_CAL_Y0) / dy;
  if (sx < 0) sx = 0; if (sx > 319) sx = 319;
  if (sy < 0) sy = 0; if (sy > 239) sy = 239;
  switch (rotation & 3) {
    case 0:  *x = 239 - sy; *y = sx;       break;   // portrait
    case 1:  *x = sx;       *y = sy;       break;   // landscape
    case 2:  *x = sy;       *y = 319 - sx; break;   // portrait +180
    default: *x = 319 - sx; *y = 239 - sy; break;   // landscape +180
  }
  return true;
}
// One-call touch read using the launcher's calibration.
static inline bool cyd_touch_get(int rotation, int* x, int* y) {
  int a, b;
  if (!cyd_touch_raw(&a, &b)) return false;
  return cyd_touch_xy(cyd_cfg(), rotation, a, b, x, y);
}

// ---- orientation ----
// Orientation setting (0 landscape, 1 portrait, 2 landscape+180, 3 portrait+180) -> TFT_eSPI rotation.
static inline uint8_t cyd_orient_to_rotation(uint8_t o) {
  static const uint8_t m[4] = {1, 0, 3, 2};
  return m[o & 3];
}
// The user's chosen TFT_eSPI rotation (1 = landscape if no config). Use: tft.setRotation(cyd_rotation());
static inline uint8_t cyd_rotation() {
  const CydConfig* c = cyd_cfg();
  return c ? cyd_orient_to_rotation(c->orient) : 1;
}
// Touch read in the user's chosen orientation.
static inline bool cyd_touch_get(int* x, int* y) { return cyd_touch_get(cyd_rotation(), x, y); }

// ---- leaving the app ----
// Erases otadata so the bootloader falls back to the launcher (factory app), then reboots.
static inline void cyd_exit_to_menu() {
  const esp_partition_t* o = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
  if (o) esp_partition_erase_range(o, 0, o->size);
  esp_restart();
}
// Hold the screen touched at power-up/reset for hold_ms to drop back to the menu.
static inline void cyd_menu_if_touched(uint16_t hold_ms = 800) {
  cyd_touch_begin();
  uint32_t t0 = millis(); int a, b;
  while (cyd_touch_raw(&a, &b)) {
    if (millis() - t0 >= hold_ms) cyd_exit_to_menu();
    delay(10);
  }
}
// Call once in setup() right after tft.init(): hold-to-menu check, touch pins, backlight.
static inline void cyd_app_begin() {
  cyd_menu_if_touched();
  const CydConfig* c = cyd_cfg();
  cyd_backlight_apply(c ? c->brightness : 80);
}
