// ============================================================================
//  CPLab Tracking - common layer shared by every Tab5 role
//  Festo CP Lab 400 "smartphone cases" line - Production & Maintenance tracking
//
//  Board   : M5Stack Tab5 (ESP32-P4 + ESP32-C6 for Wi-Fi), m5stack esp32 core 3.2.x
//  Libs    : M5Unified, M5GFX, PubSubClient (Nick O'Leary), ArduinoJson 7.x
//
//  This file is IDENTICAL in every sketch folder. Edit it once, copy it everywhere.
//
//  MQTT conventions (TOPIC_ROOT = "cplab"):
//    cplab/status/<devId>          "online"/"offline"   (retained, LWT)
//    cplab/hb/<devId>              heartbeat JSON every 10 s
//    cplab/cmd/<target>/msg        {"text","from","level":"info|warn|alarm","duration":s}
//    cplab/cmd/<target>/action     {"cmd":"reboot|identify|reset|..."}
//    cplab/ack/<devId>             acknowledgement of a displayed message
//    <target> = devId (e.g. prod-st2) | group ("prod" / "maint") | "all"
//    cplab/rel/<devId>/status      outage-handling status every 1 s (retained),
//                                  also the echo probe (spec v5, cplab_reliability.h)
//
//  Every data message goes through cp::publish(): it gets a "seq", is buffered
//  while the broker is unreachable, sent by OPC UA after 15 s (ns=1;s=<topic>
//  on opc.tcp://OPC_HOST:4840/) and replayed over MQTT afterwards (20 msg/s).
//  Needs the library in firmware/libraries/open62541 (see its README).
// ============================================================================
#pragma once
#include <M5Unified.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <time.h>
#include <sys/time.h>
#include "config.h"
#include "cplab_reliability.h"
#include <open62541.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#ifndef OPC_ENABLED
#define OPC_ENABLED 1                  // 0: no OPC UA fallback, keep buffering
#endif
#ifndef OPC_HOST
#define OPC_HOST BROKER_HOST           // Node-RED's OPC UA server, on the laptop
#endif
#ifndef OPC_PORT
#define OPC_PORT 4840
#endif

#ifndef FW_VERSION
#define FW_VERSION "1.0.0"
#endif

// --- Tab5: SDIO link between ESP32-P4 and the ESP32-C6 Wi-Fi co-processor ---
#define SDIO2_CLK GPIO_NUM_12
#define SDIO2_CMD GPIO_NUM_13
#define SDIO2_D0  GPIO_NUM_11
#define SDIO2_D1  GPIO_NUM_10
#define SDIO2_D2  GPIO_NUM_9
#define SDIO2_D3  GPIO_NUM_8
#define SDIO2_RST GPIO_NUM_15

