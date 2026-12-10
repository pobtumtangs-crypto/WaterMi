/*
  WaterMI - HARDWARE TEST (R2 layout, same pins as WaterMI_C3_R2.ino)
  10 Dec 2026 - checks that every board and sensor answers. No WiFi login, no Blynk, no deep sleep.

  Pins: soil GPIO3 · battery sense GPIO4 (100k/100k, x2) · I2C SDA GPIO7 / SCL GPIO6 · DHT22 GPIO10
  I2C:  OLED SH1106 0x3C (or 0x3D) · BH1750 0x23 (ADDR open/GND) or 0x5C (ADDR to VCC)

  What it does
    1. Once at start: I2C scan (lists every address found) + WiFi scan (checks the radio/antenna)
    2. Every 2 s: reads DHT22, BH1750, soil, battery -> prints PASS/FAIL to Serial (115200) and shows on the OLED
  How to read the results
    - Soil: raw value should CHANGE when you touch / dip the probe in water (dry and wet raw = calibration values)
    - Light: cover the sensor -> lux drops, shine a phone light -> lux rises
    - DHT22: breathe on it -> humidity rises
    - Battery: only meaningful when the power switch is ON (sense point is after the switch).
      Run once on battery only (USB unplugged) to test TP4056 -> switch -> boost -> VIN.

  Board: ESP32C3 Dev Module · USB CDC On Boot: Enabled · Partition: Huge APP
  Libraries: "DHT sensor library" (Adafruit) + "Adafruit Unified Sensor", "U8g2"
*/
#include <Wire.h>
#include <WiFi.h>
#include <DHT.h>
#include <U8g2lib.h>

const int PIN_SOIL = 3, PIN_BAT = 4, PIN_SDA = 7, PIN_SCL = 6, PIN_DHT = 10;

DHT dht(PIN_DHT, DHT22);
U8G2_SH1106_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);

uint8_t oledAddr = 0, bhAddr = 0;
int wifiNets = -1;
bool bhStarted = false;

bool i2cPing(uint8_t a) { Wire.beginTransmission(a); return Wire.endTransmission() == 0; }

void i2cScan() {
  Serial.println(F("\n--- I2C scan (SDA 7 / SCL 6) ---"));
  int n = 0;
  for (uint8_t a = 1; a < 127; a++) {
    if (!i2cPing(a)) continue;
    n++;
    const char *what = "unknown device";
    if (a == 0x3C || a == 0x3D) { what = "OLED"; if (!oledAddr) oledAddr = a; }
    if (a == 0x23 || a == 0x5C) { what = "BH1750 light"; if (!bhAddr) bhAddr = a; }
    Serial.printf("  found 0x%02X  %s\n", a, what);
  }
  if (n == 0) Serial.println(F("  NOTHING found -> check SDA/SCL swapped, 3V3/GND to OLED and BH1750"));
  Serial.printf("  OLED   : %s\n", oledAddr ? "PASS" : "FAIL (not on bus)");
  Serial.printf("  BH1750 : %s%s\n", bhAddr ? "PASS" : "FAIL (not on bus)",
                bhAddr == 0x5C ? "  NOTE: at 0x5C, main firmware expects 0x23 -> ADDR pin must be open/GND" : "");
}

void wifiScan() {
  Serial.println(F("\n--- WiFi radio scan ---"));
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  wifiNets = WiFi.scanNetworks();
  if (wifiNets <= 0) Serial.println(F("  FAIL: no networks seen (radio/antenna problem, or really no WiFi nearby)"));
  else {
    Serial.printf("  PASS: %d networks\n", wifiNets);
    for (int i = 0; i < wifiNets && i < 5; i++) Serial.printf("   %ddBm  %s\n", WiFi.RSSI(i), WiFi.SSID(i).c_str());
  }
  WiFi.scanDelete();
  WiFi.mode(WIFI_OFF);
}

