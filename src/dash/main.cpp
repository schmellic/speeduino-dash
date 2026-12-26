#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <ArduinoOTA.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Update.h>
#include <Preferences.h>
#include <Arduino_GFX_Library.h>
#include <Arduino_GC9B72.h>
#include "Telemetry.h"
#include "BridgeUpdate.h"

#ifndef SIM_LOCAL
#define SIM_LOCAL 0
#endif
#ifndef INFO_SCREEN
#define INFO_SCREEN 1   // 0 = leave the info screen alone (not connected)
#endif

// ---- Wiring (classic ESP32) -------------------------------------------
constexpr int PIN_SCK = 18, PIN_MOSI = 23, PIN_DC = 21;
constexpr int PIN_TACH_CS = 5,  PIN_TACH_RST = 22, PIN_TACH_BL = 25;
constexpr int PIN_INFO_CS = 4,  PIN_INFO_RST = 27, PIN_INFO_BL = 26;

// ---- Gauge settings ----------------------------------------------------
constexpr int RPM_MAX = 6000;
constexpr int RPM_SHIFT = 4500;     // ring turns orange here (user)
constexpr int RPM_REDLINE = 5400;   // Beetle redline (user): digits and ring turn red here
constexpr int HEAD_WARN_C = 190, HEAD_DANGER_C = 220;
constexpr uint32_t STALE_MS = 500;
constexpr float AFR_DEV_WARN = 1.0f, AFR_DEV_DANGER = 1.5f;   // lean warning: AFR above the tune's own target by this much,
                                                              // only counted at or above AFR_LOAD_TPS throttle
constexpr int AFR_LOAD_TPS = 15;

// ---- OTA ---------------------------------------------------------------
// No network in the car, so for the first OTA_WINDOW_MS after power-on the dash runs its own access point. Join it from the
// laptop and run `pio run -e dash_ota -t upload`. The AP then shuts off so it can't get in the way of ESP-NOW.
constexpr uint32_t OTA_WINDOW_MS = 120000;
constexpr const char *OTA_SSID = "SpeeduinoDash";
// Wi-Fi password only; the upload page and PlatformIO upload need no login. Kept out of the repo: put your own in
// src/dash/secrets.h (git-ignored, see secrets.example.h). Without that file the build falls back to a placeholder.
#if __has_include("secrets.h")
#include "secrets.h"
#else
#define OTA_PASS "change-me-123"
#endif
static bool otaActive = false, otaBusy = false;

// Browser upload at http://192.168.4.1 : pick .pio/build/dash/firmware.bin and press Update.
static WebServer web(80);
static DNSServer dns;   // answers every name with the dash, so phones treat the network as a captive portal
static const char UPLOAD_PAGE[] PROGMEM = R"HTML(<!doctype html><meta name=viewport content="width=device-width,initial-scale=1">
<body style="font-family:sans-serif;background:#111;color:#eee;max-width:420px;margin:2em auto;padding:0 1em">
<h2>Speeduino dash update</h2>
<input type=file id=f><br><br>
<button onclick="go('f','/update')" style="padding:.6em 1.2em">Update dash</button>
<h2>Bridge update</h2>
<input type=file id=g><br><br>
<button onclick="go('g','/bridge')" style="padding:.6em 1.2em">Update bridge</button>
<p id=s></p>
<p><a href=/status style="color:#8cf">Live status</a></p>
<p><a href=/fuel style="color:#8cf">Fuel calibration</a></p>
<p style="color:#999;font-size:.85em">The bridge is updated over ESP-NOW and must be powered and heard by the dash. The dash screens freeze while it runs (about 30 seconds). If Choose file does nothing, close this sign-in window and open http://192.168.4.1 in Chrome or Safari.</p>
<script>
function go(id,url){var f=document.getElementById(id).files[0],s=document.getElementById('s');
if(!f){s.textContent='Choose a .bin file first';return}
var x=new XMLHttpRequest(),d=new FormData();d.append('fw',f);
x.upload.onprogress=function(e){s.textContent='Uploading '+Math.round(e.loaded*100/e.total)+'%'};
x.onload=function(){s.textContent=x.responseText};
x.onerror=function(){s.textContent='Upload failed'};
x.open('POST',url);x.send(d)}
</script>)HTML";

#if BRIDGE_UPDATE
// ---- Bridge update relay: the browser upload is forwarded to the bridge over ESP-NOW (protocol in BridgeUpdate.h) ----
static uint8_t bridgeMac[6];            // learned from the telemetry packets
static volatile bool bridgeKnown = false;
static volatile uint32_t repSeq = 0, repNext = 0;   // repSeq counts replies from the bridge
static volatile uint8_t repType = 0, repStatus = 0;
static uint8_t repNonce[upd::NONCE_LEN];

static void bridgeReply(const uint8_t *d, int n) {
  if (d[1] == upd::NONCE && n == 2 + (int)upd::NONCE_LEN) {
    memcpy(repNonce, d + 2, upd::NONCE_LEN);
    repType = upd::NONCE;
  } else if (d[1] == upd::ACK && n == 7) {
    uint32_t next;
    memcpy(&next, d + 3, 4);
    repStatus = d[2];
    repNext = next;
    repType = upd::ACK;
  } else {
    return;
  }
  repSeq = repSeq + 1;
}

// Sends one message and waits for the bridge's answer; returns its type (NONCE or ACK), 0 if none came.
static uint8_t exchange(const uint8_t *msg, size_t len, uint32_t waitMs, int tries) {
  for (int i = 0; i < tries; i++) {
    uint32_t seq = repSeq;
    esp_now_send(bridgeMac, msg, len);
    uint32_t t0 = millis();
    while (repSeq == seq && millis() - t0 < waitMs) delay(1);
    if (repSeq != seq) return repType;
  }
  return 0;
}

static const char *statusText(uint8_t s) {
  switch (s) {
    case upd::BAD_AUTH: return "bridge rejected the key (different bridge_key.h?)";
    case upd::BEGIN_FAIL: return "bridge could not start the update";
    case upd::WRITE_FAIL: return "bridge could not write the image";
    case upd::REFUSED: return "bridge says the engine is running";
    case upd::BAD_HASH: return "image failed the check on the bridge";
    case upd::NOT_STARTED: return "bridge lost the update (restarted?)";
    default: return "unknown bridge error";
  }
}

static struct {
  String err;
  uint32_t off = 0;
  upd::Sha sha;
  uint8_t nonce[upd::NONCE_LEN];
} bu;

