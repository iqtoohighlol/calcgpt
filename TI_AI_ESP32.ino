/* ===========================================================================
 * TI-AI chip firmware for the Freenove ESP32 kit board   firmware 2.2.0
 * ---------------------------------------------------------------------------
 * Wiring to the CP2102 adapter (3.3V, no resistors):
 *   ESP32 (WROVER): adapter TXD -> IO13, adapter RXD -> IO14, GND -> GND
 *   ESP32-S3:       adapter TXD -> IO14, adapter RXD -> IO21, GND -> GND
 *
 * Wire format: one message per line ending "\n", fields separated by TAB.
 * Payload fields are escaped:  backslash->\\   tab->\t   newline->\n.
 *
 *   calc -> chip : PING | ASK<t>text | NEW | SCAN | JOIN<t>ssid<t>pass |
 *                  FORGET<t>ssid | NETS | CFG<t>key<t>value | GETCFG | WIFI |
 *                  SHOT<t>view|snap|drop|flip|mirror           (camera)
 *                  DRAW<t>what to draw                          (image generation)
 *   chip -> calc : PONG<t>fw<t>model<t>wifi | BUSY<t>note | ANS<t>text |
 *                  ERR<t>msg | NET<t>ssid<t>rssi<t>sec<t>saved | NETEND |
 *                  WIFI<t>OK<t>ssid<t>ip<t>rssi | WIFI<t>FAIL<t>why |
 *                  WIFI<t>DOWN | CFG<t>key<t>value | CFGEND | INFO<t>msg |
 *                  F<t>w<t>h, R<t>row<t>pixels, FE (preview) | SNAPPED<t>kb |
 *                  P<t>w<t>h, Q<t>row<t>pixels, PE (drawn picture)
 *
 * Config (API key, model, effort, max tokens, rules) and saved Wi-Fi networks
 * are stored in flash (NVS) so they survive a reboot and are NOT in this file.
 * You can pre-seed a couple of networks in SEED_* below for first boot.
 *
 * LIBRARIES (Arduino IDE -> Library Manager):  ArduinoJson (v7).
 * BOARD: "ESP32 Wrover Module" or "ESP32S3 Dev Module"  (esp32 by Espressif).
 *
 * >>> Never share or upload this file with real keys/passwords filled in. <<<
 * =========================================================================== */

#include <WiFi.h>
#include <WiFiMulti.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <HardwareSerial.h>
#include "esp_camera.h"
#include "img_converters.h"
#include "mbedtls/base64.h"

#define FW_VERSION "2.2.0"

// ---- optional first-boot seeds (leave blank to configure from the calc) -----
// These are only written to flash once, if no networks are saved yet.
static const char* SEED_SSID1 = "";   // e.g. "MyHomeWifi"
static const char* SEED_PASS1 = "";
static const char* SEED_SSID2 = "";   // e.g. "MyPhoneHotspot"
static const char* SEED_PASS2 = "";
static const char* SEED_APIKEY = "";  // e.g. "sk-..."  (better: enter it on the calculator)

HardwareSerial Link(1);                 // second serial port -> CP2102 -> calculator
#if CONFIG_IDF_TARGET_ESP32S3
const int LINK_RX = 14, LINK_TX = 21;
#else
const int LINK_RX = 13, LINK_TX = 14;   // 16/17 are used by the WROVER's memory
#endif
Preferences prefs;                      // NVS store, namespace "tiai"
WiFiMulti multi;

// ---- live config (loaded from NVS) -----------------------------------------
String cfgModel  = "gpt-6.1-sol";
String cfgEffort = "low";               // minimal | low | medium | high
int    cfgMaxTok = 1500;
String cfgRules  = "You are on a tiny calculator screen. Answer in plain ASCII, no markdown, no emoji. Be clear and concise.";
String cfgKey    = "";

const char* API_URL = "https://api.openai.com/v1/chat/completions";
const int   MAX_TURNS = 6;              // user+assistant messages kept as history

// conversation history (role/content pairs, newest at the end)
String histRole[32];
String histText[32];
int    histN = 0;

String rxBuf;
bool   lastWifiUp = false;

