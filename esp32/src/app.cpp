// LuminAqua core for ESP32 - a port of ../luminaqua/server.py. Same web API, so the same page works.
//
// Model (matches the official app):
//   * Daily timer  = the app's "Mode setting": manual mode + a color + an on/off window + sunrise ramp.
//                    The light runs it on its own. This is the normal mode.
//   * Smooth curve = LuminAqua only: anchor points through the day; LuminAqua sends the interpolated
//                    level every minute. The light's own window = the curve's span, so it still switches
//                    off on time if the ESP32 stops.
//   * Advanced     = the app's "Advanced setting": up to 8 periods stored on the light (optional).
//   * Override     = LuminAqua only: on/off right now for N minutes, then put the normal mode back.
//
// Everything runs in the Arduino loop task, one thing at a time: a web request that talks to the lights
// waits for the Bluetooth writes to finish before it answers (the Pi version does lights in parallel).
#include "app.h"

#include <LittleFS.h>
#include <NimBLEDevice.h>
#include <sys/time.h>
#include <uri/UriBraces.h>

#include <map>

#include "protocol.h"
#include "web_assets.h"

// ---- settings ------------------------------------------------------------------------
static const uint32_t WRITE_GAP_MS = 500;   // between writes (the official app uses 500 ms)
static const double IDLE_DISCONNECT = 45;   // free the light for the phone app after this many idle seconds
static const double CURVE_IDLE = 150;       // stay connected this long between curve updates
static const int SEND_ATTEMPTS = 3;         // tries per send (reconnecting between tries)
static const uint32_t RETRY_DELAY_MS = 2000;
static const double CURVE_STEP = 60;        // seconds between live updates while the curve is changing
static const double CURVE_RETRY = 15;       // if a whole send failed, try the curve step again this soon
static const double CURVE_REFRESH = 300;    // re-send an unchanged level this often while the curve is on
static const double WINDOW_REFRESH = 1800;  // re-send the light's on/off window (the failsafe) this often
static const char *STATE_FILE = "/state.json";

// Defaults for a newly added light: green, 11 AM - 6 PM, no fade; and a starting smooth curve.
static const char *DEFAULT_TIMER =
    R"({"start":"11:00","end":"18:00","ramp":0,"preset":"Green","ch":[46,97,49,100]})";
static const char *DEFAULT_CURVE =
    R"({"mode":"single","preset":"Green","ch":[46,97,49,100],"points":[{"t":"11:00","pct":0},)"
    R"({"t":"12:30","pct":35},{"t":"14:00","pct":65},{"t":"17:00","pct":65},{"t":"18:30","pct":25},{"t":"19:30","pct":0}]})";
// Built-in starters (per-point color): warm, UV-free sunrise/sunset into a low-UV daylight peak.
#define WARM "[75,45,18,0]"
#define DAYLIGHT "[65,79,74,26]"
#define CRISP "[54,71,86,34]"
#define PT(t, pct, ch) "{\"t\":\"" t "\",\"pct\":" #pct ",\"preset\":null,\"ch\":" ch "}"
static const char *CURVE_TEMPLATES =
    "{\"Balanced High-Tech ~65% Peak\":{\"mode\":\"per_point\",\"preset\":null,\"ch\":" DAYLIGHT ",\"points\":["
    PT("11:00", 0, WARM) "," PT("12:00", 25, WARM) "," PT("13:30", 65, DAYLIGHT) ","
    PT("16:30", 65, DAYLIGHT) "," PT("18:00", 25, WARM) "," PT("19:00", 0, WARM) "]},"
    "\"Algae Recovery ~50% Peak\":{\"mode\":\"per_point\",\"preset\":null,\"ch\":" CRISP ",\"points\":["
    PT("12:00", 0, WARM) "," PT("13:00", 20, WARM) "," PT("14:00", 50, CRISP) ","
    PT("17:00", 50, CRISP) "," PT("18:00", 20, WARM) "," PT("18:30", 0, WARM) "]}}";

// Other Week Aqua product families, by advert id. The official app drives each with a different
// command set, so LuminAqua can't control them (yet).
static const struct { uint16_t id; const char *kind; } OTHER_WEEK_IDS[] = {
    {0x4557, "older HJ-series light"}, {0x4757, "4-series light"}, {0x4857, "5-series light"},
    {0x4957, "6-series light"},        {0x5057, "smart plug"},     {0x5157, "8-series device"},
    {0x5257, "9-series light"},
};

static WebServer *srv = nullptr;
static JsonDocument STATE;
static JsonDocument TEMPLATES;

// ---- time ----------------------------------------------------------------------------
bool timeValid() { return time(nullptr) > 1704067200; }  // after 2024-01-01: the clock has been set
static double epochNow() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return tv.tv_sec + tv.tv_usec / 1e6;
}
static double mono() { return esp_timer_get_time() / 1e6; }  // seconds since boot, for pacing
static struct tm localNow() {
  time_t t = time(nullptr);
  struct tm lt;
  localtime_r(&t, &lt);
  return lt;
}
static long tzOffset() {
  time_t t = time(nullptr);
  struct tm lt, gt;
  localtime_r(&t, &lt);
  gmtime_r(&t, &gt);
  int day = lt.tm_yday - gt.tm_yday;
  if (day > 1) day = -1;
  if (day < -1) day = 1;
  return day * 86400L + (lt.tm_hour - gt.tm_hour) * 3600L + (lt.tm_min - gt.tm_min) * 60L;
}

