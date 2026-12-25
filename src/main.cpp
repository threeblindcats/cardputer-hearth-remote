// Hearth Remote Adv v1.2 - tilt/keyboard Home Assistant remote for M5Stack Cardputer ADV
// Standalone M5Launcher SD app (app-only .bin). M5Launcher and Bruce stay untouched.
// Secrets (Wi-Fi + HA token) are read at boot from /hearth_remote.json on the SD card.
// Nothing secret is compiled into this firmware.
//
// Hearth, Dec 25 2026.

#include <M5Cardputer.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <SD.h>
#include <SPI.h>
#include <math.h>
#include <Preferences.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <esp_sleep.h>

static const char* APP_VER  = "v1.2";
static const char* UPDATE_MANIFEST_URL = "https://github.com/threeblindcats/cardputer-hearth-remote/releases/latest/download/latest.json";
static const char* DL_DIR = "/downloads";
static const char* AP_NAME = "HearthRemote-Setup";
static const char* CFG_PATH = "/hearth_remote.json";
static const char* DEFAULT_HA_URL = "https://ha.beverbeverbever.fyi";

// ---------------------------------------------------------------- entities
// The ONLY lights this remote controls. All On / All Off use exactly this list.
struct LightDef { const char* id; const char* name; bool hsMode; };
static const int NL = 9;
static const uint16_t ALL_LIGHTS_MASK = 0x1FF;   // exactly the 9 LIGHTS, never a smart plug
static const LightDef LIGHTS[NL] = {
  {"light.h6004",                               "Kitchen",  false},  // 1  rgb
  {"light.h6004_3",                             "Dining",   false},  // 2  rgb
  {"light.h6004_4",                             "Bathroom", false},  // 3  rgb
  {"light.laundry_room_smart_light_2",          "Laundry",  true},   // 4  hs
  {"light.my_bedroom_main_light",               "Bedroom",  true},   // 5  hs
  {"light.girls_room_girls_room_light",         "Girls",    true},   // 6  hs
  {"light.laffys_room_lafayettes_room_main_light", "Laffy",  true},   // 7  hs
  {"light.laffys_room_h802a",                   "Strip",    false},  // 8  rgb
  {"light.porch_porch_light",                   "Porch",    true},   // 9  hs
};
static const char* FAN_ID   = "switch.mini_smart_wi_fi_plug_2";   // Bed Tent Fan (Fan page only)
static const char* ALARM_ID = "alarm_control_panel.blink_castle";
static const char* DOOR_IDS[4] = {
  "binary_sensor.ewelink_ck_tlsr8656_ss5_01_7003",    // Front
  "binary_sensor.ewelink_ck_tlsr8656_ss5_01_7003_2",  // Back
  "binary_sensor.ewelink_ck_tlsr8656_ss5_01_7003_3",  // Laffy's
  "binary_sensor.ewelink_ck_tlsr8656_ss5_01_7003_4",  // Girls'
};
static const char* DOOR_NAMES[4] = {"Front", "Back", "Laffy's", "Girls'"};
static const char* THERMO_ID = "climate.hallway_hallway_thermostat";

// ---------------------------------------------------------------- config
struct Config {
  String ssid, pass, url, token;
  bool sdOk = false;
  bool fileFound = false;
  bool loaded = false;     // ssid + token present
  String problem;
} cfg;

// ---------------------------------------------------------------- shared state (guarded by mtx)
SemaphoreHandle_t mtx;
struct LightState { int8_t on = -1; int bri = -1; float hue = -1; float sat = -1; };  // on: -1 unknown, 0 off, 1 on
struct Shared {
  LightState L[NL];
  int8_t fan = -1;
  String alarm = "?";
  int8_t door[4] = {-1, -1, -1, -1};
  float thermoCur = NAN, thermoSet = NAN;
  bool haOk = false;
  uint32_t lastOkMs = 0;
  String lastErr;
  uint32_t version = 0;   // bumps on any change
} S;

enum CmdType : uint8_t { C_REFRESH, C_TOGGLE, C_ON, C_OFF, C_SET, C_FAN_TOGGLE, C_ARM, C_DISARM };
struct Cmd {
  uint8_t type;
  uint16_t mask;
  int16_t bri;     // -1 = leave
  int16_t hue;     // -1 = leave
};
QueueHandle_t cmdQ;

static void enqueue(uint8_t type, uint16_t mask = 0, int bri = -1, int hue = -1) {
  Cmd c{type, mask, (int16_t)bri, (int16_t)hue};
  xQueueSend(cmdQ, &c, 0);
}

// ---------------------------------------------------------------- UI state (main thread only)
enum Page : uint8_t { PG_LIGHTS, PG_FAN, PG_ARM, PG_STATUS, PG_COUNT };
Page page = PG_LIGHTS;
bool multi = false;
uint16_t selMask = 0;       // multi-select group
int activeIdx = -1;         // last touched light in single mode
bool setupScreen = false;   // showing the "config missing" screen

M5Canvas canvas(&M5Cardputer.Display);
String toastMsg; uint32_t toastUntil = 0; uint16_t toastCol = 0xFFFF;
void toast(const String& m, uint16_t col = 0xFFE0, uint32_t ms = 1400) { toastMsg = m; toastCol = col; toastUntil = millis() + ms; }

// tilt clutch
volatile bool clutch = false;
float zeroPitch = 0, zeroRoll = 0;
float curPitch = 0, curRoll = 0;       // relative to zero while clutched
float fPitch = 0, fRoll = 0;           // filtered absolute
bool imuOk = false;
int startBri[NL]; float startHue[NL];
int tiltBri = -1; int tiltHue = -1;    // live values while clutched
uint16_t clutchMask = 0;
uint32_t lastTiltSend = 0;
int lastSentBri = -1, lastSentHue = -1;
static const float TILT_FULL_DEG = 38.0f;
static const float TILT_DEAD_DEG = 4.0f;
static const uint32_t TILT_SEND_MS = 180;

// screen power
uint32_t lastInputMs = 0;
bool screenDim = false;
bool onUsb = false;
static const uint8_t BRI_NORMAL = 120, BRI_DIM = 12;
static const uint32_t DIM_AFTER_MS = 30000;

// battery
float battV = 0; int battPct = -1;

// keyboard edge tracking
struct KeySnap {
  String word;
  bool tab=false, shift=false, enter=false, backspace=false, space=false, any=false;
};
KeySnap prevKeys;

// ---------------------------------------------------------------- helpers
static uint16_t hsv565(float h, float s, float v) {
  while (h < 0) h += 360; while (h >= 360) h -= 360;
  float c = v * s, x = c * (1 - fabsf(fmodf(h / 60.0f, 2) - 1)), m = v - c;
  float r=0,g=0,b=0;
  if (h < 60) { r=c; g=x; } else if (h < 120) { r=x; g=c; } else if (h < 180) { g=c; b=x; }
  else if (h < 240) { g=x; b=c; } else if (h < 300) { r=x; b=c; } else { r=c; b=x; }
  return canvas.color565((uint8_t)((r+m)*255), (uint8_t)((g+m)*255), (uint8_t)((b+m)*255));
}
static void rgbToHs(int r, int g, int b, float& h, float& s) {
  float rf=r/255.f, gf=g/255.f, bf=b/255.f;
  float mx=fmaxf(rf,fmaxf(gf,bf)), mn=fminf(rf,fminf(gf,bf)), d=mx-mn;
  s = mx <= 0 ? 0 : d/mx;
  if (d <= 0) { h = 0; return; }
  if (mx == rf) h = 60 * fmodf((gf-bf)/d, 6);
  else if (mx == gf) h = 60 * ((bf-rf)/d + 2);
  else h = 60 * ((rf-gf)/d + 4);
  if (h < 0) h += 360;
}
static void hsToRgb(float h, float s, int& r, int& g, int& b) {
  while (h < 0) h += 360; while (h >= 360) h -= 360;
  float c = s, x = c * (1 - fabsf(fmodf(h / 60.0f, 2) - 1)), m = 1 - c;
  float rf=0,gf=0,bf=0;
  if (h < 60) { rf=c; gf=x; } else if (h < 120) { rf=x; gf=c; } else if (h < 180) { gf=c; bf=x; }
  else if (h < 240) { gf=x; bf=c; } else if (h < 300) { rf=x; bf=c; } else { rf=c; bf=x; }
  r = (int)lroundf((rf+m)*255); g = (int)lroundf((gf+m)*255); b = (int)lroundf((bf+m)*255);
}
static uint16_t targetMask() {
  if (multi) return selMask;
  if (activeIdx >= 0) return (uint16_t)(1 << activeIdx);
  return 0;
}

