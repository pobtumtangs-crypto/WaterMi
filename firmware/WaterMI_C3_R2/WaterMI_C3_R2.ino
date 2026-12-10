/*
  WaterMI_C3_R2 - ESP32-C3 SuperMini firmware for the WaterMI box (manual R2, design R2.3)
  Draft R2, 8 Dec 2026 - NOT yet tested on the real board.

  No WiFi/token in the code: settings are entered on the board's own web page.

  SETUP MODE (board opens its own WiFi "WaterMI-Setup-XXXX", password shown on the OLED)
    - first start (nothing saved yet)
    - power switch OFF->ON 3 times in a row (switch back off within 3 s each time)
    - WiFi could not connect 3 cycles in a row
    Phone: join WaterMI-Setup-XXXX -> setup page opens (or browse to http://192.168.4.1)
    Page: home/public WiFi name + password, Blynk token + server, sleep interval -> Save -> board restarts
    Setup mode closes by itself after 5 minutes without saving.

  NORMAL MODE (every sleep interval, default 2 min)
    wake -> read DHT22, soil, BH1750, battery -> OLED -> WiFi
         -> WaterMI web database (Supabase RPC board_report, needs WEB_DB_URL/KEY below + board linked on the web)
         -> Blynk (HTTPS batch API, only if a token is set) -> deep sleep
  LINK TO THE WEB: link code WM-xxxxxx-xxxxx-xxxxx is on the setup page, on Serial, and on the OLED while not linked.
    Web: Sensors tab -> choose plant -> Board link code -> Link board to plant.

  Pins (manual R2, chapter 04): Soil GPIO3 · Battery GPIO4 (100k/100k, x2) · SDA GPIO7 · SCL GPIO6 · DHT22 GPIO10
  Blynk pins (same as the WaterMI website): V0 temp C · V1 humidity % · V2 light lux · V3 soil %  (+ V4 battery V, V5 battery %)

  Libraries: "DHT sensor library" (Adafruit) + "Adafruit Unified Sensor", "U8g2"
  Board: ESP32C3 Dev Module · USB CDC On Boot: Enabled
  Partition Scheme: "Huge APP (3MB No OTA/1MB SPIFFS)"  (default 1.2 MB is 95% full)
  Compiled OK 10 Dec 2026 (esp32 core 4.0.0, DHT 1.4.7, U8g2 2.36.19) - still not tested on hardware
*/
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <Wire.h>
#include <DHT.h>
#include <U8g2lib.h>
#include "esp_sleep.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "qrcode.h"                // Espressif QR generator (comes with the ESP32 core, no extra library)

// ---------- WaterMI website database (fill in once, same values as the website's .env) ----------
// SUPABASE_URL and SUPABASE_ANON_KEY of the WaterMI web. The anon key is the public key that
// browsers already use; the board can only call board_report(), which checks this board's own secret key.
// Leave as is to disable (then only Blynk is used, if a token is set).
const char* WEB_DB_URL = "https://YOUR-PROJECT.supabase.co";
const char* WEB_DB_KEY = "YOUR_SUPABASE_ANON_KEY";

// ---------- fixed settings ----------
const uint32_t DEFAULT_SLEEP_MIN  = 2;
const uint32_t LOW_BAT_SLEEP_SEC  = 1800;    // battery low: no WiFi, sleep 30 min
const float    LOW_BAT_VOLT       = 3.40;
const uint32_t WIFI_TIMEOUT_MS    = 15000;
const uint32_t SHOW_MS            = 4000;    // keep values on the OLED before sleeping
const uint8_t  FAILS_TO_SETUP     = 3;       // WiFi failures in a row -> setup mode
const uint8_t  CYCLES_TO_SETUP    = 3;       // quick power cycles -> setup mode
const uint32_t CYCLE_WINDOW_MS    = 3000;    // switch off within this time to count a quick cycle
const uint32_t SETUP_TIMEOUT_MS   = 5UL * 60UL * 1000UL;

// Battery calibration: BAT_CAL = multimeter volts / board volts (measure both at the same moment, board running).
// 1.000 = not calibrated. Example: meter 3.90 V, board shows 3.96 V -> 0.985 (only if read at the same time).
const float BAT_CAL = 1.000f;

// Soil calibration is saved per board from the setup page (Soil sensor -> Save as dry / Save as wet, NVS soilDry/soilWet).
// Defaults until then: dry = sensor in air on board 1 (~2600-2640 raw, seen 10 Dec 2026);
// wet = 1300 is an ASSUMED typical capacitive-sensor value in water (NOT measured) -> % is approximate until calibrated.
const int SOIL_DRY_DEFAULT = 2620, SOIL_WET_DEFAULT = 1300, SOIL_MIN_SPAN = 300;

// ---------- pins ----------
const int PIN_SOIL = 3, PIN_BAT = 4, PIN_SDA = 7, PIN_SCL = 6, PIN_DHT = 10;
const uint8_t BH1750_ADDR = 0x23;

DHT dht(PIN_DHT, DHT22);
U8G2_SH1106_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);
Preferences prefs;
WebServer web(80);
DNSServer dns;

struct Config { String ssid, pass, token, server; uint32_t sleepMin; };
Config cfg;

struct Readings {
  float tempC = NAN, hum = NAN, lux = NAN, soilPct = NAN, batV = NAN, batRawV = NAN;   // batV = filtered, batRawV = this wake
  int soilRaw = -1, batPct = -1;
  bool soilCal = false;                       // false = soil % uses default calibration (approximate)
};

int soilDry = SOIL_DRY_DEFAULT, soilWet = SOIL_WET_DEFAULT;
bool soilCal = false;

void loadSoilCal() {
  prefs.begin("watermi", true);
  int d = prefs.isKey("soilDry") ? prefs.getInt("soilDry", -1) : -1;
  int w = prefs.isKey("soilWet") ? prefs.getInt("soilWet", -1) : -1;
  prefs.end();
  soilDry = d > 0 ? d : SOIL_DRY_DEFAULT;
  soilWet = w > 0 ? w : SOIL_WET_DEFAULT;
  soilCal = d > 0 && w > 0;
  if (soilDry - soilWet < SOIL_MIN_SPAN) { soilDry = SOIL_DRY_DEFAULT; soilWet = SOIL_WET_DEFAULT; soilCal = false; }
}

// ---------- settings storage (NVS, survives power off) ----------
void loadConfig() {
  prefs.begin("watermi", true);
  cfg.ssid     = prefs.getString("ssid", "");
  cfg.pass     = prefs.getString("pass", "");
  cfg.token    = prefs.getString("token", "");
  cfg.server   = prefs.getString("server", "blynk.cloud");
  cfg.sleepMin = prefs.getUInt("sleepMin", DEFAULT_SLEEP_MIN);
  prefs.end();
  if (cfg.sleepMin < 1 || cfg.sleepMin > 240) cfg.sleepMin = DEFAULT_SLEEP_MIN;
  loadSoilCal();
}