// ---- lights over Bluetooth -------------------------------------------------------------
struct Light {
  String mac;
  uint8_t addrType = BLE_ADDR_PUBLIC;
  NimBLEClient *client = nullptr;
  NimBLERemoteCharacteristic *chr = nullptr;
  double lastUsed = 0;              // mono
  double lastSeen = 0, lastOk = 0;  // epoch (0 = never)
  int rssi = 0;
  bool hasRssi = false;
  String lastError;
  bool hasCurveRaw = false;  // false = curve level must be resent
  P::Raw curveRaw{};
  double curveSent = 0, levelSent = 0, windowSent = 0;  // mono

  bool connected() { return client && client->isConnected(); }

  void drop() {
    if (client) {
      if (client->isConnected()) client->disconnect();
      NimBLEDevice::deleteClient(client);
    }
    client = nullptr;
    chr = nullptr;
  }

  bool connect(String &err) {
    if (connected() && chr) return true;
    drop();
    client = NimBLEDevice::createClient();
    client->setConnectTimeout(12);
    if (!client->connect(NimBLEAddress(std::string(mac.c_str()), addrType))) {
      err = "not found (out of range, or the phone app is connected)";
      drop();
      return false;
    }
    NimBLERemoteService *svc = client->getService(P::SERVICE);
    chr = svc ? svc->getCharacteristic(P::WRITE_CHAR) : nullptr;
    if (!chr) {
      err = "failed to discover services, device disconnected";
      drop();
      return false;
    }
    Serial.printf("%s connected\n", mac.c_str());
    return true;
  }

  // Connect if needed and write; on any Bluetooth error reconnect and retry (SEND_ATTEMPTS).
  bool send(const P::Cmds &cmds) {
    String err;
    for (int attempt = 0; attempt < SEND_ATTEMPTS; attempt++) {
      bool ok = connect(err);
      for (size_t i = 0; ok && i < cmds.size(); i++) {
        if (!chr->writeValue(cmds[i].data(), 8, false)) {
          ok = false;
          err = "write failed (connection dropped)";
          break;
        }
        Serial.printf("%s -> ", mac.c_str());
        for (uint8_t b : cmds[i]) Serial.printf("%02x", b);
        Serial.println();
        delay(WRITE_GAP_MS);
      }
      if (ok) {
        lastUsed = mono();
        lastOk = timeValid() ? epochNow() : 0;
        lastError = "";
        return true;
      }
      Serial.printf("%s attempt %d failed: %s\n", mac.c_str(), attempt + 1, err.c_str());
      drop();
      if (attempt < SEND_ATTEMPTS - 1) delay(RETRY_DELAY_MS);
    }
    lastError = err;
    return false;
  }
};

static std::map<String, Light *> LIGHTS;
static std::map<String, uint8_t> SEEN_ADDR_TYPES;  // from scans, for adding lights

// ---- saved state ---------------------------------------------------------------------
static void saveState() {
  File f = LittleFS.open("/state.tmp", "w");
  if (!f) return;
  serializeJson(STATE, f);
  f.close();
  if (!LittleFS.rename("/state.tmp", STATE_FILE)) {
    LittleFS.remove(STATE_FILE);
    LittleFS.rename("/state.tmp", STATE_FILE);
  }
}

static void defaultLight(JsonObject light, const String &name) {
  light["name"] = name;
  JsonDocument t, c;
  deserializeJson(t, DEFAULT_TIMER);
  deserializeJson(c, DEFAULT_CURVE);
  light["timer"] = t;
  light["mode"] = "timer";  // "timer" | "curve" | "advanced"
  light["curve"] = c;
  light["advanced"].to<JsonArray>();
  light["override"] = nullptr;  // {until, on, ch, preset}
}

static bool validCh(JsonVariantConst v);
static bool goodCurve(JsonVariantConst c) {
  if (!validCh(c["ch"]) || !c["mode"].is<const char *>() || c["points"].size() < 2) return false;
  for (JsonVariantConst p : c["points"].as<JsonArrayConst>())
    if (!p["t"].is<const char *>() || !p["pct"].is<float>() || !(p["ch"].isNull() || validCh(p["ch"]))) return false;
  return true;
}
// Earlier ESP32 builds could save timers, curves and colors without their channel values (or with
// garbled text), which broke the page. Put defaults back for anything unusable; good data is kept.
static void repairState() {
  bool fixed = false;
  for (JsonPair kv : STATE["lights"].as<JsonObject>()) {
    JsonObject s = kv.value();
    JsonDocument t, c;
    deserializeJson(t, DEFAULT_TIMER);
    deserializeJson(c, DEFAULT_CURVE);
    if (!validCh(s["timer"]["ch"]) || !s["timer"]["start"].is<const char *>() || !s["timer"]["end"].is<const char *>())
      s["timer"] = t, fixed = true;
    if (!goodCurve(s["curve"])) s["curve"] = c, fixed = true;
    const char *mode = s["mode"] | "";
    if (strcmp(mode, "timer") && strcmp(mode, "curve") && strcmp(mode, "advanced")) s["mode"] = "timer", fixed = true;
    if (!s["advanced"].is<JsonArray>()) s["advanced"].to<JsonArray>(), fixed = true;
    if (!s["override"].isNull() && !validCh(s["override"]["ch"])) s["override"] = nullptr, fixed = true;
  }
  std::vector<String> bad;
  for (JsonPair kv : STATE["presets"].as<JsonObject>())
    if (!validCh(kv.value())) bad.push_back(kv.key().c_str());
  for (auto &n : bad) STATE["presets"].remove(n), fixed = true;
  bad.clear();
  for (JsonPair kv : STATE["curve_profiles"].as<JsonObject>())
    if (!goodCurve(kv.value())) bad.push_back(kv.key().c_str());
  for (auto &n : bad) STATE["curve_profiles"].remove(n), fixed = true;
  if (fixed) {
    Serial.println("Repaired saved settings from an older version");
    saveState();
  }
}

