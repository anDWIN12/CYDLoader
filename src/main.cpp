// CydLoader launcher for ESP32-2432S028 (CYD)
#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include <TFT_eSPI.h>
#include <vector>
#include <algorithm>
#include "esp_ota_ops.h"
#include "cyd_app.h"
#include "sd_diskio.h"
#include "ff.h"
#include "diskio.h"

#define FW_VERSION "1.2"
#define SD_CS 5
#ifndef CYD_SD_CD_PIN
#define CYD_SD_CD_PIN -1          // GPIO of an optional card-detect switch, -1 = none
#endif
#ifndef CYD_SD_CD_ACTIVE_LOW
#define CYD_SD_CD_ACTIVE_LOW 1    // 1: pin reads LOW when a card is inserted
#endif
#define C_ROW 0x2124
#define C_HDR 0x0010
#define C_BTN 0x3186
#define C_ACC TFT_CYAN

TFT_eSPI tft;
CydConfig cfg;
bool sdOk = false;
const esp_partition_t* dataPart = nullptr;
uint32_t lastAct = 0;
bool dimmed = false;
int page = 0;
int W = 320, H = 240;   // current screen size (changes with orientation)

struct AppInfo { String dir; String name; uint32_t size; uint32_t mtime; };
std::vector<AppInfo> apps;

static const uint32_t TIMEOUT_MS[4] = {0, 30000, 60000, 300000};
static const char* TIMEOUT_NAME[4] = {"Never", "30 s", "1 min", "5 min"};
static const char* ORIENT_NAME[4] = {"Landscape", "Portrait", "Landscape 180", "Portrait 180"};

static void saveCfg() { cyd_cfg_write(&cfg); }
static bool inRect(int x, int y, int rx, int ry, int rw, int rh) { return x >= rx && x < rx + rw && y >= ry && y < ry + rh; }

static void applyRotation() {
  tft.setRotation(cyd_orient_to_rotation(cfg.orient));
  W = tft.width(); H = tft.height();
  tft.fillScreen(TFT_BLACK);
}

// ---------------- SD card presence / mounting ----------------
#define SD_PDRV 0   // FatFs drive number the SD library gets (first free one)

static bool sdCardPresent() {
#if CYD_SD_CD_PIN >= 0
  return digitalRead(CYD_SD_CD_PIN) == (CYD_SD_CD_ACTIVE_LOW ? LOW : HIGH);
#else
  return true;   // no detect pin: presence is found by trying to mount
#endif
}
static int sdWhy = 1;   // 0 mounted, 1 no card answering, 2 card answers but filesystem unreadable
static bool sdMount() {
  SD.end();
  SPI.begin(18, 19, 23, SD_CS);
  static const uint32_t hz[2] = {20000000, 4000000};
  sdOk = false;
  for (int i = 0; i < 2 && !sdOk; i++) sdOk = SD.begin(SD_CS, SPI, hz[i]);
  if (sdOk) sdWhy = 0;
  else {
    uint8_t pd = sdcard_init(SD_CS, &SPI, 4000000);   // does the card itself respond?
    if (pd != 0xFF) { sdWhy = 2; sdcard_uninit(pd); } else sdWhy = 1;
  }
  Serial.printf("SD mount: ok=%d why=%d\n", sdOk, sdWhy);
  return sdOk;
}
// Software presence check: read sector 0 straight from the card (bypasses FatFs caches).
static bool sdProbe() {
  static uint8_t buf[512];
  if (sdcard_num_sectors(SD_PDRV) == 0) return true;   // drive 0 is not our card: cannot probe
  return disk_read(SD_PDRV, buf, 0, 1) == RES_OK;
}
// Call periodically. Returns true when the mounted state changed.
static bool sdPoll() {
  static uint32_t last = 0;
  static bool lastPres = true;
  uint32_t gap = (CYD_SD_CD_PIN >= 0) ? 500 : (sdOk ? 1500 : 4000);
  if (millis() - last < gap) return false;
  last = millis();
  bool was = sdOk, pres = sdCardPresent();
  if (sdOk) {
    if (!pres || !sdProbe()) { SD.end(); sdOk = false; }
  } else {
#if CYD_SD_CD_PIN >= 0
    if (pres && !lastPres) sdMount();      // freshly inserted
#else
    sdMount();                             // keep trying
#endif
  }
  lastPres = pres;
  return was != sdOk;
}

