# ESP32-C3 E-Paper 2.9" Desk Dashboard & Weather Station

<p align="center">
  <img src="https://img.shields.io/badge/MCU-ESP32--C3%20SuperMini%20(RISC--V)-blue?style=for-the-badge&logo=espressif" alt="ESP32-C3" />
  <img src="https://img.shields.io/badge/Display-WeAct%202.9%22%20E--Paper%20(SSD1680)-black?style=for-the-badge" alt="E-Paper 2.9" />
  <img src="https://img.shields.io/badge/Battery-1S%20LiPo%20Airsoft%20%2B%20TP4056-brightgreen?style=for-the-badge" alt="1S LiPo Airsoft" />
  <img src="https://img.shields.io/badge/Framework-Arduino%20%2F%20PlatformIO-blueviolet?style=for-the-badge" alt="Arduino / PlatformIO" />
</p>

Low-power desk clock and weather station built around an **ESP32-C3 SuperMini**, a **WeAct Studio 2.9" monochrome E-Paper display (`296×128`, SSD1680)**, **AHT20 + BMP280** environmental sensors, and an autonomous **1S Airsoft LiPo pouch cell** managed by a **TP4056** USB-C charger/protection module. This repository includes the complete Arduino/PlatformIO firmware, KiCad electrical schematic, SolidWorks / STEP / STL mechanical CAD files, and build photography.

<p align="center">
  <img src="JPG/hero_desk_setup.jpg" width="49%" alt="Desk Dashboard Setup" />
  <img src="JPG/hero_angled_flip_clock.jpg" width="49%" alt="Angled Flip Clock View" />
</p>

---

## Features

- **6 Screens with Physical Button Navigation (`PREV <` / `NEXT >`):** Main Dashboard, Detailed Indoor Sensors, Full Weather API, 5-Day Forecast, Split-Flap Flip Clock, and Hardware Diagnostics.
- **Flicker-Free 1-Minute Clock:** *Fast Partial Refresh* (~`0.78 s`) every minute without full-screen flashing, preserving the currently selected screen.
- **Anti-Ghosting Duty Cycle (15 min):** NTP + OpenWeatherMap sync followed by a *Full Refresh* and immediate radio shutdown (`WiFi.mode(WIFI_OFF)`).
- **Light Sleep Power Management:** Between minute ticks, the ESP32-C3 enters `esp_light_sleep_start()` with RTC timer and GPIO button wakeup.
- **Calibrated LiPo Battery Telemetry (`GPIO 3`):** Voltage sensing via a `100 kΩ + 100 kΩ` resistor divider (`VOLTAGE_DIVIDER_RATIO = 2.061f`) and 1S LiPo discharge curve (`3.30 V – 4.18 V`).
- **Captive Wi-Fi Provisioning AP (`ESP32_Weather`):** Smartphone-friendly setup portal with captive DNS and persistent NVS (`Preferences`) storage.
- **Closed-Case USB Flashing:** Holding **`NEXT >` for `>= 1.2 s`** enables **`USB FLASH AWAKE (120s)`**, pausing Light Sleep for 2 minutes so the USB-CDC port stays active without opening the enclosure.

---

## Physical Controls

| Control | Short Press | Hold (`>= 1.2 s`) |
|---|---|---|
| **`PREV` (`<`, `GPIO 21`)** | Previous screen | Force immediate Wi-Fi + NTP + 5-day weather sync |
| **`NEXT` (`>`, `GPIO 20`)** | Next screen | Activate **`USB FLASH AWAKE (120s)`** (pauses Light Sleep for USB upload) |
| **`BOOT` (`GPIO 9`)** | — | Hold on startup to force the `ESP32_Weather` AP setup portal |
| **`KCD11` Switch** | Main power ON / OFF | — |

---

## Captive Portal Wi-Fi Setup (AP Mode)

No hardcoded credentials are required to deploy the firmware:

