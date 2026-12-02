// ============================================================================
//  CPLab_Maint  -  Tab5 maintenance node (M1..M4)
//
//  Vibration sensor sampled at 1 kHz (esp_timer). Every second:
//    activity = max(transitions/s, % time active)   (digital DO)
//    or RMS of the AC part of the signal            (analog AO, if wired)
//  Normal profile learned over 30 s (5 s rolling windows).
//  DO: pulses/s (interrupt counter) and active time (%); AO RMS if wired.
//  After learning: RUN inside learned bounds, ABNORMAL outside for 3 evaluations.
//  OFF remains available for explicit stop simulation and pre-learning fallback.
//  Publishes   cplab/maint/mN/state  (retained, on change + every 5 s)
//              cplab/maint/mN/ack    (operator acknowledgement)
//  Listens     cplab/maint/mN/stats  (from Node-RED: breakdowns 24 h / 7 days,
//                                     MTBF/MTTR, next preventive / curative action)
//  Remote      cplab/cmd/maint-mN/action {"cmd":"learn"|"thresholds"|"sim_fault"|"sim_stop"|"sim_end"}
// ============================================================================
#include "cplab_common.h"
#include "esp_timer.h"
#include <cmath>

// Declaration anticipee pour les prototypes automatiques Arduino.
struct VibProfile {
  uint32_t version;
  uint32_t features;
  float low[3], high[3];
};
bool validProfile(const VibProfile& p);

// Declared before the first function (Arduino auto-prototypes are inserted there)
enum State { S_RUN, S_OFF, S_ABN };

const String KEY = "m" + String(MACHINE_NUM);
const String DEV = "maint-" + KEY;

// ---------------------------------------------------------------- sampling -
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
volatile uint32_t sEdges = 0, sActive = 0, sTotal = 0;
volatile double sSum = 0, sSum2 = 0;
volatile int lastLevel = 0;

void sampleCb(void*) {          // esp_timer task context
  int lv = digitalRead(VIB_PIN);
  int active = VIB_ACTIVE_LOW ? !lv : lv;
  int a = (VIB_AO_PIN >= 0) ? analogRead(VIB_AO_PIN) : 0;
  portENTER_CRITICAL(&mux);
  if (lv != lastLevel) { sEdges++; lastLevel = lv; }
  sActive += active;
  sTotal++;
  sSum += a; sSum2 += (double)a * a;
  portEXIT_CRITICAL(&mux);
}

// ------------------------------------------------------ impulsions GPIO ----
// Comptage par interruption, conserve pour l'apprentissage et la detection.
// Aucun historique de fronts : l'oscillogramme a ete supprime.
portMUX_TYPE edgeMux = portMUX_INITIALIZER_UNLOCKED;
volatile uint32_t totalPulsesISR = 0;
volatile uint8_t lastInterruptLevel = HIGH;

void IRAM_ATTR onVibChange() {
  uint8_t level = (uint8_t)digitalRead(VIB_PIN);
  portENTER_CRITICAL_ISR(&edgeMux);
  if (level != lastInterruptLevel) {
    lastInterruptLevel = level;
    if (level == (VIB_ACTIVE_LOW ? LOW : HIGH)) ++totalPulsesISR;
  }
  portEXIT_CRITICAL_ISR(&edgeMux);
}

// ---------------------------------------------------------------- state ----
const char* ST_CODE[3] = {"RUN", "OFF", "ABNORMAL"};
const char* ST_FR[3]   = {"NORMAL", "ARRET", "ANOMALIE"};
const uint16_t ST_COL[3] = {ui::GREEN, ui::GREY, ui::RED};

State state = S_OFF, pending = S_OFF;
int pendingCnt = 0;
String reason = "";
uint32_t sinceMs = 0, abnBoot = 0;
float activity = 0, ratio = 0, cv = 0;
float hist[60] = {0}; int histI = 0, histCount = 0;
float thOff = TH_OFF_DEFAULT, thHigh = TH_HIGH_DEFAULT;