// ---------- board identity for the WaterMI web ----------
// Board id "WM-A1B2C3" comes from the MAC; the 10-char secret key is made once and kept in NVS.
// Link code shown to the user: WM-A1B2C3-K7Q9X-2PM4D  (typed on the web: Sensors -> Board link code)
String boardId, boardKey;

void initBoardIdentity() {
  uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char id[12]; snprintf(id, sizeof id, "WM-%02X%02X%02X", mac[3], mac[4], mac[5]);
  boardId = id;
  prefs.begin("watermi", false);
  boardKey = prefs.getString("bkey", "");
  if (boardKey.length() != 10) {
    const char* abc = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";   // no 0/1/I/O
    boardKey = "";
    for (int i = 0; i < 10; i++) boardKey += abc[esp_random() % 32];
    prefs.putString("bkey", boardKey);
  }
  prefs.end();
}

String linkCode() { return boardId + "-" + boardKey.substring(0, 5) + "-" + boardKey.substring(5); }
bool webConfigured() { return strstr(WEB_DB_URL, "YOUR-PROJECT") == nullptr && strstr(WEB_DB_KEY, "YOUR_") == nullptr; }

uint32_t getCounter(const char* key) { prefs.begin("watermi", true); uint32_t v = prefs.getUInt(key, 0); prefs.end(); return v; }
void setCounter(const char* key, uint32_t v) { prefs.begin("watermi", false); prefs.putUInt(key, v); prefs.end(); }

// ---------- sensors ----------
// 16 samples, drop the 2 lowest + 2 highest (ADC spikes / Wi-Fi noise), average the rest
float trimmedMean(int pin, bool mv) {
  int v[16];
  for (int i = 0; i < 16; i++) { v[i] = mv ? analogReadMilliVolts(pin) : analogRead(pin); delay(2); }
  for (int i = 1; i < 16; i++) { int k = v[i], j = i - 1; while (j >= 0 && v[j] > k) { v[j + 1] = v[j]; j--; } v[j + 1] = k; }
  long s = 0; for (int i = 2; i < 14; i++) s += v[i];
  return s / 12.0f;
}

float readBatteryVolt() { return trimmedMean(PIN_BAT, true) * 2.0f / 1000.0f * BAT_CAL; }
bool batteryValid(float v) { return v >= 2.5f && v <= 4.4f; }   // <2.5 = USB / switch off, >4.4 = sense fault

int batteryPercent(float v) {                // typical 1-cell LiPo resting curve (published average, not measured on this cell)
  static const float   vt[] = {3.27, 3.61, 3.69, 3.71, 3.73, 3.75, 3.77, 3.79, 3.80, 3.82, 3.84, 3.85, 3.87, 3.91, 3.95, 3.98, 4.02, 4.08, 4.11, 4.15, 4.20};
  static const uint8_t pt[] = {0,    5,    10,   15,   20,   25,   30,   35,   40,   45,   50,   55,   60,   65,   70,   75,   80,   85,   90,   95,   100};
  if (v <= vt[0]) return 0;
  for (int i = 1; i < 21; i++) if (v < vt[i]) return lroundf(pt[i-1] + (pt[i] - pt[i-1]) * (v - vt[i-1]) / (vt[i] - vt[i-1]));
  return 100;
}

// Battery filter kept through deep sleep (0 = no history, e.g. after power-on): stops % jumping or creeping up while discharging
RTC_DATA_ATTR float rtcBatV = 0;
float filterBattery(float v) {
  if (!batteryValid(v)) { rtcBatV = 0; return v; }
  if (rtcBatV <= 0 || v > rtcBatV + 0.10f) rtcBatV = v;          // first reading, or big jump = charger connected
  else if (v < rtcBatV || v > rtcBatV + 0.03f) rtcBatV += (v - rtcBatV) * 0.5f;   // small rises = ADC noise, ignored
  return rtcBatV;
}

float soilPercent(int raw) { return constrain(100.0f * (soilDry - raw) / (float)(soilDry - soilWet), 0.0f, 100.0f); }

float readBH1750() {                         // one-time high-res mode, powers down by itself afterwards
  Wire.beginTransmission(BH1750_ADDR); Wire.write(0x01); if (Wire.endTransmission() != 0) return NAN;
  Wire.beginTransmission(BH1750_ADDR); Wire.write(0x20); if (Wire.endTransmission() != 0) return NAN;
  delay(180);
  if (Wire.requestFrom((int)BH1750_ADDR, 2) != 2) return NAN;
  uint16_t raw = (Wire.read() << 8) | Wire.read();
  return raw / 1.2f;
}

// afterAnalog (optional) runs right after the battery + soil ADC reads: used to start Wi-Fi so the
// Wi-Fi join overlaps the BH1750 + 2 s DHT22 wait (analog reads are done before the radio draws current).
Readings readAll(bool waitDht = true, void (*afterAnalog)(const Readings&) = nullptr) {
  Readings r;
  r.batRawV = readBatteryVolt();
  r.batV = waitDht ? filterBattery(r.batRawV) : r.batRawV;   // setup page (Wi-Fi AP on, more load) does not touch the filter
  r.batPct = batteryValid(r.batV) ? batteryPercent(r.batV) : -1;
  r.soilRaw = (int)trimmedMean(PIN_SOIL, false);
  r.soilPct = soilPercent(r.soilRaw);
  r.soilCal = soilCal;
  if (afterAnalog) afterAnalog(r);
  r.lux = readBH1750();
  if (waitDht) delay(2000);                  // DHT22 needs ~2 s after wake
  float t = dht.readTemperature(), h = dht.readHumidity();
  if (waitDht && isnan(t) && isnan(h)) {     // one retry (e.g. read disturbed while Wi-Fi was joining)
    delay(2100);
    t = dht.readTemperature(false, true); h = dht.readHumidity();
  }
  if (!isnan(t) && t > -40 && t < 80)  r.tempC = t;
  if (!isnan(h) && h >= 0 && h <= 100) r.hum = h;
  return r;
}

// ---------- display (SH1106 128x64) ----------
// Glanceable, mostly-black screens (the OLED stays on all the time: lit pixels cost power and wear in).
// Soil = the hero (big % + "Water me!/Good/Wet"); small icon rows for temperature, air, light; battery top right.
const char* DEG_C = "\xC2\xB0" "C";            // "°C" (UTF-8)
const float SOIL_DRY_PCT = 30, SOIL_WET_PCT = 75;   // soil words: below 30 % "Water me!", above 75 % "Wet"

