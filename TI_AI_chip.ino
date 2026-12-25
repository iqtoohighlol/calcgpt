/* ===========================================================================
 * TI-AI chip firmware  (Seeed XIAO ESP32-C3 + CP2102)   firmware 2.0.0
 * ---------------------------------------------------------------------------
 * Talks to the TI-AI calculator app over UART0 (TX=D6, RX=D7, 115200 8N1) -
 * the same wiring that worked in your V1 echo test.
 *
 * Wire format: one message per line ending "\n", fields separated by TAB.
 * Payload fields are escaped:  backslash->\\   tab->\t   newline->\n.
 *
 *   calc -> chip : PING | ASK<t>text | NEW | SCAN | JOIN<t>ssid<t>pass |
 *                  FORGET<t>ssid | NETS | CFG<t>key<t>value | GETCFG | WIFI
 *   chip -> calc : PONG<t>fw<t>model<t>wifi | BUSY<t>note | ANS<t>text |
 *                  ERR<t>msg | NET<t>ssid<t>rssi<t>sec<t>saved | NETEND |
 *                  WIFI<t>OK<t>ssid<t>ip<t>rssi | WIFI<t>FAIL<t>why |
 *                  WIFI<t>DOWN | CFG<t>key<t>value | CFGEND | INFO<t>msg
 *
 * Config (API key, model, effort, max tokens, rules) and saved Wi-Fi networks
 * are stored in flash (NVS) so they survive a reboot and are NOT in this file.
 * You can pre-seed a couple of networks in SEED_* below for first boot.
 *
 * LIBRARIES (Arduino IDE -> Library Manager):  ArduinoJson (v7).
 * BOARD: "XIAO_ESP32C3"  (esp32 by Espressif).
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

#define FW_VERSION "2.0.0"

// ---- optional first-boot seeds (leave blank to configure from the calc) -----
// These are only written to flash once, if no networks are saved yet.
static const char* SEED_SSID1 = "";   // e.g. "MyHomeWifi"
static const char* SEED_PASS1 = "";
static const char* SEED_SSID2 = "";   // e.g. "MyPhoneHotspot"
static const char* SEED_PASS2 = "";
static const char* SEED_APIKEY = "";  // e.g. "sk-..."  (better: enter it on the calculator)

HardwareSerial Link(0);                 // UART0 -> CP2102 -> calculator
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

void doAsk(const String& userMsg) {
  sendLine("BUSY\tTHINKING");
  if (cfgKey.length() == 0) { sendLine("ERR\tNo API key. Enter it on the Settings page."); return; }
  if (!ensureWifi(12000)) { sendLine("ERR\tNo Wi-Fi. Open the Wi-Fi page and join a network."); return; }

  // build request
  JsonDocument req;
  req["model"] = cfgModel;
  if (cfgEffort.length()) req["reasoning_effort"] = cfgEffort;   // ignored by non-reasoning models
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
    m["role"] = "user"; m["content"] = userMsg;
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

  int code = http.POST(payload);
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
    pushHistory("user", userMsg);
    pushHistory("assistant", answer);
    sendLine(String("ANS\t") + esc(answer));
  } else if (code == 401) {
    sendLine("ERR\tKey rejected (401). Check your API key.");
  } else if (code == 429) {
    sendLine("ERR\tRate limited or out of credit (429).");
  } else if (code > 0) {
    sendLine(String("ERR\tHTTP ") + code);
  } else {
    sendLine(String("ERR\tNetwork error: ") + http.errorToString(code));
  }
  http.end();
}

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
    histN = 0; sendLine("INFO\tNew conversation.");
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
  Link.begin(115200, SERIAL_8N1, -1, -1);   // TX=D6, RX=D7 (proven in V1)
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
