// LuminAqua for ESP32: Wi-Fi, clock (internet time + optional DS3231), the /setup page, and the main loop.
//
// First start: join the Wi-Fi network "LuminAqua-Setup" (password: luminaqua). A setup page opens
// (or go to http://192.168.4.1/setup); pick your Wi-Fi and time zone. LuminAqua restarts and is then at
// http://luminaqua.local (or the IP address your router gives it; it's also printed on the serial monitor).
//
// Clock: LuminAqua uses internet time when it's on Wi-Fi. A DS3231 module (optional) keeps the time
// through power cuts when the internet isn't back yet, and lets LuminAqua run with no internet at all
// (set the clock once from /setup). Wiring: VCC->3V3, GND->GND, SDA->RTC_SDA, SCL->RTC_SCL (platformio.ini).
#include <Arduino.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <RTClib.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include <esp_sntp.h>
#include <sys/time.h>

#include "app.h"

#ifndef RTC_SDA
#define RTC_SDA 21
#endif
#ifndef RTC_SCL
#define RTC_SCL 22
#endif

static const char *AP_NAME = "LuminAqua-Setup";
static const char *AP_PASS = "luminaqua";  // 8+ characters, required by WPA2
static const char *HOSTNAME = "luminaqua";
static const char *DEFAULT_TZ = "EST5EDT,M3.2.0,M11.1.0";

// Common time zones as POSIX TZ strings (what the ESP32 understands).
static const char *ZONES[][2] = {
    {"US Eastern", "EST5EDT,M3.2.0,M11.1.0"},
    {"US Central", "CST6CDT,M3.2.0,M11.1.0"},
    {"US Mountain", "MST7MDT,M3.2.0,M11.1.0"},
    {"US Arizona", "MST7"},
    {"US Pacific", "PST8PDT,M3.2.0,M11.1.0"},
    {"US Alaska", "AKST9AKDT,M3.2.0,M11.1.0"},
    {"US Hawaii", "HST10"},
    {"UK / Ireland", "GMT0BST,M3.5.0/1,M10.5.0"},
    {"Central Europe", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Eastern Europe", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"India", "IST-5:30"},
    {"China / Singapore", "CST-8"},
    {"Japan / Korea", "JST-9"},
    {"Australia East (Sydney)", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"New Zealand", "NZST-12NZDT,M9.5.0,M4.1.0/3"},
    {"UTC", "UTC0"},
};

static WebServer server(80);
static DNSServer dns;
static Preferences prefs;
static RTC_DS3231 rtc;
static bool rtcOk = false, apOn = false, mdnsOn = false;
static volatile bool ntpSynced = false;
static String ssid, pass, tz;
static unsigned long wifiChanged = 0;  // millis() when the Wi-Fi link last went up or down

static void onNtpSync(struct timeval *) { ntpSynced = true; }

static void setClock(time_t utc) {
  struct timeval tv = {utc, 0};
  settimeofday(&tv, nullptr);
  if (rtcOk) rtc.adjust(DateTime((uint32_t)utc));  // the DS3231 keeps UTC
}

static void startAP() {
  if (apOn) return;
  WiFi.mode(ssid.length() ? WIFI_AP_STA : WIFI_AP);
  WiFi.softAP(AP_NAME, AP_PASS);
  dns.start(53, "*", WiFi.softAPIP());  // send every name to us, so phones open the setup page
  apOn = true;
  Serial.printf("Setup network \"%s\" (password %s) is on: http://%s/setup\n", AP_NAME, AP_PASS,
                WiFi.softAPIP().toString().c_str());
}

static void stopAP() {
  if (!apOn) return;
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  apOn = false;
  Serial.println("Setup network off (connected to your Wi-Fi)");
}

static String esc(const String &s) {
  String o;
  for (char c : s) {
    if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '&') o += "&amp;";
    else if (c == '"') o += "&quot;";
    else o += c;
  }
  return o;
}

