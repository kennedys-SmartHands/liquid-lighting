// Liquid Lighting hub — ESP32 firmware
// Serves the app UI, relays Govee (LAN-first, cloud fallback), outputs E1.31/sACN DMX,
// speaks MQTT (liquid/set commands, liquid/state publishes), and stores shared app config
// so every phone/tablet sees the same rooms, devices, and scenes.

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <ESPAsyncWebServer.h>
#include <AsyncJson.h>
#include <ArduinoJson.h>
#include <PubSubClient.h>
#include "config.h"
#include "web_ui.h"   // generated: gzipped UI in PROGMEM (UI_GZ, UI_GZ_LEN)

// ---------------- state ----------------
AsyncWebServer server(80);

// Optional shared-secret auth (see HUB_TOKEN in config.h). /api/ping stays open.
static bool authOk(AsyncWebServerRequest* req) {
  if (strlen(HUB_TOKEN) == 0) return true;
  if (!req->hasHeader("Authorization")) return false;
  String want = String("Bearer ") + HUB_TOKEN;
  return req->header("Authorization") == want;
}
#define REQUIRE_AUTH(req) if (!authOk(req)) { (req)->send(401, "application/json", "{\"error\":\"unauthorized\"}"); return; }

WiFiUDP sacnUdp;        // E1.31 out
WiFiUDP goveeUdp;       // Govee LAN cmds (target port 4003)
WiFiUDP goveeListen;    // Govee LAN scan replies (local port 4002)
WiFiClient mqttNet;
PubSubClient mqtt(mqttNet);

String cfgGoveeKey = "";
String cfgMqttHost = "", cfgMqttUser = "", cfgMqttPass = "", cfgMqttTopic = "liquid";
uint16_t cfgMqttPort = 1883;

// Govee LAN device table (mac -> ip)
struct GoveeLan { char mac[24]; IPAddress ip; uint32_t seen; };
#define MAX_GOVEE 16
GoveeLan goveeLan[MAX_GOVEE];
uint8_t goveeLanCount = 0;

// sACN universe buffers (refreshed periodically so receivers don't time out)
struct Universe { uint16_t num; uint8_t data[512]; uint8_t seq; bool active; };
#define MAX_UNI 4
Universe unis[MAX_UNI];
uint8_t sacnCid[16];

uint32_t lastSacnTick = 0, lastGoveeScan = 0, lastMqttTry = 0, lastStatePub = 0;

// pending guide auto-offs
static String readFile(const char* path);                    // defined below
static void applyToDevice(JsonObject dev, bool hasOn, bool on, int bri, int r, int g, int b); // defined below
struct PendingOff { char roomId[16]; uint32_t at; bool active; };
#define MAX_PENDING 4
PendingOff pendings[MAX_PENDING];

static void slugify(const char* in, char* out, size_t n) {
  size_t j = 0; bool dash = false;
  for (size_t i = 0; in[i] && j < n - 1; i++) {
    char c = tolower(in[i]);
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) { out[j++] = c; dash = false; }
    else if (!dash && j) { out[j++] = '-'; dash = true; }
  }
  while (j && out[j-1] == '-') j--;
  out[j] = 0;
}

static bool inWindow(const char* startS, const char* endS) {
  struct tm ti;
  if (!getLocalTime(&ti, 50)) return true;   // clock not synced yet → don't block the guide
  int t = ti.tm_hour * 60 + ti.tm_min;
  int sh=21, sm=0, eh=6, em=30;
  sscanf(startS ? startS : "21:00", "%d:%d", &sh, &sm);
  sscanf(endS   ? endS   : "06:30", "%d:%d", &eh, &em);
  int st = sh * 60 + sm, en = eh * 60 + em;
  if (st == en) return true;
  return st < en ? (t >= st && t < en) : (t >= st || t < en);
}

static void setRoom(JsonDocument& app, const char* roomId, bool on, int bri, int r, int g, int b) {
  for (JsonObject room : app["rooms"].as<JsonArray>()) {
    if (strcmp(room["id"] | "", roomId)) continue;
    for (JsonVariant mid : room["members"].as<JsonArray>())
      for (JsonObject dev : app["devices"].as<JsonArray>())
        if (!strcmp(dev["id"] | "", mid.as<const char*>())) { applyToDevice(dev, true, on, bri, r, g, b); delay(60); }
  }
}

