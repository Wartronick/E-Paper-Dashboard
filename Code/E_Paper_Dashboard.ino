/*
 * ======================================================================================
 * Project: ESP32-C3 SuperMini E-Paper 2.9" Weather Station & Desk Clock
 * Hardware:
 *   - Microcontroller: ESP32-C3 SuperMini (RISC-V)
 *   - Display: WeAct Studio 2.9" B&W E-Paper (SSD1680, 296x128 pixels, SPI)
 *   - Environmental Sensor: AHT20 + BMP280 (I2C)
 * Features:
 *   - Real-Time Clock synchronized via NTP (Network Time Protocol)
 *   - Indoor Climate Monitoring (Temperature, Humidity, Barometric Pressure)
 *   - Outdoor Weather Data via OpenWeatherMap API
 *   - High-contrast Vector Weather Icons (Clear, Clouds, Rain, Thunderstorm, Mist)
 *   - Multi-screen navigation architecture (prepared for physical push buttons)
 * ======================================================================================
 * Required Libraries (Install via Arduino Library Manager):
 *   1. GxEPD2 (by Jean-Marc Zingg)
 *   2. Adafruit GFX Library (by Adafruit)
 *   3. Adafruit AHTX0 (by Adafruit)
 *   4. Adafruit BMP280 Library (by Adafruit)
 *   5. ArduinoJson (by Benoit Blanchon, v7.x or v6.x)
 * ======================================================================================
 */

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <Wire.h>
#include <SPI.h>
#include <time.h>
#include <math.h>
#include <ArduinoJson.h>
#include <GxEPD2_BW.h>
#include <Adafruit_AHTX0.h>
#include <Adafruit_BMP280.h>
#include "esp_sleep.h"
#include "driver/gpio.h"
#include "flip_digits.h"

// -----------------------------------------------------------------------------
// USER CONFIGURATION (DEFAULT FALLBACKS - STORED IN FLASH PREFERENCES)
// -----------------------------------------------------------------------------
String wifi_ssid     = "";
String wifi_password = "";
// Keep API credentials out of source control. Configure through the captive portal.
String owm_api_key   = "";
String owm_city      = "Curitiba,BR";
const char* OWM_UNITS = "metric";      // "metric" for Celsius, "imperial" for Fahrenheit

// Timezone configuration (UTC-3 for Brasilia / Curitiba Standard Time)
// Offset in seconds: -3 hours * 3600 seconds = -10800
const long  GMT_OFFSET_SEC      = -3 * 3600;
const int   DAYLIGHT_OFFSET_SEC = 0;
const char* NTP_SERVER_1        = "pool.ntp.org";
const char* NTP_SERVER_2        = "time.nist.gov";

// Update intervals (in milliseconds)
const unsigned long WEATHER_UPDATE_INTERVAL_MS = 15UL * 60UL * 1000UL; // 15 minutes
const unsigned long DISPLAY_CLOCK_INTERVAL_MS   = 60UL * 1000UL;        // 1 minute

// Bottom footer customizable phrase
const char* CUSTOM_FOOTER_PHRASE = "WARTRONICK - Stay focused & keep building.";

// -----------------------------------------------------------------------------
// PIN DEFINITIONS - ESP32-C3 SuperMini
// -----------------------------------------------------------------------------
// Battery voltage is sensed from TP4056 OUT+ through a 100k + 100k divider.
// GPIO 3 is calibrated with the measured factor below (example: 1917 mV -> 3.95 V).
#define BATTERY_ADC_PIN         3
#define VOLTAGE_DIVIDER_RATIO   2.061f

// Physical Boot Button (GPIO 9 on ESP32-C3 SuperMini) - Hold on boot to force Wi-Fi AP portal
#define BTN_BOOT_PIN            9

// I2C Bus (AHT20 + BMP280 Sensors)
#define I2C_SDA_PIN             4
#define I2C_SCL_PIN             5

// SPI Bus & Control Pins (WeAct 2.9" E-Paper)
#define EPD_SCK_PIN             6
#define EPD_MOSI_PIN            7
#define EPD_CS_PIN             10
#define EPD_DC_PIN              2
#define EPD_RST_PIN             1
#define EPD_BUSY_PIN            0

// Onboard Status LED (Heartbeat indicator)
#define LED_PIN                 8

// Navigation Buttons (GPIO 20 / RX = NEXT, GPIO 21 / TX = PREV -> wire to GND)
#define BTN_NEXT_PIN            20
#define BTN_PREV_PIN            21

// -----------------------------------------------------------------------------
// DISPLAY DRIVER CONFIGURATION (GxEPD2)
// -----------------------------------------------------------------------------
// WeAct Studio 2.9" B&W (296x128 pixels, SSD1680 controller)
GxEPD2_BW<GxEPD2_290_BS, GxEPD2_290_BS::HEIGHT> display(
    GxEPD2_290_BS(EPD_CS_PIN, EPD_DC_PIN, EPD_RST_PIN, EPD_BUSY_PIN)
);

// -----------------------------------------------------------------------------
// SENSOR OBJECTS
// -----------------------------------------------------------------------------
Adafruit_AHTX0 aht;
Adafruit_BMP280 bmp(&Wire);

bool aht_available = false;
bool bmp_available = false;
bool wifi_connected = false;
String last_ip = "0.0.0.0";

// -----------------------------------------------------------------------------
// DATA STRUCTURES
// -----------------------------------------------------------------------------
struct IndoorData {
    float temperature = 0.0f;
    float humidity    = 0.0f;
    float pressure    = 0.0f;
    bool  valid       = false;
};

struct OutdoorData {
    float  temp            = 0.0f;
    float  feels_like      = 0.0f;
    float  temp_min        = 0.0f;
    float  temp_max        = 0.0f;
    int    humidity        = 0;
    float  pressure        = 0.0f;
    float  wind_speed      = 0.0f;
    int    wind_deg        = 0;
    float  wind_gust       = 0.0f;
    int    clouds          = 0;
    long   visibility      = 0;
    time_t sunrise         = 0;
    time_t sunset          = 0;
    long   timezone_offset = -10800;
    char   main[32]        = "N/A";
    char   desc[48]        = "Waiting for data...";
    char   city[32]        = "Curitiba";
    bool   valid           = false;
};

struct ForecastDay {
    char  dayName[4] = "---";
    int   dayNum     = 0;
    float tempMin    = 99.0f;
    float tempMax    = -99.0f;
    int   pop        = 0;
    char  main[16]   = "Clouds";
};

struct BatteryData {
    float    voltage = 0.0f;
    uint32_t rawMv   = 0;
    uint16_t rawAdc  = 0;
    int      percent = 0;
    bool     present = false;
};

IndoorData  indoor;
OutdoorData outdoor;
ForecastDay forecast[5];
int         forecast_count = 0;
bool        forecast_valid = false;
BatteryData battery;

// Navigation state (6-screen cycle, starts on Main at boot, holds active page across refreshes)
enum ScreenMode {
    SCREEN_MAIN         = 0, // Página 1: Inicial
    SCREEN_SENSORS      = 1, // Página 2: Clima & Sensores (com ícones)
    SCREEN_WEATHER_FULL = 2, // Página 3: Clima Completo da API
    SCREEN_FORECAST     = 3, // Página 4: Previsão para 5 Dias
    SCREEN_FLIP_CLOCK   = 4, // Página 5: Relógio Flip Clock (Google Nest style)
    SCREEN_DIAG         = 5, // Página 6: Diagnóstico Battery & Sensors
    SCREEN_COUNT        = 6
};
ScreenMode currentScreen = SCREEN_MAIN;

// Timers
unsigned long lastWeatherFetch = 0;
unsigned long lastDisplayRefresh = 0;
int lastRenderedMinute = -1;
bool usbFlashMode = false;
unsigned long usbFlashUntil = 0;

void loadConfig();
void saveConfig(const String& s, const String& p, const String& k, const String& c);
void initSensors();
void readIndoorSensors();
void readBattery();
bool connectWifi(uint32_t timeoutMs = 10000);
void disconnectWifi();
void startCaptivePortal();
int  checkButtonPress(int pin);
bool handleButtons();
bool fetchOutdoorWeather();
bool fetchWeatherForecast();
void syncNtpTime();
void updateStatusLed();
void drawIndoorIcon(int16_t x, int16_t y);
void drawWeatherIcon(int16_t x, int16_t y, const char* weatherMain);
void renderBootScreen(const char* statusMsg);
void renderWifiSetupScreen(const char* apName);
void renderDashboard(bool fullRefresh = false);
void renderMainScreen(int16_t w, int16_t h, struct tm* timeinfo);
void renderSensorsScreen(int16_t w, int16_t h, struct tm* timeinfo);
void renderWeatherFullScreen(int16_t w, int16_t h, struct tm* timeinfo);
void renderForecastScreen(int16_t w, int16_t h, struct tm* timeinfo);
void renderFlipClockScreen(int16_t w, int16_t h, struct tm* timeinfo);
void renderDiagScreen(int16_t w, int16_t h, struct tm* timeinfo);

// -----------------------------------------------------------------------------
// SETUP
// -----------------------------------------------------------------------------
void setup() {
    Serial.begin(115200);
    delay(1500); // Allow USB CDC to enumerate

    Serial.println("\n=======================================================");
    Serial.println("  ESP32-C3 SuperMini E-Paper 2.9\" Weather Station      ");
    Serial.println("=======================================================");

    // 1. Setup Status LED & Physical Pins
    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, LOW); // Turn on LED initially
    pinMode(BTN_BOOT_PIN, INPUT_PULLUP);
    if (BTN_NEXT_PIN >= 0) pinMode(BTN_NEXT_PIN, INPUT_PULLUP);
    if (BTN_PREV_PIN >= 0) pinMode(BTN_PREV_PIN, INPUT_PULLUP);
    pinMode(BATTERY_ADC_PIN, ANALOG);
    analogReadResolution(12);
    analogSetPinAttenuation(BATTERY_ADC_PIN, ADC_11db);

    // 2. Load Configuration from Flash NVS
    loadConfig();

    // 3. Setup SPI & E-Paper Display
    Serial.println("[SETUP] Initializing SPI bus and E-Paper display...");
    SPI.begin(EPD_SCK_PIN, -1, EPD_MOSI_PIN, EPD_CS_PIN);
    display.init(115200, true, 50, false);
    display.setRotation(1); // Landscape mode (296 x 128)

    // 4. Setup I2C & Sensors
    initSensors();

    // 5. Read Battery Voltage
    readBattery();

    // 6. Check if physical BOOT button (GPIO 9) is held down OR Wi-Fi is unconfigured
    bool forceAP = (digitalRead(BTN_BOOT_PIN) == LOW) || (wifi_ssid.length() == 0);
    if (forceAP) {
        Serial.println("[SETUP] Wi-Fi not configured or BOOT held! Entering Wi-Fi Setup Portal...");
        startCaptivePortal();
    }

    // 7. Show Boot Splash Screen (Immediate visual feedback for battery operation)
    Serial.println("[SETUP] Displaying Boot Screen...");
    renderBootScreen("Connecting to Wi-Fi...");
    unsigned long bootStart = millis();

    // 8. Connect to Wi-Fi, Synchronize NTP Time & Fetch Outdoor Weather + 5-Day Forecast
    bool connected = connectWifi(12000);
    if (connected) {
        syncNtpTime();
        fetchOutdoorWeather();
        fetchWeatherForecast();
        disconnectWifi(); // Radio powered OFF immediately to conserve battery
        lastWeatherFetch = millis();
    } else {
        Serial.println("[SETUP] Wi-Fi connection failed -> Launching Captive Portal...");
        startCaptivePortal(); // Let user configure Wi-Fi from smartphone!
    }

    // 9. Read local sensors
    readIndoorSensors();

    // Ensure boot splash screen stays visible for at least 5 seconds
    Serial.println("[SETUP] Holding boot splash screen...");
    while (millis() - bootStart < 5000) {
        delay(20);
    }

    // 10. First Display Refresh (Full refresh to clear boot screen and set main canvas)
    renderDashboard(true);

    Serial.println("[SETUP] System ready! Entering power-saving main loop.");
}

