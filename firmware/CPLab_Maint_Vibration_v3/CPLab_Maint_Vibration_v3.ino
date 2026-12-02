// IMPORTANT : remplacer TOUT le contenu du fichier .ino (Ctrl+A puis coller).
// ============================================================================
//  CPLab_Maint  -  Tab5 maintenance node (M1..M4) + fiabilite MQTT v5
//  V11 (C, 2 dec) : bibliotheque open62541 du depot (firmware/libraries/open62541,
//        1.4.22 corrigee pour l'ESP32-P4) au lieu du portage 1.2 qui se connectait a
//        la Tab5 elle-meme ; une ecriture OPC UA refusee ne bloque plus la file.
//  V10 : diagnostic OPC UA, correction des ecritures refusees, test immediat.
//  Le schema bleu confirme une ecriture OPC UA acceptee par le serveur.
//  Le mode manuel conserve MQTT pour les probes/commandes, mais transmet
//  les donnees de maintenance uniquement par OPC UA jusqu'au retour AUTO.
//  Apprentissage de 30 secondes et secours OPC UA natif (port a installer).
//  Conserve la priorite au tactile et le transport MQTT de la V4.
//  OPC UA active : installer les deux fichiers open62541.h/.c pour ESP32-P4.
//  Ne pas utiliser Arduino_OPC_UA 0.1.2 (Opta / Mbed OS).
//
//  Vibration sensor sampled at 1 kHz (esp_timer). Every second:
//    activity = max(transitions/s, % time active)   (digital DO)
//    or RMS of the AC part of the signal            (analog AO, if wired)
//  Apprentissage de 30 s : fenetres courtes de 100 ms, meme sans vibration.
//  DO : deux fronts par interruption, niveau HIGH compare aux bornes apprises.
//  AO : RMS et crete a crete. Diagnostic USB serie a 115200 bauds.
//  Une seule fenetre au-dessus du maximum appris declenche ABNORMAL.
//  Retour NORMAL apres 3 s de fenetres normales consecutives.
//  OFF remains available for explicit stop simulation and pre-learning fallback.
//  Fiabilite : echo MQTT 3 s, tampon PSRAM 500, secours demande a 15 s,
//  retour stable 5 s, relecture 20 msg/s au maximum.
//  Sans port OPC UA compatible, le tampon reste actif durant les pannes longues.
//  Publishes   cplab/maint/mN/state  (retained, on change + every 5 s)
//              cplab/maint/mN/ack    (operator acknowledgement)
//  Listens     cplab/maint/mN/stats  (from Node-RED: breakdowns 24 h / 7 days,
//                                     MTBF/MTTR, next preventive / curative action)
//  Remote      cplab/cmd/maint-mN/action {"cmd":"learn"|"thresholds"|"sim_fault"|"sim_stop"|"sim_end"}
// ============================================================================
#include "cplab_common.h"
#include "esp_timer.h"
#include <cmath>

// Activer uniquement pour diagnostiquer le capteur sur USB.
// Desactive par defaut pour eviter les blocages de la console serie.
#define CPLAB_SERIAL_DEBUG 0
#if CPLAB_SERIAL_DEBUG
#define VIB_LOG(...) do { if (Serial.availableForWrite() >= 64) Serial.printf(__VA_ARGS__); } while (0)
#else
#define VIB_LOG(...) do {} while (0)
#endif

// Declaration anticipee pour les prototypes automatiques Arduino.
struct VibProfile {
  uint32_t version;
  uint32_t features;
  float low[4], high[4];
};
struct VibWindow {
  uint64_t startUs, endUs;
  uint32_t pulses, edges, active, samples;
  double sum, sum2;
  int amin, amax;
};
void processVibWindow(const VibWindow& w);
bool validProfile(const VibProfile& p);

// Declared before the first function (Arduino auto-prototypes are inserted there)
enum State { S_RUN, S_OFF, S_ABN };

const String KEY = "m" + String(MACHINE_NUM);
const String DEV = "maint-" + KEY;

// ============================================================================
// Fiabilite CPLab v5 : transport propre a ce sketch (cplab_common.h inchange).
// OPC UA optionnel : une bibliotheque open62541 portee sur ESP32-P4 est requise.
// Ne pas activer avec Arduino_OPC_UA (Arduino Opta / Mbed OS).
// ============================================================================
#ifndef CPLAB_ENABLE_OPCUA
#define CPLAB_ENABLE_OPCUA 1
#endif
#if CPLAB_ENABLE_OPCUA
// Inclusion directe pour permettre la detection de la bibliotheque par Arduino.
// Ne pas entourer cet include d'un test __has_include.
// Version amalgamee (open62541.h et open62541.c ou bibliotheque compilee).
#include "open62541.h"
// Si le port utilise des headers separes, remplacer l'include ci-dessus par :
// #include <open62541/client.h>
// #include <open62541/client_config_default.h>
// #include <open62541/client_highlevel.h>
#endif
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <sys/time.h>
#include <new>

#ifndef CPLAB_OPCUA_HOST
#define CPLAB_OPCUA_HOST BROKER_HOST
#endif
#ifndef CPLAB_OPCUA_PORT
#define CPLAB_OPCUA_PORT 4840
#endif
#include <cstring>
#include <time.h>