// ---------------------------------------------------------------- config (NVS first, SD import once)
static Preferences prefs;
uint8_t rotationPref = 0;   // 0 = library default landscape (upright on Cardputer ADV)

static bool sdBegin() {
  static bool tried = false, ok = false;
  if (tried) return ok;
  tried = true;
  SPI.begin(40, 39, 14, 12);   // Cardputer ADV microSD
  ok = SD.begin(12, SPI, 25000000);
  return ok;
}
static bool sdMounted() { return sdBegin(); }

static void normalizeCfg() {
  cfg.url.trim(); cfg.ssid.trim(); cfg.token.trim();
  while (cfg.url.endsWith("/")) cfg.url.remove(cfg.url.length() - 1);
  if (!cfg.url.length()) cfg.url = DEFAULT_HA_URL;
  cfg.loaded = cfg.ssid.length() && cfg.token.length();
}

static void saveConfigToNvs() {
  prefs.begin("hearthrmt", false);
  prefs.putString("ssid", cfg.ssid);
  prefs.putString("pass", cfg.pass);
  prefs.putString("url", cfg.url);
  prefs.putString("token", cfg.token);
  prefs.end();
}

static bool importSdConfig() {
  if (!sdBegin() || !SD.exists(CFG_PATH)) return false;
  File f = SD.open(CFG_PATH, FILE_READ);
  if (!f) return false;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) return false;
  String ssid  = (const char*)(doc["wifi_ssid"] | "");
  String token = (const char*)(doc["ha_token"] | "");
  ssid.trim(); token.trim();
  if (!ssid.length() || !token.length()) return false;
  cfg.ssid  = ssid;
  cfg.pass  = (const char*)(doc["wifi_pass"] | "");
  cfg.url   = (const char*)(doc["ha_url"] | "");
  cfg.token = token;
  normalizeCfg();
  saveConfigToNvs();
  return true;
}

static void loadConfig() {
  prefs.begin("hearthrmt", true);
  cfg.ssid  = prefs.getString("ssid", "");
  cfg.pass  = prefs.getString("pass", "");
  cfg.url   = prefs.getString("url", "");
  cfg.token = prefs.getString("token", "");
  rotationPref = prefs.getUChar("rot", 0) & 3;
  prefs.end();
  normalizeCfg();
  if (!cfg.loaded) importSdConfig();
}

// ---------------------------------------------------------------- HTTP
static WiFiClient plainCli;
static WiFiClientSecure secureCli;
static bool secureInit = false;

static int haRequest(const char* method, const String& path, const String& body, String* resp) {
  if (WiFi.status() != WL_CONNECTED || !cfg.loaded) return -1;
  String url = cfg.url + path;
  HTTPClient http;
  bool https = url.startsWith("https://");
  if (https && !secureInit) { secureCli.setInsecure(); secureInit = true; }
  bool ok = https ? http.begin(secureCli, url) : http.begin(plainCli, url);
  if (!ok) return -2;
  http.setReuse(true);
  http.setConnectTimeout(4000);
  http.setTimeout(5000);
  http.addHeader("Authorization", "Bearer " + cfg.token);
  http.addHeader("Content-Type", "application/json");
  int code;
  if (!strcmp(method, "GET")) code = http.GET();
  else code = http.POST(body);
  if (code > 0 && resp) *resp = http.getString();
  http.end();
  return code;
}

static String entityListJson(uint16_t mask) {
  String s = "[";
  bool first = true;
  for (int i = 0; i < NL; i++) if (mask & (1 << i)) {
    if (!first) s += ",";
    s += "\""; s += LIGHTS[i].id; s += "\"";
    first = false;
  }
  s += "]";
  return s;
}

static void noteResult(int code) {
  xSemaphoreTake(mtx, portMAX_DELAY);
  if (code >= 200 && code < 300) { S.haOk = true; S.lastOkMs = millis(); S.lastErr = ""; }
  else {
    S.haOk = false;
    if (code == -1) S.lastErr = WiFi.status() == WL_CONNECTED ? "no config" : "no Wi-Fi";
    else if (code < 0) S.lastErr = "no connection";
    else if (code == 401) S.lastErr = "token rejected";
    else S.lastErr = "HTTP " + String(code);
  }
  S.version++;
  xSemaphoreGive(mtx);
}

static bool fetchEntity(const char* id, JsonDocument& doc) {
  String resp;
  int code = haRequest("GET", String("/api/states/") + id, "", &resp);
  if (code != 200) { noteResult(code); return false; }
  if (deserializeJson(doc, resp)) { noteResult(-3); return false; }
  return true;
}

static void refreshAll() {
  bool allOk = true;
  for (int i = 0; i < NL; i++) {
    JsonDocument doc;
    if (!fetchEntity(LIGHTS[i].id, doc)) { allOk = false; continue; }
    LightState ls;
    const char* st = doc["state"] | "?";
    ls.on = !strcmp(st, "on") ? 1 : (!strcmp(st, "off") ? 0 : -1);
    JsonObject a = doc["attributes"];
    ls.bri = a["brightness"].is<int>() ? a["brightness"].as<int>() : -1;
    if (a["hs_color"].is<JsonArray>()) { ls.hue = a["hs_color"][0]; ls.sat = a["hs_color"][1]; }
    else if (a["rgb_color"].is<JsonArray>()) {
      rgbToHs(a["rgb_color"][0], a["rgb_color"][1], a["rgb_color"][2], ls.hue, ls.sat);
    }
    xSemaphoreTake(mtx, portMAX_DELAY); S.L[i] = ls; xSemaphoreGive(mtx);
  }
  {
    JsonDocument doc;
    if (fetchEntity(FAN_ID, doc)) { const char* st = doc["state"] | "?"; int8_t v = !strcmp(st,"on") ? 1 : (!strcmp(st,"off") ? 0 : -1); xSemaphoreTake(mtx, portMAX_DELAY); S.fan = v; xSemaphoreGive(mtx); }
    else allOk = false;
  }
  {
    JsonDocument doc;
    if (fetchEntity(ALARM_ID, doc)) { String st = (const char*)(doc["state"] | "?"); xSemaphoreTake(mtx, portMAX_DELAY); S.alarm = st; xSemaphoreGive(mtx); }
    else allOk = false;
  }
  for (int d = 0; d < 4; d++) {
    JsonDocument doc;
    if (fetchEntity(DOOR_IDS[d], doc)) { const char* st = doc["state"] | "?"; int8_t v = !strcmp(st,"on") ? 1 : (!strcmp(st,"off") ? 0 : -1); xSemaphoreTake(mtx, portMAX_DELAY); S.door[d] = v; xSemaphoreGive(mtx); }
    else allOk = false;
  }
  {
    JsonDocument doc;
    if (fetchEntity(THERMO_ID, doc)) {
      float cur = doc["attributes"]["current_temperature"] | NAN;
      float set = doc["attributes"]["temperature"] | NAN;
      xSemaphoreTake(mtx, portMAX_DELAY); S.thermoCur = cur; S.thermoSet = set; xSemaphoreGive(mtx);
    }
  }
  if (allOk) noteResult(200);
}