// ---------------------------------------------------------------------------
// escaping (must match the calculator's esc/unesc)
// ---------------------------------------------------------------------------
String esc(const String& in) {
  String o; o.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if      (c == '\\') o += "\\\\";
    else if (c == '\t') o += "\\t";
    else if (c == '\n') o += "\\n";
    else if (c == '\r') { /* drop */ }
    else o += c;
  }
  return o;
}
String unesc(const String& in) {
  String o; o.reserve(in.length());
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == '\\' && i + 1 < in.length()) {
      char d = in[++i];
      if      (d == 'n') o += '\n';
      else if (d == 't') o += '\t';
      else if (d == '\\') o += '\\';
      else o += d;
    } else o += c;
  }
  return o;
}

void sendLine(const String& s) { Link.print(s); Link.print('\n'); }

// split a received line into up to 4 fields on raw TAB (fields still escaped)
int splitFields(const String& line, String out[], int maxF) {
  int n = 0, start = 0;
  while (n < maxF) {
    int tab = line.indexOf('\t', start);
    if (tab < 0) { out[n++] = line.substring(start); break; }
    out[n++] = line.substring(start, tab);
    start = tab + 1;
  }
  return n;
}

// ---------------------------------------------------------------------------
// NVS config + saved networks
// ---------------------------------------------------------------------------
void loadConfig() {
  prefs.begin("tiai", false);
  cfgModel  = prefs.getString("model",  cfgModel);
  cfgEffort = prefs.getString("effort", cfgEffort);
  cfgMaxTok = prefs.getInt   ("maxtok", cfgMaxTok);
  cfgRules  = prefs.getString("rules",  cfgRules);
  cfgKey    = prefs.getString("key",    cfgKey);
  prefs.end();
}

int netCount() {
  prefs.begin("tiai", true);
  int n = prefs.getInt("netn", 0);
  prefs.end();
  return n;
}
void getNet(int i, String& ssid, String& pass) {
  prefs.begin("tiai", true);
  ssid = prefs.getString(("s" + String(i)).c_str(), "");
  pass = prefs.getString(("p" + String(i)).c_str(), "");
  prefs.end();
}
void saveNet(const String& ssid, const String& pass) {
  prefs.begin("tiai", false);
  int n = prefs.getInt("netn", 0);
  // replace if ssid already saved
  int slot = -1;
  for (int i = 0; i < n; i++) {
    if (prefs.getString(("s" + String(i)).c_str(), "") == ssid) { slot = i; break; }
  }
  if (slot < 0) { slot = n; n++; }
  prefs.putString(("s" + String(slot)).c_str(), ssid);
  prefs.putString(("p" + String(slot)).c_str(), pass);
  prefs.putInt("netn", n);
  prefs.end();
}
void forgetNet(const String& ssid) {
  prefs.begin("tiai", false);
  int n = prefs.getInt("netn", 0);
  String s[16], p[16]; int m = 0;
  for (int i = 0; i < n && i < 16; i++) {
    String ss = prefs.getString(("s" + String(i)).c_str(), "");
    String pp = prefs.getString(("p" + String(i)).c_str(), "");
    if (ss != "" && ss != ssid) { s[m] = ss; p[m] = pp; m++; }
  }
  for (int i = 0; i < m; i++) {
    prefs.putString(("s" + String(i)).c_str(), s[i]);
    prefs.putString(("p" + String(i)).c_str(), p[i]);
  }
  for (int i = m; i < n; i++) { prefs.remove(("s" + String(i)).c_str()); prefs.remove(("p" + String(i)).c_str()); }
  prefs.putInt("netn", m);
  prefs.end();
}
bool isSaved(const String& ssid) {
  int n = netCount();
  for (int i = 0; i < n; i++) { String s, p; getNet(i, s, p); if (s == ssid) return true; }
  return false;
}

void rebuildMulti() {
  // WiFiMulti has no "clear"; easiest is to re-create it.
  multi = WiFiMulti();
  int n = netCount();
  for (int i = 0; i < n; i++) {
    String s, p; getNet(i, s, p);
    if (s.length()) multi.addAP(s.c_str(), p.c_str());
  }
}