int simMode = 0; uint32_t simUntil = 0;           // 1 = fault, 2 = stop
// Adjustable learning parameters (seconds, evaluated once per second).
constexpr int LEARN_SECONDS = 30;
constexpr int PROFILE_WINDOW = 5;
constexpr int PROFILE_CONFIRM = 3;
constexpr float PROFILE_MARGIN = 0.15f;
constexpr uint32_t PROFILE_VERSION = 1;

// 0: pulses/s, 1: active time (%), 2: AC RMS (if AO wired).
struct VibFeatures { float value[3]; };
VibProfile profile = {}, training = {};
VibFeatures featureWindow[PROFILE_WINDOW] = {}, currentFeatures = {};
int featureHead = 0, featureCount = 0, trainingCount = 0;
int learnLeft = 0;
bool profileReady = false, profileSaved = false, skipLearningSample = false;
String learningNote = "";
uint32_t previousMetricPulses = 0, previousMetricMs = 0;
const int featureSize = VIB_AO_PIN >= 0 ? 3 : 2;

// stats from Node-RED
int bDay = -1, bWeek = -1;
float mtbf = -1, mttr = -1;
String prevDate, prevTask, curDate, curTask;

Preferences prefs;
uint32_t lastPub = 0;

void publishState() {
  JsonDocument d;
  d["m"] = MACHINE_NUM; d["id"] = KEY; d["name"] = MACHINE_NAME;
  d["state"] = ST_CODE[state];
  d["reason"] = reason;
  d["activity"] = roundf(activity * 10) / 10.0f;
  d["ratio"] = roundf(ratio * 100) / 100.0f;
  d["cv"] = roundf(cv * 100) / 100.0f;
  d["th_off"] = thOff; d["th_high"] = thHigh;
  d["since_s"] = (millis() - sinceMs) / 1000;
  d["abn_boot"] = abnBoot;
  d["sim"] = simMode != 0;
  d["learned"] = profileReady;
  d["learning"] = learnLeft > 0;
  d["learn_remaining_s"] = learnLeft;
  d["profile_saved"] = profileSaved;
  d["profile_window_s"] = PROFILE_WINDOW;
  if (featureCount == PROFILE_WINDOW) {
    d["pulse_rate"] = currentFeatures.value[0];
    d["active_pct"] = currentFeatures.value[1];
    if (featureSize == 3) d["rms_window"] = currentFeatures.value[2];
  }
  if (profileReady) {
    d["pulse_min"] = profile.low[0]; d["pulse_max"] = profile.high[0];
    d["active_min"] = profile.low[1]; d["active_max"] = profile.high[1];
    if (featureSize == 3) {
      d["rms_min"] = profile.low[2]; d["rms_max"] = profile.high[2];
    }
  }
  cp::publishJson("maint/" + KEY + "/state", d, true);
  lastPub = millis();
}

void setState(State s, const String& why) {
  state = s; reason = why; sinceMs = millis();
  if (s == S_ABN) { abnBoot++; M5.Speaker.tone(2600, 300); }
  publishState();
}

// The flash profile is only replaced after a successful learning session.
uint32_t pulseSnapshot() {
  portENTER_CRITICAL(&edgeMux);
  uint32_t count = totalPulsesISR;
  portEXIT_CRITICAL(&edgeMux);
  return count;
}

bool validProfile(const VibProfile& p) {
  if (p.version != PROFILE_VERSION || p.features != (uint32_t)featureSize) return false;
  for (int i = 0; i < featureSize; ++i) {
    if (!std::isfinite(p.low[i]) || !std::isfinite(p.high[i]) ||
        p.low[i] < 0 || p.high[i] < p.low[i]) return false;
  }
  return p.high[1] <= 100.0f;
}

void resetFeatures() {
  featureHead = featureCount = 0;
  currentFeatures = {};
  pendingCnt = 0;
}

void startLearning() {
  simMode = 0;
  resetFeatures();
  training = {};
  trainingCount = 0;
  learnLeft = LEARN_SECONDS;
  skipLearningSample = true; // ignore partial interval before button press
  learningNote = "";
  publishState();
  cp::requestRedraw = true;
}