static void fireGuide(const char* sl) {
  JsonDocument app;
  if (deserializeJson(app, readFile("/app.json"))) return;
  for (JsonObject gd : app["guides"].as<JsonArray>()) {
    char s[32]; slugify(gd["name"] | "", s, sizeof(s));
    if (strcmp(s, sl)) continue;
    if (gd["armed"] == false) return;
    if (!inWindow(gd["start"] | "21:00", gd["end"] | "06:30")) return;
    int bri = gd["bri"] | 45;
    int r = 255, g = 170, b = 90;
    if (gd["rgb"].is<JsonArray>()) { r = gd["rgb"][0]; g = gd["rgb"][1]; b = gd["rgb"][2]; }
    const char* roomId = gd["room"] | "";
    setRoom(app, roomId, true, bri, r, g, b);
    // schedule/refresh auto-off
    uint32_t at = millis() + (uint32_t)(gd["hold"] | 20) * 1000UL;
    for (uint8_t i = 0; i < MAX_PENDING; i++)
      if (pendings[i].active && !strcmp(pendings[i].roomId, roomId)) { pendings[i].at = at; return; }
    for (uint8_t i = 0; i < MAX_PENDING; i++)
      if (!pendings[i].active) { strlcpy(pendings[i].roomId, roomId, sizeof(pendings[i].roomId)); pendings[i].at = at; pendings[i].active = true; return; }
    return;
  }
}

static void servicePendingOffs() {
  for (uint8_t i = 0; i < MAX_PENDING; i++) {
    if (!pendings[i].active || (int32_t)(millis() - pendings[i].at) < 0) continue;
    pendings[i].active = false;
    JsonDocument app;
    if (deserializeJson(app, readFile("/app.json"))) continue;
    setRoom(app, pendings[i].roomId, false, -1, -1, -1, -1);
  }
}

/* ---------------- sun + schedules ---------------- */
static void execCommand(JsonDocument& cmd); // defined below

// NOAA-style sunrise/sunset, minutes-of-day local; -1 if sun never crosses horizon
static int sunMinute(bool rising, float lat, float lng, struct tm* ti) {
  const float rad = 0.01745329f;
  int n = ti->tm_yday + 1;
  float lngHour = lng / 15.0f;
  float t = n + (((rising ? 6 : 18) - lngHour) / 24.0f);
  float M = (0.9856f * t) - 3.289f;
  float L = M + (1.916f * sinf(M * rad)) + (0.020f * sinf(2 * M * rad)) + 282.634f;
  L = fmodf(L + 360.0f, 360.0f);
  float RA = atanf(0.91764f * tanf(L * rad)) / rad;
  RA = fmodf(RA + 360.0f, 360.0f);
  RA += (floorf(L / 90.0f) * 90.0f - floorf(RA / 90.0f) * 90.0f);
  RA /= 15.0f;
  float sinDec = 0.39782f * sinf(L * rad), cosDec = cosf(asinf(sinDec));
  float cosH = (cosf(90.833f * rad) - (sinDec * sinf(lat * rad))) / (cosDec * cosf(lat * rad));
  if (cosH > 1 || cosH < -1) return -1;
  float H = rising ? 360.0f - acosf(cosH) / rad : acosf(cosH) / rad;
  H /= 15.0f;
  float T = H + RA - (0.06571f * t) - 6.622f;
  float UT = fmodf(T - lngHour, 24.0f); if (UT < 0) UT += 24.0f;
  // convert UTC minutes to local using current tz offset
  time_t nowT = time(nullptr);
  struct tm utc; gmtime_r(&nowT, &utc);
  struct tm loc; localtime_r(&nowT, &loc);
  int tzMin = (loc.tm_hour * 60 + loc.tm_min) - (utc.tm_hour * 60 + utc.tm_min);
  if (tzMin > 720) tzMin -= 1440; if (tzMin < -720) tzMin += 1440;
  int m = (int)roundf(UT * 60.0f) + tzMin;
  return ((m % 1440) + 1440) % 1440;
}