// -----------------------------------------------------------------------------
// MAIN LOOP (Power-Saving: 15-min Weather Full Refresh + 1-min Clock Light Sleep)
// -----------------------------------------------------------------------------
void loop() {
    // Check physical buttons immediately if pressed
    if (handleButtons()) {
        return;
    }

    // Hold-Awake Mode for USB Flashing without opening enclosure (Long-press NEXT >= 1.2s)
    if (usbFlashMode) {
        if ((long)(millis() - usbFlashUntil) >= 0) {
            Serial.println("[USB] Flash awake window expired -> Resuming Light Sleep.");
            usbFlashMode = false;
            readBattery();
            readIndoorSensors();
            renderDashboard(true);
        } else {
            delay(50);
            return;
        }
    }

    struct tm timeinfo;
    bool hasTime = getLocalTime(&timeinfo);

    // 1. Check if it is time for a Weather Update & Full Refresh (every 15 minutes)
    // Full refresh completely cleans any e-paper ghosting and resets particles for display health!
    bool needWeatherUpdate = false;
    if (lastWeatherFetch == 0 || (millis() - lastWeatherFetch >= WEATHER_UPDATE_INTERVAL_MS)) {
        needWeatherUpdate = true;
    } else if (hasTime && (timeinfo.tm_min % 15 == 0) && (timeinfo.tm_min != lastRenderedMinute)) {
        needWeatherUpdate = true;
    }

    if (needWeatherUpdate) {
        Serial.println("\n[TIMER] 15-minute interval reached -> Fetching Weather & Full Refresh...");
        if (connectWifi(10000)) {
            syncNtpTime();
            fetchOutdoorWeather();
            fetchWeatherForecast();
        }
        disconnectWifi(); // Radio powered OFF immediately to save battery
        lastWeatherFetch = millis();

        // Keep user-selected screen active across refresh cycles (no NVS persistence across reboots)
        readBattery();
        readIndoorSensors();
        renderDashboard(true); // FULL REFRESH: Clears 100% of e-paper ghosting!
    }
    // 2. Otherwise, check for regular 1-minute clock tick -> FAST PARTIAL REFRESH
    else if (hasTime && timeinfo.tm_min != lastRenderedMinute) {
        Serial.printf("\n[CLOCK] Minute changed to %02d:%02d -> Fast Partial Refresh (No screen flash)...\n",
                      timeinfo.tm_hour, timeinfo.tm_min);
        readBattery();       // Update battery voltage & charge level
        readIndoorSensors(); // Update indoor temperature, humidity, pressure
        renderDashboard(false); // FAST PARTIAL REFRESH: ~0.78s without screen flash!
    }

    // Check buttons again in case user pressed during refresh
    if (handleButtons()) {
        return;
    }

    // 3. Quick 30ms Status LED pulse on wake (indicates system is alive)
    digitalWrite(LED_PIN, LOW);
    delay(30);
    digitalWrite(LED_PIN, HIGH);

    // 4. Wait until buttons are released before enabling LOW-level wakeup
    while ((BTN_NEXT_PIN >= 0 && digitalRead(BTN_NEXT_PIN) == LOW) ||
           (BTN_PREV_PIN >= 0 && digitalRead(BTN_PREV_PIN) == LOW)) {
        delay(10);
    }

    // 5. Enable GPIO Wakeup for Physical Navigation Buttons (GPIO 20 & GPIO 21)
    if (BTN_NEXT_PIN >= 0) {
        gpio_wakeup_enable((gpio_num_t)BTN_NEXT_PIN, GPIO_INTR_LOW_LEVEL);
    }
    if (BTN_PREV_PIN >= 0) {
        gpio_wakeup_enable((gpio_num_t)BTN_PREV_PIN, GPIO_INTR_LOW_LEVEL);
    }
    esp_sleep_enable_gpio_wakeup();

    // 6. Calculate Sleep Time until the start of next minute (:00 seconds)
    if (getLocalTime(&timeinfo)) {
        int secondsUntilNextMinute = 60 - timeinfo.tm_sec;
        if (secondsUntilNextMinute <= 0 || secondsUntilNextMinute > 60) {
            secondsUntilNextMinute = 60;
        }

        Serial.printf("[SLEEP] Entering Light Sleep for %d seconds (Timer or Button wake)...\n", secondsUntilNextMinute);
        Serial.flush(); // Ensure serial output is transmitted before sleeping

        // Enable timer wakeup and enter Light Sleep (CPU halts, power drops to ~1.8mA)
        esp_sleep_enable_timer_wakeup((uint64_t)secondsUntilNextMinute * 1000000ULL);
        esp_light_sleep_start();

        esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
        Serial.printf("[SLEEP] Woke up! Cause: %s\n",
                      cause == ESP_SLEEP_WAKEUP_GPIO ? "BUTTON" : "TIMER");

        if (cause == ESP_SLEEP_WAKEUP_GPIO) {
            handleButtons();
        }
    } else {
        delay(1000); // Fallback delay if time not yet synchronized
    }
}

// -----------------------------------------------------------------------------
// SENSORS INITIALIZATION & READING
// -----------------------------------------------------------------------------
void initSensors() {
    Serial.println("[I2C] Initializing Wire bus (SDA=4, SCL=5)...");
    Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
    Wire.setTimeOut(50); // 50ms bus timeout prevents freezes

    // Check AHT20
    if (aht.begin(&Wire)) {
        aht_available = true;
        Serial.println("[I2C] AHT20 Humidity/Temp sensor found at 0x38!");
    } else {
        aht_available = false;
        Serial.println("[I2C] Warning: AHT20 sensor not detected.");
    }

    // Check BMP280
    if (bmp.begin(0x76) || bmp.begin(0x77)) {
        bmp_available = true;
        bmp.setSampling(Adafruit_BMP280::MODE_FORCED,
                        Adafruit_BMP280::SAMPLING_X2,
                        Adafruit_BMP280::SAMPLING_X16,
                        Adafruit_BMP280::FILTER_X16,
                        Adafruit_BMP280::STANDBY_MS_500);
        Serial.println("[I2C] BMP280 Barometer sensor found!");
    } else {
        bmp_available = false;
        Serial.println("[I2C] Warning: BMP280 sensor not detected.");
    }
}

void readIndoorSensors() {
    if (aht_available) {
        sensors_event_t h, t;
        aht.getEvent(&h, &t);
        indoor.temperature = t.temperature;
        indoor.humidity    = h.relative_humidity;
        indoor.valid       = true;
    }

    if (bmp_available) {
        bmp.takeForcedMeasurement();
        indoor.pressure = bmp.readPressure() / 100.0F; // Convert Pa to hPa
        if (!aht_available) {
            indoor.temperature = bmp.readTemperature();
            indoor.valid = true;
        }
    }

    Serial.printf("[INDOOR] Temp: %.1f C | Hum: %.0f %% | Pressure: %.0f hPa\n",
                  indoor.temperature, indoor.humidity, indoor.pressure);
}

// -----------------------------------------------------------------------------
// CONFIGURATION STORAGE (PREFERENCES NVS)
// -----------------------------------------------------------------------------
Preferences prefs;

void loadConfig() {
    prefs.begin("dashboard", true);
    wifi_ssid     = prefs.getString("ssid", wifi_ssid);
    wifi_password = prefs.getString("pass", wifi_password);
    owm_api_key   = prefs.getString("apiKey", owm_api_key);
    owm_city      = prefs.getString("city", owm_city);
    prefs.end();
    Serial.printf("[CONFIG] Loaded from NVS: SSID='%s' | City='%s'\n",
                  wifi_ssid.c_str(), owm_city.c_str());
}

void saveConfig(const String& s, const String& p, const String& k, const String& c) {
    prefs.begin("dashboard", false);
    prefs.putString("ssid", s);
    prefs.putString("pass", p);
    prefs.putString("apiKey", k);
    prefs.putString("city", c);
    prefs.end();
    wifi_ssid     = s;
    wifi_password = p;
    owm_api_key   = k;
    owm_city      = c;
    Serial.println("[CONFIG] New settings successfully saved to Flash NVS.");
}

// -----------------------------------------------------------------------------
// BATTERY VOLTAGE & PERCENTAGE SENSING (GPIO 3 / ADC1_CH3)
// -----------------------------------------------------------------------------
static int calcLiPoPercent(float v) {
    if (v >= 4.18f) return 100;
    if (v <= 3.30f) return 0;
    const float volts[] = {3.30f, 3.45f, 3.58f, 3.67f, 3.73f, 3.79f, 3.87f, 3.98f, 4.10f, 4.18f};
    const int   pcts[]  = {    0,     3,     8,    18,    30,    45,    62,    78,    90,   100};
    for (int i = 0; i < 9; i++) {
        if (v <= volts[i + 1]) {
            float t = (v - volts[i]) / (volts[i + 1] - volts[i]);
            return pcts[i] + (int)roundf(t * (pcts[i + 1] - pcts[i]));
        }
    }
    return 100;
}

void readBattery() {
    // Discard first 2 dummy samples to settle ADC sampling cap with 100k+100k divider
    analogReadMilliVolts(BATTERY_ADC_PIN);
    delay(2);
    analogReadMilliVolts(BATTERY_ADC_PIN);
    delay(2);

    uint32_t sumMv = 0;
    for (int i = 0; i < 16; i++) {
        sumMv += analogReadMilliVolts(BATTERY_ADC_PIN);
        delay(2);
    }
    battery.rawMv  = sumMv / 16;
    battery.rawAdc = (uint16_t)analogRead(BATTERY_ADC_PIN);
    float v = (battery.rawMv * VOLTAGE_DIVIDER_RATIO) / 1000.0f;

    if (v > 2.5f) {
        battery.voltage = v;
        battery.percent = calcLiPoPercent(v);
        battery.present = true;
    } else {
        battery.voltage = v;
        battery.percent = 0;
        battery.present = false;
    }
    Serial.printf("[BATTERY] GPIO%d ADC: %u mV (raw %u) | Calc: %.2f V | Charge: %d%% | State: %s\n",
                  BATTERY_ADC_PIN, battery.rawMv, battery.rawAdc, battery.voltage, battery.percent,
                  battery.present ? "LiPo 1S" : "No Battery / Low Signal");
}