static void loadState() {
  bool ok = false;
  if (LittleFS.exists(STATE_FILE)) {
    File f = LittleFS.open(STATE_FILE, "r");
    ok = f && !deserializeJson(STATE, f);
    if (f) f.close();
    if (!ok) Serial.println("state.json unreadable, using defaults");
  }
  if (!ok) {
    STATE.clear();
    deserializeJson(STATE, R"({"lights":{},"presets":{"Moonlight":[0,0,8,0],"Feeding":[60,60,60,0]},"curve_profiles":{}})");
  }
  if (!STATE["lights"].is<JsonObject>()) STATE["lights"].to<JsonObject>();
  if (!STATE["presets"].is<JsonObject>()) STATE["presets"].to<JsonObject>();
  if (!STATE["curve_profiles"].is<JsonObject>()) STATE["curve_profiles"].to<JsonObject>();
  repairState();
  for (JsonPair kv : STATE["lights"].as<JsonObject>()) {
    Light *L = new Light();
    L->mac = kv.key().c_str();
    L->addrType = kv.value()["addr_type"] | (int)BLE_ADDR_PUBLIC;
    LIGHTS[L->mac] = L;
  }
}

static JsonObject lightState(const String &mac) { return STATE["lights"][mac]; }

// ---- HTTP helpers --------------------------------------------------------------------
static void sendJson(int code, const JsonDocument &d) {
  String s;
  serializeJson(d, s);
  srv->send(code, "application/json", s);
}
static void sendErr(int code, const String &msg) {
  JsonDocument d;
  d["detail"] = msg;
  sendJson(code, d);
}
static bool readBody(JsonDocument &d) {
  if (deserializeJson(d, srv->arg("plain"))) {
    sendErr(400, "invalid JSON");
    return false;
  }
  return true;
}
static String urlDecode(const String &s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '%' && i + 2 < s.length()) {
      out += (char)strtol(s.substring(i + 1, i + 3).c_str(), nullptr, 16);
      i += 2;
    } else out += c == '+' ? ' ' : c;
  }
  return out;
}
static void sendGz(const uint8_t *data, size_t len, const char *type, bool cache) {
  srv->sendHeader("Content-Encoding", "gzip");
  if (cache) srv->sendHeader("Cache-Control", "public, max-age=86400");
  srv->send_P(200, type, (const char *)data, len);
}

// ---- validation (the Pi version's pydantic models) -------------------------------------
static bool validCh(JsonVariantConst v) {
  if (!v.is<JsonArrayConst>() || v.size() != 4) return false;
  for (JsonVariantConst x : v.as<JsonArrayConst>())
    if (!x.is<float>() || x.as<float>() < 0 || x.as<float>() > 100) return false;
  return true;
}
static bool validTime(JsonVariantConst v) { return v.is<const char *>() && P::parseHM(v) >= 0; }
// Both take the destination as written (t["ch"], o["preset"], ...): converting a missing member to
// JsonVariant first would give a null variant and silently drop the value.
template <typename Dst>
static void copyCh(Dst dst, JsonVariantConst src) {
  JsonArray a = dst.template to<JsonArray>();
  for (JsonVariantConst x : src.as<JsonArrayConst>()) a.add(x.as<float>());
}
// Stores the preset's own name (a constant), never a pointer into the request body: ArduinoJson keeps
// a const char* by pointer, and the body is freed when the request ends.
template <typename Dst>
static void factoryOrNull(Dst dst, JsonVariantConst preset) {
  const P::Preset *p = P::findPreset(preset.as<const char *>());
  if (p) dst.set(p->name);
  else dst.set(nullptr);
}