static void bridgeUpload() {
  HTTPUpload &u = web.upload();
  if (u.status == UPLOAD_FILE_START) {
    otaBusy = true;
    bu.err = "";
    bu.off = 0;
    if (!bridgeKnown) { bu.err = "no signal from the bridge yet, check it has power"; return; }
    if (!esp_now_is_peer_exist(bridgeMac)) {
      esp_now_peer_info_t p = {};
      memcpy(p.peer_addr, bridgeMac, 6);
      p.channel = 0;
      p.ifidx = WIFI_IF_STA;
      p.encrypt = false;
      esp_now_add_peer(&p);
    }
    const uint8_t hello[2] = {upd::MAGIC, upd::HELLO};
    uint8_t r = exchange(hello, sizeof(hello), 300, 5);
    if (r == upd::ACK) { bu.err = statusText(repStatus); return; }
    if (r != upd::NONCE) { bu.err = "bridge did not answer"; return; }
    memcpy(bu.nonce, repNonce, sizeof(bu.nonce));
    uint8_t begin[2 + upd::MAC_LEN] = {upd::MAGIC, upd::BEGIN};
    upd::beginMac(bu.nonce, begin + 2);
    r = exchange(begin, sizeof(begin), 300, 5);
    if (r != upd::ACK) bu.err = "bridge did not answer";
    else if (repStatus != upd::OK) bu.err = statusText(repStatus);
    else bu.sha.start();
  } else if (u.status == UPLOAD_FILE_WRITE) {
    for (size_t pos = 0; pos < u.currentSize && bu.err.isEmpty(); pos += upd::CHUNK) {
      size_t n = min(upd::CHUNK, u.currentSize - pos);
      uint8_t msg[6 + upd::CHUNK] = {upd::MAGIC, upd::DATA};
      memcpy(msg + 2, &bu.off, 4);
      memcpy(msg + 6, u.buf + pos, n);
      bool done = false;
      for (int tries = 0; tries < 8 && !done; tries++) {
        if (exchange(msg, 6 + n, 100, 1) != upd::ACK) continue;
        if (repStatus != upd::OK) { bu.err = statusText(repStatus); break; }
        done = (repNext == bu.off + n);   // anything else is a stale ack: send it again
      }
      if (!done && bu.err.isEmpty()) bu.err = "lost contact with the bridge";
      if (done) { bu.sha.add(msg + 6, n); bu.off += n; }
    }
  } else if (u.status == UPLOAD_FILE_END) {
    if (bu.err.isEmpty()) {
      uint8_t hash[32], end[6 + upd::MAC_LEN] = {upd::MAGIC, upd::END};
      bu.sha.finish(hash);
      memcpy(end + 2, &bu.off, 4);
      upd::endMac(bu.nonce, bu.off, hash, end + 6);
      if (exchange(end, sizeof(end), 4000, 1) != upd::ACK) bu.err = "no confirmation from the bridge, check it restarted";
      else if (repStatus != upd::OK) bu.err = statusText(repStatus);
    }
    otaBusy = false;
  } else if (u.status == UPLOAD_FILE_ABORTED) {
    const uint8_t abortMsg[2] = {upd::MAGIC, upd::ABORT};
    esp_now_send(bridgeMac, abortMsg, sizeof(abortMsg));
    bu.sha.stop();
    otaBusy = false;
  }
  if (!bu.err.isEmpty() && u.status != UPLOAD_FILE_ABORTED && bridgeKnown && u.status != UPLOAD_FILE_START) {
    // failed part-way: tell the bridge to drop the half image (it also gives up on its own after 5 s)
    static uint32_t lastAbort = 0;
    if (millis() - lastAbort > 1000) {
      lastAbort = millis();
      const uint8_t abortMsg[2] = {upd::MAGIC, upd::ABORT};
      esp_now_send(bridgeMac, abortMsg, sizeof(abortMsg));
    }
    bu.sha.stop();
  }
}
#endif


// ---- Fuel level: sender on GPIO34, divider 3V3 - 47 ohm - D34 - sender - GND (sender: about 8 ohm full, 80 ohm empty) ----
// Litres come from a table of (ohms, litres) points. Until real points are recorded on the /fuel page a default curve
// is used (a guess from the stock dial) and the panel shows "~" before the number. Recorded points are kept in flash.
constexpr int PIN_FUEL = 34;                         // ADC1, so it still works with Wi-Fi on
constexpr float FUEL_R_FIXED = 47.0f;                // ohms, the divider resistor to 3V3 (measured 47)
constexpr float FUEL_ADC_OFFSET_MV = 23.0f;          // this ESP32 reads about 23 mV high at D34 (bench check, 0.58 V and 1.66 V)
constexpr float FUEL_LOW_L = 10.0f, FUEL_RESERVE_L = 5.0f;   // orange at or below LOW, red at or below RESERVE
struct FuelPt { float ohms, litres; };
static const FuelPt FUEL_DEFAULT[] = {{80, 0}, {75, 5}, {30, 20}, {8, 40}};
constexpr int FUEL_MAX_USER = 12;
static FuelPt fuelUser[FUEL_MAX_USER];
static int nFuelUser = 0;
static FuelPt fuelTbl[FUEL_MAX_USER + 4];   // defaults not covered by a recorded point, plus the recorded ones, high ohms first
static int nFuelTbl = 0;
static Preferences fuelPrefs;
static float fuelMv = -1;                    // slowly filtered voltage at D34, -1 until the first reading

static void fuelRebuild() {
  nFuelTbl = 0;
  // A default point is only used beyond the ends of the recorded range, and only if it carries the curve on the right way.
  // (It used to be dropped only if a recorded point sat within 4 ohm, which left a stray "75 ohm = 5 L" between real points.)
  float minOhm = 1e9f, maxOhm = -1e9f, minL = 1e9f, maxL = -1e9f;
  for (int i = 0; i < nFuelUser; i++) {
    minOhm = min(minOhm, fuelUser[i].ohms);
    maxOhm = max(maxOhm, fuelUser[i].ohms);
    minL = min(minL, fuelUser[i].litres);
    maxL = max(maxL, fuelUser[i].litres);
  }
  for (const FuelPt &d : FUEL_DEFAULT) {
    bool beyondEmpty = d.ohms >= maxOhm + 4.0f && d.litres < minL;
    bool beyondFull = d.ohms <= minOhm - 4.0f && d.litres > maxL;
    if (!nFuelUser || beyondEmpty || beyondFull) fuelTbl[nFuelTbl++] = d;
  }
  for (int i = 0; i < nFuelUser; i++) fuelTbl[nFuelTbl++] = fuelUser[i];
  for (int i = 1; i < nFuelTbl; i++) {   // insertion sort, high ohms (empty) first
    FuelPt k = fuelTbl[i];
    int j = i - 1;
    while (j >= 0 && fuelTbl[j].ohms < k.ohms) { fuelTbl[j + 1] = fuelTbl[j]; j--; }
    fuelTbl[j + 1] = k;
  }
}
static void fuelSave() {
  if (nFuelUser) fuelPrefs.putBytes("pts", fuelUser, nFuelUser * sizeof(FuelPt));
  else fuelPrefs.remove("pts");
}
static void fuelInit() {
  analogSetPinAttenuation(PIN_FUEL, ADC_11db);
  fuelPrefs.begin("fuel", false);
  size_t n = fuelPrefs.getBytesLength("pts") / sizeof(FuelPt);
  if (n > FUEL_MAX_USER) n = FUEL_MAX_USER;
  if (n) fuelPrefs.getBytes("pts", fuelUser, n * sizeof(FuelPt));
  nFuelUser = n;
  fuelRebuild();
}