// -----------------------------------------------------------------------------
// CAPTIVE PORTAL (SMARTPHONE WI-FI & WEATHER PROVISIONING)
// -----------------------------------------------------------------------------
WebServer server(80);
DNSServer dnsServer;

void renderWifiSetupScreen(const char* apName) {
    int16_t w = display.width();
    int16_t h = display.height();

    display.setFullWindow();
    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);

        // Double border frame
        display.drawRoundRect(4, 4, w - 8, h - 8, 5, GxEPD_BLACK);
        display.drawRoundRect(6, 6, w - 12, h - 12, 4, GxEPD_BLACK);

        // Header
        display.fillRoundRect(20, 12, w - 40, 22, 4, GxEPD_BLACK);
        display.setTextColor(GxEPD_WHITE);
        display.setTextSize(2);
        display.setCursor((w - (17 * 12)) / 2, 16);
        display.print("WI-FI SETUP MODE");

        // Instructions
        display.setTextColor(GxEPD_BLACK);
        display.setTextSize(1);

        display.setCursor(18, 44);
        display.printf("1. Connect phone to SSID: %s", apName);

        display.setCursor(18, 62);
        display.print("2. Open browser: http://192.168.4.1");

        display.setCursor(18, 80);
        display.print("3. Pick your 2.4 GHz Wi-Fi & click Save.");

        display.setCursor(18, 98);
        display.print("Device will reboot automatically.");

    } while (display.nextPage());

    display.powerOff();
}

void startCaptivePortal() {
    const char* apSSID = "ESP32_Weather";
    Serial.println("\n=======================================================");
    Serial.println("  STARTING WI-FI CAPTIVE PORTAL AP MODE                ");
    Serial.println("=======================================================");

    renderWifiSetupScreen(apSSID);

    // 1. Scan available local 2.4GHz networks FIRST in STA mode (stable & prevents AP beacon freeze)
    Serial.println("[AP] Scanning visible 2.4GHz networks for portal...");
    WiFi.persistent(false);
    WiFi.disconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    delay(100);

    int n = WiFi.scanNetworks(false, false);
    String networkOptions = "";
    if (n > 0) {
        for (int i = 0; i < n; ++i) {
            String name = WiFi.SSID(i);
            if (name.length() > 0) {
                networkOptions += "<option value='" + name + "'>" + name + " (" + String(WiFi.RSSI(i)) + " dBm)</option>";
            }
        }
    } else {
        networkOptions = "<option value=''>No networks found - enter SSID below</option>";
    }
    WiFi.scanDelete();

    // 2. Configure & Start SoftAP Broadcast cleanly (Channel 1, broadcast visible, 8.5dBm)
    Serial.println("[AP] Starting SoftAP broadcast...");
    WiFi.mode(WIFI_AP);
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    delay(100);

    IPAddress apIP(192, 168, 4, 1);
    IPAddress gateway(192, 168, 4, 1);
    IPAddress subnet(255, 255, 255, 0);
    WiFi.softAPConfig(apIP, gateway, subnet);
    WiFi.softAP(apSSID, "", 1, 0, 4); // Open AP, Channel 1, Hidden=0 (broadcast beacon), Max 4 clients
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    delay(200);

    Serial.printf("[AP] AP Broadcast active! SSID: '%s' | IP: %s\n", apSSID, WiFi.softAPIP().toString().c_str());

    // 3. Start Captive DNS server (redirect all domains to 192.168.4.1)
    dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
    dnsServer.start(53, "*", apIP);

    server.on("/", [networkOptions]() {
        String html = "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>";
        html += "<title>Wartronick Dashboard Setup</title>";
        html += "<style>";
        html += "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;background:#f0f2f5;color:#333;margin:0;padding:20px;}";
        html += ".card{max-width:420px;margin:auto;background:#fff;padding:25px;border-radius:12px;box-shadow:0 4px 20px rgba(0,0,0,0.08);}";
        html += "h2{margin-top:0;color:#111;text-align:center;}";
        html += "label{font-weight:600;font-size:13px;display:block;margin-top:14px;color:#555;}";
        html += "input,select{width:100%;box-sizing:border-box;padding:12px;margin-top:5px;border:1px solid #ccc;border-radius:6px;font-size:15px;}";
        html += "input[type='submit']{background:#111;color:#fff;border:none;margin-top:22px;cursor:pointer;font-weight:bold;font-size:16px;}";
        html += "input[type='submit']:hover{background:#333;}";
        html += "</style></head><body>";
        html += "<div class='card'><h2>Wartronick Dashboard</h2>";
        html += "<p style='text-align:center;font-size:14px;color:#777;margin-top:-5px;'>Device Setup & Configuration</p>";
        html += "<form method='POST' action='/save'>";
        html += "<label>Select Wi-Fi Network (2.4 GHz):</label>";
        html += "<select name='ssid'>" + networkOptions + "</select>";
        html += "<label>Or type hidden/custom SSID:</label><input name='custom_ssid' placeholder='Network name'>";
        html += "<label>Wi-Fi Password:</label><input type='password' name='pass' placeholder='Password'>";
        html += "<label>OpenWeather City,Country:</label><input name='city' value='" + owm_city + "' required>";
        html += "<label>OpenWeather API Key:</label><input name='apiKey' value='" + owm_api_key + "' required>";
        html += "<input type='submit' value='Save & Connect'>";
        html += "</form></div></body></html>";
        server.send(200, "text/html", html);
    });

    server.on("/save", []() {
        String s = server.arg("custom_ssid");
        if (s.length() == 0) s = server.arg("ssid");
        String p = server.arg("pass");
        String c = server.arg("city");
        String k = server.arg("apiKey");

        saveConfig(s, p, k, c);

        String html = "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>";
        html += "<style>body{font-family:sans-serif;text-align:center;padding:40px;background:#f0f2f5;}</style></head><body>";
        html += "<h2>Settings Saved!</h2><p>Dashboard is restarting to connect to <b>" + s + "</b>...</p>";
        html += "</body></html>";
        server.send(200, "text/html", html);
        delay(2000);
        ESP.restart();
    });

    // Captive Portal Detection Probes (Instant popup for Android, Apple iOS/macOS, Windows)
    auto redirectToPortal = []() {
        server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
        server.send(302, "text/plain", "");
    };

    server.on("/generate_204", redirectToPortal);        // Android Network Probe
    server.on("/gen_204", redirectToPortal);             // Android Alternate Probe
    server.on("/hotspot-detect.html", redirectToPortal); // Apple iOS / macOS Captive Assistant
    server.on("/canonical.html", redirectToPortal);      // Firefox Probe
    server.on("/connecttest.txt", redirectToPortal);     // Windows Connectivity Test
    server.on("/ncsi.txt", redirectToPortal);            // Windows NCSI Test

    // Fallback redirect for all other requested domains/URLs
    server.onNotFound([]() {
        server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
        server.send(302, "text/plain", "");
    });

    server.begin();

    // Fast-polling loop for instantaneous DNS & HTTP captive response
    unsigned long apStart = millis();
    unsigned long lastLed = 0;
    while (millis() - apStart < 300000) {
        dnsServer.processNextRequest();
        server.handleClient();

        if (millis() - lastLed >= 200) {
            lastLed = millis();
            digitalWrite(LED_PIN, !digitalRead(LED_PIN)); // Flash LED while AP mode is running
        }
        delay(2); // Short 2ms delay guarantees <5ms DNS and HTTP response times
    }

    Serial.println("[AP] Setup portal timeout. Restarting...");
    ESP.restart();
}

// -----------------------------------------------------------------------------
// WI-FI ON-DEMAND POWER MANAGEMENT
// -----------------------------------------------------------------------------
bool connectWifi(uint32_t timeoutMs) {
    if (wifi_ssid.length() == 0) {
        Serial.println("[WIFI] No SSID configured. Wi-Fi connection skipped.");
        return false;
    }
    Serial.printf("[WIFI] Powering up radio and connecting to SSID: '%s'...\n", wifi_ssid.c_str());
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    WiFi.setAutoReconnect(true);
    WiFi.begin(wifi_ssid.c_str(), wifi_password.c_str());

    unsigned long start = millis();
    int retries = 0;
    while (WiFi.status() != WL_CONNECTED && (millis() - start < timeoutMs)) {
        delay(250);
        Serial.print(".");
        digitalWrite(LED_PIN, !digitalRead(LED_PIN)); // Fast blink during connection
        retries++;
        if (retries == 12 && WiFi.status() != WL_CONNECTED) {
            WiFi.disconnect();
            delay(100);
            WiFi.begin(wifi_ssid.c_str(), wifi_password.c_str());
        }
    }
    Serial.println();
    digitalWrite(LED_PIN, HIGH); // Turn LED off

    if (WiFi.status() == WL_CONNECTED) {
        wifi_connected = true;
        last_ip = WiFi.localIP().toString();
        Serial.printf("[WIFI] Connected! IP Address: %s (Signal: %d dBm)\n",
                      last_ip.c_str(), WiFi.RSSI());
        return true;
    } else {
        wifi_connected = false;
        Serial.println("[WIFI] Connection timeout.");
        return false;
    }
}

void disconnectWifi() {
    Serial.println("[WIFI] Shutting down Wi-Fi radio to conserve battery.");
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    digitalWrite(LED_PIN, HIGH); // Ensure LED is off
}

// -----------------------------------------------------------------------------
// PHYSICAL BUTTONS NAVIGATION & MANUAL SYNC
// -----------------------------------------------------------------------------
int checkButtonPress(int pin) {
    if (pin < 0 || digitalRead(pin) != LOW) return 0;
    delay(30); // Hardware debounce
    if (digitalRead(pin) != LOW) return 0;

    unsigned long pressStart = millis();
    while (digitalRead(pin) == LOW) {
        if (millis() - pressStart >= 1200) {
            // Quick LED flash confirms long-press detected
            digitalWrite(LED_PIN, LOW);
            delay(150);
            digitalWrite(LED_PIN, HIGH);
            while (digitalRead(pin) == LOW) {
                delay(10);
            }
            return 2; // Long press (>= 1.2s)
        }
        delay(10);
    }
    return 1; // Short tap
}

