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
<html lang=en>
<head>
<meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1,viewport-fit=cover">
<title>BLINDS terminal</title>
<style>:root{--g:1px solid #3c3c3c}*{box-sizing:border-box;margin:0;padding:0;-webkit-tap-highlight-color:transparent}body{background:#0c0c0c;color:#ccc;font:14px/1.5 Consolas,'Cascadia Mono',ui-monospace,SFMono-Regular,monospace}button,input{font:inherit;color:inherit;background:#0c0c0c;border:0;outline:0;border-radius:0}a{color:inherit;text-decoration:none}b{font-weight:400}em{font-style:normal;padding:3px 7px;touch-action:manipulation}.a{display:grid;grid-template-columns:1fr minmax(360px,46ch);min-height:540px}.L,.st,.R,#rs,.sub,.si,.r,.r>div,#sb,.wf,.wa,.tl{display:flex}.L,.st,.R,#rs,.sub,.si{flex-direction:column}.st,#al,.r,.r>div,#sb,.wf{align-items:center}.L{padding:20px 18px 16px 24px}.st{flex:1;justify-content:center;gap:10px;min-height:240px}#cv,.r{user-select:none;-webkit-user-select:none}#cv{width:100%;max-width:440px;aspect-ratio:6/5;cursor:ew-resize;touch-action:none}.wh,.tl,.hp,#hs,#hm,em,.wf span,.in{color:#808080}.wh,.tl,.hp,.in{font-size:12px}.wh{text-align:center}#al{display:none;background:#ccc;color:#0c0c0c;padding:4px 8px;margin-bottom:10px;font-size:13px;justify-content:space-between;gap:8px}#al.on,.sub.on{display:flex}#al button{background:#0c0c0c;color:#ccc;padding:2px 8px}.sw,.hp{padding-top:10px;border-top:var(--g)}#sc{display:grid;grid-template-columns:repeat(32,1fr);gap:3px;height:40px;align-items:end;margin-bottom:8px}#sc i{background:#3c3c3c;min-height:2px}#sc i.on{background:#ccc}#sc i.tg{background:#808080}.tl{flex-wrap:wrap;justify-content:space-between;gap:6px 14px}.tl b,#hm.lv,em:hover,.r>b:hover{color:#ccc}.R{padding:20px 22px 18px 28px;border-left:var(--g)}.hd{margin-bottom:16px}#hs,#hm{font-size:13px;min-height:1.5em}.r{position:relative;min-height:30px;padding:2px 0}.r.g{margin-top:10px}.r::before{content:">";position:absolute;left:-1.6ch;visibility:hidden}.r.sel::before{visibility:visible}em,.r>b{white-space:nowrap}em,.r>b,.r.tg,#al button{cursor:pointer}.r>b{width:13.5ch;flex:0 0 13.5ch;padding:3px 6px;margin-left:-6px}.r>div{flex:1;flex-wrap:wrap;gap:6px 8px}#rP>div{flex-wrap:nowrap}.r.tg>b{width:auto;flex:1 1 auto}.r.tg>div{flex:0 0 auto}.lit,em.lit,.lit:hover{background:#ccc;color:#0c0c0c}em.off{color:#3c3c3c}#sb{flex:1;min-width:9ch;height:36px;position:relative;cursor:ew-resize;touch-action:none}#sb i{width:100%;height:1px;background:#ccc}#sb b{position:absolute;left:0;height:8px;background:#ccc;pointer-events:none}#sv{width:4.5ch;flex:0 0 4.5ch;text-align:right}.nu,.wf input{border-bottom:var(--g);padding:2px 3px}.nu:focus,.wf input:focus{border-bottom-color:#ccc}.nu{width:7.5ch;text-align:right;-moz-appearance:textfield}.nu::-webkit-inner-spin-button,.nu::-webkit-outer-spin-button{-webkit-appearance:none}.sub{display:none;margin:4px 0 8px 1ch;padding:6px 0 6px 1.6ch;border-left:var(--g);gap:8px}.sub .r::before{left:-1.3ch}.sub .r>b{width:10.5ch;flex:0 0 10.5ch}.si{gap:2px}.in{line-height:1.4}.wf{gap:1ch}.wf span{width:5.5ch;flex:0 0 5.5ch}.wf input{flex:1;min-width:0;padding:3px 4px}.wa{gap:6px 8px;flex-wrap:wrap;margin-top:2px}.hp{margin-top:auto;padding-top:12px;line-height:1.5}#rs{margin-bottom:16px}@media(max-width:780px){.a{grid-template-columns:1fr;min-height:0}.L{padding:14px 14px 12px}.st{min-height:190px}#cv{max-width:360px}.R{border:0;border-top:var(--g);padding:14px 14px 22px 24px}.r{min-height:44px}.r>b{width:13ch;flex:0 0 13ch}.sub .r>b{width:9.5ch;flex:0 0 9.5ch}em{padding:6px 10px}#al button{padding:6px 10px}.nu,.wf input{font-size:16px;min-height:36px}}</style>
</head>
<body>
<div class=a>
<section class=L>
<div id=al><span>! power lost mid-move - recovered saved pos - nudge &amp; calibrate</span><button id=aO>ok</button></div>
<div class=st><canvas id=cv width=360 height=300></canvas><div class=wh>drag window horizontally - 0% closed -&gt; 100% open</div></div>
<div class=sw><div id=sc></div><div class=tl><span>steps <b id=ts></b> (<b id=tm></b>)</span><span>wifi <b id=tr></b></span><span>up <b id=tu></b></span></div></div>
</section>
<aside class=R>
<header class=hd><div>BLINDS terminal</div><div id=hs></div><div id=hm></div></header>
<div id=rs>
<div class=r id=rO><b data-a=o>[o] open</b><div><em id=bO data-a=o>100%</em></div></div>
<div class=r id=rC><b data-a=c>[c] close</b><div><em id=bC data-a=c>0%</em></div></div>
<div class=r id=rT><b data-a=t>[t] toggle</b><div><em data-a=t>flip</em></div></div>
<div class=r id=rX><b data-a=x>[x] stop</b><div><em id=bX class=off data-a=x>halt</em></div></div>
<div class="r g" id=rP><b>[p] position</b><div><span id=sb><i></i><b id=sf></b></span><span id=sv></span></div></div>
<div class="r g tg" id=rZ data-a=z><b data-a=z>[z] calibration</b><div><em id=zB data-a=z>+</em></div></div>
<div id=zb class=sub>
<div class=si><div class=r id=rN><b>nudge</b><div id=no></div></div><div class=in>steps motor without changing limits - line up slats before marking 0% or 100%</div></div>
<div class=si><div class=r id=rG><b>origin</b><div><em data-z=closed>set-closed</em><em data-z=open>set-open</em></div></div><div class=in>saves current slat position as 0% or 100% in flash (kept across power loss)</div></div>
<div class=si><div class=r id=rM><b data-a=m>microstep</b><div id=mo></div></div><div class=in>1/1 full-step = max torque (default) - higher is quieter with less torque</div></div>
<div class=si><div class=r id=rS><b data-a=s>steps</b><div><input id=iS class=nu type=number value=850><em id=bS data-a=ss>save</em></div></div><div class=in>total full steps from closed to open (default 850)</div></div>
<div class=si><div class=r id=rU><b data-a=u>delay us</b><div><input id=iU class=nu type=number value=2000><em id=bU data-a=su>save</em></div></div><div class=in>us per step (2000 = 500 Hz) - lower is faster, higher has more torque</div></div>
<div class=si><div class=r id=rD><b data-a=d>direction</b><div id=do><em data-d=0>normal</em><em data-d=1>inverted</em></div></div><div class=in>reverses open/close spin in software without rewiring</div></div>
</div>
<div class="r tg" id=rW data-a=w><b data-a=w>[w] wifi &amp; firmware</b><div><em id=wB data-a=w>+</em></div></div>
<div id=wb class=sub>
<div class=in>2.4 GHz Wi-Fi only - falls back to Blinds-Setup AP if router is unreachable</div>
<div class=wf><span>ssid</span><input id=wS placeholder="2.4GHz ssid"></div>
<div class=wf><span>pass</span><input id=wP type=password placeholder=password></div>
<div class=wa><em class=lit data-a=sw>save &amp; reboot</em><em data-a=w>cancel</em></div>
<div class=si><div class="r g" id=rF><b data-a=f>firmware</b><div><a id=ota href=/update><em>ota /update</em></a></div></div><div class=in>upload compiled .bin over Wi-Fi without USB</div></div>
</div>
</div>
<footer class=hp>o/c/t/space: move/stop - x: halt<br>z: calibration - w: wifi &amp; ota<br>drag window or position bar to jump</footer>
</aside>
</div>
<script>
const D=document,$=i=>D.getElementById(i),Q=s=>D.querySelectorAll(s),T=(e,c,v)=>{const l=(typeof e=='string'?$(e):e).classList;return v===undefined?l.toggle(c):l.toggle(c,v)},tx=(i,v)=>$(i).textContent=v,C=['#0c0c0c','#ccc','#808080','#3c3c3c','#181818','#242424'],MS=[1,2,4,8,16],BN=32,rd=Math.round,mx=Math.max,mn=Math.min,cl=(v,a,b)=>mx(a,mn(b,v)),US=o=>new URLSearchParams(o),PD=e=>e.preventDefault();
let S={state:'closed',percent:0,pos16:0,maxPos16:13600,fullSteps:850,microstep:1,stepDelayUs:2000,invertDir:0,moving:0,interrupted:0,apMode:0,ip:'192.168.0.187',rssi:-51,uptimeSec:4321},demo=location.protocol=='file:',dtgt=0,dtmr=0,cur=null,sync=0,drag=null,msg='',mt=0,alOff=0;
const br=[],cv=$('cv'),X=cv.getContext('2d'),dpr=mn(2,devicePixelRatio||1);cv.width=360*dpr;cv.height=300*dpr;X.scale(dpr,dpr);
for(let i=0;i<BN;i++){const b=D.createElement('i');b.style.height=(18+rd(i/31*82))+'%';$('sc').appendChild(b);br.push(b)}
$('no').innerHTML=[-50,-10,10,50].map(n=>`<em data-n=${n}>${n>0?'+':''}${n}</em>`).join('');$('mo').innerHTML=MS.map(m=>`<em data-m=${m}>1/${m}</em>`).join('');
const allR=[...Q('#rs .r')],visR=()=>allR.filter(r=>r.offsetParent!==null),selEl=e=>{const r=typeof e=='string'?$(e):e;if(!r||!r.offsetParent)return;cur=r;allR.forEach(x=>T(x,'sel',x==r))},stepR=d=>{const v=visR();if(!v.length)return;const i=mx(0,v.indexOf(cur));selEl(v[(i+d+v.length)%v.length])},flEl=e=>{let r=typeof e=='string'?$(e):e;if(!r)return;if(!r.offsetParent)r=r.closest('#wb')?$('rW'):$('rZ');selEl(r);const l=r.firstChild;T(l,'lit',1);clearTimeout(l._t);l._t=setTimeout(()=>T(l,'lit',0),150)},say=t=>{msg=t;clearTimeout(mt);mt=setTimeout(()=>{msg='';R()},2400);R()},upF=s=>[s/3600|0,(s%3600)/60|0,s%60].map(n=>('0'+mx(0,n)).slice(-2)).join(':'),F=(c,x,y,w,h)=>{X.fillStyle=C[c];X.fillRect(x,y,w,h)},K=(c,x,y,w,h)=>{X.strokeStyle=C[c];X.strokeRect(x,y,w,h)},TX=(t,x,y,c=2,al='left')=>{X.fillStyle=C[c];X.textAlign=al;X.fillText(t,x,y)},L=(c,a,d=[])=>{X.strokeStyle=C[c];X.setLineDash(d);X.beginPath();for(let i=0;i<a.length;i+=4){X.moveTo(a[i],a[i+1]);X.lineTo(a[i+2],a[i+3])}X.stroke();X.setLineDash([])};
function draw(p,dr){p=cl(p,0,100);const f=p/100,P=24,W=mx(2,(P+1.5)*(1-.92*f)),kx=36+f*288,rad=f*1.5708,dx=Math.cos(rad)*4.5,dy=Math.sin(rad)*4.5,gap=mx(0,P-W);X.lineWidth=1;X.font='10px Consolas,monospace';F(0,0,0,360,300);K(2,24.5,12.5,311,224);K(3,30.5,18.5,299,212);if(gap>2){const gw=mx(1,rd((gap-2)*.6));for(let i=0;i<=12;i++){const gx=36+i*P,xl=mx(36,rd(gx-gw/2)),xr=mn(324,rd(gx+gw/2));if(xr>xl)F(f>.55?5:4,xl,40,xr-xl,186)}}K(3,36.5,40.5,287,185);L(3,[180.5,40,180.5,226,36,133.5,324,133.5]);L(3,[108.5,40,108.5,226,252.5,40,252.5,226],[2,4]);for(let i=0;i<12;i++){const cx=36+P*(i+.5),xl=mx(36,cx-W/2),xr=mn(324,cx+W/2),sw=mx(2,xr-xl);L(f>.7?1:2,[rd(cx)+.5,39,rd(cx)+.5,43]);if(f>.85){F(1,rd(cx-sw/2),43,rd(sw),181)}else{if(i&&f<.15)F(0,rd(xl)-1,43,1,181);F(4,xl,43,sw,181);F(5,xl+1,44,mx(1,rd(sw*(.35+.35*f))),179);L(3,[xl,43.5,xr,43.5,xl,223.5,xr,223.5]);L(f>.55?1:2,[rd(xl)+.5,43,rd(xl)+.5,224]);L(2,[rd(xr)-.5,43,rd(xr)-.5,224])}}L(3,[48,217.5,312,217.5],[2,4]);F(0,34,20,292,19);K(1,34.5,20.5,291,18);F(S.moving?1:2,40,27.5,4,4);TX(S.moving?`${S.state.toUpperCase()} ${rd(p)}%`:`SLAT ${rd(f*90)} DEG`,50,33,S.moving?1:2);L(3,[274.5,23,274.5,36]);X.lineWidth=1.5;L(1,[288,300,312].flatMap(cx=>[cx-dx,29.5+dy,cx+dx,29.5-dy]));X.lineWidth=1;F(1,18,236,324,2);F(3,24,240,312,1);L(2,[36,266.5,324,266.5,36.5,261,36.5,272,324.5,261,324.5,272]);L(3,[180.5,263,180.5,270]);F(1,36,265,kx-36,3);if(dr){const bx=cl(kx,58,302);L(2,[rd(kx)+.5,40,rd(kx)+.5,266],[3,3]);F(1,bx-22,244,44,15);TX(rd(p)+'%',bx,255,0,'center')}F(1,kx-5,261.5,10,10);TX('0%',36,288,2,'left');TX('50%',180,288,3,'center');TX('100%',324,288,2,'right')}
function R(){const {state:st,pos16,maxPos16,fullSteps:fs,microstep:ms,stepDelayUs:du,invertDir:id,moving:mv,interrupted:ir,apMode:ap,ip,rssi,uptimeSec:up}=S,p=drag??S.percent,cs=rd(pos16/16),ln=rd(p/100*BN),tn=demo&&mv?rd(dtgt/mx(1,maxPos16)*BN):-1;draw(p,drag!=null);br.forEach((b,i)=>b.className=i<ln?'on':i==tn?'tg':'');tx('ts',`${cs} / ${fs}`);tx('tm','1/'+ms);tx('tr',ap?'AP mode':rssi+' dBm');tx('tu',upF(up|0));T('al','on',!!ir&&!alOff);tx('hs',(ap?'ap ':'')+ip+(ap?'':` - ${rssi} dBm`)+(demo?' - demo':''));tx('hm',msg||`${st} - ${S.percent}% - ${cs}/${fs} steps`);T('hm','lv',!!msg||mv);T('bO','lit',/^open/.test(st));T('bC','lit',/^clos/.test(st));T('bX','lit',!!mv);T('bX','off',!mv);$('sf').style.width=p+'%';tx('sv',rd(p)+'%');Q('#mo em').forEach(e=>T(e,'lit',+e.dataset.m==+ms));Q('#do em').forEach(e=>T(e,'lit',(e.dataset.d=='1')==!!id));[['iS','bS',fs],['iU','bU',du]].forEach(([i,b,v])=>{if(!sync||D.activeElement!=$(i)){$(i).value=v;T(b,'lit',0)}});sync=1}
const dStop=()=>{clearInterval(dtmr);S.moving=0},dUp=()=>{S.maxPos16=S.fullSteps*16;S.pos16=cl(S.pos16,0,S.maxPos16);S.percent=S.maxPos16?rd(S.pos16*100/S.maxPos16):0;S.state=S.moving?(dtgt>S.pos16?'opening':'closing'):S.percent<=1?'closed':S.percent>=99?'open':'partial'};
function dGo(t){t=cl(rd(t),0,S.maxPos16);dStop();if(t==S.pos16){dUp();return R()}dtgt=t;S.moving=1;S.interrupted=0;dUp();R();const st=mx(16,rd(S.maxPos16/42));dtmr=setInterval(()=>{const d=dtgt-S.pos16;if(Math.abs(d)<=st){S.pos16=dtgt;dStop()}else S.pos16+=d>0?st:-st;dUp();R()},40)}
function dRun(u,b){const [p,qs]=u.split('?'),q=US(qs||''),m=S.maxPos16;({open:()=>dGo(m),close:()=>dGo(0),toggle:()=>S.moving?(dStop(),dUp()):dGo(S.pos16>=m/2?0:m),stop:()=>{dStop();dUp()},goto:()=>dGo(cl(+q.get('percent')||0,0,100)*m/100),nudge:()=>dGo(S.pos16+(+q.get('steps')||0)*16),calibrate:()=>{dStop();S.interrupted=0;S.pos16=q.get('set')=='open'?m:0;dUp()},config:()=>{if(b){let v;if(v=b.get('fullSteps'))S.fullSteps=cl(+v||850,10,20000);if(v=b.get('microstep'))S.microstep=+v||1;if(v=b.get('delayUs'))S.stepDelayUs=cl(+v||2000,150,5000);if(b.has('invertDir'))S.invertDir=b.get('invertDir')=='1';dUp()}},wifi:()=>say('demo: wifi saved -> rebooting')})[p]?.();R()}
async function api(u,b){if(demo)return dRun(u,b);try{const r=await fetch('/api/'+u,{method:'POST',body:b});if(r.ok&&u!='wifi'){S=await r.json();R()}}catch(e){demo=1;dRun(u,b)}}
const tgSub=(box,btn,row,force)=>{const o=T(box,'on',force);tx(btn,o?'-':'+');T(btn,'lit',o);selEl(row);return o},cfg=(o,m)=>api('config',US(o)).then(()=>m&&say(m)),mv=(id,u)=>{flEl(id);api(u)},fo=(id,inp)=>{tgSub('zb','zB','rZ',true);selEl(id);$(inp).focus();$(inp).select()},sv=(id,inp,k,lo,hi,df,lb)=>{flEl(id);const v=cl(+$(inp).value||df,lo,hi);cfg({[k]:v},lb+v);$(inp).blur()},setM=n=>{flEl('rM');cfg({microstep:n},'microstep 1/'+n)},setD=v=>{flEl('rD');cfg({invertDir:v},'direction '+(+v?'inverted':'normal'))},setP=p=>{flEl('rP');api('goto?percent='+p);say('goto '+p+'%')},ndg=n=>{flEl('rN');api('nudge?steps='+n);say('nudge '+(+n>0?'+':'')+n)};
async function poll(){if(demo){S.uptimeSec++;return R()}try{const r=await fetch('/api/status',{cache:'no-store'});if(!r.ok)throw 0;S=await r.json();R()}catch(e){demo=1;dUp();R()}}
const A={o:()=>mv('rO','open'),c:()=>mv('rC','close'),t:()=>mv('rT','toggle'),x:()=>mv('rX','stop'),z:()=>tgSub('zb','zB','rZ'),m:()=>setM(MS[(MS.indexOf(+S.microstep)+1)%MS.length]),s:()=>fo('rS','iS'),u:()=>fo('rU','iU'),ss:()=>sv('rS','iS','fullSteps',10,20000,850,'steps = '),su:()=>sv('rU','iU','delayUs',150,5000,2000,'delay us = '),d:()=>setD(S.invertDir?0:1),w:kb=>{const o=tgSub('wb','wB','rW');if(o&&kb)$('wS').focus()},sw:()=>{const s=$('wS').value.trim(),p=$('wP').value;if(!s){say('enter wifi ssid');return $('wS').focus()}flEl('rW');api('wifi',US({ssid:s,pass:p}));if(!demo)say('wifi saved - rebooting...');tgSub('wb','wB','rW',false)},f:()=>{flEl('rF');if(demo)say('ota update at /update on esp32');else location.href='/update'}};
$('aO').onclick=()=>{alOff=1;T('al','on',0)};
$('rs').onclick=e=>{const t=e.target,rw=t.closest('.r'),el=t.closest('[data-a],[data-n],[data-z],[data-m],[data-d]');if(rw)selEl(rw);if(!el)return;const d=el.dataset;if(d.a&&A[d.a])return A[d.a](0);if(d.n)ndg(d.n);else if(d.z){flEl('rG');api('calibrate?set='+d.z);say('marked '+d.z)}else if(d.m)setM(d.m);else if(d.d)setD(d.d)};
$('ota').onclick=e=>{if(demo){PD(e);A.f()}};
[['iS','bS','fullSteps'],['iU','bU','stepDelayUs']].forEach(([i,b,k])=>$(i).oninput=()=>T(b,'lit',+$(i).value!=S[k]));
[['iS',A.ss,t=>t.blur()],['iU',A.su,t=>t.blur()],['wS',()=>$('wP').focus(),()=>tgSub('wb','wB','rW',false)],['wP',A.sw,()=>tgSub('wb','wB','rW',false)]].forEach(([i,en,es])=>$(i).onkeydown=e=>{if(e.key=='Enter')en();if(e.key=='Escape')es(e.target)});
const gb=e=>e.getBoundingClientRect(),dragOn=(el,fn)=>{let on=0;const mv=e=>{if(on){drag=cl(rd(fn(e)),0,100);R()}};el.onpointerdown=e=>{on=1;el.setPointerCapture(e.pointerId);selEl('rP');mv(e)};el.onpointermove=mv;el.onpointerup=()=>{if(on){on=0;const p=drag;drag=null;setP(p)}};el.onpointercancel=()=>{on=0;drag=null;R()}};
dragOn($('sb'),e=>{const r=gb($('sb'));return(e.clientX-r.left)/r.width*100});dragOn(cv,e=>{const r=gb(cv),l=r.left+r.width*.1,ri=r.left+r.width*.9;return(e.clientX-l)/(ri-l)*100});
D.onkeydown=e=>{if(e.target.tagName=='INPUT'||e.ctrlKey||e.metaKey||e.altKey)return;const ek=e.key,k=ek.toLowerCase();if(k.length==1){if('octxzmdf'.includes(k))return A[k]();if('suw'.includes(k)){PD(e);return A[k](1)}if(k=='p')return selEl('rP')}if(e.code=='Space'){PD(e);S.moving?A.x():A.t()}else if(/Up|Down/.test(ek)){PD(e);stepR(ek=='ArrowDown'?1:-1)}else if(/Left|Right|^[-+=]$/.test(ek)){PD(e);const d=/Right|[+=]/.test(ek)?1:-1;if(cur==$('rP'))setP(cl(S.percent+d*5,0,100));else if(cur==$('rM'))setM(MS[cl(MS.indexOf(+S.microstep)+d,0,MS.length-1)]);else if(cur==$('rD'))setD(d>0?1:0);else ndg(d*10)}else if(ek=='Enter'){PD(e);const a=cur&&(cur.dataset.a||cur.firstChild.dataset.a);if(a&&A[a])A[a](1)}};
selEl('rP');R();poll();setInterval(poll,1000);
</script>
</body>
</html>)HTML";