static void fuelSample() {
#if SIM_LOCAL
  float r = 44 + 36 * sinf(millis() / 1000.0f * 0.05f);   // sweeps empty to full so the colours can be seen
  fuelMv = 3300.0f * r / (FUEL_R_FIXED + r);
#else
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(PIN_FUEL);
  float mv = sum / 16.0f - FUEL_ADC_OFFSET_MV;
  fuelMv = fuelMv < 0 ? mv : fuelMv + (mv - fuelMv) * 0.01f;   // about 5 s time constant at 20 Hz, for the slosh
#endif
}
// Sender resistance in ohms, or NAN if the reading makes no sense (wire off, shorted, nothing connected).
static float fuelOhms() {
  float v = fuelMv / 1000.0f;
  if (fuelMv < 0 || v > 3.15f || v < 0.03f) return NAN;
  float r = FUEL_R_FIXED * v / (3.3f - v);
  return (r < 3.0f || r > 110.0f) ? NAN : r;
}
static float fuelLitres(float ohms) {
  if (ohms >= fuelTbl[0].ohms) return fuelTbl[0].litres;
  for (int i = 1; i < nFuelTbl; i++) {
    if (ohms >= fuelTbl[i].ohms) {
      const FuelPt &a = fuelTbl[i - 1], &b = fuelTbl[i];
      return b.litres + (a.litres - b.litres) * (ohms - b.ohms) / (a.ohms - b.ohms);
    }
  }
  return fuelTbl[nFuelTbl - 1].litres;
}
static float fuelCapacity() {
  float m = 1;
  for (int i = 0; i < nFuelTbl; i++) m = max(m, fuelTbl[i].litres);
  return m;
}

static const char FUEL_PAGE[] PROGMEM = R"HTML(<!doctype html><meta name=viewport content="width=device-width,initial-scale=1">
<body style="font-family:sans-serif;background:#111;color:#eee;max-width:420px;margin:2em auto;padding:0 1em">
<h2>Fuel calibration</h2>
<p>Sender: <b id=o>--</b> &#937; &nbsp; reads <b id=l>--</b> L <span id=c></span></p>
<p>Litres in the tank now: <input id=q type=number step=0.5 min=0 max=60 style="width:5em"> <button onclick="rec()">Record this point</button></p>
<p id=m></p>
<p>Recorded points (ohms, litres): <span id=p>none</span></p>
<p><button onclick="rst()">Reset to the default curve</button></p>
<p style="color:#999;font-size:.85em">Wait about 15 seconds after the fuel settles so the reading steadies, then record. Do the 5 L reserve point first, then full and a few in between. Points close to the same ohms replace each other.</p>
<p><a href=/ style="color:#8cf">Back</a></p>
<script>
function g(i){return document.getElementById(i)}
function st(){fetch('/fuel/status').then(function(r){return r.json()}).then(function(d){
g('o').textContent=d.ok?d.ohms.toFixed(1):'--';g('l').textContent=d.ok?d.litres.toFixed(1):'--';
g('c').textContent=d.user.length?'':'(default curve, approximate)';
g('p').textContent=d.user.length?d.user.map(function(x){return x[0].toFixed(1)+' / '+x[1].toFixed(1)}).join(',  '):'none'})}
function post(u,b){fetch(u,{method:'POST',body:new URLSearchParams(b)}).then(function(r){return r.text()}).then(function(t){g('m').textContent=t;st()})}
function rec(){var q=g('q').value;if(q===''){g('m').textContent='Enter the litres first';return}post('/fuel/add',{l:q})}
function rst(){post('/fuel/reset',{})}
setInterval(st,1000);st();
</script>)HTML";

static void fuelRoutes() {
  web.on("/fuel", HTTP_GET, []() { web.send_P(200, "text/html", FUEL_PAGE); });
  web.on("/fuel/status", HTTP_GET, []() {
    float o = fuelOhms();
    String j = "{\"ok\":";
    j += isnan(o) ? "false" : "true";
    if (!isnan(o)) j += ",\"ohms\":" + String(o, 1) + ",\"litres\":" + String(fuelLitres(o), 1);
    j += ",\"user\":[";
    for (int i = 0; i < nFuelUser; i++) j += String(i ? "," : "") + "[" + String(fuelUser[i].ohms, 1) + "," + String(fuelUser[i].litres, 1) + "]";
    web.send(200, "application/json", j + "]}");
  });
  web.on("/fuel/add", HTTP_POST, []() {
    float o = fuelOhms(), l = web.arg("l").toFloat();
    if (isnan(o)) { web.send(200, "text/plain", "No sensible reading from the sender, check the wiring."); return; }
    if (l < 0 || l > 60) { web.send(200, "text/plain", "Litres must be between 0 and 60."); return; }
    int at = -1;
    for (int i = 0; i < nFuelUser; i++) if (fabsf(fuelUser[i].ohms - o) < 1.5f) at = i;
    if (at < 0 && nFuelUser >= FUEL_MAX_USER) { web.send(200, "text/plain", "Table is full, reset it first."); return; }
    if (at < 0) at = nFuelUser++;
    fuelUser[at] = {o, l};
    fuelSave();
    fuelRebuild();
    web.send(200, "text/plain", "Recorded " + String(l, 1) + " L at " + String(o, 1) + " ohm.");
  });
  web.on("/fuel/reset", HTTP_POST, []() {
    nFuelUser = 0;
    fuelSave();
    fuelRebuild();
    web.send(200, "text/plain", "Back to the default curve.");
  });
}

