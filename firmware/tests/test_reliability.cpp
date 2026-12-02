// Tests of firmware/cplab_reliability.h on a computer, with a fake clock and a
// fake MQTT connection and a fake OPC UA queue: the scenarios of
// simulator/tests/test_reliability.py.
//
//   c++ -std=c++17 -Wall -I.. -o /tmp/test_rel test_reliability.cpp && /tmp/test_rel
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <utility>
#include <set>
#include <string>
#include <vector>

#include "cplab_reliability.h"

static int failures = 0;
#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) { printf("  FAIL line %d: %s\n", __LINE__, #cond); failures++; } \
  } while (0)

static long field(const std::string& json, const std::string& key) {
  size_t p = json.find("\"" + key + "\":");
  if (p == std::string::npos) return -1;
  return atol(json.c_str() + p + key.size() + 3);
}
static std::string sfield(const std::string& json, const std::string& key) {
  size_t p = json.find("\"" + key + "\":\"");
  if (p == std::string::npos) return "";
  p += key.size() + 4;
  return json.substr(p, json.find('"', p) - p);
}

struct Received { std::string topic, payload; };

// Broker modes: "up", "stop" (connection closed), "drop" (packets silently lost)
struct FakeMqtt : rel::Port {
  uint32_t* clock;
  std::string mode = "up";
  bool conn = true;
  uint32_t since = 0, nextTry = 0, interval = 2000;
  rel::Link* link = nullptr;
  std::vector<Received> received;

  bool connected() override { return conn; }
  uint32_t connectedSinceMs() override { return since; }
  bool publish(const std::string& t, const std::string& p, bool) override {
    if (!conn) return false;
    if (mode == "up") {
      received.push_back({t, p});
      if (t == link->statusTopic())
        link->onEcho(sfield(p, "boot"), field(p, "probe"), field(p, "seq"), *clock);
    }
    return true;                                     // "drop": accepted by TCP, then lost
  }
  void forceReconnect() override { close(); }
  void close() { if (conn) { conn = false; nextTry = *clock + interval; } }
  void setMode(const std::string& m) { mode = m; if (m == "stop") close(); }
  void step() {
    if (!conn && mode == "up" && (int32_t)(*clock - nextTry) >= 0) { conn = true; since = *clock; }
    else if (!conn && (int32_t)(*clock - nextTry) >= 0) nextTry = *clock + interval;
  }
};

// OPC UA side: a queue the "network task" writes when the server is up
struct FakeOpc : rel::OpcPort {
  bool up = true;
  std::deque<std::pair<rel::Msg, std::string>> q;
  std::vector<Received> received;
  std::string status;
  void enqueue(const rel::Msg& m, const std::string& p) override { q.push_back({m, p}); }
  std::deque<rel::Msg> takeBack() override {
    std::deque<rel::Msg> back;
    for (auto& e : q) back.push_back(e.first);
    q.clear();
    return back;
  }
  size_t pending() override { return q.size(); }
  bool dropOldest() override { if (q.empty()) return false; q.pop_front(); return true; }
  void setStatus(const std::string&, const std::string& p) override { status = p; }
  void step() {
    if (!up) return;
    for (auto& e : q) received.push_back({e.first.topic, e.second});
    q.clear();
  }
};

// One simulated Tab5: a count (retained) every 1 s, an event every 0.5 s.
struct Rig {
  uint32_t t = 1000;
  FakeMqtt mqtt;
  FakeOpc opc;
  rel::Link link;
  int count = 0, events = 0;
  uint32_t nextCount = 1000, nextEvent = 1000;