// ---------------- touch events ----------------
static bool touchEvent(int& x, int& y) {
  static bool down = false;
  int a, b;
  if (!cyd_touch_raw(&a, &b)) { down = false; return false; }
  lastAct = millis();
  if (down) return false;
  down = true;
  if (dimmed) { dimmed = false; cyd_backlight_apply(cfg.brightness); return false; }  // first tap only wakes
  return cyd_touch_xy(&cfg, cyd_orient_to_rotation(cfg.orient), a, b, &x, &y);
}
static void idleTick() {
  uint32_t t = TIMEOUT_MS[cfg.timeout_idx & 3];
  if (t && !dimmed && millis() - lastAct > t) { dimmed = true; cyd_backlight_apply(3); }
}

// ---------------- drawing helpers ----------------
static void text(const char* s, int x, int y, uint8_t datum, uint16_t fg, uint16_t bg) {
  tft.setTextColor(fg, bg); tft.setTextDatum(datum); tft.drawString(s, x, y, 2);
}
static void button(int x, int y, int w, int h, const char* s, uint16_t col) {
  tft.fillRoundRect(x, y, w, h, 5, col);
  text(s, x + w / 2, y + h / 2, MC_DATUM, TFT_WHITE, col);
}
static void drawBox(const char* title, const char* l1, const char* l2) {
  int bw = W - 40, by = (H - 120) / 2;
  tft.fillRoundRect(20, by, bw, 120, 8, C_ROW);
  tft.drawRoundRect(20, by, bw, 120, 8, C_ACC);
  text(title, W / 2, by + 16, MC_DATUM, C_ACC, C_ROW);
  text(l1, W / 2, by + 44, MC_DATUM, TFT_WHITE, C_ROW);
  text(l2, W / 2, by + 62, MC_DATUM, TFT_WHITE, C_ROW);
}
static void status(const char* l1, const char* l2 = "") { drawBox("CydLoader", l1, l2); }
static void bar(int pct) {
  int bw = W - 40, by = (H - 120) / 2;
  tft.drawRect(40, by + 86, bw - 40, 16, TFT_WHITE);
  tft.fillRect(42, by + 88, ((bw - 44) * pct) / 100, 12, C_ACC);
}
static void msgBox(const char* t, const char* l1, const char* l2 = "") {
  drawBox(t, l1, l2);
  text("Tap to continue", W / 2, (H - 120) / 2 + 98, MC_DATUM, TFT_LIGHTGREY, C_ROW);
  int x, y;
  while (!touchEvent(x, y)) delay(15);
}
static bool confirm(const char* t, const char* l1, const char* l2 = "") {
  drawBox(t, l1, l2);
  int bw = W - 40, by = (H - 120) / 2, w = (bw - 48) / 2;
  int cx = 36, ox = 20 + bw - 16 - w, cy = by + 80;
  button(cx, cy, w, 32, "Cancel", C_BTN);
  button(ox, cy, w, 32, "OK", 0x03E0);
  int x, y;
  while (true) {
    if (touchEvent(x, y)) {
      if (inRect(x, y, cx, cy, w, 32)) return false;
      if (inRect(x, y, ox, cy, w, 32)) return true;
    }
    delay(15);
  }
}