void seedFirstBoot() {
  if (netCount() == 0) {
    if (strlen(SEED_SSID1)) saveNet(SEED_SSID1, SEED_PASS1);
    if (strlen(SEED_SSID2)) saveNet(SEED_SSID2, SEED_PASS2);
  }
  prefs.begin("tiai", false);
  if (prefs.getString("key", "") == "" && strlen(SEED_APIKEY)) prefs.putString("key", SEED_APIKEY);
  prefs.end();
}

// ---------------------------------------------------------------------------
// Wi-Fi
// ---------------------------------------------------------------------------
void reportWifi() {
  if (WiFi.status() == WL_CONNECTED) {
    sendLine(String("WIFI\tOK\t") + esc(WiFi.SSID()) + "\t" + esc(WiFi.localIP().toString())
             + "\t" + esc(String(WiFi.RSSI()) + "dBm"));
  } else {
    sendLine("WIFI\tDOWN");
  }
}

// try to bring Wi-Fi up (non-fatal). Returns true if connected.
bool ensureWifi(unsigned long waitMs) {
  if (WiFi.status() == WL_CONNECTED) return true;
  rebuildMulti();
  unsigned long t0 = millis();
  while (millis() - t0 < waitMs) {
    if (multi.run() == WL_CONNECTED) return true;
    delay(150);
  }
  return WiFi.status() == WL_CONNECTED;
}

// ---------------------------------------------------------------------------
// camera (Freenove ESP32-WROVER pins)
// ---------------------------------------------------------------------------
#if !CONFIG_IDF_TARGET_ESP32S3
const int PREVIEW_W = 100, PREVIEW_H = 75;   // SVGA (800x600) shrunk 8 times

bool     camReady = false;
bool     camBigEndian = false;          // byte order of jpg2rgb565 differs by version
uint8_t* photo = nullptr;               // the photo waiting to go with a question
size_t   photoLen = 0;

void dropPhoto() { free(photo); photo = nullptr; photoLen = 0; }

// decode a tiny solid-green JPEG once to learn which byte comes first
void findByteOrder() {
  static bool done = false;
  if (done) return;
  done = true;
  static uint8_t rgb[16 * 16 * 3], out[16 * 16 * 2];
  for (int i = 0; i < 16 * 16; i++) { rgb[i*3] = 0; rgb[i*3+1] = 255; rgb[i*3+2] = 0; }
  uint8_t* jpg = nullptr; size_t len = 0;
  if (!fmt2jpg(rgb, sizeof(rgb), 16, 16, PIXFORMAT_RGB888, 90, &jpg, &len)) return;
  if (jpg2rgb565(jpg, len, out, JPG_SCALE_NONE)) {
    uint16_t le = out[0] | (out[1] << 8);
    camBigEndian = ((le >> 5) & 63) < 40;
  }
  free(jpg);
}

void applyFlip() {
  sensor_t* s = esp_camera_sensor_get();
  if (!s) return;
  prefs.begin("tiai", true);
  bool flip = prefs.getBool("vflip", false), mirror = prefs.getBool("mirror", false);
  prefs.end();
  s->set_vflip(s, flip);
  s->set_hmirror(s, mirror);
}

bool startCamera() {
  if (camReady) return true;
  if (!psramFound()) { sendLine("ERR\tCamera needs PSRAM. Pick the board ESP32 Wrover Module."); return false; }
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = 4;  c.pin_d1 = 5;  c.pin_d2 = 18; c.pin_d3 = 19;
  c.pin_d4 = 36; c.pin_d5 = 39; c.pin_d6 = 34; c.pin_d7 = 35;
  c.pin_xclk = 21; c.pin_pclk = 22; c.pin_vsync = 25; c.pin_href = 23;
  c.pin_sccb_sda = 26; c.pin_sccb_scl = 27;
  c.pin_pwdn = -1; c.pin_reset = -1;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_JPEG;
  c.frame_size = FRAMESIZE_XGA;          // the biggest we use; sets buffer size
  c.jpeg_quality = 10;
  c.fb_count = 2;
  c.fb_location = CAMERA_FB_IN_PSRAM;
  c.grab_mode = CAMERA_GRAB_LATEST;
  esp_err_t err = esp_camera_init(&c);
  if (err != ESP_OK) { sendLine(String("ERR\tCamera did not start (") + String(err, HEX) + "). Check its ribbon cable."); return false; }
  findByteOrder();
  esp_camera_sensor_get()->set_framesize(esp_camera_sensor_get(), FRAMESIZE_SVGA);
  applyFlip();
  camReady = true;
  return true;
}