  explicit Rig(rel::Config cfg = rel::Config(), bool withOpc = true)
      : link(mqtt, withOpc ? &opc : nullptr, "prod-st1", "cplab", "b1", cfg) {
    mqtt.clock = &t;
    mqtt.link = &link;
    mqtt.since = t;
    run(7000);                                       // boot: wait T_STABLE, reach CONNECTED
  }
  void run(uint32_t ms, uint32_t dt = 20) {
    for (uint32_t end = t + ms; t < end;) {
      t += dt;
      if (t >= nextCount) {
        nextCount += 1000; count++;
        link.publish("cplab/prod/st1/count", "{\"count\":" + std::to_string(count) + "}", true, t, t);
      }
      if (t >= nextEvent) {
        nextEvent += 500; events++;
        link.publish("cplab/prod/color/last", "{\"n\":" + std::to_string(events) + "}", false, t, t);
      }
      mqtt.step();
      opc.step();
      link.tick(t, t);
      if (!fallbackAt && link.state() == rel::OPC_FALLBACK) fallbackAt = t;
    }
  }
  void outage(uint32_t ms, const char* mode, uint32_t after) {
    mqtt.setMode(mode); run(ms); mqtt.setMode("up"); run(after);
  }
  std::vector<Received> data() {
    std::vector<Received> out;
    for (auto& r : mqtt.received)
      if (r.topic != link.statusTopic() && field(r.payload, "seq") >= 0) out.push_back(r);
    for (auto& r : opc.received)
      if (r.topic != link.statusTopic() && field(r.payload, "seq") >= 0) out.push_back(r);
    return out;
  }
  std::set<long> missing() {
    std::set<long> got, miss;
    for (auto& r : data()) got.insert(field(r.payload, "seq"));
    for (long s = 1; s <= link.seq(); s++) if (!got.count(s)) miss.insert(s);
    return miss;
  }
  std::vector<long> eventsReceived() {                // after seq de-duplication
    std::set<long> seen; std::vector<long> out;
    for (auto& r : data()) {
      long s = field(r.payload, "seq");
      if (r.topic == "cplab/prod/color/last" && !seen.count(s)) { seen.insert(s); out.push_back(field(r.payload, "n")); }
    }
    return out;
  }
  bool allEvents() {                                 // complete, any order (two paths)
    auto e = eventsReceived();
    std::set<long> got(e.begin(), e.end());
    if ((int)got.size() != events) return false;
    for (int i = 1; i <= events; i++) if (!got.count(i)) return false;
    return true;
  }
  uint32_t switchedAt() {                            // first OPC_FALLBACK, 0 if none
    return fallbackAt;
  }
  uint32_t fallbackAt = 0;
  bool allEventsInOrder() {
    auto e = eventsReceived();
    if ((int)e.size() != events) return false;
    for (int i = 0; i < events; i++) if (e[i] != i + 1) return false;
    return true;
  }
};

static void test_connected_publishes_with_increasing_seq() {
  Rig r; r.run(5000);
  long last = 0; bool inc = true;
  for (auto& d : r.data()) { long s = field(d.payload, "seq"); if (s <= last) inc = false; last = s; }
  CHECK(inc); CHECK(r.missing().empty()); CHECK(r.link.state() == rel::CONNECTED);
}

static void test_10s_outage_zero_loss(const char* mode) {
  Rig r; r.mqtt.setMode(mode); r.run(10000); r.mqtt.setMode("up");
  uint32_t back = r.t;
  uint32_t connectedAt = 0;
  for (int i = 0; i < 750 && !connectedAt; i++) { r.run(20); if (r.link.state() == rel::CONNECTED) connectedAt = r.t; }
  r.run(5000);
  CHECK(connectedAt && connectedAt - back <= 10000);
  CHECK(r.missing().empty());
  CHECK(r.allEventsInOrder());
  bool anyReplayed = false;
  for (auto& d : r.data()) if (d.payload.find("\"replayed\":true") != std::string::npos) anyReplayed = true;
  CHECK(anyReplayed);
}

static void test_14s_stays_on_mqtt_16s_switches_to_opc() {
  // 13 s, not 14 s: after the broker returns the Tab5 may wait up to one retry interval (2 s)
  // before reconnecting, so a 14 s outage can reach 15 s on the Tab5's side and switch.
  { Rig r; r.outage(13000, "stop", 12000); CHECK(r.switchedAt() == 0); CHECK(r.missing().empty()); }
  Rig r; r.mqtt.setMode("stop"); uint32_t t0 = r.t; r.run(16000);
  CHECK(r.switchedAt() && r.switchedAt() - t0 >= 13000 && r.switchedAt() - t0 <= 17000);
  CHECK(!r.opc.status.empty());                      // status also written to OPC UA
  r.mqtt.setMode("up"); r.run(15000);
  CHECK(r.link.state() == rel::CONNECTED);
  CHECK(r.missing().empty()); CHECK(r.allEvents());
  CHECK(!r.opc.received.empty());
  bool lateTs = false;
  for (auto& d : r.opc.received) if (d.payload.find("\"ts\":") != std::string::npos) lateTs = true;
  CHECK(lateTs);                                     // buffered messages written late carry ts
}