static void updateFuelCell();
static void statusRoutes();   // defined with the telemetry code further down

static void webSetup() {
  web.on("/", HTTP_GET, []() {
    web.send_P(200, "text/html", UPLOAD_PAGE);
  });
  web.on("/update", HTTP_POST, []() {
    bool ok = !Update.hasError();
    web.send(200, "text/plain", ok ? "Update done, restarting the dash." : "Update failed. Try again.");
    if (ok) { delay(500); ESP.restart(); }
  }, []() {
    HTTPUpload &u = web.upload();
    if (u.status == UPLOAD_FILE_START) { otaBusy = true; Update.begin(UPDATE_SIZE_UNKNOWN); }
    else if (u.status == UPLOAD_FILE_WRITE) Update.write(u.buf, u.currentSize);
    else if (u.status == UPLOAD_FILE_END) { Update.end(true); otaBusy = false; }
    else if (u.status == UPLOAD_FILE_ABORTED) { Update.abort(); otaBusy = false; }
  });
  web.on("/bridge", HTTP_POST, []() {
#if BRIDGE_UPDATE
    web.send(200, "text/plain", bu.err.isEmpty() ? "Bridge updated, it is restarting." : "Bridge update failed: " + bu.err);
#else
    web.send(200, "text/plain", "This build has no bridge key (include/bridge_key.h).");
#endif
  }, []() {
#if BRIDGE_UPDATE
    bridgeUpload();
#endif
  });
  fuelRoutes();
  statusRoutes();
  web.onNotFound([]() {   // connectivity checks and any other address land on the upload page
    web.sendHeader("Location", "http://192.168.4.1/", true);
    web.send(302, "text/plain", "");
  });
  web.begin();
  dns.start(53, "*", WiFi.softAPIP());
}

// ---- Displays (both share SCK/MOSI/DC, each has its own CS and RST) ----
Arduino_DataBus *busTach = new Arduino_ESP32SPI(PIN_DC, PIN_TACH_CS, PIN_SCK, PIN_MOSI, GFX_NOT_DEFINED);
Arduino_GFX *tach = new Arduino_GC9B72(busTach, PIN_TACH_RST, 0, false, 360, 360);
Arduino_DataBus *busInfo = new Arduino_ESP32SPI(PIN_DC, PIN_INFO_CS, PIN_SCK, PIN_MOSI, GFX_NOT_DEFINED);
Arduino_GFX *info = new Arduino_ILI9341(busInfo, PIN_INFO_RST, 1, true);   // landscape 320x240

constexpr uint16_t C_BG = RGB565_BLACK, C_FG = RGB565_WHITE, C_DIM = RGB565_DARKGREY;
constexpr uint16_t C_WARN = RGB565_ORANGE, C_BAD = RGB565_RED, C_OK = RGB565_GREEN;

// ---- Telemetry in ------------------------------------------------------
static volatile Telemetry latest = {};
static volatile uint32_t lastRxMs = 0;
static volatile uint32_t rxGood = 0, rxOther = 0, rxLastLen = 0;   // packet counters for the serial status line
static int nowInitRc = -1;   // esp_now_init() result, shown on the status line

static void handlePacket(const uint8_t *data, int len, const uint8_t *src) {
  if (len != sizeof(Telemetry)) { rxOther = rxOther + 1; rxLastLen = len; }
  if (len == sizeof(Telemetry)) {
    memcpy((void *)&latest, data, sizeof(Telemetry));
    lastRxMs = millis();
    rxGood = rxGood + 1;
#if BRIDGE_UPDATE
    memcpy(bridgeMac, src, 6);
    bridgeKnown = true;
#endif
    return;
  }
#if BRIDGE_UPDATE
  if (len >= 2 && data[0] == upd::MAGIC) bridgeReply(data, len);   // answers during a bridge update
#endif
}
#if ESP_ARDUINO_VERSION_MAJOR >= 3
static void onRecv(const esp_now_recv_info_t *i, const uint8_t *d, int n) { handlePacket(d, n, i->src_addr); }
#else
static void onRecv(const uint8_t *mac, const uint8_t *d, int n) { handlePacket(d, n, mac); }
#endif

static bool getTelemetry(Telemetry &t) {
#if SIM_LOCAL
  float s = millis() / 1000.0f;
  t = {};
  t.rpm = 2800 + 2700 * sinf(s * 0.5f);
  t.mapKpa = 60 + 40 * sinf(s * 0.5f + 0.5f);
  t.cltC = 150 + 50 * sinf(s * 0.05f);
  t.iatC = 32;
  t.battMv = 13800 + 600 * sinf(s * 0.2f);
  t.tpsPct = 25 + 25 * sinf(s * 0.5f + 0.5f);
  t.advanceDeg = 20 + 8 * sinf(s * 0.5f);
  t.afrTarget = 147;
  t.o2Raw = 147 + 25 * max(0.0f, sinf(s * 0.3f));   // drifts lean now and then so the warning colours show
  t.linkOk = 1;
  return true;
#else
  memcpy(&t, (const void *)&latest, sizeof(t));
  return millis() - lastRxMs < STALE_MS && t.linkOk;
#endif
}

// ---- Live status page (http://192.168.4.1/status): what the dash is receiving, for checks with no USB access --------
static const char STATUS_PAGE[] PROGMEM = R"HTML(<!doctype html><meta name=viewport content="width=device-width,initial-scale=1">
<body style="font-family:sans-serif;background:#111;color:#eee;max-width:420px;margin:1em auto;padding:0 1em">
<h2>Live status</h2>
<p id=l style="font-size:1.2em">...</p>
<table id=t style="width:100%;border-collapse:collapse;font-size:1.15em"></table>
<p><a href=/ style="color:#8cf">Back</a></p>
<script>
var last=null,lastAt=0;
function st(){fetch('/status/data').then(function(r){return r.json()}).then(function(d){
var now=Date.now(),rate=last===null?'':Math.round((d.packets-last)*1000/(now-lastAt));last=d.packets;lastAt=now;
var heard=d.age>=0&&d.age<500,l=document.getElementById('l');
l.textContent=!heard?'Bridge: not heard':(d.link?'Bridge and ECU: OK':'Bridge heard, no ECU data');
l.style.color=heard&&d.link?'#4d6':'#f80';
var n='--',v=heard&&d.link,rows=[['RPM',v?d.rpm:n],['MAP kPa',v?d.map:n],['Head temp C',v?d.clt:n],['Intake C',v?d.iat:n],
['Battery V',v?(d.batt/1000).toFixed(1):n],['Throttle %',v?d.tps:n],['Advance deg',v?d.adv:n],['AFR',v&&d.o2?(d.o2/10).toFixed(1):n],
['AFR target',v&&d.target?(d.target/10).toFixed(1):n],['Fuel',d.ohms===null?n:d.litres+' L ('+d.ohms+' ohm)'],
['Packets/s',rate],['Last packet ms',d.age<0?'never':d.age],['Dash up s',d.up]];
document.getElementById('t').innerHTML=rows.map(function(r){return '<tr style="border-bottom:1px solid #333"><td>'+r[0]+'</td><td style="text-align:right">'+r[1]+'</td></tr>'}).join('')})
.catch(function(){document.getElementById('l').textContent='Dash not answering'})}
setInterval(st,1000);st();
</script>)HTML";