// one small gray picture for the calculator, one text line per row,
// each pixel is a character from '0' (black) to 'o' (white)
void sendPreview() {
  if (!startCamera()) return;
  camera_fb_t* fb = esp_camera_fb_get();
  for (int i = 0; i < 4 && fb && fb->width != 800; i++) {   // left over from a photo
    esp_camera_fb_return(fb);
    fb = esp_camera_fb_get();
  }
  if (!fb) { sendLine("ERR\tCamera gave no picture."); return; }
  static uint8_t* px = nullptr;
  const size_t pxSize = 100 * 75 * 2;
  if (!px) px = (uint8_t*)ps_malloc(pxSize);
  bool ok = px && fb->width == 800 && fb->height == 600
            && jpg2rgb565(fb->buf, fb->len, px, JPG_SCALE_8X);
  esp_camera_fb_return(fb);
  if (!ok) { sendLine("ERR\tPreview failed."); return; }

  sendLine(String("F\t") + PREVIEW_W + "\t" + PREVIEW_H);
  char row[PREVIEW_W + 1];
  for (int y = 0; y < PREVIEW_H; y++) {
    for (int x = 0; x < PREVIEW_W; x++) {
      int i = (y * PREVIEW_W + x) * 2;
      uint16_t v = camBigEndian ? (px[i] << 8) | px[i+1] : (px[i+1] << 8) | px[i];
      int r = (v >> 11) << 3, g = ((v >> 5) & 63) << 2, b = (v & 31) << 3;
      row[x] = '0' + ((r + 2 * g + b) >> 4);
    }
    row[PREVIEW_W] = 0;
    sendLine(String("R\t") + y + "\t" + row);
  }
  sendLine("FE");
}

void takePhoto() {
  if (!startCamera()) return;
  sensor_t* s = esp_camera_sensor_get();
  s->set_framesize(s, FRAMESIZE_XGA);     // sharp enough to read a page
  camera_fb_t* fb = nullptr;
  for (int i = 0; i < 8; i++) {           // skip frames left over from the preview
    if (fb) esp_camera_fb_return(fb);
    fb = esp_camera_fb_get();
    if (fb && fb->width == 1024 && i >= 3) break;
  }
  bool ok = false;
  if (fb && fb->width == 1024) {
    dropPhoto();
    photo = (uint8_t*)ps_malloc(fb->len);
    if (photo) { memcpy(photo, fb->buf, fb->len); photoLen = fb->len; ok = true; }
  }
  if (fb) esp_camera_fb_return(fb);
  s->set_framesize(s, FRAMESIZE_SVGA);
  if (ok) sendLine(String("SNAPPED\t") + (unsigned)(photoLen / 1024));
  else sendLine("ERR\tPhoto failed. Try again.");
}

void doShot(const String& what) {
  if (what == "view") sendPreview();
  else if (what == "snap") takePhoto();
  else if (what == "drop") { dropPhoto(); sendLine("INFO\tPhoto removed."); }
  else if (what == "flip" || what == "mirror") {
    const char* k = (what == "flip") ? "vflip" : "mirror";
    prefs.begin("tiai", false);
    prefs.putBool(k, !prefs.getBool(k, false));
    prefs.end();
    if (camReady) applyFlip();
  }
}
#else
uint8_t* photo = nullptr;
size_t   photoLen = 0;
void dropPhoto() {}
void doShot(const String&) { sendLine("ERR\tCamera is only set up for the WROVER board."); }
void doDraw(const String&) { sendLine("ERR\tPictures are only set up for the WROVER board."); }
#endif