static int postService(const String& domain, const String& service, const String& body) {
  int code = haRequest("POST", "/api/services/" + domain + "/" + service, body, nullptr);
  noteResult(code);
  return code;
}

static void optimistic(uint16_t mask, int on, int bri, int hue) {
  xSemaphoreTake(mtx, portMAX_DELAY);
  for (int i = 0; i < NL; i++) if (mask & (1 << i)) {
    if (on >= 0) S.L[i].on = on;
    if (bri >= 0) S.L[i].bri = bri;
    if (hue >= 0) { S.L[i].hue = hue; S.L[i].sat = 100; }
  }
  S.version++;
  xSemaphoreGive(mtx);
}

static void doSet(uint16_t mask, int bri, int hue) {
  if (!mask) return;
  mask &= 0x1FF;
  if (hue >= 0) {
    // Split by color format: hs lights get hs_color, rgb lights get rgb_color.
    uint16_t hsMask = 0, rgbMask = 0;
    for (int i = 0; i < NL; i++) if (mask & (1 << i)) { if (LIGHTS[i].hsMode) hsMask |= 1 << i; else rgbMask |= 1 << i; }
    if (hsMask) {
      String b = "{\"entity_id\":" + entityListJson(hsMask) + ",\"hs_color\":[" + String(hue) + ",100]";
      if (bri >= 0) b += ",\"brightness\":" + String(bri);
      b += "}";
      postService("light", "turn_on", b);
    }
    if (rgbMask) {
      int r, g, bl; hsToRgb(hue, 1.0f, r, g, bl);
      String b = "{\"entity_id\":" + entityListJson(rgbMask) + ",\"rgb_color\":[" + String(r) + "," + String(g) + "," + String(bl) + "]";
      if (bri >= 0) b += ",\"brightness\":" + String(bri);
      b += "}";
      postService("light", "turn_on", b);
    }
  } else if (bri >= 0) {
    String b = "{\"entity_id\":" + entityListJson(mask) + ",\"brightness\":" + String(bri) + "}";
    postService("light", "turn_on", b);
  }
}

static void netTask(void*) {
  uint32_t lastRefresh = 0;
  bool wasConnected = false;
  for (;;) {
    bool conn = WiFi.status() == WL_CONNECTED;
    if (conn && !wasConnected) lastRefresh = 0;   // refresh right after joining
    wasConnected = conn;
    Cmd c;
    if (xQueueReceive(cmdQ, &c, pdMS_TO_TICKS(100)) == pdTRUE) {
      if (c.type == C_REFRESH && (!conn || !cfg.loaded)) { lastRefresh = millis(); continue; }
      if (!conn || !cfg.loaded) { noteResult(-1); continue; }
      switch (c.type) {
        case C_REFRESH: refreshAll(); lastRefresh = millis(); break;
        case C_TOGGLE: {
          if (!c.mask) break;
          postService("light", "toggle", "{\"entity_id\":" + entityListJson(c.mask & 0x1FF) + "}");
          vTaskDelay(pdMS_TO_TICKS(250)); refreshAll(); lastRefresh = millis();
          break;
        }
        case C_ON:
        case C_OFF: {
          uint16_t m = (c.mask ? c.mask : 0x1FF) & 0x1FF;   // never anything but the 9 lights
          postService("light", c.type == C_ON ? "turn_on" : "turn_off", "{\"entity_id\":" + entityListJson(m) + "}");
          optimistic(m, c.type == C_ON ? 1 : 0, -1, -1);
          vTaskDelay(pdMS_TO_TICKS(300)); refreshAll(); lastRefresh = millis();
          break;
        }
        case C_SET: {
          // Drop stale intermediate tilt updates: keep only the newest SET for the same mask.
          Cmd n;
          while (uxQueueMessagesWaiting(cmdQ) > 0 && xQueuePeek(cmdQ, &n, 0) == pdTRUE && n.type == C_SET && n.mask == c.mask) {
            xQueueReceive(cmdQ, &c, 0);
          }
          doSet(c.mask, c.bri, c.hue);
          optimistic(c.mask, 1, c.bri, c.hue);
          break;
        }
        case C_FAN_TOGGLE: {
          postService("switch", "toggle", String("{\"entity_id\":\"") + FAN_ID + "\"}");
          vTaskDelay(pdMS_TO_TICKS(300)); refreshAll(); lastRefresh = millis();
          break;
        }
        case C_ARM: {
          postService("alarm_control_panel", "alarm_arm_away", String("{\"entity_id\":\"") + ALARM_ID + "\"}");
          vTaskDelay(pdMS_TO_TICKS(1500)); refreshAll(); lastRefresh = millis();
          break;
        }
        case C_DISARM: {
          postService("alarm_control_panel", "alarm_disarm", String("{\"entity_id\":\"") + ALARM_ID + "\"}");
          vTaskDelay(pdMS_TO_TICKS(1500)); refreshAll(); lastRefresh = millis();
          break;
        }
      }
    }
    if (conn && cfg.loaded && millis() - lastRefresh > 8000 && !clutch) { refreshAll(); lastRefresh = millis(); }
  }
}

// ---------------------------------------------------------------- Wi-Fi (non-blocking)
static uint32_t wifiLastTry = 0;
static void wifiTick() {
  if (!cfg.loaded) return;
  if (WiFi.status() == WL_CONNECTED) return;
  if (wifiLastTry && millis() - wifiLastTry < 15000) return;
  wifiLastTry = millis();
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
}

// ---------------------------------------------------------------- battery / USB
static void batteryTick() {
  static uint32_t last = 0;
  if (last && millis() - last < 2000) return;
  last = millis();
  int mv = M5.Power.getBatteryVoltage();
  if (mv < 2500 || mv > 4600) return;
  float v = mv / 1000.0f;
  battV = battV < 1 ? v : 0.3f * v + 0.7f * battV;
  const float vp[10] = {3.30f, 3.40f, 3.50f, 3.60f, 3.70f, 3.80f, 3.90f, 4.00f, 4.10f, 4.20f};
  const float pp[10] = {0, 4, 9, 18, 30, 45, 60, 75, 90, 100};
  float e = battV, pct;
  if (e <= vp[0]) pct = 0; else if (e >= vp[9]) pct = 100;
  else { int i = 1; while (i < 9 && e > vp[i]) i++; pct = pp[i-1] + (e - vp[i-1]) / (vp[i] - vp[i-1]) * (pp[i] - pp[i-1]); }
  battPct = (int)lroundf(pct);
  // ADV has no charge-status pin: a battery sitting at/above ~4.15 V is treated as on USB.
  static bool bootSeen = false;
  if (!bootSeen) { bootSeen = true; onUsb = v >= 4.15f; }
  else if (!onUsb && battV >= 4.18f) onUsb = true;
  else if (onUsb && battV < 4.10f) onUsb = false;
}

// ---------------------------------------------------------------- IMU

// ---------------------------------------------------------------- v1.2 firm shake -> all 9 lights on
extern bool portalActive;
extern bool updScreen;