static void statusRoutes() {
  web.on("/status", HTTP_GET, []() { web.send_P(200, "text/html", STATUS_PAGE); });
  web.on("/status/data", HTTP_GET, []() {
    Telemetry t;
    memcpy(&t, (const void *)&latest, sizeof(t));
    float o = fuelOhms();
    char fuel[48];
    if (isnan(o)) snprintf(fuel, sizeof(fuel), "\"ohms\":null,\"litres\":null");
    else snprintf(fuel, sizeof(fuel), "\"ohms\":%.1f,\"litres\":%.1f", o, fuelLitres(o));
    char b[320];
    snprintf(b, sizeof(b),
             "{\"packets\":%u,\"age\":%ld,\"link\":%u,\"rpm\":%u,\"map\":%u,\"clt\":%d,\"iat\":%d,\"batt\":%u,\"tps\":%u,"
             "\"adv\":%d,\"o2\":%u,\"target\":%u,%s,\"up\":%lu}",
             (unsigned)rxGood, rxGood ? (long)(millis() - lastRxMs) : -1L, (unsigned)t.linkOk, (unsigned)t.rpm, (unsigned)t.mapKpa,
             (int)t.cltC, (int)t.iatC, (unsigned)t.battMv, (unsigned)t.tpsPct, (int)t.advanceDeg, (unsigned)t.o2Raw,
             (unsigned)t.afrTarget, fuel, (unsigned long)(millis() / 1000));
    web.send(200, "application/json", b);
  });
}

// ---- Tach: numerals on a dark ring that lights green / orange / red ------------------------------------------------------
// No needle and no frame buffer: the ring is 60 blocks of 100 rpm that are lit or cleared as the revs change, so nothing
// is ever erased by a thin shape. Only the blocks that change are redrawn, then the numerals go back on top.
constexpr int CX = 180, CY = 180;
constexpr int SEG_RPM = 100, SEG_N = RPM_MAX / SEG_RPM;   // 60 blocks; 100 divides the 5400 redline
constexpr int RING_IN = 116, RING_OUT = 166;              // lit blocks (50 px thick)
constexpr int BAND_IN = 114, BAND_OUT = 168;              // dark ring behind them
constexpr uint16_t C_RIM = 0xBDF7, C_BAND = 0x18E3, C_DISC = 0x8C71;
constexpr uint16_t C_GREEN = 0x4D63, C_ORANGE = 0xF440, C_RED = 0xE0E5, C_REDDIM = 0x5862;

static float rpmToDeg(float rpm) {
  return 135.0f + constrain(rpm, 0, RPM_MAX) * 270.0f / RPM_MAX;
}
static void polarF(float deg, float r, float &x, float &y) {
  float a = deg * DEG_TO_RAD;
  x = CX + r * cosf(a);
  y = CY + r * sinf(a);
}

// Fill a convex quad one scanline at a time. The library's fillTriangle left stray pixels beyond thin tips, so all
// shapes that get redrawn use this instead.
static void fillQuad(const float (&x)[4], const float (&y)[4], uint16_t c) {
  float ymin = min(min(y[0], y[1]), min(y[2], y[3]));
  float ymax = max(max(y[0], y[1]), max(y[2], y[3]));
  for (int row = (int)ceilf(ymin); row <= (int)floorf(ymax); row++) {
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < 4; i++) {
      int j = (i + 1) & 3;
      if (row < min(y[i], y[j]) || row > max(y[i], y[j])) continue;
      if (y[i] == y[j]) {
        lo = min(lo, min(x[i], x[j]));
        hi = max(hi, max(x[i], x[j]));
      } else {
        float xx = x[i] + (row - y[i]) * (x[j] - x[i]) / (y[j] - y[i]);
        lo = min(lo, xx);
        hi = max(hi, xx);
      }
    }
    if (hi >= lo) {
      int xl = lroundf(lo), xr = lroundf(hi);
      tach->drawFastHLine(xl, row, xr - xl + 1, c);
    }
  }
}

static void fillSector(float a0, float a1, float rIn, float rOut, uint16_t c) {
  float x0, y0, x1, y1, x2, y2, x3, y3;
  polarF(a0, rOut, x0, y0);
  polarF(a1, rOut, x1, y1);
  polarF(a1, rIn, x2, y2);
  polarF(a0, rIn, x3, y3);
  float qx[4] = {x0, x1, x2, x3}, qy[4] = {y0, y1, y2, y3};
  fillQuad(qx, qy, c);
}

static void drawSegment(int i, uint16_t c) {
  fillSector(rpmToDeg(i * SEG_RPM) + 0.25f, rpmToDeg((i + 1) * SEG_RPM) - 0.25f, RING_IN, RING_OUT, c);
}
static uint16_t segLit(int i) {
  int r = i * SEG_RPM;
  return r >= RPM_REDLINE ? C_RED : r >= RPM_SHIFT ? C_ORANGE : C_GREEN;
}

// Centre a string on (cx, cy) using the current font's bounds.
static void textCentered(const char *s, int cx, int cy) {
  int16_t x1, y1;
  uint16_t w, h;
  tach->getTextBounds(s, 0, 0, &x1, &y1, &w, &h);
  tach->setCursor(cx - (x1 + w / 2), cy - (y1 + h / 2));
  tach->print(s);
}

static void drawNumerals() {
  tach->setFont(u8g2_font_helvB24_tn);
  tach->setTextColor(C_FG);
  char b[2] = {0, 0};
  for (int k = 0; k <= RPM_MAX / 1000; k++) {
    float x, y;
    polarF(rpmToDeg(k * 1000), (RING_IN + RING_OUT) / 2.0f, x, y);
    b[0] = '0' + k;
    textCentered(b, lroundf(x), lroundf(y));
  }
}