// Clean copy of a curve, or an error message.
static String cleanCurve(JsonVariantConst in, JsonObject out) {
  const char *mode = in["mode"] | "single";
  if (strcmp(mode, "single") && strcmp(mode, "per_point")) return "mode must be single or per_point";
  JsonArrayConst pts = in["points"];
  if (pts.isNull() || pts.size() < 2 || pts.size() > 24) return "a curve needs 2-24 points";
  if (!validCh(in["ch"])) return "channel values must be 0-100";
  out["mode"] = strcmp(mode, "single") ? "per_point" : "single";  // constants, not the body's string
  JsonArray op = out["points"].to<JsonArray>();
  int prev = -1;
  for (JsonVariantConst p : pts) {
    if (!validTime(p["t"])) return "bad time";
    float pct = p["pct"] | -1.0f;
    if (pct < 0 || pct > 100) return "brightness must be 0-100";
    int m = P::parseHM(p["t"]);
    if (m <= prev) return "points must be in time order, each later than the one before";
    prev = m;
    JsonObject o = op.add<JsonObject>();
    o["t"] = p["t"];
    o["pct"] = pct;
    factoryOrNull(o["preset"], p["preset"]);
    if (p["ch"].isNull()) o["ch"] = nullptr;
    else if (!validCh(p["ch"])) return "channel values must be 0-100";
    else copyCh(o["ch"], p["ch"]);
  }
  factoryOrNull(out["preset"], in["preset"]);
  copyCh(out["ch"], in["ch"]);
  return "";
}

// Targets -> macs (none = all lights). Sends 404 and returns false for unknown lights.
static bool resolve(JsonVariantConst targets, std::vector<String> &macs) {
  macs.clear();
  String unknown;
  if (targets.is<JsonArrayConst>() && targets.size()) {
    for (JsonVariantConst t : targets.as<JsonArrayConst>()) {
      String m = t.as<String>();
      m.toUpperCase();
      if (!LIGHTS.count(m)) unknown += (unknown.length() ? ", '" : "'") + m + "'";
      macs.push_back(m);
    }
  } else
    for (auto &kv : LIGHTS) macs.push_back(kv.first);
  if (unknown.length()) {
    sendErr(404, "unknown light(s): [" + unknown + "]");
    return false;
  }
  return true;
}

// ---- schedule logic ------------------------------------------------------------------
// What this light should run when it has no override.
static P::Cmds normalCmds(const String &mac) {
  JsonObject s = lightState(mac);
  Light *L = LIGHTS[mac];
  L->hasCurveRaw = false;  // anything sent now may change the level; recompute the curve
  struct tm now = localNow();
  const char *mode = s["mode"] | "timer";
  if (!strcmp(mode, "curve")) {
    L->curveRaw = P::curveRaw(s["curve"], P::minuteOfDay(now));
    L->hasCurveRaw = true;
    L->curveSent = L->levelSent = L->windowSent = mono();
    return P::curveStart(s["curve"], now);
  }
  return !strcmp(mode, "timer") ? P::dailyTimer(s["timer"], now) : P::advancedMode(now);
}

// Curve mode, no override, and inside the curve's span (the light is off outside it).
static bool curveActive(const String &mac) {
  JsonObject s = lightState(mac);
  if (strcmp(s["mode"] | "", "curve") || !s["override"].isNull() || !timeValid()) return false;
  int a, b;
  P::curveWindow(s["curve"], a, b);
  float m = P::minuteOfDay(localNow());
  return a <= m && m <= b;
}

// Each light gets its own commands, one light after another. Results: {mac: "ok" | error}.
static bool sendEach(const std::vector<std::pair<String, P::Cmds>> &jobs, JsonObject out) {
  bool any = false;
  for (auto &j : jobs) {
    bool ok = LIGHTS[j.first]->send(j.second);
    out[j.first] = ok ? "ok" : (j.first + ": " + LIGHTS[j.first]->lastError);
    any |= ok;
  }
  return any || jobs.empty();
}

// Send and answer the request: 200 with results if any light got it, else 502 like the Pi version.
static void sendAndReply(const std::vector<std::pair<String, P::Cmds>> &jobs, JsonDocument &res) {
  JsonDocument r;
  bool any = sendEach(jobs, r.to<JsonObject>());
  if (!any) {
    JsonDocument e;
    e["detail"] = r;
    sendJson(502, e);
    return;
  }
  for (JsonPair kv : r.as<JsonObject>()) res[kv.key()] = kv.value();
  sendJson(200, res);
}

static void endOverride(const std::vector<String> &macs, JsonObject out) {
  for (auto &m : macs) lightState(m)["override"] = nullptr;
  saveState();
  std::vector<std::pair<String, P::Cmds>> jobs;
  for (auto &m : macs) jobs.push_back({m, normalCmds(m)});
  sendEach(jobs, out);
}

// Once a minute per curve light: send the interpolated level when it changed (or is due a refresh),
// re-send the failsafe window when due, and send 0 once after the curve ends.
static void curveTick() {
  for (auto &kv : LIGHTS) {
    const String &mac = kv.first;
    Light *L = kv.second;
    JsonObject s = lightState(mac);
    double now = mono();
    if (strcmp(s["mode"] | "", "curve") || !s["override"].isNull() || now - L->curveSent < CURVE_STEP) continue;
    P::Raw raw = P::curveRaw(s["curve"], P::minuteOfDay(localNow()));  // 0,0,0,0 outside the curve
    bool active = curveActive(mac), sentLevel = false, sentWindow = false;
    P::Cmds cmds;
    if (!L->hasCurveRaw || raw != L->curveRaw || (active && now - L->levelSent >= CURVE_REFRESH)) {
      cmds.push_back(P::rawLevels(raw));
      sentLevel = true;
    }
    if (active && now - L->windowSent >= WINDOW_REFRESH) {
      int a, b;
      P::curveWindow(s["curve"], a, b);
      cmds.push_back(P::manualWindow(a, b, 0));
      sentWindow = true;
    }
    if (cmds.empty()) continue;
    double t = mono();
    if (L->send(cmds)) {
      L->curveSent = t;
      if (sentLevel) L->curveRaw = raw, L->hasCurveRaw = true, L->levelSent = t;
      if (sentWindow) L->windowSent = t;
    } else {  // every retry failed: try this step again soon instead of skipping a whole minute
      L->curveSent = t - CURVE_STEP + CURVE_RETRY;
      Serial.printf("%s curve step failed, retrying in %.0fs\n", mac.c_str(), CURVE_RETRY);
    }
  }
}