// Put the photo into the request text where the marker is. Returns a buffer
// (caller frees) so that the large picture stays in the extra PSRAM.
uint8_t* addPhoto(const String& json, size_t& outLen) {
  int at = json.indexOf("__PHOTO__");
  if (at < 0) return nullptr;
  size_t b64 = 4 * ((photoLen + 2) / 3);
  size_t tail = json.length() - at - 9;
  uint8_t* out = (uint8_t*)ps_malloc(at + b64 + tail + 1);
  if (!out) return nullptr;
  memcpy(out, json.c_str(), at);
  size_t written = 0;
  if (mbedtls_base64_encode(out + at, b64 + 1, &written, photo, photoLen) != 0) { free(out); return nullptr; }
  memcpy(out + at + written, json.c_str() + at + 9, tail);
  outLen = at + written + tail;
  return out;
}

// ---------------------------------------------------------------------------
// OpenAI
// ---------------------------------------------------------------------------
void pushHistory(const String& role, const String& text) {
  if (histN >= 32) {
    for (int i = 2; i < histN; i++) { histRole[i-2] = histRole[i]; histText[i-2] = histText[i]; }
    histN -= 2;
  }
  histRole[histN] = role; histText[histN] = text; histN++;
  // keep only the last MAX_TURNS
  while (histN > MAX_TURNS) {
    for (int i = 1; i < histN; i++) { histRole[i-1] = histRole[i]; histText[i-1] = histText[i]; }
    histN--;
  }
}

// show OpenAI's own explanation, not just the number
void sendApiError(int code, const String& body) {
  JsonDocument filter;
  filter["error"]["message"] = true;
  JsonDocument resp;
  deserializeJson(resp, body, DeserializationOption::Filter(filter));
  String why = resp["error"]["message"] | "";
  if (why.length() > 300) why = why.substring(0, 300) + "...";
  sendLine(String("ERR\tHTTP ") + code + (why.length() ? ": " + esc(why) : String("")));
}

void doAsk(const String& userMsg) {
  sendLine("BUSY\tTHINKING");
  if (cfgKey.length() == 0) { sendLine("ERR\tNo API key. Enter it on the Settings page."); return; }
  if (!ensureWifi(12000)) { sendLine("ERR\tNo Wi-Fi. Open the Wi-Fi page and join a network."); return; }

  // build request
  JsonDocument req;
  req["model"] = cfgModel;
  // gpt-4 models reject reasoning_effort, and newer ones have no "minimal"
  if (cfgEffort.length() && !cfgModel.startsWith("gpt-4"))
    req["reasoning_effort"] = (cfgEffort == "minimal") ? String("low") : cfgEffort;
  req["max_completion_tokens"] = cfgMaxTok;
  JsonArray msgs = req["messages"].to<JsonArray>();
  {
    JsonObject m = msgs.add<JsonObject>();
    m["role"] = "system"; m["content"] = cfgRules;
  }
  for (int i = 0; i < histN; i++) {
    JsonObject m = msgs.add<JsonObject>();
    m["role"] = histRole[i]; m["content"] = histText[i];
  }
  {
    JsonObject m = msgs.add<JsonObject>();
    m["role"] = "user";
    if (photo) {
      JsonArray parts = m["content"].to<JsonArray>();
      JsonObject t = parts.add<JsonObject>();
      t["type"] = "text"; t["text"] = userMsg;
      JsonObject p = parts.add<JsonObject>();
      p["type"] = "image_url";
      p["image_url"]["url"] = "data:image/jpeg;base64,__PHOTO__";
    } else {
      m["content"] = userMsg;
    }
  }
  String payload;
  serializeJson(req, payload);

  WiFiClientSecure client;
  client.setInsecure();                 // testing: skip cert check
  HTTPClient http;
  http.setTimeout(60000);
  if (!http.begin(client, API_URL)) { sendLine("ERR\tConnection failed."); return; }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + cfgKey);

  int code;
  if (photo) {
    size_t len = 0;
    uint8_t* body = addPhoto(payload, len);
    if (!body) { sendLine("ERR\tNot enough memory for the photo."); http.end(); return; }
    code = http.POST(body, len);
    free(body);
  } else {
    code = http.POST(payload);
  }
  if (code == 200) {
    // extract only choices[0].message.content to save RAM
    JsonDocument filter;
    filter["choices"][0]["message"]["content"] = true;
    JsonDocument resp;
    DeserializationError err = deserializeJson(resp, http.getStream(), DeserializationOption::Filter(filter));
    if (err) { sendLine(String("ERR\tBad reply: ") + err.c_str()); http.end(); return; }
    String answer = resp["choices"][0]["message"]["content"] | "";
    answer.trim();
    if (answer.length() == 0) answer = "(empty answer)";
    pushHistory("user", photo ? String("[photo] ") + userMsg : userMsg);
    dropPhoto();                        // each photo is sent once
    pushHistory("assistant", answer);
    sendLine(String("ANS\t") + esc(answer));
  } else if (code == 401) {
    sendLine("ERR\tKey rejected (401). Check your API key.");
  } else if (code > 0) {
    sendApiError(code, http.getString());
  } else {
    sendLine(String("ERR\tNetwork error: ") + http.errorToString(code));
  }
  http.end();
}