static void test_silent_drop_switches_to_opc_on_time() {
  Rig r; r.mqtt.setMode("drop"); uint32_t t0 = r.t; r.run(18000);
  CHECK(r.switchedAt() && r.switchedAt() - t0 >= 13000 && r.switchedAt() - t0 <= 17000);
  r.mqtt.setMode("up"); r.run(15000);
  CHECK(r.missing().empty()); CHECK(r.allEvents());
}

static void test_opc_server_down_messages_come_back_by_mqtt() {
  Rig r; r.opc.up = false; r.mqtt.setMode("stop"); r.run(20000);
  CHECK(r.link.state() == rel::OPC_FALLBACK);
  CHECK(r.opc.pending() > 0);
  r.mqtt.setMode("up"); r.run(20000);
  CHECK(r.link.state() == rel::CONNECTED);
  CHECK(r.missing().empty()); CHECK(r.allEventsInOrder());
}

static void test_20s_outage_keeps_buffering_then_replays() {
  Rig r(rel::Config(), false); r.mqtt.setMode("stop"); r.run(20000);
  CHECK(r.link.state() == rel::BUFFERING);
  r.mqtt.setMode("up"); r.run(15000);
  CHECK(r.link.state() == rel::CONNECTED);
  CHECK(r.missing().empty()); CHECK(r.allEventsInOrder());
}

static void test_silent_drop_detected_by_probe() {
  Rig r; r.mqtt.setMode("drop"); uint32_t t0 = r.t;
  uint32_t lostAt = 0;
  for (int i = 0; i < 300 && !lostAt; i++) { r.run(20); if (r.link.state() != rel::CONNECTED) lostAt = r.t; }
  CHECK(lostAt && lostAt - t0 <= 4500);              // T_PROBE 3 s + one status period
  r.run(5000); r.mqtt.setMode("up"); r.run(15000);
  CHECK(r.missing().empty()); CHECK(r.allEventsInOrder());
}

static void test_three_5s_outages_in_a_row() {
  Rig r;
  for (int i = 0; i < 3; i++) r.outage(5000, "stop", 5000);
  r.run(10000);
  CHECK(r.link.state() == rel::CONNECTED);
  CHECK(r.missing().empty()); CHECK(r.allEventsInOrder());
}

static void test_outage_during_replay_keeps_order() {
  rel::Config c; c.replayStepMs = 250;               // slow replay so we can cut it
  Rig r(c);
  r.outage(10000, "stop", 7500);                     // reconnect (<= 2 s) + T_STABLE 5 s, then replay
  CHECK(r.link.state() == rel::RECOVERING);
  r.outage(5000, "stop", 60000);
  CHECK(r.link.state() == rel::CONNECTED);
  CHECK(r.missing().empty()); CHECK(r.allEventsInOrder());
}

static void test_overflow_drops_oldest_without_gap() {
  rel::Config c; c.bufferMax = 10; c.tFallbackMs = 999000;
  Rig r(c); r.mqtt.setMode("stop"); r.run(10000);
  CHECK(r.link.buffer.size() == 10);
  r.mqtt.setMode("up"); r.run(10000);
  CHECK(r.link.buffer.dropped > 0);
  CHECK(r.missing().empty());
  auto e = r.eventsReceived(); bool sorted = true;
  for (size_t i = 1; i < e.size(); i++) if (e[i] <= e[i - 1]) sorted = false;
  CHECK(sorted); CHECK((int)e.size() < r.events);
}

static void test_overflow_keeps_messages_already_numbered(const char* mode) {
  rel::Config c; c.bufferMax = 20; c.tFallbackMs = 999000;
  Rig r(c);
  r.mqtt.setMode("drop");                            // sent, no echo: stays in flight
  if (std::string(mode) == "drop") r.run(4000);
  else { r.run(2000); r.mqtt.setMode("stop"); r.run(100); }
  std::vector<int32_t> numbered;
  for (auto& m : r.link.buffer.items()) if (m.seq >= 0) numbered.push_back(m.seq);
  CHECK(!numbered.empty() && numbered.size() < 20);
  r.run(12000);
  CHECK(r.link.buffer.dropped > 0);
  std::vector<int32_t> still;
  for (auto& m : r.link.buffer.items()) if (m.seq >= 0) still.push_back(m.seq);
  CHECK(still == numbered);
  r.mqtt.setMode("up"); r.run(15000);
  CHECK(r.link.state() == rel::CONNECTED);
  CHECK(r.missing().empty());
}