// ============================================================================
//  UI palette & helpers  (no accented characters: GFX free fonts are ASCII)
// ============================================================================
namespace ui {
constexpr uint16_t c565(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}
constexpr uint16_t BG    = c565(230, 233, 236);  // anodised aluminium
constexpr uint16_t PANEL = c565(255, 255, 255);
constexpr uint16_t INK   = c565(22, 33, 43);
constexpr uint16_t MUTED = c565(96, 108, 118);
constexpr uint16_t LINE  = c565(196, 202, 208);
constexpr uint16_t BLUE  = c565(10, 138, 208);   // Festo-like blue
constexpr uint16_t GREEN = c565(31, 157, 85);
constexpr uint16_t AMBER = c565(232, 163, 23);
constexpr uint16_t RED   = c565(207, 59, 59);
constexpr uint16_t GREY  = c565(140, 150, 159);
constexpr uint16_t WHITE = c565(255, 255, 255);

int W = 1280, H = 720;
constexpr int HEADER_H = 72;

struct Button {
  int x, y, w, h;
  const char* label;
  uint16_t color;
  bool contains(int px, int py) const { return px >= x && px < x + w && py >= y && py < y + h; }
  void draw(bool active = false) const {
    uint16_t bg = active ? INK : color;
    M5.Display.fillRoundRect(x, y, w, h, 10, bg);
    M5.Display.setFont(&fonts::FreeSansBold12pt7b);
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(WHITE, bg);
    M5.Display.setTextDatum(middle_center);
    M5.Display.drawString(label, x + w / 2, y + h / 2);
  }
};

inline void panel(int x, int y, int w, int h, const char* title = nullptr) {
  M5.Display.fillRoundRect(x, y, w, h, 8, PANEL);
  M5.Display.drawRoundRect(x, y, w, h, 8, LINE);
  if (title) {
    M5.Display.setFont(&fonts::FreeSans12pt7b);
    M5.Display.setTextSize(1);
    M5.Display.setTextColor(MUTED, PANEL);
    M5.Display.setTextDatum(top_left);
    M5.Display.drawString(title, x + 16, y + 12);
  }
}

inline void text(const String& s, int x, int y, const lgfx::IFont* f, uint16_t fg, uint16_t bg,
                 textdatum_t datum = top_left, float size = 1.0f) {
  M5.Display.setFont(f);
  M5.Display.setTextSize(size);
  M5.Display.setTextColor(fg, bg);
  M5.Display.setTextDatum(datum);
  M5.Display.drawString(s, x, y);
  M5.Display.setTextSize(1);
}
}  // namespace ui

// ============================================================================
//  Network layer
// ============================================================================
namespace cp {
WiFiClient net;
PubSubClient mqtt(net);
String devId, devRole, devGroup, devTitle;

// hooks set by each sketch
void (*onMessage)(const String& topic, const String& payload) = nullptr;
void (*onSubscribe)() = nullptr;
void (*onAction)(JsonDocument& d) = nullptr;

bool requestRedraw = false;     // sketch must redraw the full screen when true
uint32_t identifyUntil = 0;

struct Overlay {
  String text, from, level;
  uint32_t until = 0;
  bool visible = false, dirty = false;
} ov;

inline String topic(const String& sub) { return String(TOPIC_ROOT) + "/" + sub; }

// ---- outage handling: the reliability link talks to MQTT through this port
uint32_t mqttSince = 0;
struct MqttPort : rel::Port {
  bool connected() override { return mqtt.connected(); }
  uint32_t connectedSinceMs() override { return mqttSince; }
  bool publish(const std::string& t, const std::string& p, bool retain) override {
    return mqtt.connected() && mqtt.publish(t.c_str(), p.c_str(), retain);
  }
  void forceReconnect() override { net.stop(); }   // probe timeout: the link is dead
} port;
// ---- OPC UA fallback: a queue written by its own task, so the screen never
//      waits for the network (connect ~120 ms, write 4-24 ms measured on a Tab5)
struct OpcTaskPort : rel::OpcPort {
  struct Item { rel::Msg m; std::string payload; };
  std::deque<Item> q;
  SemaphoreHandle_t mtx = nullptr;
  std::string stTopic, stPayload;
  bool stDirty = false;
  volatile bool up = false;          // session open (for the header)
  volatile uint32_t lost = 0;        // writes refused by the server (unknown node...)

  void begin() {
    mtx = xSemaphoreCreateMutex();
    xTaskCreate(&OpcTaskPort::taskMain, "opcua", 16384, this, 1, nullptr);
  }
  void lock() { xSemaphoreTake(mtx, portMAX_DELAY); }
  void unlock() { xSemaphoreGive(mtx); }

  void enqueue(const rel::Msg& m, const std::string& p) override { lock(); q.push_back({m, p}); unlock(); }
  std::deque<rel::Msg> takeBack() override {
    std::deque<rel::Msg> out;
    lock(); for (auto& e : q) out.push_back(e.m); q.clear(); unlock();
    return out;
  }
  size_t pending() override { lock(); size_t n = q.size(); unlock(); return n; }
  bool dropOldest() override { lock(); bool ok = !q.empty(); if (ok) q.pop_front(); unlock(); return ok; }
  void setStatus(const std::string& t, const std::string& p) override {
    lock(); stTopic = t; stPayload = p; stDirty = true; unlock();
  }