void centerText(int y, const char* s) { oled.drawUTF8((128 - oled.getUTF8Width(s)) / 2, y, s); }
void ctr(int x0, int y, const char* s) { oled.drawUTF8(x0 + (126 - oled.getUTF8Width(s)) / 2, y, s); }   // centre in 126 px

// Anti burn-in: always-on screens are laid out in 126x62 px and moved 0-2 px in x and y, one step per wake (9 positions).
RTC_DATA_ATTR uint8_t rtcShift = 0;
int shX = -1, shY = 0;                         // chosen once per wake, so all redraws in one wake stay in place
void pickShift() { if (shX < 0) { rtcShift = (rtcShift + 1) % 9; shX = rtcShift % 3; shY = rtcShift / 3; } }

// 8x8 icons (XBM, bit 0 = left pixel), outline style = few lit pixels
static const unsigned char ICON_TEMP[]  U8X8_PROGMEM = {0x0C, 0x12, 0x12, 0x1E, 0x1E, 0x3F, 0x3F, 0x1E};   // thermometer
static const unsigned char ICON_CLOUD[] U8X8_PROGMEM = {0x00, 0x38, 0x46, 0x81, 0x81, 0x7E, 0x00, 0x00};   // air
static const unsigned char ICON_SUN[]   U8X8_PROGMEM = {0x08, 0x22, 0x1C, 0x5D, 0x1C, 0x22, 0x08, 0x00};   // light

const char* soilWord(float p)   { return p < SOIL_DRY_PCT ? "Water me!" : (p > SOIL_WET_PCT ? "Wet" : "Good"); }
const char* lightWord(float lx) { return lx < 20 ? "Dark" : lx < 500 ? "Dim" : lx < 10000 ? "Bright" : "Sunny"; }
const char* humWord(float h)    { return h < 35 ? "dry" : (h > 80 ? "humid" : "OK"); }   // air humidity for plants

// Title (underlined, not inverted) + up to 5 centred lines; shifted 0-2 px in x only (5 lines need the full height)
void showScreen(const char* title, const char* a = "", const char* b = "", const char* c = "", const char* d = "", const char* e = "") {
  const char* ln[] = {a, b, c, d, e};
  int n = 0; for (int i = 0; i < 5; i++) if (ln[i][0]) n = i + 1;
  int sp = n >= 5 ? 10 : 12, y0 = 11 + (53 - n * sp) / 2 - 2;
  pickShift();
  oled.clearBuffer();
  oled.setFont(u8g2_font_6x10_tf);
  ctr(shX, 9, title);
  oled.drawHLine(shX + 20, 11, 86);
  for (int i = 0; i < n; i++) ctr(shX, y0 + sp * (i + 1), ln[i]);
  oled.sendBuffer();
}

// one row of the right column: icon + value (6x10) + optional small word (5x7, skipped if it would not fit)
void iconRow(int x, int y, const unsigned char* icon, const char* val, const char* word) {   // y = text baseline
  oled.drawXBMP(x, y - 8, 8, 8, icon);
  oled.setFont(u8g2_font_6x10_tf); oled.drawUTF8(x + 11, y, val);
  if (!word[0]) return;
  int w = oled.getUTF8Width(val);
  oled.setFont(u8g2_font_5x7_tf);
  if (11 + w + 3 + oled.getUTF8Width(word) <= 59) oled.drawUTF8(x + 11 + w + 3, y, word);
}

//  Layout (126x62 + shift):  Soil water          85% [###]
//                             +----------+     T  28°C
//                             |   45%    |     A  65% OK
//                             |  Good    |     S  Bright
//                             ---------------------------
//                                   Sent! Next in 2 min
void showReadings(const Readings& r, const char* status) {
  pickShift();
  const int X = shX, Y = shY;
  char v[24];
  oled.clearBuffer();
  // left: soil water (the main thing). Dry -> "Water me!" inside an outline frame (no big lit areas)
  oled.setFont(u8g2_font_5x7_tf);
  oled.drawUTF8(X, Y + 7, r.soilCal ? "Soil water" : "Soil approx.");
  if (isnan(r.soilPct)) strcpy(v, "--"); else snprintf(v, sizeof v, "%.0f%%", r.soilPct);
  oled.setFont(u8g2_font_helvB18_tf);
  if (oled.getUTF8Width(v) > 58) oled.setFont(u8g2_font_helvB14_tf);
  oled.drawUTF8(X + (62 - oled.getUTF8Width(v)) / 2, Y + 31, v);
  const char* w = isnan(r.soilPct) ? "No sensor" : soilWord(r.soilPct);
  oled.setFont(u8g2_font_6x10_tf);
  oled.drawUTF8(X + (62 - oled.getUTF8Width(w)) / 2, Y + 44, w);
  if (!isnan(r.soilPct) && r.soilPct < SOIL_DRY_PCT) oled.drawRFrame(X, Y + 10, 62, 38, 3);

  // right: battery (icon 15x7 at the top right) + 3 icon rows
  int bx = X + 111;
  oled.drawFrame(bx, Y, 13, 7); oled.drawBox(bx + 13, Y + 2, 2, 3);
  if (r.batPct > 0) oled.drawBox(bx + 2, Y + 2, max(1, 9 * r.batPct / 100), 3);
  if (r.batPct >= 0) snprintf(v, sizeof v, "%d%%", r.batPct); else strcpy(v, r.batV < 2.5f ? "USB" : "?");
  oled.setFont(u8g2_font_5x7_tf);
  oled.drawUTF8(bx - 3 - oled.getUTF8Width(v), Y + 7, v);
  const int cx = X + 66;
  if (isnan(r.tempC)) strcpy(v, "--"); else snprintf(v, sizeof v, "%ld%s", lroundf(r.tempC), DEG_C);
  iconRow(cx, Y + 21, ICON_TEMP, v, "");
  if (isnan(r.hum)) strcpy(v, "--"); else snprintf(v, sizeof v, "%ld%%", lroundf(r.hum));
  iconRow(cx, Y + 33, ICON_CLOUD, v, isnan(r.hum) ? "" : humWord(r.hum));
  iconRow(cx, Y + 45, ICON_SUN, isnan(r.lux) ? "--" : lightWord(r.lux), "");

  // status line
  oled.drawHLine(X, Y + 50, 126);
  oled.setFont(u8g2_font_6x10_tf);
  if (oled.getUTF8Width(status) > 126) oled.setFont(u8g2_font_5x7_tf);
  ctr(X, Y + 60, status);
  oled.sendBuffer();
}