bool handleButtons() {
    int nextEvt = checkButtonPress(BTN_NEXT_PIN);
    int prevEvt = checkButtonPress(BTN_PREV_PIN);

    if (nextEvt == 0 && prevEvt == 0) {
        return false;
    }

    // Any short tap exits USB Flash Awake Mode back to normal screen
    if (usbFlashMode && (nextEvt == 1 || prevEvt == 1)) {
        usbFlashMode = false;
        Serial.println("[USB] Exited Flash Awake Mode -> Returning to dashboard.");
        readBattery();
        readIndoorSensors();
        renderDashboard(true);
        return true;
    }

    // Long-press NEXT keeps ESP32-C3 awake (disables Light Sleep for 120s) for easy USB flashing
    if (nextEvt == 2) {
        usbFlashMode = true;
        usbFlashUntil = millis() + 120000UL;
        Serial.println("[NAV] Long-Press NEXT -> USB Flash Awake Mode active for 120s (Light Sleep paused).");
        renderBootScreen("USB FLASH AWAKE (120s)");
        return true;
    }

    // Long-press PREV on any screen forces an immediate Wi-Fi + NTP + Weather + Forecast sync
    if (prevEvt == 2) {
        Serial.println("[NAV] Long-Press PREV -> Manual Weather & Forecast Sync...");
        renderBootScreen("Syncing weather & 5D forecast...");
        if (connectWifi(10000)) {
            syncNtpTime();
            fetchOutdoorWeather();
            fetchWeatherForecast();
        }
        disconnectWifi();
        lastWeatherFetch = millis();
        readBattery();
        readIndoorSensors();
        renderDashboard(true);
        return true;
    }

    // Short-Tap Navigation: Cycle across the 6 pages (kept active across 15m refreshes)
    if (nextEvt > 0) {
        currentScreen = (ScreenMode)((currentScreen + 1) % SCREEN_COUNT);
    } else if (prevEvt > 0) {
        currentScreen = (ScreenMode)((currentScreen - 1 + SCREEN_COUNT) % SCREEN_COUNT);
    }

    Serial.printf("[NAV] Switched to Screen %d/%d\n", (int)currentScreen + 1, SCREEN_COUNT);
    readBattery();
    readIndoorSensors();
    renderDashboard(false); // Fast partial refresh (~0.78s, no flash)
    return true;
}

// -----------------------------------------------------------------------------
// NTP TIME SYNCHRONIZATION
// -----------------------------------------------------------------------------
void syncNtpTime() {
    Serial.println("[NTP] Configuring time servers...");
    configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, NTP_SERVER_1, NTP_SERVER_2);

    struct tm timeinfo;
    if (getLocalTime(&timeinfo, 5000)) {
        Serial.printf("[NTP] Time synchronized successfully: %02d:%02d:%02d\n",
                      timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
    } else {
        Serial.println("[NTP] Failed to obtain time from NTP server.");
    }
}

// -----------------------------------------------------------------------------
// OPENWEATHERMAP API FETCHER (/weather + /forecast 5-Day)
// -----------------------------------------------------------------------------
String urlEncodeSpace(const String& s) {
    String out = s;
    out.replace(" ", "%20");
    return out;
}

bool fetchOutdoorWeather() {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[OWM] Cannot fetch weather: Wi-Fi not connected.");
        return false;
    }

    HTTPClient http;
    // Build HTTP API URL (Plain HTTP on port 80 is fast and avoids SSL RAM overhead)
    String url = "http://api.openweathermap.org/data/2.5/weather?q=";
    url += urlEncodeSpace(owm_city);
    url += "&appid=";
    url += owm_api_key;
    url += "&units=";
    url += OWM_UNITS;

    Serial.println("[OWM] Requesting current weather (API key omitted from logs).");
    http.begin(url);
    http.setTimeout(8000);

    int httpCode = http.GET();
    if (httpCode == HTTP_CODE_OK) {
        String payload = http.getString();
        http.end();

        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, payload);
        if (err) {
            Serial.printf("[OWM] JSON parsing failed: %s\n", err.c_str());
            return false;
        }

        outdoor.temp            = doc["main"]["temp"] | 0.0f;
        outdoor.feels_like      = doc["main"]["feels_like"] | 0.0f;
        outdoor.temp_min        = doc["main"]["temp_min"] | 0.0f;
        outdoor.temp_max        = doc["main"]["temp_max"] | 0.0f;
        outdoor.humidity        = doc["main"]["humidity"] | 0;
        outdoor.pressure        = doc["main"]["pressure"] | 0.0f;
        outdoor.wind_speed      = (float)(doc["wind"]["speed"] | 0.0f) * 3.6f; // m/s to km/h
        outdoor.wind_deg        = doc["wind"]["deg"] | 0;
        outdoor.wind_gust       = (float)(doc["wind"]["gust"] | 0.0f) * 3.6f;
        outdoor.clouds          = doc["clouds"]["all"] | 0;
        outdoor.visibility      = doc["visibility"] | 0L;
        outdoor.sunrise         = (time_t)(doc["sys"]["sunrise"] | 0L);
        outdoor.sunset          = (time_t)(doc["sys"]["sunset"] | 0L);
        outdoor.timezone_offset = doc["timezone"] | GMT_OFFSET_SEC;

        const char* mainCond = doc["weather"][0]["main"] | "Clear";
        const char* descCond = doc["weather"][0]["description"] | "";
        const char* cityName = doc["name"] | "Curitiba";

        strncpy(outdoor.main, mainCond, sizeof(outdoor.main) - 1);
        outdoor.main[sizeof(outdoor.main) - 1] = '\0';
        strncpy(outdoor.desc, descCond, sizeof(outdoor.desc) - 1);
        outdoor.desc[sizeof(outdoor.desc) - 1] = '\0';
        strncpy(outdoor.city, cityName, sizeof(outdoor.city) - 1);
        outdoor.city[sizeof(outdoor.city) - 1] = '\0';
        outdoor.valid = true;

        Serial.printf("[OWM] Success: %s | Temp: %.1f C | Feels: %.1f C | Hum: %d%% | Baro: %.0f hPa | Cond: %s (%s)\n",
                      outdoor.city, outdoor.temp, outdoor.feels_like, outdoor.humidity, outdoor.pressure, outdoor.main, outdoor.desc);
        return true;
    } else {
        Serial.printf("[OWM] HTTP GET request failed, error code: %d\n", httpCode);
        http.end();
        return false;
    }
}

static int weatherSeverityRank(const char* mainStr) {
    String c = String(mainStr);
    c.toLowerCase();
    if (c.indexOf("thunder") >= 0) return 4;
    if (c.indexOf("rain") >= 0 || c.indexOf("drizzle") >= 0) return 3;
    if (c.indexOf("snow") >= 0) return 3;
    if (c.indexOf("clouds") >= 0) return 2;
    return 1; // Clear
}

bool fetchWeatherForecast() {
    if (WiFi.status() != WL_CONNECTED) {
        return false;
    }

    HTTPClient http;
    String url = "http://api.openweathermap.org/data/2.5/forecast?q=";
    url += urlEncodeSpace(owm_city);
    url += "&appid=";
    url += owm_api_key;
    url += "&units=";
    url += OWM_UNITS;

    Serial.println("[OWM-5D] Requesting forecast (API key omitted from logs).");
    http.useHTTP10(true); // Ensures raw JSON stream without chunked transfer headers
    http.begin(url);
    http.setTimeout(10000);

    int httpCode = http.GET();
    if (httpCode != HTTP_CODE_OK) {
        Serial.printf("[OWM-5D] HTTP GET failed, code: %d\n", httpCode);
        http.end();
        return false;
    }

    // Stream-filter only the fields needed across the 40 x 3h forecast entries
    JsonDocument filter;
    filter["city"]["timezone"] = true;
    filter["list"][0]["dt"] = true;
    filter["list"][0]["main"]["temp_min"] = true;
    filter["list"][0]["main"]["temp_max"] = true;
    filter["list"][0]["weather"][0]["main"] = true;
    filter["list"][0]["pop"] = true;

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
    http.end();

    if (err) {
        Serial.printf("[OWM-5D] JSON parsing failed: %s\n", err.c_str());
        return false;
    }

    long tzOffset = doc["city"]["timezone"] | outdoor.timezone_offset;
    JsonArray list = doc["list"].as<JsonArray>();
    if (list.isNull() || list.size() == 0) {
        return false;
    }

    // Aggregate 3h blocks into up to 6 distinct local calendar days, then pick 5 best days
    struct DayAccum {
        int   dayKey;
        char  dayName[4];
        int   dayNum;
        float tMin;
        float tMax;
        int   maxPop;
        int   slotCount;
        int   bestHourDist;
        char  middayCond[16];
        char  worstCond[16];
        int   worstRank;
    } acc[6];
    int numDays = 0;

    const char* days[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};

    for (JsonObject item : list) {
        time_t dt = (time_t)(item["dt"] | 0L);
        if (dt == 0) continue;

        time_t localTs = dt + tzOffset;
        struct tm t;
        gmtime_r(&localTs, &t);

        int key = (t.tm_year * 400) + t.tm_yday;
        int idx = -1;
        for (int i = 0; i < numDays; i++) {
            if (acc[i].dayKey == key) {
                idx = i;
                break;
            }
        }
        if (idx < 0) {
            if (numDays >= 6) continue;
            idx = numDays++;
            acc[idx].dayKey = key;
            strncpy(acc[idx].dayName, days[t.tm_wday], 3);
            acc[idx].dayName[3] = '\0';
            acc[idx].dayNum = t.tm_mday;
            acc[idx].tMin = 999.0f;
            acc[idx].tMax = -999.0f;
            acc[idx].maxPop = 0;
            acc[idx].slotCount = 0;
            acc[idx].bestHourDist = 99;
            strncpy(acc[idx].middayCond, "Clouds", sizeof(acc[idx].middayCond) - 1);
            acc[idx].middayCond[sizeof(acc[idx].middayCond) - 1] = '\0';
            strncpy(acc[idx].worstCond, "Clear", sizeof(acc[idx].worstCond) - 1);
            acc[idx].worstCond[sizeof(acc[idx].worstCond) - 1] = '\0';
            acc[idx].worstRank = 0;
        }

        float tmin = item["main"]["temp_min"] | 0.0f;
        float tmax = item["main"]["temp_max"] | 0.0f;
        int   pop  = (int)roundf((float)(item["pop"] | 0.0f) * 100.0f);
        const char* cond = item["weather"][0]["main"] | "Clouds";

        if (tmin < acc[idx].tMin) acc[idx].tMin = tmin;
        if (tmax > acc[idx].tMax) acc[idx].tMax = tmax;
        if (pop > acc[idx].maxPop) acc[idx].maxPop = pop;
        acc[idx].slotCount++;

        int hourDist = abs(t.tm_hour - 13);
        if (hourDist < acc[idx].bestHourDist) {
            acc[idx].bestHourDist = hourDist;
            strncpy(acc[idx].middayCond, cond, sizeof(acc[idx].middayCond) - 1);
            acc[idx].middayCond[sizeof(acc[idx].middayCond) - 1] = '\0';
        }

        int rank = weatherSeverityRank(cond);
        if (rank > acc[idx].worstRank) {
            acc[idx].worstRank = rank;
            strncpy(acc[idx].worstCond, cond, sizeof(acc[idx].worstCond) - 1);
            acc[idx].worstCond[sizeof(acc[idx].worstCond) - 1] = '\0';
        }
    }

    // If late at night today has <3 slots and there are 5 subsequent days, start from tomorrow
    int startIdx = (numDays >= 6 && acc[0].slotCount < 3) ? 1 : 0;
    forecast_count = 0;
    for (int i = startIdx; i < numDays && forecast_count < 5; i++) {
        ForecastDay& fd = forecast[forecast_count++];
        strncpy(fd.dayName, acc[i].dayName, 4);
        fd.dayNum  = acc[i].dayNum;
        fd.tempMin = acc[i].tMin;
        fd.tempMax = acc[i].tMax;
        fd.pop     = acc[i].maxPop;
        // Show storm/rain icon if meaningful rain probability or midday condition is rainy
        const char* chosen = (acc[i].worstRank >= 3 && acc[i].maxPop >= 35) ? acc[i].worstCond : acc[i].middayCond;
        strncpy(fd.main, chosen, sizeof(fd.main) - 1);
        fd.main[sizeof(fd.main) - 1] = '\0';
    }

    forecast_valid = (forecast_count > 0);
    Serial.printf("[OWM-5D] Parsed %d forecast days.\n", forecast_count);
    return forecast_valid;
}