1. **Trigger:** Launches automatically on first boot without saved Wi-Fi credentials, after a failed Wi-Fi connection, or by holding **`BOOT` (`GPIO 9`)** during power-up.
2. **Access Point:** The ESP32-C3 scans nearby `2.4 GHz` networks and starts an open SoftAP named **`ESP32_Weather`** (Channel 1, IP **`192.168.4.1`**).
3. **Captive DNS Redirect:** Connecting from a phone or PC automatically triggers the OS captive portal popup (Android, iOS/macOS, Windows) or opens directly at **`http://192.168.4.1`**.
4. **Configurable Fields:**
   - Detected `2.4 GHz` Wi-Fi network dropdown (with RSSI in dBm) or manual hidden SSID input;
   - Wi-Fi Password;
   - OpenWeatherMap City & Country code (e.g., `Curitiba,BR`);
   - OpenWeatherMap API Key.
5. Clicking **Save & Connect** stores all settings in ESP32 NVS (`Preferences`) and reboots directly into normal operation.

---

## Electrical Schematic & Hardware

<p align="center">
  <img src="Cad/Electrical/E_Paper_Dashboard.png" width="100%" alt="Complete Wiring Schematic - ESP32-C3 E-Paper Dashboard" />
</p>

- Editable KiCad schematic: [`Cad/Electrical/E_Paper_Dashboard.kicad_sch`](Cad/Electrical/E_Paper_Dashboard.kicad_sch)

| Component | Specification |
|---|---|
| Microcontroller | ESP32-C3 SuperMini (RISC-V, native USB-Serial-JTAG) |
| Display | WeAct Studio 2.9" B&W E-Paper (`296×128`, SSD1680 controller, SPI) |
| Temp / Humidity Sensor | AHT20 (`I²C 0x38`) |
| Barometric Sensor | BMP280 (`I²C 0x76` / `0x77`) |
| Battery & Charger | **1S Airsoft LiPo Pouch Cell** (`3.7 V` nominal / `4.20 V` full) + **TP4056 USB-C** + **KCD11** switch |
| Voltage Divider | `R1 = 100 kΩ` + `R2 = 100 kΩ` wired to `GPIO 3` (`ADC1_CH3`, calibration `2.061f`) |

### ESP32-C3 SuperMini Pinout

| GPIO | Connection | Function |
|---:|---|---|
| `0` | E-Paper | `BUSY` |
| `1` | E-Paper | `RST` |
| `2` | E-Paper | `DC` *(swapped from strapping pin so `GPIO 3` handles ADC)* |
| `3` | `100k + 100k` Divider | `BAT_ADC` (`ADC1_CH3`) |
| `4` | AHT20 + BMP280 | `SDA` (`I²C`, 3.3 V) |
| `5` | AHT20 + BMP280 | `SCL` (`I²C`, 3.3 V) |
| `6` | E-Paper | `SCK` (`SPI`) |
| `7` | E-Paper | `MOSI` (`SPI`) |
| `8` | Onboard LED | Status / Heartbeat indicator |
| `9` | `BOOT` Button | Hold at boot to open AP portal |
| `10` | E-Paper | `CS` (`SPI`) |
| `20` | `NEXT >` Button | `INPUT_PULLUP` (active LOW to `GND`) |
| `21` | `PREV <` Button | `INPUT_PULLUP` (active LOW to `GND`) |

<p align="center">
  <img src="JPG/hardware_sensors_and_divider.jpg" width="60%" alt="100k+100k Voltage Divider and AHT20 + BMP280 Module" />
</p>

> **Measured Bench Runtime:** running continuously with 1-minute partial clock updates (60 wakeups/hour) and 15-minute Wi-Fi/weather refreshes, the prototype logged **12 days and 3 hours (`17,470 min`)** down to `8%` (`~3.58 V`) on a single charge of the 1S Airsoft LiPo cell.

---

## Dashboard Screens

| Screen 1 — Main | Screen 2 — Climate & Sensors |
| :---: | :---: |
| ![Screen 1 Main](JPG/screen_01_main.jpg) | ![Screen 2 Sensors](JPG/screen_02_sensors.jpg) |

