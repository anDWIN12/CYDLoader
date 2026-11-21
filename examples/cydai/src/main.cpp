// CydAI - tiny AI chat client for CydLoader. All settings come from config.txt on the SD card.
#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <TFT_eSPI.h>
#include <vector>
#include "cyd_app.h"

#define C_BG   0x0000
#define C_BG2  0x2124
#define C_HDR  0x0010
#define C_KEY  0x3186
#define C_FN   0x528A
#define C_ACC  TFT_CYAN
#define MAX_INPUT 200

TFT_eSPI tft;
int W, H, kh, kbY, inY, inH, U;

struct Conf {
  String ssid, pass, url, key, model;
  int timeout = 60, wifiTimeout = 15, interval = 6;   // used only if absent from config.txt
} conf;

String input;
bool shiftOn = false;
uint32_t lastReq = 0;
enum { S_INPUT, S_ANSWER } state = S_INPUT;
std::vector<String> ansLines;
int scrollPos = 0;

static const char* ROWS[4] = {"1234567890", "qwertyuiop", "asdfghjkl'", "zxcvbnm,.?"};

// ---------- text helpers ----------
static void text(const String& s, int x, int y, uint8_t d, uint16_t fg, uint16_t bg) {
  tft.setTextColor(fg, bg); tft.setTextDatum(d); tft.drawString(s, x, y, 2);
}
static void button(int x, int y, int w, int h, const char* s, uint16_t c) {
  tft.fillRoundRect(x + 1, y + 1, w - 2, h - 2, 4, c);
  text(s, x + w / 2, y + h / 2, MC_DATUM, TFT_WHITE, c);
}

static void wrap(const String& s, int maxw, std::vector<String>& out) {
  out.clear();
  String line; int lastSp = -1;
  for (int i = 0; i < (int)s.length(); i++) {
    char c = s[i];
    if (c == '\n') { out.push_back(line); line = ""; lastSp = -1; continue; }
    line += c;
    if (c == ' ') lastSp = line.length() - 1;
    if (tft.textWidth(line, 2) > maxw) {
      if (lastSp > 0) { out.push_back(line.substring(0, lastSp)); line = line.substring(lastSp + 1); }
      else { String last = line.substring(line.length() - 1); line.remove(line.length() - 1); out.push_back(line); line = last; }
      lastSp = line.lastIndexOf(' ');
    }
  }
  out.push_back(line);
}

// UTF-8 -> ASCII for display (built-in font has no Cyrillic)
static const char* const TR[32] = {"a","b","v","g","d","e","zh","z","i","y","k","l","m","n","o","p",
                                   "r","s","t","u","f","kh","ts","ch","sh","shch","\"","y","'","e","yu","ya"};
static String toAscii(const String& s) {
  String o; o.reserve(s.length());
  int i = 0, n = s.length();
  while (i < n) {
    uint8_t c = (uint8_t)s[i];
    if (c < 0x80) { o += (char)c; i++; continue; }
    uint32_t cp = 0; int len = 1;
    if ((c & 0xE0) == 0xC0 && i + 1 < n) { cp = ((c & 0x1F) << 6) | ((uint8_t)s[i + 1] & 0x3F); len = 2; }
    else if ((c & 0xF0) == 0xE0 && i + 2 < n) { cp = ((c & 0x0F) << 12) | (((uint8_t)s[i + 1] & 0x3F) << 6) | ((uint8_t)s[i + 2] & 0x3F); len = 3; }
    else if ((c & 0xF8) == 0xF0 && i + 3 < n) { len = 4; }
    i += len;
    if (cp >= 0x410 && cp <= 0x42F) { String t = TR[cp - 0x410]; t.setCharAt(0, toupper(t[0])); o += t; }
    else if (cp >= 0x430 && cp <= 0x44F) o += TR[cp - 0x430];
    else if (cp == 0x401) o += "Yo";
    else if (cp == 0x451) o += "yo";
    else if (cp == 0x2014 || cp == 0x2013 || cp == 0x2212) o += '-';
    else if (cp == 0x201C || cp == 0x201D || cp == 0xAB || cp == 0xBB) o += '"';
    else if (cp == 0x2018 || cp == 0x2019) o += '\'';
    else if (cp == 0x2026) o += "...";
    else if (cp == 0x2116) o += "No";
    else if (cp == 0xA0) o += ' ';
    else o += '?';
  }
  return o;
}

static String stripThink(String s) {
  int e = s.lastIndexOf("</think>");
  if (e >= 0) s = s.substring(e + 8);
  s.trim();
  return s;
}

// ---------- touch ----------
static bool tap(int& x, int& y) {
  static bool down = false;
  if (!cyd_touch_get(&x, &y)) { down = false; return false; }
  if (down) return false;
  down = true; return true;
}