// ---------------------------------------------------------------------------
// image generation
// ---------------------------------------------------------------------------
#if !CONFIG_IDF_TARGET_ESP32S3
const char* IMAGE_URL   = "https://api.openai.com/v1/images/generations";
const char* IMAGE_MODEL = "gpt-image-2.6-flare";
const int   ART_MAX     = 176;          // size sent to the calculator

// collects the whole reply in the extra PSRAM
class PsBuffer : public Stream {
 public:
  uint8_t* data; size_t len = 0, cap; bool full = false;
  PsBuffer(size_t n) : data((uint8_t*)ps_malloc(n)), cap(n) {}
  ~PsBuffer() { free(data); }
  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t* b, size_t n) override {
    if (!data || len + n > cap) { full = true; return 0; }
    memcpy(data + len, b, n); len += n; return n;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
};

// width and height of a normal (not progressive) JPEG
bool jpegSize(const uint8_t* j, size_t len, int& w, int& h) {
  if (len < 4 || j[0] != 0xFF || j[1] != 0xD8) return false;
  size_t i = 2;
  while (i + 9 < len && j[i] == 0xFF) {
    uint8_t m = j[i+1];
    if (m == 0xC0 || m == 0xC1) { h = (j[i+5] << 8) | j[i+6]; w = (j[i+7] << 8) | j[i+8]; return true; }
    i += 2 + ((j[i+2] << 8) | j[i+3]);
  }
  return false;
}

// shrink the picture and send it: two characters per pixel, 4 bits per color
bool sendPicture(const uint8_t* jpg, size_t len) {
  int w = 0, h = 0;
  if (!jpegSize(jpg, len, w, h) || w < 8 || h < 8 || w > 2048 || h > 2048) return false;
  int sw = w / 4, sh = h / 4;
  uint8_t* px = (uint8_t*)ps_malloc((size_t)(sw + 1) * (sh + 1) * 2);
  if (!px) return false;
  findByteOrder();
  if (!jpg2rgb565(jpg, len, px, JPG_SCALE_4X)) { free(px); return false; }
  int big = sw > sh ? sw : sh;
  int ow = big > ART_MAX ? sw * ART_MAX / big : sw;
  int oh = big > ART_MAX ? sh * ART_MAX / big : sh;

  sendLine(String("P\t") + ow + "\t" + oh);
  char row[2 * ART_MAX + 1];
  for (int y = 0; y < oh; y++) {
    for (int x = 0; x < ow; x++) {
      int i = ((y * sh / oh) * sw + x * sw / ow) * 2;
      uint16_t v = camBigEndian ? (px[i] << 8) | px[i+1] : (px[i+1] << 8) | px[i];
      int c = ((v >> 12) << 8) | (((v >> 7) & 15) << 4) | ((v >> 1) & 15);
      row[2*x]     = '0' + (c >> 6);
      row[2*x + 1] = '0' + (c & 63);
    }
    row[2*ow] = 0;
    sendLine(String("Q\t") + y + "\t" + row);
    delay(8);                           // give the calculator time to keep up
  }
  sendLine("PE");
  free(px);
  return true;
}