static uint32_t schedLastFired[16]; // (yday<<11)|minute per schedule slot
static void serviceSchedules() {
  static uint32_t lastCheck = 0;
  if (millis() - lastCheck < 20000) return;
  lastCheck = millis();
  struct tm ti;
  if (!getLocalTime(&ti, 50)) return; // no clock yet
  JsonDocument app;
  if (deserializeJson(app, readFile("/app.json"))) return;
  JsonArray sch = app["schedules"];
  if (sch.isNull() || !sch.size()) return;
  float lat = atof(app["lat"] | "28.8"); if (lat == 0) lat = 28.8f;
  float lng = atof(app["lng"] | "-82.6"); if (lng == 0) lng = -82.6f;
  int nowMin = ti.tm_hour * 60 + ti.tm_min;
  uint8_t idx = 0;
  for (JsonObject sc : sch) {
    if (idx >= 16) break;
    uint8_t i = idx++;
    if (sc["enabled"] == false) continue;
    JsonArray days = sc["days"];
    if (!days.isNull() && days.size()) {
      bool ok = false;
      for (JsonVariant dv : days) if (dv.as<int>() == ti.tm_wday) ok = true;
      if (!ok) continue;
    }
    int ft = -1;
    const char* wt = sc["when"]["type"] | "time";
    if (!strcmp(wt, "time")) {
      int h = 18, m = 0;
      sscanf(sc["when"]["at"] | "18:00", "%d:%d", &h, &m);
      ft = h * 60 + m;
    } else {
      ft = sunMinute(!strcmp(wt, "sunrise"), lat, lng, &ti);
      if (ft >= 0) ft = ((ft + (int)(sc["when"]["offset"] | 0)) % 1440 + 1440) % 1440;
    }
    if (ft < 0 || ft != nowMin) continue;
    uint32_t stamp = ((uint32_t)ti.tm_yday << 11) | nowMin;
    if (schedLastFired[i] == stamp) continue;
    schedLastFired[i] = stamp;
    JsonDocument cmd; cmd.set(sc["action"]);
    execCommand(cmd);
  }
}

// ---------------- small helpers ----------------
static String readFile(const char* path) {
  File f = LittleFS.open(path, "r");
  if (!f) return "";
  String s = f.readString();
  f.close();
  return s;
}
static bool writeFile(const char* path, const String& s) {
  File f = LittleFS.open(path, "w");
  if (!f) return false;
  f.print(s);
  f.close();
  return true;
}

static void loadHubConfig() {
  JsonDocument d;
  if (deserializeJson(d, readFile("/config.json"))) return;
  cfgGoveeKey  = d["goveeKey"] | "";
  cfgMqttHost  = d["mqtt"]["host"]  | "";
  cfgMqttPort  = d["mqtt"]["port"]  | 1883;
  cfgMqttUser  = d["mqtt"]["user"]  | "";
  cfgMqttPass  = d["mqtt"]["pass"]  | "";
  cfgMqttTopic = d["mqtt"]["topic"] | "liquid";
}
static void saveHubConfig() {
  JsonDocument d;
  d["goveeKey"] = cfgGoveeKey;
  d["mqtt"]["host"] = cfgMqttHost;
  d["mqtt"]["port"] = cfgMqttPort;
  d["mqtt"]["user"] = cfgMqttUser;
  d["mqtt"]["pass"] = cfgMqttPass;
  d["mqtt"]["topic"] = cfgMqttTopic;
  String out; serializeJson(d, out);
  writeFile("/config.json", out);
}

// ---------------- E1.31 / sACN ----------------
static Universe* uniFor(uint16_t n) {
  for (uint8_t i = 0; i < MAX_UNI; i++) if (unis[i].active && unis[i].num == n) return &unis[i];
  for (uint8_t i = 0; i < MAX_UNI; i++) if (!unis[i].active) {
    unis[i].active = true; unis[i].num = n; unis[i].seq = 0;
    memset(unis[i].data, 0, 512);
    return &unis[i];
  }
  return nullptr; // all slots used
}

static void sacnSend(Universe* u) {
  const uint16_t slots = 512;
  const uint16_t total = 126 + slots;
  static uint8_t p[126 + 512];
  memset(p, 0, 126);
  // Root layer
  p[0]=0x00; p[1]=0x10;                                  // preamble
  const uint8_t acnId[12] = {0x41,0x53,0x43,0x2d,0x45,0x31,0x2e,0x31,0x37,0,0,0};
  memcpy(p+4, acnId, 12);
  uint16_t fl = 0x7000 | (total - 16); p[16]=fl>>8; p[17]=fl&0xFF;
  p[21]=0x04;                                            // root vector = E1.31 data
  memcpy(p+22, sacnCid, 16);
  // Framing layer
  fl = 0x7000 | (total - 38); p[38]=fl>>8; p[39]=fl&0xFF;
  p[43]=0x02;                                            // framing vector = DMX
  strncpy((char*)p+44, "Liquid Lighting Hub", 63);       // source name
  p[108]=100;                                            // priority
  p[111]=u->seq++;                                       // sequence
  p[113]=u->num>>8; p[114]=u->num&0xFF;                  // universe
  // DMP layer
  fl = 0x7000 | (total - 115); p[115]=fl>>8; p[116]=fl&0xFF;
  p[117]=0x02; p[118]=0xA1;                              // DMP vector, addr type
  p[122]=0x01;                                           // addr increment
  uint16_t pv = slots + 1; p[123]=pv>>8; p[124]=pv&0xFF; // property count (+ start code)
  p[125]=0x00;                                           // DMX start code
  memcpy(p+126, u->data, slots);

  IPAddress mcast(239, 255, u->num >> 8, u->num & 0xFF);
  sacnUdp.beginPacket(mcast, 5568);
  sacnUdp.write(p, total);
  sacnUdp.endPacket();
}