void addFeatures(float pulses, float active, float rms) {
  featureWindow[featureHead] = {{pulses, active, rms}};
  featureHead = (featureHead + 1) % PROFILE_WINDOW;
  if (featureCount < PROFILE_WINDOW) ++featureCount;
  currentFeatures = {};
  for (int j = 0; j < featureCount; ++j) {
    for (int i = 0; i < featureSize; ++i) {
      currentFeatures.value[i] += featureWindow[j].value[i] / featureCount;
    }
  }
}

void collectTraining() {
  if (featureCount != PROFILE_WINDOW) return;
  for (int i = 0; i < featureSize; ++i) {
    const float x = currentFeatures.value[i];
    if (trainingCount == 0) training.low[i] = training.high[i] = x;
    else {
      training.low[i] = fminf(training.low[i], x);
      training.high[i] = fmaxf(training.high[i], x);
    }
  }
  ++trainingCount;
}

void finishLearning() {
  // Refuse to learn a silent machine. The previous profile remains intact.
  if (!trainingCount || (training.high[0] <= 0.0f &&
      (featureSize == 2 || training.high[2] <= 0.0f))) {
    learningNote = "Echec : aucune vibration mesuree";
    resetFeatures();
    publishState();
    cp::requestRedraw = true;
    return;
  }
  training.version = PROFILE_VERSION;
  training.features = featureSize;
  const float minMargin[3] = {0.5f, 2.0f, 0.5f};
  for (int i = 0; i < featureSize; ++i) {
    const float margin = fmaxf(minMargin[i], PROFILE_MARGIN * training.high[i]);
    training.low[i] = fmaxf(0.0f, training.low[i] - margin);
    training.high[i] += margin;
  }
  training.high[1] = fminf(100.0f, training.high[1]);
  if (!validProfile(training)) {
    learningNote = "Echec : profil invalide";
  } else {
    profile = training;
    profileReady = true;
    profileSaved = prefs.putBytes("vibProfile", &profile, sizeof(profile)) == sizeof(profile);
    learningNote = profileSaved ? "Profil normal memorise" : "Profil actif, sauvegarde echouee";
  }
  pendingCnt = 0;
  publishState();
  cp::requestRedraw = true;
}

void confirmCandidate(State cand, const String& why) {
  if (cand == state) {
    pendingCnt = 0;
    if (reason != why) { reason = why; publishState(); }
    return;
  }
  if (cand != pending) { pending = cand; pendingCnt = 0; }
  ++pendingCnt;
  int need = cand == S_OFF ? OFF_CONFIRM_S : cand == S_ABN ?
      (profileReady ? PROFILE_CONFIRM : ABN_CONFIRM_S) : 2;
  if (pendingCnt >= need) { pendingCnt = 0; setState(cand, why); }
}