static const float SHAKE_SPIKE_G = 1.15f;      // |magnitude - 1g| must exceed this
static const uint32_t SHAKE_SEP_MS = 80;       // spikes must be at least this far apart
static const uint32_t SHAKE_WINDOW_MS = 650;   // both spikes within this window
static const uint32_t SHAKE_COOLDOWN_MS = 3000;
static int shakeSpikes = 0;
static uint32_t shakeFirstMs = 0, shakeLastSpikeMs = 0, shakeCooldownUntil = 0;
static bool shakeAbove = false;

static void shakeFeed(float ax, float ay, float az) {
  float mag = sqrtf(ax * ax + ay * ay + az * az);
  bool above = fabsf(mag - 1.0f) > SHAKE_SPIKE_G;
  uint32_t now = millis();
  bool rising = above && !shakeAbove;   // only the start of a spike counts
  shakeAbove = above;
  bool blocked = clutch || portalActive || updScreen;   // also covers update check/download
  if (blocked) { shakeSpikes = 0; return; }
  if (shakeCooldownUntil && (int32_t)(now - shakeCooldownUntil) < 0) return;
  if (shakeSpikes && now - shakeFirstMs > SHAKE_WINDOW_MS) shakeSpikes = 0;
  if (!rising) return;
  if (shakeSpikes && now - shakeLastSpikeMs < SHAKE_SEP_MS) return;
  if (shakeSpikes == 0) { shakeSpikes = 1; shakeFirstMs = now; shakeLastSpikeMs = now; return; }
  shakeLastSpikeMs = now;
  shakeSpikes++;
  if (shakeSpikes >= 2) {
    shakeSpikes = 0;
    shakeCooldownUntil = now + SHAKE_COOLDOWN_MS;
    enqueue(C_ON, ALL_LIGHTS_MASK);
    toast("SHAKE -> ALL ON", 0xAFE0, 1500);
    M5Cardputer.Speaker.tone(1200, 70);
  }
}

static void imuTick() {
  if (!M5.Imu.isEnabled()) { imuOk = false; return; }
  if (!M5.Imu.update()) return;
  float ax, ay, az;
  if (!M5.Imu.getAccelData(&ax, &ay, &az)) return;
  imuOk = true;
  shakeFeed(ax, ay, az);
  // Pitch/roll from gravity. Signs/axes are relative to the clutch snapshot,
  // so the starting pose (lying in bed, sitting up) does not matter.
  float pitch = atan2f(-ay, sqrtf(ax * ax + az * az)) * 180.0f / PI;
  float roll  = atan2f(ax, az) * 180.0f / PI;
  fPitch = 0.7f * fPitch + 0.3f * pitch;
  // roll wraps at +-180; filter on the circle via the relative delta later
  float d = roll - fRoll;
  while (d > 180) d -= 360; while (d < -180) d += 360;
  fRoll += 0.3f * d;
  while (fRoll > 180) fRoll -= 360; while (fRoll < -180) fRoll += 360;
}

// Map a relative tilt angle to -1..1 with deadzone, full scale at TILT_FULL_DEG.
static float tiltNorm(float deg) {
  float a = fabsf(deg);
  if (a <= TILT_DEAD_DEG) return 0;
  float n = (a - TILT_DEAD_DEG) / (TILT_FULL_DEG - TILT_DEAD_DEG);
  if (n > 1) n = 1;
  return deg < 0 ? -n : n;
}

// ---------------------------------------------------------------- drawing (v1.1: big bold fonts)
static const uint16_t BG = 0x0841, PANEL = 0x18E3, FG = 0xEF7D, DIMC = 0x8410, ACC = 0xFD20, GOOD = 0x07E8, BAD = 0xF986, BLUEC = 0x3C1F;
static const uint8_t BRI_FULL = 200;

// setup portal + updater state (defined below)
extern bool portalActive;
enum UpdState : uint8_t { U_IDLE, U_CHECKING, U_AVAILABLE, U_DOWNLOADING, U_DONE, U_LATEST, U_ERROR };
extern bool updScreen;
extern UpdState updState;
void cycleRotation();
void updateStart();
void startSetupPortal();
void rebootToLauncher();
void portalTick();

static void drawTopBar(Shared& s) {
  canvas.fillRect(0, 0, 240, 18, PANEL);
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextDatum(top_left);
  const char* names[PG_COUNT] = {"LIGHTS", "FAN", "ARM", "STATUS"};
  canvas.setTextColor(ACC, PANEL);
  canvas.drawString(names[page], 4, 1);
  if (page == PG_LIGHTS && multi) {
    canvas.fillRoundRect(78, 2, 52, 15, 3, BLUEC);
    canvas.setTextColor(FG, BLUEC);
    canvas.drawString("MULTI", 82, 1);
  }
  canvas.setTextDatum(top_right);
  char b[12];
  if (onUsb) snprintf(b, sizeof b, "USB");
  else if (battPct >= 0) snprintf(b, sizeof b, "%d%%", battPct);
  else snprintf(b, sizeof b, "--");
  canvas.setTextColor(FG, PANEL);
  canvas.drawString(b, 237, 1);
  int bx = 237 - canvas.textWidth(b) - 8;
  bool wifi = WiFi.status() == WL_CONNECTED;
  uint16_t dot = !cfg.loaded ? ACC : (!wifi ? BAD : (s.haOk ? GOOD : ACC));
  canvas.fillCircle(bx - 5, 9, 5, dot);
  canvas.setTextDatum(top_left);
}

static void drawFooter(const char* hint) {
  canvas.fillRect(0, 121, 240, 14, PANEL);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(FG, PANEL);
  canvas.setTextDatum(top_left);
  canvas.drawString(hint, 3, 120);
}

static void drawLights(Shared& s) {
  const int top = 20, cw = 78, ch = 33;
  for (int i = 0; i < NL; i++) {
    int col = i % 3, row = i / 3;
    int x = 1 + col * 79, y = top + row * 34;
    LightState& L = s.L[i];
    bool on = L.on == 1;
    bool selected = multi ? (selMask & (1 << i)) : (activeIdx == i);
    uint16_t fill = on ? 0x2945 : 0x1082;
    if (on && L.hue >= 0 && L.sat > 15) fill = hsv565(L.hue, 0.6f, 0.5f);
    canvas.fillRoundRect(x, y, cw, ch, 4, fill);
    if (selected) {
      uint16_t sc = multi ? 0x5DFF : ACC;
      canvas.drawRoundRect(x, y, cw, ch, 4, sc);
      canvas.drawRoundRect(x + 1, y + 1, cw - 2, ch - 2, 3, sc);
      canvas.drawRoundRect(x + 2, y + 2, cw - 4, ch - 4, 2, sc);
    }
    // big key number on the left, bold name beside it
    canvas.setFont(&fonts::FreeSansBold12pt7b);
    canvas.setTextDatum(top_left);
    canvas.setTextColor(on ? ACC : DIMC, fill);
    char k[3]; snprintf(k, sizeof k, "%d", i + 1);
    canvas.drawString(k, x + 4, y + 6);
    canvas.setFont(&fonts::FreeSansBold9pt7b);
    canvas.setTextColor(on ? FG : 0xAD75, fill);
    canvas.drawString(LIGHTS[i].name, x + 22, y + 2);
    canvas.setFont(&fonts::Font2);
    if (L.on == 1 && L.bri > 0) { char p[8]; snprintf(p, sizeof p, "%d%%", (int)lroundf(L.bri * 100.0f / 255.0f)); canvas.setTextColor(FG, fill); canvas.drawString(p, x + 22, y + 18); }
    else { canvas.setTextColor(on ? FG : DIMC, fill); canvas.drawString(L.on == 1 ? "ON" : (L.on == 0 ? "off" : "?"), x + 22, y + 18); }
    if (multi && (selMask & (1 << i))) canvas.fillCircle(x + cw - 8, y + ch - 8, 5, 0x5DFF);
  }
  if (clutch) {
    // big live readout over the tiles
    canvas.fillRoundRect(10, 30, 220, 80, 6, PANEL);
    canvas.drawRoundRect(10, 30, 220, 80, 6, ACC);
    uint16_t sw = tiltHue >= 0 ? hsv565(tiltHue, 1, 1) : 0xFFFF;
    canvas.fillRoundRect(18, 38, 40, 40, 4, sw);
    canvas.drawRoundRect(18, 38, 40, 40, 4, FG);
    canvas.setFont(&fonts::FreeSansBold18pt7b);
    canvas.setTextColor(FG, PANEL);
    canvas.setTextDatum(top_left);
    char t[16];
    snprintf(t, sizeof t, "%d%%", tiltBri > 0 ? (int)lroundf(tiltBri * 100.0f / 255.0f) : 0);
    canvas.drawString(t, 68, 36);
    canvas.drawRect(18, 86, 204, 16, DIMC);
    int w = tiltBri > 0 ? (int)(200 * tiltBri / 255.0f) : 0;
    canvas.fillRect(20, 88, w, 12, ACC);
  }
  drawFooter(multi ? "1-9 pick  OK toggle  ESC done" : "1-9 toggle  Aa multi  SPACE+tilt");
}