static bool dmxSet(uint16_t universe, uint16_t start, JsonArray data) {
  Universe* u = uniFor(universe);
  if (!u) return false;
  uint16_t i = start - 1; // DMX channels are 1-based
  for (JsonVariant v : data) {
    if (i >= 512) break;
    u->data[i++] = (uint8_t)constrain(v.as<int>(), 0, 255);
  }
  sacnSend(u);
  return true;
}

// ---------------- Govee LAN ----------------
static void goveeLanScan() {
  IPAddress mcast(239, 255, 255, 250);
  const char* msg = "{\"msg\":{\"cmd\":\"scan\",\"data\":{\"account_topic\":\"reserve\"}}}";
  goveeListen.beginPacket(mcast, 4001);   // replies come back to our bound port 4002
  goveeListen.print(msg);
  goveeListen.endPacket();
}

static void goveeLanPoll() {
  int len = goveeListen.parsePacket();
  if (len <= 0) return;
  static char buf[512];
  int n = goveeListen.read(buf, sizeof(buf) - 1);
  if (n <= 0) return;
  buf[n] = 0;
  JsonDocument d;
  if (deserializeJson(d, buf)) return;
  const char* mac = d["msg"]["data"]["device"] | "";
  const char* ip  = d["msg"]["data"]["ip"] | "";
  if (!*mac || !*ip) return;
  IPAddress a; if (!a.fromString(ip)) return;
  for (uint8_t i = 0; i < goveeLanCount; i++) {
    if (!strcasecmp(goveeLan[i].mac, mac)) { goveeLan[i].ip = a; goveeLan[i].seen = millis(); return; }
  }
  if (goveeLanCount < MAX_GOVEE) {
    strlcpy(goveeLan[goveeLanCount].mac, mac, sizeof(goveeLan[0].mac));
    goveeLan[goveeLanCount].ip = a;
    goveeLan[goveeLanCount].seen = millis();
    goveeLanCount++;
  }
}

static IPAddress* goveeLanFind(const char* mac) {
  for (uint8_t i = 0; i < goveeLanCount; i++)
    if (!strcasecmp(goveeLan[i].mac, mac)) return &goveeLan[i].ip;
  return nullptr;
}

static void goveeLanSend(IPAddress ip, const String& json) {
  goveeUdp.beginPacket(ip, 4003);
  goveeUdp.print(json);
  goveeUdp.endPacket();
}

// cmd: "power" (0/1) | "brightness" (1-100) | "color" {r,g,b} | "ct" (kelvin)
static bool goveeLanControl(const char* mac, const char* cmd, JsonVariant value) {
  IPAddress* ip = goveeLanFind(mac);
  if (!ip) return false;
  JsonDocument d;
  JsonObject msg = d["msg"].to<JsonObject>();
  if (!strcmp(cmd, "power"))       { msg["cmd"]="turn";       msg["data"]["value"] = value.as<int>() ? 1 : 0; }
  else if (!strcmp(cmd, "brightness")) { msg["cmd"]="brightness"; msg["data"]["value"] = constrain(value.as<int>(), 1, 100); }
  else if (!strcmp(cmd, "color"))  { msg["cmd"]="colorwc";
    msg["data"]["color"]["r"]=value["r"]|0; msg["data"]["color"]["g"]=value["g"]|0; msg["data"]["color"]["b"]=value["b"]|0;
    msg["data"]["colorTemInKelvin"]=0; }
  else if (!strcmp(cmd, "ct"))     { msg["cmd"]="colorwc";
    msg["data"]["color"]["r"]=0; msg["data"]["color"]["g"]=0; msg["data"]["color"]["b"]=0;
    msg["data"]["colorTemInKelvin"]=constrain(value.as<int>(), 2000, 9000); }
  else return false;
  String out; serializeJson(d, out);
  goveeLanSend(*ip, out);
  return true;
}