void evaluate() {
  uint32_t e, a, n; double sum, sum2;
  portENTER_CRITICAL(&mux);
  e = sEdges; a = sActive; n = sTotal; sum = sSum; sum2 = sSum2;
  sEdges = sActive = sTotal = 0; sSum = sSum2 = 0;
  portEXIT_CRITICAL(&mux);
  const uint32_t now = millis();
  const uint32_t count = pulseSnapshot();
  const uint32_t dt = now - previousMetricMs;
  const uint32_t delta = count - previousMetricPulses;
  previousMetricMs = now;
  previousMetricPulses = count;
  if (!n || !dt) return;
  // Do not mix long gaps (e.g. communication stalls) into training.
  if (dt > 1500) { resetFeatures(); return; }
  const float rate = delta * 1000.0f / dt;
  ratio = (float)a / n;
  float rms = 0;
  if (VIB_AO_PIN >= 0) {
    double mean = sum / n;
    rms = sqrt(fmax(0.0, sum2 / n - mean * mean)) / 10.0;
    activity = rms;
  } else {
    activity = fmaxf(e * 1000.0f / n, ratio * 100.0f);
  }
  if (simMode && (int32_t)(now - simUntil) >= 0) {
    simMode = 0;
    pendingCnt = 0;
  }
  if (learnLeft && skipLearningSample) { skipLearningSample = false; return; }
  addFeatures(rate, ratio * 100.0f, rms);

  hist[histI] = activity; histI = (histI + 1) % 60;
  if (histCount < 60) ++histCount;
  const int countHist = histCount < 10 ? histCount : 10;
  float m = 0, v = 0;
  for (int i = 1; i <= countHist; ++i) m += hist[(histI - i + 60) % 60];
  m /= countHist;
  for (int i = 1; i <= countHist; ++i) {
    float d = hist[(histI - i + 60) % 60] - m; v += d * d;
  }
  cv = m > 0.01f ? sqrtf(v / countHist) / m : 0;

  // No new alarms during learning; the profile never learns from a simulation.
  if (learnLeft > 0) {
    collectTraining();
    if (--learnLeft == 0) finishLearning();
    return;
  }
  if (simMode == 1) { activity = thHigh * 1.5f; confirmCandidate(S_ABN, "Panne simulee"); return; }
  if (simMode == 2) { activity = 0; confirmCandidate(S_OFF, "Arret simule"); return; }

  if (profileReady) {
    if (featureCount != PROFILE_WINDOW) { pendingCnt = 0; return; }
    const char* tooLow[3] = {"Impulsions insuffisantes", "Activite capteur faible", "RMS trop faible"};
    const char* tooHigh[3] = {"Impulsions excessives", "Activite capteur forte", "RMS trop eleve"};
    for (int i = 0; i < featureSize; ++i) {
      if (currentFeatures.value[i] < profile.low[i]) {
        confirmCandidate(S_ABN, tooLow[i]); return;
      }
      if (currentFeatures.value[i] > profile.high[i]) {
        confirmCandidate(S_ABN, tooHigh[i]); return;
      }
    }
    confirmCandidate(S_RUN, "");
    return;
  }

  // Original threshold behavior until the user teaches a normal profile.
  if (activity < thOff) confirmCandidate(S_OFF, "");
  else if (activity > thHigh) confirmCandidate(S_ABN, "Vibrations excessives");
  else if (countHist == 10 && cv > CV_ABNORMAL && m > thOff)
    confirmCandidate(S_ABN, "Vibrations irregulieres");
  else confirmCandidate(S_RUN, "");
}

// ---------------------------------------------------------------- MQTT -----
void onMsg(const String& t, const String& p) {
  if (t != cp::topic("maint/" + KEY + "/stats")) return;
  JsonDocument d;
  if (deserializeJson(d, p)) return;
  bDay = d["day"] | -1;
  bWeek = d["week"] | -1;
  mtbf = d["mtbf_h"].isNull() ? -1 : d["mtbf_h"].as<float>();
  mttr = d["mttr_min"].isNull() ? -1 : d["mttr_min"].as<float>();
  prevDate = (const char*)(d["next_prev"]["date"] | "");
  prevTask = (const char*)(d["next_prev"]["task"] | "");
  curDate = (const char*)(d["next_cur"]["date"] | "");
  curTask = (const char*)(d["next_cur"]["task"] | "");
}
void onSub() { cp::subscribe("maint/" + KEY + "/stats"); publishState(); }
void onAct(JsonDocument& d) {
  String c = d["cmd"] | "";
  if (c == "learn") { if (!learnLeft) startLearning(); }
  else if (c == "thresholds") {
    thOff = d["off"] | thOff; thHigh = d["high"] | thHigh;
    prefs.putFloat("thOff", thOff); prefs.putFloat("thHigh", thHigh);
  }
  else if (c == "sim_fault" && !learnLeft) { pendingCnt = 0; simMode = 1; simUntil = millis() + (uint32_t)(d["duration"] | 20) * 1000; }
  else if (c == "sim_stop" && !learnLeft)  { pendingCnt = 0; simMode = 2; simUntil = millis() + (uint32_t)(d["duration"] | 20) * 1000; }
  else if (c == "sim_end") { simMode = 0; pendingCnt = 0; }
}

void acknowledge() {
  JsonDocument d;
  d["id"] = KEY; d["by"] = "operateur"; d["state"] = ST_CODE[state];
  cp::publishJson("maint/" + KEY + "/ack", d);
  if (simMode == 1) simMode = 0;
  M5.Speaker.tone(1600, 80);
}

