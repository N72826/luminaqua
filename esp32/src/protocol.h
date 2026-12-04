// WEEK AQUA "WEK" family BLE protocol - a port of ../luminaqua/protocol.py (see PROTOCOL.md).
// Every command is 8 bytes written without response to FFF2; unused bytes are 0x55.
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <array>
#include <cmath>
#include <ctime>
#include <vector>

namespace P {

static const char *SERVICE = "0000fff0-0000-1000-8000-00805f9b34fb";
static const char *WRITE_CHAR = "0000fff2-0000-1000-8000-00805f9b34fb";
static const uint16_t WEK_COMPANY_ID = 0x4657;  // advert manufacturer id (raw bytes 57 46, "WF")
static const uint8_t PAD = 0x55;
static const int MAX_LEVEL = 235;  // 0xEB = 100 %
static const int SLOTS = 8;
static const double POWER_WEIGHTS[4] = {0.39, 0.41, 0.53, 0.11};  // R, G, B, UV
static const double MAX_POWER = 100.0;
static const double RAMP_HOURS[6] = {0, 0.5, 1, 1.5, 2, 2.5};

using Cmd = std::array<uint8_t, 8>;
using Cmds = std::vector<Cmd>;
using Raw = std::array<int, 4>;
using Pct = std::array<double, 4>;

struct Preset {
  const char *name;
  Raw raw;
};
// The official app's 12 "Preset Modes" for WEK lights (R G B UV, raw 0-235), in app order.
static const Preset APP_PRESETS[12] = {
    {"Green", {0x6C, 0xE3, 0x73, 0xEB}},   {"Red", {0xA7, 0xB9, 0x74, 0xEB}},
    {"Mixed", {0x79, 0xDF, 0x74, 0xEB}},   {"Gorgeous", {0xC1, 0x5E, 0xBC, 0xEB}},
    {"Colorful", {0xEB, 0x5E, 0x94, 0xEB}}, {"Algae", {0xA3, 0xEB, 0x70, 0x00}},
    {"Nature", {0x77, 0xEB, 0x77, 0x00}},  {"Elegant", {0x83, 0xEB, 0x85, 0x00}},
    {"Brisk", {0x5E, 0xEB, 0x5E, 0x00}},   {"Fresh", {0x59, 0xEB, 0x60, 0x00}},
    {"Enjoy", {0x6E, 0xEB, 0x65, 0x00}},   {"White", {0x7E, 0xEB, 0x69, 0x00}},
};

inline const Preset *findPreset(const char *name) {
  if (!name) return nullptr;
  for (auto &p : APP_PRESETS)
    if (strcmp(p.name, name) == 0) return &p;
  return nullptr;
}

// Python's round(): halves go to the even number (70.5 -> 70), so both versions send identical bytes.
inline int pyRound(double x) { return (int)nearbyint(x); }

inline uint8_t bcd(int n) { return (uint8_t)(((n / 10) << 4) | (n % 10)); }

// "HH:MM" -> minutes of the day, or -1 if invalid. "24:00" is allowed (end of day).
inline int parseHM(const char *t) {
  if (!t) return -1;
  int h, m;
  char extra;
  if (sscanf(t, "%d:%d%c", &h, &m, &extra) != 2) return -1;
  if (h < 0 || h > 24 || m < 0 || m >= 60 || (h == 24 && m)) return -1;
  return h * 60 + m;
}

inline Cmd cmd(std::initializer_list<int> b) {
  Cmd c;
  c.fill(PAD);
  size_t i = 0;
  for (int v : b) c[i++] = (uint8_t)v;
  return c;
}

inline double powerPct(const Pct &ch) {
  double s = 0;
  for (int i = 0; i < 4; i++) s += POWER_WEIGHTS[i] * ch[i];
  return s;
}

// Scale all channels down by the same factor so the mix fits the power budget (color kept).
inline Pct capPct(Pct ch, double limit = MAX_POWER) {
  for (auto &c : ch) c = std::max(0.0, std::min(100.0, c));
  double p = powerPct(ch);
  if (p <= limit) return ch;
  double f = limit / p * 0.999;
  for (auto &c : ch) c *= f;
  return ch;
}

inline Raw capRaw(const Raw &raw, double limit = MAX_POWER) {
  Pct pct;
  for (int i = 0; i < 4; i++) pct[i] = raw[i] / (double)MAX_LEVEL * 100;
  if (powerPct(pct) <= limit) return raw;
  Pct c = capPct(pct, limit);
  Raw out;
  for (int i = 0; i < 4; i++) out[i] = (int)(c[i] / 100.0 * MAX_LEVEL);  // round down: stay under
  return out;
}

inline int level(double pct) { return (int)pyRound(std::max(0.0, std::min(100.0, pct)) / 100.0 * MAX_LEVEL); }

inline Pct chOf(JsonVariantConst v) {
  Pct p{0, 0, 0, 0};
  JsonArrayConst a = v.as<JsonArrayConst>();
  for (int i = 0; i < 4 && i < (int)a.size(); i++) p[i] = a[i].as<double>();
  return p;
}

inline Cmds timeSync(const struct tm &now) {
  return {cmd({0xFF, bcd(now.tm_hour), bcd(now.tm_min), bcd(now.tm_sec)}), cmd({0xF9})};
}
inline Cmd modeManual() { return cmd({0xFD, 0xF1}); }
inline Cmd modeAuto() { return cmd({0xFD, 0xF2}); }

// slot 9 = live manual levels; 1-8 = schedule slot
inline Cmd levels(const Pct &ch, int slot = 9) {
  Raw r = capRaw({level(ch[0]), level(ch[1]), level(ch[2]), level(ch[3])});
  return cmd({0xFB, 0xF0 | slot, r[0], r[1], r[2], r[3]});
}

inline Cmd rawLevels(const Raw &raw) {
  Raw r = capRaw(raw);
  return cmd({0xFB, 0xF9, r[0], r[1], r[2], r[3]});
}

// Daily on-window for manual ("Mode setting") mode, with sunrise/sunset ramp index 0-5.
inline Cmd manualWindow(int startMin, int endMin, int ramp) {
  Cmd c;
  c[0] = 0xFE; c[1] = 0xF9;
  c[2] = bcd(startMin / 60); c[3] = bcd(startMin % 60);
  c[4] = bcd(endMin / 60); c[5] = bcd(endMin % 60);
  c[6] = 0x00; c[7] = (uint8_t)ramp;
  return c;
}

inline Cmd slotTime(int slot, int startMin, int endMin) {
  return cmd({0xFE, 0xF0 | slot, bcd(startMin / 60), bcd(startMin % 60), bcd(endMin / 60), bcd(endMin % 60)});
}

// Factory presets are sent byte-exact; anything else from percentages.
inline Cmd colorCmd(const Pct &ch, const char *preset) {
  const Preset *p = findPreset(preset);
  if (p) return cmd({0xFB, 0xF9, p->raw[0], p->raw[1], p->raw[2], p->raw[3]});
  return levels(ch);
}

inline void append(Cmds &a, const Cmds &b) { a.insert(a.end(), b.begin(), b.end()); }

// The official app's "Mode setting": manual mode + color + daily on-window.
inline Cmds dailyTimer(JsonVariantConst timer, const struct tm &now) {
  Cmds out = timeSync(now);
  out.push_back(modeManual());
  out.push_back(colorCmd(chOf(timer["ch"]), timer["preset"].as<const char *>()));
  out.push_back(manualWindow(parseHM(timer["start"]), parseHM(timer["end"]), timer["ramp"] | 0));
  return out;
}

// On (or off, with zeros) right now regardless of the daily window.
inline Cmds force(const Pct &ch, const char *preset) {
  return {modeManual(), colorCmd(ch, preset), manualWindow(0, 24 * 60, 0)};
}

inline Cmds advancedMode(const struct tm &now) {
  Cmds out = timeSync(now);
  out.push_back(modeAuto());
  return out;
}

// slots: [{start, end, ch}], up to 8. Unused slots are cleared.
inline Cmds writeSchedule(JsonArrayConst slots) {
  Cmds out;
  for (int i = 1; i <= SLOTS; i++) {
    if (i <= (int)slots.size()) {
      JsonVariantConst s = slots[i - 1];
      out.push_back(slotTime(i, parseHM(s["start"]), parseHM(s["end"])));
      out.push_back(levels(chOf(s["ch"]), i));
    } else {
      out.push_back(cmd({0xFE, 0xF0 | i, 0, 0, 0, 0}));
      out.push_back(cmd({0xFB, 0xF0 | i, 0, 0, 0, 0}));
    }
  }
  return out;
}

inline int rawToPct(int v) { return (int)pyRound(v / (double)MAX_LEVEL * 100); }
inline double rawPct1(int v) { return pyRound(v * 1000.0 / MAX_LEVEL) / 10.0; }  // one decimal, for display

// ---- smooth curve (LuminAqua drives it; the light only holds the current level) --------
// Brightness % at a minute of the day: straight lines between anchor points, 0 outside them.
inline double curvePct(JsonArrayConst pts, double minute) {
  size_t n = pts.size();
  if (!n) return 0;
  int first = parseHM(pts[0]["t"]), last = parseHM(pts[n - 1]["t"]);
  if (minute < first || minute > last) return 0;
  for (size_t i = 0; i + 1 < n; i++) {
    int t0 = parseHM(pts[i]["t"]), t1 = parseHM(pts[i + 1]["t"]);
    double v0 = pts[i]["pct"], v1 = pts[i + 1]["pct"];
    if (t0 <= minute && minute <= t1) return t1 == t0 ? v0 : v0 + (v1 - v0) * (minute - t0) / (t1 - t0);
  }
  return pts[n - 1]["pct"];
}

inline Raw colorRaw(const char *preset, const Pct &ch) {
  const Preset *p = findPreset(preset);
  if (p) return p->raw;
  return {level(ch[0]), level(ch[1]), level(ch[2]), level(ch[3])};
}

// Per-point color mode uses the point's own color (if it has one), otherwise the curve's.
inline Raw pointColor(JsonVariantConst curve, JsonVariantConst p) {
  bool perPoint = strcmp(curve["mode"] | "single", "per_point") == 0;
  if (perPoint && !p["ch"].isNull()) return colorRaw(p["preset"].as<const char *>(), chOf(p["ch"]));
  return colorRaw(curve["preset"].as<const char *>(), chOf(curve["ch"]));
}

// Effective output at an anchor point: color channel x point brightness / 100 (unrounded).
inline Pct anchorRaw(JsonVariantConst curve, JsonVariantConst p) {
  double k = p["pct"].as<double>() / 100.0;
  Raw c = pointColor(curve, p);
  return {c[0] * k, c[1] * k, c[2] * k, c[3] * k};
}

// Output at this minute: R, G, B and UV each interpolated in a straight line between the effective
// values of the anchor points either side; 0 outside the curve.
inline Raw curveRaw(JsonVariantConst curve, double minute) {
  JsonArrayConst pts = curve["points"];
  size_t n = pts.size();
  if (!n) return {0, 0, 0, 0};
  if (minute < parseHM(pts[0]["t"]) || minute > parseHM(pts[n - 1]["t"])) return {0, 0, 0, 0};
  for (size_t i = 0; i + 1 < n; i++) {
    int m0 = parseHM(pts[i]["t"]), m1 = parseHM(pts[i + 1]["t"]);
    if (m0 <= minute && minute <= m1) {
      Pct a = anchorRaw(curve, pts[i]), b = anchorRaw(curve, pts[i + 1]);
      double f = m1 == m0 ? 0 : (minute - m0) / (m1 - m0);
      Raw r;
      for (int j = 0; j < 4; j++) r[j] = (int)pyRound(a[j] + (b[j] - a[j]) * f);
      return capRaw(r);
    }
  }
  Pct a = anchorRaw(curve, pts[n - 1]);
  return capRaw({(int)pyRound(a[0]), (int)pyRound(a[1]), (int)pyRound(a[2]), (int)pyRound(a[3])});
}

// The light's own on-window = the curve's span. If LuminAqua stops, the light keeps its last level
// and still switches itself off at the end of this window.
inline void curveWindow(JsonVariantConst curve, int &start, int &end) {
  JsonArrayConst pts = curve["points"];
  start = parseHM(pts[0]["t"]);
  end = parseHM(pts[pts.size() - 1]["t"]);
}

inline double minuteOfDay(const struct tm &now) { return now.tm_hour * 60 + now.tm_min + now.tm_sec / 60.0; }

// Switch a light to curve mode: clock, manual mode, today's level now, safety window.
inline Cmds curveStart(JsonVariantConst curve, const struct tm &now) {
  int s, e;
  curveWindow(curve, s, e);
  Cmds out = timeSync(now);
  out.push_back(modeManual());
  out.push_back(rawLevels(curveRaw(curve, minuteOfDay(now))));
  out.push_back(manualWindow(s, e, 0));
  return out;
}

}  // namespace P