static void drawBigState(const char* title, const char* state, uint16_t col, const char* sub) {
  canvas.setTextDatum(middle_center);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(FG, BG);
  canvas.drawString(title, 120, 36);
  canvas.setFont(&fonts::FreeSansBold24pt7b);
  canvas.setTextColor(col, BG);
  canvas.drawString(state, 120, 74);
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextColor(FG, BG);
  canvas.drawString(sub, 120, 106);
  canvas.setTextDatum(top_left);
}

static void drawFan(Shared& s) {
  const char* st = s.fan == 1 ? "ON" : (s.fan == 0 ? "OFF" : "?");
  drawBigState("Bed Tent Fan", st, s.fan == 1 ? GOOD : (s.fan == 0 ? 0xAD75 : ACC), "OK or SPACE toggles");
  drawFooter("OK/SPACE toggle   TAB next");
}

static String prettyAlarm(const String& a) {
  if (a == "disarmed") return "DISARMED";
  if (a.startsWith("armed")) return "ARMED";
  if (a == "arming") return "ARMING";
  if (a == "pending") return "PENDING";
  if (a == "triggered") return "TRIGGERED";
  if (a == "unavailable") return "OFFLINE";
  return a == "?" ? "UNKNOWN" : a;
}

static void drawArm(Shared& s) {
  String p = prettyAlarm(s.alarm);
  uint16_t col = p == "ARMED" ? BAD : (p == "DISARMED" ? GOOD : ACC);
  drawBigState("House Alarm", p.c_str(), col, "OK/1 Arm    DEL/0 Disarm");
  drawFooter("OK/1 Arm Away   DEL/0 Disarm");
}

static void drawStatus(Shared& s) {
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextDatum(top_left);
  // doors: two columns, two rows
  for (int d = 0; d < 4; d++) {
    int col = d % 2, row = d / 2;
    int x = 4 + col * 120;
    int yy = 20 + row * 19;
    canvas.setTextColor(FG, BG);
    canvas.drawString(DOOR_NAMES[d], x, yy);
    const char* st = s.door[d] == 1 ? "OPEN" : (s.door[d] == 0 ? "shut" : "?");
    canvas.setTextColor(s.door[d] == 1 ? BAD : (s.door[d] == 0 ? GOOD : DIMC), BG);
    canvas.drawString(st, x + 62, yy);
  }
  int y = 59;
  canvas.setTextColor(FG, BG);
  canvas.drawString("Alarm", 4, y);
  String p = prettyAlarm(s.alarm);
  canvas.setTextColor(p == "ARMED" ? BAD : (p == "DISARMED" ? GOOD : ACC), BG);
  canvas.drawString(p, 66, y);
  canvas.setTextColor(FG, BG);
  canvas.drawString("Fan", 150, y);
  canvas.setTextColor(s.fan == 1 ? GOOD : DIMC, BG);
  canvas.drawString(s.fan == 1 ? "ON" : (s.fan == 0 ? "off" : "?"), 186, y);

  y = 78;
  canvas.setTextColor(FG, BG);
  char b[40];
  if (onUsb) snprintf(b, sizeof b, "Power USB");
  else snprintf(b, sizeof b, "Batt %d%%", battPct);
  canvas.drawString(b, 4, y);
  bool wifi = WiFi.status() == WL_CONNECTED;
  canvas.setTextColor(!cfg.loaded ? ACC : (wifi && s.haOk ? GOOD : BAD), BG);
  canvas.drawString(!cfg.loaded ? "Not set up" : (!wifi ? "No WiFi" : (s.haOk ? "HA OK" : "HA ?")), 110, y);
  canvas.setTextColor(DIMC, BG);
  canvas.drawString(APP_VER, 196, y);

  y = 98;
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(DIMC, BG);
  canvas.drawString("R rotate   U update   S setup", 4, y);
  drawFooter("R rotate  U update  S setup");
}

static void drawPortal() {
  canvas.fillScreen(BG);
  canvas.setTextDatum(top_left);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(ACC, BG);
  canvas.drawString("Phone Setup", 6, 2);
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextColor(FG, BG);
  canvas.drawString("1. Join WiFi:", 6, 30);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(GOOD, BG);
  canvas.drawString(AP_NAME, 6, 48);
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextColor(FG, BG);
  canvas.drawString("2. Open:", 6, 76);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(GOOD, BG);
  canvas.drawString("192.168.4.1", 80, 72);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(DIMC, BG);
  canvas.drawString("Enter WiFi + HA token, Save", 6, 102);
  canvas.pushSprite(0, 0);
}

extern String updMsg;
extern String updNewVer;
extern int updPct;
static void drawUpdate() {
  canvas.fillScreen(BG);
  canvas.setTextDatum(top_left);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(ACC, BG);
  canvas.drawString("Update", 6, 2);
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.setTextColor(FG, BG);
  canvas.drawString(String("Now: ") + APP_VER, 6, 28);
  if (updNewVer.length()) canvas.drawString("New: " + updNewVer, 120, 28);
  canvas.setTextColor(updState == U_ERROR ? BAD : GOOD, BG);
  canvas.drawString(updMsg, 6, 50);
  if (updState == U_DOWNLOADING || updState == U_DONE) {
    canvas.drawRect(6, 74, 228, 18, FG);
    canvas.fillRect(8, 76, (int)(224 * updPct / 100.0f), 14, ACC);
  }
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(FG, BG);
  if (updState == U_DONE) canvas.drawString("OK: restart to M5Launcher", 6, 100);
  else if (updState == U_ERROR || updState == U_LATEST) canvas.drawString("DEL: back", 6, 100);
  canvas.pushSprite(0, 0);
}

static void drawToast() {
  if (!toastMsg.length() || millis() > toastUntil) return;
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  int w = canvas.textWidth(toastMsg) + 18;
  if (w > 236) w = 236;
  int x = (240 - w) / 2;
  canvas.fillRoundRect(x, 50, w, 30, 5, PANEL);
  canvas.drawRoundRect(x, 50, w, 30, 5, toastCol);
  canvas.setTextColor(FG, PANEL);
  canvas.setTextDatum(middle_center);
  canvas.drawString(toastMsg, 120, 65);
  canvas.setTextDatum(top_left);
}