float readLux() {
  if (!bhAddr) return NAN;
  if (!bhStarted) {                                   // power on + continuous high-res mode
    Wire.beginTransmission(bhAddr); Wire.write(0x01); if (Wire.endTransmission() != 0) return NAN;
    Wire.beginTransmission(bhAddr); Wire.write(0x10); if (Wire.endTransmission() != 0) return NAN;
    bhStarted = true; delay(180);
  }
  if (Wire.requestFrom((int)bhAddr, 2) != 2) { bhStarted = false; return NAN; }
  uint16_t raw = (Wire.read() << 8) | Wire.read();
  return raw / 1.2f;
}

int avgRaw(int pin)  { long s = 0; for (int i = 0; i < 16; i++) { s += analogRead(pin); delay(2); } return s / 16; }
int avgMv(int pin)   { long s = 0; for (int i = 0; i < 16; i++) { s += analogReadMilliVolts(pin); delay(2); } return s / 16; }

void setup() {
  Serial.begin(115200);
  delay(2000);                                        // time to open Serial Monitor
  Serial.println(F("\n===== WaterMI hardware test ====="));
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_SOIL, ADC_11db);
  analogSetPinAttenuation(PIN_BAT, ADC_11db);
  Wire.begin(PIN_SDA, PIN_SCL);
  i2cScan();
  if (oledAddr) { oled.setI2CAddress(oledAddr * 2); oled.begin(); }
  dht.begin();
  if (oledAddr) { oled.clearBuffer(); oled.setFont(u8g2_font_6x12_tf); oled.drawStr(0, 12, "WaterMI test"); oled.drawStr(0, 28, "WiFi scan..."); oled.sendBuffer(); }
  wifiScan();
  Serial.println(F("\n--- live readings every 2 s ---"));
}

void loop() {
  float t = dht.readTemperature(), h = dht.readHumidity();
  float lux = readLux();
  int soilRaw = avgRaw(PIN_SOIL), soilMv = avgMv(PIN_SOIL);
  float vbat = avgMv(PIN_BAT) * 2 / 1000.0f;

  bool dhtOk = !isnan(t) && !isnan(h);
  bool luxOk = !isnan(lux);
  bool soilOk = soilRaw > 20 && soilRaw < 4075;       // stuck at 0 or 4095 = open wire / short
  bool batOk = vbat > 3.0f && vbat < 4.35f;

  Serial.printf("DHT22 %s %5.1fC %5.1f%% | Light %s %8.1f lx | Soil %s raw %4d (%4d mV) | Bat %s %.2f V | WiFi %s\n",
                dhtOk ? "OK  " : "FAIL", t, h, luxOk ? "OK  " : "FAIL", lux,
                soilOk ? "OK  " : "CHK ", soilRaw, soilMv, batOk ? "OK  " : "CHK ", vbat,
                wifiNets > 0 ? "OK" : "FAIL");

  if (oledAddr) {
    char l[32];
    oled.clearBuffer();
    oled.setFont(u8g2_font_6x12_tf);
    oled.drawStr(0, 10, "WaterMI HW test");
    if (dhtOk) snprintf(l, sizeof l, "DHT %.1fC %.0f%%", t, h); else snprintf(l, sizeof l, "DHT  FAIL");
    oled.drawStr(0, 22, l);
    if (luxOk) snprintf(l, sizeof l, "Light %.0f lx", lux); else snprintf(l, sizeof l, "Light FAIL");
    oled.drawStr(0, 34, l);
    snprintf(l, sizeof l, "Soil raw %d %s", soilRaw, soilOk ? "" : "?");
    oled.drawStr(0, 46, l);
    snprintf(l, sizeof l, "Bat %.2fV WiFi %s", vbat, wifiNets > 0 ? "OK" : "X");
    oled.drawStr(0, 58, l);
    oled.sendBuffer();
  }
  delay(2000);
}