// ---------------- Govee cloud ----------------
static int goveeCloudControl(const char* sku, const char* mac, const char* cmd, JsonVariant value) {
  if (cfgGoveeKey.isEmpty()) return -1;
  JsonDocument d;
  d["requestId"] = String(millis());
  JsonObject pl = d["payload"].to<JsonObject>();
  pl["sku"] = sku; pl["device"] = mac;
  JsonObject cap = pl["capability"].to<JsonObject>();
  if (!strcmp(cmd, "power"))          { cap["type"]="devices.capabilities.on_off";        cap["instance"]="powerSwitch";       cap["value"]=value.as<int>()?1:0; }
  else if (!strcmp(cmd,"brightness")) { cap["type"]="devices.capabilities.range";         cap["instance"]="brightness";        cap["value"]=constrain(value.as<int>(),1,100); }
  else if (!strcmp(cmd,"color"))      { cap["type"]="devices.capabilities.color_setting"; cap["instance"]="colorRgb";
                                        cap["value"]=(((value["r"]|0)&255)<<16)|(((value["g"]|0)&255)<<8)|((value["b"]|0)&255); }
  else if (!strcmp(cmd,"ct"))         { cap["type"]="devices.capabilities.color_setting"; cap["instance"]="colorTemperatureK"; cap["value"]=constrain(value.as<int>(),2000,9000); }
  else return -2;
  String body; serializeJson(d, body);

  WiFiClientSecure tls; tls.setInsecure();     // KNOWN LIMITATION: cloud TLS is not verified; see SECURITY.md
  HTTPClient http;
  http.begin(tls, "https://openapi.api.govee.com/router/api/v1/device/control");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Govee-API-Key", cfgGoveeKey);
  int code = http.POST(body);
  http.end();
  return code;
}

static String goveeCloudDevices() {
  if (cfgGoveeKey.isEmpty()) return "";
  WiFiClientSecure tls; tls.setInsecure();
  HTTPClient http;
  http.begin(tls, "https://openapi.api.govee.com/router/api/v1/user/devices");
  http.addHeader("Govee-API-Key", cfgGoveeKey);
  int code = http.GET();
  String out = (code == 200) ? http.getString() : "";
  http.end();
  return out;
}

// ---------------- app-config execution (used by MQTT) ----------------
static void wledHttp(const char* host, const String& body) {
  HTTPClient http;
  http.begin(String("http://") + host + "/json/state");
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(3000);
  http.POST(body);
  http.end();
}

// apply {on,bri,rgb} to one device object from app.json
static void applyToDevice(JsonObject dev, bool hasOn, bool on, int bri, int r, int g, int b) {
  const char* kind = dev["kind"] | "";
  if (!strcmp(kind, "wled")) {
    JsonDocument s;
    if (!dev["seg"].isNull()) {                       // segment device
      JsonObject sp = s["seg"][0].to<JsonObject>();
      sp["id"] = dev["seg"].as<int>();
      if (hasOn) { sp["on"] = on; if (on) s["on"] = true; }
      if (bri >= 0) sp["bri"] = bri;
      if (r >= 0) { JsonArray c0 = sp["col"].add<JsonArray>(); c0.add(r); c0.add(g); c0.add(b); }
    } else {
      if (hasOn) s["on"] = on;
      if (bri >= 0) s["bri"] = bri;
      if (r >= 0) { JsonArray col = s["seg"][0]["col"].to<JsonArray>(); JsonArray c0 = col.add<JsonArray>(); c0.add(r); c0.add(g); c0.add(b); }
    }
    String body; serializeJson(s, body);
    wledHttp(dev["host"] | "", body);
  } else if (!strcmp(kind, "govee")) {
    const char* mac = dev["mac"] | ""; const char* sku = dev["sku"] | "";
    JsonDocument v;
    if (hasOn) { v.set(on ? 1 : 0); if (!goveeLanControl(mac, "power", v)) goveeCloudControl(sku, mac, "power", v); }
    if (bri >= 0) { v.set(map(constrain(bri,0,255),0,255,1,100)); if (!goveeLanControl(mac,"brightness",v)) goveeCloudControl(sku,mac,"brightness",v); }
    if (r >= 0) { JsonDocument c; c["r"]=r; c["g"]=g; c["b"]=b; if (!goveeLanControl(mac,"color",c)) goveeCloudControl(sku,mac,"color",c); }
  } else if (!strcmp(kind, "dmx")) {
    uint16_t uni = dev["universe"] | 1, start = dev["start"] | 1, count = dev["count"] | 1;
    Universe* u = uniFor(uni);
    if (!u) return;
    int rr = (hasOn && !on) ? 0 : (r >= 0 ? r : 255);
    int gg = (hasOn && !on) ? 0 : (g >= 0 ? g : 255);
    int bb = (hasOn && !on) ? 0 : (b >= 0 ? b : 255);
    if (bri >= 0) { rr = rr * bri / 255; gg = gg * bri / 255; bb = bb * bri / 255; }
    uint16_t i = start - 1;
    for (uint16_t px = 0; px < count && i + 2 < 512; px++) { u->data[i++]=rr; u->data[i++]=gg; u->data[i++]=bb; }
    sacnSend(u);
  }
}

