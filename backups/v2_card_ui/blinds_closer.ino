/*
 * Blinds Closer — Smart Stepper Controller for Wemos LOLIN S2 Mini (ESP32-S2)
 *
 * Hardware (verified from physical build):
 *   - MCU:   Wemos LOLIN S2 Mini (ESP32-S2FNR2, 2.4 GHz Wi-Fi only, no BLE)
 *   - DRV:   HW-134 (A4988) with RST & SLP solder-bridged on top of board
 *   - Motor: NEMA 17 bipolar stepper
 *   - Input: 433/315 MHz RF relay receiver -> GPIO33 (3.3V active-HIGH, ext pull-down)
 *
 * Features:
 *   - Power-outage state persistence in NVS (Preferences) with mid-move checkpointing
 *   - Proper A4988 microstepping (default 1/8, selectable 1/1..1/16) + accel/decel ramp
 *   - Debounced edge-triggered RF remote input (works offline; stops if pressed mid-move)
 *   - 2.4 GHz Wi-Fi + mDNS (http://blinds.local) + Web Dashboard + JSON REST API + Web OTA
 *   - Captive/AP setup fallback ("Blinds-Setup" @ http://192.168.4.1) + USB Serial CLI
 */

#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Update.h>

// ======================== PIN DEFINITIONS ========================
static const int PIN_LED    = 15;  // Onboard blue LED (active-HIGH)
static const int PIN_MS1    = 7;   // DRV L2 MS1 (Purple)
static const int PIN_MS2    = 5;   // DRV L3 MS2 (Light Grey)
static const int PIN_MS3    = 3;   // DRV L4 MS3 (White)
static const int PIN_ENABLE = 16;  // DRV L1 EN  (White, active-LOW)
static const int PIN_SLEEP  = 35;  // DRV L6 SLP (Green, solder-bridged to L5 RST)
static const int PIN_STEP   = 37;  // DRV L7 STEP (Yellow)
static const int PIN_DIR    = 39;  // DRV L8 DIR  (Orange)
static const int PIN_RELAY  = 33;  // RF relay output (Blue, active-HIGH 3.3V, ext pull-down)
// NOTE: GPIO18 is physically wired to DRV RST (which is solder-bridged to SLP/GPIO35).
//       Leave GPIO18 unconfigured (high-impedance input) so it never fights GPIO35.

// ======================== CONSTANTS & DEFAULTS ========================
static const char* NVS_NAMESPACE      = "blinds";
static const char* MDNS_HOSTNAME      = "blinds";
static const char* AP_SSID            = "Blinds-Setup";
static const uint8_t CFG_VERSION      = 2;    // Bump to migrate motor defaults cleanly
static const int32_t TICKS_PER_FULL   = 16;   // Internal position unit = 1/16 of a full step
static const uint32_t RELAY_DEBOUNCE_MS = 50;
static const uint32_t HOLD_SETTLE_MS    = 250;
static const uint32_t WIFI_RETRY_MS     = 30000;
static const uint32_t CHECKPOINT_MS     = 500;

// ======================== PERSISTENT STATE & CONFIG ========================
Preferences prefs;
WebServer server(80);

struct Config {
  int32_t  fullSteps   = 850;    // Full steps between Closed (0) and Open
  uint8_t  microstep   = 1;      // 1 = original full-step (highest torque); 1/2/4/8/16 supported
  uint16_t stepDelayUs = 2000;   // 2000 us/step (1ms HIGH + 1ms LOW = 500 Hz, matches original)
  bool     invertDir   = false;  // Flip physical rotation direction
};

Config cfg;
String wifiSsid = "";
String wifiPass = "";

// Position tracked in 1/16-full-step ticks so changing microstep mode never breaks calibration.
int32_t  pos16           = 0;
int32_t  target16        = 0;
int32_t  moveStart16     = 0;
bool     isMoving        = false;
bool     wasInterrupted  = false;
bool     settling        = false;
uint32_t settleStartMs   = 0;
uint32_t lastStepUs      = 0;
uint32_t currentDelayUs  = 1000;
uint32_t lastCheckpointMs = 0;

// RF Relay debounce state
bool     lastRelayRaw    = false;
bool     relayStable     = false;
uint32_t relayChangeMs   = 0;