// ---------------- calibration (always done in landscape) ----------------
static void waitRelease() { int a, b; while (cyd_touch_raw(&a, &b)) delay(10); delay(60); }
static void captureRaw(int& a, int& b) {
  int ra = 0, rb = 0;
  while (!cyd_touch_raw(&ra, &rb)) delay(10);
  delay(120);
  long sa = 0, sb = 0; int n = 0;
  for (int i = 0; i < 8; i++) { if (cyd_touch_raw(&ra, &rb)) { sa += ra; sb += rb; n++; } delay(10); }
  a = n ? sa / n : ra; b = n ? sb / n : rb;
  waitRelease();
}
static void drawTarget(int x, int y) {
  tft.fillScreen(TFT_BLACK);
  text("Touch the target", 160, 120, MC_DATUM, TFT_WHITE, TFT_BLACK);
  tft.drawCircle(x, y, 10, TFT_RED);
  tft.drawLine(x - 14, y, x + 14, y, TFT_RED);
  tft.drawLine(x, y - 14, x, y + 14, TFT_RED);
}
static void calibrate() {
  tft.setRotation(1);   // calibration reference frame
  const int tx[3] = {CYD_CAL_X0, CYD_CAL_X1, CYD_CAL_X1};
  const int ty[3] = {CYD_CAL_Y0, CYD_CAL_Y0, CYD_CAL_Y1};
  while (true) {
    int p[3][2];
    for (int i = 0; i < 3; i++) { drawTarget(tx[i], ty[i]); captureRaw(p[i][0], p[i][1]); }
    int dA = abs(p[1][0] - p[0][0]), dB = abs(p[1][1] - p[0][1]);
    bool sw = dB > dA;
    int x0 = sw ? p[0][1] : p[0][0], x1 = sw ? p[1][1] : p[1][0];
    int y0 = sw ? p[1][0] : p[1][1], y1 = sw ? p[2][0] : p[2][1];
    if (abs(x1 - x0) < 1000 || abs(y1 - y0) < 1000) {
      tft.fillScreen(TFT_BLACK);
      text("Calibration failed - retrying", 160, 120, MC_DATUM, TFT_RED, TFT_BLACK);
      delay(1500); continue;
    }
    cfg.cal_swap = sw; cfg.cal_x0 = x0; cfg.cal_x1 = x1; cfg.cal_y0 = y0; cfg.cal_y1 = y1;
    cfg.cal_valid = 1; saveCfg();
    tft.fillScreen(TFT_BLACK);
    text("Calibration saved", 160, 120, MC_DATUM, TFT_GREEN, TFT_BLACK);
    delay(800);
    break;
  }
  applyRotation();      // back to the user's orientation
}

// ---------------- virtual flash <-> SD ----------------
static bool allFF(const uint8_t* b, size_t n) { for (size_t i = 0; i < n; i++) if (b[i] != 0xFF) return false; return true; }

static uint32_t partCrc() {
  uint8_t* buf = (uint8_t*)malloc(4096);
  uint32_t c = 0;
  for (uint32_t off = 0; off < dataPart->size; off += 4096) {
    esp_partition_read(dataPart, off, buf, 4096);
    c = cyd_crc32(c, buf, 4096);
  }
  free(buf);
  return c;
}

// Save the current owner's virtual flash to /apps/<owner>/data.bin if it changed (or force).
static bool dumpOwner(bool force) {
  if (!sdOk || !cfg.data_owner[0] || !dataPart) return true;
  uint32_t c = partCrc();
  if (!force && c == cfg.data_crc) return true;
  status("Saving app data to SD...");
  String dir = String("/apps/") + cfg.data_owner;
  if (!SD.exists(dir)) SD.mkdir(dir);
  String tmp = dir + "/data.tmp", fin = dir + "/data.bin";
  SD.remove(tmp);
  File f = SD.open(tmp, FILE_WRITE);
  if (!f) return false;
  uint8_t* buf = (uint8_t*)malloc(4096);
  bool ok = true;
  for (uint32_t off = 0; off < dataPart->size && ok; off += 4096) {
    esp_partition_read(dataPart, off, buf, 4096);
    if (f.write(buf, 4096) != 4096) ok = false;
  }
  f.close(); free(buf);
  if (!ok) { SD.remove(tmp); return false; }
  SD.remove(fin);
  if (!SD.rename(tmp, fin)) return false;
  cfg.data_crc = c; saveCfg();
  return true;
}