static void drawTachFace() {
  tach->fillScreen(C_BG);
  tach->setUTF8Print(true);
  tach->drawCircle(CX, CY, 178, C_RIM);
  tach->drawCircle(CX, CY, 177, C_RIM);
  tach->fillCircle(CX, CY, BAND_OUT, C_BAND);
  tach->fillCircle(CX, CY, BAND_IN, C_BG);
  for (int i = RPM_REDLINE / SEG_RPM; i < SEG_N; i++) drawSegment(i, C_REDDIM);
  for (int r = 0; r <= RPM_MAX; r += 250) {   // fine ticks outside the ring, never redrawn
    float a = rpmToDeg(r);
    bool major = r % 1000 == 0;
    fillSector(a - (major ? 0.5f : 0.25f), a + (major ? 0.5f : 0.25f), major ? 170 : 172, 176, C_FG);
  }
  tach->drawCircle(CX, CY, 104, C_DISC);   // centre outline, 2 px, 10 px inside the ring
  tach->drawCircle(CX, CY, 105, C_DISC);
  drawNumerals();
  tach->setFont(u8g2_font_helvB10_tr);
  tach->setTextColor(C_DIM);
  textCentered("RPM", CX, CY - 52);
}

static void drawDigits(int rpm) {
  char buf[8];
  snprintf(buf, sizeof(buf), "%d", rpm);
  tach->fillRect(CX - 86, CY - 28, 172, 72, C_BG);
  tach->setFont(u8g2_font_logisoso58_tn);
  tach->setTextColor(rpm >= RPM_REDLINE ? C_RED : C_FG);
  textCentered(buf, CX, CY + 8);
}
static void drawNoData() {
  tach->fillRect(CX - 86, CY - 28, 172, 72, C_BG);
  tach->fillRect(CX - 40, CY + 4, 80, 8, C_DIM);   // a dim bar instead of digits
}

static float shownRpm = 0;
static int litSegs = 0;
static int lastDigits = -1;
static bool tachShowsNoData = true;

// Wider than a block, so no stray edge pixel of a cleared block can survive in the gaps.
static void clearSegment(int i) {
  fillSector(rpmToDeg(i * SEG_RPM) - 0.4f, rpmToDeg((i + 1) * SEG_RPM) + 0.4f, RING_IN - 1, RING_OUT + 1, C_BAND);
}

// Clear every block whose state changed plus its neighbours, then redraw them (and one more block each side, which the
// clearing spills onto) in their final colours, then put the numerals back on top.
static void setLitSegments(int want) {
  int lo = min(want, litSegs), hi = max(want, litSegs);
  for (int i = max(lo - 1, 0); i <= min(hi, SEG_N - 1); i++) clearSegment(i);
  for (int i = max(lo - 2, 0); i <= min(hi + 1, SEG_N - 1); i++) {
    if (i < want) drawSegment(i, segLit(i));
    else if (i * SEG_RPM >= RPM_REDLINE) drawSegment(i, C_REDDIM);
  }
  litSegs = want;
  drawNumerals();
}

static void updateTach(const Telemetry &t, bool alive) {
  if (!alive) {
    if (!tachShowsNoData) {
      setLitSegments(0);
      drawNoData();
      tachShowsNoData = true;
      lastDigits = -1;
    }
    return;
  }
  tachShowsNoData = false;
  shownRpm += (t.rpm - shownRpm) * 0.35f;
  int want = constrain((int)((shownRpm + SEG_RPM / 2) / SEG_RPM), 0, SEG_N);
  if (want != litSegs) setLitSegments(want);
  int digits = (int)(shownRpm / 10) * 10;
  if (digits != lastDigits) {
    lastDigits = digits;
    drawDigits(digits);
  }
}

// ---- Info screen (same look as the tach: black ground, dark panels, rim-grey labels, green/orange/red status) ----------
// 2 columns x 4 rows of rounded panels. Each has a status stripe down the left edge, a small label, and a value with a
// small unit after it. The throttle panel also has a bar.
constexpr int PANEL_W = 148, PANEL_H = 50, PANEL_GAP = 6, PANEL_X0 = 8, PANEL_Y0 = 11, CELLS = 8;
struct Cell { const char *label; char last[8]; char lastUnit[4]; uint16_t lastColor, lastStripe; int lastBar; };
static Cell cells[CELLS] = {
  {"HEAD TEMP"}, {"AFR"}, {"FUEL"}, {"BATTERY"}, {"THROTTLE"}, {"MAP"}, {"ADVANCE"}, {"INTAKE"},
};

static int panelX(int i) { return PANEL_X0 + (i % 2) * (PANEL_W + PANEL_GAP + 2); }
static int panelY(int i) { return PANEL_Y0 + (i / 2) * (PANEL_H + PANEL_GAP); }

static void drawStripe(int i, uint16_t c) {
  info->fillRect(panelX(i) + 5, panelY(i) + 10, 4, PANEL_H - 20, c);
}

static void drawInfoStatic() {
  info->fillScreen(C_BG);
  info->setUTF8Print(true);
  info->setFont(u8g2_font_helvB10_tr);
  info->setTextColor(C_RIM);
  for (int i = 0; i < CELLS; i++) {
    info->fillRoundRect(panelX(i), panelY(i), PANEL_W, PANEL_H, 8, C_BAND);
    drawStripe(i, C_DIM);
    info->setCursor(panelX(i) + 18, panelY(i) + 17);
    info->print(cells[i].label);
    cells[i].last[0] = 0;
    cells[i].lastUnit[0] = 0;
    cells[i].lastBar = -2;
  }
}

static void setCell(int i, const char *text, const char *unit, uint16_t color, uint16_t stripe, int bar = -1) {
  Cell &c = cells[i];
  if (!strcmp(c.last, text) && !strcmp(c.lastUnit, unit) && c.lastColor == color && c.lastStripe == stripe &&
      c.lastBar == bar) return;
  strncpy(c.last, text, sizeof(c.last) - 1);
  c.last[sizeof(c.last) - 1] = 0;
  strncpy(c.lastUnit, unit, sizeof(c.lastUnit) - 1);
  c.lastUnit[sizeof(c.lastUnit) - 1] = 0;
  c.lastColor = color;
  c.lastStripe = stripe;
  c.lastBar = bar;

  int px = panelX(i), py = panelY(i);
  int x = px + 18, base = py + PANEL_H - 8;
  info->fillRect(px + 14, py + 21, PANEL_W - 20, PANEL_H - 25, C_BAND);   // value area only
  drawStripe(i, stripe);
  int16_t x1, y1;
  uint16_t w, h;
  info->setFont(u8g2_font_logisoso20_tr);
  info->setTextColor(color);
  info->getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
  info->setCursor(x, base);
  info->print(text);
  info->setFont(u8g2_font_helvB10_tr);
  info->setTextColor(C_RIM);
  info->setCursor(x + w + 4, base);
  info->print(unit);
  if (bar >= 0) {
    int bx = px + 92, bw = PANEL_W - 92 - 10;
    info->fillRoundRect(bx, base - 9, bw, 8, 2, C_DIM);
    if (bar > 0) info->fillRoundRect(bx, base - 9, max(3, bw * bar / 100), 8, 2, color);
  }
}