void doDraw(const String& prompt) {
  sendLine("BUSY\tDRAWING");
  if (cfgKey.length() == 0) { sendLine("ERR\tNo API key. Enter it on the Settings page."); return; }
  if (!ensureWifi(12000)) { sendLine("ERR\tNo Wi-Fi. Open the Wi-Fi page and join a network."); return; }
  if (!psramFound()) { sendLine("ERR\tPictures need PSRAM. Pick the board ESP32 Wrover Module."); return; }

  JsonDocument req;
  req["model"] = IMAGE_MODEL;
  req["prompt"] = prompt;
  req["size"] = "1024x1024";
  req["quality"] = "low";
  req["output_format"] = "jpeg";
  req["output_compression"] = 60;
  String payload;
  serializeJson(req, payload);

  WiFiClientSecure client;
  client.setInsecure();                 // testing: skip cert check
  HTTPClient http;
  http.setTimeout(65000);
  if (!http.begin(client, IMAGE_URL)) { sendLine("ERR\tConnection failed."); return; }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + cfgKey);
  int code = http.POST(payload);
  if (code != 200) {
    if (code > 0) sendApiError(code, http.getString());
    else sendLine(String("ERR\tNetwork error: ") + http.errorToString(code));
    http.end();
    return;
  }

  PsBuffer reply(1500000);
  int got = http.writeToStream(&reply);
  http.end();
  if (got <= 0 || reply.full) { sendLine("ERR\tThe picture did not download."); return; }

  // find "b64_json": "...." and turn the text back into a JPEG, in place
  const char* key = "\"b64_json\"";
  uint8_t* end = reply.data + reply.len;
  uint8_t* at = (uint8_t*)memmem(reply.data, reply.len, key, strlen(key));
  uint8_t* from = at ? (uint8_t*)memchr(at + strlen(key), '"', end - at - strlen(key)) : nullptr;
  uint8_t* to = from ? (uint8_t*)memchr(from + 1, '"', end - from - 1) : nullptr;
  if (!to) { sendLine("ERR\tNo picture in the reply."); return; }
  size_t b64 = to - from - 1, jpgLen = 0;
  uint8_t* jpg = (uint8_t*)ps_malloc(b64);
  if (!jpg || mbedtls_base64_decode(jpg, b64, &jpgLen, from + 1, b64) != 0) {
    free(jpg); sendLine("ERR\tCould not read the picture."); return;
  }
  if (!sendPicture(jpg, jpgLen)) sendLine("ERR\tCould not open the picture.");
  else {
    pushHistory("user", String("Draw: ") + prompt);
    pushHistory("assistant", "(I made that picture.)");
  }
  free(jpg);
}
#endif

// ---------------------------------------------------------------------------
// command handling
// ---------------------------------------------------------------------------
void doScan() {
  sendLine("BUSY\tSCANNING");
  int n = WiFi.scanNetworks(false, true);   // sync, show hidden
  for (int i = 0; i < n; i++) {
    bool sec = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
    sendLine(String("NET\t") + esc(WiFi.SSID(i)) + "\t" + String(WiFi.RSSI(i)) + "\t"
             + (sec ? "1" : "0") + "\t" + (isSaved(WiFi.SSID(i)) ? "1" : "0"));
  }
  WiFi.scanDelete();
  sendLine("NETEND");
}

void sendCfgDump() {
  sendLine(String("CFG\tmodel\t")  + esc(cfgModel));
  sendLine(String("CFG\teffort\t") + esc(cfgEffort));
  sendLine(String("CFG\tlength\t") + (cfgMaxTok <= 700 ? "short" : cfgMaxTok <= 2500 ? "medium" : "long"));
  sendLine(String("CFG\trules\t")  + esc(cfgRules));
  sendLine(String("CFG\thaskey\t") + (cfgKey.length() ? "1" : "0"));
  sendLine("CFGEND");
}