// Setup screen with a Wi-Fi QR code: phone camera scans it -> joins the setup Wi-Fi -> setup page opens by itself.
// QR (left 64x64): lit background + dark modules, 2 px per module. Text (right): what to do + manual fallback.
int qrOk = 0;
static void qrDraw(esp_qrcode_handle_t q) {
  int n = esp_qrcode_get_size(q), s = 64 / (n + 2);   // keep >= 1 module of quiet zone
  if (s < 1) return;
  int m = (64 - n * s) / 2;
  oled.drawBox(0, 0, 64, 64);
  oled.setDrawColor(0);
  for (int y = 0; y < n; y++) for (int x = 0; x < n; x++) if (esp_qrcode_get_module(q, x, y)) oled.drawBox(m + x * s, m + y * s, s, s);
  oled.setDrawColor(1);
  qrOk = 1;
}

bool showSetupQR(const char* title, const char* ssid, const char* pass) {
  char txt[96];
  snprintf(txt, sizeof txt, "WIFI:T:WPA;S:%s;P:%s;;", ssid, pass);   // standard Wi-Fi QR format
  oled.clearBuffer();
  qrOk = 0;
  esp_qrcode_config_t cfg = {};
  cfg.display_func = qrDraw;
  cfg.max_qrcode_version = 3;                // 29x29 modules -> 58 px
  cfg.qrcode_ecc_level = ESP_QRCODE_ECC_LOW;
  if (esp_qrcode_generate(&cfg, txt) != ESP_OK || !qrOk) return false;
  String s = ssid;                           // "WaterMI-Setup-8C84" -> 2 lines
  String a = s.substring(0, 8), b = s.substring(8);
  oled.setFont(u8g2_font_6x10_tf); oled.drawUTF8(68, 9, title);
  oled.setFont(u8g2_font_5x7_tf);
  oled.drawUTF8(68, 20, "Scan with");
  oled.drawUTF8(68, 28, "phone camera");
  oled.drawUTF8(68, 39, "or join:");
  oled.drawUTF8(68, 47, a.c_str());
  oled.drawUTF8(68, 55, b.c_str());
  String p = String("pw ") + pass;
  oled.drawUTF8(68, 63, p.c_str());
  oled.sendBuffer();
  return true;
}

// Power-switch counter: big "1/3", "2/3", "3/3". msLeft = time left to switch off for the next count (bar + seconds).
void showSwitchCount(uint32_t pc, uint32_t msLeft) {
  char big[8]; snprintf(big, sizeof big, "%lu/%u", (unsigned long)min(pc, (uint32_t)CYCLES_TO_SETUP), (unsigned)CYCLES_TO_SETUP);
  oled.clearBuffer();
  oled.setFont(u8g2_font_6x10_tf);    centerText(9, "Wi-Fi setup");
  oled.setFont(u8g2_font_helvB24_tf); centerText(38, big);
  oled.setFont(u8g2_font_6x10_tf);
  if (pc >= CYCLES_TO_SETUP) centerText(54, "Opening setup...");
  else {
    centerText(51, pc + 1 >= CYCLES_TO_SETUP ? "One more time!" : "Switch off & on again");
    oled.drawFrame(0, 56, 110, 8);
    oled.drawBox(1, 57, (int)(108UL * msLeft / CYCLE_WINDOW_MS), 6);
    char s[6]; snprintf(s, sizeof s, "%lus", (unsigned long)((msLeft + 999) / 1000));
    oled.drawUTF8(115, 63, s);
  }
  oled.sendBuffer();
}

void showLowBattery(const Readings& r) {       // stays on for 30 min: no inverted areas, shifted like the main screen
  pickShift();
  const int X = shX, Y = shY;
  oled.clearBuffer();
  oled.drawRFrame(X + 41, Y + 2, 40, 20, 2);   // big battery outline
  oled.drawBox(X + 81, Y + 8, 3, 8);
  if (r.batPct > 0) oled.drawBox(X + 44, Y + 5, max(1, 34 * r.batPct / 100), 14);
  oled.setFont(u8g2_font_helvB10_tf); ctr(X, Y + 38, "Battery low");
  oled.setFont(u8g2_font_6x10_tf);    ctr(X, Y + 50, "Please charge me");
  char l[32]; snprintf(l, sizeof l, "%d%% - next check %lu min", max(r.batPct, 0), (unsigned long)(LOW_BAT_SLEEP_SEC / 60));
  oled.setFont(u8g2_font_5x7_tf);     ctr(X, Y + 60, l);
  oled.sendBuffer();
}

// ---------- setup mode: own WiFi + web page ----------
String apName, apPass;

String htmlEscape(const String& s) {
  String o; o.reserve(s.length() + 8);
  for (char c : s) { if (c == '&') o += "&amp;"; else if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else if (c == '"') o += "&quot;"; else o += c; }
  return o;
}