// MQTT command: {"scene":"name"} | {"all":"off"} | {"device":"name-or-id",on/bri/rgb} | {"room":"name",on/bri/rgb}
static void execCommand(JsonDocument& cmd) {
  JsonDocument app;
  if (deserializeJson(app, readFile("/app.json"))) return;
  JsonArray devices = app["devices"];

  auto pull = [&](JsonVariant src, bool& hasOn, bool& on, int& bri, int& r, int& g, int& b) {
    hasOn = !src["on"].isNull(); on = src["on"] | false;
    bri = src["bri"].isNull() ? -1 : constrain(src["bri"].as<int>(), 0, 255);
    r = g = b = -1;
    if (src["rgb"].is<JsonArray>() && src["rgb"].size() == 3) { r = src["rgb"][0]; g = src["rgb"][1]; b = src["rgb"][2]; }
  };

  if (!cmd["scene"].isNull()) {
    const char* name = cmd["scene"];
    for (JsonObject sc : app["scenes"].as<JsonArray>()) {
      if (strcasecmp(sc["name"] | "", name)) continue;
      for (JsonObject dev : devices) {
        JsonVariant st = sc["states"][dev["id"] | ""];
        if (st.isNull()) continue;
        int r=-1,g=-1,b=-1;
        if (st["rgb"].is<JsonArray>()) { r=st["rgb"][0]; g=st["rgb"][1]; b=st["rgb"][2]; }
        applyToDevice(dev, true, st["on"] | false, st["bri"] | -1, r, g, b);
        delay(60); // pace govee cloud
      }
      return;
    }
  } else if (!cmd["all"].isNull()) {
    bool on = !strcasecmp(cmd["all"] | "off", "on");
    for (JsonObject dev : devices) { applyToDevice(dev, true, on, -1, -1, -1, -1); delay(60); }
  } else if (!cmd["device"].isNull()) {
    const char* key = cmd["device"];
    bool hasOn, on; int bri, r, g, b;
    pull(cmd, hasOn, on, bri, r, g, b);
    for (JsonObject dev : devices)
      if (!strcasecmp(dev["name"] | "", key) || !strcmp(dev["id"] | "", key))
        applyToDevice(dev, hasOn, on, bri, r, g, b);
  } else if (!cmd["room"].isNull()) {
    const char* key = cmd["room"];
    bool hasOn, on; int bri, r, g, b;
    pull(cmd, hasOn, on, bri, r, g, b);
    for (JsonObject room : app["rooms"].as<JsonArray>()) {
      if (strcasecmp(room["name"] | "", key)) continue;
      for (JsonVariant mid : room["members"].as<JsonArray>())
        for (JsonObject dev : devices)
          if (!strcmp(dev["id"] | "", mid.as<const char*>())) { applyToDevice(dev, hasOn, on, bri, r, g, b); delay(60); }
    }
  }
}

// ---------------- MQTT ----------------
static void mqttCallback(char* topic, byte* payload, unsigned int len) {
  String motionPrefix = cfgMqttTopic + "/motion/";
  if (String(topic).startsWith(motionPrefix)) { fireGuide(topic + motionPrefix.length()); return; }
  String set = cfgMqttTopic + "/set";
  if (set != topic) return;
  JsonDocument cmd;
  if (deserializeJson(cmd, payload, len)) return;
  execCommand(cmd);
}

static void mqttEnsure() {
  if (cfgMqttHost.isEmpty()) return;
  if (mqtt.connected()) { mqtt.loop(); return; }
  if (millis() - lastMqttTry < 5000) return;
  lastMqttTry = millis();
  mqtt.setServer(cfgMqttHost.c_str(), cfgMqttPort);
  mqtt.setCallback(mqttCallback);
  mqtt.setBufferSize(1024);
  String willTopic = cfgMqttTopic + "/status";
  bool ok = cfgMqttUser.isEmpty()
    ? mqtt.connect(HOSTNAME, willTopic.c_str(), 0, true, "offline")
    : mqtt.connect(HOSTNAME, cfgMqttUser.c_str(), cfgMqttPass.c_str(), willTopic.c_str(), 0, true, "offline");
  if (ok) {
    mqtt.publish(willTopic.c_str(), "online", true);
    mqtt.subscribe((cfgMqttTopic + "/set").c_str());
    mqtt.subscribe((cfgMqttTopic + "/motion/#").c_str());
  }
}