namespace rel {
constexpr uint32_t T_FALLBACK = 15000, T_STABLE = 5000, T_PROBE = 3000;
constexpr uint32_t STATUS_PERIOD = 1000, REPLAY_STEP = 50;
constexpr int BUFFER_MAX = 500, PAYLOAD_MAX = 1400, TOPIC_MAX = 128;
enum Link { BUFFERING, CONNECTED, OPC_FALLBACK, RECOVERING };
struct Msg {
  char topic[TOPIC_MAX], payload[PAYLOAD_MAX];
  uint64_t ts;
  uint32_t seq;
  bool retain, preserve;
  bool noOpc;   // refuse par le serveur OPC UA : attend la relecture MQTT
};
struct Rx { String topic, payload; };
struct View { Link state; int count; uint32_t dropped; bool wifi, mqtt, opc, forceOpc; uint32_t opcError; uint8_t opcStage; };
SemaphoreHandle_t lock = nullptr;
QueueHandle_t rx = nullptr;
Msg* buffer[BUFFER_MAX] = {}, *flight[BUFFER_MAX] = {};
int nb = 0, nf = 0, live = 0;
uint32_t dropped = 0, seq = 0, replayed = 0;
Link mode = BUFFERING;
View visible = {BUFFERING, 0, 0, false, false, false, false, 0, 0};
// Diagnostic : 1=connexion, 2=variable status, 3=donnee maintenance.
uint32_t opcConnectError=0, opcStatusError=0, opcDataError=0;
bool opcConfirmed=false;
uint32_t opcDataRetry=0; bool opcRetryData=false;
// Demande IHM sous mutex; forceOpc utilise uniquement par la tache reseau.
bool forceOpcRequested = false, forceOpc = false;
String boot, statusTopic;
uint32_t t0 = 0, lastEcho = 0, firstProbeAt = 0, stableSince = 0;
uint32_t probe = 0, awaitProbe = 0, lastStatus = 0, lastTry = 0, lastReplay = 0;
uint32_t loopMax = 0, lastMainTick = 0;
portMUX_TYPE timingMux = portMUX_INITIALIZER_UNLOCKED;
bool echoSeen = false, stable = false, tcp = false, wifi = false, opcUp = false;
bool statusDirty = true, tried = false, clockStarted = false, taskReady = false;
#if CPLAB_ENABLE_OPCUA
UA_Client* opcClient = nullptr;
uint32_t opcTry = 0;
bool opcTried = false;
#endif

// Prototypes explicites pour le preprocessseur Arduino.
uint64_t stamp();
void takeLock(); void giveLock();
void freeMsg(Msg* m); Msg* removeAt(Msg** q, int& count, int i);
void trimOne();
void enqueue(const String& sub, JsonDocument& d, bool retain=false, bool preserve=false);
void setMode(Link s); const char* stateName(); const char* pathName();
void requeueFlight(); void lose(uint32_t start);
void received(char* topic, byte* payload, unsigned int len);
#if CPLAB_ENABLE_OPCUA
void closeOpc();
#endif
void serviceOpc(); bool opcWrite(const char* topic,const String& payload);
bool opcRejected(uint32_t rc);
void sendStatus(uint32_t now); void sendNext(bool viaOpc, bool replay);
void connectMqtt(uint32_t now); void worker(void*); void begin();
View snapshot(); void mainTick();
void toggleForcedOpc(); void applyProtocolRequest(uint32_t now);

uint64_t stamp() {
  timeval tv = {};
  gettimeofday(&tv, nullptr);
  if (tv.tv_sec > 1700000000) return uint64_t(tv.tv_sec)*1000ULL + tv.tv_usec/1000;
  return uint64_t(millis());
}
void takeLock() { xSemaphoreTake(lock, portMAX_DELAY); }
void giveLock() { xSemaphoreGive(lock); }
void freeMsg(Msg* m) { heap_caps_free(m); --live; }
Msg* removeAt(Msg** q, int& count, int i) {
  Msg* m = q[i];
  for (int j=i+1; j<count; ++j) q[j-1]=q[j];
  --count; return m;
}
// Appel sous mutex. Priorite aux messages qui ont deja un seq.
void trimOne() {
  for (int i=0; i<nb; ++i) if (!buffer[i]->seq) { freeMsg(removeAt(buffer,nb,i)); ++dropped; return; }
  if (nb) { freeMsg(removeAt(buffer,nb,0)); ++dropped; }
  else if (nf) { freeMsg(removeAt(flight,nf,0)); ++dropped; }
}
// Les changements d'etat machine sont preserves, contrairement aux mesures periodiques.
void enqueue(const String& sub, JsonDocument& d, bool retain, bool preserve) {
  String payload; serializeJson(d,payload);
  String topic = cp::topic(sub);
  if (!lock) return;
  takeLock();
  if (topic.length()>=TOPIC_MAX || payload.length()>=PAYLOAD_MAX) { ++dropped; giveLock(); return; }
  if (retain && !preserve) {
    for (int i=nb-1;i>=0;--i) if (!buffer[i]->seq && !buffer[i]->preserve && !strcmp(buffer[i]->topic,topic.c_str()))
      freeMsg(removeAt(buffer,nb,i));
  }
  if (live>=BUFFER_MAX) trimOne();
  if (live>=BUFFER_MAX) { ++dropped; giveLock(); return; }
  Msg* m = (Msg*)heap_caps_malloc(sizeof(Msg), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!m) { ++dropped; giveLock(); return; }
  ++live;
  strlcpy(m->topic,topic.c_str(),sizeof(m->topic));
  strlcpy(m->payload,payload.c_str(),sizeof(m->payload));
  m->ts=stamp(); m->seq=0; m->retain=retain; m->preserve=preserve; m->noOpc=false;
  buffer[nb++]=m;
  giveLock();
}
void setMode(Link s) { if (mode!=s) { mode=s; statusDirty=true; } }
const char* stateName() {
  switch(mode) { case CONNECTED:return "CONNECTED"; case RECOVERING:return "RECOVERING"; case OPC_FALLBACK:return "OPC_FALLBACK"; default:return "BUFFERING"; }
}
const char* pathName() {
  if (mode==CONNECTED) return "MQTT";
  if (mode==RECOVERING) return "REPLAY";
  if (mode==OPC_FALLBACK && opcUp) return "OPCUA";
  return "BUFFER";
}
void requeueFlight() {
  takeLock();
  for (int i=nb-1;i>=0;--i) buffer[i+nf]=buffer[i];
  for (int i=0;i<nf;++i) buffer[i]=flight[i];
  nb+=nf; nf=0;
  giveLock();
}
void lose(uint32_t start) {
  if (mode==CONNECTED || mode==RECOVERING || stable) {
    t0=start;
    if (!forceOpc) setMode(BUFFERING);
  }
  stable=false; echoSeen=false; awaitProbe=0; tcp=false;
  requeueFlight();
  cp::net.stop(); // force la fermeture si le broker est fige
  statusDirty=true;
}
void received(char* topic, byte* payload, unsigned int len) {
  String t(topic), p; p.reserve(len);
  for (unsigned i=0;i<len;++i) p+=(char)payload[i];
  if (t==statusTopic) {
    JsonDocument d; if (deserializeJson(d,p)) return;
    if (String(d["boot"] | "")!=boot) return;
    uint32_t nonce=d["probe"] | 0U;
    if (!awaitProbe || nonce<awaitProbe || nonce>probe) return;
    awaitProbe=0; lastEcho=millis(); echoSeen=true;
    if (!stable) { stable=true; stableSince=lastEcho; }
    uint32_t ack=d["seq"] | 0U;
    takeLock();
    while(nf && flight[0]->seq<=ack) freeMsg(removeAt(flight,nf,0));
    giveLock(); return;
  }
  Rx* r=new(std::nothrow) Rx{t,p};
  if (r && xQueueSend(rx,&r,0)!=pdTRUE) delete r;
}
#if CPLAB_ENABLE_OPCUA
void closeOpc() {
  if (opcClient) { UA_Client_delete(opcClient); opcClient=nullptr; }
  opcUp=false; opcConfirmed=false;
}
// Un refus d'ecriture n'implique pas que la session est perdue.
bool opcRejected(uint32_t rc) {
  switch(rc) {
    case UA_STATUSCODE_BADNODEIDUNKNOWN:
    case UA_STATUSCODE_BADNODEIDINVALID:
    case UA_STATUSCODE_BADNOTWRITABLE:
    case UA_STATUSCODE_BADUSERACCESSDENIED:
    case UA_STATUSCODE_BADTYPEMISMATCH:
    case UA_STATUSCODE_BADATTRIBUTEIDINVALID:
    case UA_STATUSCODE_BADWRITENOTSUPPORTED: return true;
    default: return false;
  }
}
void serviceOpc() {
  if (!wifi || mode!=OPC_FALLBACK) {
    if(opcClient) closeOpc();
    if(mode!=OPC_FALLBACK) { opcConnectError=opcStatusError=opcDataError=0; opcRetryData=false; opcTried=false; }
    return;
  }
  if (opcUp) {
    UA_StatusCode rc=UA_Client_run_iterate(opcClient, 0);
    if (rc != UA_STATUSCODE_GOOD) { opcConnectError=rc; closeOpc(); }
    return;
  }
  if (opcTried && millis()-opcTry<2000) return;
  opcTried=true; opcTry=millis();
  opcClient=UA_Client_new();
  if(!opcClient) { opcConnectError=UA_STATUSCODE_BADOUTOFMEMORY; return; }
  UA_ClientConfig* cfg=UA_Client_getConfig(opcClient);
  UA_StatusCode rc=UA_ClientConfig_setDefault(cfg);
  if(rc != UA_STATUSCODE_GOOD) { opcConnectError=rc; closeOpc(); return; }
  cfg->timeout=3500;
  cfg->securityMode=UA_MESSAGESECURITYMODE_NONE;
  String endpoint=String("opc.tcp://")+CPLAB_OPCUA_HOST+":"+String(CPLAB_OPCUA_PORT)+"/";
  rc=UA_Client_connect(opcClient,endpoint.c_str());
  opcConnectError=rc;
  opcUp=(rc==UA_STATUSCODE_GOOD);
  if(!opcUp) closeOpc();
  else { opcConfirmed=false; opcStatusError=opcDataError=0; opcRetryData=false; statusDirty=true; }
}
bool opcWrite(const char* topic,const String& payload) {
  if(!opcUp) return false;
  UA_NodeId node=UA_NODEID_STRING_ALLOC(1,topic);
  UA_String value=UA_STRING_ALLOC(payload.c_str());
  UA_Variant v; UA_Variant_init(&v); UA_Variant_setScalar(&v,&value,&UA_TYPES[UA_TYPES_STRING]);
  UA_StatusCode rc=UA_Client_writeValueAttribute(opcClient,node,&v);
  UA_String_clear(&value); UA_NodeId_clear(&node);
  const bool isStatus=(statusTopic==topic);
  if(isStatus) opcStatusError=rc;
  else { opcDataError=rc; opcRetryData=(rc!=UA_STATUSCODE_GOOD) && !opcRejected(rc); opcDataRetry=millis(); }
  if(rc==UA_STATUSCODE_GOOD) opcConfirmed=true;
  else if(!opcRejected(rc)) { opcConnectError=rc; closeOpc(); }
  return rc==UA_STATUSCODE_GOOD;
}
#else
void serviceOpc() { opcUp=false; }
bool opcWrite(const char*,const String&) { return false; }
#endif
void sendStatus(uint32_t now) {
  if(tcp) { ++probe; if(!awaitProbe) {awaitProbe=probe; firstProbeAt=now;} }
  JsonDocument d;
  d["id"]=DEV; d["boot"]=boot; d["state"]=stateName(); d["path"]=pathName();
  takeLock(); d["buffer"]=nb; d["capacity"]=BUFFER_MAX; d["dropped"]=dropped; giveLock();
  d["seq"]=seq; d["sent"]=seq; d["replayed"]=replayed;
  d["outage_s"]=(mode==CONNECTED || (forceOpc && stable))?0.0f:float((stable?stableSince:now)-t0)/1000.0f;
  d["manual_opc"]=forceOpc;
  portENTER_CRITICAL(&timingMux); uint32_t maxGap=loopMax; loopMax=0; portEXIT_CRITICAL(&timingMux);
  d["loop_max_ms"]=maxGap; d["probe"]=probe; d["ts"]=stamp();
  d["opc_enabled"]=bool(CPLAB_ENABLE_OPCUA); d["opc_connected"]=opcUp;
  d["opc_connect_error"]=opcConnectError; d["opc_status_error"]=opcStatusError; d["opc_data_error"]=opcDataError;
  String s; serializeJson(d,s);
  if(tcp) cp::mqtt.publish(statusTopic.c_str(),s.c_str(),true);
  if(mode==OPC_FALLBACK && opcUp) opcWrite(statusTopic.c_str(),s);
  lastStatus=now; statusDirty=false;
}
void sendNext(bool viaOpc, bool replay) {
  takeLock();
  // Par OPC UA, sauter les messages deja refuses par le serveur (variable absente) :
  // ils restent dans le tampon, a leur place, pour la relecture MQTT.
  int at=0;
  if(viaOpc) while(at<nb && buffer[at]->noOpc) ++at;
  if(at>=nb) {giveLock();return;}
  Msg* m=removeAt(buffer,nb,at);
  if(!m->seq) m->seq=++seq;
  giveLock();
  JsonDocument d;
  bool ok=false;
  if(!deserializeJson(d,m->payload)) {
    d["seq"]=m->seq;
    if(replay || viaOpc) d["ts"]=m->ts;
    if(replay) d["replayed"]=true;
    String s; serializeJson(d,s);
    ok=viaOpc?opcWrite(m->topic,s):cp::mqtt.publish(m->topic,s.c_str(),m->retain);
  }
  takeLock();
  if(ok && viaOpc) freeMsg(m);
  else if(ok) {flight[nf++]=m; if(replay) ++replayed;}
  else {
    if(viaOpc && opcRejected(opcDataError)) m->noOpc=true;   // ne plus le proposer a OPC UA
    for(int i=nb;i>at;--i) buffer[i]=buffer[i-1];
    buffer[at]=m; ++nb;
  }
  giveLock();
  if(!ok && !viaOpc) lose(millis());
}
void connectMqtt(uint32_t now) {
  if(!wifi || tcp) return;
  const uint32_t interval=mode==OPC_FALLBACK?5000:2000;
  if(tried && now-lastTry<interval) return;
  tried=true;lastTry=now;
  String cid=DEV+"-"+String((uint32_t)ESP.getEfuseMac(),HEX);
  String will=cp::topic("status/"+DEV);
  const char* u=MQTT_USER[0]?MQTT_USER:nullptr;
  const char* p=MQTT_PASS[0]?MQTT_PASS:nullptr;
  if(cp::mqtt.connect(cid.c_str(),u,p,will.c_str(),1,true,"offline")) {
    tcp=true;echoSeen=false;stable=false;awaitProbe=0;
    cp::mqtt.publish(will.c_str(),"online",true);
    cp::subscribe("cmd/all/#");cp::subscribe("cmd/"+DEV+"/#");cp::subscribe("cmd/maint/#");
    cp::subscribe("maint/"+KEY+"/stats");
    cp::mqtt.subscribe(statusTopic.c_str(),1);
    statusDirty=true;
  }
}
// Le bouton ne manipule jamais les sockets : seule la tache reseau applique la demande.
void toggleForcedOpc() {
#if CPLAB_ENABLE_OPCUA
  if(!lock || !taskReady) return;
  takeLock(); forceOpcRequested=!forceOpcRequested; giveLock();
#endif
}
void applyProtocolRequest(uint32_t now) {
  takeLock(); const bool requested=forceOpcRequested; giveLock();
  if(requested==forceOpc) return;
  forceOpc=requested;
  if(forceOpc) {
    // Les messages MQTT non confirmes doivent conserver leur seq.
    requeueFlight();
    setMode(OPC_FALLBACK);
#if CPLAB_ENABLE_OPCUA
    opcTried=false; // essayer OPC UA immediatement, sans attendre 15 s
    opcConnectError=opcStatusError=opcDataError=0; opcRetryData=false;
#endif
  } else {
    // Retour en AUTO : MQTT seulement apres 5 s d'echos stables.
    if(!stable && now-t0<T_FALLBACK) setMode(BUFFERING);
    // Si MQTT est encore indisponible depuis >=15 s, garder OPC UA.
    // Si MQTT est stable, la logique normale passe a RECOVERING.
  }
  statusDirty=true;
}
void worker(void*) {
  uint32_t wifiTry=millis(), hb=0;
  for(;;) {
    uint32_t now=millis();
    wifi=WiFi.status()==WL_CONNECTED;
    applyProtocolRequest(now);
    if(wifi && !clockStarted) {configTime(0,0,"pool.ntp.org");clockStarted=true;}
    if(!wifi && now-wifiTry>=8000) {wifiTry=now;WiFi.disconnect();WiFi.begin(WIFI_SSID,WIFI_PASS);}
    if(tcp && (!wifi || !cp::mqtt.connected())) lose(echoSeen?lastEcho:now);
    if(tcp) {
      if(!cp::mqtt.loop()) lose(echoSeen?lastEcho:millis());
      else if(awaitProbe && millis()-firstProbeAt>=T_PROBE) lose(echoSeen?lastEcho:firstProbeAt);
    }
    now=millis();
    if(!forceOpc && !stable && mode==BUFFERING && now-t0>=T_FALLBACK) setMode(OPC_FALLBACK);
    connectMqtt(now);
    now=millis();
    if(!forceOpc && stable && (mode==BUFFERING || mode==OPC_FALLBACK) && now-stableSince>=T_STABLE) setMode(RECOVERING);
    serviceOpc();
    now=millis();
    if(statusDirty || now-lastStatus>=STATUS_PERIOD) sendStatus(now);
    if(now-lastReplay>=REPLAY_STEP) {
      lastReplay=now;
      if(tcp && (mode==CONNECTED || mode==RECOVERING)) sendNext(false,mode==RECOVERING);
      else if(mode==OPC_FALLBACK && opcUp && (!opcRetryData || now-opcDataRetry>=1000)) sendNext(true,false);
    }
    takeLock(); bool empty=nb==0; giveLock();
    if(mode==RECOVERING && empty) setMode(CONNECTED);
    if(tcp && mode==CONNECTED && now-hb>=10000) {hb=now;cp::heartbeat();}
    const uint32_t opcError=opcConnectError?opcConnectError:(opcDataError?opcDataError:opcStatusError);
    const uint8_t opcStage=opcConnectError?1:(opcDataError?3:(opcStatusError?2:0));
    takeLock(); visible={mode,nb,dropped,wifi,tcp&&echoSeen,opcUp&&opcConfirmed&&!opcDataError,forceOpc,opcError,opcStage}; giveLock();
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
void begin() {
  lock=xSemaphoreCreateMutex(); rx=xQueueCreate(24,sizeof(Rx*));
  if(!lock || !rx) return;
  boot=String(esp_random(),HEX)+String(esp_random(),HEX);
  statusTopic=cp::topic("rel/"+DEV+"/status"); t0=millis();
  cp::mqtt.setCallback(received);cp::mqtt.setSocketTimeout(1);
  taskReady=xTaskCreate(worker,"cplab-rel",24576,nullptr,1,nullptr)==pdPASS;
}
View snapshot() {
  if(!lock) return visible;
  takeLock(); View v=visible; v.forceOpc=forceOpcRequested; giveLock();return v;
}
void mainTick() {
  uint32_t now=millis();
  if(lastMainTick) {uint32_t gap=now-lastMainTick;portENTER_CRITICAL(&timingMux);if(gap>loopMax)loopMax=gap;portEXIT_CRITICAL(&timingMux);}
  lastMainTick=now;
  if(!rx) return;
  Rx* r=nullptr;
  for(int i=0;i<2 && xQueueReceive(rx,&r,0)==pdTRUE;++i) {
    // Les messages superviseur utilisent l'overlay commun, mais leur ACK est mis en tampon.
    String root=cp::topic("cmd/");
    bool handled=false;
    if(r->topic.startsWith(root) && r->topic.endsWith("/msg")) {
      String target=r->topic.substring(root.length(),r->topic.length()-4);
      if(target==DEV || target=="maint" || target=="all") {
        JsonDocument d; bool bad=bool(deserializeJson(d,r->payload));
        cp::ov.text=bad?r->payload:String(d["text"]|"");
        cp::ov.from=bad?String("Superviseur"):String(d["from"]|"Superviseur");
        cp::ov.level=bad?String("info"):String(d["level"]|"info");
        cp::ov.until=now+(bad?15U:(d["duration"]|15U))*1000UL;
        cp::ov.visible=cp::ov.dirty=true;
        M5.Speaker.tone(cp::ov.level=="alarm"?2600:1800,150);
        JsonDocument a;a["id"]=DEV;a["text"]=cp::ov.text;enqueue("ack/"+DEV,a);
      }
      handled=true;
    }
    if(!handled) cp::callback((char*)r->topic.c_str(),(byte*)r->payload.c_str(),r->payload.length());
    delete r;
  }
}
} // namespace rel


// Acquisition independante de la boucle IHM : une fenetre toutes les 100 ms.
constexpr uint32_t VIB_WINDOW_US = 100000;
constexpr uint32_t VIB_QUEUE_SIZE = 128;

QueueHandle_t vibQueue = nullptr;
bool acquisitionReady = false;
portMUX_TYPE edgeMux = portMUX_INITIALIZER_UNLOCKED;
volatile uint32_t totalPulsesISR = 0, totalEdgesISR = 0;
volatile uint8_t lastInterruptLevel = HIGH;

void IRAM_ATTR onVibChange() {
  uint8_t level = (uint8_t)digitalRead(VIB_PIN);
  portENTER_CRITICAL_ISR(&edgeMux);
  if (level != lastInterruptLevel) {
    lastInterruptLevel = level;
    ++totalEdgesISR; // HIGH->LOW ET LOW->HIGH, quelle que soit la polarite
    if (level == (VIB_ACTIVE_LOW ? LOW : HIGH)) ++totalPulsesISR;
  }
  portEXIT_CRITICAL_ISR(&edgeMux);
}
void signalSnapshot(uint32_t& pulses, uint32_t& edges) {
  portENTER_CRITICAL(&edgeMux);
  pulses = totalPulsesISR;
  edges = totalEdgesISR;
  portEXIT_CRITICAL(&edgeMux);
}

// esp_timer est execute dans sa propre tache, pas dans une interruption.
void sampleCb(void*) {
  static VibWindow w = {};
  static uint32_t initialPulses = 0, initialEdges = 0;
  static int previousLevel = -1;
  const uint64_t now = esp_timer_get_time();
  const int lv = digitalRead(VIB_PIN);
  const int a = VIB_AO_PIN >= 0 ? analogRead(VIB_AO_PIN) : 0;
  if (!w.startUs) {
    w.startUs = now; signalSnapshot(initialPulses, initialEdges);
    previousLevel = lv;
  }
  if (now - w.startUs >= VIB_WINDOW_US) {
    uint32_t count, edges;
    signalSnapshot(count, edges);
    w.endUs = now; w.pulses = count - initialPulses;
    // Les fronts ISR capturent aussi les impulsions plus courtes que 1 ms.
    uint32_t irqEdges = edges - initialEdges;
    if (irqEdges > w.edges) w.edges = irqEdges;
    // Ne jamais bloquer l'acquisition si l'IHM est occupee.
    if (vibQueue) xQueueSend(vibQueue, &w, 0);
    w = {}; w.startUs = now; initialPulses = count; initialEdges = edges;
  }
  if (lv != previousLevel) ++w.edges;
  previousLevel = lv;
  w.active += VIB_ACTIVE_LOW ? (lv == LOW) : (lv == HIGH);
  if (!w.samples) w.amin = w.amax = a;
  if (a < w.amin) w.amin = a;
  if (a > w.amax) w.amax = a;
  ++w.samples; w.sum += a; w.sum2 += (double)a * a;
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
// Profil des maximums rencontres pendant 30 secondes.
constexpr int LEARN_SECONDS = 30;
constexpr float PROFILE_MARGIN = 0.15f;
constexpr uint32_t PROFILE_VERSION = 4;
constexpr uint64_t LEARN_TARGET_US = (uint64_t)LEARN_SECONDS * 1000000ULL;
// Au moins 80 % de la periode doit contenir des mesures valides.
// Un signal immobile compte comme une mesure valide.
constexpr uint64_t LEARN_MIN_COVERAGE_US = LEARN_TARGET_US * 80 / 100;
constexpr int NORMAL_WINDOWS = 30; // environ 3 secondes sans secousse
struct VibFeatures { float value[4]; };
VibProfile profile = {}, training = {};
VibFeatures currentFeatures = {};
int featureCount = 0, trainingCount = 0, normalWindows = 0;
int learnLeft = 0;
bool profileReady = false, profileSaved = false;
String learningNote = "";
uint64_t learnStartUs = 0, trainingCoverageUs = 0;
uint64_t lastValidEndUs = 0;
uint32_t lastShockMs = 0;
float currentPulseRate = 0;
uint32_t debugPeakEdges = 0, debugWindows = 0, debugInvalid = 0;
const int featureSize = VIB_AO_PIN >= 0 ? 4 : 2;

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
  d["learn_windows"] = trainingCount;
  d["profile_saved"] = profileSaved;
  d["profile_window_s"] = VIB_WINDOW_US / 1000000.0f;
  if (featureCount) {
    d["pulse_rate"] = currentPulseRate;
    d["edge_rate"] = currentFeatures.value[0];
    d["active_pct"] = ratio * 100.0f;
    d["high_pct"] = currentFeatures.value[1];
    if (featureSize == 4) { d["rms_window"] = currentFeatures.value[2]; d["peak_window"] = currentFeatures.value[3]; }
  }
  if (profileReady) {
    d["edge_min"] = profile.low[0]; d["edge_max"] = profile.high[0];
    d["high_min"] = profile.low[1]; d["high_max"] = profile.high[1];
    d["active_min"] = VIB_ACTIVE_LOW ? 100.0f - profile.high[1] : profile.low[1];
    d["active_max"] = VIB_ACTIVE_LOW ? 100.0f - profile.low[1] : profile.high[1];
    if (featureSize == 4) {
      d["peak_max"] = profile.high[3];
      d["rms_min"] = profile.low[2]; d["rms_max"] = profile.high[2];
    }
  }
  // Ne pas ecraser une transition machine qui peut compter comme panne.
  static int lastQueuedState = -1;
  bool transition = lastQueuedState != (int)state;
  rel::enqueue("maint/" + KEY + "/state", d, true, transition);
  lastQueuedState = (int)state;
  lastPub = millis();
}

void setState(State s, const String& why) {
  state = s; reason = why; sinceMs = millis();
  if (s == S_ABN) { abnBoot++; M5.Speaker.tone(2600, 300); }
  publishState();
}

// Le profil precedent n'est remplace que si les mesures sont valides.
bool validProfile(const VibProfile& p) {
  if (p.version != PROFILE_VERSION || p.features != (uint32_t)featureSize) return false;
  for (int i = 0; i < featureSize; ++i) {
    if (!std::isfinite(p.low[i]) || !std::isfinite(p.high[i]) ||
        p.low[i] < 0 || p.high[i] < p.low[i]) return false;
  }
  return p.high[1] <= 100.0f;
}

void startLearning() {
  if (!acquisitionReady) {
    learningNote = "Erreur acquisition capteur";
    cp::requestRedraw = true;
    return;
  }
  simMode = 0; pendingCnt = 0; normalWindows = 0;
  training = {}; trainingCount = 0; trainingCoverageUs = 0;
  learnStartUs = esp_timer_get_time();
  lastValidEndUs = 0;
  // Eliminer les anciennes fenetres en attente; la fenetre partielle sera ignoree.
  if (vibQueue) xQueueReset(vibQueue);
  learnLeft = LEARN_SECONDS;
  learningNote = "";
  VIB_LOG("[VIB] Apprentissage 30 s de mesures, GPIO %d\n", VIB_PIN);
  publishState(); cp::requestRedraw = true;
}

void finishLearning() {
  learnLeft = 0;
  // Un signal sans aucun front est un profil normal parfaitement valide.
  if (trainingCoverageUs < LEARN_MIN_COVERAGE_US || !trainingCount) {
    learningNote = "Echec : acquisition insuffisante";
    VIB_LOG("[VIB] Echec apprentissage : %d fenetres valides\n", trainingCount);
    publishState(); cp::requestRedraw = true;
    return;
  }
  training.version = PROFILE_VERSION;
  training.features = featureSize;
  for (int i = 0; i < featureSize; ++i) {
    if (i == 1) {
      // Comparer dans les DEUX sens. Un DO au repos a HIGH peut chuter a LOW.
      // Marge proportionnelle a la variation apprise, nulle si signal fixe.
      float margin = PROFILE_MARGIN * (training.high[i] - training.low[i]);
      training.low[i] = fmaxf(0.0f, training.low[i] - margin);
      training.high[i] += margin;
    } else {
      training.low[i] = 0;
      float margin = PROFILE_MARGIN * training.high[i];
      if (i >= 2) margin = fmaxf(margin, 0.5f);
      training.high[i] += margin;
    }
  }
  training.high[1] = fminf(100.0f, training.high[1]);
  if (!validProfile(training)) {
    learningNote = "Echec : profil invalide";
    publishState(); cp::requestRedraw = true;
    return;
  }
  profile = training; profileReady = true;
  profileSaved = prefs.putBytes("vibShockV4", &profile, sizeof(profile)) == sizeof(profile);
  learningNote = profileSaved ? "Profil normal memorise" : "Profil actif non sauvegarde";
  VIB_LOG("[VIB] Profil OK : %d fenetres, fronts/s max=%.1f, HIGH=%.1f..%.1f\n",
                trainingCount, profile.high[0], profile.low[1], profile.high[1]);
  normalWindows = 0; pendingCnt = 0;
  if (state != S_RUN) setState(S_RUN, "");
  else { reason = ""; publishState(); }
  cp::requestRedraw = true;
}

// Comportement historique avant apprentissage : evaluation une fois par seconde.
void confirmCandidate(State cand, const String& why) {
  if (cand == state) {
    pendingCnt = 0;
    if (reason != why) { reason = why; publishState(); }
    return;
  }
  if (cand != pending) { pending = cand; pendingCnt = 0; }
  ++pendingCnt;
  int need = cand == S_OFF ? OFF_CONFIRM_S : cand == S_ABN ? ABN_CONFIRM_S : 2;
  if (pendingCnt >= need) { pendingCnt = 0; setState(cand, why); }
}

// Chaque fenetre est comparee individuellement, jamais noyee dans une moyenne.
void processVibWindow(const VibWindow& w) {
  const uint64_t dt = w.endUs - w.startUs;
  if (w.edges > debugPeakEdges) debugPeakEdges = w.edges;
  // DO : les interruptions comptent meme les secousses plus courtes que 1 ms.
  // Ne pas exiger exactement 100 lectures : le timer ESP32 peut avoir du jitter.
  // AO : un minimum de lectures est necessaire pour calculer RMS et crete.
  const bool valid = dt >= 50000ULL && dt <= 300000ULL &&
      w.samples >= (VIB_AO_PIN >= 0 ? 20U : 1U);
  if (!valid) {
    ++debugInvalid;
    normalWindows = 0;
    // Un signal appris immobile ne doit pas ignorer un front ISR, meme
    // lorsque la fenetre temporelle est invalide pour le calcul des moyennes.
    if (!learnLeft && !simMode && profileReady && profile.high[0] == 0 && w.edges) {
      lastShockMs = millis();
      if (state != S_ABN) setState(S_ABN, "Secousse inhabituelle");
    }
    return;
  }
  ++debugWindows;
  if (lastValidEndUs && w.startUs - lastValidEndUs > 5000) normalWindows = 0;
  lastValidEndUs = w.endUs;
  // Garder le comptage par tranche de 100 ms pour les fenetres normales.
  // Normaliser les fenetres atypiques afin de ne pas apprendre un faux pic.
  const float scale = (dt >= 90000ULL && dt <= 115000ULL)
      ? 10.0f : 1000000.0f / (float)dt;
  currentPulseRate = w.pulses * scale;
  float rate = w.edges * scale;
  ratio = (float)w.active / w.samples;
  double mean = w.sum / w.samples;
  float rms = VIB_AO_PIN >= 0 ? sqrt(fmax(0.0, w.sum2 / w.samples - mean * mean)) / 10.0f : 0.0f;
  float peak = VIB_AO_PIN >= 0 ? (w.amax - w.amin) / 10.0f : 0.0f;
  float highPct = fminf(100.0f, fmaxf(0.0f, (VIB_ACTIVE_LOW ? 1.0f - ratio : ratio) * 100.0f));
  currentFeatures = {{rate, highPct, rms, peak}};
  featureCount = 1;
  activity = VIB_AO_PIN >= 0 ? rms : fmaxf(rate, ratio * 100.0f);

  if (learnLeft) {
    // Seules les fenetres entierement dans les 30 secondes sont apprises.
    // Le compte a rebours est independant de la reception des fenetres.
    if (w.startUs >= learnStartUs && w.endUs <= learnStartUs + LEARN_TARGET_US) {
      for (int i = 0; i < featureSize; ++i) {
        float x = currentFeatures.value[i];
        if (!trainingCount) training.low[i] = training.high[i] = x;
        else {
          training.low[i] = fminf(training.low[i], x);
          training.high[i] = fmaxf(training.high[i], x);
        }
      }
      ++trainingCount;
      // La couverture sert seulement a verifier la qualite des mesures.
      trainingCoverageUs += dt > VIB_WINDOW_US ? VIB_WINDOW_US : dt;
    }
    return;
  }
  if (simMode) return;
  if (profileReady) {
    const char* cause[4] = {"Secousse inhabituelle", "Vibration prolongee", "Vibration forte", "Pic vibratoire inhabituel"};
    for (int i = 0; i < featureSize; ++i) {
      if (currentFeatures.value[i] > profile.high[i] ||
          (i == 1 && currentFeatures.value[i] < profile.low[i])) {
        normalWindows = 0;
        lastShockMs = millis();
        if (state != S_ABN) setState(S_ABN, cause[i]);
        return;
      }
    }
    if (normalWindows < NORMAL_WINDOWS) ++normalWindows;
    if (state != S_RUN && normalWindows >= NORMAL_WINDOWS &&
        (state != S_ABN || millis() - lastShockMs >= 3000)) setState(S_RUN, "");
    return;
  }

  // Compatibilite avec les seuils du projet avant apprentissage.
  static float sumActivity = 0;
  static int countActivity = 0;
  sumActivity += activity;
  if (++countActivity < 10) return;
  float a = sumActivity / countActivity;
  sumActivity = 0; countActivity = 0;
  hist[histI] = a; histI = (histI + 1) % 60;
  if (histCount < 60) ++histCount;
  int n = histCount < 10 ? histCount : 10;
  float m = 0, v = 0;
  for (int i = 1; i <= n; ++i) m += hist[(histI-i+60)%60];
  m /= n;
  for (int i = 1; i <= n; ++i) { float d = hist[(histI-i+60)%60]-m; v += d*d; }
  cv = m > 0.01f ? sqrtf(v/n)/m : 0;
  if (a < thOff) confirmCandidate(S_OFF, "");
  else if (a > thHigh) confirmCandidate(S_ABN, "Vibrations excessives");
  else if (n == 10 && cv > CV_ABNORMAL && m > thOff) confirmCandidate(S_ABN, "Vibrations irregulieres");
  else confirmCandidate(S_RUN, "");
}

void evaluate() {
  if (simMode && (int32_t)(millis() - simUntil) >= 0) {
    simMode = 0; pendingCnt = 0; normalWindows = 0;
  }
  if (simMode == 1 && state != S_ABN) setState(S_ABN, "Panne simulee");
  if (simMode == 2 && state != S_OFF) setState(S_OFF, "Arret simule");
  VibWindow w;
  if (vibQueue) {
    const int limit = (learnLeft && (uint64_t)esp_timer_get_time() - learnStartUs >= LEARN_TARGET_US)
        ? (int)VIB_QUEUE_SIZE : 8;
    for (int i = 0; i < limit && xQueueReceive(vibQueue, &w, 0) == pdTRUE; ++i) {
      processVibWindow(w);
    }
  }
  if (learnLeft) {
    uint64_t now = esp_timer_get_time();
    const uint64_t elapsedUs = now - learnStartUs;
    // Fin au premier passage de la boucle apres 30 secondes reelles.
    if (elapsedUs >= LEARN_TARGET_US) {
      finishLearning();
    } else {
      learnLeft = (int)((LEARN_TARGET_US - elapsedUs + 999999ULL) / 1000000ULL);
    }
  }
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
// Les souscriptions MQTT sont gerees par rel::connectMqtt().
void onAct(JsonDocument& d) {
  String c = d["cmd"] | "";
  if (c == "learn") { if (!learnLeft) startLearning(); }
  else if (c == "thresholds") {
    thOff = d["off"] | thOff; thHigh = d["high"] | thHigh;
    prefs.putFloat("thOff", thOff); prefs.putFloat("thHigh", thHigh);
  }
  else if (c == "sim_fault" && !learnLeft) { pendingCnt = 0; normalWindows = 0; simMode = 1; simUntil = millis() + (uint32_t)(d["duration"] | 20) * 1000; }
  else if (c == "sim_stop" && !learnLeft)  { pendingCnt = 0; normalWindows = 0; simMode = 2; simUntil = millis() + (uint32_t)(d["duration"] | 20) * 1000; }
  else if (c == "sim_end") { simMode = 0; pendingCnt = 0; normalWindows = 0; }
}

void acknowledge() {
  JsonDocument d;
  d["id"] = KEY; d["by"] = "operateur"; d["state"] = ST_CODE[state];
  rel::enqueue("maint/" + KEY + "/ack", d);
  if (simMode == 1) simMode = 0;
  M5.Speaker.tone(1600, 80);
}

// ---------------------------------------------------------------- UI -------
// Interface 1280 x 720. La barre de connexion CPLab est conservee.
ui::Button bAck   = {20, 612, 232, 88, "Acquitter", ui::BLUE};
ui::Button bLearn = {272, 612, 232, 88, "Apprendre 30 s", ui::BLUE};
ui::Button bFault = {524, 612, 232, 88, "Simuler panne", ui::RED};
ui::Button bStop  = {776, 612, 232, 88, "Simuler arret", ui::GREY};
ui::Button bOpc   = {1028, 612, 232, 88, "Forcer OPC UA", ui::BLUE};
ui::Button bAuto  = {1028, 612, 232, 88, "Retour MQTT", ui::GREEN};
String sigS, sigR;
String sigLink;
int touchButton = -1;
bool touchHeld = false;

void drawButtons() {
  bAck.draw(touchButton == 0);
  bLearn.draw(touchButton == 1);
  bFault.draw(touchButton == 2);
  bStop.draw(touchButton == 3);
  if (rel::snapshot().forceOpc) bAuto.draw(touchButton == 4);
  else bOpc.draw(touchButton == 4);
}

// Traiter le contact immediatement apres M5.update().
// isPressed + verrou jusqu'au relachement : une action par appui.
void serviceTouch() {
  M5.update();
  const auto t = M5.Touch.getDetail();
  const bool pressed = t.isPressed();
  if (!pressed) {
    touchHeld = false;
    if (touchButton >= 0) {
      touchButton = -1;
      if (cp::canDraw()) drawButtons();
    }
    return;
  }
  if (touchHeld) return;
  touchHeld = true;
  if (cp::overlayTouch()) return;

  if (bAck.contains(t.x, t.y)) touchButton = 0;
  else if (bLearn.contains(t.x, t.y)) touchButton = 1;
  else if (bFault.contains(t.x, t.y)) touchButton = 2;
  else if (bStop.contains(t.x, t.y)) touchButton = 3;
  else if (bOpc.contains(t.x, t.y)) touchButton = 4;
  else return;

  drawButtons();
  switch (touchButton) {
    case 0: acknowledge(); break;
    case 1: if (!learnLeft) startLearning(); break;
    case 2:
    case 3:
      if (!learnLeft) {
        pendingCnt = 0; normalWindows = 0;
        simMode = touchButton == 2 ? 1 : 2;
        simUntil = millis() + 20000;
      }
      break;
    case 4:
      rel::toggleForcedOpc();
      publishState(); // donne une mesure a transmettre des le basculement
      if (cp::canDraw()) drawButtons();
      break;
  }
}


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
  M5.Display.fillRect(0, 0, ui::W, ui::HEADER_H, ui::INK);
  ui::text("Machine " + String(MACHINE_NUM) + " - " MACHINE_NAME, 24, 36,
      &fonts::FreeSansBold18pt7b, ui::WHITE, ui::INK, middle_left);
  ui::panel(20, 92, 600, 500, "Etat de la machine");
  ui::panel(640, 92, 620, 500, "Indicateurs de maintenance");

  drawButtons();
  sigS = sigR = sigLink = "";
}

void drawStatus() {
  const uint32_t elapsed = (millis() - sinceMs) / 1000;
  String sig = String(state) + "|" + reason + "|" + elapsed + "|" + simMode + "|" + learnLeft
      + "|" + learningNote + "|" + String(profileReady) + "|" + String(profileSaved)
      + "|" + String(featureCount);
  if (sig == sigS) return;
  sigS = sig;

  const bool preparing = !simMode && profileReady && !featureCount;
  uint16_t c = learnLeft || preparing ? ui::BLUE : ST_COL[state];
  String title = learnLeft ? "APPRENTISSAGE" : preparing ? "ANALYSE EN COURS" : ST_FR[state];
  if (!learnLeft && !profileReady && !simMode && state == S_RUN) title = "EN MARCHE";
  if (!acquisitionReady) { title = "CAPTEUR INDISPONIBLE"; c = ui::RED; }
  String subtitle = "Depuis " + dur(elapsed);
  if (learnLeft) subtitle = "Temps restant : " + String(learnLeft) + " s";
  else if (preparing) subtitle = "Initialisation des mesures";
  if (simMode) subtitle = simMode == 1 ? "SIMULATION DE PANNE" : "SIMULATION D'ARRET";

  // Etat en haut, schema de communication independant en bas.
  M5.Display.fillRect(31, 135, 578, 237, ui::PANEL);
  M5.Display.fillRoundRect(38, 145, 564, 143, 12, c);
  ui::text(title, 320, 190, &fonts::FreeSansBold24pt7b, ui::WHITE, c, middle_center, 1.0f);
  ui::text(subtitle, 320, 253, &fonts::FreeSansBold12pt7b, ui::WHITE, c, middle_center);

  if (learnLeft) {
    const int done = LEARN_SECONDS - learnLeft;
    ui::text("Laisser la machine en cycle normal", 320, 311,
        &fonts::FreeSans12pt7b, ui::INK, ui::PANEL, middle_center);
    // Barre de progression sans affichage de pourcentage.
    M5.Display.fillRoundRect(52, 340, 536, 22, 8, ui::BG);
    const int width = 536 * done / LEARN_SECONDS;
    if (width > 0) M5.Display.fillRoundRect(52, 340, width, 22, 5, ui::BLUE);
  } else {
    String info = reason;
    if (learningNote.startsWith("Echec") || learningNote.startsWith("Erreur")) info = learningNote;
    else if (preparing) info = "Initialisation des mesures";
    else if (!info.length() && learningNote.length()) info = learningNote;
    else if (!info.length()) {
      if (!profileReady) info = "Lancer l'apprentissage en cycle normal";
      else if (state == S_RUN) info = "Fonctionnement normal";
      else if (state == S_OFF) info = "En attente de confirmation";
    }
    ui::text(shortText(info, 48), 320, 311, &fonts::FreeSans12pt7b,
        ui::INK, ui::PANEL, middle_center);
    String saved = profileReady ? (profileSaved ? "Profil memorise" : "Profil actif non sauvegarde") : "Profil non appris";
    if (profileReady && learningNote.startsWith("Echec")) saved = "Ancien profil conserve";
    ui::text(saved, 320, 348, &fonts::FreeSans12pt7b,
        profileReady && profileSaved ? ui::GREEN : ui::MUTED, ui::PANEL, middle_center);
  }
}

// Trace un chemin de communication et sa fleche. La couleur indique
// le chemin effectivement selectionne par le transport, pas seulement le WiFi.
void routeArrow(int x1, int y, int x2, uint16_t color) {
  M5.Display.fillRect(x1, y - 2, x2 - x1 - 8, 4, color);
  M5.Display.fillTriangle(x2 - 9, y - 6, x2, y, x2 - 9, y + 6, color);
}

// Schema dynamique : aucune operation reseau dans la tache IHM.
void drawReliability() {
  const rel::View v = rel::snapshot();
  const bool ready = rel::taskReady;
  const bool mqttActive = ready && !v.forceOpc && v.wifi && v.mqtt &&
      (v.state == rel::CONNECTED || v.state == rel::RECOVERING);
  const bool opcActive = ready && v.wifi && v.opc && v.state == rel::OPC_FALLBACK;
  String sig = String((int)v.state) + "|" + v.count + "|" + v.dropped + "|" + v.wifi + "|" + v.mqtt + "|" + v.opc + "|" + ready + "|" + v.forceOpc + "|" + String(v.opcError,HEX) + "|" + String(v.opcStage);
  if (sig == sigLink) return;
  sigLink = sig;

  // Voyants de liaison : MQTT peut etre reconnecte pendant le secours OPC UA.
  // Le schema ci-dessous indique quel transport est effectivement utilise.
  M5.Display.fillRect(820, 0, 460, 72, ui::INK);
  M5.Display.fillCircle(850, 36, 9, v.wifi ? ui::GREEN : ui::RED);
  ui::text("WiFi", 868, 36, &fonts::FreeSans12pt7b, ui::WHITE, ui::INK, middle_left);
  M5.Display.fillCircle(990, 36, 9, v.mqtt ? ui::GREEN : ui::RED);
  ui::text("MQTT", 1008, 36, &fonts::FreeSans12pt7b, ui::WHITE, ui::INK, middle_left);
  M5.Display.fillCircle(1140, 36, 9, v.opc ? ui::BLUE : ui::GREY);
  ui::text("OPC UA", 1158, 36, &fonts::FreeSans9pt7b, ui::WHITE, ui::INK, middle_left);

  const uint16_t mqttColor = mqttActive ? ui::GREEN : ui::GREY;
  const uint16_t opcColor = opcActive ? ui::BLUE : ui::GREY;
  String label;
  uint16_t labelColor;
  if (!ready) { label = "ERREUR RESEAU"; labelColor = ui::RED; }
  else if (!v.wifi) { label = "WIFI COUPE - TAMPON LOCAL"; labelColor = ui::AMBER; }
  else if (v.forceOpc && v.state != rel::OPC_FALLBACK) { label = "OPC UA - DEMANDE MANUELLE"; labelColor = ui::AMBER; }
  else if (v.opcError && v.state == rel::OPC_FALLBACK && !opcActive) { label = "OPC UA - ERREUR / TAMPON"; labelColor = ui::RED; }
  else if (mqttActive) {
    label = v.state == rel::RECOVERING ? "MQTT - RETRANSMISSION" : "COMMUNICATION MQTT";
    labelColor = ui::GREEN;
  } else if (opcActive) { label = v.forceOpc ? "OPC UA - MODE MANUEL" : "COMMUNICATION OPC UA"; labelColor = ui::BLUE; }
  else if (v.state == rel::OPC_FALLBACK) {
    label = CPLAB_ENABLE_OPCUA ? (v.forceOpc ? "OPC UA MANUEL - EN ATTENTE" : "OPC UA EN ATTENTE - TAMPON") : "OPC UA DESACTIVE - TAMPON";
    labelColor = ui::AMBER;
  } else { label = "ATTENTE MQTT - TAMPON LOCAL"; labelColor = ui::AMBER; }

  // Zone dediee, jamais effacee par drawStatus().
  M5.Display.fillRect(31, 376, 578, 205, ui::PANEL);
  M5.Display.fillRoundRect(38, 376, 564, 200, 8, ui::BG);
  ui::text(label, 320, 395, &fonts::FreeSansBold12pt7b, labelColor, ui::BG, middle_center);

  // Deux chemins paralleles de la Tab5 vers Node-RED.
  // En haut : MQTT via le broker Mosquitto. En bas : OPC UA direct.
  const int yMqtt = 441, yOpc = 501;
  routeArrow(151, yMqtt, 191, mqttColor);
  routeArrow(370, yMqtt, 478, mqttColor);
  routeArrow(151, yOpc, 191, opcColor);
  routeArrow(370, yOpc, 478, opcColor);

  // Extremites communes aux deux chemins.
  M5.Display.fillRoundRect(48, 421, 103, 100, 8, ui::INK);
  ui::text("TAB5", 99, 460, &fonts::FreeSansBold12pt7b, ui::WHITE, ui::INK, middle_center);
  ui::text("ESP32-P4", 99, 483, &fonts::FreeSans9pt7b, ui::WHITE, ui::INK, middle_center);
  M5.Display.fillRoundRect(478, 421, 114, 100, 8, ui::INK);
  ui::text("NODE-RED", 535, 460, &fonts::FreeSans9pt7b, ui::WHITE, ui::INK, middle_center);
  ui::text("Serveur", 535, 483, &fonts::FreeSans9pt7b, ui::WHITE, ui::INK, middle_center);

  M5.Display.fillRoundRect(191, 418, 179, 46, 7, mqttColor);
  ui::text("Mosquitto - MQTT", 280, 431, &fonts::FreeSans9pt7b, ui::WHITE, mqttColor, middle_center);
  ui::text("Port " + String(BROKER_PORT), 280, 451, &fonts::FreeSans9pt7b, ui::WHITE, mqttColor, middle_center);
  M5.Display.fillRoundRect(191, 478, 179, 46, 7, opcColor);
  ui::text("OPC UA direct", 280, 491, &fonts::FreeSans9pt7b, ui::WHITE, opcColor, middle_center);
  ui::text("Port " + String(CPLAB_OPCUA_PORT), 280, 511, &fonts::FreeSans9pt7b, ui::WHITE, opcColor, middle_center);

  // Les deux voies ne sont jamais annoncees actives en meme temps.
  ui::text(mqttActive ? "ACTIF" : "INACTIF", 423, 425, &fonts::FreeSans9pt7b, mqttActive ? ui::GREEN : ui::MUTED, ui::BG, middle_center);
  ui::text(opcActive ? "ACTIF" : "INACTIF", 423, 485, &fonts::FreeSans9pt7b, opcActive ? ui::BLUE : ui::MUTED, ui::BG, middle_center);
  ui::text("Tampon : " + String(v.count) + " / 500    Pertes : " + String(v.dropped),
      320, 538, &fonts::FreeSans9pt7b, v.dropped ? ui::RED : ui::INK, ui::BG, middle_center);
  String diag;
  if(v.opcError && v.state==rel::OPC_FALLBACK) {
    const char* stage=v.opcStage==1?"Connexion":v.opcStage==2?"Ecriture status":"Ecriture donnees";
    char hex[16]; snprintf(hex,sizeof(hex),"0x%08lX",(unsigned long)v.opcError);
    diag=String(stage)+" : "+hex;
  } else {
    diag=String("Serveur OPC : ")+CPLAB_OPCUA_HOST+":"+String(CPLAB_OPCUA_PORT);
  }
  ui::text(shortText(diag,48),320,560,&fonts::FreeSans9pt7b,
      v.opcError && v.state==rel::OPC_FALLBACK?ui::RED:ui::MUTED,ui::BG,middle_center);
}

// Service IHM : aucun appel au client MQTT depuis la boucle principale.
void serviceUi() {
  if (cp::ov.visible && cp::ov.dirty) { cp::drawOverlay(); cp::ov.dirty = false; }
  if (cp::ov.visible && (int32_t)(millis() - cp::ov.until) >= 0) {
    cp::ov.visible = false; cp::requestRedraw = true;
  }
  static bool identifying = false;
  bool idNow = cp::identifyUntil && (int32_t)(cp::identifyUntil - millis()) > 0;
  if (idNow && cp::canDraw()) {
    uint16_t c = ((millis()/300)%2) ? ui::BLUE : ui::AMBER;
    for (int i=0;i<8;i++) M5.Display.drawRect(i,ui::HEADER_H+i,ui::W-2*i,ui::H-ui::HEADER_H-2*i,c);
    identifying = true;
  } else if (identifying && !idNow) { identifying=false; cp::requestRedraw=true; }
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

void drawAll() { drawStatic(); drawStatus(); drawRight(); drawReliability(); }

// ---------------------------------------------------------------- setup ----
void setup() {
  #if CPLAB_SERIAL_DEBUG
  Serial.begin(115200);
  #endif
  cp::initDisplay();
  VIB_LOG("[VIB] GPIO DO=%d, GPIO AO=%d\n", VIB_PIN, VIB_AO_PIN);
  prefs.begin("cplab", false);
  thOff = prefs.getFloat("thOff", TH_OFF_DEFAULT);
  thHigh = prefs.getFloat("thHigh", TH_HIGH_DEFAULT);
  if (prefs.getBytesLength("vibShockV4") == sizeof(profile)) {
    if (prefs.getBytes("vibShockV4", &profile, sizeof(profile)) == sizeof(profile)) {
      profileReady = validProfile(profile);
      profileSaved = profileReady;
    }
  }

  pinMode(VIB_PIN, INPUT_PULLUP);
  lastInterruptLevel = (uint8_t)digitalRead(VIB_PIN);
  attachInterrupt(digitalPinToInterrupt(VIB_PIN), onVibChange, CHANGE);
  if (VIB_AO_PIN >= 0) pinMode(VIB_AO_PIN, INPUT);
  vibQueue = xQueueCreate(VIB_QUEUE_SIZE, sizeof(VibWindow));
  esp_timer_create_args_t ta = {};
  ta.callback = sampleCb;
  ta.name = "vib";
  esp_timer_handle_t th = nullptr;
  if (vibQueue && esp_timer_create(&ta, &th) == ESP_OK)
    acquisitionReady = esp_timer_start_periodic(th, 1000) == ESP_OK;
  if (!acquisitionReady) learningNote = "Erreur acquisition capteur";
  sinceMs = millis();

  cp::onMessage = onMsg; cp::onAction = onAct;
  cp::begin(DEV, "maint", "maint", "Machine " + String(MACHINE_NUM) + " " MACHINE_NAME);
  rel::begin();
  publishState();
  drawAll();

}

void loop() {
  // Priorite absolue au tactile, avant les mesures et la communication.
  serviceTouch();
  rel::mainTick();
  serviceTouch();
  evaluate();
  serviceTouch();

#if CPLAB_SERIAL_DEBUG
  static uint32_t lastDebug = 0, prevEdges = 0;
  if (millis() - lastDebug >= 1000) {
    lastDebug = millis();
    uint32_t pulses, edges;
    signalSnapshot(pulses, edges);
    // Ne pas attendre que la console USB soit prete.
    if (Serial.availableForWrite() >= 64) {
      VIB_LOG("[VIB] DO=%d fronts=%lu pic100ms=%lu valides=%lu invalides=%lu profil=%s etat=%s\n",
        digitalRead(VIB_PIN), (unsigned long)(edges-prevEdges),
        (unsigned long)debugPeakEdges, (unsigned long)debugWindows,
        (unsigned long)debugInvalid, profileReady ? "OK" : "NON", ST_CODE[state]);
    }
    prevEdges = edges;
    debugPeakEdges = debugWindows = debugInvalid = 0;
  }
#endif
  if (millis() - lastPub > 5000) publishState();

  serviceUi();
  if (cp::requestRedraw && cp::canDraw()) {
    cp::requestRedraw = false;
    drawAll();
  }
  static uint32_t lastUi = 0;
  if (cp::canDraw() && millis() - lastUi >= 150) {
    lastUi = millis();
    drawStatus();
    serviceTouch();
    if (cp::canDraw()) drawRight();
    serviceTouch();
    if (cp::canDraw()) drawReliability();
  }
  // Laisser les autres taches FreeRTOS s'executer sans boucle active.
  delay(1);
}