// Wi-Fi state
bool     apMode          = false;
uint32_t lastWifiRetryMs = 0;
uint8_t  lastDiscReason  = 0;

// ======================== HELPERS ========================
int32_t maxPos16() {
  return cfg.fullSteps * TICKS_PER_FULL;
}

int32_t ticksPerMicrostep() {
  return TICKS_PER_FULL / (int32_t)cfg.microstep;
}

int currentPercent() {
  int32_t m = maxPos16();
  if (m <= 0) return 0;
  int32_t p = (pos16 * 100 + m / 2) / m;
  return constrain((int)p, 0, 100);
}

const char* currentStateStr() {
  if (isMoving || settling) {
    return (target16 > pos16) ? "opening" : "closing";
  }
  int pct = currentPercent();
  if (pct <= 1)  return "closed";
  if (pct >= 99) return "open";
  return "partial";
}

// ======================== NVS PERSISTENCE ========================
void loadFromNvs() {
  prefs.begin(NVS_NAMESPACE, true);
  uint8_t savedVer = prefs.getUChar("cfgVer", 0);
  cfg.fullSteps    = prefs.getInt("fullSteps", 850);
  cfg.microstep    = prefs.getUChar("microstep", 1);
  cfg.stepDelayUs  = prefs.getUShort("delayUs", 2000);
  cfg.invertDir    = prefs.getBool("invertDir", false);
  pos16            = prefs.getInt("pos16", 0);
  wasInterrupted   = prefs.getBool("moving", false);
  wifiSsid         = prefs.getString("ssid", "");
  wifiPass         = prefs.getString("pass", "");
  prefs.end();

  if (savedVer != CFG_VERSION) {
    // Migrate motor stepping defaults to original full-step (1/1 @ 2000 us) while keeping Wi-Fi & pos
    cfg.microstep   = 1;
    cfg.stepDelayUs = 2000;
    prefs.begin(NVS_NAMESPACE, false);
    prefs.putUChar("cfgVer", CFG_VERSION);
    prefs.putUChar("microstep", cfg.microstep);
    prefs.putUShort("delayUs", cfg.stepDelayUs);
    prefs.end();
  }

  if (cfg.fullSteps < 10 || cfg.fullSteps > 20000) cfg.fullSteps = 850;
  if (cfg.microstep != 1 && cfg.microstep != 2 && cfg.microstep != 4 &&
      cfg.microstep != 8 && cfg.microstep != 16) {
    cfg.microstep = 1;
  }
  if (cfg.stepDelayUs < 150 || cfg.stepDelayUs > 10000) cfg.stepDelayUs = 2000;
  pos16 = constrain(pos16, (int32_t)0, maxPos16());
  target16 = pos16;
}

void savePosToNvs(bool movingFlag) {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putInt("pos16", pos16);
  prefs.putBool("moving", movingFlag);
  prefs.end();
}

void saveConfigToNvs() {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putInt("fullSteps", cfg.fullSteps);
  prefs.putUChar("microstep", cfg.microstep);
  prefs.putUShort("delayUs", cfg.stepDelayUs);
  prefs.putBool("invertDir", cfg.invertDir);
  prefs.end();
}

void saveWifiToNvs(const String& ssid, const String& pass) {
  wifiSsid = ssid;
  wifiPass = pass;
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putString("ssid", wifiSsid);
  prefs.putString("pass", wifiPass);
  prefs.end();
}

// ======================== DRIVER CONTROL ========================
void applyMicrostepping() {
  bool ms1 = false, ms2 = false, ms3 = false;
  switch (cfg.microstep) {
    case 1:  ms1 = LOW;  ms2 = LOW;  ms3 = LOW;  break;
    case 2:  ms1 = HIGH; ms2 = LOW;  ms3 = LOW;  break;
    case 4:  ms1 = LOW;  ms2 = HIGH; ms3 = LOW;  break;
    case 8:  ms1 = HIGH; ms2 = HIGH; ms3 = LOW;  break;
    case 16: ms1 = HIGH; ms2 = HIGH; ms3 = HIGH; break;
    default: ms1 = HIGH; ms2 = HIGH; ms3 = LOW;  break;
  }
  digitalWrite(PIN_MS1, ms1);
  digitalWrite(PIN_MS2, ms2);
  digitalWrite(PIN_MS3, ms3);
}