| Screen 3 — Full Weather API | Screen 4 — 5-Day Forecast |
| :---: | :---: |
| ![Screen 3 Full Weather](JPG/screen_03_weather_full.jpg) | ![Screen 4 5-Day Forecast](JPG/screen_04_forecast_5day.jpg) |

| Screen 5 — Flip Clock | Screen 6 — Diagnostics |
| :---: | :---: |
| ![Screen 5 Flip Clock](JPG/screen_05_flip_clock.jpg) | ![Screen 6 Diagnostics](JPG/screen_06_diagnostics.jpg) |

---

## Enclosure CAD & Assembly (`Cad/`)

The compact `104.0 × 64.0 × 36.5 mm` enclosure was designed in SolidWorks / B-Rep for FDM 3D printing with side cutouts for both the **TP4056** USB-C (charging) and **ESP32-C3** USB-C (data/flashing), a front vent grille for the **AHT20+BMP280**, and a panel mount cutout for the **KCD11** rocker switch.

<p align="center">
  <img src="JPG/cover_v2_militar_boot.jpg" width="49%" alt="Military Cover v2 Boot Screen" />
  <img src="JPG/case_rear_stand_switch.jpg" width="49%" alt="Rear View with Stand and Switch" />
</p>

<p align="center">
  <img src="JPG/assembly_05_internal_electronics.jpg" width="49%" alt="Internal Electronics with 1S LiPo" />
  <img src="JPG/assembly_06_epaper_rear_harness.jpg" width="49%" alt="Front Cover Rear Wiring Harness" />
</p>

CAD files organized in [`Cad/`](Cad/):
- **STEP (`Case.STEP`, `Cover.STEP`):** [`Cad/Step/`](Cad/Step/)
- **STL (`Case.STL`, `Cover.stl`):** [`Cad/STL/`](Cad/STL/)
- **SolidWorks (`Asm.SLDASM`, parts):** [`Cad/SLD/`](Cad/SLD/)
- **KiCad Schematic & PNG:** [`Cad/Electrical/`](Cad/Electrical/)

---

## Build & Flash

### Option 1 — PlatformIO (VS Code / CLI)

```powershell
pio run
pio run --target upload
pio device monitor
```

### Option 2 — Arduino IDE

1. Install required libraries via **Library Manager**:
   - `GxEPD2` (`^1.5.8`)
   - `Adafruit GFX Library`
   - `Adafruit AHTX0`
   - `Adafruit BMP280 Library`
   - `ArduinoJson` (`v7.x`)
2. Select under **Tools**:
   - **Board:** `ESP32C3 Dev Module`
   - **USB CDC On Boot:** `Enabled`
   - **Partition Scheme:** **`Huge APP (3MB No OTA/1MB SPIFFS)`** *(or `No OTA (2MB APP/2MB SPIFFS)` — sketch exceeds the default 1.2 MB OTA partition)*
3. To flash without opening the enclosure, hold **`NEXT >` for `1.2 s`** to enter `USB FLASH AWAKE (120s)` before clicking **Upload**.

---

## Repository Structure

```text
├── Code/
│   ├── E_Paper_Dashboard.ino      # Main firmware (ESP32-C3 + 6 screens + Light Sleep)
│   └── flip_digits.h              # 40x68 px bitmaps for Split-Flap Flip Clock mode
├── Cad/
│   ├── Electrical/
│   │   ├── E_Paper_Dashboard.kicad_sch
│   │   └── E_Paper_Dashboard.png  # High-res exported wiring schematic
│   ├── Step/Case.STEP, Cover.STEP
│   ├── STL/Case.STL, Cover.stl
│   └── SLD/Asm.SLDASM, *.SLDPRT
├── JPG/                           # Organized hardware, screen, and build photos
├── tools/                         # Image preparation and rectification scripts
├── platformio.ini                 # PlatformIO configuration (src_dir = Code)
└── README.md
```