// Warnings first (top two rows: head temp, AFR, fuel, battery), then information (throttle, MAP, advance, intake).
enum { C_HEAD, C_AFR, C_FUEL, C_BATT, C_TPS, C_MAP, C_ADV, C_IAT };

static void updateFuelCell() {
  float ohms = fuelOhms();
  if (isnan(ohms)) { setCell(C_FUEL, "--", "", C_DIM, C_DIM); return; }
  float l = fuelLitres(ohms);
  static int level = 0;   // 0 green, 1 orange, 2 red; stays one litre longer so it doesn't flicker at the edges
  if (l <= FUEL_RESERVE_L || (level == 2 && l <= FUEL_RESERVE_L + 1)) level = 2;
  else if (l <= FUEL_LOW_L || (level == 1 && l <= FUEL_LOW_L + 1)) level = 1;
  else level = 0;
  uint16_t st = level == 2 ? C_RED : level == 1 ? C_ORANGE : C_GREEN;
  char b[8];
  snprintf(b, sizeof(b), nFuelUser ? "%d" : "~%d", (int)lroundf(l));   // "~" while it is still the default curve
  int bar = constrain((int)lroundf(100 * l / fuelCapacity()), 0, 100) / 5 * 5;
  setCell(C_FUEL, b, "L", st == C_GREEN ? C_FG : st, st, bar);
}

static void updateInfo(const Telemetry &t, bool alive) {
  char b[8];
  fuelSample();
  updateFuelCell();
  if (!alive) {
    for (int i = 0; i < CELLS; i++) if (i != C_FUEL) setCell(i, "--", "", C_DIM, C_DIM);
    return;
  }
  uint16_t st;
  snprintf(b, sizeof(b), "%d", t.cltC);
  st = t.cltC >= HEAD_DANGER_C ? C_RED : t.cltC >= HEAD_WARN_C ? C_ORANGE : C_GREEN;
  setCell(C_HEAD, b, "C", st == C_GREEN ? C_FG : st, st);

  // Lean warning is relative to the tune's AFR target (about 14.7 at cruise but about 12.3 at full load, so a fixed number
  // would be far too late at high load). Only under load (the overrun is legitimately lean), and only once it has lasted
  // a second so a single lean reading doesn't flash the panel.
  int tps = constrain((int)t.tpsPct, 0, 100);
  float afr = t.o2Raw / 10.0f;   // check scaling against your ini
  static uint32_t leanSince = 0;
  float dev = afr - t.afrTarget / 10.0f;
  bool lean = tps >= AFR_LOAD_TPS && t.afrTarget > 0 && dev >= AFR_DEV_WARN;
  if (!lean) leanSince = 0;
  else if (!leanSince) leanSince = millis();
  bool leanHeld = lean && millis() - leanSince >= 1000;
  if (t.o2Raw == 0) {
    setCell(C_AFR, "--", "", C_DIM, C_DIM);   // no reading from the wideband
  } else {
    snprintf(b, sizeof(b), "%.1f", afr);
    st = leanHeld ? (dev >= AFR_DEV_DANGER ? C_RED : C_ORANGE) : C_GREEN;
    setCell(C_AFR, b, "", st == C_GREEN ? C_FG : st, st);
  }

  float v = t.battMv / 1000.0f;
  snprintf(b, sizeof(b), "%.1f", v);
  st = (v < 11.5f || v > 15.0f) ? C_RED : v < 12.5f ? C_ORANGE : C_GREEN;
  setCell(C_BATT, b, "V", st == C_GREEN ? C_FG : st, st);

  snprintf(b, sizeof(b), "%d", tps);
  setCell(C_TPS, b, "%", C_FG, C_GREEN, tps / 5 * 5);   // bar in 5% steps so it doesn't redraw on every count
  snprintf(b, sizeof(b), "%u", t.mapKpa);
  setCell(C_MAP, b, "kPa", C_FG, C_GREEN);
  snprintf(b, sizeof(b), "%d", t.advanceDeg);
  setCell(C_ADV, b, "deg", C_FG, C_GREEN);
  snprintf(b, sizeof(b), "%d", t.iatC);
  setCell(C_IAT, b, "C", C_FG, C_GREEN);
}

// ---- Splash ------------------------------------------------------------
// Tach: the ring sweeps up to full scale and back (the normal ring and numerals, so almost no extra flash).
// Info screen: a red line draws, then "Schmellic" and "EFi" slide in from the left, left-aligned and centred as a block.
// Fades use PWM on the backlight pins.
static void blInit(int pin) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(pin, 5000, 8);
#else
  static int ch = 0;
  ledcSetup(ch, 5000, 8);
  ledcAttachPin(pin, ch++);
#endif
}
static void blSet(int pin, int v) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(pin, v);
#else
  ledcWrite(pin == PIN_TACH_BL ? 0 : 1, v);
#endif
}
static void fadeBoth(bool up, uint32_t ms) {
  uint32_t t0 = millis(), e;
  while ((e = millis() - t0) < ms) {
    int v = (int)(255L * e / ms);
    if (!up) v = 255 - v;
    blSet(PIN_TACH_BL, v);
    blSet(PIN_INFO_BL, v);
    delay(8);
  }
  blSet(PIN_TACH_BL, up ? 255 : 0);
  blSet(PIN_INFO_BL, up ? 255 : 0);
}

static float easeOut(float v) {
  v = constrain(v, 0.0f, 1.0f);
  float u = 1.0f - v;
  return 1.0f - u * u * u;
}
static float easeInOut(float v) {
  v = constrain(v, 0.0f, 1.0f);
  return v < 0.5f ? 2 * v * v : 1.0f - powf(-2 * v + 2, 2) / 2;
}

#if INFO_SCREEN
constexpr int SP_PANEL_X = 20, SP_PANEL_Y = 50, SP_PANEL_W = 280, SP_PANEL_H = 140;
static int spInkL, spW, spX1, spX2, spLineY, spBase1, spTop1, spH1, spBase2, spTop2, spH2;