  static bool linkError(UA_StatusCode rc) {
    return rc == UA_STATUSCODE_BADCONNECTIONCLOSED || rc == UA_STATUSCODE_BADSECURECHANNELCLOSED ||
           rc == UA_STATUSCODE_BADSERVERNOTCONNECTED || rc == UA_STATUSCODE_BADSESSIONIDINVALID ||
           rc == UA_STATUSCODE_BADTIMEOUT || rc == UA_STATUSCODE_BADCOMMUNICATIONERROR ||
           rc == UA_STATUSCODE_BADDISCONNECT;
  }
  static UA_StatusCode write(UA_Client* c, const std::string& topic, const std::string& payload) {
    UA_String s;
    s.length = payload.size();
    s.data = (UA_Byte*)payload.data();
    UA_Variant v;
    UA_Variant_setScalar(&v, &s, &UA_TYPES[UA_TYPES_STRING]);
    return UA_Client_writeValueAttribute(c, UA_NODEID_STRING(1, (char*)topic.c_str()), &v);
  }
  static void taskMain(void* arg) { ((OpcTaskPort*)arg)->run(); }

  void run() {
    char url[80];
    snprintf(url, sizeof url, "opc.tcp://%s:%d/", OPC_HOST, OPC_PORT);
    UA_Client* c = nullptr;
    uint32_t lastFail = 0;
    for (;;) {
      lock(); bool work = !q.empty() || stDirty; unlock();
      if (!work || WiFi.status() != WL_CONNECTED) {
        if (up) UA_Client_run_iterate(c, 0);         // keep the session alive
        vTaskDelay(pdMS_TO_TICKS(50));
        continue;
      }
      if (!up) {
        if (lastFail && millis() - lastFail < 2000) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        if (!c) {
          c = UA_Client_new();
          UA_ClientConfig* cc = UA_Client_getConfig(c);
          UA_ClientConfig_setDefault(cc);
          cc->logging = UA_Log_Stdout_new(UA_LOGLEVEL_WARNING);
          cc->timeout = 1000;
        }
        if (UA_Client_connect(c, url) != UA_STATUSCODE_GOOD) {
          UA_Client_disconnect(c);
          lastFail = millis();
          continue;
        }
        up = true;
      }
      std::string t, p;                              // the status first, then one message
      lock(); bool st = stDirty; if (st) { t = stTopic; p = stPayload; stDirty = false; } unlock();
      if (st && linkError(write(c, t, p))) {
        lock(); if (!stDirty) { stTopic = t; stPayload = p; stDirty = true; } unlock();
        up = false; UA_Client_disconnect(c); lastFail = millis();
        continue;
      }
      Item it; bool have = false;
      lock(); if (!q.empty()) { it = q.front(); q.pop_front(); have = true; } unlock();
      if (!have) continue;
      UA_StatusCode rc = write(c, it.m.topic, it.payload);
      if (rc == UA_STATUSCODE_GOOD) continue;
      if (linkError(rc)) {                           // keep it, reconnect
        lock(); q.push_front(it); unlock();
        up = false; UA_Client_disconnect(c); lastFail = millis();
      } else {
        lost++;                                      // refused by the server: shows as a gap
        Serial.printf("OPC UA write %s refused: %s\n", it.m.topic.c_str(), UA_StatusCode_name(rc));
      }
    }
  }
} opcPort;

rel::Link* link = nullptr;
String bootId;

// Epoch ms once NTP has set the clock, millis() before (still increasing)
inline uint64_t wallMs() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  if (tv.tv_sec > 1700000000) return (uint64_t)tv.tv_sec * 1000ULL + tv.tv_usec / 1000;
  return millis();
}