// Make the virtual flash contain /apps/<dir>/data.bin (or blank) and mark <dir> as owner.
static void loadFor(const String& dir) {
  status("Loading app data...");
  String fin = "/apps/" + dir + "/data.bin";
  bool have = sdOk && SD.exists(fin);
  File f; if (have) f = SD.open(fin, FILE_READ);
  uint8_t* buf = (uint8_t*)malloc(4096);
  uint8_t* fb  = (uint8_t*)malloc(4096);
  for (uint32_t off = 0; off < dataPart->size; off += 4096) {
    memset(buf, 0xFF, 4096);
    if (have && f && f.available()) f.read(buf, 4096);
    esp_partition_read(dataPart, off, fb, 4096);
    if (memcmp(buf, fb, 4096) == 0) continue;            // already identical: skip slow erase
    esp_partition_erase_range(dataPart, off, 4096);
    if (!allFF(buf, 4096)) esp_partition_write(dataPart, off, buf, 4096);
  }
  if (f) f.close();
  free(buf); free(fb);
  memset(cfg.data_owner, 0, sizeof(cfg.data_owner));
  strncpy(cfg.data_owner, dir.c_str(), 23);
  cfg.data_crc = partCrc();
  saveCfg();
}

// ---------------- app discovery ----------------
static String readName(const String& dir) {
  File f = SD.open("/apps/" + dir + "/app.txt", FILE_READ);
  String name = dir;
  if (f) {
    while (f.available()) {
      String l = f.readStringUntil('\n'); l.trim();
      if (l.startsWith("name=")) { name = l.substring(5); name.trim(); break; }
    }
    f.close();
  }
  if (name.length() > 24) name = name.substring(0, 23) + "~";
  return name;
}
static void scanApps() {
  apps.clear();
  if (!sdOk) return;
  File root = SD.open("/apps");
  if (!root || !root.isDirectory()) return;
  for (File e = root.openNextFile(); e; e = root.openNextFile()) {
    if (!e.isDirectory()) { e.close(); continue; }
    String d = e.name(); int sl = d.lastIndexOf('/'); if (sl >= 0) d = d.substring(sl + 1);
    e.close();
    if (d.length() == 0 || d.length() > 23) continue;
    File b = SD.open("/apps/" + d + "/app.bin", FILE_READ);
    if (!b) continue;
    if (!b.isDirectory()) {
      AppInfo a; a.dir = d; a.name = readName(d); a.size = b.size(); a.mtime = (uint32_t)b.getLastWrite();
      apps.push_back(a);
    }
    b.close();
  }
  root.close();
  std::sort(apps.begin(), apps.end(), [](const AppInfo& x, const AppInfo& y) { return x.name < y.name; });
}