static void mqttPublishState() {
  if (!mqtt.connected() || millis() - lastStatePub < 30000) return;
  lastStatePub = millis();
  JsonDocument app;
  if (deserializeJson(app, readFile("/app.json"))) return;
  JsonDocument st;
  st["devices"] = app["devices"].size();
  st["rooms"]   = app["rooms"].size();
  st["scenes"]  = app["scenes"].size();
  st["goveeLan"] = goveeLanCount;
  st["heap"] = ESP.getFreeHeap();
  String out; serializeJson(st, out);
  mqtt.publish((cfgMqttTopic + "/state").c_str(), out.c_str(), true);
}

// ---------------- HTTP API ----------------
static void setupServer() {
  // UI (gzipped, from PROGMEM)
  server.on("/", HTTP_GET, [](AsyncWebServerRequest* req) {
    AsyncWebServerResponse* res = req->beginResponse(200, "text/html", UI_GZ, UI_GZ_LEN);
    res->addHeader("Content-Encoding", "gzip");
    req->send(res);
  });

  server.on("/api/ping", HTTP_GET, [](AsyncWebServerRequest* req) {
    String s = String("{\"ok\":true,\"hub\":\"esp32\",\"version\":\"") + HUB_VERSION +
               "\",\"ip\":\"" + WiFi.localIP().toString() + "\"}";
    req->send(200, "application/json", s);
  });

  // mDNS query for WLED (_wled._tcp) + current Govee LAN table.
  // Note: the mDNS query blocks ~2s; fine for a manual scan button.
  server.on("/api/discover", HTTP_GET, [](AsyncWebServerRequest* req) {
    REQUIRE_AUTH(req);
    goveeLanScan();
    JsonDocument d;
    JsonArray wled = d["wled"].to<JsonArray>();
    int n = MDNS.queryService("wled", "tcp");
    for (int i = 0; i < n; i++) {
      JsonObject w = wled.add<JsonObject>();
      w["ip"] = MDNS.IP(i).toString();
      w["name"] = MDNS.hostname(i);
    }
    JsonArray gv = d["govee"].to<JsonArray>();
    for (uint8_t i = 0; i < goveeLanCount; i++) {
      JsonObject g = gv.add<JsonObject>();
      g["mac"] = goveeLan[i].mac;
      g["ip"] = goveeLan[i].ip.toString();
      g["sku"] = "";
    }
    String out; serializeJson(d, out);
    req->send(200, "application/json", out);
  });

  server.on("/api/config", HTTP_GET, [](AsyncWebServerRequest* req) {
    REQUIRE_AUTH(req);
    JsonDocument d;
    d["goveeKey"] = cfgGoveeKey.length() ? "(set)" : "";
    d["mqtt"]["host"] = cfgMqttHost; d["mqtt"]["port"] = cfgMqttPort;
    d["mqtt"]["user"] = cfgMqttUser; d["mqtt"]["topic"] = cfgMqttTopic;
    String out; serializeJson(d, out);
    req->send(200, "application/json", out);
  });
  server.addHandler(new AsyncCallbackJsonWebHandler("/api/config", [](AsyncWebServerRequest* req, JsonVariant& json) {
    REQUIRE_AUTH(req);
    JsonObject d = json.as<JsonObject>();
    if (!d["goveeKey"].isNull() && strcmp(d["goveeKey"] | "", "(set)")) cfgGoveeKey = (const char*)(d["goveeKey"] | "");
    if (!d["mqtt"].isNull()) {
      cfgMqttHost = (const char*)(d["mqtt"]["host"] | ""); cfgMqttPort = d["mqtt"]["port"] | 1883;
      cfgMqttUser = (const char*)(d["mqtt"]["user"] | ""); cfgMqttPass = (const char*)(d["mqtt"]["pass"] | "");
      cfgMqttTopic = (const char*)(d["mqtt"]["topic"] | "liquid");
      if (mqtt.connected()) mqtt.disconnect();
    }
    saveHubConfig();
    req->send(200, "application/json", "{\"ok\":true}");
  }));

  server.on("/api/appconfig", HTTP_GET, [](AsyncWebServerRequest* req) {
    REQUIRE_AUTH(req);
    String s = readFile("/app.json");
    req->send(200, "application/json", s.length() ? s : "{}");
  });
  AsyncCallbackJsonWebHandler* appH = new AsyncCallbackJsonWebHandler("/api/appconfig", [](AsyncWebServerRequest* req, JsonVariant& json) {
    REQUIRE_AUTH(req);
    String out; serializeJson(json, out);
    writeFile("/app.json", out);
    req->send(200, "application/json", "{\"ok\":true}");
  });
  appH->setMaxContentLength(24576);
  server.addHandler(appH);

  server.addHandler(new AsyncCallbackJsonWebHandler("/api/govee", [](AsyncWebServerRequest* req, JsonVariant& json) {
    REQUIRE_AUTH(req);
    JsonObject d = json.as<JsonObject>();
    const char* mac = d["device"] | ""; const char* sku = d["sku"] | ""; const char* cmd = d["cmd"] | "";
    JsonVariant value = d["value"];
    if (goveeLanControl(mac, cmd, value)) { req->send(200, "application/json", "{\"ok\":true,\"via\":\"lan\"}"); return; }
    int code = goveeCloudControl(sku, mac, cmd, value);
    if (code == 200) req->send(200, "application/json", "{\"ok\":true,\"via\":\"cloud\"}");
    else if (code == -1) req->send(400, "application/json", "{\"error\":\"no Govee API key on hub and device not on LAN\"}");
    else req->send(502, "application/json", String("{\"error\":\"cloud HTTP ") + code + "\"}");
  }));

  server.on("/api/govee/devices", HTTP_GET, [](AsyncWebServerRequest* req) {
    REQUIRE_AUTH(req);
    goveeLanScan();
    String s = goveeCloudDevices();
    if (s.length()) req->send(200, "application/json", s);
    else req->send(400, "application/json", "{\"error\":\"set the Govee API key on the hub first\"}");
  });

  server.addHandler(new AsyncCallbackJsonWebHandler("/api/dmx", [](AsyncWebServerRequest* req, JsonVariant& json) {
    REQUIRE_AUTH(req);
    JsonObject d = json.as<JsonObject>();
    if (dmxSet(d["universe"] | 1, d["start"] | 1, d["data"].as<JsonArray>()))
      req->send(200, "application/json", "{\"ok\":true}");
    else
      req->send(507, "application/json", "{\"error\":\"universe table full (4 max)\"}");
  }));

  server.addHandler(new AsyncCallbackJsonWebHandler("/api/scene", [](AsyncWebServerRequest* req, JsonVariant& json) {
    REQUIRE_AUTH(req);
    JsonDocument cmd; cmd.set(json);
    execCommand(cmd);
    req->send(200, "application/json", "{\"ok\":true}");
  }));

  server.onNotFound([](AsyncWebServerRequest* req) {
    if (req->method() == HTTP_OPTIONS) req->send(200);
    else req->send(404, "application/json", "{\"error\":\"not found\"}");
  });
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Headers", "Content-Type, Authorization");
  server.begin();
}