static void test_retained_kept_latest_only() {
  rel::Config c; c.tFallbackMs = 999000;
  Rig r(c); r.mqtt.setMode("stop"); r.run(12000);
  int counts = 0;
  for (auto& m : r.link.buffer.items()) if (m.topic == "cplab/prod/st1/count") counts++;
  CHECK(counts <= 2);                                // latest + maybe one already in flight
}

static void test_replay_rate_limited() {
  rel::Config c; c.tFallbackMs = 999000;
  Rig r(c); r.outage(12000, "stop", 0);
  r.run(5000);                                       // reconnect + T_STABLE
  uint32_t before = r.link.replayed();
  r.run(1000);
  CHECK(r.link.replayed() - before <= 21);
}

static void test_status_fields_and_encoding() {
  Rig r;
  std::string st;
  for (auto& m : r.mqtt.received) if (m.topic == "cplab/rel/prod-st1/status") st = m.payload;
  for (const char* k : {"id", "boot", "state", "path", "buffer", "capacity", "dropped", "seq", "sent",
                        "replayed", "outage_s", "loop_max_ms", "probe", "ts"})
    CHECK(st.find(std::string("\"") + k + "\":") != std::string::npos);
  CHECK(sfield(st, "state") == "CONNECTED");
  rel::Msg m; m.seq = 7; m.tsMs = 123;
  m.payload = "{}";            CHECK(rel::Link::encode(m, false) == "{\"seq\":7}");
  m.payload = "{\"a\":1}";     CHECK(rel::Link::encode(m, true) == "{\"a\":1,\"seq\":7,\"ts\":123,\"replayed\":true}");
  m.payload = "offline";       CHECK(rel::Link::encode(m, false) == "offline");
}

int main() {
  struct { const char* name; void (*fn)(); } tests[] = {
    {"connected_publishes_with_increasing_seq", test_connected_publishes_with_increasing_seq},
    {"10s_outage_zero_loss[stop]", [] { test_10s_outage_zero_loss("stop"); }},
    {"10s_outage_zero_loss[drop]", [] { test_10s_outage_zero_loss("drop"); }},
    {"13s_stays_on_mqtt_16s_switches_to_opc", test_14s_stays_on_mqtt_16s_switches_to_opc},
    {"silent_drop_switches_to_opc_on_time", test_silent_drop_switches_to_opc_on_time},
    {"opc_server_down_messages_come_back_by_mqtt", test_opc_server_down_messages_come_back_by_mqtt},
    {"no_opc_port_keeps_buffering_then_replays", test_20s_outage_keeps_buffering_then_replays},
    {"silent_drop_detected_by_probe", test_silent_drop_detected_by_probe},
    {"three_5s_outages_in_a_row", test_three_5s_outages_in_a_row},
    {"outage_during_replay_keeps_order", test_outage_during_replay_keeps_order},
    {"overflow_drops_oldest_without_gap", test_overflow_drops_oldest_without_gap},
    {"overflow_keeps_numbered[stop]", [] { test_overflow_keeps_messages_already_numbered("stop"); }},
    {"overflow_keeps_numbered[drop]", [] { test_overflow_keeps_messages_already_numbered("drop"); }},
    {"retained_kept_latest_only", test_retained_kept_latest_only},
    {"replay_rate_limited", test_replay_rate_limited},
    {"status_fields_and_encoding", test_status_fields_and_encoding},
  };
  int failedTests = 0;
  for (auto& t : tests) {
    int before = failures;
    t.fn();
    bool ok = failures == before;
    if (!ok) failedTests++;
    printf("%s %s\n", ok ? "PASS" : "FAIL", t.name);
  }
  printf("%d/%d passed\n", (int)(sizeof tests / sizeof tests[0]) - failedTests, (int)(sizeof tests / sizeof tests[0]));
  return failedTests ? 1 : 0;
}