// ---------------- flash slots ----------------
static const esp_partition_t* slotPart(int i) {
  return esp_partition_find_first(ESP_PARTITION_TYPE_APP, (esp_partition_subtype_t)(0x10 + i), NULL);
}
static int findSlot(const AppInfo& a) {
  for (int i = 0; i < CYD_NSLOTS; i++) {
    const CydSlot& s = cfg.slots[i];
    if (s.valid && a.dir == s.name && s.size == a.size && s.mtime == a.mtime) return i;
  }
  return -1;
}
static int pickSlot() {
  int best = 0;
  for (int i = 0; i < CYD_NSLOTS; i++) {
    if (!cfg.slots[i].valid) return i;
    if (cfg.slots[i].used < cfg.slots[best].used) best = i;
  }
  return best;
}
static bool flashSlot(const AppInfo& a, int s) {
  const esp_partition_t* p = slotPart(s);
  if (!p) { msgBox("Error", "Slot partition missing"); return false; }
  if (a.size > p->size) { msgBox("App too large", "Slot limit is", String(p->size / 1024).c_str()); return false; }
  File f = SD.open("/apps/" + a.dir + "/app.bin", FILE_READ);
  if (!f) { msgBox("Error", "Cannot open app.bin"); return false; }
  if (a.size < 4096 || f.peek() != 0xE9) {
    f.close(); msgBox("Not an app image", "Use the app-only .bin", "(not merged/bootloader)"); return false;
  }
  cfg.slots[s].valid = 0; saveCfg();                    // slot is about to be overwritten
  drawBox("Flashing", a.name.c_str(), "Please wait...");
  bar(0);
  esp_ota_handle_t h;
  if (esp_ota_begin(p, a.size, &h) != ESP_OK) { f.close(); msgBox("Error", "Flash erase failed"); return false; }
  uint8_t* buf = (uint8_t*)malloc(4096);
  uint32_t done = 0; esp_err_t err = ESP_OK;
  while (done < a.size) {
    size_t n = f.read(buf, 4096);
    if (n == 0) { err = ESP_FAIL; break; }
    err = esp_ota_write(h, buf, n);
    if (err != ESP_OK) break;
    done += n;
    if (((done >> 12) & 7) == 0) bar((int)((uint64_t)done * 100 / a.size));
  }
  free(buf); f.close();
  if (err != ESP_OK) { esp_ota_abort(h); msgBox("Error", "Write failed"); return false; }
  if (esp_ota_end(h) != ESP_OK) { msgBox("Error", "Image check failed", "Wrong/corrupt .bin?"); return false; }
  CydSlot& sl = cfg.slots[s];
  memset(&sl, 0, sizeof(sl));
  strncpy(sl.name, a.dir.c_str(), 23); sl.size = a.size; sl.mtime = a.mtime; sl.valid = 1;
  saveCfg();
  return true;
}

static void launchApp(const AppInfo& a) {
  if (strncmp(cfg.data_owner, a.dir.c_str(), 23) != 0) {          // another app owns the virtual flash
    if (!dumpOwner(false)) {
      if (!confirm("SD write failed", "Previous app data would", "be lost. Continue?")) return;
    }
    loadFor(a.dir);
  }
  int s = findSlot(a);
  if (s < 0) { s = pickSlot(); if (!flashSlot(a, s)) return; }
  cfg.slots[s].used = ++cfg.use_counter; saveCfg();
  const esp_partition_t* p = slotPart(s);
  if (!p || esp_ota_set_boot_partition(p) != ESP_OK) { msgBox("Error", "Boot select failed"); return; }
  status("Starting...");
  delay(150);
  esp_restart();
}

// ---------------- settings ----------------
static void about() {
  tft.fillScreen(TFT_BLACK);
  char b[64]; int y = 20;
  text("CydLoader " FW_VERSION, W / 2, y, MC_DATUM, C_ACC, TFT_BLACK); y += 30;
  snprintf(b, sizeof b, "Flash: %u MB", (unsigned)(ESP.getFlashChipSize() >> 20)); text(b, 20, y, ML_DATUM, TFT_WHITE, TFT_BLACK); y += 22;
  const esp_partition_t* s0 = slotPart(0);
  snprintf(b, sizeof b, "Slots: %d x %u KB", CYD_NSLOTS, s0 ? (unsigned)(s0->size / 1024) : 0); text(b, 20, y, ML_DATUM, TFT_WHITE, TFT_BLACK); y += 22;
  int used = 0; for (int i = 0; i < CYD_NSLOTS; i++) if (cfg.slots[i].valid) used++;
  snprintf(b, sizeof b, "Slots in use: %d", used); text(b, 20, y, ML_DATUM, TFT_WHITE, TFT_BLACK); y += 22;
  snprintf(b, sizeof b, "Virtual flash: %u KB", dataPart ? (unsigned)(dataPart->size / 1024) : 0); text(b, 20, y, ML_DATUM, TFT_WHITE, TFT_BLACK); y += 22;
  if (sdOk) snprintf(b, sizeof b, "SD card: %u MB", (unsigned)(SD.cardSize() >> 20)); else snprintf(b, sizeof b, "SD card: none");
  text(b, 20, y, ML_DATUM, TFT_WHITE, TFT_BLACK); y += 22;
  snprintf(b, sizeof b, "Free heap: %u KB", (unsigned)(ESP.getFreeHeap() / 1024)); text(b, 20, y, ML_DATUM, TFT_WHITE, TFT_BLACK);
  text("Tap to go back", W / 2, H - 14, MC_DATUM, TFT_LIGHTGREY, TFT_BLACK);
  int x, yy; while (!touchEvent(x, yy)) delay(15);
}