// ---------------- setup / loop ----------------
void setup() {
  Serial.begin(115200);
  LittleFS.begin(true);
  loadHubConfig();
  esp_fill_random(sacnCid, 16);

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("WiFi");
  while (WiFi.status() != WL_CONNECTED) { delay(300); Serial.print("."); }
  Serial.printf("\nIP: %s\n", WiFi.localIP().toString().c_str());

  MDNS.begin(HOSTNAME);
  MDNS.addService("http", "tcp", 80);
  // Local clock for guide windows — TZ matches Florida; change if the house moves.
  configTzTime("EST5EDT,M3.2.0/2,M11.1.0/2", "pool.ntp.org", "time.nist.gov");

  sacnUdp.begin(5568);
  goveeUdp.begin(0);
  goveeListen.begin(4002);   // Govee scan replies arrive here
  goveeLanScan();

  setupServer();
  Serial.printf("Liquid Lighting hub v%s at http://%s.local\n", HUB_VERSION, HOSTNAME);
}

void loop() {
  goveeLanPoll();
  mqttEnsure();
  mqttPublishState();
  servicePendingOffs();
  serviceSchedules();

  // keep sACN receivers alive (they time out after ~2.5s without frames)
  if (millis() - lastSacnTick > 800) {
    lastSacnTick = millis();
    for (uint8_t i = 0; i < MAX_UNI; i++) if (unis[i].active) sacnSend(&unis[i]);
  }
  // rescan Govee LAN every 5 minutes
  if (millis() - lastGoveeScan > 300000) { lastGoveeScan = millis(); goveeLanScan(); }
  delay(2);
}