static uint32_t drawnVersion = 0xFFFFFFFF;
static void redraw() {
  if (portalActive) { drawPortal(); return; }
  if (updScreen) { drawUpdate(); return; }
  Shared s;
  xSemaphoreTake(mtx, portMAX_DELAY); s = S; xSemaphoreGive(mtx);
  canvas.fillScreen(BG);
  drawTopBar(s);
  switch (page) {
    case PG_LIGHTS: drawLights(s); break;
    case PG_FAN: drawFan(s); break;
    case PG_ARM: drawArm(s); break;
    default: drawStatus(s); break;
  }
  drawToast();
  canvas.pushSprite(0, 0);
  drawnVersion = s.version;
}

// ---------------------------------------------------------------- actions
static void snapshotStarts(uint16_t mask) {
  Shared s;
  xSemaphoreTake(mtx, portMAX_DELAY); s = S; xSemaphoreGive(mtx);
  for (int i = 0; i < NL; i++) {
    startBri[i] = s.L[i].bri > 0 ? s.L[i].bri : (s.L[i].on == 1 ? 255 : 128);
    startHue[i] = s.L[i].hue >= 0 ? s.L[i].hue : 0;
  }
  int ref = -1;
  for (int i = 0; i < NL; i++) if (mask & (1 << i)) { ref = i; break; }
  tiltBri = ref >= 0 ? startBri[ref] : 128;
  tiltHue = ref >= 0 ? (int)lroundf(startHue[ref]) : 0;
  lastSentBri = -1; lastSentHue = -1;
}

static void clutchBegin() {
  clutchMask = targetMask();
  zeroPitch = fPitch; zeroRoll = fRoll;
  curPitch = curRoll = 0;
  clutch = true;
  snapshotStarts(clutchMask);
  if (!clutchMask) toast("Pick a light first", ACC);
}

static void sendTilt(bool finalSend) {
  if (!clutchMask) return;
  float np = tiltNorm(curPitch);    // forward/back -> brightness
  float nr = tiltNorm(curRoll);     // left/right -> hue
  int ref = -1;
  for (int i = 0; i < NL; i++) if (clutchMask & (1 << i)) { ref = i; break; }
  int sb = startBri[ref];
  int nb = np >= 0 ? (int)lroundf(sb + np * (255 - sb)) : (int)lroundf(sb + np * (sb - 1));
  if (nb < 1) nb = 1; if (nb > 255) nb = 255;
  int nh = (int)lroundf(startHue[ref] + nr * 180.0f);
  while (nh < 0) nh += 360; while (nh >= 360) nh -= 360;
  bool briChanged = fabsf(np) > 0;
  bool hueChanged = fabsf(nr) > 0;
  if (briChanged) tiltBri = nb;
  if (hueChanged) tiltHue = nh;
  if (!briChanged && !hueChanged && !finalSend) return;
  if (!finalSend && millis() - lastTiltSend < TILT_SEND_MS) return;
  int sendBri = briChanged ? nb : -1;
  int sendHue = hueChanged ? nh : -1;
  if (finalSend) {
    sendBri = (briChanged || lastSentBri >= 0) ? tiltBri : -1;
    sendHue = (hueChanged || lastSentHue >= 0) ? tiltHue : -1;
  }
  if (sendBri < 0 && sendHue < 0) return;
  if (!finalSend && (sendBri < 0 || sendBri == lastSentBri) && (sendHue < 0 || sendHue == lastSentHue)) return;

  bool sameStart = true;
  for (int i = 0; i < NL; i++) if ((clutchMask & (1 << i)) && startBri[i] != sb) sameStart = false;
  if (sendBri >= 0 && !sameStart && briChanged) {
    for (int i = 0; i < NL; i++) if (clutchMask & (1 << i)) {
      int s0 = startBri[i];
      int b = np >= 0 ? (int)lroundf(s0 + np * (255 - s0)) : (int)lroundf(s0 + np * (s0 - 1));
      if (b < 1) b = 1; if (b > 255) b = 255;
      enqueue(C_SET, 1 << i, b, sendHue);
    }
  } else {
    enqueue(C_SET, clutchMask, sendBri, sendHue);
  }
  lastTiltSend = millis();
  if (sendBri >= 0) lastSentBri = sendBri;
  if (sendHue >= 0) lastSentHue = sendHue;
}

static void clutchEnd() {
  if (!clutch) return;
  sendTilt(true);
  clutch = false;
}

static void fineStep(int dBriPct, int dHue) {
  uint16_t m = targetMask();
  if (!m) { toast("Pick a light first", ACC); return; }
  Shared s;
  xSemaphoreTake(mtx, portMAX_DELAY); s = S; xSemaphoreGive(mtx);
  int ref = -1;
  for (int i = 0; i < NL; i++) if (m & (1 << i)) { ref = i; break; }
  if (dBriPct) {
    for (int i = 0; i < NL; i++) if (m & (1 << i)) {
      int b = s.L[i].bri > 0 ? s.L[i].bri : (s.L[i].on == 1 ? 255 : 0);
      b += (int)lroundf(dBriPct * 255.0f / 100.0f);
      if (b < 1) b = 1; if (b > 255) b = 255;
      enqueue(C_SET, 1 << i, b, -1);
    }
  }
  if (dHue) {
    float h = s.L[ref].hue >= 0 ? s.L[ref].hue : 0;
    int nh = (int)lroundf(h + dHue);
    while (nh < 0) nh += 360; while (nh >= 360) nh -= 360;
    enqueue(C_SET, m, -1, nh);
  }
}

static int digitFromChar(char c) {
  const char* plain = "123456789";
  const char* shifted = "!@#$%^&*(";
  for (int i = 0; i < 9; i++) if (c == plain[i] || c == shifted[i]) return i;
  return -1;
}

static void onLightKey(int idx) {
  if (multi) selMask ^= (1 << idx);
  else { activeIdx = idx; enqueue(C_TOGGLE, 1 << idx); }
}

static void handleChar(char c) {
  int d = digitFromChar(c);
  if (page == PG_LIGHTS) {
    if (d >= 0) { onLightKey(d); return; }
    if (c == '0' || c == ')') { enqueue(C_OFF, 0x1FF); toast("All 9 lights off", ACC); return; }
    if (c == '=' || c == '+') { enqueue(C_ON, 0x1FF); toast("All 9 lights on", ACC); return; }
    if (c == '`') { if (multi) { multi = false; selMask = 0; toast("Multi-select off"); } return; }
    if (c == ';') { fineStep(+10, 0); return; }
    if (c == '.') { fineStep(-10, 0); return; }
    if (c == ',') { fineStep(0, -15); return; }
    if (c == '/') { fineStep(0, +15); return; }
  } else if (page == PG_ARM) {
    if (c == '1' || c == '!') { enqueue(C_ARM); toast("Arming away...", BAD); return; }
    if (c == '0' || c == ')') { enqueue(C_DISARM); toast("Disarming...", GOOD); return; }
  } else if (page == PG_STATUS) {
    if (c == 'r' || c == 'R') { cycleRotation(); return; }
    if (c == 'u' || c == 'U') { updateStart(); return; }
    if (c == 's' || c == 'S') { startSetupPortal(); return; }
  }
  if (page == PG_FAN && c == ' ') { enqueue(C_FAN_TOGGLE); return; }
  if (c == '`') { page = PG_LIGHTS; return; }
}