static void formatSd() {
  if (!confirm("Format SD card?", "ALL data on it will be", "erased (FAT32)")) return;
  if (!confirm("Really format?", "This cannot be undone", "Takes up to a minute")) return;
  status("Formatting SD card...", "Do not power off");
  if (sdOk) SD.end();
  sdOk = false;
  SPI.begin(18, 19, 23, SD_CS);
  bool ok = false;
  uint8_t pd = sdcard_init(SD_CS, &SPI, 20000000);
  if (pd != 0xFF) {
    char drv[3] = {(char)('0' + pd), ':', 0};
    uint8_t* work = (uint8_t*)malloc(4096);
    if (work) {
      // FatFs R0.13 signature: FM_FAT32 without FM_SFD = MBR table + one FAT32 partition, au=0 -> auto cluster size
      ok = (f_mkfs(drv, FM_FAT32, 0, work, 4096) == FR_OK);
      free(work);
    }
    sdcard_uninit(pd);
  }
  if (sdMount()) {
    SD.mkdir("/apps");
    if (ok && cfg.data_owner[0]) dumpOwner(true);   // formatting wiped the SD backup of the flash data
  }
  scanApps(); page = 0;
  if (!ok) msgBox("Format failed", "Check the card", "and try again");
  else if (!sdOk) msgBox("Format done", "but remount failed", "Re-insert the card");
  else msgBox("Format done", "Empty FAT32 card ready", "Apps go in /apps/<name>/");
}

static int setRowH() { return (H - 34) / 10; }

static void drawSettings() {
  tft.fillScreen(TFT_BLACK);
  tft.fillRect(0, 0, W, 30, C_HDR);
  button(4, 3, 72, 24, "< Back", C_BTN);
  text("Settings", (80 + W) / 2, 15, MC_DATUM, TFT_WHITE, C_HDR);
  int rh = setRowH();
  char v[32]; int used = 0; for (int i = 0; i < CYD_NSLOTS; i++) if (cfg.slots[i].valid) used++;
  const char* lab[10] = {"Brightness", "Screen timeout", "Auto-save to SD", "Orientation", "Calibrate touch",
                         "Save app data now", "Clear app cache", "Reset app data", "Format SD card", "About"};
  for (int i = 0; i < 10; i++) {
    int y = 34 + i * rh;
    uint16_t bg = (i & 1) ? 0x18E3 : C_ROW;
    tft.fillRect(2, y, W - 4, rh - 2, bg);
    text(lab[i], 10, y + rh / 2 - 1, ML_DATUM, TFT_WHITE, bg);
    v[0] = 0;
    switch (i) {
      case 0: snprintf(v, sizeof v, "%d%%", cfg.brightness); break;
      case 1: snprintf(v, sizeof v, "%s", TIMEOUT_NAME[cfg.timeout_idx & 3]); break;
      case 2: snprintf(v, sizeof v, "%s", cfg.autosync ? "On" : "Off"); break;
      case 3: snprintf(v, sizeof v, "%s", ORIENT_NAME[cfg.orient & 3]); break;
      case 6: snprintf(v, sizeof v, "%d/%d used", used, CYD_NSLOTS); break;
      case 7: {
        const char* o = cfg.data_owner; int maxv = (W - 130) / 8;
        if (!o[0]) snprintf(v, sizeof v, "-");
        else if ((int)strlen(o) > maxv) snprintf(v, sizeof v, "%.*s~", maxv - 1, o);
        else snprintf(v, sizeof v, "%s", o);
        break;
      }
      default: snprintf(v, sizeof v, ">"); break;
    }
    text(v, W - 8, y + rh / 2 - 1, MR_DATUM, C_ACC, bg);
  }
}

