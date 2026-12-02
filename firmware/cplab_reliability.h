// ============================================================================
//  CPLab Tracking - outage handling (spec v5, sections 3 to 8)
//
//  C++ port of simulator/reliability.py, without the OPC UA fallback: after
//  T_FALLBACK the Tab5 keeps buffering and replays over MQTT on return.
//  No Arduino code here, so the logic is tested on a computer
//  (firmware/tests/test_reliability.cpp). cplab_common.h connects it to MQTT.
//
//  This file is IDENTICAL in every sketch folder, like cplab_common.h.
//
//  States: CONNECTED   broker reachable, buffer empty -> publish directly
//          BUFFERING   broker unreachable (or not stable yet) -> buffer
//          RECOVERING  broker reachable for T_STABLE -> replay at 20 msg/s
//  Rules (same as reliability.py):
//   * Echo probe: the status topic is published every second and subscribed to.
//     No echo for T_PROBE -> link lost, outage start = last echo.
//   * In-flight: messages sent since the last echo are kept; lost link -> put
//     back at the front of the buffer (with their seq).
//   * seq given at first transmission; none on heartbeat, status, online.
//   * Buffer: retained topics keep only their latest value (among messages
//     without seq); overflow drops the oldest message WITHOUT seq first.
// ============================================================================
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <deque>
#include <string>

namespace rel {

enum State { CONNECTED, BUFFERING, RECOVERING };
inline const char* stateName(State s) {
  return s == CONNECTED ? "CONNECTED" : s == BUFFERING ? "BUFFERING" : "RECOVERING";
}
inline const char* pathName(State s) {
  return s == CONNECTED ? "MQTT" : s == BUFFERING ? "BUFFER" : "REPLAY";
}

struct Config {
  uint32_t tStableMs = 5000;      // broker reachable this long before replay
  uint32_t tProbeMs = 3000;       // no echo this long -> link lost
  uint32_t statusPeriodMs = 1000;
  uint32_t replayStepMs = 50;     // 20 messages per second
  size_t bufferMax = 500;
};

struct Msg {
  std::string topic;    // full topic
  std::string payload;  // JSON object as published by the sketch (no seq)
  bool retain = false;
  uint64_t tsMs = 0;    // original time
  int32_t seq = -1;     // -1 = not transmitted yet
};

// What the link needs from the MQTT side (implemented in cplab_common.h)
struct Port {
  virtual bool connected() = 0;
  virtual uint32_t connectedSinceMs() = 0;   // millis() of the last successful connect
  virtual bool publish(const std::string& topic, const std::string& payload, bool retain) = 0;
  virtual void forceReconnect() = 0;          // close the (dead) socket
  virtual ~Port() {}
};

class Buffer {
 public:
  explicit Buffer(size_t cap) : cap_(cap) {}
  size_t size() const { return q_.size(); }
  bool empty() const { return q_.empty(); }
  uint32_t dropped = 0;
  std::deque<Msg>& items() { return q_; }

  void push(const Msg& m) {
    if (m.retain && m.seq < 0) {                       // keep only the latest value
      for (auto it = q_.begin(); it != q_.end();) {
        if (it->topic == m.topic && it->seq < 0) it = q_.erase(it);
        else ++it;
      }
    }
    q_.push_back(m);
    trim();
  }
  void pushFront(const std::deque<Msg>& older) {     // oldest first
    for (auto it = older.rbegin(); it != older.rend(); ++it) q_.push_front(*it);
    trim();
  }
  Msg popFront() { Msg m = q_.front(); q_.pop_front(); return m; }

 private:
  void trim() {
    while (q_.size() > cap_) {
      bool done = false;
      for (auto it = q_.begin(); it != q_.end(); ++it) {
        if (it->seq < 0) { q_.erase(it); done = true; break; }
      }
      if (!done) q_.pop_front();                       // everything numbered
      dropped++;
    }
  }
  size_t cap_;
  std::deque<Msg> q_;
};

class Link {
 public:
  Link(Port& port, const std::string& devId, const std::string& root, const std::string& boot,
       Config cfg = Config())
      : port_(port), cfg_(cfg), buffer(cfg.bufferMax), devId_(devId), boot_(boot) {
    statusTopic_ = root + "/rel/" + devId + "/status";
  }

  // --- API ---------------------------------------------------------------
  // Data message from the sketch. now = millis(), wallMs = epoch ms (or millis).
  void publish(const std::string& topic, const std::string& payload, bool retain,
               uint32_t now, uint64_t wallMs) {
    Msg m;
    m.topic = topic; m.payload = payload; m.retain = retain; m.tsMs = wallMs;
    if (state_ == CONNECTED && buffer.empty()) {
      assign(m);
      if (port_.publish(m.topic, encode(m, false), m.retain)) { inflight_.push_back(m); return; }
      lose(now, now);
    }
    buffer.push(m);
  }

  // Our own status message came back (called from the MQTT callback).
  void onEcho(const std::string& boot, int32_t probe, int32_t seq, uint32_t now) {
    if (boot != boot_) return;                     // retained status of an older run
    if (awaiting_ && probe >= awaitProbe_) {
      awaiting_ = false;
      lastEcho_ = now; haveEcho_ = true;
      while (!inflight_.empty() && inflight_.front().seq <= seq) inflight_.pop_front();
    }
  }