void driverWakeAndEnable(bool dirOpening) {
  applyMicrostepping();
  bool dirPinLevel = cfg.invertDir ? !dirOpening : dirOpening;
  digitalWrite(PIN_DIR, dirPinLevel ? HIGH : LOW);
  digitalWrite(PIN_SLEEP, HIGH);  // Wake A4988 (also releases bridged RST)
  delay(5);                       // A4988 requires >= 1 ms for charge pump
  digitalWrite(PIN_ENABLE, LOW);  // Enable outputs (active-LOW)
  digitalWrite(PIN_LED, HIGH);
}

void driverSleepAndDisable() {
  digitalWrite(PIN_ENABLE, HIGH); // Disable outputs
  digitalWrite(PIN_SLEEP, LOW);   // Sleep mode
  digitalWrite(PIN_LED, LOW);
}

void startMoveTo(int32_t newTarget16) {
  newTarget16 = constrain(newTarget16, (int32_t)0, maxPos16());
  int32_t stepTick = ticksPerMicrostep();
  // Snap target to nearest microstep multiple
  newTarget16 = ((newTarget16 + stepTick / 2) / stepTick) * stepTick;
  if (newTarget16 == pos16) return;

  target16         = newTarget16;
  moveStart16      = pos16;
  isMoving         = true;
  settling         = false;
  wasInterrupted   = false;
  lastCheckpointMs = millis();

  savePosToNvs(true);  // Mark moving=true in case power dies mid-stroke
  driverWakeAndEnable(target16 > pos16);
  lastStepUs = micros();

  Serial.printf("[MOVE] %ld -> %ld (%.0f%% -> %.0f%%, 1/%u microstep)\n",
                (long)pos16, (long)target16,
                100.0f * pos16 / maxPos16(),
                100.0f * target16 / maxPos16(),
                cfg.microstep);
}

void stopMove() {
  if (!isMoving && !settling) return;
  isMoving = false;
  settling = true;
  settleStartMs = millis();
  target16 = pos16;
  savePosToNvs(false);
  Serial.printf("[STOP] Stopped at pos16=%ld (%d%%)\n", (long)pos16, currentPercent());
}

void toggleBlinds() {
  if (isMoving) {
    stopMove();
    return;
  }
  int32_t mid = maxPos16() / 2;
  if (pos16 >= mid) {
    startMoveTo(0);           // Close
  } else {
    startMoveTo(maxPos16());  // Open
  }
}

void nudgeFullSteps(int32_t deltaFullSteps) {
  int32_t delta16 = deltaFullSteps * TICKS_PER_FULL;
  int32_t rawTarget = pos16 + delta16;
  // Allow nudging even past 0/max for calibration, then clamp after
  if (rawTarget < 0) {
    // Shift origin so we can physically step further closed
    pos16 -= rawTarget;
    rawTarget = 0;
  }
  int32_t m = maxPos16();
  if (rawTarget > m) {
    pos16 -= (rawTarget - m);
    if (pos16 < 0) pos16 = 0;
    rawTarget = m;
  }
  startMoveTo(rawTarget);
}

void updateMotion() {
  if (settling) {
    if (millis() - settleStartMs >= HOLD_SETTLE_MS) {
      settling = false;
      driverSleepAndDisable();
    }
    return;
  }
  if (!isMoving) return;

  int32_t tick      = ticksPerMicrostep();
  int32_t remSteps  = abs(target16 - pos16) / tick;

  if (remSteps <= 0) {
    pos16    = target16;
    isMoving = false;
    settling = true;
    settleStartMs = millis();
    savePosToNvs(false);
    Serial.printf("[DONE] Reached pos16=%ld (%d%%)\n", (long)pos16, currentPercent());
    return;
  }

  // Constant-speed stepping matching original sketch (e.g. 2000 us = 1ms HIGH + 1ms LOW)
  currentDelayUs = cfg.stepDelayUs;

  uint32_t nowUs = micros();
  if ((uint32_t)(nowUs - lastStepUs) >= currentDelayUs) {
    lastStepUs = nowUs;
    digitalWrite(PIN_STEP, HIGH);
    delayMicroseconds(min((uint32_t)(currentDelayUs / 2), (uint32_t)1000));
    digitalWrite(PIN_STEP, LOW);

    if (target16 > pos16) pos16 += tick;
    else                  pos16 -= tick;

    // Periodic power-outage checkpoint during long moves
    uint32_t nowMs = millis();
    if (nowMs - lastCheckpointMs >= CHECKPOINT_MS) {
      lastCheckpointMs = nowMs;
      savePosToNvs(true);
    }
  }
}