static void settingsMenu() {
  while (true) {
    drawSettings();
    bool redraw = false;
    while (!redraw) {
      idleTick();
      int x, y;
      if (!touchEvent(x, y)) { delay(15); continue; }
      if (y < 30) { if (x < 80) return; continue; }
      if (y < 34) continue;
      int i = (y - 34) / setRowH(); if (i > 9) continue;
      switch (i) {
        case 0: {
          static const uint8_t lv[5] = {20, 40, 60, 80, 100};
          uint8_t nx = lv[0];
          for (int k = 0; k < 5; k++) if (lv[k] > cfg.brightness) { nx = lv[k]; break; }
          cfg.brightness = nx; cyd_backlight_apply(nx); saveCfg(); break;
        }
        case 1: cfg.timeout_idx = (cfg.timeout_idx + 1) & 3; saveCfg(); break;
        case 2: cfg.autosync = !cfg.autosync; saveCfg(); break;
        case 3: cfg.orient = (cfg.orient + 1) & 3; saveCfg(); applyRotation(); break;
        case 4: calibrate(); break;
        case 5:
          if (!sdOk) msgBox("No SD card", "Insert a card first");
          else if (!cfg.data_owner[0]) msgBox("Nothing to save", "No app has stored data yet");
          else if (dumpOwner(true)) msgBox("Saved", cfg.data_owner, "-> /apps/<app>/data.bin");
          else msgBox("Error", "SD write failed");
          break;
        case 6:
          if (confirm("Clear flash cache?", "Apps are re-flashed from", "SD on next launch")) {
            for (int k = 0; k < CYD_NSLOTS; k++) cfg.slots[k].valid = 0;
            saveCfg();
          }
          break;
        case 7:
          if (!cfg.data_owner[0]) { msgBox("Nothing to reset", "No app owns the data"); break; }
          if (confirm("Reset app data?", cfg.data_owner, "Flash copy + SD backup")) {
            status("Erasing...");
            esp_partition_erase_range(dataPart, 0, dataPart->size);
            if (sdOk) SD.remove(String("/apps/") + cfg.data_owner + "/data.bin");
            cfg.data_crc = partCrc(); saveCfg();
          }
          break;
        case 8: formatSd(); break;
        case 9: about(); break;
      }
      redraw = true;
    }
  }
}

// ---------------- home screen ----------------
static int rowsPP() { return (H - 70) / 34; }

static void drawHome() {
  tft.fillScreen(TFT_BLACK);
  tft.fillRect(0, 0, W, 30, C_HDR);
  text("CydLoader", 8, 15, ML_DATUM, TFT_WHITE, C_HDR);
  button(W - 94, 3, 90, 24, "Settings", C_BTN);
  int n = apps.size(), rows = rowsPP();
  int pages = max(1, (n + rows - 1) / rows);
  if (page >= pages) page = pages - 1;
  if (!sdOk && sdWhy == 2) {
    text("Card found, unreadable", W / 2, 100, MC_DATUM, TFT_ORANGE, TFT_BLACK);
    text("Not FAT32/MBR? Use", W / 2, 124, MC_DATUM, TFT_LIGHTGREY, TFT_BLACK);
    text("Settings > Format SD card", W / 2, 144, MC_DATUM, TFT_LIGHTGREY, TFT_BLACK);
  } else if (!sdOk) text("No SD card", W / 2, 110, MC_DATUM, TFT_RED, TFT_BLACK);
  else if (n == 0) {
    text("No apps found", W / 2, 100, MC_DATUM, TFT_WHITE, TFT_BLACK);
    text("Put apps in", W / 2, 124, MC_DATUM, TFT_LIGHTGREY, TFT_BLACK);
    text("/apps/<name>/app.bin", W / 2, 144, MC_DATUM, TFT_LIGHTGREY, TFT_BLACK);
  }
  for (int i = 0; i < rows; i++) {
    int idx = page * rows + i; if (idx >= n) break;
    const AppInfo& a = apps[idx];
    int y = 34 + i * 34;
    bool cached = findSlot(a) >= 0;
    String nm = a.name; int mc = (W - 90) / 8;
    if ((int)nm.length() > mc) nm = nm.substring(0, mc - 1) + "~";
    tft.fillRoundRect(2, y, W - 4, 32, 5, C_ROW);
    text(nm.c_str(), 10, y + 16, ML_DATUM, TFT_WHITE, C_ROW);
    char r[24]; snprintf(r, sizeof r, "%uK %s", (unsigned)(a.size / 1024), cached ? "FLASH" : "SD");
    text(r, W - 8, y + 16, MR_DATUM, cached ? C_ACC : TFT_LIGHTGREY, C_ROW);
  }
  int ny = H - 34;
  button(2, ny, 90, 30, "< Prev", C_BTN);
  char pg[16]; snprintf(pg, sizeof pg, "%d/%d", page + 1, pages);
  text(pg, W / 2, ny + 15, MC_DATUM, TFT_LIGHTGREY, TFT_BLACK);
  button(W - 92, ny, 90, 30, "Next >", C_BTN);
}