// Measure the two lines with the real font so the gap above and below the red line is the same and the block is centred.
static void splashInfoSetup() {
  info->fillScreen(C_BG);
  info->fillRoundRect(SP_PANEL_X, SP_PANEL_Y, SP_PANEL_W, SP_PANEL_H, 8, C_BAND);
  info->setUTF8Print(true);
  info->setFont(u8g2_font_logisoso32_tr);
  int16_t x1, y1, x2, y2;
  uint16_t w, h, w2, h2;
  info->getTextBounds("Schmellic", 0, 0, &x1, &y1, &w, &h);
  info->getTextBounds("EFi", 0, 0, &x2, &y2, &w2, &h2);
  const int G = 9, LH = 3;
  int top = 120 - (h + G + LH + G + h2) / 2;
  spW = w;
  spInkL = 160 - w / 2;
  spX1 = x1;
  spX2 = x2;
  spTop1 = top;
  spH1 = h;
  spBase1 = top - y1;
  spLineY = top + h + G;
  spTop2 = spLineY + LH + G;
  spH2 = h2;
  spBase2 = spTop2 - y2;
}

// One line of text, slid in from the left by (1 - v) * 280 px. Erases its own row first and masks anything left of the
// panel, because the library cannot clip text.
static void splashText(const char *s, int xOff, int base, int top, int h, float v) {
  info->fillRect(SP_PANEL_X, top - 2, SP_PANEL_W, h + 4, C_BAND);
  info->setFont(u8g2_font_logisoso32_tr);
  info->setTextColor(C_FG);
  info->setCursor(spInkL - xOff - (int)((1.0f - v) * 280), base);
  info->print(s);
  info->fillRect(0, top - 2, SP_PANEL_X, h + 4, C_BG);
}

static void splashInfoFrame(uint32_t t) {   // t in ms from the start of the fade-in
  static float la = -1, aa = -1, ea = -1;
  float l = easeOut((t - 300.0f) / 300.0f), a = easeOut((t - 600.0f) / 500.0f), e = easeOut((t - 900.0f) / 500.0f);
  if (l != la) { la = l; info->fillRect(spInkL, spLineY, (int)(spW * l), 3, C_RED); }
  if (a != aa) { aa = a; if (a > 0) splashText("Schmellic", spX1, spBase1, spTop1, spH1, a); }
  if (e != ea) { ea = e; if (e > 0) splashText("EFi", spX2, spBase2, spTop2, spH2, e); }
}
#endif

static void playSplash() {
  const uint32_t UP = 1100, HOLD = 250, DOWN = 800, TOTAL = UP + HOLD + DOWN + 300;
  fadeBoth(true, 500);
  uint32_t t0 = millis(), t;
  while ((t = millis() - t0) < TOTAL) {
    float f;
    if (t < UP) f = easeInOut(t / (float)UP);
    else if (t < UP + HOLD) f = 1.0f;
    else if (t < UP + HOLD + DOWN) f = 1.0f - easeInOut((t - UP - HOLD) / (float)DOWN);
    else f = 0.0f;
    int want = (int)lroundf(SEG_N * f);
    if (want != litSegs) setLitSegments(want);   // the live tach's own block drawing
#if INFO_SCREEN
    splashInfoFrame(t + 500);
#endif
    delay(2);
  }
  fadeBoth(false, 500);
}

// ---- Main --------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  fuelInit();
  blInit(PIN_TACH_BL);   // PWM so the splash can fade; the GC9B72 stays black unless BL is high
  blInit(PIN_INFO_BL);
  blSet(PIN_TACH_BL, 0);
  blSet(PIN_INFO_BL, 0);

  if (!tach->begin(20000000)) Serial.println("tach init failed");
#if INFO_SCREEN
  if (!info->begin(20000000)) Serial.println("info init failed");
#endif
  drawTachFace();      // drawn with the backlight off; the splash lights its ring blocks
#if INFO_SCREEN
  splashInfoSetup();
#endif
  playSplash();        // fades in, sweep and slide-in, fades out (about 3.5 s)
  drawNoData();
#if INFO_SCREEN
  drawInfoStatic();
#endif
  fadeBoth(true, 400);

  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(OTA_SSID, OTA_PASS, RADIO_CHANNEL);   // the bridge sits on the same channel (see Telemetry.h)
  ArduinoOTA.setHostname("speeduino-dash");
  ArduinoOTA.onStart([]() { otaBusy = true; });
  ArduinoOTA.onEnd([]() { otaBusy = false; });
  ArduinoOTA.onError([](ota_error_t) { otaBusy = false; });
  ArduinoOTA.begin();
  webSetup();
  otaActive = true;

#if !SIM_LOCAL
  nowInitRc = (int)esp_now_init();
  if (nowInitRc == ESP_OK) esp_now_register_recv_cb(onRecv);
  else Serial.println("ESP-NOW init failed");
#endif
}

void loop() {
  static uint32_t lastStatus = 0;
  if (millis() - lastStatus >= 1000) {   // one line a second for diagnosing the link from a laptop
    lastStatus = millis();
    Telemetry t;
    memcpy(&t, (const void *)&latest, sizeof(t));
    Serial.printf("rx good=%u other=%u(len %u) age=%ums link=%u rpm=%u map=%u clt=%d afr=%u now=%d ch=%u mode=%d\n", (unsigned)rxGood, (unsigned)rxOther,
                  (unsigned)rxLastLen, (unsigned)(millis() - lastRxMs), t.linkOk, t.rpm, t.mapKpa, t.cltC, t.o2Raw, nowInitRc, (unsigned)WiFi.channel(), (int)WiFi.getMode());
  }
  if (otaActive) {
    ArduinoOTA.handle();
    dns.processNextRequest();
    web.handleClient();
    if (!otaBusy && millis() > OTA_WINDOW_MS && WiFi.softAPgetStationNum() == 0) {
      ArduinoOTA.end();
      web.stop();
      dns.stop();
      WiFi.softAPdisconnect(true);   // leaves the radio in STA mode for ESP-NOW
      esp_wifi_set_channel(RADIO_CHANNEL, WIFI_SECOND_CHAN_NONE);   // the radio otherwise falls back to channel 1 and stops hearing the bridge
      otaActive = false;
    }
  }
  static uint32_t last = 0;
  if (millis() - last < 50) return;   // 20 Hz
  last = millis();

  Telemetry t;
  bool alive = getTelemetry(t);
  updateTach(t, alive);
#if INFO_SCREEN
  updateInfo(t, alive);
#endif
}