// ---------- config ----------
static String confPath() {
  const CydConfig* c = cyd_cfg();
  String d = (c && c->data_owner[0]) ? String(c->data_owner) : String("ai");   // folder the launcher started us from
  return "/apps/" + d + "/config.txt";
}
static String readConf() {
  SPI.begin(18, 19, 23, 5);
  bool mounted = SD.begin(5, SPI, 20000000);
  if (!mounted) { SD.end(); mounted = SD.begin(5, SPI, 4000000); }   // slower retry for picky cards
  if (!mounted) return "No SD card";
  File f = SD.open(confPath(), FILE_READ);
  if (!f) return "Missing " + confPath();
  while (f.available()) {
    String l = f.readStringUntil('\n'); l.trim();
    if (!l.length() || l[0] == '#') continue;
    int e = l.indexOf('='); if (e < 1) continue;
    String k = l.substring(0, e), v = l.substring(e + 1); k.trim(); v.trim();
    if (k == "wifi_ssid") conf.ssid = v;
    else if (k == "wifi_pass") conf.pass = v;
    else if (k == "url") conf.url = v;
    else if (k == "key") conf.key = v;
    else if (k == "model") conf.model = v;
    else if (k == "timeout") conf.timeout = max(5, (int)v.toInt());
    else if (k == "wifi_timeout") conf.wifiTimeout = max(3, (int)v.toInt());
    else if (k == "min_interval") conf.interval = max(0, (int)v.toInt());
  }
  f.close(); SD.end();
  String miss;
  if (!conf.ssid.length()) miss += " wifi_ssid";
  if (!conf.url.length())  miss += " url";
  if (!conf.key.length())  miss += " key";
  if (!conf.model.length()) miss += " model";
  if (miss.length()) return "config.txt is missing:" + miss;
  return "";
}

// ---------- network ----------
static bool ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  WiFi.mode(WIFI_STA);
  WiFi.begin(conf.ssid.c_str(), conf.pass.length() ? conf.pass.c_str() : nullptr);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < (uint32_t)conf.wifiTimeout * 1000UL) delay(200);
  return WiFi.status() == WL_CONNECTED;
}

static String ask(const String& q, bool& ok) {
  ok = false;
  if (!ensureWifi()) return "Wi-Fi connection failed";
  JsonDocument req;
  req["model"] = conf.model;
  JsonArray msgs = req["messages"].to<JsonArray>();
  JsonObject um = msgs.add<JsonObject>();
  um["role"] = "user"; um["content"] = q;
  req["stream"] = false;
  String body; serializeJson(req, body);

  WiFiClientSecure cl; cl.setInsecure();
  HTTPClient http;
  http.setTimeout(conf.timeout * 1000);
  http.setConnectTimeout(conf.timeout * 1000);
  if (!http.begin(cl, conf.url)) return "Bad URL in config";
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", "Bearer " + conf.key);
  int code = http.POST(body);
  String res;
  if (code == 200) {
    String r = http.getString();
    JsonDocument filter; filter["choices"][0]["message"]["content"] = true;
    JsonDocument doc;
    if (deserializeJson(doc, r, DeserializationOption::Filter(filter))) res = "JSON parse error";
    else {
      String c = doc["choices"][0]["message"]["content"] | "";
      res = stripThink(c);
      if (res.length()) ok = true; else res = "(empty answer)";
    }
  } else if (code == 429) res = "Too many requests, wait a minute";
  else if (code >= 500)   res = "Server busy (" + String(code) + "), try again";
  else if (code < 0)      res = "Network error: " + HTTPClient::errorToString(code);
  else                    res = "HTTP error " + String(code);
  http.end();
  return res;
}

// ---------- screens ----------
static void layout() { W = tft.width(); H = tft.height(); U = W / 10; kh = (H > W) ? 36 : 32; kbY = H - 5 * kh; inY = 26; inH = kbY - inY; }

static void drawHeader(const char* title) {
  tft.fillRect(0, 0, W, 24, C_HDR);
  text(title, 8, 12, ML_DATUM, TFT_WHITE, C_HDR);
  button(W - 64, 2, 62, 20, "Menu", C_KEY);
}

static void drawInput(const char* note = nullptr) {
  tft.fillRect(0, inY, W, inH, C_BG2);
  std::vector<String> L; wrap(input + "_", W - 8, L);
  int vis = inH / 16, start = ((int)L.size() > vis) ? (int)L.size() - vis : 0;
  for (int i = start; i < (int)L.size(); i++) text(L[i], 4, inY + (i - start) * 16 + 2, TL_DATUM, TFT_WHITE, C_BG2);
  if (note) text(note, W / 2, inY + inH - 9, MC_DATUM, TFT_YELLOW, C_BG2);
}