// ---------------------------------------------------------------- keyboard
static void keyboardTick() {
  M5Cardputer.update();
  auto& kb = M5Cardputer.Keyboard;
  kb.updateKeyList();
  kb.updateKeysState();
  auto st = kb.keysState();
  KeySnap now;
  for (char c : st.word) now.word += c;
  now.tab = st.tab; now.shift = st.shift; now.enter = st.enter;
  now.backspace = st.del; now.space = st.space;
  now.any = kb.isPressed() > 0;

  if (now.any) lastInputMs = millis();

  if (portalActive) { prevKeys = now; return; }
  if (updScreen) {
    bool escNow = false;
    for (size_t i = 0; i < now.word.length(); i++) if (now.word[i] == (char)96) escNow = true;
    bool escPrev = false;
    for (size_t i = 0; i < prevKeys.word.length(); i++) if (prevKeys.word[i] == (char)96) escPrev = true;
    if (now.enter && !prevKeys.enter && updState == U_DONE) rebootToLauncher();
    else if (((now.backspace && !prevKeys.backspace) || (escNow && !escPrev)) && updState != U_CHECKING && updState != U_DOWNLOADING) updScreen = false;
    prevKeys = now;
    return;
  }

  for (size_t i = 0; i < now.word.length(); i++) {
    char c = now.word[i];
    if (prevKeys.word.indexOf(c) < 0) handleChar(c);
  }
  if (now.tab && !prevKeys.tab) { if (clutch) clutchEnd(); page = (Page)((page + 1) % PG_COUNT); }
  if (now.shift && !prevKeys.shift && page == PG_LIGHTS) {
    multi = !multi;
    if (!multi) selMask = 0;
    else if (activeIdx >= 0) selMask = (1 << activeIdx);
    toast(multi ? "Multi-select ON" : "Multi-select off", BLUEC, 900);
  }
  if (now.enter && !prevKeys.enter) {
    if (page == PG_LIGHTS) {
      if (multi) {
        if (!selMask) toast("Pick lights with 1-9", ACC);
        else {
          Shared s; xSemaphoreTake(mtx, portMAX_DELAY); s = S; xSemaphoreGive(mtx);
          bool allOn = true;
          for (int i = 0; i < NL; i++) if ((selMask & (1 << i)) && s.L[i].on != 1) allOn = false;
          enqueue(allOn ? C_OFF : C_ON, selMask);
        }
      } else if (activeIdx >= 0) enqueue(C_TOGGLE, 1 << activeIdx);
    } else if (page == PG_FAN) enqueue(C_FAN_TOGGLE);
    else if (page == PG_ARM) { enqueue(C_ARM); toast("Arming away...", BAD); }
  }
  if (now.backspace && !prevKeys.backspace) {
    if (page == PG_ARM) { enqueue(C_DISARM); toast("Disarming...", GOOD); }
    else if (page == PG_LIGHTS && multi) selMask = 0;
  }
  if (page == PG_LIGHTS) {
    if (now.space && !prevKeys.space) clutchBegin();
    if (!now.space && prevKeys.space) clutchEnd();
  } else if (clutch) clutchEnd();

  static uint32_t arrowSince = 0, arrowLast = 0; static char arrowChar = 0;
  if (page == PG_LIGHTS && !clutch) {
    char a = 0;
    if (now.word.indexOf(';') >= 0) a = ';';
    else if (now.word.indexOf('.') >= 0) a = '.';
    else if (now.word.indexOf(',') >= 0) a = ',';
    else if (now.word.indexOf('/') >= 0) a = '/';
    if (a && a == arrowChar) {
      if (millis() - arrowSince > 450 && millis() - arrowLast > 220) { handleChar(a); arrowLast = millis(); }
    } else { arrowChar = a; arrowSince = millis(); arrowLast = millis(); }
  }

  prevKeys = now;
}

static void clutchTick() {
  if (!clutch) return;
  curPitch = fPitch - zeroPitch;
  curRoll = fRoll - zeroRoll;
  if (curPitch > 180) curPitch -= 360; if (curPitch < -180) curPitch += 360;
  if (curRoll > 180) curRoll -= 360; if (curRoll < -180) curRoll += 360;
  sendTilt(false);
}

// ---------------------------------------------------------------- v1.1 features: rotation, setup portal, GitHub updater
bool portalActive = false;
bool updScreen = false;
UpdState updState = U_IDLE;
String updMsg, updNewVer, updUrl, updFile;
int updPct = 0;

void cycleRotation() {
  rotationPref = (rotationPref + 1) & 3;
  M5Cardputer.Display.setRotation(rotationPref);
  prefs.begin("hearthrmt", false);
  prefs.putUChar("rot", rotationPref);
  prefs.end();
  canvas.setRotation(0);
  toast(String("Rotation ") + rotationPref, ACC, 900);
}

// ---------------- setup portal ----------------
static WebServer portalServer(80);
static DNSServer portalDns;
static bool portalSaved = false;
static uint32_t portalSavedAt = 0;

static String htmlEscape(const String& s) {
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') o += "&amp;"; else if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else if (c == '"') o += "&quot;"; else o += c;
  }
  return o;
}

static void portalRoot() {
  String url = cfg.url.length() ? cfg.url : String(DEFAULT_HA_URL);
  String h = "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
             "<title>Hearth Remote Setup</title><style>body{font-family:sans-serif;background:#111;color:#eee;padding:16px;max-width:480px;margin:auto}"
             "input{width:100%;font-size:18px;padding:10px;margin:6px 0 14px;box-sizing:border-box;border-radius:8px;border:1px solid #555}"
             "button{width:100%;font-size:20px;padding:12px;border-radius:8px;background:#f5a623;border:0;font-weight:bold}label{font-size:16px}</style></head><body>"
             "<h2>Hearth Remote Setup</h2><form method='POST' action='/save'>"
             "<label>Wi-Fi name</label><input name='ssid' value='" + htmlEscape(cfg.ssid) + "' autocapitalize='off'>"
             "<label>Wi-Fi password</label><input name='pass' type='password' placeholder='" + String(cfg.pass.length() ? "leave blank to keep saved password" : "") + "'>"
             "<label>Home Assistant URL</label><input name='url' value='" + htmlEscape(url) + "' autocapitalize='off'>"
             "<label>Home Assistant token</label><input name='token' type='password' placeholder='" + String(cfg.token.length() ? "leave blank to keep saved token" : "paste long-lived token") + "'>"
             "<button type='submit'>Save</button></form><p>The remote restarts after saving.</p></body></html>";
  portalServer.send(200, "text/html", h);
}

static void portalSave() {
  String ssid = portalServer.arg("ssid"); ssid.trim();
  String pass = portalServer.arg("pass");
  String url = portalServer.arg("url"); url.trim();
  String token = portalServer.arg("token"); token.trim();
  if (ssid.length()) cfg.ssid = ssid;
  if (pass.length()) cfg.pass = pass;
  if (url.length()) cfg.url = url;
  if (token.length()) cfg.token = token;
  normalizeCfg();
  if (!cfg.loaded) {
    portalServer.send(400, "text/html", "<h3>Wi-Fi name and Home Assistant token are both needed.</h3><a href='/'>Back</a>");
    return;
  }
  saveConfigToNvs();
  portalServer.send(200, "text/html", "<html><body style='font-family:sans-serif;background:#111;color:#eee;padding:16px'><h2>Saved!</h2><p>The remote is restarting. You can close this page.</p></body></html>");
  portalSaved = true;
  portalSavedAt = millis();
}