// Apple-style page: system font, grouped cards, coloured icon tiles, light + dark mode. No external files (works offline).
const char PAGE_HEAD[] PROGMEM = R"html(<!DOCTYPE html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover"><meta name="color-scheme" content="light dark">
<title>WaterMI</title><style>
:root{--bg:#F2F2F7;--card:#fff;--tx:#1C1C1E;--mu:#8E8E93;--sep:rgba(60,60,67,.22);--blue:#007AFF}
@media(prefers-color-scheme:dark){:root{--bg:#000;--card:#1C1C1E;--tx:#F2F2F7;--sep:rgba(84,84,88,.65);--blue:#0A84FF}}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
body{margin:0;background:var(--bg);color:var(--tx);font:17px/1.35 -apple-system,BlinkMacSystemFont,"SF Pro Text","Helvetica Neue","Segoe UI",Roboto,sans-serif;-webkit-font-smoothing:antialiased}
.wrap{max-width:460px;margin:0 auto;padding:30px 16px 44px}
.hero{display:flex;align-items:center;gap:14px;margin:0 4px 22px}
.logo{width:58px;height:58px;border-radius:15px;flex:none;background:linear-gradient(135deg,#34C759,#30B0C7 55%,#007AFF);display:grid;place-items:center;font-size:30px;box-shadow:0 8px 20px rgba(0,122,255,.28)}
h1{font-size:30px;font-weight:700;letter-spacing:-.6px;margin:0}
.sub{color:var(--mu);font-size:15px;margin-top:1px}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:12px}
.tile{background:var(--card);border-radius:18px;padding:14px 14px 13px;box-shadow:0 1px 2px rgba(0,0,0,.04),0 6px 16px rgba(0,0,0,.05)}
.ic{width:34px;height:34px;border-radius:10px;display:grid;place-items:center;font-size:18px;margin-bottom:10px}
.v{font-size:27px;font-weight:600;letter-spacing:-.5px}
.v span{font-size:15px;color:var(--mu);font-weight:500;margin-left:3px}
.n{font-size:13px;color:var(--mu);margin-top:1px}
.t .ic{background:linear-gradient(135deg,#FF9F0A,#FF453A)}
.h .ic{background:linear-gradient(135deg,#64D2FF,#007AFF)}
.s .ic{background:linear-gradient(135deg,#30D158,#248A3D)}
.l .ic{background:linear-gradient(135deg,#FFD60A,#FF9F0A)}
.bat{grid-column:1/-1;display:flex;align-items:center;gap:14px}
.bat .ic{margin:0;background:linear-gradient(135deg,#BF5AF2,#5E5CE6)}
.bat .mid{flex:1}
.bar{height:8px;border-radius:4px;background:var(--sep);overflow:hidden;margin-top:7px}
.bar i{display:block;height:100%;border-radius:4px}
h2{font-size:13px;font-weight:400;text-transform:uppercase;color:var(--mu);margin:30px 16px 7px;letter-spacing:.3px}
.grp{background:var(--card);border-radius:14px;overflow:hidden}
.row{display:flex;align-items:center;min-height:50px;padding:0 16px;position:relative}
.row+.row:before{content:"";position:absolute;top:0;left:16px;right:0;border-top:1px solid var(--sep);transform:scaleY(.5);transform-origin:top}
.row label{width:36%;flex:none;font-size:16px}
.row input{flex:1;min-width:0;border:0;background:transparent;font:inherit;font-size:16px;color:var(--tx);text-align:right;padding:14px 0;outline:none}
.row input::placeholder{color:var(--mu)}
.eye{border:0;background:none;color:var(--blue);font:inherit;font-size:15px;padding:0 0 0 12px}
.note{font-size:13px;color:var(--mu);margin:7px 16px 0}
.chips{display:flex;gap:8px;flex-wrap:wrap;padding:4px 16px 14px}
.chip{border:0;border-radius:999px;padding:7px 15px;background:var(--bg);color:var(--tx);font:inherit;font-size:15px;transition:.15s}
.chip.on{background:var(--blue);color:#fff}
.val{flex:1;text-align:right;font-size:16px;color:var(--mu)}
.go{display:block;width:100%;margin-top:30px;padding:16px;border:0;border-radius:14px;background:var(--blue);color:#fff;font:inherit;font-size:17px;font-weight:600;box-shadow:0 8px 18px rgba(0,122,255,.3);transition:.12s}
.go:active{transform:scale(.98);opacity:.9}
.foot{text-align:center;color:var(--mu);font-size:12px;margin-top:20px}
.done{min-height:80vh;display:grid;place-items:center;text-align:center}
.ok{width:84px;height:84px;border-radius:50%;margin:0 auto 18px;background:linear-gradient(135deg,#30D158,#248A3D);display:grid;place-items:center;color:#fff;font-size:44px;box-shadow:0 10px 24px rgba(48,209,88,.35)}
</style></head><body><div class="wrap">)html";

String tile(const char* cls, const char* icon, const char* name, const String& val, const char* unit) {
  return String("<div class='tile ") + cls + "'><div class='ic'>" + icon + "</div><div class='v'>" + val +
         "<span>" + unit + "</span></div><div class='n'>" + name + "</div></div>";
}

void handleRoot() {
  Readings r = readAll(false);
  int n = WiFi.scanComplete(); if (n == WIFI_SCAN_FAILED) { WiFi.scanNetworks(true); n = 0; }
  String opts;
  for (int i = 0; i < n; i++) opts += "<option value=\"" + htmlEscape(WiFi.SSID(i)) + "\">";
  const char* batCol = r.batPct > 50 ? "#34C759" : (r.batPct > 20 ? "#FF9F0A" : "#FF3B30");

  String p = FPSTR(PAGE_HEAD);
  p.reserve(7000);
  p += "<div class='hero'><div class='logo'>💧</div><div><h1>WaterMI</h1><div class='sub'>Plant monitor · Setup</div></div></div>";
  p += "<div class='grid'>";
  p += tile("t", "🌡️", "Temperature", isnan(r.tempC) ? String("--") : String(r.tempC, 1), "°C");
  p += tile("h", "💧", isnan(r.hum) ? "Air humidity" : (String("Air humidity · ") + humWord(r.hum)).c_str(), isnan(r.hum) ? String("--") : String(r.hum, 0), "%");
  p += tile("s", "🌱", soilCal ? "Soil moisture" : "Soil moisture (not calibrated)", String(r.soilPct, 0), "%");
  p += tile("l", "☀️", isnan(r.lux) ? "Light" : (String("Light · ") + lightWord(r.lux)).c_str(), isnan(r.lux) ? String("--") : String(r.lux, 0), "lux");
  String bp = r.batPct < 0 ? String("--") : String(r.batPct);
  p += "<div class='tile bat'><div class='ic'>🔋</div><div class='mid'><div class='n' style='margin:0'>Battery</div>"
       "<div class='bar'><i style='width:" + String(max(r.batPct, 0)) + "%;background:" + batCol + "'></i></div></div>"
       "<div class='v'>" + bp + "<span>% · " + String(r.batV, 2) + " V</span></div></div>";
  p += "</div>";

  // Soil sensor calibration: live reading (polled every 1 s from /soil) + save dry / wet points (POST /soilcal)
  p += "<h2>Soil sensor calibration</h2><div class='grp'>";
  p += "<div class='row'><label>Reading now</label><span class='val' id='sr'>" + String(r.soilRaw) + " raw · " + String(r.soilPct, 0) + " %</span></div>";
  p += "<div class='row'><label>Saved</label><span class='val' id='sc'>dry " + String(soilDry) + " · wet " + String(soilWet) + " · " +
       (soilCal ? "calibrated" : "default") + "</span></div>";
  p += "<div class='chips' style='padding-top:12px'><button type='button' class='chip' onclick='C(\"dry\")'>Save as dry (in air)</button>"
       "<button type='button' class='chip' onclick='C(\"wet\")'>Save as wet (in water)</button>"
       "<button type='button' class='chip' onclick='C(\"reset\")'>Reset</button></div></div>";
  p += "<div class='note'>1. Wipe the sensor dry and hold it in the air → <b>Save as dry</b>.<br>"
       "2. Stand it in a glass of water up to the line (keep the electronics dry), wait 10 s → <b>Save as wet</b>.</div>";

  p += "<form method='POST' action='/save'>";

  p += "<h2>Wi-Fi</h2><div class='grp'>";
  p += "<div class='row'><label>Network</label><input name='ssid' list='nets' placeholder='Choose' autocapitalize='off' value=\"" + htmlEscape(cfg.ssid) + "\" required>"
       "<datalist id='nets'>" + opts + "</datalist></div>";
  p += "<div class='row'><label>Password</label><input id='pw' name='pass' type='password' placeholder='" +
       String(cfg.pass.length() ? "Unchanged" : "Required") + "'><button type='button' class='eye' onclick='E(this)'>Show</button></div>";
  p += "</div><div class='note'>2.4 GHz networks only · reload the page to refresh the list</div>";

  // Board link code: own full-width line (it was clipped in a narrow row on phones) + Copy button.
  // Captive-portal pages are plain http, so navigator.clipboard may be missing -> textarea/execCommand fallback.
  String lc = linkCode(); lc.replace("-", "-<wbr>");
  p += "<h2>WaterMI web · Board link code</h2><div class='grp'>"
       "<div id='lc' style='font:600 22px/1.35 ui-monospace,Menlo,Consolas,monospace;letter-spacing:1px;text-align:center;padding:18px 12px 4px;-webkit-user-select:all;user-select:all'>" + lc + "</div>"
       "<button type='button' id='cpb' onclick='cpc()' style='display:block;margin:0 auto 14px;border:0;background:none;color:var(--blue);font:inherit;font-size:15px;padding:6px 12px'>Copy code</button></div>"
       "<script>function cpc(){var t=document.getElementById('lc').textContent,b=document.getElementById('cpb');"
       "function ok(){b.textContent='Copied \\u2713';setTimeout(function(){b.textContent='Copy code'},1500)}"
       "if(navigator.clipboard&&window.isSecureContext){navigator.clipboard.writeText(t).then(ok);return}"
       "var a=document.createElement('textarea');a.value=t;document.body.appendChild(a);a.select();try{document.execCommand('copy');ok()}catch(e){}a.remove()}</script>"
       "<div class='note'>After saving, open the WaterMI web → Sensors → <b>Board link code</b>, type this code and tap Link." +
       String(webConfigured() ? "" : " <b style='color:#FF3B30'>Web database not set in the firmware yet.</b>") + "</div>";

  p += "<h2>Blynk (optional)</h2><div class='grp'>";
  p += "<div class='row'><label>Auth Token</label><input name='token' placeholder='Paste token' autocapitalize='off' autocomplete='off' value=\"" + htmlEscape(cfg.token) + "\"></div>";
  p += "<div class='row'><label>Server</label><input name='server' autocapitalize='off' value=\"" + htmlEscape(cfg.server) + "\"></div>";
  p += "</div><div class='note'>blynk.cloud, or your region e.g. sgp1.blynk.cloud</div>";

  p += "<h2>Measure every</h2><div class='grp'>";
  p += "<div class='row'><label>Interval</label><input id='sl' name='sleep' type='number' inputmode='numeric' min='1' max='240' oninput='M()' value='" + String(cfg.sleepMin) + "'>"
       "<span style='color:var(--mu);padding-left:6px'>min</span></div>";
  p += "<div class='chips'>";
  const int presets[] = {2, 5, 15, 30, 60};
  for (int v : presets) p += "<button type='button' class='chip' data-v='" + String(v) + "' onclick='S(" + String(v) + ")'>" + String(v) + " min</button>";
  p += "</div></div><div class='note'>Longer interval = longer battery life (1–240 min)</div>";

  p += "<button class='go' type='submit'>Save &amp; Restart</button></form>";
  p += "<div class='foot'>" + htmlEscape(apName) + " · 192.168.4.1</div></div>";
  p += "<script>function M(){var v=document.getElementById('sl').value;document.querySelectorAll('.chip').forEach(function(c){c.classList.toggle('on',c.dataset.v==v)})}"
       "function S(v){document.getElementById('sl').value=v;M()}"
       "function E(b){var p=document.getElementById('pw');p.type=p.type=='password'?'text':'password';b.textContent=p.type=='password'?'Show':'Hide'}M();"
       "function U(j){document.getElementById('sr').textContent=j.raw+' raw · '+j.pct+' %';"
       "document.getElementById('sc').textContent='dry '+j.dry+' · wet '+j.wet+' · '+(j.cal?'calibrated':'default')}"
       "function P(){fetch('/soil').then(function(r){return r.json()}).then(U).catch(function(){})}"
       "function C(w){if(w=='reset'&&!confirm('Reset soil calibration to default?'))return;"
       "fetch('/soilcal?w='+w,{method:'POST'}).then(function(r){return r.json()}).then(function(j){U(j);"
       "alert(j.err?j.err:(w=='dry'?'Dry point saved':w=='wet'?'Wet point saved':'Calibration reset'))}).catch(function(){alert('No answer from WaterMI')})}"
       "setInterval(P,1000)</script></body></html>";
  web.send(200, "text/html; charset=utf-8", p);
}

String soilJson(int raw, const char* err) {
  String j = "{\"raw\":" + String(raw) + ",\"pct\":" + String(soilPercent(raw), 0) + ",\"dry\":" + String(soilDry) +
             ",\"wet\":" + String(soilWet) + ",\"cal\":" + (soilCal ? "true" : "false");
  if (err) j += ",\"err\":\"" + String(err) + "\"";
  return j + "}";
}

void handleSoil() { web.send(200, "application/json", soilJson((int)trimmedMean(PIN_SOIL, false), nullptr)); }

// Save the live reading as the dry (air) or wet (water) point in NVS "watermi" soilDry / soilWet, or reset both.
// Refused if dry would not read at least SOIL_MIN_SPAN higher than wet (sensor gives a higher value when drier).
void handleSoilCal() {
  String w = web.arg("w");
  int raw = (int)trimmedMean(PIN_SOIL, false);
  const char* err = nullptr;
  if (w == "reset") {
    prefs.begin("watermi", false); prefs.remove("soilDry"); prefs.remove("soilWet"); prefs.end();
  } else if (w != "dry" && w != "wet") {
    err = "Unknown request";
  } else if (raw < 50 || raw > 4050) {
    err = "Sensor reading out of range - check the sensor cable. Not saved.";
  } else {
    bool dry = w == "dry";
    int d = dry ? raw : soilDry, wt = dry ? soilWet : raw;   // compare with the other point now in use
    if (d - wt < SOIL_MIN_SPAN) err = dry ? "Dry must read clearly higher than wet. Not saved." : "Wet must read clearly lower than dry. Not saved.";
    else { prefs.begin("watermi", false); prefs.putInt(dry ? "soilDry" : "soilWet", raw); prefs.end(); }
  }
  loadSoilCal();
  Serial.printf("Soil cal %s: raw %d -> dry %d wet %d %s%s\n", w.c_str(), raw, soilDry, soilWet, soilCal ? "calibrated" : "default", err ? " (refused)" : "");
  web.send(200, "application/json", soilJson(raw, err));
}

void handleSave() {
  String ssid = web.arg("ssid"); ssid.trim();
  if (ssid.isEmpty()) { web.send(400, "text/plain", "WiFi name is required"); return; }
  uint32_t sl = web.arg("sleep").toInt(); if (sl < 1 || sl > 240) sl = DEFAULT_SLEEP_MIN;
  String server = web.arg("server"); server.trim(); if (server.isEmpty()) server = "blynk.cloud";
  prefs.begin("watermi", false);
  prefs.putString("ssid", ssid);
  if (web.arg("pass").length() || ssid != cfg.ssid) prefs.putString("pass", web.arg("pass"));
  prefs.putString("token", web.arg("token"));
  prefs.putString("server", server);
  prefs.putUInt("sleepMin", sl);
  prefs.putUInt("fails", 0);
  prefs.end();
  String p = FPSTR(PAGE_HEAD);
  p += "<div class='done'><div><div class='ok'>✓</div><h1>Saved</h1><div class='sub' style='margin-top:8px'>WaterMI is restarting and will join<br><b style='color:var(--tx)'>" +
       htmlEscape(ssid) + "</b><br><br>You can close this page and reconnect your phone to your normal Wi-Fi.</div></div></div></div></body></html>";
  web.send(200, "text/html; charset=utf-8", p);
  delay(1500);
  ESP.restart();
}

void runSetupMode(const char* why) {
  uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_STA);   // valid even before WiFi starts
  char nm[24], pw[12];
  snprintf(nm, sizeof nm, "WaterMI-Setup-%02X%02X", mac[4], mac[5]);
  snprintf(pw, sizeof pw, "wm%02x%02x%02x", mac[3], mac[4], mac[5]);  // per-board password, shown on the OLED
  apName = nm; apPass = pw;

  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(apName.c_str(), apPass.c_str());
  WiFi.scanNetworks(true);
  dns.start(53, "*", WiFi.softAPIP());       // any address -> setup page (captive portal)
  web.on("/", handleRoot);
  web.on("/save", HTTP_POST, handleSave);
  web.on("/soil", handleSoil);
  web.on("/soilcal", HTTP_POST, handleSoilCal);
  web.onNotFound([]() { web.sendHeader("Location", "http://192.168.4.1/"); web.send(302); });
  web.begin();

  const char* title = strstr(why, "first") ? "Welcome!" : strstr(why, "failed") ? "No Wi-Fi!" : "Setup mode";
  if (!showSetupQR(title, nm, pw)) {         // QR failed -> text-only screen as before
    char l3[32]; snprintf(l3, sizeof l3, "Password: %s", pw);
    showScreen(title, "With your phone join:", nm, l3, "then open the page", "192.168.4.1");
  }
  Serial.printf("Setup mode (%s): %s / %s\n", why, nm, pw);

  uint32_t t0 = millis();
  while (millis() - t0 < SETUP_TIMEOUT_MS) {
    dns.processNextRequest();
    web.handleClient();
    if (WiFi.softAPgetStationNum() > 0) t0 = millis();   // keep open while a phone is connected
    delay(5);
  }
  showScreen("Setup closed", "Nothing was changed", "(no phone for 5 min)", "Restarting...");
  delay(2000);
}

// ---------- normal mode ----------
// ---------- fast Wi-Fi reconnect ----------
// The router's BSSID + channel are kept in RTC memory (survives deep sleep). Next wake joins that router
// directly (no channel scan). If that fails within WIFI_FAST_MS, it falls back to a normal scan once.
// The cache is tied to a hash of the saved SSID + password, so changing Wi-Fi in setup invalidates it.
const uint32_t WIFI_FAST_MS = 5000;
RTC_DATA_ATTR uint8_t  rtcBssid[6];
RTC_DATA_ATTR int32_t  rtcChan = 0;
RTC_DATA_ATTR uint32_t rtcWifiHash = 0;
bool wifiFast = false;
uint32_t wifiT0 = 0;

uint32_t wifiHash() {                        // FNV-1a of ssid + pass
  uint32_t h = 2166136261u;
  for (char c : cfg.ssid) { h ^= (uint8_t)c; h *= 16777619u; }
  h ^= 0xFF; h *= 16777619u;
  for (char c : cfg.pass) { h ^= (uint8_t)c; h *= 16777619u; }
  return h;
}

void startWiFi() {
  if (wifiT0) return;                        // already started
  WiFi.persistent(false);                    // don't rewrite Wi-Fi config to flash every wake
  WiFi.mode(WIFI_STA);
  wifiFast = rtcChan > 0 && rtcWifiHash == wifiHash();
  if (wifiFast) WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str(), rtcChan, rtcBssid, true);
  else          WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
  wifiT0 = millis();
}

bool connectWiFi() {                         // waits for the join started by startWiFi() (starts it if needed)
  startWiFi();
  while (WiFi.status() != WL_CONNECTED) {
    if (wifiFast && millis() - wifiT0 > WIFI_FAST_MS) {   // cached router moved/changed channel -> normal scan
      Serial.println("Fast Wi-Fi failed -> normal connect");
      wifiFast = false; rtcChan = 0;
      WiFi.disconnect();
      WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
      wifiT0 = millis();
    }
    if (millis() - wifiT0 > WIFI_TIMEOUT_MS) { rtcChan = 0; return false; }
    delay(50);
  }
  uint8_t* b = WiFi.BSSID();
  if (b) { memcpy(rtcBssid, b, 6); rtcChan = WiFi.channel(); rtcWifiHash = wifiHash(); }
  Serial.printf("Wi-Fi %s join: %lu ms (ch %ld)\n", wifiFast ? "fast" : "normal", (unsigned long)(millis() - wifiT0), (long)rtcChan);
  return true;
}

int sendBlynk(const Readings& r) {           // returns HTTP code (200 = ok), -1 = no token
  if (cfg.token.isEmpty()) return -1;
  String url = "https://" + cfg.server + "/external/api/batch/update?token=" + cfg.token;
  if (!isnan(r.tempC)) url += "&V0=" + String(r.tempC, 1);
  if (!isnan(r.hum))   url += "&V1=" + String(r.hum, 1);
  if (!isnan(r.lux))   url += "&V2=" + String(r.lux, 0);
  url += "&V3=" + String(r.soilPct, 0) + "&V4=" + String(r.batV, 2);
  if (r.batPct >= 0) url += "&V5=" + String(r.batPct);
  WiFiClientSecure client;
  client.setInsecure();                      // draft: no certificate check yet
  HTTPClient http;
  client.setHandshakeTimeout(8); http.setConnectTimeout(4000); http.setTimeout(5000);
  if (!http.begin(client, url)) return 0;
  int code = http.GET();
  http.end();
  return code;
}

// Send to the WaterMI web database. Returns "ok", "not_linked", "too_soon", "bad_request", "off" or "http <code>".
String sendWeb(const Readings& r) {
  if (!webConfigured()) return "off";
  auto num = [](float v, int d) { return isnan(v) ? String("null") : String(v, d); };
  String body = "{\"p_board_id\":\"" + boardId + "\",\"p_board_key\":\"" + boardKey + "\"" +
                ",\"p_temperature\":" + num(r.tempC, 1) + ",\"p_humidity\":" + num(r.hum, 1) +
                ",\"p_light\":" + num(r.lux, 0) + ",\"p_soil\":" + num(r.soilPct, 0) +
                ",\"p_battery_v\":" + num(r.batV, 2) + ",\"p_battery_pct\":" + (r.batPct < 0 ? String("null") : String(r.batPct)) +
                ",\"p_interval_min\":" + String(cfg.sleepMin) + "}";
  WiFiClientSecure client;
  client.setInsecure();                      // draft: no certificate check yet
  HTTPClient http;
  client.setHandshakeTimeout(8); http.setConnectTimeout(4000); http.setTimeout(6000);
  if (!http.begin(client, String(WEB_DB_URL) + "/rest/v1/rpc/board_report")) return "http 0";
  http.addHeader("apikey", WEB_DB_KEY);
  http.addHeader("Authorization", String("Bearer ") + WEB_DB_KEY);
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(body);
  String resp = code > 0 ? http.getString() : String();
  http.end();
  if (code != 200) return "http " + String(code);
  resp.trim(); resp.replace("\"", "");      // PostgREST returns a JSON string, e.g. "ok"
  return resp;
}

// Last readings kept in RTC memory (survives deep sleep) so a timer wake can redraw them instantly after the OLED init.
struct RtcShow { float t, h, lx, soil, bv; int bp, raw; bool ok, cal; };
RTC_DATA_ATTR RtcShow rtcShow;
const uint8_t OLED_CONTRAST = 40;           // lower = less current (screen stays on all the time); raise if hard to read

void goToSleep(uint32_t seconds) {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  // OLED is NOT put to sleep: it keeps showing the last screen while the ESP32 deep-sleeps (user wants the screen always on)
  Serial.printf("Sleep %lu s\n", (unsigned long)seconds);
  Serial.flush();
  esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
  esp_deep_sleep_start();
}

void setup() {
  setCpuFrequencyMhz(80);                    // power saving: 80 MHz is enough for sensors + Wi-Fi + HTTPS
  Serial.begin(115200);
  bool timerWake = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER;
  if (!timerWake) delay(200);
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_SOIL, ADC_11db);
  analogSetPinAttenuation(PIN_BAT, ADC_11db);
  Wire.begin(PIN_SDA, PIN_SCL);
  oled.begin();
  oled.setPowerSave(0);
  oled.setContrast(OLED_CONTRAST);
  if (timerWake && rtcShow.ok) {             // redraw the last readings right away (init clears the screen)
    Readings p; p.tempC = rtcShow.t; p.hum = rtcShow.h; p.lux = rtcShow.lx; p.soilPct = rtcShow.soil;
    p.batV = rtcShow.bv; p.batPct = rtcShow.bp; p.soilRaw = rtcShow.raw; p.soilCal = rtcShow.cal;
    showReadings(p, "Updating...");
  }
  dht.begin();
  loadConfig();
  initBoardIdentity();
  Serial.printf("Board link code: %s\n", linkCode().c_str());

  // power switch turned on (not a timer wake): count quick off/on cycles
  if (!timerWake) {
    uint32_t pc = getCounter("pcycle") + 1;
    if (pc >= CYCLES_TO_SETUP) {
      setCounter("pcycle", 0);
      showSwitchCount(pc, 0);
      delay(1200);
      runSetupMode("by power switch x3");
      goToSleep(5);
    }
    setCounter("pcycle", pc);
    uint32_t t0 = millis(), el;
    while ((el = millis() - t0) < CYCLE_WINDOW_MS) { showSwitchCount(pc, CYCLE_WINDOW_MS - el); delay(100); }
    setCounter("pcycle", 0);                 // stayed on -> not a quick cycle
    showScreen("WaterMI", "Measuring...");
  }

  if (cfg.ssid.isEmpty()) {                  // first start
    runSetupMode("first start");
    goToSleep(5);
  }

  // start the Wi-Fi join as soon as battery + soil are read (skipped when the battery is low)
  Readings r = readAll(true, [](const Readings& x) { if (!(x.batPct >= 0 && x.batV < LOW_BAT_VOLT)) startWiFi(); });
  Serial.printf("T=%.1f H=%.1f lux=%.0f soilRaw=%d soil=%.0f%% (dry %d wet %d %s) bat=%.2fV now, %.2fV filtered, %d%%\n",
                r.tempC, r.hum, r.lux, r.soilRaw, r.soilPct, soilDry, soilWet, soilCal ? "calibrated" : "DEFAULT", r.batRawV, r.batV, r.batPct);
  rtcShow = { r.tempC, r.hum, r.lux, r.soilPct, r.batV, r.batPct, r.soilRaw, true, r.soilCal };

  // The screen stays on while sleeping, so no extra awake time just to show values (SHOW_MS waits removed).
  if (r.batPct >= 0 && r.batV < LOW_BAT_VOLT) {   // only a real battery reading (USB power / sense fault -> skip)
    showLowBattery(r);
    goToSleep(LOW_BAT_SLEEP_SEC);
  }

  showReadings(r, "Sending...");
  uint32_t sleepSec = cfg.sleepMin * 60;
  char st[32];
  if (!connectWiFi()) {
    uint32_t f = getCounter("fails") + 1;
    setCounter("fails", f);
    snprintf(st, sizeof st, "No Wi-Fi, retry %lu min", (unsigned long)cfg.sleepMin);
    showReadings(r, st);
    if (f >= FAILS_TO_SETUP) { setCounter("fails", 0); runSetupMode("WiFi failed x3"); goToSleep(5); }
    goToSleep(sleepSec);
  }
  if (getCounter("fails") != 0) setCounter("fails", 0);   // write flash only when needed
  String webRes = sendWeb(r);                // WaterMI website (main path)
  int code = sendBlynk(r);                   // Blynk (optional, only if a token is set)
  Serial.printf("Web: %s · Blynk HTTP %d\n", webRes.c_str(), code);
  if (webRes == "not_linked") {              // board not linked to a plant yet: show the link code
    showScreen("Almost done!", "On the WaterMI web:", "Sensors > Board code", "type this code:", linkCode().c_str());
    goToSleep(sleepSec);                     // code stays on screen while sleeping
  }
  if (webRes == "ok" || code == 200)          snprintf(st, sizeof st, "Sent! Next in %lu min", (unsigned long)cfg.sleepMin);
  else if (webRes == "too_soon")              snprintf(st, sizeof st, "Sent just now - OK");
  else if (webRes == "off" && code == -1)     snprintf(st, sizeof st, "Online not set up");
  else                                        snprintf(st, sizeof st, "Send failed, retry %lu min", (unsigned long)cfg.sleepMin);
  showReadings(r, st);
  goToSleep(sleepSec);
}

void loop() {}   // never reached: setup() always ends in deep sleep