static void drawKeyboard() {
  for (int r = 0; r < 4; r++) for (int k = 0; k < 10; k++) {
    char c = ROWS[r][k]; if (shiftOn && isalpha(c)) c = toupper(c);
    char s[2] = {c, 0};
    button(k * U, kbY + r * kh, U, kh, s, C_KEY);
  }
  int y = kbY + 4 * kh;
  button(0, y, 2 * U, kh, "Shift", shiftOn ? TFT_ORANGE : C_FN);
  button(2 * U, y, 4 * U, kh, "space", C_KEY);
  button(6 * U, y, 2 * U, kh, "Del", C_FN);
  button(8 * U, y, 2 * U, kh, "Send", 0x03E0);
}

static void drawInputScreen() {
  tft.fillScreen(C_BG);
  drawHeader("AI Chat");
  drawInput(); drawKeyboard();
}

static int linesPP() { return (H - 28 - 36) / 16; }
static void drawAnswer() {
  tft.fillScreen(C_BG);
  drawHeader("Answer");
  int lpp = linesPP();
  for (int i = 0; i < lpp; i++) {
    int idx = scrollPos + i; if (idx >= (int)ansLines.size()) break;
    text(ansLines[idx], 4, 28 + i * 16, TL_DATUM, TFT_WHITE, C_BG);
  }
  int by = H - 32, bw = W / 3;
  button(0, by, bw, 30, "Up", C_KEY);
  button(bw, by, bw, 30, "Down", C_KEY);
  button(2 * bw, by, W - 2 * bw, 30, "New", 0x03E0);
}

static void fatal(const String& msg, bool canTap) {
  tft.fillScreen(C_BG);
  drawHeader("CydAI");
  std::vector<String> L; wrap(msg, W - 8, L);
  for (int i = 0; i < (int)L.size() && i < (H - 60) / 16; i++) text(L[i], 4, 34 + i * 16, TL_DATUM, TFT_RED, C_BG);
  text(canTap ? "Tap to return to menu" : "Press RESET", W / 2, H - 14, MC_DATUM, TFT_LIGHTGREY, C_BG);
  int x, y;
  while (true) { if (canTap && tap(x, y)) cyd_exit_to_menu(); delay(20); }
}

// ---------- actions ----------
static void sendQuestion() {
  if (!input.length()) return;
  uint32_t now = millis(), gap = (uint32_t)conf.interval * 1000UL;
  if (lastReq && now - lastReq < gap) {
    String n = "Wait " + String((gap - (now - lastReq)) / 1000 + 1) + " s (rate limit)";
    drawInput(n.c_str()); delay(1000); drawInput(); return;
  }
  drawInput("Thinking...");
  lastReq = millis();
  bool ok; String r = ask(input, ok);
  lastReq = millis();
  wrap(toAscii(r), W - 8, ansLines);
  scrollPos = 0; state = S_ANSWER;
  drawAnswer();
}

static void onInputTap(int x, int y) {
  if (y < kbY) return;
  int r = (y - kbY) / kh; if (r > 4) r = 4;
  if (r < 4) {
    int k = min(9, x / U);
    char c = ROWS[r][k]; if (shiftOn && isalpha(c)) c = toupper(c);
    if ((int)input.length() < MAX_INPUT) input += c;
    if (shiftOn) { shiftOn = false; drawKeyboard(); }
    drawInput();
  } else if (x < 2 * U) { shiftOn = !shiftOn; drawKeyboard(); }
  else if (x < 6 * U) { if ((int)input.length() < MAX_INPUT) input += ' '; drawInput(); }
  else if (x < 8 * U) { if (input.length()) input.remove(input.length() - 1); drawInput(); }
  else sendQuestion();
}

static void onAnswerTap(int x, int y) {
  if (y < H - 32) return;
  int bw = W / 3;
  if (x < bw) { if (scrollPos > 0) { scrollPos = max(0, scrollPos - linesPP() + 1); drawAnswer(); } }
  else if (x < 2 * bw) { if (scrollPos + linesPP() < (int)ansLines.size()) { scrollPos += linesPP() - 1; drawAnswer(); } }
  else { input = ""; state = S_INPUT; drawInputScreen(); }
}

void setup() {
  tft.init();
  tft.setRotation(cyd_rotation());
  layout();
  tft.fillScreen(C_BG);
  cyd_app_begin();
  const CydConfig* c = cyd_cfg();
  if (!c || !c->cal_valid) fatal("Touch is not calibrated. Run CydLoader and calibrate first.", false);
  String err = readConf();
  if (err.length()) fatal(err, true);
  drawInputScreen();
}

void loop() {
  int x, y;
  if (!tap(x, y)) { delay(10); return; }
  if (y < 24) { if (x >= W - 64) cyd_exit_to_menu(); return; }
  if (state == S_INPUT) onInputTap(x, y); else onAnswerTap(x, y);
}