// ======================== RF RELAY INPUT ========================
void updateRelayInput() {
  bool raw = (digitalRead(PIN_RELAY) == HIGH);
  uint32_t now = millis();
  if (raw != lastRelayRaw) {
    lastRelayRaw = raw;
    relayChangeMs = now;
  }
  if ((now - relayChangeMs) >= RELAY_DEBOUNCE_MS && raw != relayStable) {
    relayStable = raw;
    if (relayStable) {
      Serial.println("[RELAY] Rising edge detected -> toggle");
      toggleBlinds();
    }
  }
}

// ======================== WEB UI & REST API ========================
static const char INDEX_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Blinds Closer</title>
<style>
  :root{--bg:#0f172a;--card:#1e293b;--fg:#f1f5f9;--muted:#94a3b8;--acc:#38bdf8;--ok:#22c55e;--warn:#f59e0b;--err:#ef4444;--bdr:#334155}
  *{box-sizing:border-box;font-family:system-ui,-apple-system,sans-serif}
  body{margin:0;padding:20px;background:var(--bg);color:var(--fg);display:flex;justify-content:center}
  .wrap{width:100%;max-width:520px;display:flex;flex-direction:column;gap:14px}
  .card{background:var(--card);border:1px solid var(--bdr);border-radius:12px;padding:16px}
  h1{margin:0 0 6px;font-size:20px;display:flex;justify-content:space-between;align-items:center}
  h2{margin:0 0 10px;font-size:14px;color:var(--muted);text-transform:uppercase;letter-spacing:.05em}
  .pill{font-size:12px;padding:3px 10px;border-radius:999px;font-weight:700;text-transform:uppercase}
  .open{background:#14532d;color:#86efac}.closed{background:#1e3a8a;color:#93c5fd}
  .opening,.closing{background:#78350f;color:#fde68a}.partial{background:#3b0764;color:#d8b4fe}
  .bar-bg{height:18px;background:#0f172a;border-radius:999px;overflow:hidden;border:1px solid var(--bdr);margin:10px 0}
  .bar-fg{height:100%;background:linear-gradient(90deg,#0284c7,#38bdf8);transition:width .25s}
  .row{display:grid;grid-template-columns:repeat(4,1fr);gap:8px;margin-top:10px}
  .row2{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin-top:8px}
  button{padding:10px;border-radius:8px;border:1px solid var(--bdr);background:#0f172a;color:var(--fg);font-weight:600;cursor:pointer}
  button:hover{border-color:var(--acc)}
  button.primary{background:#0284c7;border-color:#38bdf8}
  button.danger{background:#7f1d1d;border-color:#ef4444}
  input,select{width:100%;padding:8px;border-radius:8px;border:1px solid var(--bdr);background:#0f172a;color:var(--fg)}
  label{display:block;font-size:12px;color:var(--muted);margin:8px 0 4px}
  .meta{font-size:12px;color:var(--muted);display:flex;justify-content:space-between;flex-wrap:wrap;gap:6px}
  .warn-box{background:#451a03;border:1px solid #f59e0b;color:#fde68a;padding:8px 10px;border-radius:8px;font-size:12px;margin-top:8px;display:none}
</style>
</head>
<body>
<div class="wrap">
  <div class="card">
    <h1>Blinds Controller <span id="badge" class="pill closed">...</span></h1>
    <div class="meta"><span id="pctLbl">--%</span><span id="netLbl">Connecting...</span></div>
    <div class="bar-bg"><div id="bar" class="bar-fg" style="width:0%"></div></div>
    <div id="intWarn" class="warn-box">Power was lost during the last move — recovered saved position. Nudge &amp; re-calibrate if needed.</div>
    <div class="row">
      <button class="primary" onclick="post('/api/open')">Open</button>
      <button class="primary" onclick="post('/api/close')">Close</button>
      <button onclick="post('/api/toggle')">Toggle</button>
      <button class="danger" onclick="post('/api/stop')">STOP</button>
    </div>
    <label>Go to Position: <span id="sliderVal">50%</span></label>
    <input id="slider" type="range" min="0" max="100" value="50" oninput="sliderVal.textContent=this.value+'%'" onchange="post('/api/goto?percent='+this.value)">
  </div>

  <div class="card">
    <h2>Fine-Tune &amp; Calibration</h2>
    <div class="row">
      <button onclick="post('/api/nudge?steps=-50')">-50</button>
      <button onclick="post('/api/nudge?steps=-10')">-10</button>
      <button onclick="post('/api/nudge?steps=10')">+10</button>
      <button onclick="post('/api/nudge?steps=50')">+50</button>
    </div>
    <div class="row2">
      <button onclick="post('/api/calibrate?set=closed')">Mark Current = Closed (0%)</button>
      <button onclick="post('/api/calibrate?set=open')">Mark Current = Open (100%)</button>
    </div>
  </div>

  <div class="card">
    <h2>Motor &amp; Microstepping</h2>
    <div class="row2">
      <div><label>Microstepping</label>
        <select id="microstep"><option value="1">1/1 (Full - Original)</option><option value="2">1/2</option><option value="4">1/4</option><option value="8">1/8</option><option value="16">1/16</option></select>
      </div>
      <div><label>Full Steps (Closed→Open)</label><input id="fullSteps" type="number" min="10" max="20000"></div>
    </div>
    <div class="row2">
      <div><label>Step Delay (µs, lower=faster)</label><input id="delayUs" type="number" min="150" max="5000"></div>
      <div><label>Direction</label>
        <select id="invertDir"><option value="0">Normal</option><option value="1">Inverted</option></select>
      </div>
    </div>
    <div style="margin-top:10px"><button class="primary" style="width:100%" onclick="saveCfg()">Save Motor Settings</button></div>
  </div>

  <div class="card">
    <h2>Wi-Fi Settings (2.4 GHz)</h2>
    <label>Wi-Fi Network Name (SSID)</label><input id="ssid" placeholder="Your 2.4GHz Wi-Fi SSID">
    <label>Wi-Fi Password</label><input id="pass" type="password" placeholder="Password">
    <div class="row2" style="margin-top:10px">
      <button class="primary" onclick="saveWifi()">Save Wi-Fi &amp; Reboot</button>
      <button onclick="location.href='/update'">OTA Firmware Update</button>
    </div>
  </div>
</div>
<script>
let cfgLoaded=false;
async function post(u,body){await fetch(u,{method:'POST',body});poll();}
async function saveCfg(){
  const p=new URLSearchParams({fullSteps:fullSteps.value,microstep:microstep.value,delayUs:delayUs.value,invertDir:invertDir.value});
  await fetch('/api/config',{method:'POST',body:p});
  alert('Motor settings saved to NVS!');
  poll();
}
async function saveWifi(){
  if(!ssid.value)return alert('Enter an SSID');
  const p=new URLSearchParams({ssid:ssid.value,pass:pass.value});
  await fetch('/api/wifi',{method:'POST',body:p});
  alert('Wi-Fi saved! Rebooting to connect to '+ssid.value+' (then visit http://blinds.local)');
}
async function poll(){
  try{
    const r=await fetch('/api/status');const s=await r.json();
    badge.textContent=s.state;badge.className='pill '+s.state;
    pctLbl.textContent=s.percent+'% Open ('+Math.round(s.pos16/16)+' / '+s.fullSteps+' full steps, 1/'+s.microstep+')';
    bar.style.width=s.percent+'%';
    netLbl.textContent=(s.apMode?'AP: ':'Wi-Fi: ')+s.ip+(s.apMode?'':' ('+s.rssi+' dBm)');
    intWarn.style.display=s.interrupted?'block':'none';
    if(!cfgLoaded){
      microstep.value=s.microstep;fullSteps.value=s.fullSteps;delayUs.value=s.stepDelayUs;invertDir.value=s.invertDir?1:0;
      slider.value=s.percent;sliderVal.textContent=s.percent+'%';
      cfgLoaded=true;
    }
  }catch(e){}
}
poll();setInterval(poll,1000);
</script>
</body>
</html>)HTML";

static const char UPDATE_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Blinds OTA Update</title>
<style>body{font-family:system-ui;background:#0f172a;color:#f1f5f9;padding:30px;max-width:480px;margin:auto}
.box{background:#1e293b;padding:20px;border-radius:12px;border:1px solid #334155}
button,input{margin-top:12px;width:100%;padding:10px;border-radius:8px;border:1px solid #334155;background:#0f172a;color:#f1f5f9}</style></head>
<body><div class="box"><h2>OTA Firmware Update</h2>
<form method="POST" action="/update" enctype="multipart/form-data">
<input type="file" name="firmware" accept=".bin" required>
<button type="submit" style="background:#0284c7">Upload &amp; Flash</button>
</form><p><a href="/" style="color:#38bdf8">&larr; Back to Blinds Controller</a></p></div></body></html>)HTML";

void sendStatusJson() {
  String ip = apMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
  char buf[420];
  snprintf(buf, sizeof(buf),
           "{\"state\":\"%s\",\"percent\":%d,\"pos16\":%ld,\"maxPos16\":%ld,"
           "\"fullSteps\":%ld,\"microstep\":%u,\"stepDelayUs\":%u,\"invertDir\":%s,"
           "\"moving\":%s,\"interrupted\":%s,\"apMode\":%s,\"ip\":\"%s\",\"rssi\":%d,\"uptimeSec\":%lu}",
           currentStateStr(), currentPercent(), (long)pos16, (long)maxPos16(),
           (long)cfg.fullSteps, cfg.microstep, cfg.stepDelayUs,
           cfg.invertDir ? "true" : "false",
           (isMoving || settling) ? "true" : "false",
           wasInterrupted ? "true" : "false",
           apMode ? "true" : "false",
           ip.c_str(), apMode ? 0 : WiFi.RSSI(), (unsigned long)(millis() / 1000));
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", buf);
}

void setupWebServer() {
  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html", INDEX_HTML); });
  server.on("/api/status", HTTP_GET, sendStatusJson);
  server.on("/api/open", HTTP_POST, []() { startMoveTo(maxPos16()); sendStatusJson(); });
  server.on("/api/close", HTTP_POST, []() { startMoveTo(0); sendStatusJson(); });
  server.on("/api/toggle", HTTP_POST, []() { toggleBlinds(); sendStatusJson(); });
  server.on("/api/stop", HTTP_POST, []() { stopMove(); sendStatusJson(); });

  server.on("/api/goto", HTTP_POST, []() {
    if (server.hasArg("percent")) {
      int pct = constrain(server.arg("percent").toInt(), 0, 100);
      startMoveTo((int32_t)pct * maxPos16() / 100);
    }
    sendStatusJson();
  });

  server.on("/api/nudge", HTTP_POST, []() {
    if (server.hasArg("steps")) {
      int32_t s = constrain(server.arg("steps").toInt(), -2000, 2000);
      nudgeFullSteps(s);
    }
    sendStatusJson();
  });

  server.on("/api/calibrate", HTTP_POST, []() {
    if (server.hasArg("set")) {
      String s = server.arg("set");
      if (s == "closed") { pos16 = 0; target16 = 0; wasInterrupted = false; savePosToNvs(false); }
      if (s == "open")   { pos16 = maxPos16(); target16 = pos16; wasInterrupted = false; savePosToNvs(false); }
    }
    sendStatusJson();
  });

  server.on("/api/config", HTTP_POST, []() {
    if (server.hasArg("fullSteps")) cfg.fullSteps   = constrain(server.arg("fullSteps").toInt(), 10, 20000);
    if (server.hasArg("microstep")) {
      int m = server.arg("microstep").toInt();
      if (m == 1 || m == 2 || m == 4 || m == 8 || m == 16) cfg.microstep = (uint8_t)m;
    }
    if (server.hasArg("delayUs"))   cfg.stepDelayUs = constrain(server.arg("delayUs").toInt(), 150, 5000);
    if (server.hasArg("invertDir")) cfg.invertDir   = (server.arg("invertDir") == "1" || server.arg("invertDir") == "true");
    pos16 = constrain(pos16, (int32_t)0, maxPos16());
    target16 = pos16;
    applyMicrostepping();
    saveConfigToNvs();
    savePosToNvs(false);
    sendStatusJson();
  });

  server.on("/api/wifi", HTTP_POST, []() {
    if (server.hasArg("ssid") && server.arg("ssid").length() > 0) {
      saveWifiToNvs(server.arg("ssid"), server.arg("pass"));
      server.send(200, "application/json", "{\"ok\":true,\"rebooting\":true}");
      delay(400);
      ESP.restart();
    } else {
      server.send(400, "application/json", "{\"error\":\"missing ssid\"}");
    }
  });

  // OTA Update
  server.on("/update", HTTP_GET, []() { server.send_P(200, "text/html", UPDATE_HTML); });
  server.on("/update", HTTP_POST,
    []() {
      bool ok = !Update.hasError();
      server.send(200, "text/plain", ok ? "Update OK! Rebooting..." : "Update FAILED");
      delay(400);
      if (ok) ESP.restart();
    },
    []() {
      HTTPUpload& upload = server.upload();
      if (upload.status == UPLOAD_FILE_START) {
        stopMove();
        Update.begin(UPDATE_SIZE_UNKNOWN);
      } else if (upload.status == UPLOAD_FILE_WRITE) {
        Update.write(upload.buf, upload.currentSize);
      } else if (upload.status == UPLOAD_FILE_END) {
        Update.end(true);
      }
    });

  server.begin();
}

// ======================== WI-FI SETUP ========================
void startApFallback() {
  apMode = true;
  if (wifiSsid.length() > 0) {
    // Keep STA active alongside AP so we can keep retrying home Wi-Fi in the background
    WiFi.mode(WIFI_AP_STA);
    WiFi.setTxPower(WIFI_POWER_15dBm);
    WiFi.softAP(AP_SSID);
    WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  } else {
    WiFi.mode(WIFI_AP);
    WiFi.setTxPower(WIFI_POWER_15dBm);
    WiFi.softAP(AP_SSID);
  }
  Serial.printf("[WIFI] AP fallback active: SSID='%s' IP=%s\n", AP_SSID, WiFi.softAPIP().toString().c_str());
}

void onWifiConnected() {
  apMode = false;
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_15dBm);
  Serial.printf("[WIFI] Connected! IP=%s  URL=http://%s.local (RSSI=%d)\n",
                WiFi.localIP().toString().c_str(), MDNS_HOSTNAME, WiFi.RSSI());
  MDNS.end();
  if (MDNS.begin(MDNS_HOSTNAME)) {
    MDNS.addService("http", "tcp", 80);
  }
}

void setupWifi() {
  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
      lastDiscReason = info.wifi_sta_disconnected.reason;
    }
  });
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);

  if (wifiSsid.length() == 0) {
    startApFallback();
    return;
  }
  apMode = false;
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_15dBm);  // Reduce peak TX current burst on buck converter
  WiFi.setHostname(MDNS_HOSTNAME);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  Serial.printf("[WIFI] Connecting to '%s'", wifiSsid.c_str());

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(250);
    Serial.print(".");
    updateRelayInput();  // Keep RF remote responsive even during Wi-Fi connect
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    onWifiConnected();
  } else {
    Serial.printf("[WIFI] Connect timed out (reason=%u) -> AP_STA fallback (will keep retrying)\n", lastDiscReason);
    startApFallback();
  }
}

// ======================== USB SERIAL CLI ========================
void handleSerialCli() {
  if (!Serial.available()) return;
  String line = Serial.readStringUntil('\n');
  line.trim();
  if (line.length() == 0) return;

  if (line == "status") {
    Serial.printf("state=%s pct=%d%% pos16=%ld/%ld microstep=1/%u delayUs=%u invert=%d interrupted=%d wifi=%s ip=%s\n",
                  currentStateStr(), currentPercent(), (long)pos16, (long)maxPos16(),
                  cfg.microstep, cfg.stepDelayUs, cfg.invertDir ? 1 : 0, wasInterrupted ? 1 : 0,
                  apMode ? AP_SSID : wifiSsid.c_str(),
                  (apMode ? WiFi.softAPIP() : WiFi.localIP()).toString().c_str());
  } else if (line == "open") {
    startMoveTo(maxPos16());
  } else if (line == "close") {
    startMoveTo(0);
  } else if (line == "toggle") {
    toggleBlinds();
  } else if (line == "stop") {
    stopMove();
  } else if (line.startsWith("microstep ")) {
    int m = line.substring(10).toInt();
    if (m == 1 || m == 2 || m == 4 || m == 8 || m == 16) {
      cfg.microstep = (uint8_t)m;
      applyMicrostepping();
      saveConfigToNvs();
      Serial.printf("Microstep set to 1/%u\n", cfg.microstep);
    }
  } else if (line.startsWith("steps ")) {
    cfg.fullSteps = constrain(line.substring(6).toInt(), 10, 20000);
    pos16 = constrain(pos16, (int32_t)0, maxPos16());
    saveConfigToNvs();
    savePosToNvs(false);
    Serial.printf("Full steps set to %ld\n", (long)cfg.fullSteps);
  } else if (line.startsWith("wifi ")) {
    int sp = line.indexOf(' ', 5);
    if (sp > 5) {
      String s = line.substring(5, sp);
      String p = line.substring(sp + 1);
      saveWifiToNvs(s, p);
      Serial.printf("Saved Wi-Fi '%s', rebooting...\n", s.c_str());
      delay(300);
      ESP.restart();
    } else {
      Serial.println("Usage: wifi <SSID> <PASSWORD>");
    }
  } else {
    Serial.println("Commands: status | open | close | toggle | stop | microstep <1|2|4|8|16> | steps <N> | wifi <SSID> <PASS>");
  }
}

// ======================== SETUP & LOOP ========================
void setup() {
  Serial.begin(115200);
  delay(200);

  pinMode(PIN_LED, OUTPUT);
  pinMode(PIN_MS1, OUTPUT);
  pinMode(PIN_MS2, OUTPUT);
  pinMode(PIN_MS3, OUTPUT);
  pinMode(PIN_ENABLE, OUTPUT);
  pinMode(PIN_SLEEP, OUTPUT);
  pinMode(PIN_STEP, OUTPUT);
  pinMode(PIN_DIR, OUTPUT);
  pinMode(PIN_RELAY, INPUT);  // External pull-down resistor (S4) installed in hardware

  driverSleepAndDisable();
  digitalWrite(PIN_STEP, LOW);

  loadFromNvs();
  applyMicrostepping();

  lastRelayRaw = (digitalRead(PIN_RELAY) == HIGH);
  relayStable  = lastRelayRaw;

  Serial.println("\n=== Blinds Closer v2.0 (ESP32-S2) ===");
  Serial.printf("Restored state: %s (%d%%, pos16=%ld/%ld, 1/%u microstep, interrupted=%s)\n",
                currentStateStr(), currentPercent(), (long)pos16, (long)maxPos16(),
                cfg.microstep, wasInterrupted ? "YES" : "no");

  setupWifi();
  setupWebServer();
}

void loop() {
  updateMotion();
  updateRelayInput();

  // While actively stepping, service HTTP/Serial at ~25 ms intervals to keep pulses jitter-free
  static uint32_t lastSvcMs = 0;
  uint32_t nowMs = millis();
  if (!isMoving || (nowMs - lastSvcMs >= 25)) {
    lastSvcMs = nowMs;
    server.handleClient();
    handleSerialCli();
  }

  // Background Wi-Fi monitor: transition out of AP_STA as soon as STA connects, or retry every 20s
  if (wifiSsid.length() > 0) {
    if (apMode && WiFi.status() == WL_CONNECTED) {
      onWifiConnected();
    } else if (WiFi.status() != WL_CONNECTED && (nowMs - lastWifiRetryMs >= 20000)) {
      lastWifiRetryMs = nowMs;
      Serial.printf("[WIFI] Retrying '%s' (last reason=%u)...\n", wifiSsid.c_str(), lastDiscReason);
      WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
    }
  }
}