// ---------------------------------------------------------------- UI -------
// Interface 1280 x 720. La barre de connexion CPLab est conservee.
ui::Button bAck   = {20, 612, 295, 88, "Acquitter", ui::BLUE};
ui::Button bLearn = {335, 612, 295, 88, "Apprendre 30 s", ui::BLUE};
ui::Button bFault = {650, 612, 295, 88, "Simuler panne", ui::RED};
ui::Button bStop  = {965, 612, 295, 88, "Simuler arret", ui::GREY};
String sigS, sigG, sigR;

String dur(uint32_t s) {
  char b[32];
  if (s < 3600) snprintf(b, sizeof b, "%u min %02u s", (unsigned)(s / 60), (unsigned)(s % 60));
  else snprintf(b, sizeof b, "%u h %02u min", (unsigned)(s / 3600), (unsigned)((s % 3600) / 60));
  return b;
}

String shortText(const String& s, unsigned limit) {
  if (s.length() <= limit) return s;
  return s.substring(0, limit - 3) + "...";
}

// Affichage fixe : ne pas redessiner les titres et boutons a chaque mesure.
void drawStatic() {
  M5.Display.fillScreen(ui::BG);
  cp::drawHeader("Machine " + String(MACHINE_NUM) + " - " MACHINE_NAME, "Maintenance / Vibrations");
  ui::panel(20, 92, 600, 204, "Etat de la machine");
  ui::panel(20, 310, 600, 282, "Surveillance des vibrations");
  ui::panel(640, 92, 620, 500, "Indicateurs de maintenance");

  bAck.draw(); bLearn.draw(); bFault.draw(); bStop.draw();
  sigS = sigG = sigR = "";
}

void drawStatus() {
  const uint32_t elapsed = (millis() - sinceMs) / 1000;
  String sig = String(state) + "|" + reason + "|" + elapsed + "|" + simMode + "|" + learnLeft
      + "|" + learningNote + "|" + String(profileReady) + "|" + String(profileSaved)
      + "|" + String(featureCount);
  if (sig == sigS) return;
  sigS = sig;

  const bool preparing = !simMode && profileReady && featureCount < PROFILE_WINDOW;
  uint16_t c = learnLeft || preparing ? ui::BLUE : ST_COL[state];
  String title = learnLeft ? "APPRENTISSAGE" : preparing ? "ANALYSE EN COURS" : ST_FR[state];
  if (!learnLeft && !profileReady && !simMode && state == S_RUN) title = "EN MARCHE";
  String subtitle = "Depuis " + dur(elapsed);
  if (learnLeft) subtitle = "Temps restant : " + String(learnLeft) + " s";
  else if (preparing) subtitle = "Initialisation des mesures";
  if (simMode) subtitle = simMode == 1 ? "SIMULATION DE PANNE" : "SIMULATION D'ARRET";

  M5.Display.fillRect(31, 135, 578, 151, ui::PANEL);
  M5.Display.fillRoundRect(38, 140, 564, 88, 10, c);
  ui::text(title, 320, 168, &fonts::FreeSansBold24pt7b, ui::WHITE, c, middle_center);
  ui::text(subtitle, 320, 208, &fonts::FreeSans12pt7b, ui::WHITE, c, middle_center);

  if (learnLeft) {
    int done = LEARN_SECONDS - learnLeft;
    int percent = 100 * done / LEARN_SECONDS;
    ui::text("Cycle normal - progression " + String(percent) + "%", 42, 236,
        &fonts::FreeSans9pt7b, ui::INK, ui::PANEL);
    M5.Display.fillRoundRect(42, 260, 556, 15, 7, ui::BG);
    int width = 556 * done / LEARN_SECONDS;
    if (width > 0) M5.Display.fillRoundRect(42, 260, width, 15, 5, ui::BLUE);
  } else {
    String info = reason;
    if (preparing) info = "Calcul de la fenetre de 5 s";
    else if (!info.length() && learningNote.length()) info = learningNote;
    else if (!info.length()) {
      if (!profileReady) info = "Lancer l'apprentissage en cycle normal";
      else if (state == S_RUN) info = "Vibrations dans la plage normale";
      else if (state == S_OFF) info = "En attente de confirmation";
    }
    ui::text(shortText(info, 48), 42, 236, &fonts::FreeSans12pt7b, ui::INK, ui::PANEL);
    String saved = profileReady ? (profileSaved ? "Profil memorise" : "Profil actif non sauvegarde") : "Profil non appris";
    ui::text(saved, 42, 267, &fonts::FreeSans9pt7b,
        profileReady && profileSaved ? ui::GREEN : ui::MUTED, ui::PANEL);
  }
}