// -----------------------------------------------------------------------------
// INDOOR, WEATHER & DASHBOARD VECTOR ICONS
// -----------------------------------------------------------------------------
void drawIndoorIcon(int16_t x, int16_t y) {
    // Cute home / indoor desk vector icon (proportional to weather icons)
    display.fillRect(x + 3, y - 7, 2, 4, GxEPD_BLACK);
    display.fillTriangle(x, y - 8, x - 8, y - 1, x + 8, y - 1, GxEPD_BLACK);
    display.drawRect(x - 6, y - 1, 13, 8, GxEPD_BLACK);
    display.fillRect(x - 2, y + 2, 4, 5, GxEPD_BLACK);
}

void drawWeatherIcon(int16_t x, int16_t y, const char* weatherMain) {
    String cond = String(weatherMain);
    cond.toLowerCase();

    if (cond.indexOf("clear") >= 0) {
        display.drawCircle(x, y, 7, GxEPD_BLACK);
        display.fillCircle(x, y, 5, GxEPD_BLACK);
        display.drawFastVLine(x, y - 11, 3, GxEPD_BLACK);
        display.drawFastVLine(x, y + 9, 3, GxEPD_BLACK);
        display.drawFastHLine(x - 11, y, 3, GxEPD_BLACK);
        display.drawFastHLine(x + 9, y, 3, GxEPD_BLACK);
        display.drawLine(x - 7, y - 7, x - 5, y - 5, GxEPD_BLACK);
        display.drawLine(x + 5, y + 5, x + 7, y + 7, GxEPD_BLACK);
        display.drawLine(x + 7, y - 7, x + 5, y - 5, GxEPD_BLACK);
        display.drawLine(x - 5, y + 5, x - 7, y + 7, GxEPD_BLACK);
    } else if (cond.indexOf("rain") >= 0 || cond.indexOf("drizzle") >= 0) {
        display.fillCircle(x - 4, y - 2, 5, GxEPD_BLACK);
        display.fillCircle(x + 4, y - 3, 6, GxEPD_BLACK);
        display.fillRect(x - 8, y - 2, 16, 5, GxEPD_BLACK);
        display.drawLine(x - 5, y + 5, x - 7, y + 9, GxEPD_BLACK);
        display.drawLine(x,     y + 5, x - 2, y + 9, GxEPD_BLACK);
        display.drawLine(x + 5, y + 5, x + 3, y + 9, GxEPD_BLACK);
    } else if (cond.indexOf("thunder") >= 0) {
        display.fillCircle(x - 3, y - 3, 5, GxEPD_BLACK);
        display.fillCircle(x + 4, y - 4, 6, GxEPD_BLACK);
        display.fillRect(x - 7, y - 3, 14, 5, GxEPD_BLACK);
        display.drawLine(x, y + 3, x - 3, y + 7, GxEPD_BLACK);
        display.drawLine(x - 3, y + 7, x + 1, y + 7, GxEPD_BLACK);
        display.drawLine(x + 1, y + 7, x - 2, y + 12, GxEPD_BLACK);
    } else if (cond.indexOf("snow") >= 0) {
        display.fillCircle(x - 4, y - 3, 4, GxEPD_BLACK);
        display.fillCircle(x + 3, y - 4, 5, GxEPD_BLACK);
        display.fillRect(x - 7, y - 3, 14, 4, GxEPD_BLACK);
        display.drawPixel(x - 4, y + 5, GxEPD_BLACK);
        display.drawPixel(x + 4, y + 5, GxEPD_BLACK);
        display.drawPixel(x, y + 8, GxEPD_BLACK);
        display.drawPixel(x - 1, y + 4, GxEPD_BLACK);
        display.drawPixel(x + 3, y + 8, GxEPD_BLACK);
    } else {
        display.fillCircle(x - 5, y - 1, 6, GxEPD_BLACK);
        display.fillCircle(x + 3, y - 3, 8, GxEPD_BLACK);
        display.fillCircle(x + 9, y - 1, 5, GxEPD_BLACK);
        display.fillRect(x - 8, y - 1, 20, 6, GxEPD_BLACK);
    }
}

void drawThermometerIcon(int16_t cx, int16_t cy, float tempC) {
    // Stem + bulb (total ~22px high)
    display.drawRoundRect(cx - 3, cy - 11, 7, 15, 3, GxEPD_BLACK);
    display.fillCircle(cx, cy + 6, 5, GxEPD_BLACK);
    // Clear interior stem then fill mercury proportionally (0..40 C)
    display.fillRect(cx - 1, cy - 9, 3, 11, GxEPD_WHITE);
    int fillH = constrain((int)roundf((tempC / 40.0f) * 10.0f), 2, 10);
    display.fillRect(cx - 1, cy + 2 - fillH, 3, fillH + 1, GxEPD_BLACK);
    // Tick marks on the right
    display.drawFastHLine(cx + 5, cy - 8, 3, GxEPD_BLACK);
    display.drawFastHLine(cx + 5, cy - 4, 2, GxEPD_BLACK);
    display.drawFastHLine(cx + 5, cy,     3, GxEPD_BLACK);
}

void drawDropletIcon(int16_t cx, int16_t cy) {
    display.fillTriangle(cx, cy - 10, cx - 6, cy + 1, cx + 6, cy + 1, GxEPD_BLACK);
    display.fillCircle(cx, cy + 3, 6, GxEPD_BLACK);
    // Crisp white specular highlight inside droplet
    display.drawPixel(cx - 2, cy + 3, GxEPD_WHITE);
    display.drawPixel(cx - 2, cy + 4, GxEPD_WHITE);
    display.drawPixel(cx - 1, cy + 5, GxEPD_WHITE);
}

void drawMiniDropIcon(int16_t cx, int16_t cy) {
    display.fillTriangle(cx, cy - 3, cx - 2, cy + 1, cx + 2, cy + 1, GxEPD_BLACK);
    display.fillCircle(cx, cy + 1, 2, GxEPD_BLACK);
}

void drawGaugeIcon(int16_t cx, int16_t cy, float pressureHpa) {
    display.drawCircle(cx, cy, 9, GxEPD_BLACK);
    display.drawCircle(cx, cy, 8, GxEPD_BLACK);
    // Scale ticks at 9, 12, 3 o'clock
    display.drawFastHLine(cx - 7, cy, 2, GxEPD_BLACK);
    display.drawFastVLine(cx, cy - 7, 2, GxEPD_BLACK);
    display.drawFastHLine(cx + 6, cy, 2, GxEPD_BLACK);
    // Needle mapped from 900..1030 hPa across -135 deg .. +45 deg
    float norm = constrain((pressureHpa - 900.0f) / 130.0f, 0.0f, 1.0f);
    float angleRad = (-2.356f) + norm * 3.1416f;
    int16_t nx = cx + (int16_t)roundf(cosf(angleRad) * 6.0f);
    int16_t ny = cy + (int16_t)roundf(sinf(angleRad) * 6.0f);
    display.drawLine(cx, cy, nx, ny, GxEPD_BLACK);
    display.fillCircle(cx, cy, 2, GxEPD_BLACK);
}

void drawWindIcon(int16_t x, int16_t y) {
    display.drawFastHLine(x, y - 4, 11, GxEPD_BLACK);
    display.drawCircle(x + 11, y - 6, 2, GxEPD_BLACK);
    display.drawFastHLine(x - 2, y, 15, GxEPD_BLACK);
    display.drawFastHLine(x + 1, y + 4, 9, GxEPD_BLACK);
    display.drawCircle(x + 10, y + 6, 2, GxEPD_BLACK);
}

void drawMiniCloudIcon(int16_t x, int16_t y) {
    display.fillCircle(x - 2, y, 3, GxEPD_BLACK);
    display.fillCircle(x + 2, y - 1, 3, GxEPD_BLACK);
    display.fillRect(x - 4, y, 8, 3, GxEPD_BLACK);
}

void drawEyeIcon(int16_t cx, int16_t cy) {
    display.drawLine(cx - 6, cy, cx - 2, cy - 3, GxEPD_BLACK);
    display.drawLine(cx - 2, cy - 3, cx + 2, cy - 3, GxEPD_BLACK);
    display.drawLine(cx + 2, cy - 3, cx + 6, cy, GxEPD_BLACK);
    display.drawLine(cx - 6, cy, cx - 2, cy + 3, GxEPD_BLACK);
    display.drawLine(cx - 2, cy + 3, cx + 2, cy + 3, GxEPD_BLACK);
    display.drawLine(cx + 2, cy + 3, cx + 6, cy, GxEPD_BLACK);
    display.fillCircle(cx, cy, 2, GxEPD_BLACK);
}

void drawSunHorizonIcon(int16_t cx, int16_t cy, bool isRise) {
    display.drawFastHLine(cx - 6, cy + 2, 13, GxEPD_BLACK);
    display.fillCircle(cx, cy + 1, 3, GxEPD_BLACK);
    display.fillRect(cx - 4, cy + 3, 9, 4, GxEPD_WHITE);
    display.drawFastHLine(cx - 6, cy + 2, 13, GxEPD_BLACK);
    // Up/Down arrow above sun
    if (isRise) {
        display.drawFastVLine(cx, cy - 7, 4, GxEPD_BLACK);
        display.drawLine(cx - 2, cy - 5, cx, cy - 7, GxEPD_BLACK);
        display.drawLine(cx + 2, cy - 5, cx, cy - 7, GxEPD_BLACK);
    } else {
        display.drawFastVLine(cx, cy - 7, 4, GxEPD_BLACK);
        display.drawLine(cx - 2, cy - 5, cx, cy - 3, GxEPD_BLACK);
        display.drawLine(cx + 2, cy - 5, cx, cy - 3, GxEPD_BLACK);
    }
}

void drawBatteryStatus(int16_t rightEdgeX, int16_t y, uint16_t color) {
    if (!battery.present) return;
    char pctStr[8];
    snprintf(pctStr, sizeof(pctStr), "%d%%", battery.percent);
    int16_t textW = strlen(pctStr) * 6;
    int16_t textX = rightEdgeX - textW;
    int16_t batX  = textX - 24; // 20px battery icon + 4px gap

    display.drawRect(batX, y, 18, 10, color);
    display.fillRect(batX + 18, y + 2, 2, 6, color);
    int16_t fillW = map(battery.percent, 0, 100, 0, 14);
    if (fillW > 0) {
        display.fillRect(batX + 2, y + 2, fillW, 6, color);
    }
    display.setTextSize(1);
    display.setTextColor(color);
    display.setCursor(textX, y + 1);
    display.print(pctStr);
}