static void scanFor(uint32_t seconds, JsonArray devices) {
  for (auto &kv : LIGHTS) kv.second->drop();  // our own links stop lights advertising
  NimBLEScan *scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  scan->setInterval(100);
  scan->setWindow(60);  // leave radio time for Wi-Fi (they share one radio)
  NimBLEScanResults found = scan->start(seconds, false);
  for (int i = 0; i < found.getCount(); i++) {
    NimBLEAdvertisedDevice d = found.getDevice(i);
    if (!d.haveManufacturerData()) continue;
    std::string md = d.getManufacturerData();
    if (md.size() < 2) continue;
    uint16_t id = (uint8_t)md[0] | ((uint8_t)md[1] << 8);
    const char *support = nullptr, *kind = nullptr;
    if (id == P::WEK_COMPANY_ID) support = "supported";
    else
      for (auto &o : OTHER_WEEK_IDS)
        if (o.id == id) support = "unsupported", kind = o.kind;
    if (!support) continue;
    String mac = d.getAddress().toString().c_str();
    mac.toUpperCase();
    SEEN_ADDR_TYPES[mac] = d.getAddress().getType();
    if (LIGHTS.count(mac)) {
      LIGHTS[mac]->rssi = d.getRSSI();
      LIGHTS[mac]->hasRssi = true;
      LIGHTS[mac]->lastSeen = timeValid() ? epochNow() : 0;
    }
    if (devices.isNull()) continue;
    JsonObject o = devices.add<JsonObject>();
    o["mac"] = mac;
    o["name"] = d.haveName() ? String(d.getName().c_str()) : String("Week Aqua light");
    o["rssi"] = d.getRSSI();
    o["support"] = support;
    o["kind"] = kind ? kind : (const char *)nullptr;
    o["added"] = LIGHTS.count(mac) > 0;
  }
  scan->clearResults();
}

// ---- API handlers ------------------------------------------------------------------
static void apiState() {
  JsonDocument d;
  struct tm now = localNow();
  float minute = P::minuteOfDay(now);
  JsonArray lights = d["lights"].to<JsonArray>();
  for (JsonPair kv : STATE["lights"].as<JsonObject>()) {
    String mac = kv.key().c_str();
    JsonObject s = kv.value();
    Light *L = LIGHTS[mac];
    JsonObject o = lights.add<JsonObject>();
    o["mac"] = mac;
    o["name"] = s["name"];
    o["connected"] = L->connected();
    if (L->hasRssi) o["rssi"] = L->rssi; else o["rssi"] = nullptr;
    if (L->lastSeen) o["last_seen"] = L->lastSeen; else o["last_seen"] = nullptr;
    if (L->lastOk) o["last_ok"] = L->lastOk; else o["last_ok"] = nullptr;
    if (L->lastError.length()) o["last_error"] = L->lastError; else o["last_error"] = nullptr;
    o["timer"] = s["timer"];
    o["mode"] = s["mode"];
    o["advanced"] = s["advanced"];
    o["override"] = s["override"];
    o["curve"] = s["curve"];
    o["curve_now"] = roundf(P::curvePct(s["curve"]["points"], minute) * 10) / 10;
    P::Raw raw = P::curveRaw(s["curve"], minute);
    JsonArray cn = o["curve_now_ch"].to<JsonArray>();
    for (int v : raw) cn.add(P::rawPct1(v));
    float peak = 0;
    for (JsonVariantConst p : s["curve"]["points"].as<JsonArrayConst>()) peak = std::max(peak, p["pct"].as<float>());
    o["curve_peak"] = peak;
  }
  d["presets"] = STATE["presets"];
  JsonObject ap = d["app_presets"].to<JsonObject>(), apr = d["app_presets_raw"].to<JsonObject>();
  for (auto &p : P::APP_PRESETS) {
    JsonArray a = ap[p.name].to<JsonArray>(), r = apr[p.name].to<JsonArray>();
    for (int v : p.raw) a.add(P::rawToPct(v)), r.add(v);
  }
  d["max_level"] = P::MAX_LEVEL;
  JsonArray pw = d["power_weights"].to<JsonArray>();
  for (float w : P::POWER_WEIGHTS) pw.add(w);
  d["max_power"] = P::MAX_POWER;
  JsonDocument tpl;
  JsonDocument dc;
  deserializeJson(dc, DEFAULT_CURVE);
  tpl.set(TEMPLATES);
  tpl["Simple Green (single color)"] = dc;
  d["curve_templates"] = tpl;
  d["curve_profiles"] = STATE["curve_profiles"];
  JsonArray rh = d["ramp_hours"].to<JsonArray>();
  for (float h : P::RAMP_HOURS) rh.add(h);
  d["now"] = epochNow();
  d["tz_offset"] = tzOffset();
  char tzn[16];
  strftime(tzn, sizeof tzn, "%Z", &now);
  d["tz_name"] = tzn;
  d["clock_ok"] = timeValid();
  sendJson(200, d);
}