  // Call often (every loop). Returns true when a status message was published.
  bool tick(uint32_t now, uint64_t wallMs) {
    uint32_t gap = started_ ? now - lastTick_ : 0;
    started_ = true;
    lastTick_ = now;
    if (gap > loopMaxWindow_) loopMaxWindow_ = gap;

    bool connected = port_.connected();
    if (connected && awaiting_ && now - awaitAt_ > cfg_.tProbeMs) {
      uint32_t t0 = haveEcho_ ? lastEcho_ : awaitAt_;
      awaiting_ = false;
      port_.forceReconnect();
      connected = false;
      if (state_ == CONNECTED || state_ == RECOVERING) lose(now, t0);
      else t0_ = now;                               // dropped again while waiting T_STABLE
      wasConnected_ = false;
    }

    if (state_ == CONNECTED) {
      if (!connected) lose(now, now);
    } else if (state_ == BUFFERING) {
      if (connected) {
        if (now - port_.connectedSinceMs() >= cfg_.tStableMs) enterRecovering(now);
      } else if (wasConnected_) {
        t0_ = now;                                  // came back, then dropped again
      }
    }
    if (state_ == RECOVERING) {
      if (!connected) { setState(now, BUFFERING); t0_ = now; }
      else replay(now);
    }
    wasConnected_ = connected;

    if ((int32_t)(now - nextStatus_) >= 0) {
      nextStatus_ = now + cfg_.statusPeriodMs;
      sendStatus(now, wallMs);
      loopMaxMs = loopMaxWindow_;
      loopMaxWindow_ = 0;
      return true;
    }
    return false;
  }

  State state() const { return state_; }
  const std::string& statusTopic() const { return statusTopic_; }
  int32_t seq() const { return seq_; }
  uint32_t replayed() const { return replayed_; }
  size_t inflight() const { return inflight_.size(); }
  uint32_t loopMaxMs = 0;

 private:
  Port& port_;
  Config cfg_;

 public:
  Buffer buffer;

  std::string statusJson(uint32_t now, uint64_t wallMs) const {
    char b[420];
    double outage = state_ == CONNECTED ? 0.0 : (now - t0_) / 1000.0;
    snprintf(b, sizeof b,
             "{\"id\":\"%s\",\"boot\":\"%s\",\"state\":\"%s\",\"path\":\"%s\",\"buffer\":%u,"
             "\"capacity\":%u,\"dropped\":%u,\"seq\":%ld,\"sent\":%ld,\"replayed\":%u,"
             "\"outage_s\":%.1f,\"loop_max_ms\":%u,\"probe\":%ld,\"ts\":%llu}",
             devId_.c_str(), boot_.c_str(), stateName(state_), pathName(state_),
             (unsigned)buffer.size(), (unsigned)cfg_.bufferMax, (unsigned)buffer.dropped,
             (long)seq_, (long)seq_, (unsigned)replayed_, outage, (unsigned)loopMaxMs,
             (long)probe_, (unsigned long long)wallMs);
    return b;
  }

  // Add "seq" (and "ts", "replayed" for replays) to a JSON object payload.
  static std::string encode(const Msg& m, bool replayed) {
    std::string extra = "\"seq\":" + std::to_string(m.seq);
    if (replayed) extra += ",\"ts\":" + std::to_string(m.tsMs) + ",\"replayed\":true";
    std::string p = m.payload;
    size_t end = p.find_last_of('}');
    if (end == std::string::npos) return p;        // not a JSON object: unchanged
    size_t k = end;
    while (k > 0 && (p[k - 1] == ' ' || p[k - 1] == '\n')) k--;
    bool emptyObj = k > 0 && p[k - 1] == '{';
    p.insert(end, emptyObj ? extra : "," + extra);
    return p;
  }

 private:
  void assign(Msg& m) { if (m.seq < 0) m.seq = ++seq_; }

  void setState(uint32_t now, State s) {
    if (s != state_) { state_ = s; nextStatus_ = now; }   // publish the change at once
  }

  void lose(uint32_t now, uint32_t t0) {
    setState(now, BUFFERING);
    t0_ = (int32_t)(t0 - now) < 0 ? t0 : now;
    awaiting_ = false;
    if (!inflight_.empty()) { buffer.pushFront(inflight_); inflight_.clear(); }
  }

  void enterRecovering(uint32_t now) {
    setState(now, RECOVERING);
    nextReplay_ = now;
  }

  void replay(uint32_t now) {
    if ((int32_t)(now - cfg_.replayStepMs - nextReplay_) > 0) nextReplay_ = now;
    while (!buffer.empty() && (int32_t)(now - nextReplay_) >= 0) {
      Msg m = buffer.popFront();
      assign(m);
      if (!port_.publish(m.topic, encode(m, true), m.retain)) {
        std::deque<Msg> back{m};
        buffer.pushFront(back);
        lose(now, now);
        return;
      }
      inflight_.push_back(m);
      replayed_++;
      nextReplay_ += cfg_.replayStepMs;
    }
    if (buffer.empty()) setState(now, CONNECTED);
  }

  void sendStatus(uint32_t now, uint64_t wallMs) {
    if (!port_.connected()) return;
    probe_++;
    if (!awaiting_) { awaiting_ = true; awaitProbe_ = probe_; awaitAt_ = now; }
    port_.publish(statusTopic_, statusJson(now, wallMs), true);
  }

  std::string devId_, boot_, statusTopic_;
  State state_ = BUFFERING;          // until the broker has been reachable T_STABLE
  uint32_t t0_ = 0, lastTick_ = 0, loopMaxWindow_ = 0;
  uint32_t nextStatus_ = 0, nextReplay_ = 0;
  bool wasConnected_ = false, started_ = false;
  int32_t seq_ = 0, probe_ = 0, awaitProbe_ = 0;
  bool awaiting_ = false, haveEcho_ = false;
  uint32_t awaitAt_ = 0, lastEcho_ = 0, replayed_ = 0;
  std::deque<Msg> inflight_;
};

}  // namespace rel