// Data messages go through the link (seq, buffer, replay). Heartbeats are
// never buffered: sent only while the link is CONNECTED.
inline bool publish(const String& sub, const String& payload, bool retain = false) {
  if (sub.startsWith("hb/")) {
    if (!link || link->state() != rel::CONNECTED || !mqtt.connected()) return false;
    return mqtt.publish(topic(sub).c_str(), payload.c_str(), retain);
  }
  if (!link) return false;
  link->publish(topic(sub).c_str(), payload.c_str(), retain, millis(), wallMs());
  return true;
}
inline bool publishJson(const String& sub, JsonDocument& d, bool retain = false) {
  String s;
  serializeJson(d, s);
  return publish(sub, s, retain);
}
inline void subscribe(const String& sub) { mqtt.subscribe(topic(sub).c_str(), 1); }

inline bool canDraw() { return !ov.visible; }

void heartbeat() {
  JsonDocument d;
  d["id"] = devId;
  d["role"] = devRole;
  d["group"] = devGroup;
  d["title"] = devTitle;
  d["ip"] = WiFi.localIP().toString();
  d["rssi"] = WiFi.RSSI();
  d["up"] = millis() / 1000;
  d["fw"] = FW_VERSION;
  d["heap"] = ESP.getFreeHeap();
  publishJson("hb/" + devId, d);
}

void callback(char* t, byte* p, unsigned int n) {
  String tp(t), pl;
  pl.reserve(n);
  for (unsigned i = 0; i < n; i++) pl += (char)p[i];

  if (link && tp == link->statusTopic().c_str()) {   // our own status: echo probe
    JsonDocument e;
    if (deserializeJson(e, pl) == DeserializationError::Ok)
      link->onEcho((const char*)(e["boot"] | ""), e["probe"] | -1, e["seq"] | 0, millis());
    return;
  }
  const String cmdRoot = String(TOPIC_ROOT) + "/cmd/";
  if (tp.startsWith(cmdRoot)) {
    String rest = tp.substring(cmdRoot.length());          // "<target>/<kind>"
    int s = rest.indexOf('/');
    if (s < 0) return;
    String target = rest.substring(0, s), kind = rest.substring(s + 1);
    if (target != "all" && target != devId && target != devGroup) return;

    JsonDocument d;
    bool bad = deserializeJson(d, pl) != DeserializationError::Ok;
    if (kind == "msg") {
      uint32_t dur = 15;
      if (bad) { ov.text = pl; ov.from = "Superviseur"; ov.level = "info"; }
      else {
        ov.text  = d["text"]  | "";
        ov.from  = d["from"]  | "Superviseur";
        ov.level = d["level"] | "info";
        dur      = d["duration"] | 15;
      }
      ov.until = millis() + dur * 1000UL;
      ov.visible = true;
      ov.dirty = true;
      M5.Speaker.tone(ov.level == "alarm" ? 2600 : 1800, 150);
      JsonDocument a;
      a["id"] = devId;
      a["text"] = ov.text;
      publishJson("ack/" + devId, a);
    } else if (kind == "action" && !bad) {
      String cmd = d["cmd"] | "";
      if (cmd == "reboot") { delay(300); ESP.restart(); }
      else if (cmd == "identify") { identifyUntil = millis() + 5000; }
      else if (onAction) onAction(d);
    }
    return;
  }
  if (onMessage) onMessage(tp, pl);
}

uint32_t lastWifiTry = 0, lastMqttTry = 0, lastHb = 0;