static bool needClock() {
  if (timeValid()) return true;
  sendErr(503, "LuminAqua's clock isn't set yet (no internet time and no DS3231 clock module). "
               "Open /setup to set it from this device.");
  return false;
}

// Saves a timer or curve for the chosen lights and switches them to it. A light with an override
// running keeps it; the new mode takes over when it ends.
static void saveModeAndSend(const std::vector<String> &macs, const char *mode, const char *key, JsonVariantConst value) {
  for (auto &m : macs) {
    lightState(m)[key] = value;
    lightState(m)["mode"] = mode;
  }
  saveState();
  std::vector<std::pair<String, P::Cmds>> jobs;
  String waiting;
  for (auto &m : macs) {
    if (lightState(m)["override"].isNull()) jobs.push_back({m, normalCmds(m)});
    else waiting += (waiting.length() ? ", " : "") + lightState(m)["name"].as<String>();
  }
  JsonDocument res;
  if (waiting.length()) res["note"] = "Saved. " + waiting + " keeps its temporary setting until it ends.";
  sendAndReply(jobs, res);
}

static void apiTimer() {
  JsonDocument b;
  std::vector<String> macs;
  if (!readBody(b) || !needClock() || !resolve(b["targets"], macs)) return;
  if (!validTime(b["start"]) || !validTime(b["end"])) return sendErr(422, "bad time");
  int ramp = b["ramp"] | 0;
  if (ramp < 0 || ramp > 5) return sendErr(422, "ramp index must be 0-5");
  if (!validCh(b["ch"])) return sendErr(422, "channel values must be 0-100");
  JsonDocument t;
  t["start"] = b["start"];
  t["end"] = b["end"];
  t["ramp"] = ramp;
  factoryOrNull(t["preset"], b["preset"]);
  copyCh(t["ch"], b["ch"]);
  saveModeAndSend(macs, "timer", "timer", t);
}

static void apiCurve() {
  JsonDocument b;
  std::vector<String> macs;
  if (!readBody(b) || !needClock() || !resolve(b["targets"], macs)) return;
  JsonDocument c;
  String err = cleanCurve(b, c.to<JsonObject>());
  if (err.length()) return sendErr(422, err);
  saveModeAndSend(macs, "curve", "curve", c);
}

static void apiOverride() {
  JsonDocument b;
  std::vector<String> macs;
  if (!readBody(b) || !needClock() || !resolve(b["targets"], macs)) return;
  bool on = b["on"] | true;
  int minutes = b["minutes"] | 0;
  if (minutes < 1 || minutes > 24 * 60) return sendErr(422, "minutes must be 1-1440");
  JsonDocument ch;
  if (on && !b["ch"].isNull()) {
    if (!validCh(b["ch"])) return sendErr(422, "channel values must be 0-100");
    copyCh(ch.to<JsonVariant>(), b["ch"]);
  } else deserializeJson(ch, "[0,0,0,0]");
  const char *preset = on ? b["preset"].as<const char *>() : nullptr;
  std::vector<std::pair<String, P::Cmds>> jobs;
  for (auto &m : macs) jobs.push_back({m, P::force(P::chOf(ch), preset)});
  JsonDocument r;
  bool any = sendEach(jobs, r.to<JsonObject>());
  double until = epochNow() + minutes * 60.0;
  for (auto &m : macs) {
    if (r[m] != "ok") continue;
    JsonObject o = lightState(m)["override"].to<JsonObject>();
    o["until"] = until;
    o["on"] = on;
    o["ch"] = ch;
    if (preset) o["preset"] = String(preset); else o["preset"] = nullptr;  // a copy: the body is freed after
  }
  saveState();
  if (!any) {
    JsonDocument e;
    e["detail"] = r;
    return sendJson(502, e);
  }
  sendJson(200, r);
}

static void apiNormal() {
  JsonDocument b;
  std::vector<String> macs;
  if (!readBody(b) || !needClock() || !resolve(b["targets"], macs)) return;
  JsonDocument r;
  endOverride(macs, r.to<JsonObject>());
  sendJson(200, r);
}

