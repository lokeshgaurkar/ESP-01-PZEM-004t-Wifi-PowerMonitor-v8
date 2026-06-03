#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <DNSServer.h>
#include <PZEM004Tv30.h>
#include <EEPROM.h>
#include <LittleFS.h>
#include <Updater.h>

// ===== Wi-Fi Access Point Feature =====
const char* default_ap_ssid = "PowerMonitor";
const char* default_ap_password = "11223344";
char ap_ssid[33] = {0};
char ap_password[65] = {0};
const char* hostname = "powermonitor";

// ===== HTTP + Captive Portal Feature =====
ESP8266WebServer server(80);
DNSServer dnsServer;

// ===== PZEM Energy Meter Feature =====
PZEM004Tv30 pzem(Serial);

float voltage, current, power, pf, freq;
double energy_kwh = 0;
double energy_offset_kwh = 0;
bool energyReadingValid = false;

unsigned long lastSave = 0;
unsigned long lastReadMs = 0;

unsigned long perfLastSampleMs = 0;
unsigned long perfLastLoopUs = 0;
unsigned long perfBusyUsAcc = 0;
unsigned long perfTotalUsAcc = 0;
float cpuLoadPct = 0;
uint32_t heapBootBytes = 0;

#define EEPROM_SIZE 512
#define ENERGY_ADDR 0
#define TARIFF_ADDR 32
#define ENERGY_OFFSET_ADDR 80
#define LIVE_METER_ADDR 96
#define WIFI_CFG_ADDR 160
#define USAGE_LOG_ADDR 300
#define WIFI_CFG_MAGIC 0x504D5746UL
#define USAGE_LOG_MAGIC 0x504D5533UL
#define LIVE_METER_MAGIC 0x504D4D52UL
#define USAGE_DAY_MS 86400000UL

// ===== Billing Calculator Feature =====
struct Tariff {
  float meter;
  float ship;
  float tax;
  float r1;
  float r2;
  float r3;
};

Tariff tariff;
struct WiFiConfig {
  uint32_t magic;
  char ssid[33];
  char password[65];
};

WiFiConfig wifiCfg;

struct LiveMeterConfig {
  uint32_t magic;
  double syncedReading;
  double syncedEnergy;
};

LiveMeterConfig liveMeterCfg;

struct UsageLog {
  uint32_t magic;
  double currentStartEnergy;
  float days[3];
  unsigned long currentStartMs;
  uint32_t currentDayKey;
};

UsageLog usageLog;
bool usageClockSynced = false;
unsigned long usageNextMidnightMs = 0;

// Smoothing factor for displayed live values (0..1). Higher = faster response.
const float EMA_ALPHA = 0.75f;

// ===== Wi-Fi Credentials Storage Feature =====

bool isPrintableAscii(const char* s) {
  if (!s) return false;
  while (*s) {
    if ((unsigned char)(*s) < 32 || (unsigned char)(*s) > 126) return false;
    s++;
  }
  return true;
}

void loadWiFiConfig() {
  memset(&wifiCfg, 0, sizeof(wifiCfg));
  EEPROM.get(WIFI_CFG_ADDR, wifiCfg);

  bool valid = (wifiCfg.magic == WIFI_CFG_MAGIC) &&
               (strlen(wifiCfg.ssid) >= 1) &&
               (strlen(wifiCfg.ssid) <= 32) &&
               (strlen(wifiCfg.password) >= 8) &&
               (strlen(wifiCfg.password) <= 64) &&
               isPrintableAscii(wifiCfg.ssid) &&
               isPrintableAscii(wifiCfg.password);

  if (!valid) {
    strncpy(ap_ssid, default_ap_ssid, sizeof(ap_ssid) - 1);
    strncpy(ap_password, default_ap_password, sizeof(ap_password) - 1);
    return;
  }

  strncpy(ap_ssid, wifiCfg.ssid, sizeof(ap_ssid) - 1);
  strncpy(ap_password, wifiCfg.password, sizeof(ap_password) - 1);
}

void saveWiFiConfig(const String& ssid, const String& pass) {
  memset(&wifiCfg, 0, sizeof(wifiCfg));
  wifiCfg.magic = WIFI_CFG_MAGIC;
  ssid.toCharArray(wifiCfg.ssid, sizeof(wifiCfg.ssid));
  pass.toCharArray(wifiCfg.password, sizeof(wifiCfg.password));
  EEPROM.put(WIFI_CFG_ADDR, wifiCfg);
  EEPROM.commit();
}

bool validLiveMeterValue(double value) {
  return !isnan(value) && !isinf(value) && value >= 0 && value < 1000000000.0;
}

bool liveMeterIsSynced() {
  return liveMeterCfg.magic == LIVE_METER_MAGIC &&
         validLiveMeterValue(liveMeterCfg.syncedReading) &&
         validLiveMeterValue(liveMeterCfg.syncedEnergy);
}

double liveMeterReading() {
  if (!liveMeterIsSynced()) return 0;

  double usageSinceSync = energy_kwh - liveMeterCfg.syncedEnergy;
  if (usageSinceSync < 0) usageSinceSync = 0;
  return liveMeterCfg.syncedReading + usageSinceSync;
}

void saveLiveMeterReading(double reading) {
  liveMeterCfg.magic = LIVE_METER_MAGIC;
  liveMeterCfg.syncedReading = reading;
  liveMeterCfg.syncedEnergy = energy_kwh;
  EEPROM.put(LIVE_METER_ADDR, liveMeterCfg);
}

void loadLiveMeterReading() {
  memset(&liveMeterCfg, 0, sizeof(liveMeterCfg));
  EEPROM.get(LIVE_METER_ADDR, liveMeterCfg);
  if (!liveMeterIsSynced()) {
    memset(&liveMeterCfg, 0, sizeof(liveMeterCfg));
  }
}
// ===== Runtime Performance Monitoring Feature =====
void updatePerfStats(unsigned long loopStartUs) {
  unsigned long nowUs = micros();
  unsigned long busyUs = nowUs - loopStartUs;

  if (perfLastLoopUs != 0) {
    unsigned long periodUs = loopStartUs - perfLastLoopUs;
    if (periodUs > 0) {
      perfBusyUsAcc += busyUs;
      perfTotalUsAcc += periodUs;
    }
  }
  perfLastLoopUs = loopStartUs;

  unsigned long nowMs = millis();
  if ((unsigned long)(nowMs - perfLastSampleMs) >= 1000UL) {
    if (perfTotalUsAcc > 0) {
      float inst = (100.0f * (float)perfBusyUsAcc) / (float)perfTotalUsAcc;
      if (inst < 0) inst = 0;
      if (inst > 100) inst = 100;
      cpuLoadPct = (cpuLoadPct == 0) ? inst : (0.65f * cpuLoadPct + 0.35f * inst);
    }
    perfBusyUsAcc = 0;
    perfTotalUsAcc = 0;
    perfLastSampleMs = nowMs;
  }
}

// ===== 3-Day Energy Usage Log Feature =====
bool validUsageValue(float value) {
  return !isnan(value) && value >= 0 && value < 1000000.0f;
}

void saveUsageLog() {
  EEPROM.put(USAGE_LOG_ADDR, usageLog);
}