static void setupPage() {
  int n = WiFi.scanNetworks();
  String nets;
  for (int i = 0; i < n; i++) nets += "<option value=\"" + esc(WiFi.SSID(i)) + "\">";
  WiFi.scanDelete();
  String zones;
  bool known = false;
  for (auto &z : ZONES) {
    bool sel = tz == z[1];
    known |= sel;
    zones += String("<option value=\"") + z[1] + "\"" + (sel ? " selected" : "") + ">" + z[0] + "</option>";
  }
  zones += String("<option value=\"custom\"") + (known ? "" : " selected") + ">Other (POSIX TZ string)</option>";
  char now[40] = "not set";
  if (timeValid()) {
    time_t t = time(nullptr);
    struct tm lt;
    localtime_r(&t, &lt);
    strftime(now, sizeof now, "%Y-%m-%d %H:%M:%S %Z", &lt);
  }
  String ip = WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("not connected");
  String html = R"~(<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>LuminAqua setup</title><style>
body{font-family:system-ui,sans-serif;background:#0d1520;color:#dfe8f0;margin:0;padding:16px}main{max-width:460px;margin:auto}
h1{font-size:22px;color:#3fc1c9}h2{font-size:16px;margin-top:24px}label{display:block;margin:12px 0 4px;color:#9fb2c4;font-size:14px}
input,select,button{width:100%;box-sizing:border-box;padding:10px;border-radius:8px;border:1px solid #2a3b4d;background:#16222f;color:#dfe8f0;font-size:16px}
button{background:#2a8f97;border:0;margin-top:16px;cursor:pointer}p{color:#9fb2c4;font-size:14px}a{color:#3fc1c9}</style></head><body><main>
<h1>LuminAqua setup</h1>
<p>Wi-Fi: <b>)~" + esc(ssid.length() ? ssid : String("not set")) + "</b> &middot; address: <b>" + ip +
                "</b><br>Clock: <b>" + now + "</b> &middot; DS3231 module: <b>" + (rtcOk ? "found" : "not found") +
                R"~(</b></p>
<form method="post" action="/setup">
<h2>Wi-Fi</h2>
<label>Network name</label><input name="ssid" list="nets" value=")~" + esc(ssid) + R"~(" autocomplete="off"><datalist id="nets">)~" +
                nets + R"~(</datalist>
<label>Password (leave empty to keep the saved one)</label><input name="pass" type="password" autocomplete="off">
<h2>Time zone</h2>
<select name="zone" onchange="document.getElementById('c').style.display=this.value=='custom'?'':'none'">)~" + zones +
                R"~(</select>
<div id="c" style="display:)~" + String(known ? "none" : "") + R"~("><label>POSIX TZ string</label><input name="tz" value=")~" +
                esc(tz) + R"~("></div>
<button>Save and restart</button></form>
<h2>Clock</h2>
<p>With internet, LuminAqua sets its clock itself. Without internet (or until it's back after a power cut) it
uses a DS3231 clock module if one is fitted. You can also set it from this device:</p>
<button onclick="fetch('/setup/clock',{method:'POST',body:String(Math.floor(Date.now()/1000))}).then(r=>r.text()).then(t=>{alert(t);location.reload()})">Set clock from this device</button>
<p><a href="/">&larr; Open LuminAqua</a></p></main></body></html>)~";
  server.send(200, "text/html; charset=utf-8", html);
}

static void setupSave() {
  ssid = server.arg("ssid");
  ssid.trim();
  if (server.arg("pass").length()) pass = server.arg("pass");
  String zone = server.arg("zone");
  tz = zone == "custom" ? server.arg("tz") : zone;
  tz.trim();
  if (!tz.length()) tz = DEFAULT_TZ;
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.putString("tz", tz);
  server.send(200, "text/html; charset=utf-8",
              "<meta name=viewport content='width=device-width'><body style='font-family:sans-serif;padding:16px'>"
              "<h2>Saved - restarting</h2><p>Join your normal Wi-Fi again, then open "
              "<a href='http://luminaqua.local'>http://luminaqua.local</a> (or the address your router gives it).</p>");
  delay(1500);
  ESP.restart();
}

static void setupClock() {
  long t = server.arg("plain").toInt();
  if (t < 1704067200) return server.send(400, "text/plain", "That time doesn't look right.");
  setClock((time_t)t);
  server.send(200, "text/plain", rtcOk ? "Clock set (and saved to the DS3231)." : "Clock set. Without a DS3231 module "
                                                                                  "it's lost if the power goes off.");
}

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\nLuminAqua starting");

  prefs.begin("luminaqua", false);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  tz = prefs.getString("tz", DEFAULT_TZ);
  setenv("TZ", tz.c_str(), 1);
  tzset();

  // Clock from the DS3231 first, so schedules run right away even before Wi-Fi / internet is back.
  Wire.begin(RTC_SDA, RTC_SCL);
  rtcOk = rtc.begin(&Wire);
  if (rtcOk && !rtc.lostPower()) {
    struct timeval tv = {(time_t)rtc.now().unixtime(), 0};
    settimeofday(&tv, nullptr);
    Serial.println("Clock set from the DS3231");
  } else Serial.println(rtcOk ? "DS3231 found but its time was lost (battery?)" : "No DS3231 clock module");

  WiFi.setHostname(HOSTNAME);
  if (ssid.length()) {
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(ssid.c_str(), pass.c_str());
    Serial.printf("Connecting to %s", ssid.c_str());
    for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) delay(500), Serial.print('.');
    Serial.println();
  }
  if (WiFi.status() == WL_CONNECTED) Serial.printf("On Wi-Fi: http://%s  (http://%s.local)\n", WiFi.localIP().toString().c_str(), HOSTNAME);
  else startAP();  // keeps trying your Wi-Fi in the background too
  wifiChanged = millis();

  sntp_set_time_sync_notification_cb(onNtpSync);
  configTzTime(tz.c_str(), "pool.ntp.org", "time.google.com", "time.nist.gov");

  appBegin(server);
  server.on("/setup", HTTP_GET, setupPage);
  server.on("/setup", HTTP_POST, setupSave);
  server.on("/setup/clock", HTTP_POST, setupClock);
  server.onNotFound([] {
    if (apOn && server.hostHeader() != WiFi.softAPIP().toString() && server.hostHeader() != WiFi.localIP().toString()) {
      server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/setup");  // captive portal
      return server.send(302, "text/plain", "");
    }
    server.send(404, "application/json", "{\"detail\":\"Not Found\"}");
  });
  server.begin();
  if (MDNS.begin(HOSTNAME)) {
    MDNS.addService("http", "tcp", 80);
    mdnsOn = true;
  }
}

void loop() {
  server.handleClient();
  if (apOn) dns.processNextRequest();

  if (ntpSynced) {  // internet time arrived: copy it into the DS3231 for the next power cut
    ntpSynced = false;
    Serial.println("Clock set from the internet");
    if (rtcOk) rtc.adjust(DateTime((uint32_t)time(nullptr)));
  }

  // Setup network: off once your Wi-Fi has been up for 2 minutes (and nobody is on the setup network);
  // back on if your Wi-Fi has been gone for 3 minutes, so you can always reach LuminAqua.
  static bool wasUp = WiFi.status() == WL_CONNECTED;
  bool up = WiFi.status() == WL_CONNECTED;
  if (up != wasUp) {
    wasUp = up;
    wifiChanged = millis();
    if (up) Serial.printf("On Wi-Fi: http://%s\n", WiFi.localIP().toString().c_str());
  }
  if (apOn && up && ssid.length() && millis() - wifiChanged > 120000 && WiFi.softAPgetStationNum() == 0) stopAP();
  if (!apOn && !up && millis() - wifiChanged > 180000) startAP();

  appLoop();
  delay(2);
}