void begin(const String& id, const String& role, const String& group, const String& title) {
  devId = id; devRole = role; devGroup = group; devTitle = title;
  bootId = String(esp_random(), HEX);
  link = new rel::Link(port, OPC_ENABLED ? &opcPort : nullptr, devId.c_str(), TOPIC_ROOT, bootId.c_str());
  if (OPC_ENABLED) opcPort.begin();
  WiFi.setPins(SDIO2_CLK, SDIO2_CMD, SDIO2_D0, SDIO2_D1, SDIO2_D2, SDIO2_D3, SDIO2_RST);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  lastWifiTry = millis();
  mqtt.setServer(BROKER_HOST, BROKER_PORT);
  mqtt.setCallback(callback);
  mqtt.setBufferSize(2048);
  mqtt.setKeepAlive(15);
  mqtt.setSocketTimeout(1);            // wait at most 1 s for the broker's answer
  net.setConnectionTimeout(1000);      // and 1 s for the TCP connection
  configTime(0, 0, "pool.ntp.org", "time.google.com");   // ts in epoch ms when reachable
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWifiTry > 8000) {
      lastWifiTry = millis();
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASS);
    }
  } else if (!mqtt.connected()) {
    if (millis() - lastMqttTry > link->reconnectIntervalMs()) {   // 2 s, 5 s in OPC_FALLBACK
      lastMqttTry = millis();
      String cid = devId + "-" + String((uint32_t)ESP.getEfuseMac(), HEX);
      String will = topic("status/" + devId);
      const char* u = MQTT_USER[0] ? MQTT_USER : nullptr;
      const char* pw = MQTT_PASS[0] ? MQTT_PASS : nullptr;
      if (mqtt.connect(cid.c_str(), u, pw, will.c_str(), 1, true, "offline")) {
        mqttSince = millis();
        mqtt.publish(will.c_str(), "online", true);
        subscribe("cmd/all/#");
        subscribe("cmd/" + devId + "/#");
        subscribe("cmd/" + devGroup + "/#");
        mqtt.subscribe(link->statusTopic().c_str(), 0);   // echo probe
        if (onSubscribe) onSubscribe();
        lastHb = millis() - 10000;                   // heartbeat once CONNECTED
      }
    }
  } else {
    mqtt.loop();
  }
  if (link) link->tick(millis(), wallMs());          // buffer, replay, status, probe
  if (millis() - lastHb > 10000 && link && link->state() == rel::CONNECTED) {
    lastHb = millis();
    heartbeat();
  }
}

// ----------------------------------------------------------------------------
//  Header with Wi-Fi / MQTT indicators
// ----------------------------------------------------------------------------
int lastLink = -1;
// Wi-Fi, outage state and buffer fill: redraw the indicator when one changes
inline int linkState() {
  int s = (WiFi.status() == WL_CONNECTED ? 1 : 0);
  if (!link) return s;
  return s + 2 * (int)link->state() + 8 * (int)link->fill() + 8000 * (int)link->buffer.dropped;
}

// Header indicator: Wi-Fi dot, then the outage state (spec v5 section 8)
//   MQTT green = CONNECTED, TAMPON n amber = BUFFERING, OPC UA n blue = OPC_FALLBACK,
//   REJEU n green = RECOVERING, "-n" = messages dropped by a full buffer
void drawLink() {
  int s = linkState();
  int x = ui::W - 340;
  M5.Display.fillRect(x, 0, 340, ui::HEADER_H, ui::INK);
  M5.Display.fillCircle(x + 30, 36, 10, (s & 1) ? ui::GREEN : ui::RED);
  ui::text("WiFi", x + 48, 36, &fonts::FreeSans12pt7b, ui::WHITE, ui::INK, middle_left);
  uint16_t c = ui::RED;
  String label = "MQTT";
  if (link) {
    rel::State st = link->state();
    size_t n = link->fill();
    if (st == rel::CONNECTED) c = ui::GREEN;
    else if (st == rel::RECOVERING) { c = ui::GREEN; label = "REJEU " + String((unsigned)n); }
    else if (st == rel::OPC_FALLBACK) { c = ui::BLUE; label = "OPC UA " + String((unsigned)n); }
    else { c = mqtt.connected() ? ui::AMBER : ui::RED; label = "TAMPON " + String((unsigned)n); }
    if (link->buffer.dropped) label += " -" + String((unsigned)link->buffer.dropped);
  }
  M5.Display.fillCircle(x + 130, 36, 10, c);
  ui::text(label, x + 148, 36, &fonts::FreeSans12pt7b, ui::WHITE, ui::INK, middle_left);
  lastLink = s;
}