bool isLeapYear(uint16_t year) {
  return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

uint8_t daysInMonth(uint16_t year, uint8_t month) {
  static const uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (month == 2 && isLeapYear(year)) return 29;
  return days[month - 1];
}

bool validDayKey(uint32_t dayKey) {
  uint16_t year = dayKey / 10000UL;
  uint8_t month = (dayKey / 100UL) % 100UL;
  uint8_t day = dayKey % 100UL;
  return year >= 2024 && year <= 2099 &&
         month >= 1 && month <= 12 &&
         day >= 1 && day <= daysInMonth(year, month);
}

uint32_t nextDayKey(uint32_t dayKey) {
  uint16_t year = dayKey / 10000UL;
  uint8_t month = (dayKey / 100UL) % 100UL;
  uint8_t day = dayKey % 100UL;

  day++;
  if (day > daysInMonth(year, month)) {
    day = 1;
    month++;
    if (month > 12) {
      month = 1;
      year++;
    }
  }

  return (uint32_t)year * 10000UL + (uint32_t)month * 100UL + day;
}

long dayKeyToDayNumber(uint32_t dayKey) {
  int y = dayKey / 10000UL;
  int m = (dayKey / 100UL) % 100UL;
  int d = dayKey % 100UL;

  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097L + (long)doe;
}

void shiftUsageDays(float completedUsage) {
  if (!validUsageValue(completedUsage)) completedUsage = 0;

  usageLog.days[2] = usageLog.days[1];
  usageLog.days[1] = usageLog.days[0];
  usageLog.days[0] = completedUsage;
  usageLog.currentStartEnergy = energy_kwh;
  usageLog.currentStartMs = millis();
}

void resetUsageLog() {
  memset(&usageLog, 0, sizeof(usageLog));
  usageLog.magic = USAGE_LOG_MAGIC;
  usageLog.currentStartEnergy = energy_kwh;
  usageLog.currentStartMs = millis();
  saveUsageLog();
}

void loadUsageLog() {
  memset(&usageLog, 0, sizeof(usageLog));
  EEPROM.get(USAGE_LOG_ADDR, usageLog);

  bool valid = (usageLog.magic == USAGE_LOG_MAGIC) &&
               !isnan(usageLog.currentStartEnergy) &&
               usageLog.currentStartEnergy >= 0 &&
               (usageLog.currentDayKey == 0 || validDayKey(usageLog.currentDayKey));

  for (int i = 0; i < 3; i++) {
    valid = valid && validUsageValue(usageLog.days[i]);
  }

  if (!valid) {
    resetUsageLog();
    EEPROM.commit();
    return;
  }

  usageLog.currentStartMs = millis();
}

void armUsageClock(unsigned long msUntilMidnight) {
  usageClockSynced = true;
  usageNextMidnightMs = millis() + msUntilMidnight;
}

void syncUsageDay(uint32_t dayKey, unsigned long msUntilMidnight) {
  if (!validDayKey(dayKey)) return;

  if (usageLog.magic != USAGE_LOG_MAGIC) {
    resetUsageLog();
  }

  if (usageLog.currentDayKey == 0) {
    usageLog.currentDayKey = dayKey;
    usageLog.currentStartEnergy = energy_kwh;
    usageLog.currentStartMs = millis();
    armUsageClock(msUntilMidnight);
    saveUsageLog();
    EEPROM.commit();
    return;
  }

  long gap = dayKeyToDayNumber(dayKey) - dayKeyToDayNumber(usageLog.currentDayKey);
  if (gap == 0) {
    usageLog.currentStartMs = millis();
    armUsageClock(msUntilMidnight);
    saveUsageLog();
    EEPROM.commit();
    return;
  }

  if (gap < 0) {
    return;
  }

  if (!usageClockSynced || gap > 1) {
    // The meter total cannot be split reliably across unsynced calendar days.
    // Keep the dated history aligned, but never assign ambiguous usage to a day.
    for (long i = 0; i < gap && i < 3; i++) {
      shiftUsageDays(0);
    }
    usageLog.currentStartEnergy = energy_kwh;
    usageLog.currentDayKey = dayKey;
    armUsageClock(msUntilMidnight);
    saveUsageLog();
    EEPROM.commit();
    return;
  }

  float completed = (float)(energy_kwh - usageLog.currentStartEnergy);
  shiftUsageDays(completed);

  for (long i = 1; i < gap && i < 3; i++) {
    shiftUsageDays(0);
  }

  usageLog.currentDayKey = dayKey;
  armUsageClock(msUntilMidnight);
  saveUsageLog();
  EEPROM.commit();
}

void updateUsageLog() {
  if (!energyReadingValid) return;

  if (usageLog.magic != USAGE_LOG_MAGIC) {
    resetUsageLog();
    EEPROM.commit();
    return;
  }

  bool baselineChanged = false;
  if (usageLog.currentStartEnergy > energy_kwh) {
    usageLog.currentStartEnergy = energy_kwh;
    baselineChanged = true;
  }

  unsigned long now = millis();
  bool changed = false;

  while (usageClockSynced && (long)(now - usageNextMidnightMs) >= 0) {
    float completed = (float)(energy_kwh - usageLog.currentStartEnergy);
    shiftUsageDays(completed);
    usageLog.currentDayKey = nextDayKey(usageLog.currentDayKey);
    usageNextMidnightMs += USAGE_DAY_MS;
    changed = true;
  }

  if (changed || baselineChanged) {
    saveUsageLog();
    EEPROM.commit();
  }
}

float currentUsageKwh() {
  if (!usageClockSynced || !energyReadingValid) return 0;

  float usage = (float)(energy_kwh - usageLog.currentStartEnergy);
  if (!validUsageValue(usage)) return 0;
  return usage;
}

// ===== Live Electrical Measurements Feature =====
bool refreshEnergyReading() {
  float re = pzem.energy();
  if (isnan(re) || re < 0) return false;

  energy_kwh = re - energy_offset_kwh;
  if (energy_kwh < 0) energy_kwh = 0;
  energyReadingValid = true;
  return true;
}

void updateMeasurements() {
  unsigned long now = millis();
  if ((unsigned long)(now - lastReadMs) < 250) return;  // faster ~4 Hz sensor update
  lastReadMs = now;

  float rv = pzem.voltage();
  float rc = pzem.current();
  float rp = pzem.power();
  float rf = pzem.frequency();
  float rpf = pzem.pf();

  if (!isnan(rv) && rv >= 0) {
    if (voltage == 0) voltage = rv;
    else voltage = (EMA_ALPHA * rv) + ((1.0f - EMA_ALPHA) * voltage);
  }

  if (!isnan(rc) && rc >= 0) {
    if (current == 0) current = rc;
    else current = (EMA_ALPHA * rc) + ((1.0f - EMA_ALPHA) * current);
  }

  if (!isnan(rp) && rp >= 0) {
    if (power == 0) power = rp;
    else power = (EMA_ALPHA * rp) + ((1.0f - EMA_ALPHA) * power);
  }

  if (!isnan(rf) && rf > 0) {
    if (freq == 0) freq = rf;
    else freq = (EMA_ALPHA * rf) + ((1.0f - EMA_ALPHA) * freq);
  }

  if (!isnan(rpf) && rpf >= 0 && rpf <= 1.0f) {
    if (pf == 0) pf = rpf;
    else pf = (EMA_ALPHA * rpf) + ((1.0f - EMA_ALPHA) * pf);
  }

  // Use hardware energy counter as source of truth for best long-term accuracy.
  refreshEnergyReading();

  updateUsageLog();

  if ((unsigned long)(now - lastSave) > 300000UL) {
    EEPROM.put(ENERGY_ADDR, energy_kwh);
    EEPROM.put(ENERGY_OFFSET_ADDR, energy_offset_kwh);
    saveUsageLog();
    EEPROM.commit();
    lastSave = now;
  }
}

// ===== Dashboard Web UI Feature =====
const char webpage[] PROGMEM = R"=====(

<!DOCTYPE html>
<html lang="en">

<head>

<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">


<title>PowerMonitor</title>
<style>

@font-face{
font-family:"Sora";
src:url("/fonts/Sora-Regular.woff2") format("woff2");
font-weight:400;
font-style:normal;
font-display:swap;
}

@font-face{
font-family:"Sora";
src:url("/fonts/Sora-SemiBold.woff2") format("woff2");
font-weight:600;
font-style:normal;
font-display:swap;
}

@font-face{
font-family:"Sora";
src:url("/fonts/Sora-Bold.woff2") format("woff2");
font-weight:700;
font-style:normal;
font-display:swap;
}

@font-face{
font-family:"JetBrains Mono";
src:url("/fonts/JetBrainsMono-SemiBold.woff2") format("woff2");
font-weight:600;
font-style:normal;
font-display:swap;
}

:root{
--bg:#0b1020;
--panel:#131a30;
--panel2:#1a2342;
--text:#eaf2ff;
--muted:#99a8c8;
--line:#2c3a66;
--accent:#27d3a5;
--danger:#ff5f70;
--blue:#5d8dff;
--radius:16px;
}

*{
box-sizing:border-box;
}

body{
position:relative;
font-family:"Sora","Segoe UI",Tahoma,sans-serif;
background:
radial-gradient(70vw 70vw at 10% -20%, #263774 0%, transparent 60%),
radial-gradient(80vw 80vw at 110% 10%, #1b755d 0%, transparent 60%),
var(--bg);
color:var(--text);
margin:0;
min-height:100vh;
}

.header{
font-size:clamp(24px,4vw,34px);
font-weight:700;
letter-spacing:.4px;
padding:24px 18px 10px;
text-align:center;
display:flex;
align-items:center;
justify-content:center;
gap:10px;
}

.liveDot{
width:10px;
height:10px;
border-radius:50%;
background:#27d3a5;
box-shadow:0 0 0 0 rgba(39,211,165,.65);
animation:pulse 1.8s infinite;
}

.grid{
display:grid;
grid-template-columns:repeat(auto-fit,minmax(170px,1fr));
gap:14px;
padding:16px;
max-width:1040px;
margin:0 auto;
}

.card{
background:linear-gradient(160deg,rgba(255,255,255,.05),rgba(255,255,255,.01));
border:1px solid rgba(149,170,220,.22);
backdrop-filter:blur(8px);
padding:16px;
border-radius:var(--radius);
text-align:left;
box-shadow:0 14px 34px rgba(0,0,0,.25);
animation:rise .35s ease both;
transition:transform .2s ease, box-shadow .2s ease, border-color .2s ease;
}
.card:hover{
transform:translateY(-3px);
border-color:rgba(149,170,220,.38);
box-shadow:0 18px 36px rgba(0,0,0,.32);
}

.card:nth-child(1){animation-delay:.04s}
.card:nth-child(2){animation-delay:.08s}
.card:nth-child(3){animation-delay:.12s}
.card:nth-child(4){animation-delay:.16s}
.card:nth-child(5){animation-delay:.20s}
.card:nth-child(6){animation-delay:.24s}
.card:nth-child(7){animation-delay:.28s}
.card:nth-child(8){animation-delay:.32s}
.card:nth-child(9){animation-delay:.36s}

.meterCard{
grid-column:span 2;
}

.usageBarTrack{
margin-top:10px;
width:100%;
height:9px;
border-radius:999px;
background:#101836;
overflow:hidden;
border:1px solid rgba(149,170,220,.22);
}

.usageBarFill{
height:100%;
width:0%;
border-radius:999px;
transition:width .35s ease;
}

.cpuFill{background:linear-gradient(90deg,#5d8dff,#8ca7ff)}
.ramFill{background:linear-gradient(90deg,#27d3a5,#5de0ff)}

.usageLog{
background:linear-gradient(160deg,var(--panel),var(--panel2));
width:min(calc(100% - 32px),1040px);
margin:10px auto 16px;
padding:18px;
border-radius:var(--radius);
border:1px solid rgba(149,170,220,.18);
box-shadow:0 20px 50px rgba(0,0,0,.3);
}

.usageLog h2{
margin:0 0 14px;
font-size:20px;
text-align:left;
}

.usageRows{
display:grid;
grid-template-columns:repeat(3,minmax(0,1fr));
gap:12px;
}

.usageItem{
min-width:0;
background:rgba(14,21,42,.74);
border:1px solid rgba(149,170,220,.2);
border-radius:12px;
padding:13px;
}

.usageLabel{
font-size:12px;
color:var(--muted);
text-transform:uppercase;
letter-spacing:.08em;
overflow-wrap:anywhere;
}

.usageValue{
display:block;
font-family:"JetBrains Mono","Consolas","Courier New",monospace;
font-size:clamp(18px,3vw,22px);
font-weight:700;
margin-top:8px;
color:#62eaff;
overflow-wrap:anywhere;
}

.usageValue.pop{
animation:valuePop .38s ease;
}

.usageUnit{
font-size:12px;
margin-top:5px;
color:var(--muted);
font-weight:600;
}

.cardLabel{
font-size:12px;
color:var(--muted);
text-transform:uppercase;
letter-spacing:.08em;
}

.value{
font-family:"JetBrains Mono","Consolas","Courier New",monospace;
font-size:clamp(24px,4vw,30px);
margin-top:10px;
font-weight:700;
letter-spacing:.2px;
transition:color .25s ease, transform .25s ease;
}

.value.pop{
animation:valuePop .38s ease;
}

.value.spike{
animation:powerSpike .45s ease;
}

.unit{
font-size:12px;
margin-top:6px;
color:var(--muted);
font-weight:600;
}

button{
cursor:pointer;
-webkit-tap-highlight-color:transparent;
font-family:"Sora",sans-serif;
font-weight:600;
transition:transform .15s ease, box-shadow .2s ease, filter .2s ease;
}

button:hover{
filter:brightness(1.06);
}

button:active{
transform:translateY(1px) scale(.995);
}

.resetBtn{
padding:12px 16px;
border:none;
border-radius:12px;
background:linear-gradient(145deg,#ff6a7f,#f1445d);
color:var(--text);
font-size:15px;
box-shadow:0 10px 24px rgba(239,68,68,.28);
}

.billbox{
background:linear-gradient(160deg,var(--panel),var(--panel2));
margin:10px 16px 22px;
padding:20px;
border-radius:var(--radius);
max-width:1040px;
margin-left:auto;
margin-right:auto;
border:1px solid rgba(149,170,220,.18);
box-shadow:0 20px 50px rgba(0,0,0,.3);
}

.billbox h2{
margin:0 0 16px;
font-size:20px;
text-align:left;
}

.inputs{
display:grid;
grid-template-columns:repeat(auto-fit,minmax(160px,1fr));
gap:12px;
}

.inputgroup{
display:flex;
flex-direction:column;
text-align:left;
}

.inputgroup label{
font-size:12px;
color:var(--muted);
margin-bottom:4px;
}

.inputgroup input{
padding:11px;
border-radius:12px;
border:1px solid var(--line);
background:#0e152a;
color:var(--text);
font-size:14px;
outline:none;
}

.inputgroup input:focus{
border-color:#65b2ff;
box-shadow:0 0 0 3px rgba(101,178,255,.2);
}

.saveBtn{
width:100%;
padding:12px;
border:none;
border-radius:12px;
background:linear-gradient(145deg,#27d3a5,#1fb889);
color:#05261e;
font-size:15px;
margin-top:14px;
box-shadow:0 10px 24px rgba(39,211,165,.25);
}

.otaBtn{
padding:12px 16px;
border:none;
border-radius:12px;
background:linear-gradient(145deg,#6ca1ff,#4977ff);
color:#eaf2ff;
font-size:15px;
box-shadow:0 10px 24px rgba(93,141,255,.24);
}

.billtable{
width:100%;
margin-top:16px;
border-collapse:collapse;
font-size:14px;
}

.billtable td{
padding:11px 4px;
border-bottom:1px solid rgba(88,109,162,.35);
}

.billtable td:last-child{
text-align:right;
font-family:"JetBrains Mono","Consolas","Courier New",monospace;
font-weight:600;
}

.totalrow{
font-size:19px;
font-weight:bold;
color:var(--accent);
}

#Volt{
color:#ff8e9b;
}
#Amp{
color:#54ef9e;
}
#Watt{
color:#ffe76d;
}
#kWh{
color:#62eaff;
}
#Hz{
color:#8ca7ff;
}
#PF{
color:#ffa8f2;
}

.actions{
display:flex;
gap:10px;
justify-content:center;
flex-wrap:wrap;
padding:6px 16px 16px;
}

 .wifiChip{
position:absolute;
top:18px;
right:16px;
padding:8px 12px;
border-radius:999px;
border:1px solid rgba(149,170,220,.35);
background:linear-gradient(145deg,#1b264c,#0f1735);
color:#d9e5ff;
font-size:12px;
letter-spacing:.04em;
text-transform:uppercase;
box-shadow:0 10px 24px rgba(0,0,0,.28);
z-index:25;
}

.footer{
margin:8px 0 24px;
font-size:12px;
color:var(--muted);
text-align:center;
cursor:pointer;
user-select:none;
transition:color .2s ease, transform .15s ease;
}

.footer:hover{
color:#c6d5f7;
}

.footer:active{
transform:translateY(1px);
}

.toast{
position:fixed;
left:50%;
bottom:20px;
transform:translateX(-50%) translateY(20px);
background:rgba(10,16,34,.95);
color:var(--text);
border:1px solid rgba(149,170,220,.35);
border-radius:12px;
padding:12px 14px;
font-size:13px;
line-height:1.45;
width:min(92vw,420px);
box-shadow:0 14px 34px rgba(0,0,0,.35);
opacity:0;
pointer-events:none;
transition:opacity .25s ease, transform .25s ease;
z-index:20;
}

.toast.show{
opacity:1;
transform:translateX(-50%) translateY(0);
}

@keyframes rise{
from{opacity:0;transform:translateY(12px)}
to{opacity:1;transform:translateY(0)}
}

@keyframes pulse{
0%{box-shadow:0 0 0 0 rgba(39,211,165,.65)}
70%{box-shadow:0 0 0 12px rgba(39,211,165,0)}
100%{box-shadow:0 0 0 0 rgba(39,211,165,0)}
}

@keyframes valuePop{
0%{transform:translateY(0) scale(1)}
35%{transform:translateY(-2px) scale(1.035)}
100%{transform:translateY(0) scale(1)}
}

@keyframes powerSpike{
0%{transform:translateY(0) scale(1);text-shadow:0 0 0 rgba(255,231,109,0)}
35%{transform:translateY(-1px) scale(1.04);text-shadow:0 0 8px rgba(255,231,109,.45)}
100%{transform:translateY(0) scale(1);text-shadow:0 0 0 rgba(255,231,109,0)}
}

@media (max-width:640px){
.billbox h2{font-size:18px}
.grid{grid-template-columns:repeat(2,minmax(0,1fr))}
.value{font-size:23px}
.usageLog{
width:calc(100% - 20px);
padding:14px;
}
.usageLog h2{
font-size:18px;
margin-bottom:10px;
}
.usageRows{
grid-template-columns:1fr;
gap:8px;
}
.usageItem{
display:grid;
grid-template-columns:minmax(0,1fr) auto auto;
align-items:center;
gap:8px;
padding:11px 12px;
}
.usageValue{
font-size:18px;
margin-top:0;
}
.usageUnit{
margin-top:0;
}
}

</style>

</head>

<body>

<div class="header"><span class="liveDot"></span>Power ⚡︎ Monitor</div>
<button id="wifiSettingsBtn" class="wifiChip" title="Wi-Fi Settings">Wi-Fi</button>

<div class="grid">
<div class="card"><div class="cardLabel">Voltage</div><div class="value" id="v">--</div><div class="unit" id="Volt">Volt</div></div>
<div class="card"><div class="cardLabel">Current</div><div class="value" id="c">--</div><div class="unit"id="Amp">Amp</div></div>
<div class="card"><div class="cardLabel">Power</div><div class="value" id="p">--</div><div class="unit"id="Watt">Watt</div></div>
<div class="card"><div class="cardLabel">Energy</div><div class="value" id="e">--</div><div class="unit"id="kWh">kWh</div></div>
<div class="card meterCard"><div class="cardLabel">Live Meter Reading</div><div class="value" id="meterReading">--</div><div class="unit">kWh</div></div>
<div class="card"><div class="cardLabel">Frequency</div><div class="value" id="f">--</div><div class="unit"id="Hz">Hz</div></div>
<div class="card"><div class="cardLabel">Power Factor</div><div class="value" id="pf">--</div><div class="unit"id="PF">PF</div></div>
<div class="card"><div class="cardLabel">CPU Usage</div><div class="value" id="cpu">--</div><div class="usageBarTrack"><div class="usageBarFill cpuFill" id="cpuBar"></div></div><div class="unit">Loop load</div></div>
<div class="card"><div class="cardLabel">RAM Usage</div><div class="value" id="ram">--</div><div class="usageBarTrack"><div class="usageBarFill ramFill" id="ramBar"></div></div><div class="unit" id="ramFree">Free: --</div></div>
</div>

<div class="usageLog">
<h2>Last 3 Days Usage</h2>
<div class="usageRows">
<div class="usageItem"><div class="usageLabel" id="usageTodayLabel">Today</div><span class="usageValue" id="usageToday">--</span><div class="usageUnit">kWh</div></div>
<div class="usageItem"><div class="usageLabel" id="usageDay1Label">Yesterday</div><span class="usageValue" id="usageDay1">--</span><div class="usageUnit">kWh</div></div>
<div class="usageItem"><div class="usageLabel" id="usageDay2Label">2 Days Ago</div><span class="usageValue" id="usageDay2">--</span><div class="usageUnit">kWh</div></div>
</div>
</div>

<div class="actions">
<button id="resetBtn" class="resetBtn">Reset Energy</button>
</div>

<div class="billbox">

<h2>Estimate Electricity Bill</h2>

<div class="inputs">
<div class="inputgroup">
<label>Meter Charge</label>
<input id="meter" type="number">
</div>

<div class="inputgroup">
<label>Shipping / Unit</label>
<input id="ship" type="number">
</div>

<div class="inputgroup">
<label>Tax % (on total bill)</label>
<input id="tax" type="number">
</div>

<div class="inputgroup">
<label>0-100 Unit Price</label>
<input id="rate1" type="number">
</div>

<div class="inputgroup">
<label>101-300 Unit Price</label>
<input id="rate2" type="number">
</div>

<div class="inputgroup">
<label>300+ Unit Price</label>
<input id="rate3" type="number">
</div>
</div>

<button id="saveBtn" class="saveBtn">Save Calculator Settings</button>

<table class="billtable">

<tr><td>Energy Charges</td><td id="energyCost">0</td></tr>
<tr><td>Meter Charges</td><td id="meterCost">0</td></tr>
<tr><td>Shipping Charges</td><td id="shipCost">0</td></tr>
<tr><td>Electricity Tax</td><td id="taxCost">0</td></tr>
<tr class="totalrow"><td>Total Bill</td><td id="bill">0</td></tr>

</table>

</div>

<div class="actions">
<a href="/update">
<button id="otaBtn" class="otaBtn">Firmware Update</button>
</a>
</div>

<div class="footer" id="devFooter">Made with ❤️ by Lokesh</div>
<div class="toast" id="devToast">
<strong>Project: </strong>PowerMonitor<br>
<strong>Developer:</strong> Lokesh Gaurkar<br>
<strong>Email: </strong>Lokeshgaurkar444@gmail.com
</div>

<script>

function vibrate(){
if(navigator.vibrate){
navigator.vibrate(40);
}
}

/* Notification permission */

function requestNotificationPermission(){
if("Notification" in window){
if(Notification.permission!=="granted"){
Notification.requestPermission();
}
}
}

let lastNotify=0
const lastValues={}
let lastPowerForSpike=0
let lastSpikeAt=0
function setMetric(id,nextValue){
const el=document.getElementById(id)
if(!el) return
const nextText=String(nextValue)
if(lastValues[id]!==nextText){
el.classList.remove("pop")
void el.offsetWidth
el.classList.add("pop")
lastValues[id]=nextText
}
el.innerHTML=nextText
}

function powerNotification(data){

if(Notification.permission==="granted"){

let now=Date.now()

if(now-lastNotify>60000){

new Notification("Power ⚡︎ Monitor",{
body:"Voltage: "+data.v+" V\nPower: "+data.p+" W\nEnergy: "+data.e+" kWh"
})

lastNotify=now

}

}

}
let confirmMode=false
let countdown=5
let timer
let toastTimer

function resetStep(){

let btn=document.getElementById("resetBtn")

if(!confirmMode){

confirmMode=true
countdown=5
btn.innerHTML="Confirm Reset (5)"

timer=setInterval(()=>{

countdown--
btn.innerHTML="Confirm Reset ("+countdown+")"

if(countdown==0){
clearInterval(timer)
confirmMode=false
btn.innerHTML="Reset Energy"
}

},1000)

}else{

fetch("/reset").then(()=>syncDeviceTime())
clearInterval(timer)
confirmMode=false
btn.innerHTML="Reset Energy"

}

}

function showDevToast(){
const t=document.getElementById("devToast")
if(!t) return
t.classList.add("show")
clearTimeout(toastTimer)
toastTimer=setTimeout(()=>{
t.classList.remove("show")
},3200)
}

function calcBill(){

let units=parseFloat(e.innerText)

let meterCharge=parseFloat(meter.value)
let shipCharge=parseFloat(ship.value)
let taxPercent=parseFloat(tax.value)

let r1=parseFloat(rate1.value)
let r2=parseFloat(rate2.value)
let r3=parseFloat(rate3.value)

let energyCharge=0

if(units<=100)
energyCharge=units*r1
else if(units<=300)
energyCharge=(100*r1)+((units-100)*r2)
else
energyCharge=(100*r1)+(200*r2)+((units-300)*r3)

let shippingCost=units*shipCharge

let subtotal=energyCharge+meterCharge+shippingCost
let taxAmount=subtotal*(taxPercent/100)

let total=subtotal+taxAmount

energyCost.innerHTML=energyCharge.toFixed(2)+" ₹"
meterCost.innerHTML=meterCharge.toFixed(2)+" ₹"
shipCost.innerHTML=shippingCost.toFixed(2)+" ₹"
taxCost.innerHTML=taxAmount.toFixed(2)+" ₹"
bill.innerHTML=total.toFixed(2)+" ₹"

}

function saveTariff(){

fetch(`/tariff?meter=${meter.value}&ship=${ship.value}&tax=${tax.value}&r1=${rate1.value}&r2=${rate2.value}&r3=${rate3.value}`)
.then(()=>alert("Calculator values saved"))

}


function saveWifiSettings(){
const nextSsid=prompt("Enter new Wi-Fi SSID","")
if(nextSsid===null) return
const nextPass=prompt("Enter new Wi-Fi password (min 8 chars)","")
if(nextPass===null) return
if(nextSsid.trim().length<1){alert("SSID required");return}
if(nextSsid.trim().length>32){alert("SSID max 32 chars");return}
if(nextPass.length<8){alert("Password min 8 chars");return}
if(nextPass.length>64){alert("Password max 64 chars");return}
fetch(`/wifi?ssid=${encodeURIComponent(nextSsid.trim())}&pass=${encodeURIComponent(nextPass)}`)
.then(r=>r.text())
.then(msg=>alert(msg))
.catch(()=>alert("Failed to save Wi-Fi settings"))
}

function handlePowerSpike(nextPower){
const pEl=document.getElementById("p")
if(!pEl) return
const now=Date.now()
const jump=nextPower-lastPowerForSpike
const crossedGate=nextPower>=25
if(lastPowerForSpike>0 && crossedGate && jump>=20 && (now-lastSpikeAt)>1200){
pEl.classList.remove("spike")
void pEl.offsetWidth
pEl.classList.add("spike")
lastSpikeAt=now
}
lastPowerForSpike=nextPower
}

function usageText(value){
const n=Number(value)
if(!Number.isFinite(n) || n<0) return "0.000"
return n.toFixed(3)
}

function localDayKey(date){
const y=date.getFullYear()
const m=String(date.getMonth()+1).padStart(2,"0")
const d=String(date.getDate()).padStart(2,"0")
return `${y}${m}${d}`
}

function shortDateLabel(offsetDays){
const date=new Date()
date.setDate(date.getDate()-offsetDays)
return date.toLocaleDateString(undefined,{day:"2-digit",month:"short"})
}

function updateUsageLabels(){
const todayLabel=document.getElementById("usageTodayLabel")
const day1Label=document.getElementById("usageDay1Label")
const day2Label=document.getElementById("usageDay2Label")
if(todayLabel) todayLabel.innerHTML="Today - "+shortDateLabel(0)
if(day1Label) day1Label.innerHTML="Yesterday - "+shortDateLabel(1)
if(day2Label) day2Label.innerHTML="2 Days Ago - "+shortDateLabel(2)
}

function syncDeviceTime(){
const now=new Date()
const midnight=new Date(now)
midnight.setHours(24,0,0,0)
const remainingMs=midnight.getTime()-now.getTime()
fetch(`/time-sync?day=${localDayKey(now)}&remaining=${remainingMs}`).catch(()=>{})
updateUsageLabels()
}

function update(){

fetch("/data")
.then(r=>r.json())
.then(data=>{

setMetric("v",data.v)
setMetric("c",data.c)
setMetric("p",data.p)

handlePowerSpike(Number(data.p)||0)
setMetric("e",data.e)
setMetric("meterReading",data.mrs?Number(data.mr).toFixed(3):"--")
setMetric("usageToday",usageText(data.u0))
setMetric("usageDay1",usageText(data.u1))
setMetric("usageDay2",usageText(data.u2))
setMetric("f",data.f)
setMetric("pf",data.pf)
setMetric("cpu",data.cpu+" %")
setMetric("ram",data.ramu+" %")

const cpuBar=document.getElementById("cpuBar")
if(cpuBar) cpuBar.style.width=Math.min(100,Math.max(0,Number(data.cpu)||0))+"%"

const ramBar=document.getElementById("ramBar")
if(ramBar) ramBar.style.width=Math.min(100,Math.max(0,Number(data.ramu)||0))+"%"

const ramFree=document.getElementById("ramFree")
if(ramFree) ramFree.innerHTML="Free: "+data.ramf+" B"

if(!meter.value){
meter.value=data.meter
ship.value=data.ship
tax.value=data.tax
rate1.value=data.r1
rate2.value=data.r2
rate3.value=data.r3
}

calcBill()

if(data.p>5){
powerNotification(data)
}

})

}

document.getElementById("resetBtn").addEventListener("click",()=>{vibrate();resetStep();});
document.getElementById("saveBtn").addEventListener("click",()=>{vibrate();saveTariff();});
document.getElementById("otaBtn").addEventListener("click",()=>{vibrate();});
document.getElementById("devFooter").addEventListener("click",()=>{vibrate();showDevToast();});
document.getElementById("wifiSettingsBtn").addEventListener("click",()=>{vibrate();window.location.href="/wifi";});
requestNotificationPermission()

syncDeviceTime()
setInterval(syncDeviceTime,60000)
setInterval(update,500)
update()

</script>

</body>
</html>

)=====";

// ===== OTA Firmware Update Web UI Feature =====


const char updatePage[] PROGMEM = R"=====(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>PowerMonitor Firmware Update</title>
<link rel="icon" type="image/png" href="/favicon.png">
<style>
:root{
--bg:#0b1020;
--panel:#131a30;
--panel2:#1a2342;
--text:#eaf2ff;
--muted:#99a8c8;
--line:#2c3a66;
--accent:#27d3a5;
--blue:#5d8dff;
--radius:16px;
}

@font-face{
font-family:"Sora";
src:url("/fonts/Sora-Regular.woff2") format("woff2");
font-weight:400;
font-style:normal;
font-display:swap;
}

@font-face{
font-family:"Sora";
src:url("/fonts/Sora-Bold.woff2") format("woff2");
font-weight:700;
font-style:normal;
font-display:swap;
}

@font-face{
font-family:"JetBrains Mono";
src:url("/fonts/JetBrainsMono-SemiBold.woff2") format("woff2");
font-weight:600;
font-style:normal;
font-display:swap;
}

*{box-sizing:border-box}

body{
position:relative;
margin:0;
font-family:"Sora","Segoe UI",Tahoma,sans-serif;
background:
radial-gradient(70vw 70vw at 10% -20%, #263774 0%, transparent 60%),
radial-gradient(80vw 80vw at 110% 10%, #1b755d 0%, transparent 60%),
var(--bg);
color:var(--text);
min-height:100vh;
display:grid;
place-items:center;
padding:16px;
}

.box{
width:min(94vw,560px);
background:linear-gradient(160deg,var(--panel),var(--panel2));
border:1px solid rgba(149,170,220,.22);
border-radius:var(--radius);
padding:20px;
box-shadow:0 20px 50px rgba(0,0,0,.35);
animation:rise .35s ease both;
}

h1{
font-size:24px;
margin:0 0 8px;
letter-spacing:.3px;
}

p{
margin:0 0 14px;
color:var(--muted);
font-size:14px;
line-height:1.45;
}

input[type=file]{
width:100%;
padding:11px;
border-radius:12px;
border:1px solid var(--line);
background:#0e152a;
color:#dbe8ff;
outline:none;
}

input[type=file]:focus{
border-color:#65b2ff;
box-shadow:0 0 0 3px rgba(101,178,255,.2);
}

button{
margin-top:12px;
width:100%;
padding:12px;
border:none;
border-radius:12px;
background:linear-gradient(145deg,#6ca1ff,#4977ff);
color:#fff;
font-family:"Sora","Segoe UI",Tahoma,sans-serif;
font-weight:600;
font-size:15px;
cursor:pointer;
transition:transform .15s ease,filter .2s ease,box-shadow .2s ease;
box-shadow:0 10px 24px rgba(93,141,255,.24);
}

button:hover{filter:brightness(1.06)}
button:active{transform:translateY(1px) scale(.995)}

.progress{
margin-top:14px;
height:10px;
background:#101836;
border-radius:999px;
overflow:hidden;
border:1px solid var(--line);
}

.bar{
height:100%;
width:0%;
background:linear-gradient(90deg,#27d3a5,#5de0ff);
transition:width .2s ease;
}

.status{
margin-top:10px;
font-size:13px;
color:#b6c6ea;
min-height:20px;
font-family:"JetBrains Mono","Consolas","Courier New",monospace;
}

.nav{
display:flex;
justify-content:space-between;
align-items:center;
margin-top:14px;
gap:10px;
}

a{
color:#9ec4ff;
text-decoration:none;
font-size:14px;
}

a:hover{text-decoration:underline}

.badge{
font-size:12px;
color:#93ffd6;
background:rgba(39,211,165,.13);
border:1px solid rgba(39,211,165,.35);
padding:6px 10px;
border-radius:999px;
}


.footer{
margin-top:14px;
font-size:12px;
color:var(--muted);
text-align:center;
cursor:pointer;
user-select:none;
transition:color .2s ease, transform .15s ease;
}

.footer:hover{
color:#c6d5f7;
}

.footer:active{
transform:translateY(1px);
}

.toast{
position:fixed;
left:50%;
bottom:20px;
transform:translateX(-50%) translateY(20px);
background:rgba(10,16,34,.95);
color:var(--text);
border:1px solid rgba(149,170,220,.35);
border-radius:12px;
padding:12px 14px;
font-size:13px;
line-height:1.45;
width:min(92vw,420px);
box-shadow:0 14px 34px rgba(0,0,0,.35);
opacity:0;
pointer-events:none;
transition:opacity .25s ease, transform .25s ease;
z-index:20;
}

.toast.show{
opacity:1;
transform:translateX(-50%) translateY(0);
}

@keyframes rise{
from{opacity:0;transform:translateY(12px)}
to{opacity:1;transform:translateY(0)}
}
</style>
</head>
<body>
<div class="box">
<h1>Firmware Update</h1>
<p>Select a compiled <code>.bin</code> file and upload it securely over local Wi-Fi.</p>
<form id="fwForm">
<input type="file" id="fw" name="firmware" accept=".bin" required>
<button type="submit">Upload Firmware</button>
</form>
<div class="progress"><div class="bar" id="bar"></div></div>
<div class="status" id="status">Waiting for file...</div>
<div class="nav">
<a href="/">Back to Dashboard</a>
<span class="badge">Offline OTA</span>
</div>
<div class="footer" id="devFooter">Made with ❤️ by Lokesh</div>
</div>
<div class="toast" id="devToast">
<strong>Project: </strong>PowerMonitor<br>
<strong>Developer:</strong> Lokesh Gaurkar<br>
<strong>Email: </strong>Lokeshgaurkar444@gmail.com
</div>
<script>
const form=document.getElementById("fwForm")
const file=document.getElementById("fw")
const bar=document.getElementById("bar")
const statusEl=document.getElementById("status")
let toastTimer

function showDevToast(){
const t=document.getElementById("devToast")
if(!t) return
t.classList.add("show")
clearTimeout(toastTimer)
toastTimer=setTimeout(()=>{
t.classList.remove("show")
},3200)
}

form.addEventListener("submit",function(e){
e.preventDefault()
if(!file.files.length){statusEl.textContent="Please select a .bin file";return}
const data=new FormData()
data.append("firmware",file.files[0])
const xhr=new XMLHttpRequest()
xhr.open("POST","/updatefw",true)
xhr.upload.onprogress=function(ev){
if(ev.lengthComputable){
const pct=Math.round((ev.loaded/ev.total)*100)
bar.style.width=pct+"%"
statusEl.textContent="Uploading... "+pct+"%"
}
}
xhr.onload=function(){
if(xhr.status===200){
bar.style.width="100%"
statusEl.textContent="Update successful. Device restarting..."
}else{
statusEl.textContent="Update failed: "+xhr.responseText
}
}
xhr.onerror=function(){statusEl.textContent="Network error during upload"}
xhr.send(data)
})
document.getElementById("devFooter").addEventListener("click",showDevToast)
</script>
</body>
</html>

)=====";

const char wifiPage[] PROGMEM = R"=====(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>PowerMonitor Wi-Fi Settings</title>
<link rel="icon" type="image/png" href="/favicon.png">
<style>
:root{
--bg:#0b1020;
--panel:#131a30;
--panel2:#1a2342;
--text:#eaf2ff;
--muted:#99a8c8;
--line:#2c3a66;
--accent:#27d3a5;
--blue:#5d8dff;
--danger:#ff5f70;
--radius:16px;
}

@font-face{font-family:"Sora";src:url("/fonts/Sora-Regular.woff2") format("woff2");font-weight:400;font-style:normal;font-display:swap;}
@font-face{font-family:"Sora";src:url("/fonts/Sora-SemiBold.woff2") format("woff2");font-weight:600;font-style:normal;font-display:swap;}
@font-face{font-family:"Sora";src:url("/fonts/Sora-Bold.woff2") format("woff2");font-weight:700;font-style:normal;font-display:swap;}
@font-face{font-family:"JetBrains Mono";src:url("/fonts/JetBrainsMono-SemiBold.woff2") format("woff2");font-weight:600;font-style:normal;font-display:swap;}

*{box-sizing:border-box}

body{
margin:0;
font-family:"Sora","Segoe UI",Tahoma,sans-serif;
background:
radial-gradient(70vw 70vw at 10% -20%, #263774 0%, transparent 60%),
radial-gradient(80vw 80vw at 110% 10%, #1b755d 0%, transparent 60%),
var(--bg);
color:var(--text);
min-height:100vh;
padding:16px;
}

.shell{max-width:760px;margin:0 auto;}

.header{
font-size:clamp(24px,4vw,34px);
font-weight:700;
letter-spacing:.4px;
padding:8px 4px 14px;
display:flex;
align-items:center;
gap:10px;
}

.liveDot{width:10px;height:10px;border-radius:50%;background:#27d3a5;box-shadow:0 0 0 0 rgba(39,211,165,.65);animation:pulse 1.8s infinite;}

.panel{
background:linear-gradient(160deg,var(--panel),var(--panel2));
border:1px solid rgba(149,170,220,.22);
border-radius:var(--radius);
padding:20px;
box-shadow:0 20px 50px rgba(0,0,0,.3);
animation:rise .35s ease both;
}

.panel+.panel{margin-top:14px;}

.panel h2{margin:0 0 10px;font-size:18px;}

.sub{margin:0 0 14px;color:var(--muted);font-size:14px;line-height:1.5;}

.inputgroup{display:flex;flex-direction:column;gap:6px;margin-bottom:12px;}
.inputgroup label{font-size:12px;color:var(--muted);text-transform:uppercase;letter-spacing:.08em;}
.inputgroup input{
padding:11px;
border-radius:12px;
border:1px solid var(--line);
background:#0e152a;
color:var(--text);
font-size:14px;
outline:none;
}
.inputgroup input:focus{border-color:#65b2ff;box-shadow:0 0 0 3px rgba(101,178,255,.2);}

.actions{display:flex;gap:10px;flex-wrap:wrap;margin-top:8px;}
button,a.btn{
cursor:pointer;
-webkit-tap-highlight-color:transparent;
font-family:"Sora",sans-serif;
font-weight:600;
font-size:14px;
padding:11px 14px;
border:none;
border-radius:12px;
text-decoration:none;
display:inline-flex;
align-items:center;
justify-content:center;
transition:transform .15s ease, box-shadow .2s ease, filter .2s ease;
}
button:hover,a.btn:hover{filter:brightness(1.06)}
button:active,a.btn:active{transform:translateY(1px) scale(.995)}

.saveBtn{background:linear-gradient(145deg,#27d3a5,#1fb889);color:#05261e;box-shadow:0 10px 24px rgba(39,211,165,.25);}
.backBtn{background:linear-gradient(145deg,#6ca1ff,#4977ff);color:#eaf2ff;box-shadow:0 10px 24px rgba(93,141,255,.24);}

.note{margin-top:12px;font-size:12px;color:var(--muted);}
.status{
margin-top:12px;
padding:10px 12px;
border-radius:12px;
border:1px solid rgba(149,170,220,.3);
background:rgba(10,16,34,.7);
font-size:13px;
line-height:1.45;
font-family:"JetBrains Mono","Consolas","Courier New",monospace;
min-height:40px;
}
.status.ok{border-color:rgba(39,211,165,.45);color:#b5ffd9;}
.status.err{border-color:rgba(255,95,112,.45);color:#ffc3cb;}

@keyframes rise{from{opacity:0;transform:translateY(12px)}to{opacity:1;transform:translateY(0)}}
@keyframes pulse{0%{box-shadow:0 0 0 0 rgba(39,211,165,.65)}70%{box-shadow:0 0 0 12px rgba(39,211,165,0)}100%{box-shadow:0 0 0 0 rgba(39,211,165,0)}}
</style>
</head>
<body>
<div class="shell">
  <div class="header"><span class="liveDot"></span>Wi-Fi Settings</div>
  <div class="panel">
    <p class="sub">Update Access Point name and password. Device will reboot automatically after save.</p>
    <form id="wifiForm">
      <div class="inputgroup">
        <label for="ssid">Wi-Fi Name (SSID)</label>
        <input id="ssid" type="text" maxlength="32" required placeholder="PowerMonitor">
      </div>
      <div class="inputgroup">
        <label for="pass">Wi-Fi Password</label>
        <input id="pass" type="password" minlength="8" maxlength="64" required placeholder="Minimum 8 characters">
      </div>
      <div class="actions">
        <button type="submit" class="saveBtn">Save & Reboot</button>
        <a class="btn backBtn" href="/">Back to Dashboard</a>
      </div>
    </form>
    <div id="status" class="status">Waiting for input...</div>
    <div class="note">Tip: reconnect using the new SSID/password after reboot.</div>
  </div>
  <div class="panel">
    <h2>Live Meter Reading</h2>
    <p class="sub">Enter the starting meter value. New energy usage is added after sync and saved in EEPROM.</p>
    <form id="meterSyncForm">
      <div class="inputgroup">
        <label for="meterReadingInput">Starting Meter Value (kWh)</label>
        <input id="meterReadingInput" type="number" min="0" step="0.001" required placeholder="Example: 200">
      </div>
      <div class="actions">
        <button type="submit" class="saveBtn">Sync Meter Reading</button>
      </div>
    </form>
    <div id="meterStatus" class="status">Waiting for meter value...</div>
  </div>
</div>

<script>
const form=document.getElementById("wifiForm")
const ssidEl=document.getElementById("ssid")
const passEl=document.getElementById("pass")
const statusEl=document.getElementById("status")
const meterForm=document.getElementById("meterSyncForm")
const meterInput=document.getElementById("meterReadingInput")
const meterStatusEl=document.getElementById("meterStatus")

function setStatus(text,ok){
statusEl.textContent=text
statusEl.classList.remove("ok","err")
if(ok===true) statusEl.classList.add("ok")
if(ok===false) statusEl.classList.add("err")
}

form.addEventListener("submit",function(e){
e.preventDefault()
const ssid=ssidEl.value.trim()
const pass=passEl.value
if(ssid.length<1 || ssid.length>32){setStatus("Invalid SSID (1-32 chars)",false);return}
if(pass.length<8 || pass.length>64){setStatus("Invalid password (8-64 chars)",false);return}
setStatus("Saving Wi-Fi settings...",true)
fetch(`/wifi-save?ssid=${encodeURIComponent(ssid)}&pass=${encodeURIComponent(pass)}`)
.then(async r=>({ok:r.ok,text:await r.text()}))
.then(res=>{
setStatus(res.text,res.ok)
if(res.ok){
setTimeout(()=>{ setStatus("Device restarting... reconnect to new Wi-Fi in a few seconds.",true) },500)
}
})
.catch(()=>setStatus("Failed to save settings",false))
})

meterForm.addEventListener("submit",function(e){
e.preventDefault()
const reading=Number(meterInput.value)
if(!Number.isFinite(reading) || reading<0){
meterStatusEl.textContent="Invalid meter value"
meterStatusEl.classList.remove("ok")
meterStatusEl.classList.add("err")
return
}
meterStatusEl.textContent="Saving meter reading..."
meterStatusEl.classList.remove("ok","err")
fetch(`/meter-sync?reading=${encodeURIComponent(reading)}`)
.then(async r=>({ok:r.ok,text:await r.text()}))
.then(res=>{
meterStatusEl.textContent=res.ok?"Meter reading synced and saved":res.text
meterStatusEl.classList.remove("ok","err")
meterStatusEl.classList.add(res.ok?"ok":"err")
if(res.ok) meterInput.value=""
})
.catch(()=>{
meterStatusEl.textContent="Failed to sync meter reading"
meterStatusEl.classList.remove("ok")
meterStatusEl.classList.add("err")
})
})
</script>
</body>
</html>
)=====";



// ===== Route: Dashboard Home =====
void handleRoot() {
  server.send_P(200, "text/html", webpage);
}
// ===== Route: OTA Update Page =====
void handleUpdatePage() {
  server.send_P(200, "text/html", updatePage);
}

// ===== Route: Wi-Fi Settings Page =====
void handleWiFiPage() {
  server.send_P(200, "text/html", wifiPage);
}

void handleCaptivePortal() {
  String redirectUrl = String("http://") + WiFi.softAPIP().toString() + String("/");
  server.sendHeader("Location", redirectUrl, true);
  server.send(302, "text/plain", "");
}

// ===== Route: Reset Energy Counter =====
void handleReset() {
  uint32_t activeDayKey = usageLog.currentDayKey;
  bool preserveLiveMeter = liveMeterIsSynced();
  double currentLiveMeterReading = liveMeterReading();
  float re = pzem.energy();
  if (!isnan(re) && re >= 0) {
    energy_offset_kwh = re;
  }
  energy_kwh = 0;
  energyReadingValid = true;
  EEPROM.put(ENERGY_ADDR, energy_kwh);
  EEPROM.put(ENERGY_OFFSET_ADDR, energy_offset_kwh);
  if (preserveLiveMeter) {
    saveLiveMeterReading(currentLiveMeterReading);
  }
  resetUsageLog();
  if (validDayKey(activeDayKey)) {
    usageLog.currentDayKey = activeDayKey;
    saveUsageLog();
  }
  EEPROM.commit();
  server.send(200, "text/plain", "reset");
}

// ===== Route: Sync Physical Electricity Meter Reading =====
void handleLiveMeterSync() {
  if (!server.hasArg("reading")) {
    server.send(400, "text/plain", "missing reading");
    return;
  }

  String readingArg = server.arg("reading");
  char* endPtr = nullptr;
  double reading = strtod(readingArg.c_str(), &endPtr);
  if (endPtr == readingArg.c_str() || *endPtr != '\0' || !validLiveMeterValue(reading)) {
    server.send(400, "text/plain", "invalid reading");
    return;
  }

  updateMeasurements();
  saveLiveMeterReading(reading);
  EEPROM.commit();
  server.send(200, "text/plain", "synced");
}

// ===== Route: Save Tariff Settings =====
void handleTariff() {

  tariff.meter = server.arg("meter").toFloat();
  tariff.ship = server.arg("ship").toFloat();
  tariff.tax = server.arg("tax").toFloat();
  tariff.r1 = server.arg("r1").toFloat();
  tariff.r2 = server.arg("r2").toFloat();
  tariff.r3 = server.arg("r3").toFloat();

  EEPROM.put(TARIFF_ADDR, tariff);
  EEPROM.commit();

  server.send(200, "text/plain", "saved");
}


// ===== Route: Save Wi-Fi AP Credentials =====
void handleWiFiSettings() {
  String ssid = server.arg("ssid");
  String pass = server.arg("pass");

  ssid.trim();
  if (ssid.length() < 1 || ssid.length() > 32) {
    server.send(400, "text/plain", "Invalid SSID (1-32 chars)");
    return;
  }
  if (pass.length() < 8 || pass.length() > 64) {
    server.send(400, "text/plain", "Invalid password (8-64 chars)");
    return;
  }

  saveWiFiConfig(ssid, pass);
  server.send(200, "text/plain", "Wi-Fi settings saved. Rebooting device...");
  delay(500);
  ESP.restart();
}

// ===== Route: Sync Date From Phone/PC Browser =====
void handleTimeSync() {
  uint32_t dayKey = (uint32_t)server.arg("day").toInt();
  unsigned long msUntilMidnight = (unsigned long)server.arg("remaining").toInt();
  if (!validDayKey(dayKey)) {
    server.send(400, "text/plain", "invalid date");
    return;
  }
  if (msUntilMidnight == 0 || msUntilMidnight > USAGE_DAY_MS) {
    server.send(400, "text/plain", "invalid time");
    return;
  }

  updateMeasurements();
  if (!refreshEnergyReading()) {
    server.send(503, "text/plain", "energy meter unavailable");
    return;
  }
  syncUsageDay(dayKey, msUntilMidnight);
  server.send(200, "text/plain", "synced");
}

// ===== Route: JSON Live Data API =====
void handleData() {
  updateMeasurements();

  String json = "{";

  json += "\"v\":" + String(voltage, 1) + ",";
  json += "\"c\":" + String(current, 3) + ",";
  json += "\"p\":" + String(power, 1) + ",";
  json += "\"e\":" + String(energy_kwh, 5) + ",";
  json += "\"mr\":" + String(liveMeterReading(), 3) + ",";
  json += "\"mrs\":" + String(liveMeterIsSynced() ? "true" : "false") + ",";
  json += "\"u0\":" + String(currentUsageKwh(), 5) + ",";
  json += "\"u1\":" + String(usageLog.days[0], 5) + ",";
  json += "\"u2\":" + String(usageLog.days[1], 5) + ",";
  json += "\"day\":" + String(usageLog.currentDayKey) + ",";
  json += "\"f\":" + String(freq, 1) + ",";
  json += "\"pf\":" + String(pf, 2) + ",";

  json += "\"meter\":" + String(tariff.meter) + ",";
  json += "\"ship\":" + String(tariff.ship) + ",";
  json += "\"tax\":" + String(tariff.tax) + ",";
  json += "\"r1\":" + String(tariff.r1) + ",";
  json += "\"r2\":" + String(tariff.r2) + ",";
  json += "\"r3\":" + String(tariff.r3) + ",";

  uint32_t freeHeap = ESP.getFreeHeap();
  uint32_t heapTotal = (heapBootBytes > 0) ? heapBootBytes : freeHeap;
  float ramUsedPct = 0;
  if (heapTotal > 0 && freeHeap <= heapTotal) {
    ramUsedPct = (100.0f * (float)(heapTotal - freeHeap)) / (float)heapTotal;
  }
  if (ramUsedPct < 0) ramUsedPct = 0;
  if (ramUsedPct > 100) ramUsedPct = 100;

  json += "\"cpu\":" + String(cpuLoadPct, 1) + ",";
  json += "\"ramu\":" + String(ramUsedPct, 1) + ",";
  json += "\"ramf\":" + String(freeHeap);

  json += "}";

  server.send(200, "application/json", json);
}

// ===== OTA Upload Processing Feature =====
void handleUpdateUpload() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    WiFiUDP::stopAll();
    uint32_t maxSketchSpace = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
    if (!Update.begin(maxSketchSpace)) {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (Update.end(true)) {
      Serial.println("OTA update success");
    } else {
      Update.printError(Serial);
    }
  }
  yield();
}

// ===== System Initialization Feature =====
void setup() {

  Serial.begin(9600);

  EEPROM.begin(EEPROM_SIZE);

  EEPROM.get(ENERGY_ADDR, energy_kwh);
  EEPROM.get(TARIFF_ADDR, tariff);
  EEPROM.get(ENERGY_OFFSET_ADDR, energy_offset_kwh);
  loadWiFiConfig();

  if (isnan(energy_kwh) || energy_kwh < 0) energy_kwh = 0;
  if (isnan(energy_offset_kwh) || energy_offset_kwh < 0) energy_offset_kwh = 0;
  refreshEnergyReading();
  loadLiveMeterReading();
  loadUsageLog();

  heapBootBytes = ESP.getFreeHeap();

  WiFi.mode(WIFI_AP);
  WiFi.softAP(ap_ssid, ap_password);
  dnsServer.start(53, "*", WiFi.softAPIP());

  MDNS.begin(hostname);
  LittleFS.begin();

  server.on("/", handleRoot);
  server.on("/data", handleData);
  server.on("/time-sync", handleTimeSync);
  server.on("/reset", handleReset);
  server.on("/meter-sync", handleLiveMeterSync);
  server.on("/tariff", handleTariff);
  server.on("/wifi-save", handleWiFiSettings);
  server.on("/wifi", HTTP_GET, handleWiFiPage);
  server.on("/update", HTTP_GET, handleUpdatePage);
  server.on("/generate_204", handleCaptivePortal);
  server.on("/hotspot-detect.html", handleCaptivePortal);
  server.on("/ncsi.txt", handleCaptivePortal);
  server.on("/connecttest.txt", handleCaptivePortal);
  server.onNotFound(handleCaptivePortal);
  server.on(
    "/updatefw", HTTP_POST, []() {
      bool ok = !Update.hasError();
      server.send(ok ? 200 : 500, "text/plain", ok ? "OK" : "FAIL");
      delay(250);
      if (ok) {
        ESP.restart();
      }
    },
    handleUpdateUpload);
  server.serveStatic("/fonts/", LittleFS, "/fonts/");
  server.serveStatic("/favicon.png", LittleFS, "/favicon.png");
  server.serveStatic("/favicon.ico", LittleFS, "/favicon.png");

  server.begin();

  lastReadMs = 0;
}

// ===== Main Runtime Loop Feature =====
void loop() {
  unsigned long loopStartUs = micros();

  updateMeasurements();
  dnsServer.processNextRequest();
  server.handleClient();
  MDNS.update();
  yield();

  updatePerfStats(loopStartUs);
}
