# WaterMI project handoff (10 December 2026)

Everything needed to continue WaterMI is in this repository: the website, the database migrations and the robot firmware. The user setup guide is in [README.md → WaterMI Robot Setup](README.md#watermi-robot-setup-no-blynk-needed).

## What is where

| Part | Location | Status |
|---|---|---|
| Website (Node/Express + static front end) | `server.js`, `public/` | Live on Render ([watermi.onrender.com](https://watermi.onrender.com)), deploys from `main` |
| Database schema + migrations | `supabase/migrations/`, `supabase-schema.sql` | All migrations up to `20261210010000` written; see "Database" |
| Robot firmware (ESP32-C3) | `firmware/WaterMI_C3_R2/WaterMI_C3_R2.ino` | Flashed and running on 2 boards (see "Robots") |
| Hardware test sketch | `firmware/WaterMI_C3_Test/WaterMI_C3_Test.ino` | Checks I2C, Wi-Fi, DHT22, BH1750, soil and battery; prints PASS/FAIL |
| Older Blynk firmware | `arduino/watermi_blynk/` | Unchanged; the website's Blynk path still works |

## How the live data flows (no Blynk, no extra server)

1. The robot wakes from deep sleep, reads its sensors and joins Wi-Fi.
2. It calls the Supabase function `board_report()` over HTTPS with the public anon key, its board ID and its 10-character secret key.
3. `board_report()` checks the key against a SHA-256 hash stored on the plant, validates the values, and writes them into `plants.sensors`. It allows at most one report per 20 s per board.
4. The website reads the plant as before and shows the readings, a live/waiting/offline dot and the board battery.
5. Users link a board by typing its code (`WM-XXXXXX-XXXXX-XXXXX`, shown on the robot's setup page and screen) under **Sensors → Board link code**. One board feeds one plant.

## Robot firmware

**Build settings**
- Board: ESP32-C3, FQBN `esp32:esp32:esp32c3:CDCOnBoot=cdc,PartitionScheme=huge_app`, ESP32 Arduino core **4.0.0**
- Libraries: DHT sensor library 1.4.7, Adafruit Unified Sensor 1.1.15, U8g2 2.36.19. The QR code uses Espressif's `qrcode` component that ships with the core (no extra library).
- Before compiling, set `WEB_DB_URL` and `WEB_DB_KEY` near the top of the sketch to the same Supabase project URL and **anon** key the website uses (Render's `SUPABASE_URL` / `SUPABASE_ANON_KEY`). They are placeholders in the repo. Never put the `service_role` key in firmware.

```bash
arduino-cli compile --fqbn "esp32:esp32:esp32c3:CDCOnBoot=cdc,PartitionScheme=huge_app" firmware/WaterMI_C3_R2
arduino-cli upload  -p COM7 --fqbn "esp32:esp32:esp32c3:CDCOnBoot=cdc,PartitionScheme=huge_app" firmware/WaterMI_C3_R2
```
The robot deep-sleeps between readings and its USB port disappears. Upload while it is awake (just after a wake) or hold **BOOT** while plugging in USB. Wi-Fi settings, board key and soil calibration live in NVS and survive re-flashing.

**Pins and hardware**

| Item | Detail |
|---|---|
| Soil sensor (capacitive, analog) | GPIO3 |
| Battery sense | GPIO4 through 100k/100k divider (×2) + 100 nF to GND |
| I2C | SDA GPIO7, SCL GPIO6: OLED SH1106 128×64 at 0x3C, BH1750 at 0x23 |
| DHT22 | GPIO10 |
| Power | 1-cell LiPo → TP4056 charger → switch → boost → board. Charge through the TP4056 USB-C port only. |

**Main features**
- Setup mode with its own Wi-Fi (`WaterMI-Setup-XXXX`) and a Wi-Fi QR code on the screen; opens on first start, after flipping the switch OFF/ON 3 times (screen counts 1/3, 2/3, 3/3), or after 3 failed Wi-Fi connections in a row.
- Setup page: Wi-Fi, measure interval (2/5/15/30/60 min), optional Blynk token, board link code with Copy button, live soil calibration (Save as dry / Save as wet / Reset).
- Screen stays on during deep sleep (contrast 40), redraws the last readings instantly on wake, shifts 0–2 px each wake against burn-in.
- Battery %: 16-sample trimmed mean, 21-point LiPo table, filter kept in RTC memory, `BAT_CAL` per-board constant. Below 2.5 V = "USB", above 4.4 V = "?" (sense fault).
- Power: CPU 80 MHz, Wi-Fi starts during the DHT22 wait, router BSSID + channel cached in RTC memory for fast reconnect (falls back to a normal scan after 5 s), short HTTPS timeouts.

## Robots

| Board ID | State on 10 Dec 2026 |
|---|---|
| WM-088C84 | Latest firmware. Battery reading correct (3.97 V vs 3.9 V on a meter). On the last check it failed to join Wi-Fi 3 times and opened setup mode: Wi-Fi needs to be entered again. |
| WM-799ECC | Latest firmware, waiting for Wi-Fi setup. Earlier it read 5.75 V on a 3.9 V battery (divider to GND open?) and ~0 V on the soil input: both **not confirmed fixed**. |

Each board's full link code contains its secret key: read it from the robot's setup page, not from this file.

## Database

Run every file in `supabase/migrations/` in order in the Supabase SQL Editor of the project the website uses. Both new files are safe to run again.
- `20261210000000_board_live_readings.sql`: board columns on `plants`, `board_report()`.
- `20261210010000_security_advisor_fixes.sql`: pinned `search_path`, `board_report()` revoked from `authenticated`, RLS policies use `(select auth.uid())`.

Expected Security Advisor warnings that stay: **Public Can Execute SECURITY DEFINER** on `board_report` (intentional, this is how robots post) and **Leaked Password Protection** (an Auth setting, possibly paid-plan only).

## Open items

1. **"Database is missing the board columns" on the website.** The columns and function exist in the Supabase project the robots use. Check that Render's `SUPABASE_URL` points to that same project; if it points elsewhere, run the migrations there or change the env var.
2. **Soil calibration**: the wet default (1300 raw) is assumed, not measured. Calibrate each board on its setup page.
3. **Battery**: `BAT_CAL` is 1.000 on all boards; set it per board from a multimeter reading. The % table is a published average, not measured on this cell.
4. **Battery life**: estimated about 3.5 days at a 2-minute interval (estimate, not measured). The soil sensor (~4–5 mA, always on), the always-on OLED and the boost converter dominate. Biggest gain needs a hardware change: power the soil sensor from a GPIO/MOSFET only while measuring. Measure real current with a meter in series with the battery first.
5. **Screen layout**: positions were worked out from font sizes; check for overlaps on the real OLED.
6. **Website**: logged-in pages and animations were not checked in a real browser after the last change; the Apple-style restyle was reverted to the original look with an animation layer (`public/style.css`, after the original rules).
7. **Supabase Auth**: consider enabling leaked-password protection if the plan allows it.