static void portalRedirect() {
  portalServer.sendHeader("Location", "http://192.168.4.1/", true);
  portalServer.send(302, "text/plain", "");
}

void startSetupPortal() {
  if (portalActive) return;
  WiFi.disconnect(true);
  delay(100);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_NAME);   // open network
  delay(200);
  IPAddress ip = WiFi.softAPIP();
  portalDns.setErrorReplyCode(DNSReplyCode::NoError);
  portalDns.start(53, "*", ip);
  portalServer.on("/", HTTP_GET, portalRoot);
  portalServer.on("/save", HTTP_POST, portalSave);
  portalServer.onNotFound(portalRedirect);
  portalServer.begin();
  portalActive = true;
  redraw();
}

void portalTick() {
  if (!portalActive) return;
  portalDns.processNextRequest();
  portalServer.handleClient();
  if (portalSaved && millis() - portalSavedAt > 1500) {
    delay(200);
    ESP.restart();
  }
}

// ---------------- GitHub updater (downloads to SD; never writes flash) ----------------
static int versionNum(String v) {
  v.trim();
  if (v.startsWith("v") || v.startsWith("V")) v.remove(0, 1);
  int dot = v.indexOf('.');
  int maj = dot < 0 ? v.toInt() : v.substring(0, dot).toInt();
  int min = dot < 0 ? 0 : v.substring(dot + 1).toInt();
  return maj * 1000 + min;
}

static bool httpGetString(const String& url, String& out) {
  WiFiClientSecure cli; cli.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setConnectTimeout(8000);
  http.setTimeout(10000);
  if (!http.begin(cli, url)) return false;
  http.addHeader("User-Agent", "HearthRemoteAdv");
  int code = http.GET();
  if (code == 200) out = http.getString();
  http.end();
  return code == 200;
}

static bool downloadToSd(const String& url, const String& path) {
  WiFiClientSecure cli; cli.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setConnectTimeout(8000);
  http.setTimeout(15000);
  if (!http.begin(cli, url)) { updMsg = "Bad download link"; return false; }
  http.addHeader("User-Agent", "HearthRemoteAdv");
  int code = http.GET();
  if (code != 200) { updMsg = "Download failed (" + String(code) + ")"; http.end(); return false; }
  int total = http.getSize();
  if (SD.exists(path)) SD.remove(path);
  File f = SD.open(path, FILE_WRITE);
  if (!f) { updMsg = "Can't write to SD"; http.end(); return false; }
  WiFiClient* stream = http.getStreamPtr();
  uint8_t buf[2048];
  int written = 0;
  uint32_t lastData = millis();
  bool first = true, bad = false;
  while (http.connected() && (total < 0 || written < total)) {
    size_t avail = stream->available();
    if (avail) {
      int n = stream->readBytes(buf, avail > sizeof buf ? sizeof buf : avail);
      if (n <= 0) break;
      if (first) { first = false; if (buf[0] != 0xE9) { bad = true; break; } }
      if ((int)f.write(buf, n) != n) { bad = true; break; }
      written += n;
      lastData = millis();
      if (total > 0) updPct = (int)((int64_t)written * 100 / total);
      drawUpdate();
      portalTick();
    } else {
      if (millis() - lastData > 15000) break;
      delay(2);
    }
  }
  f.close();
  http.end();
  if (bad) { SD.remove(path); updMsg = "Not a valid app file"; return false; }
  if (written < 100000 || (total > 0 && written != total)) { SD.remove(path); updMsg = "Download incomplete"; return false; }
  updPct = 100;
  return true;
}

void updateStart() {
  updScreen = true;
  updNewVer = "";
  updPct = 0;
  if (WiFi.status() != WL_CONNECTED) { updState = U_ERROR; updMsg = "No Wi-Fi"; drawUpdate(); return; }
  if (!sdMounted()) { updState = U_ERROR; updMsg = "No SD card"; drawUpdate(); return; }
  updState = U_CHECKING;
  updMsg = "Checking GitHub...";
  drawUpdate();
  String body;
  if (!httpGetString(UPDATE_MANIFEST_URL, body)) { updState = U_ERROR; updMsg = "Can't reach GitHub"; drawUpdate(); return; }
  JsonDocument doc;
  if (deserializeJson(doc, body)) { updState = U_ERROR; updMsg = "Bad update info"; drawUpdate(); return; }
  updNewVer = (const char*)(doc["version"] | "");
  updUrl = (const char*)(doc["url"] | "");
  if (!updNewVer.length() || !updUrl.length()) { updState = U_ERROR; updMsg = "Bad update info"; drawUpdate(); return; }
  if (versionNum(updNewVer) <= versionNum(APP_VER)) { updState = U_LATEST; updMsg = "Already up to date"; drawUpdate(); return; }
  updState = U_DOWNLOADING;
  updMsg = "Downloading...";
  drawUpdate();
  if (!SD.exists(DL_DIR)) SD.mkdir(DL_DIR);
  updFile = String(DL_DIR) + "/HearthRemoteAdv_" + updNewVer + ".bin";
  if (!downloadToSd(updUrl, updFile)) { updState = U_ERROR; drawUpdate(); return; }
  updState = U_DONE;
  updMsg = "Saved to SD downloads";
  drawUpdate();
}

void rebootToLauncher() {
  // M5Launcher's bootloader opens Launcher after a deep-sleep wake (not after a software restart).
  canvas.fillScreen(BG);
  canvas.setFont(&fonts::FreeSansBold12pt7b);
  canvas.setTextColor(ACC, BG);
  canvas.setTextDatum(middle_center);
  canvas.drawString("Opening M5Launcher", 120, 60);
  canvas.setFont(&fonts::FreeSansBold9pt7b);
  canvas.drawString("SD > downloads > Install", 120, 90);
  canvas.setTextDatum(top_left);
  canvas.pushSprite(0, 0);
  delay(800);
  esp_sleep_enable_timer_wakeup(300000);
  esp_deep_sleep_start();
}

static void loadRotationEarly() {
  Preferences p;
  p.begin("hearthrmt", true);
  rotationPref = p.getUChar("rot", 0) & 3;
  p.end();
}

// ---------------------------------------------------------------- setup / loop
void setup() {
  auto mc = M5.config();
  M5Cardputer.begin(mc, true);
  loadRotationEarly();
  M5Cardputer.Display.setRotation(rotationPref);
  M5Cardputer.Display.setBrightness(BRI_FULL);
  canvas.setColorDepth(16);
  canvas.createSprite(240, 135);
  canvas.fillScreen(BG);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(ACC, BG);
  canvas.drawString(String("Hearth Remote ") + APP_VER, 8, 50);
  canvas.pushSprite(0, 0);

  mtx = xSemaphoreCreateMutex();
  cmdQ = xQueueCreate(24, sizeof(Cmd));

  loadConfig();
  if (cfg.loaded) wifiTick();
  else startSetupPortal();

  lastInputMs = millis();
  batteryTick();
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, nullptr, 0);
  redraw();
}

void loop() {
  keyboardTick();
  imuTick();
  clutchTick();
  wifiTick();
  batteryTick();
  portalTick();

  static uint32_t lastAnim = 0;
  uint32_t ver; xSemaphoreTake(mtx, portMAX_DELAY); ver = S.version; xSemaphoreGive(mtx);
  bool anim = clutch || portalActive || updScreen || (toastMsg.length() && millis() < toastUntil + 100);
  if (ver != drawnVersion || anim || millis() - lastAnim > 1000) { redraw(); lastAnim = millis(); }
  delay(8);
}