void drawHeaderBar(const char* title, uint8_t pageNum, struct tm* timeinfo) {
    int16_t w = display.width();
    display.fillRect(0, 0, w, 20, GxEPD_BLACK);
    display.setTextColor(GxEPD_WHITE);
    display.setTextSize(1);

    display.setCursor(6, 6);
    display.print(title);

    if (timeinfo != NULL) {
        display.setCursor(w - 78, 6);
        display.printf("%02d:%02d", timeinfo->tm_hour, timeinfo->tm_min);
    }

    display.setCursor(w - 40, 6);
    display.printf("[%u/%u]", pageNum, (uint8_t)SCREEN_COUNT);
}

void drawCardHeader(int16_t x, int16_t y, int16_t w, int16_t h, const char* title) {
    display.fillRoundRect(x, y, w, h, 3, GxEPD_BLACK);
    display.fillRect(x, y + h - 4, w, 4, GxEPD_BLACK);
    display.setTextColor(GxEPD_WHITE);
    display.setTextSize(1);
    int16_t tx = x + (w - (int16_t)strlen(title) * 6) / 2;
    if (tx < x + 3) tx = x + 3;
    display.setCursor(tx, y + (h - 7) / 2);
    display.print(title);
    display.setTextColor(GxEPD_BLACK);
}

const char* windDegToCompass(int deg) {
    static const char* dirs[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
    int idx = ((deg + 22) % 360) / 45;
    return dirs[idx];
}

void drawFlipDigit(int16_t x, int16_t y, int16_t w, int16_t h, int digit) {
    // Black split-flap card with bottom stacked-card shadow
    display.fillRoundRect(x, y, w, h, 6, GxEPD_BLACK);
    display.drawFastHLine(x + 4, y + h + 1, w - 8, GxEPD_BLACK);
    display.drawFastHLine(x + 6, y + h + 3, w - 12, GxEPD_BLACK);

    if (digit >= 0 && digit <= 9) {
        int16_t dx = x + (w - FLIP_DIGIT_W) / 2;
        int16_t dy = y + (h - FLIP_DIGIT_H) / 2;
        display.drawBitmap(dx, dy, flipDigits[digit], FLIP_DIGIT_W, FLIP_DIGIT_H, GxEPD_WHITE);
    } else {
        display.fillRect(x + 15, y + h / 2 - 3, 28, 6, GxEPD_WHITE);
    }

    // Center split-flap gap + side mechanical hinge notches
    int16_t midY = y + h / 2 - 1;
    display.fillRect(x + 3, midY, w - 6, 2, GxEPD_WHITE);
    display.fillRect(x, midY - 3, 3, 8, GxEPD_BLACK);
    display.drawFastVLine(x + 2, midY - 2, 6, GxEPD_WHITE);
    display.fillRect(x + w - 3, midY - 3, 3, 8, GxEPD_BLACK);
    display.drawFastVLine(x + w - 3, midY - 2, 6, GxEPD_WHITE);
}

// -----------------------------------------------------------------------------
// STATUS LED CONTROLLER (Heartbeat & Wi-Fi Diagnostic)
// -----------------------------------------------------------------------------
void updateStatusLed() {
    unsigned long now = millis();
    static unsigned long lastLedToggle = 0;
    static bool ledState = false;

    if (WiFi.status() != WL_CONNECTED) {
        // Fast blink: 120ms ON / 120ms OFF when searching or disconnected from Wi-Fi
        if (now - lastLedToggle >= 120) {
            lastLedToggle = now;
            ledState = !ledState;
            digitalWrite(LED_PIN, ledState ? LOW : HIGH); // LOW is LED ON on ESP32-C3 SuperMini
        }
    } else {
        // Connected & Healthy: gentle 40ms heartbeat flash once every 1 second
        unsigned long cycle = now % 1000;
        if (cycle < 40) {
            digitalWrite(LED_PIN, LOW);  // Quick flash ON
        } else {
            digitalWrite(LED_PIN, HIGH); // OFF for the remaining 960ms
        }
    }
}

// -----------------------------------------------------------------------------
// BOOT SPLASH SCREEN (Visual feedback on startup / battery operation)
// -----------------------------------------------------------------------------
void renderBootScreen(const char* statusMsg) {
    int16_t w = display.width();
    int16_t h = display.height();

    Serial.println("[E-PAPER] Rendering Boot Splash Screen...");
    display.setFullWindow();
    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);

        // 1. Double border frame
        display.drawRoundRect(4, 4, w - 8, h - 8, 5, GxEPD_BLACK);
        display.drawRoundRect(6, 6, w - 12, h - 12, 4, GxEPD_BLACK);

        // 2. Title Header Badge (Inverted black rounded box)
        int16_t badgeW = 240;
        int16_t badgeX = (w - badgeW) / 2;
        display.fillRoundRect(badgeX, 14, badgeW, 26, 4, GxEPD_BLACK);
        display.setTextColor(GxEPD_WHITE);
        display.setTextSize(2);
        // "DESK DASHBOARD" = 14 chars * 12 px = 168 px
        display.setCursor((w - (14 * 12)) / 2, 20);
        display.print("DESK DASHBOARD");

        // 3. Subtitle / Hardware specs
        display.setTextColor(GxEPD_BLACK);
        display.setTextSize(1);
        display.setCursor((w - (27 * 6)) / 2, 46);
        display.print("ESP32-C3 SuperMini  |  v1.0");

        // 4. Loading Progress Bar
        int16_t barW = 208;
        int16_t barX = (w - barW) / 2;
        int16_t barY = 60;
        int16_t barH = 12;
        display.drawRoundRect(barX, barY, barW, barH, 3, GxEPD_BLACK);
        // Aesthetic progress fill (~70% loading)
        display.fillRoundRect(barX + 2, barY + 2, (barW - 4) * 7 / 10, barH - 4, 2, GxEPD_BLACK);

        // 5. Dynamic Status Message
        display.setTextSize(1);
        display.setCursor(barX, 81);
        display.printf("Status:  %s", statusMsg);

        // 6. Sensor Hardware Detection Status
        display.setCursor(barX, 96);
        display.printf("Sensors: AHT20 [%s]  BMP280 [%s]",
                       aht_available ? "OK" : "NO",
                       bmp_available ? "OK" : "NO");

    } while (display.nextPage());

    display.powerOff();
}

void renderDashboard(bool fullRefresh) {
    int16_t w = display.width();
    int16_t h = display.height();

    struct tm timeinfo;
    bool timeValid = getLocalTime(&timeinfo);
    if (timeValid) {
        lastRenderedMinute = timeinfo.tm_min;
    }

    if (fullRefresh) {
        Serial.println("[E-PAPER] Performing FULL REFRESH (clearing ghosting)...");
        display.setFullWindow();
    } else {
        Serial.println("[E-PAPER] Performing FAST PARTIAL REFRESH (no flashing/inversion)...");
        display.setPartialWindow(0, 0, w, h);
    }

    display.firstPage();
    do {
        display.fillScreen(GxEPD_WHITE);

        switch (currentScreen) {
            case SCREEN_MAIN:
                renderMainScreen(w, h, timeValid ? &timeinfo : NULL);
                break;
            case SCREEN_SENSORS:
                renderSensorsScreen(w, h, timeValid ? &timeinfo : NULL);
                break;
            case SCREEN_WEATHER_FULL:
                renderWeatherFullScreen(w, h, timeValid ? &timeinfo : NULL);
                break;
            case SCREEN_FORECAST:
                renderForecastScreen(w, h, timeValid ? &timeinfo : NULL);
                break;
            case SCREEN_FLIP_CLOCK:
                renderFlipClockScreen(w, h, timeValid ? &timeinfo : NULL);
                break;
            case SCREEN_DIAG:
            default:
                renderDiagScreen(w, h, timeValid ? &timeinfo : NULL);
                break;
        }

    } while (display.nextPage());

    display.powerOff(); // Powers down driver without wiping differential RAM buffer
    lastDisplayRefresh = millis();
}