static void homeLoop() {
  drawHome();
  while (true) {
    idleTick();
    if (sdPoll()) { scanApps(); drawHome(); }
    int x, y;
    if (touchEvent(x, y)) {
      int rows = rowsPP();
      if (y < 30) {
        if (x >= W - 94) { settingsMenu(); scanApps(); drawHome(); }
      } else if (y >= H - 34) {
        if (x < 100 && page > 0) { page--; drawHome(); }
        else if (x >= W - 100 && (page + 1) * rows < (int)apps.size()) { page++; drawHome(); }
      } else if (y >= 34 && y < 34 + rows * 34) {
        int idx = page * rows + (y - 34) / 34;
        if (idx < (int)apps.size()) { launchApp(apps[idx]); scanApps(); drawHome(); }  // returns only on failure/cancel
      }
    }
    delay(15);
  }
}

// ---------------- setup / loop ----------------
void setup() {
  Serial.begin(115200);
  pinMode(4, OUTPUT); pinMode(16, OUTPUT); pinMode(17, OUTPUT);       // RGB LED off (active low)
  digitalWrite(4, HIGH); digitalWrite(16, HIGH); digitalWrite(17, HIGH);

  tft.init(); tft.setRotation(1); W = 320; H = 240; tft.fillScreen(TFT_BLACK);
  dataPart = cyd_appdata_partition();
  if (!dataPart || !cyd_part("cydcfg") || !slotPart(0)) {
    cyd_backlight_apply(80);
    text("Wrong partition table!", 160, 100, MC_DATUM, TFT_RED, TFT_BLACK);
    text("Flash partitions.csv from CydLoader", 160, 125, MC_DATUM, TFT_WHITE, TFT_BLACK);
    while (true) delay(1000);
  }
  if (!cyd_cfg_read(&cfg)) { cyd_cfg_defaults(&cfg); saveCfg(); }
  cyd_backlight_apply(cfg.brightness);
  cyd_touch_begin();
  applyRotation();
  lastAct = millis();

#if CYD_SD_CD_PIN >= 0
  pinMode(CYD_SD_CD_PIN, CYD_SD_CD_PIN >= 34 ? INPUT : INPUT_PULLUP);
#endif
  if (sdCardPresent()) sdMount();

  if (!cfg.cal_valid) {
    tft.setRotation(1);
    text("First start: touch calibration", 160, 120, MC_DATUM, TFT_WHITE, TFT_BLACK);
    delay(1200);
    calibrate();
  }
  if (sdOk && cfg.autosync && cfg.data_owner[0]) dumpOwner(false);   // app just exited: back up its data
  scanApps();
}

void loop() { homeLoop(); }