// Les valeurs affichees sont les memes que celles comparees au profil appris.
void drawMetrics() {
  const int i = 1; // Activation du capteur uniquement a l'ecran.
  const bool ready = featureCount == PROFILE_WINDOW;
  const float v = currentFeatures.value[i];
  const bool comparing = ready && profileReady && !learnLeft && !simMode;
  const bool outside = comparing && (v < profile.low[i] || v > profile.high[i]);
  const uint16_t color = comparing ? (outside ? ui::RED : ui::GREEN) : ui::INK;
  String sig = String(v, 1) + "|" + ready + "|" + profileReady + "|" + learnLeft
      + "|" + simMode + "|" + String(profile.low[i], 1) + "|" + String(profile.high[i], 1)
      + "|" + outside;
  if (sig == sigG) return;
  sigG = sig;

  M5.Display.fillRoundRect(36, 350, 568, 224, 10, ui::BG);
  ui::text("Activation du capteur", 320, 375,
      &fonts::FreeSans12pt7b, ui::MUTED, ui::BG, middle_center);
  ui::text(ready ? String(v, 1) + " %" : String("--"), 320, 431,
      &fonts::FreeSansBold24pt7b, color, ui::BG, middle_center, 1.5f);
  String bounds = profileReady ? "Plage normale : " + String(profile.low[i], 1) + " - "
      + String(profile.high[i], 1) + " %" : String("Moyenne sur 5 s");
  ui::text(bounds, 320, 494, &fonts::FreeSans12pt7b, ui::MUTED, ui::BG, middle_center);
  String info = learnLeft ? "Apprentissage en cours" : simMode ? "Simulation en cours"
      : comparing ? (outside ? "Hors plage" : "Dans la plage") : "En attente de mesures / profil";
  ui::text(info, 320, 540, &fonts::FreeSans12pt7b, color, ui::BG, middle_center);
}

void drawRight() {
  String sig = String(bDay) + "|" + bWeek + "|" + mtbf + "|" + mttr + "|" + prevDate + "|" + prevTask + "|" + curDate + "|" + curTask + "|" + abnBoot;
  if (sig == sigR) return;
  sigR = sig;
  M5.Display.fillRect(651, 136, 598, 446, ui::PANEL);

  const char* labels[4] = {"Pannes / 24 h", "Pannes / 7 j", "MTBF", "MTTR"};
  String values[4] = {
    bDay < 0 ? String("--") : String(bDay),
    bWeek < 0 ? String("--") : String(bWeek),
    mtbf < 0 ? String("--") : String(mtbf, 1) + " h",
    mttr < 0 ? String("--") : String(mttr, 1) + " min"
  };
  for (int i = 0; i < 4; ++i) {
    int x = 658 + (i % 2) * 295;
    int y = 140 + (i / 2) * 93;
    M5.Display.fillRoundRect(x, y, 287, 85, 8, ui::BG);
    ui::text(labels[i], x + 12, y + 9, &fonts::FreeSans12pt7b, ui::MUTED, ui::BG);
    bool alarm = (i == 0 && bDay > 0) || (i == 1 && bWeek > 0);
    ui::text(shortText(values[i], 13), x + 143, y + 57, &fonts::FreeSansBold24pt7b,
        alarm ? ui::RED : ui::INK, ui::BG, middle_center);
  }
  ui::text("Anomalies depuis demarrage : " + String(abnBoot), 660, 324,
      &fonts::FreeSans12pt7b, ui::INK, ui::PANEL);

  const uint16_t prevBg = ui::c565(225, 240, 250);
  const uint16_t curBg = ui::c565(252, 236, 220);
  const uint16_t orange = ui::c565(170, 90, 10);
  M5.Display.fillRoundRect(658, 355, 582, 102, 9, prevBg);
  M5.Display.fillRect(664, 366, 5, 80, ui::BLUE);
  ui::text("MAINTENANCE PREVENTIVE", 682, 362, &fonts::FreeSans12pt7b, ui::BLUE, prevBg);
  ui::text(shortText(prevDate.length() ? prevDate : String("Non planifiee"), 37), 682, 393,
      &fonts::FreeSansBold12pt7b, ui::INK, prevBg);
  ui::text(shortText(prevTask, 53), 682, 427, &fonts::FreeSans9pt7b, ui::INK, prevBg);

  M5.Display.fillRoundRect(658, 468, 582, 102, 9, curBg);
  M5.Display.fillRect(664, 479, 5, 80, orange);
  ui::text("MAINTENANCE CURATIVE", 682, 475, &fonts::FreeSans12pt7b, orange, curBg);
  ui::text(shortText(curDate.length() ? curDate : String("Aucune"), 37), 682, 506,
      &fonts::FreeSansBold12pt7b, ui::INK, curBg);
  ui::text(shortText(curTask, 53), 682, 540, &fonts::FreeSans9pt7b, ui::INK, curBg);
}