static void apiAdvanced() {
  JsonDocument b;
  std::vector<String> macs;
  if (!readBody(b) || !needClock() || !resolve(b["targets"], macs)) return;
  JsonArrayConst slots = b["slots"];
  if (slots.isNull() || slots.size() > (size_t)P::SLOTS) return sendErr(422, "up to 8 periods");
  JsonDocument clean;
  JsonArray cs = clean.to<JsonArray>();
  for (JsonVariantConst s : slots) {
    if (!validTime(s["start"]) || !validTime(s["end"])) return sendErr(422, "bad time");
    if (!validCh(s["ch"])) return sendErr(422, "channel values must be 0-100");
    JsonObject o = cs.add<JsonObject>();
    o["start"] = s["start"];
    o["end"] = s["end"];
    copyCh(o["ch"], s["ch"]);
  }
  struct tm now = localNow();
  P::Cmds cmds = P::timeSync(now);
  P::append(cmds, P::writeSchedule(cs));
  cmds.push_back(P::modeAuto());
  std::vector<std::pair<String, P::Cmds>> jobs;
  for (auto &m : macs) jobs.push_back({m, cmds});
  JsonDocument r;
  bool any = sendEach(jobs, r.to<JsonObject>());
  for (auto &m : macs) {
    if (r[m] != "ok") continue;
    JsonObject s = lightState(m);
    s["advanced"] = clean;
    s["mode"] = "advanced";
    s["override"] = nullptr;
  }
  saveState();
  if (!any) {
    JsonDocument e;
    e["detail"] = r;
    return sendJson(502, e);
  }
  sendJson(200, r);
}

static void apiSaveProfile() {
  JsonDocument b;
  if (!readBody(b)) return;
  String name = b["name"] | "";
  name.trim();
  if (!name.length() || name.length() > 60) return sendErr(422, "name must be 1-60 characters");
  JsonDocument c;
  String err = cleanCurve(b["curve"], c.to<JsonObject>());
  if (err.length()) return sendErr(422, err);
  STATE["curve_profiles"][name] = c;
  saveState();
  JsonDocument r;
  r.set(STATE["curve_profiles"]);
  sendJson(200, r);
}

static void apiDeleteProfile() {
  STATE["curve_profiles"].remove(urlDecode(srv->pathArg(0)));
  saveState();
  JsonDocument r;
  r.set(STATE["curve_profiles"]);
  sendJson(200, r);
}

static void apiSavePreset() {
  JsonDocument b;
  if (!readBody(b)) return;
  String name = b["name"] | "";
  if (!name.length() || name.length() > 40) return sendErr(422, "name must be 1-40 characters");
  if (!validCh(b["ch"])) return sendErr(422, "channel values must be 0-100");
  copyCh(STATE["presets"][name], b["ch"]);
  saveState();
  JsonDocument r;
  r.set(STATE["presets"]);
  sendJson(200, r);
}

static void apiDeletePreset() {
  STATE["presets"].remove(urlDecode(srv->pathArg(0)));
  saveState();
  JsonDocument r;
  r.set(STATE["presets"]);
  sendJson(200, r);
}

// Look for nearby lights. Compatible (WEK family) ones first; other Week Aqua products are listed as
// not supported. A light that is connected to a phone app does not show up until the app lets go.
static void apiScan() {
  float secs = srv->hasArg("seconds") ? srv->arg("seconds").toFloat() : 8;
  secs = std::max(3.0f, std::min(20.0f, secs));
  JsonDocument d;
  JsonArray devs = d["devices"].to<JsonArray>();
  scanFor((uint32_t)secs, devs);
  // supported first, then strongest signal
  std::vector<JsonObject> v;
  for (JsonObject o : devs) v.push_back(o);
  std::stable_sort(v.begin(), v.end(), [](JsonObject a, JsonObject b) {
    bool sa = a["support"] == "supported", sb = b["support"] == "supported";
    if (sa != sb) return sa;
    return (a["rssi"] | -999) > (b["rssi"] | -999);
  });
  JsonDocument out;
  JsonArray od = out["devices"].to<JsonArray>();
  for (auto &o : v) od.add(o);
  sendJson(200, out);
}

static bool validMac(const String &m) {
  if (m.length() != 17) return false;
  for (int i = 0; i < 17; i++)
    if (i % 3 == 2 ? m[i] != ':' : !isxdigit(m[i])) return false;
  return true;
}

// Add a light. It starts on the default daily timer (sent now, so the light and LuminAqua agree).
static void apiAddLight() {
  JsonDocument b;
  if (!readBody(b)) return;
  String mac = b["mac"] | "", name = b["name"] | "";
  mac.toUpperCase();
  name.trim();
  if (!validMac(mac)) return sendErr(422, "bad Bluetooth address");
  if (!name.length() || name.length() > 40) return sendErr(422, "name must be 1-40 characters");
  if (LIGHTS.count(mac)) return sendErr(409, lightState(mac)["name"].as<String>() + " is already added");
  JsonObject light = STATE["lights"][mac].to<JsonObject>();
  defaultLight(light, name);
  Light *L = new Light();
  L->mac = mac;
  if (SEEN_ADDR_TYPES.count(mac)) L->addrType = SEEN_ADDR_TYPES[mac];
  light["addr_type"] = L->addrType;
  LIGHTS[mac] = L;
  saveState();
  JsonDocument r;
  if (!timeValid() || !L->send(normalCmds(mac))) {  // saved anyway; the user can retry from the page
    r[mac] = timeValid() ? L->lastError : String("clock not set yet");
    r["note"] = "Added " + name + ", but couldn't reach it yet - save a schedule once it's in range.";
  } else r[mac] = "ok";
  sendJson(200, r);
}

static void apiRemoveLight() {
  String mac = urlDecode(srv->pathArg(0));
  mac.toUpperCase();
  if (!LIGHTS.count(mac)) return sendErr(404, "Not Found");
  LIGHTS[mac]->drop();
  delete LIGHTS[mac];
  LIGHTS.erase(mac);
  STATE["lights"].remove(mac);
  saveState();
  JsonDocument r;
  r["ok"] = true;
  sendJson(200, r);
}