void setCfg(const String& key, const String& val) {
  prefs.begin("tiai", false);
  if      (key == "model")  { cfgModel = val;  prefs.putString("model", val); }
  else if (key == "effort") { cfgEffort = val; prefs.putString("effort", val); }
  else if (key == "rules")  { cfgRules = val;  prefs.putString("rules", val); }
  else if (key == "key")    { cfgKey = val;    prefs.putString("key", val); }
  else if (key == "maxtokens") { cfgMaxTok = val.toInt(); if (cfgMaxTok < 50) cfgMaxTok = 1500; prefs.putInt("maxtok", cfgMaxTok); }
  prefs.end();
  if (key == "key") sendLine(String("CFG\thaskey\t1"));
  else sendLine(String("CFG\t") + esc(key) + "\t" + esc(val));
}

void handleLine(const String& line) {
  if (line.length() == 0) return;
  String f[4];
  int nf = splitFields(line, f, 4);
  String cmd = f[0];

  if (cmd == "PING") {
    sendLine(String("PONG\t") + FW_VERSION + "\t" + esc(cfgModel) + "\t"
             + (WiFi.status() == WL_CONNECTED ? "1" : "0"));
  } else if (cmd == "ASK") {
    doAsk(unesc(nf > 1 ? f[1] : ""));
  } else if (cmd == "NEW") {
    histN = 0; dropPhoto(); sendLine("INFO\tNew conversation.");
  } else if (cmd == "DRAW") {
    doDraw(unesc(nf > 1 ? f[1] : ""));
  } else if (cmd == "SHOT") {
    doShot(nf > 1 ? f[1] : "");
  } else if (cmd == "SCAN") {
    doScan();
  } else if (cmd == "JOIN") {
    String ssid = unesc(nf > 1 ? f[1] : "");
    String pass = unesc(nf > 2 ? f[2] : "");
    if (ssid.length() == 0) { sendLine("WIFI\tFAIL\tempty ssid"); return; }
    // if no password given but we have one saved, keep the saved one
    if (pass.length() == 0 && isSaved(ssid)) { String s, p; for (int i=0;i<netCount();i++){getNet(i,s,p); if(s==ssid){pass=p;break;}} }
    saveNet(ssid, pass);
    sendLine("WIFI\tCONNECTING");
    if (ensureWifi(14000)) reportWifi();
    else sendLine(String("WIFI\tFAIL\t") + esc(ssid));
  } else if (cmd == "FORGET") {
    forgetNet(unesc(nf > 1 ? f[1] : ""));
    sendLine("INFO\tForgotten.");
  } else if (cmd == "NETS") {
    int n = netCount();
    for (int i = 0; i < n; i++) { String s, p; getNet(i, s, p);
      sendLine(String("NET\t") + esc(s) + "\t0\t1\t1"); }
    sendLine("NETEND");
  } else if (cmd == "CFG") {
    setCfg(unesc(nf > 1 ? f[1] : ""), unesc(nf > 2 ? f[2] : ""));
  } else if (cmd == "GETCFG") {
    sendCfgDump();
  } else if (cmd == "WIFI") {
    reportWifi();
  } else {
    sendLine("ERR\tUnknown command");
  }
}

// ---------------------------------------------------------------------------
void setup() {
  Link.begin(115200, SERIAL_8N1, LINK_RX, LINK_TX);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  loadConfig();
  seedFirstBoot();
  loadConfig();
  rebuildMulti();
  delay(200);
  sendLine(String("INFO\tTI-AI chip ") + FW_VERSION + " ready");
}

void loop() {
  // read a full line from the calculator
  while (Link.available()) {
    char c = (char)Link.read();
    if (c == '\r') continue;
    if (c == '\n') { String l = rxBuf; rxBuf = ""; handleLine(l); }
    else { rxBuf += c; if (rxBuf.length() > 4096) rxBuf = ""; }   // runaway guard
  }
  // keep Wi-Fi alive and tell the calc when it changes
  multi.run();
  bool up = (WiFi.status() == WL_CONNECTED);
  if (up != lastWifiUp) { lastWifiUp = up; reportWifi(); }
  delay(2);
}