void drawAll() { drawStatic(); drawStatus(); drawMetrics(); drawRight(); }

// ---------------------------------------------------------------- setup ----
void setup() {
  cp::initDisplay();
  prefs.begin("cplab", false);
  thOff = prefs.getFloat("thOff", TH_OFF_DEFAULT);
  thHigh = prefs.getFloat("thHigh", TH_HIGH_DEFAULT);
  if (prefs.getBytesLength("vibProfile") == sizeof(profile)) {
    if (prefs.getBytes("vibProfile", &profile, sizeof(profile)) == sizeof(profile)) {
      profileReady = validProfile(profile);
      profileSaved = profileReady;
    }
  }

  pinMode(VIB_PIN, INPUT_PULLUP);
  lastLevel = digitalRead(VIB_PIN);
  lastInterruptLevel = (uint8_t)lastLevel;
  attachInterrupt(digitalPinToInterrupt(VIB_PIN), onVibChange, CHANGE);
  if (VIB_AO_PIN >= 0) pinMode(VIB_AO_PIN, INPUT);
  esp_timer_create_args_t ta = {};
  ta.callback = sampleCb;
  ta.name = "vib";
  esp_timer_handle_t th;
  esp_timer_create(&ta, &th);
  esp_timer_start_periodic(th, 1000);           // 1 kHz
  sinceMs = millis();

  cp::onMessage = onMsg; cp::onSubscribe = onSub; cp::onAction = onAct;
  cp::begin(DEV, "maint", "maint", "Machine " + String(MACHINE_NUM) + " " MACHINE_NAME);
  drawAll();
  previousMetricPulses = pulseSnapshot();
  previousMetricMs = millis();
  portENTER_CRITICAL(&mux);
  sEdges = sActive = sTotal = 0; sSum = sSum2 = 0;
  portEXIT_CRITICAL(&mux);
}

void loop() {
  M5.update();
  cp::loop();
  static uint32_t lastEval = previousMetricMs;
  if (millis() - lastEval >= 1000) { lastEval = millis(); evaluate(); }
  if (millis() - lastPub > 5000) publishState();

  auto t = M5.Touch.getDetail();
  if (t.wasPressed()) {
    if (cp::overlayTouch()) {}
    else if (bAck.contains(t.x, t.y)) acknowledge();
    else if (bLearn.contains(t.x, t.y)) { if (!learnLeft) startLearning(); }
    else if (bFault.contains(t.x, t.y) && !learnLeft) { pendingCnt = 0; simMode = 1; simUntil = millis() + 20000; }
    else if (bStop.contains(t.x, t.y) && !learnLeft)  { pendingCnt = 0; simMode = 2; simUntil = millis() + 20000; }
  }

  cp::service();
  if (cp::requestRedraw) { cp::requestRedraw = false; drawAll(); }
  static uint32_t lastUi = 0;
  if (cp::canDraw() && millis() - lastUi >= 150) {
    lastUi = millis();
    drawStatus(); drawMetrics(); drawRight();
  }
}