static void apiRename() {
  String mac = urlDecode(srv->pathArg(0));
  mac.toUpperCase();
  if (!LIGHTS.count(mac)) return sendErr(404, "Not Found");
  JsonDocument b;
  if (!readBody(b)) return;
  String name = b["name"] | "";
  name.trim();
  if (!name.length() || name.length() > 40) return sendErr(422, "name must be 1-40 characters");
  lightState(mac)["name"] = name;
  saveState();
  JsonDocument r;
  r["ok"] = true;
  sendJson(200, r);
}

// ---- setup + background loop ---------------------------------------------------------
void appBegin(WebServer &server) {
  srv = &server;
  if (!LittleFS.begin(true)) Serial.println("LittleFS mount failed");
  deserializeJson(TEMPLATES, CURVE_TEMPLATES);
  loadState();
  NimBLEDevice::init("LuminAqua");
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);

  server.on("/", HTTP_GET, [] { sendGz(INDEX_HTML, INDEX_HTML_LEN, INDEX_HTML_TYPE, false); });
  server.on("/favicon.ico", HTTP_GET, [] { sendGz(FAVICON_PNG, FAVICON_PNG_LEN, FAVICON_PNG_TYPE, true); });
  server.on("/favicon.png", HTTP_GET, [] { sendGz(FAVICON_PNG, FAVICON_PNG_LEN, FAVICON_PNG_TYPE, true); });
  server.on("/apple-touch-icon.png", HTTP_GET,
            [] { sendGz(APPLE_TOUCH_ICON_PNG, APPLE_TOUCH_ICON_PNG_LEN, APPLE_TOUCH_ICON_PNG_TYPE, true); });
  server.on("/icon-192.png", HTTP_GET, [] { sendGz(ICON_192_PNG, ICON_192_PNG_LEN, ICON_192_PNG_TYPE, true); });

  server.on("/api/state", HTTP_GET, apiState);
  server.on("/api/timer", HTTP_POST, apiTimer);
  server.on("/api/curve", HTTP_POST, apiCurve);
  server.on("/api/override", HTTP_POST, apiOverride);
  server.on("/api/normal", HTTP_POST, apiNormal);
  server.on("/api/advanced", HTTP_POST, apiAdvanced);
  server.on("/api/curve_profiles", HTTP_POST, apiSaveProfile);
  server.on(UriBraces("/api/curve_profiles/{}"), HTTP_DELETE, apiDeleteProfile);
  server.on("/api/presets", HTTP_POST, apiSavePreset);
  server.on(UriBraces("/api/presets/{}"), HTTP_DELETE, apiDeletePreset);
  server.on("/api/scan", HTTP_GET, apiScan);
  server.on("/api/lights", HTTP_POST, apiAddLight);
  server.on(UriBraces("/api/lights/{}/name"), HTTP_POST, apiRename);
  server.on(UriBraces("/api/lights/{}"), HTTP_DELETE, apiRemoveLight);
}

void appLoop() {
  static double lastRun = -10, lastScan = 0;
  static int lastSyncDay = -1;
  static bool startedUp = false;
  double now = mono();
  if (now - lastRun < 5) return;
  lastRun = now;

  if (!timeValid()) return;  // nothing time-based can run until the clock is set
  struct tm lt = localNow();
  if (!startedUp) {  // after a reboot / power cut: curve lights get today's level and window again,
    startedUp = true;  // the others get the time (their own schedules run on the light's clock)
    for (auto &kv : LIGHTS) {
      JsonObject s = lightState(kv.first);
      bool curve = !strcmp(s["mode"] | "", "curve") && s["override"].isNull();
      kv.second->send(curve ? normalCmds(kv.first) : P::timeSync(lt));
    }
  }
  for (auto &kv : LIGHTS) {  // free each light for the phone app when idle
    Light *L = kv.second;
    double idle = curveActive(kv.first) ? CURVE_IDLE : IDLE_DISCONNECT;
    if (L->connected() && mono() - L->lastUsed > idle) L->drop();
  }
  curveTick();

  std::vector<String> expired;
  for (JsonPair kv : STATE["lights"].as<JsonObject>())
    if (!kv.value()["override"].isNull() && epochNow() >= kv.value()["override"]["until"].as<double>())
      expired.push_back(kv.key().c_str());
  if (!expired.empty()) {
    Serial.println("override expired, restoring normal mode");
    JsonDocument r;
    endOverride(expired, r.to<JsonObject>());
  }

  if (lt.tm_hour == 3 && lastSyncDay != lt.tm_yday) {  // keep the lights' clocks accurate
    lastSyncDay = lt.tm_yday;
    for (auto &kv : LIGHTS) kv.second->send(P::timeSync(localNow()));
  }

  bool anyConnected = false;
  for (auto &kv : LIGHTS) anyConnected |= kv.second->connected();
  if (!LIGHTS.empty() && !anyConnected && mono() - lastScan > 60) {  // signal strength for the page
    lastScan = mono();
    scanFor(3, JsonArray());
  }
}