// -----------------------------------------------------------------------------
// SCREEN 1: MAIN DASHBOARD (INDOOR VS OUTDOOR + CLOCK + BATTERY ON RIGHT)
// -----------------------------------------------------------------------------
void renderMainScreen(int16_t w, int16_t h, struct tm* timeinfo) {
    // =========================================================================
    // 1. TOP HEADER BAR
    // =========================================================================
    display.fillRect(0, 0, w, 22, GxEPD_BLACK);
    display.setTextColor(GxEPD_WHITE);
    display.setTextSize(1);

    // Left: Date string (e.g. "WED, 15 OCT")
    display.setCursor(8, 7);
    if (timeinfo != NULL) {
        const char* days[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
        const char* mons[] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN", 
                              "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
        display.printf("%s, %02d %s", days[timeinfo->tm_wday], timeinfo->tm_mday, mons[timeinfo->tm_mon]);
    } else {
        display.print("DESK DASHBOARD");
    }

    // Center: Digital Clock (Large Size 2 Font)
    if (timeinfo != NULL) {
        display.setTextSize(2);
        display.setCursor(118, 4);
        display.printf("%02d:%02d", timeinfo->tm_hour, timeinfo->tm_min);
        display.setTextSize(1);
    }

    // Right: Battery Status Indicator (placed where ONLINE badge used to be)
    drawBatteryStatus(w - 6, 6, GxEPD_WHITE);

    // =========================================================================
    // 2. MAIN SPLIT COLUMNS (INDOOR VS OUTDOOR)
    // =========================================================================
    int16_t colWidth = (w - 14) / 2; // ~141 pixels per column
    int16_t col1_x   = 4;
    int16_t col2_x   = 4 + colWidth + 6;
    int16_t box_y    = 27;
    int16_t box_h    = 76;

    // -------------------------------------------------------------------------
    // LEFT BOX: INDOOR SENSORS (AHT20 + BMP280)
    // -------------------------------------------------------------------------
    display.drawRoundRect(col1_x, box_y, colWidth, box_h, 4, GxEPD_BLACK);
    display.setTextColor(GxEPD_BLACK);
    display.setCursor(col1_x + 8, box_y + 6);
    display.print("INDOOR");

    if (indoor.valid) {
        // Indoor Vector Icon (Desk / Home)
        drawIndoorIcon(col1_x + 20, box_y + 32);

        // Temperature (Large font)
        display.setTextSize(2);
        display.setCursor(col1_x + 40, box_y + 22);
        display.printf("%.1f", indoor.temperature);
        display.setTextSize(1);
        display.print(" o");
        display.setTextSize(2);
        display.print("C");

        // Humidity
        display.setTextSize(1);
        display.setCursor(col1_x + 8, box_y + 45);
        display.printf("Hum:  %.0f %%", indoor.humidity);

        // Barometer
        display.setCursor(col1_x + 8, box_y + 59);
        display.printf("Baro: %.0f hPa", indoor.pressure);
    } else {
        display.setTextSize(1);
        display.setCursor(col1_x + 8, box_y + 35);
        display.print("SENSOR OFFLINE");
        display.setCursor(col1_x + 8, box_y + 50);
        display.print("Check I2C bus");
    }

    // -------------------------------------------------------------------------
    // RIGHT BOX: OUTDOOR WEATHER (OpenWeatherMap)
    // -------------------------------------------------------------------------
    display.drawRoundRect(col2_x, box_y, colWidth, box_h, 4, GxEPD_BLACK);
    display.setTextColor(GxEPD_BLACK);
    display.setCursor(col2_x + 8, box_y + 6);
    display.print("OUTDOOR");

    if (outdoor.valid) {
        // Weather Icon
        drawWeatherIcon(col2_x + 20, box_y + 32, outdoor.main);

        // Outside Temperature (Large Font)
        display.setTextSize(2);
        display.setCursor(col2_x + 40, box_y + 22);
        display.printf("%.1f", outdoor.temp);
        display.setTextSize(1);
        display.print(" o");
        display.setTextSize(2);
        display.print("C");

        // Humidity & Wind
        display.setTextSize(1);
        display.setCursor(col2_x + 8, box_y + 45);
        display.printf("Hum: %d%%  Wnd: %.0fkm/h", outdoor.humidity, outdoor.wind_speed);

        // Barometer
        display.setCursor(col2_x + 8, box_y + 59);
        display.printf("Baro: %.0f hPa", outdoor.pressure);
    } else {
        display.setTextSize(1);
        display.setCursor(col2_x + 8, box_y + 35);
        display.print("NO WEATHER DATA");
        display.setCursor(col2_x + 8, box_y + 50);
        display.print("Connecting Wi-Fi...");
    }

    // =========================================================================
    // 3. BOTTOM FOOTER BAR
    // =========================================================================
    display.drawFastHLine(0, h - 20, w, GxEPD_BLACK);
    display.setTextSize(1);
    display.setTextColor(GxEPD_BLACK);

    // Centered customizable inspirational / status phrase
    int16_t textLen = strlen(CUSTOM_FOOTER_PHRASE);
    int16_t textX = (w - (textLen * 6)) / 2;
    if (textX < 8) textX = 8;
    display.setCursor(textX, h - 13);
    display.print(CUSTOM_FOOTER_PHRASE);
}

// -----------------------------------------------------------------------------
// SCREEN 2: INDOOR CLIMATE & SENSORS (STYLED CARDS WITH VECTOR ICONS)
// -----------------------------------------------------------------------------
void renderSensorsScreen(int16_t w, int16_t h, struct tm* timeinfo) {
    drawHeaderBar("CLIMATE & SENSORS", 2, timeinfo);

    int16_t cardW = 92;
    int16_t cardH = 83;
    int16_t cardY = 24;
    int16_t c1X = 4;
    int16_t c2X = 102;
    int16_t c3X = 200;

    // --- CARD 1: TEMPERATURE ---
    display.drawRoundRect(c1X, cardY, cardW, cardH, 4, GxEPD_BLACK);
    drawCardHeader(c1X, cardY, cardW, 13, "TEMPERATURE");
    if (aht_available || indoor.valid) {
        drawThermometerIcon(c1X + 15, cardY + 30, indoor.temperature);
        char tBuf[10];
        snprintf(tBuf, sizeof(tBuf), "%.1f", indoor.temperature);
        int16_t tw = strlen(tBuf) * 12;
        int16_t tx = c1X + 26;
        display.setTextSize(2);
        display.setCursor(tx, cardY + 23);
        display.print(tBuf);
        display.drawCircle(tx + tw + 3, cardY + 25, 2, GxEPD_BLACK);
        display.setTextSize(1);
        display.setCursor(tx + tw + 7, cardY + 23);
        display.print("C");

        display.drawFastHLine(c1X + 6, cardY + 49, cardW - 12, GxEPD_BLACK);

        // Dew point via Magnus formula
        float rh = constrain(indoor.humidity, 1.0f, 100.0f);
        float gamma = logf(rh / 100.0f) + (17.62f * indoor.temperature) / (243.12f + indoor.temperature);
        float dewPt = (243.12f * gamma) / (17.62f - gamma);

        display.setCursor(c1X + 7, cardY + 55);
        display.printf("Dew: %.1f C", dewPt);
        display.setCursor(c1X + 7, cardY + 67);
        if (outdoor.valid) {
            float diff = indoor.temperature - outdoor.temp;
            display.printf("Out: %+.1f C", diff);
        } else {
            display.print("AHT20: OK");
        }
    } else {
        display.setTextSize(1);
        display.setCursor(c1X + 14, cardY + 42);
        display.print("NO SENSOR");
    }

    // --- CARD 2: HUMIDITY ---
    display.drawRoundRect(c2X, cardY, cardW, cardH, 4, GxEPD_BLACK);
    drawCardHeader(c2X, cardY, cardW, 13, "HUMIDITY");
    if (aht_available || indoor.valid) {
        drawDropletIcon(c2X + 17, cardY + 30);
        display.setTextSize(2);
        display.setCursor(c2X + 34, cardY + 23);
        display.printf("%.0f%%", indoor.humidity);
        display.setTextSize(1);

        display.drawFastHLine(c2X + 6, cardY + 49, cardW - 12, GxEPD_BLACK);

        // Comfort gauge bar (0..100% with 40-60% comfort zone markers)
        int16_t bx = c2X + 8;
        int16_t by = cardY + 55;
        int16_t bw = cardW - 16;
        display.drawRect(bx, by, bw, 7, GxEPD_BLACK);
        int16_t fill = map(constrain((int)roundf(indoor.humidity), 0, 100), 0, 100, 0, bw - 2);
        if (fill > 0) display.fillRect(bx + 1, by + 1, fill, 5, GxEPD_BLACK);
        display.drawFastVLine(bx + (bw * 40) / 100, by - 2, 11, GxEPD_BLACK);
        display.drawFastVLine(bx + (bw * 60) / 100, by - 2, 11, GxEPD_BLACK);

        const char* zone = (indoor.humidity < 35.0f) ? "DRY AIR" :
                           (indoor.humidity <= 65.0f) ? "COMFORT" : "HUMID AIR";
        display.setCursor(c2X + (cardW - (int16_t)strlen(zone) * 6) / 2, cardY + 67);
        display.print(zone);
    } else {
        display.setTextSize(1);
        display.setCursor(c2X + 14, cardY + 42);
        display.print("NO SENSOR");
    }

    // --- CARD 3: BAROMETER ---
    display.drawRoundRect(c3X, cardY, cardW, cardH, 4, GxEPD_BLACK);
    drawCardHeader(c3X, cardY, cardW, 13, "BAROMETER");
    if (bmp_available && indoor.pressure > 100.0f) {
        drawGaugeIcon(c3X + 16, cardY + 31, indoor.pressure);
        char pBuf[8];
        snprintf(pBuf, sizeof(pBuf), "%.0f", indoor.pressure);
        display.setTextSize(2);
        display.setCursor(c3X + 30, cardY + 21);
        display.print(pBuf);
        display.setTextSize(1);
        display.setCursor(c3X + 46, cardY + 38);
        display.print("hPa");

        display.drawFastHLine(c3X + 6, cardY + 49, cardW - 12, GxEPD_BLACK);

        float altM = 44330.0f * (1.0f - powf(indoor.pressure / 1013.25f, 0.1903f));
        display.setCursor(c3X + 7, cardY + 55);
        display.printf("Alt: ~%.0f m", altM);
        display.setCursor(c3X + 7, cardY + 67);
        if (outdoor.valid) {
            display.printf("Out: %.0fhPa", outdoor.pressure);
        } else {
            display.print("BMP280: OK");
        }
    } else {
        display.setTextSize(1);
        display.setCursor(c3X + 14, cardY + 42);
        display.print("NO SENSOR");
    }

    // Footer
    display.drawFastHLine(0, h - 18, w, GxEPD_BLACK);
    display.setTextSize(1);
    display.setCursor(6, h - 11);
    display.print("[PREV] Main   | AHT20+BMP280 | [NEXT] API Full");
}

// -----------------------------------------------------------------------------
// SCREEN 3: FULL API WEATHER (CONSISTENT CARD & ICON STYLE)
// -----------------------------------------------------------------------------
void renderWeatherFullScreen(int16_t w, int16_t h, struct tm* timeinfo) {
    char hdr[32];
    snprintf(hdr, sizeof(hdr), "API: %.18s", outdoor.valid ? outdoor.city : "OFFLINE");
    drawHeaderBar(hdr, 3, timeinfo);

    if (!outdoor.valid) {
        display.drawRoundRect(16, 36, w - 32, 56, 4, GxEPD_BLACK);
        display.setTextColor(GxEPD_BLACK);
        display.setTextSize(1);
        display.setCursor(68, 54);
        display.print("NO OPENWEATHERMAP DATA YET");
        display.setCursor(46, 68);
        display.print("Hold [PREV] 1.5s to sync Wi-Fi & API");
        display.drawFastHLine(0, h - 18, w, GxEPD_BLACK);
        display.setCursor(6, h - 11);
        display.print("[PREV] Sensors | OpenWeather | [NEXT] 5-Day");
        return;
    }

    // --- LEFT MAIN CARD ---
    int16_t lcX = 4, lcY = 24, lcW = 116, lcH = 83;
    display.drawRoundRect(lcX, lcY, lcW, lcH, 4, GxEPD_BLACK);
    char mainUpper[20];
    snprintf(mainUpper, sizeof(mainUpper), "NOW: %.10s", outdoor.main);
    for (int i = 0; mainUpper[i]; i++) mainUpper[i] = toupper(mainUpper[i]);
    drawCardHeader(lcX, lcY, lcW, 13, mainUpper);

    drawWeatherIcon(lcX + 21, lcY + 29, outdoor.main);

    char tStr[8];
    snprintf(tStr, sizeof(tStr), "%.1f", outdoor.temp);
    int16_t tw = strlen(tStr) * 12;
    display.setTextSize(2);
    display.setCursor(lcX + 40, lcY + 22);
    display.print(tStr);
    display.drawCircle(lcX + 40 + tw + 3, lcY + 24, 2, GxEPD_BLACK);
    display.setTextSize(1);
    display.setCursor(lcX + 40 + tw + 7, lcY + 22);
    display.print("C");

    display.drawFastHLine(lcX + 5, lcY + 45, lcW - 10, GxEPD_BLACK);
    display.setCursor(lcX + 6, lcY + 49);
    display.printf("Feels: %.1f C", outdoor.feels_like);
    display.setCursor(lcX + 6, lcY + 60);
    display.printf("Min/Max:%.0f/%.0fC", outdoor.temp_min, outdoor.temp_max);

    char descBuf[19];
    snprintf(descBuf, sizeof(descBuf), "%.17s", outdoor.desc);
    if (descBuf[0]) descBuf[0] = toupper(descBuf[0]);
    display.setCursor(lcX + 6, lcY + 71);
    display.print(descBuf);

    // --- RIGHT 2x2 MINI-CARDS GRID ---
    int16_t mW = 82, mH = 40;
    int16_t c1 = 124, c2 = 210;
    int16_t r1 = 24,  r2 = 67;

    // 1. WIND
    display.drawRoundRect(c1, r1, mW, mH, 4, GxEPD_BLACK);
    drawCardHeader(c1, r1, mW, 11, "WIND");
    drawWindIcon(c1 + 8, r1 + 21);
    display.setCursor(c1 + 26, r1 + 16);
    display.printf("%.0f km/h", outdoor.wind_speed);
    display.setCursor(c1 + 6, r1 + 28);
    if (outdoor.wind_gust > 0.5f) {
        display.printf("%s G:%.0fkm", windDegToCompass(outdoor.wind_deg), outdoor.wind_gust);
    } else {
        display.printf("Dir:%s (%d)", windDegToCompass(outdoor.wind_deg), outdoor.wind_deg);
    }

    // 2. ATMOSPHERE
    display.drawRoundRect(c2, r1, mW, mH, 4, GxEPD_BLACK);
    drawCardHeader(c2, r1, mW, 11, "ATMOS");
    drawMiniDropIcon(c2 + 10, r1 + 19);
    display.setCursor(c2 + 18, r1 + 15);
    display.printf("Hum: %d%%", outdoor.humidity);
    display.drawCircle(c2 + 10, r1 + 31, 3, GxEPD_BLACK);
    display.drawLine(c2 + 10, r1 + 31, c2 + 12, r1 + 29, GxEPD_BLACK);
    display.setCursor(c2 + 18, r1 + 28);
    display.printf("%.0f hPa", outdoor.pressure);

    // 3. SKY & VISIBILITY
    display.drawRoundRect(c1, r2, mW, mH, 4, GxEPD_BLACK);
    drawCardHeader(c1, r2, mW, 11, "SKY & VIS");
    drawMiniCloudIcon(c1 + 10, r2 + 19);
    display.setCursor(c1 + 18, r2 + 15);
    display.printf("Cld: %d%%", outdoor.clouds);
    drawEyeIcon(c1 + 10, r2 + 31);
    display.setCursor(c1 + 18, r2 + 28);
    display.printf("Vis:%.1fkm", outdoor.visibility / 1000.0f);

    // 4. SUNRISE / SUNSET
    display.drawRoundRect(c2, r2, mW, mH, 4, GxEPD_BLACK);
    drawCardHeader(c2, r2, mW, 11, "SUNLIGHT");
    drawSunHorizonIcon(c2 + 12, r2 + 18, true);
    drawSunHorizonIcon(c2 + 12, r2 + 32, false);
    if (outdoor.sunrise > 0 && outdoor.sunset > 0) {
        time_t srTs = outdoor.sunrise + outdoor.timezone_offset;
        time_t ssTs = outdoor.sunset + outdoor.timezone_offset;
        struct tm srTm, ssTm;
        gmtime_r(&srTs, &srTm);
        gmtime_r(&ssTs, &ssTm);
        display.setCursor(c2 + 24, r2 + 15);
        display.printf("%02d:%02d", srTm.tm_hour, srTm.tm_min);
        display.setCursor(c2 + 24, r2 + 28);
        display.printf("%02d:%02d", ssTm.tm_hour, ssTm.tm_min);
    } else {
        display.setCursor(c2 + 24, r2 + 15); display.print("--:--");
        display.setCursor(c2 + 24, r2 + 28); display.print("--:--");
    }

    // Footer
    display.drawFastHLine(0, h - 18, w, GxEPD_BLACK);
    display.setCursor(6, h - 11);
    display.print("[PREV] Sensors | OpenWeather | [NEXT] 5-Day");
}

// -----------------------------------------------------------------------------
// SCREEN 4: 5-DAY FORECAST (5 COLUMNS)
// -----------------------------------------------------------------------------
void renderForecastScreen(int16_t w, int16_t h, struct tm* timeinfo) {
    drawHeaderBar("5-DAY FORECAST", 4, timeinfo);

    if (!forecast_valid || forecast_count == 0) {
        display.drawRoundRect(16, 36, w - 32, 56, 4, GxEPD_BLACK);
        display.setTextColor(GxEPD_BLACK);
        display.setTextSize(1);
        display.setCursor(62, 54);
        display.print("5-DAY FORECAST UNAVAILABLE");
        display.setCursor(46, 68);
        display.print("Hold [PREV] 1.5s to fetch forecast");
        display.drawFastHLine(0, h - 18, w, GxEPD_BLACK);
        display.setCursor(6, h - 11);
        display.print("[PREV] API Full  |  [NEXT] Flip Clock");
        return;
    }

    int16_t colW = 55;
    int16_t colH = 83;
    int16_t colY = 24;
    int16_t gap  = 3;

    for (int i = 0; i < forecast_count && i < 5; i++) {
        int16_t cx = 4 + i * (colW + gap);
        const ForecastDay& fd = forecast[i];

        display.drawRoundRect(cx, colY, colW, colH, 4, GxEPD_BLACK);

        char dayHdr[10];
        snprintf(dayHdr, sizeof(dayHdr), "%s %02d", fd.dayName, fd.dayNum);
        drawCardHeader(cx, colY, colW, 13, dayHdr);

        // Weather icon
        drawWeatherIcon(cx + colW / 2, colY + 29, fd.main);

        // Max temp (large bold)
        char maxStr[8];
        snprintf(maxStr, sizeof(maxStr), "%.0f", fd.tempMax);
        int16_t mw = strlen(maxStr) * 12;
        int16_t mx = cx + (colW - (mw + 6)) / 2;
        display.setTextSize(2);
        display.setCursor(mx, colY + 44);
        display.print(maxStr);
        display.drawCircle(mx + mw + 3, colY + 46, 2, GxEPD_BLACK);

        // Min temp
        char minStr[10];
        snprintf(minStr, sizeof(minStr), "Min %.0f", fd.tempMin);
        int16_t minW = strlen(minStr) * 6;
        int16_t minX = cx + (colW - (minW + 4)) / 2;
        display.setTextSize(1);
        display.setCursor(minX, colY + 63);
        display.print(minStr);
        display.drawCircle(minX + minW + 2, colY + 64, 1, GxEPD_BLACK);

        // Rain probability
        char popStr[8];
        snprintf(popStr, sizeof(popStr), "%d%%", fd.pop);
        int16_t pw = strlen(popStr) * 6;
        int16_t px = cx + (colW - (pw + 8)) / 2;
        drawMiniDropIcon(px + 2, colY + 75);
        display.setCursor(px + 8, colY + 72);
        display.print(popStr);
    }

    // Footer
    display.drawFastHLine(0, h - 18, w, GxEPD_BLACK);
    display.setTextSize(1);
    display.setCursor(6, h - 11);
    display.printf("[PREV] API Full | %.12s | [NEXT] Clock",
                   outdoor.valid ? outdoor.city : "Forecast");
}

// -----------------------------------------------------------------------------
// SCREEN 5: FULL-SCREEN SPLIT-FLAP CLOCK (GOOGLE NEST STYLE)
// -----------------------------------------------------------------------------
void renderFlipClockScreen(int16_t w, int16_t h, struct tm* timeinfo) {
    int h1 = -1, h2 = -1, m1 = -1, m2 = -1;
    if (timeinfo != NULL) {
        h1 = timeinfo->tm_hour / 10;
        h2 = timeinfo->tm_hour % 10;
        m1 = timeinfo->tm_min / 10;
        m2 = timeinfo->tm_min % 10;
    }

    int16_t cardW = 58, cardH = 90, cardY = 6;
    drawFlipDigit(16,  cardY, cardW, cardH, h1);
    drawFlipDigit(80,  cardY, cardW, cardH, h2);
    drawFlipDigit(158, cardY, cardW, cardH, m1);
    drawFlipDigit(222, cardY, cardW, cardH, m2);

    // Colon separator between hours and minutes
    display.fillRoundRect(145, 34, 6, 7, 2, GxEPD_BLACK);
    display.fillRoundRect(145, 62, 6, 7, 2, GxEPD_BLACK);

    // Subtle bottom status bar (Date | Indoor/Outdoor | Battery)
    display.drawFastHLine(16, 104, w - 32, GxEPD_BLACK);
    display.setTextColor(GxEPD_BLACK);
    display.setTextSize(1);

    display.setCursor(16, 111);
    if (timeinfo != NULL) {
        const char* days[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
        const char* mons[] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                              "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
        display.printf("%s %02d %s", days[timeinfo->tm_wday], timeinfo->tm_mday, mons[timeinfo->tm_mon]);
    } else {
        display.print("FLIP CLOCK");
    }

    display.setCursor(98, 111);
    if (indoor.valid && outdoor.valid) {
        display.printf("IN:%.1fC  OUT:%.1fC", indoor.temperature, outdoor.temp);
    } else if (indoor.valid) {
        display.printf("IN: %.1fC  %.0f%%", indoor.temperature, indoor.humidity);
    } else if (outdoor.valid) {
        display.printf("OUT: %.1fC  %d%%", outdoor.temp, outdoor.humidity);
    }

    drawBatteryStatus(w - 16, 110, GxEPD_BLACK);
}

// -----------------------------------------------------------------------------
// SCREEN 6: BATTERY DIVIDER TEST & HARDWARE DIAGNOSTICS (LAST PAGE)
// -----------------------------------------------------------------------------
void renderDiagScreen(int16_t w, int16_t h, struct tm* timeinfo) {
    // Header
    display.fillRect(0, 0, w, 20, GxEPD_BLACK);
    display.setTextColor(GxEPD_WHITE);
    display.setTextSize(1);
    display.setCursor(8, 6);
    display.print("DIAGNOSTICS: BATTERY & SENSORS");
    display.setCursor(w - 48, 6);
    display.print("[P 6/6]");

    // Body
    display.setTextColor(GxEPD_BLACK);
    display.setTextSize(1);

    display.setCursor(8, 27);
    display.printf("ADC GPIO%d: %4u mV (%u) [%s]",
                   BATTERY_ADC_PIN,
                   battery.rawMv,
                   battery.rawAdc,
                   battery.present ? "OK" : "LOW");

    display.setCursor(8, 40);
    if (battery.present) {
        display.printf("LiPo 1S:   %.2f V (%d%%) [ACTIVE]", battery.voltage, battery.percent);
    } else {
        display.printf("LiPo 1S:   %.2f V (<2.5V check wiring)", battery.voltage);
    }

    display.setCursor(8, 53);
    display.printf("AHT20:     %s (%.1fC | %.0f%%)",
                   aht_available ? "OK" : "MISSING", indoor.temperature, indoor.humidity);

    display.setCursor(8, 66);
    display.printf("BMP280:    %s (%.0f hPa)",
                   bmp_available ? "OK" : "MISSING", indoor.pressure);

    display.setCursor(8, 79);
    display.printf("WiFi:      %.14s (%s)", wifi_ssid.c_str(), last_ip.c_str());

    display.setCursor(8, 92);
    display.printf("Free RAM:  %d KB | Up: %lu min", ESP.getFreeHeap() / 1024, millis() / 60000UL);

    // Footer
    display.drawFastHLine(0, h - 18, w, GxEPD_BLACK);
    display.setCursor(8, h - 11);
    display.print("[PREV] Flip Clock  |  [NEXT] Main Screen");
}