static const char UPDATE_HTML[] PROGMEM = R"HTML(<!DOCTYPE html><html lang=en><head><meta charset=utf-8><meta name=viewport content="width=device-width,initial-scale=1"><title>BLINDS ota</title>
<style>*{box-sizing:border-box;margin:0;padding:0}body{background:#0c0c0c;color:#ccc;font:14px/1.6 Consolas,ui-monospace,monospace;padding:24px;max-width:460px;margin:0 auto}h2{font-weight:400;margin-bottom:6px}.dim{color:#808080;font-size:13px;margin-bottom:16px}input,button{font:inherit;width:100%;padding:8px;margin-top:10px;border:1px solid #3c3c3c;background:#0c0c0c;color:#ccc;border-radius:0}button{background:#ccc;color:#0c0c0c;cursor:pointer;border:0}a{color:#808080;display:inline-block;margin-top:16px;text-decoration:none}a:hover{color:#ccc}</style></head>
<body><h2>BLINDS firmware ota</h2><div class=dim>upload compiled blinds_closer.ino.bin</div>
<form method=POST action=/update enctype=multipart/form-data><input type=file name=firmware accept=.bin required><button type=submit>[ upload &amp; flash ]</button></form>
<a href=/>&lt;- back to BLINDS terminal</a></body></html>)HTML";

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