void drawHeader(const String& title, const String& sub) {
  M5.Display.fillRect(0, 0, ui::W, ui::HEADER_H, ui::INK);
  ui::text(title, 24, 36, &fonts::FreeSansBold18pt7b, ui::WHITE, ui::INK, middle_left);
  M5.Display.setFont(&fonts::FreeSansBold18pt7b);
  int tw = M5.Display.textWidth(title);
  ui::text(sub, 24 + tw + 28, 38, &fonts::FreeSans12pt7b, ui::c565(170, 190, 205), ui::INK, middle_left);
  drawLink();
}

// ----------------------------------------------------------------------------
//  Supervisor message overlay (tap to close, auto-close after duration)
// ----------------------------------------------------------------------------
void drawOverlay() {
  uint16_t c = ov.level == "alarm" ? ui::RED : ov.level == "warn" ? ui::AMBER : ui::BLUE;
  int w = 900, h = 360, x = (ui::W - w) / 2, y = (ui::H - h) / 2;
  M5.Display.fillRoundRect(x - 6, y - 6, w + 12, h + 12, 16, ui::INK);
  M5.Display.fillRoundRect(x, y, w, h, 12, ui::PANEL);
  M5.Display.fillRoundRect(x, y, w, 70, 12, c);
  M5.Display.fillRect(x, y + 50, w, 20, c);
  ui::text("Message de " + ov.from, x + 24, y + 35, &fonts::FreeSansBold18pt7b, ui::WHITE, c, middle_left);
  // simple word wrap
  M5.Display.setFont(&fonts::FreeSansBold18pt7b);
  M5.Display.setTextColor(ui::INK, ui::PANEL);
  M5.Display.setTextDatum(top_left);
  int cx = x + 30, cy = y + 100, maxW = w - 60;
  String line, word, src = ov.text + " ";
  for (unsigned i = 0; i < src.length() && cy < y + h - 80; i++) {
    char ch = src[i];
    if (ch != ' ' && ch != '\n') { word += ch; continue; }
    String test = line.length() ? line + " " + word : word;
    if (M5.Display.textWidth(test) > maxW && line.length()) {
      M5.Display.drawString(line, cx, cy); cy += 46; line = word;
    } else line = test;
    word = "";
    if (ch == '\n') { M5.Display.drawString(line, cx, cy); cy += 46; line = ""; }
  }
  if (line.length() && cy < y + h - 80) M5.Display.drawString(line, cx, cy);
  ui::text("Toucher pour fermer", x + w / 2, y + h - 30, &fonts::FreeSans12pt7b, ui::MUTED, ui::PANEL, middle_center);
}

// returns true if the touch was consumed by the overlay
inline bool overlayTouch() {
  if (!ov.visible) return false;
  ov.visible = false;
  requestRedraw = true;
  return true;
}

void service() {
  if (ov.visible && ov.dirty) { drawOverlay(); ov.dirty = false; }
  if (ov.visible && millis() > ov.until) { ov.visible = false; requestRedraw = true; }
  static bool idOn = false;
  bool idNow = millis() < identifyUntil;
  if (idNow && canDraw()) {
    uint16_t c = ((millis() / 300) % 2) ? ui::BLUE : ui::AMBER;
    for (int i = 0; i < 8; i++) M5.Display.drawRect(i, ui::HEADER_H + i, ui::W - 2 * i, ui::H - ui::HEADER_H - 2 * i, c);
    idOn = true;
  } else if (idOn && !idNow) { idOn = false; requestRedraw = true; }
  if (linkState() != lastLink && canDraw()) drawLink();
}

// Common M5 init (landscape 1280x720)
void initDisplay() {
  auto cfg = M5.config();
  M5.begin(cfg);
  M5.Display.setRotation(3);          // landscape; use 1 if the image is upside down
  ui::W = M5.Display.width();
  ui::H = M5.Display.height();
  M5.Touch.setHoldThresh(1500);       // "maintenir" buttons = 1.5 s press
  M5.Speaker.setVolume(120);
  M5.Display.fillScreen(ui::BG);
}
}  // namespace cp
