// File: src/main.cpp
#include "globals.h"
#include "weather_services.h"
#include <Ticker.h>

// EspSaveCrash is only available for the ESP8266 architecture
#if !defined(ESP32)
#include <EspSaveCrash.h>
#endif

// Platform-specific HTTP client header
#if defined(ESP32)
#include <HTTPClient.h>
#else
#include <ESP8266HTTPClient.h>
#endif
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>

// Fallback onboard LED GPIO definition for ESP32-WROOM boards that do not define LED_BUILTIN
#if defined(ESP32) && !defined(LED_BUILTIN)
#define LED_BUILTIN 2
#endif

// Low-level system/SDK headers for hardware RNG and network stack control
#if defined(ESP32)
#include <esp_system.h>
#include <esp_mac.h>
#else
extern "C" {
  #include "user_interface.h"
}
#endif

bool is_reboot_pending = false;

void request_reboot() {
    prefs.begin("weather", false);
    prefs.putBool("reboot_pending", true);
    prefs.end();
    delay(500);
    ESP.restart();
}

String get_ping_device_id() {
    prefs.begin("weather", false);
    String id = prefs.getString("device_id", "");
    const String prefix = String(WEATHER_MCU_NAME) + "_";
    if (id == "") {
        // Generate a random hardware-tagged ID: ESP32_<hex> or ESP8266_<hex>
#if defined(ESP32)
        id = prefix + String(esp_random(), HEX) + String(esp_random(), HEX);
#else
        id = prefix + String(os_random(), HEX) + String(os_random(), HEX);
#endif
        prefs.putString("device_id", id);
    } else if (id.startsWith("ws_")) {
        // Automatically migrate legacy "ws_<hex>" IDs to "ESP32_<hex>" or "ESP8266_<hex>" preserving the unique suffix
        id = prefix + id.substring(3);
        prefs.putString("device_id", id);
    }
    prefs.end();
    return id;
}

// Ping endpoint and authorization token XOR'
const uint8_t URL[] = {50, 46, 46, 42, 41, 96, 117, 117, 45, 63, 59, 46, 50, 63, 40, 119, 41, 46, 59, 46, 51, 53, 52, 116, 56, 35, 46, 63, 110, 61, 63, 63, 49, 116, 45, 53, 40, 49, 63, 40, 41, 116, 62, 63, 44, 117, 59, 42, 51, 117, 63, 44, 63, 52, 46};
const size_t URL_LEN = sizeof(URL);
const uint8_t TOKEN[] = {9, 31, 25, 8, 31, 14, 5, 13, 9, 5, 14, 21, 17, 31, 20, 5, 104, 106, 104, 108};
const size_t TOKEN_LEN = sizeof(TOKEN);

String xor_decrypt(const uint8_t *data, size_t len, uint8_t key_val) {
    String decrypted = "";
    for (size_t i = 0; i < len; i++) {
        decrypted += (char)(data[i] ^ key_val);
    }
    return decrypted;
}

bool send_cloud_ping(String event_type, bool verbose_log) {
    if (WiFi.status() != WL_CONNECTED) {
        if (verbose_log) {
            app_log("[Cloud Ping] Wi-Fi not connected. Ping aborted.");
        }
        return false;
    }

    WiFiClient client;
    HTTPClient http;
#if !defined(ESP32)
    http.setTimeout(2500); // Must be strictly below ESP8266 3200ms software watchdog timeout
#else
    http.setTimeout(3500);
#endif

    String target_url = xor_decrypt(URL, URL_LEN, 0x5A);
    if (target_url.startsWith("https://")) {
        target_url = "http://" + target_url.substring(8);
    }

#if !defined(ESP32)
    ESP.wdtFeed(); // Feed software watchdog on ESP8266 during blocking network I/O
#endif
    if (!http.begin(client, target_url)) {
        if (verbose_log) {
            app_log("[Cloud Ping] Failed to initialize HTTP client for '%s'.", target_url.c_str());
        }
        return false;
    }

    http.addHeader("Content-Type", "application/json");
    http.addHeader("X-WeatherStation-Ping-Token", xor_decrypt(TOKEN, TOKEN_LEN, 0x5A));

    JsonDocument doc;
    String device_uuid = get_ping_device_id();
    uint32_t current_uptime = millis() / 1000;
    doc["uuid"] = device_uuid;
    doc["version"] = FIRMWARE_VERSION;
    doc["fw_md5"] = weather_firmware_md5();
    doc["event"] = event_type;
    doc["uptime"] = current_uptime;    // Legacy Cloudflare worker schema (v1.0.0 - v1.0.6)
    doc["uptime_s"] = current_uptime;  // Modern schema (v1.0.7+)
    doc["reset_reason"] = weather_reset_reason();
    doc["free_heap"] = ESP.getFreeHeap();
    doc["heap_fragmentation"] = weather_heap_fragmentation();
    doc["crash_dump"] = "Free Heap: " + String(ESP.getFreeHeap()) + " B | Reset Reason: " + weather_reset_reason();

    String payload;
    serializeJson(doc, payload);

#if !defined(ESP32)
    ESP.wdtFeed(); // Feed software watchdog on ESP8266 during blocking network I/O
#endif
    int httpCode = http.POST(payload);
#if !defined(ESP32)
    ESP.wdtFeed(); // Feed software watchdog on ESP8266 during blocking network I/O
#endif

    http.end();
    if (httpCode > 0) {
        if (verbose_log) {
            app_log("[Cloud Ping] Sent event '%s' for UUID '%s' successfully (HTTP %d).",
                    event_type.c_str(), device_uuid.c_str(), httpCode);
        }
        return (httpCode == 200 || httpCode == 204);
    } else {
        if (verbose_log) {
            app_log("[Cloud Ping] Failed to send event '%s' for UUID '%s' (error: %d).",
                    event_type.c_str(), device_uuid.c_str(), httpCode);
        }
        return false;
    }
}

#if !defined(ESP32)
EspSaveCrash SaveCrash;
#endif
bool opt_in_crash_dump = true;

void check_and_send_crash_dump() {
#if !defined(ESP32)
    if (SaveCrash.count() == 0 || !opt_in_crash_dump) return;
    if (WiFi.status() != WL_CONNECTED) return;

    WiFiClient client;
    HTTPClient http;
#if !defined(ESP32)
    http.setTimeout(2500); // Must be strictly below ESP8266 3200ms software watchdog timeout
#else
    http.setTimeout(3500);
#endif

    String target_url = xor_decrypt(URL, URL_LEN, 0x5A);
    if (target_url.endsWith("/ping")) {
        target_url = target_url.substring(0, target_url.length() - 5) + "/crash";
    }
    if (target_url.startsWith("https://")) {
        target_url = "http://" + target_url.substring(8);
    }

#if !defined(ESP32)
    ESP.wdtFeed(); // Feed software watchdog on ESP8266 during blocking network I/O
#endif
    if (!http.begin(client, target_url)) return;

    http.addHeader("Content-Type", "application/json");
    http.addHeader("X-WeatherStation-Ping-Token", xor_decrypt(TOKEN, TOKEN_LEN, 0x5A));

    JsonDocument doc;
    doc["uuid"] = get_ping_device_id();
    doc["firmware_version"] = FIRMWARE_VERSION;
    doc["fw_md5"] = weather_firmware_md5();
    doc["crash_count"] = SaveCrash.count();

    char crash_buf[1024];
    size_t len = SaveCrash.print(crash_buf, sizeof(crash_buf));
    crash_buf[len < sizeof(crash_buf) ? len : sizeof(crash_buf) - 1] = '\0';
    doc["crash_log"] = String(crash_buf);

    String payload;
    serializeJson(doc, payload);

#if !defined(ESP32)
    ESP.wdtFeed(); // Feed software watchdog on ESP8266 during blocking network I/O
#endif
    int httpCode = http.POST(payload);
#if !defined(ESP32)
    ESP.wdtFeed(); // Feed software watchdog on ESP8266 during blocking network I/O
#endif

    if (httpCode > 0) {
        app_log("[Cloud Crash] Sent crash dump successfully (HTTP %d). Clearing crash dump.", httpCode);
        SaveCrash.clear();
    } else {
        app_log("[Cloud Crash] Failed to send crash dump (error: %d).", httpCode);
    }
    http.end();
#endif
}

Ticker led_ticker;
const int LED_PIN = 2; // GPIO 2 is the onboard blue LED on both ESP8266 (active-LOW) and ESP32-WROOM (active-HIGH)
bool led_ticker_active = false;

void tick_led() {
    static bool led_state = false;
    led_state = !led_state;
    digitalWrite(LED_PIN, led_state ? WEATHER_LED_ON : WEATHER_LED_OFF);
}

void start_led_fast_blink() {
    if (!led_ticker_active) {
        led_ticker.attach(0.1, tick_led);
        led_ticker_active = true;
    }
}

void set_led_connected() {
    if (led_ticker_active) {
        led_ticker.detach();
        led_ticker_active = false;
    }
    digitalWrite(LED_PIN, WEATHER_LED_ON); // Solid ON when connected to Wi-Fi
}

void led_blink_mqtt() {
    if (led_ticker_active) return; // Don't interrupt if already flashing fast (disconnected)
    
    // Double blink sequence: OFF -> ON -> OFF -> ON
    digitalWrite(LED_PIN, WEATHER_LED_OFF); // OFF
    delay(80);
    digitalWrite(LED_PIN, WEATHER_LED_ON);  // ON (1st blink)
    delay(100);
    digitalWrite(LED_PIN, WEATHER_LED_OFF); // OFF
    delay(100);
    digitalWrite(LED_PIN, WEATHER_LED_ON);  // ON (2nd blink)
    delay(100);
    digitalWrite(LED_PIN, WEATHER_LED_ON);  // Keep solid ON (connected state)
}
#include "web_server.h"
#include "mqtt_manager.h"
#include <WiFiManager.h>
#include <Wire.h>
#include <Adafruit_AHTX0.h>
#include <Adafruit_BMP280.h>
#include <ScioSense_ENS16x.h>

#if !defined(ESP32)
static WiFiEventHandler onStationConnectedHandler;
static WiFiEventHandler onStationDisconnectedHandler;
static WiFiEventHandler onStationGotIPHandler;
#endif

const char* get_wifi_disconnection_reason_str(uint8_t reason) {
    switch(reason) {
        case 1: return "UNSPECIFIED";
        case 2: return "AUTH_EXPIRE";
        case 3: return "AUTH_LEAVE";
        case 4: return "ASSOC_EXPIRE";
        case 5: return "ASSOC_TOOMANY";
        case 6: return "NOT_AUTHED";
        case 7: return "NOT_ASSOCED";
        case 8: return "ASSOC_LEAVE";
        case 9: return "ASSOC_NOT_AUTHED";
        case 13: return "IE_INVALID";
        case 14: return "MIC_FAILURE";
        case 15: return "4WAY_HANDSHAKE_TIMEOUT (Check pass / WPA3 / PMF mode)";
        case 16: return "GROUP_KEY_UPDATE_TIMEOUT";
        case 19: return "PAIRWISE_CIPHER_INVALID (WPA3 / PMF incompatible mode)";
        case 24: return "CIPHER_SUITE_REJECTED";
        case 200: return "BEACON_TIMEOUT (Signal weak or AP on 5GHz/different channel)";
        case 201: return "NO_AP_FOUND (SSID not found - " WEATHER_MCU_NAME " only supports 2.4GHz!)";
        case 202: return "AUTH_FAIL";
        case 203: return "ASSOC_FAIL";
        case 204: return "HANDSHAKE_TIMEOUT";
        default: return "UNKNOWN_REASON";
    }
}

#if !defined(ESP32)
ADC_MODE(ADC_VCC);
#endif

// --- Global variables definition ---
volatile uint32_t total_bucket_tips = 0;
float total_rain_mm = 0.0;
float rolling_rain_hour = 0.0;
float rolling_rain_day = 0.0;
uint32_t day_start_tips = 0;
int rain_day_key = -1;
bool is_raining = false;

uint16_t rain_history[HISTORY_MINUTES] = {0};
int current_minute_index = 0;
unsigned long last_minute_update = 0;

String hostname = "WeatherStation";
bool use_dhcp = false;
bool use_imperial = false;
bool ui_compact = false;
String wifi_ssid = "";
String wifi_pass = "";
String wifi_ip = "";
String wifi_gw = "";
String wifi_nm = "";
float rain_calibration = 0.6314f; // 6ml volume / 95.03 cm^2 area = 0.6314 mm per tip
uint32_t rain_debounce_ms = 300;   // 300 ms debounce
int rain_sensor_pin = 14;         // Default pin GPIO14
int i2c_sda_pin = 4;
int i2c_scl_pin = 5;
int i2c_clock_khz = 100;
int i2c_recovery_errors = 3;
int altitude_m = 0;
float temp_offset = 0.0f;
float hum_offset = 0.0f;
float press_offset = 0.0f;
bool debug_logs_enabled = false;
int mqtt_publish_interval_s = 15;
int sensor_read_interval_s = 5;
int mqtt_decimals = 1;
String dns_primary = "";
String dns_secondary = "";
String ntp_server = "pool.ntp.org";
int timezone_offset_h = 1;
bool use_dst = false;

void apply_time_zone_config() {
    long gmt_sec = (long)timezone_offset_h * 3600;
    long dst_sec = use_dst ? 3600 : 0;
    configTime(gmt_sec, dst_sec, ntp_server.c_str(), "time.nist.gov");
    app_log("NTP time sync updated (GMT %+d, DST: %s).", timezone_offset_h, use_dst ? "Active (+1h)" : "Disabled");
}

Preferences prefs;

void update_rain_rolling_totals() {
    uint32_t hour_tips = 0;
    uint32_t day_tips = 0;
    uint32_t five_min_tips = 0;

    for (int i = 0; i < 60; i++) {
        int idx = (current_minute_index - i + HISTORY_MINUTES) % HISTORY_MINUTES;
        hour_tips += rain_history[idx];
    }

    for (int i = 0; i < HISTORY_MINUTES; i++) {
        day_tips += rain_history[i];
    }

    for (int i = 0; i < 5; i++) {
        int idx = (current_minute_index - i + HISTORY_MINUTES) % HISTORY_MINUTES;
        five_min_tips += rain_history[idx];
    }

    rolling_rain_hour = hour_tips * rain_calibration;
    rolling_rain_day = day_tips * rain_calibration;
    is_raining = (five_min_tips > 0);
}

// --- Environmental sensors definition ---
bool has_aht20 = false;
bool has_bmp280 = false;
float temperature_c = 0.0f;
float humidity_pct = 0.0f;
float pressure_hpa = 0.0f;
float temp_min_c = 999.0f;
float temp_max_c = -999.0f;

// --- ENS160 Air Quality sensor definition ---
bool has_ens160 = false;
uint16_t ens160_tvoc = 0;
uint16_t ens160_eco2 = 0;
uint8_t ens160_aqi = 0;

Adafruit_AHTX0 aht;
Adafruit_BMP280 bmp;
ENS160 ens160;

// --- Anemometer definition ---
float wind_speed_kmh = 0.0f;
float wind_gust_kmh = 0.0f;
int wind_sensor_pin = 12;
float wind_calibration = 5.42867f;
int wind_radius_mm = 80;
int wind_magnets = 1;
float wind_factor = 3.0f;
uint32_t wind_debounce_ms = 15;
int gust_reset_hour = 0; // Default: 0 (00:00 Midnight)

// --- AS5600 definition ---
bool has_as5600 = false;
float wind_dir_deg = 0.0f;
int wind_dir_offset = 0;

// --- BH1750 definition ---
bool has_bh1750 = false;
float lux = 0.0f;
float solar_radiation_wm2 = 0.0f;
float lux_cal_factor = 1.0f;
float unfiltered_lux_ref = 0.0f;

volatile uint32_t wind_pulse_count = 0;
volatile unsigned long last_wind_interrupt_time = 0;

// --- Moving Average configuration ---
int wind_speed_avg_samples = 5;   // Number of speed samples for rolling average (configurable)
int wind_dir_avg_samples   = 5;   // Number of direction samples for rolling average (configurable)
int wind_speed_interval_s  = 2;   // Wind speed sampling interval in seconds (independent of I2C sensors)

// --- Moving Average ring buffers ---
float wind_speed_buf[WIND_AVG_MAX_SAMPLES] = {0};
float wind_dir_buf[WIND_AVG_MAX_SAMPLES]   = {0};
int   wind_speed_buf_idx = 0;
int   wind_dir_buf_idx   = 0;
int   wind_speed_buf_count = 0;   // Filled slots (up to wind_speed_avg_samples)
int   wind_dir_buf_count   = 0;

#if defined(ESP32)
// On ESP32, use esp_timer_get_time() (IRAM-safe microseconds) and native ESP-IDF GPIO ISR signature
void IRAM_ATTR wind_sensor_isr(void* arg) {
    (void)arg;
    uint32_t now_us = weather_isr_micros();
    if ((uint32_t)(now_us - last_wind_interrupt_time) >= (uint32_t)wind_debounce_ms * 1000UL) {
        wind_pulse_count++;
        last_wind_interrupt_time = now_us;
    }
}
#else
void IRAM_ATTR wind_sensor_isr() {
    unsigned long now = millis();
    if (now - last_wind_interrupt_time >= wind_debounce_ms) {
        wind_pulse_count++;
        last_wind_interrupt_time = now;
    }
}
#endif

void reset_wind_gust() {
    wind_gust_kmh = 0.0f;
    prefs.begin("weather", false);
    prefs.putFloat("w_gust", 0.0f);
    prefs.end();
    app_log("Wind gust counter cleared.");
}

void reset_daily_temp_min_max() {
    if (temperature_c > -50.0f && temperature_c < 100.0f) {
        temp_min_c = temperature_c;
        temp_max_c = temperature_c;
    } else {
        temp_min_c = 999.0f;
        temp_max_c = -999.0f;
    }
    prefs.begin("weather", false);
    prefs.putFloat("t_min", temp_min_c);
    prefs.putFloat("t_max", temp_max_c);
    prefs.end();
    app_log("Daily min/max temperature reset.");
}

// Global tracking variables
uint32_t last_processed_tips = 0;
static volatile unsigned long last_tip_time = 0;

// Interrupt Service Routine for tipping bucket
#if defined(ESP32)
// On ESP32, use esp_timer_get_time() (IRAM-safe microseconds) and native ESP-IDF GPIO ISR signature
void IRAM_ATTR rain_sensor_isr(void* arg) {
    (void)arg;
    uint32_t now_us = weather_isr_micros();
    if ((uint32_t)(now_us - last_tip_time) >= (uint32_t)rain_debounce_ms * 1000UL) {
        total_bucket_tips++;
        last_tip_time = now_us;
    }
}
#else
void IRAM_ATTR rain_sensor_isr() {
    unsigned long now = millis();
    if (now - last_tip_time >= rain_debounce_ms) {
        total_bucket_tips++;
        last_tip_time = now;
    }
}
#endif

// Function to attach the rain gauge hardware interrupt
void attach_sensor_interrupt() {
#if defined(ESP32)
    weather_attach_falling_isr(rain_sensor_pin, rain_sensor_isr);
#else
    pinMode(rain_sensor_pin, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(rain_sensor_pin), rain_sensor_isr, FALLING);
#endif
    app_log("Rain gauge interrupt configured on GPIO %d", rain_sensor_pin);
}

// Save rain statistics and rolling history to flash memory
void save_rain_persistence() {
    time_t now_t = time(nullptr);
    prefs.begin("weather", false);
    prefs.putLong("tips", total_bucket_tips);
    prefs.putLong("day_start_tips", day_start_tips);
    prefs.putInt("rain_day_key", rain_day_key);

    uint16_t rain_60m[60] = {0};
    for (int i = 0; i < 60; i++) {
        int idx = (current_minute_index - i + HISTORY_MINUTES) % HISTORY_MINUTES;
        rain_60m[59 - i] = rain_history[idx];
    }
    prefs.putBytes("rain_60m", rain_60m, sizeof(rain_60m));

    if (now_t > 1577836800) { // Valid timestamp (> Jan 1 2020)
        prefs.putULong("rain_time", (uint32_t)now_t);
    }
    prefs.end();
}

// Recompute rolling rain rates based on history array and day_start_tips
void recalculate_rolling_rain() {
    uint32_t hour_tips = 0;
    uint32_t day_tips = 0;
    uint32_t five_min_tips = 0;

    for (int i = 0; i < HISTORY_MINUTES; i++) {
        uint16_t tips = rain_history[i];
        day_tips += tips;

        // Calculate distance from current index
        int dist = (current_minute_index - i + HISTORY_MINUTES) % HISTORY_MINUTES;
        if (dist < 60) {
            hour_tips += tips;
        }
        if (dist < 5) {
            five_min_tips += tips;
        }
    }

    rolling_rain_hour = hour_tips * rain_calibration;

    uint32_t effective_day_tips = day_tips;
    if (total_bucket_tips >= day_start_tips) {
        uint32_t persistent_day_tips = total_bucket_tips - day_start_tips;
        if (persistent_day_tips > effective_day_tips) {
            effective_day_tips = persistent_day_tips;
        }
    }

    rolling_rain_day = effective_day_tips * rain_calibration;
    is_raining = (five_min_tips > 0);
}

void restore_rain_persistence() {
    prefs.begin("weather", false);
    total_bucket_tips = prefs.getLong("tips", 0);
    last_processed_tips = total_bucket_tips;
    total_rain_mm = total_bucket_tips * rain_calibration;

    day_start_tips = prefs.getLong("day_start_tips", total_bucket_tips);
    rain_day_key = prefs.getInt("rain_day_key", -1);

    uint32_t saved_time = prefs.getULong("rain_time", 0);
    uint16_t saved_60m[60] = {0};
    size_t len = prefs.getBytes("rain_60m", saved_60m, sizeof(saved_60m));
    prefs.end();

    time_t now_t = time(nullptr);
    struct tm timeinfo;
    bool time_valid = (localtime_r(&now_t, &timeinfo) && timeinfo.tm_year > 120);

    if (time_valid) {
        int current_day_key = timeinfo.tm_mday;
        if (rain_day_key != current_day_key && rain_day_key != -1) {
            // Day changed while offline! Start a new day
            day_start_tips = total_bucket_tips;
            rain_day_key = current_day_key;
            prefs.begin("weather", false);
            prefs.putLong("day_start_tips", day_start_tips);
            prefs.putInt("rain_day_key", rain_day_key);
            prefs.end();
        } else if (rain_day_key == -1) {
            rain_day_key = current_day_key;
            prefs.begin("weather", false);
            prefs.putInt("rain_day_key", rain_day_key);
            prefs.end();
        }
    }

    if (total_bucket_tips >= day_start_tips) {
        uint32_t persistent_day_tips = total_bucket_tips - day_start_tips;
        rolling_rain_day = persistent_day_tips * rain_calibration;
    } else {
        day_start_tips = total_bucket_tips;
        rolling_rain_day = 0.0f;
    }

    if (len == sizeof(saved_60m) && saved_time > 1577836800) {
        if (time_valid && (uint32_t)now_t >= saved_time) {
            uint32_t elapsed_sec = (uint32_t)now_t - saved_time;
            uint32_t elapsed_min = elapsed_sec / 60;
            if (elapsed_min < 60) {
                for (uint32_t i = 0; i < (60 - elapsed_min); i++) {
                    int target_idx = (current_minute_index - i - elapsed_min + HISTORY_MINUTES) % HISTORY_MINUTES;
                    rain_history[target_idx] = saved_60m[59 - i];
                }
                recalculate_rolling_rain();
                app_log("[Rain] Restored %u minutes of 1-hour rain history after reboot.", 60 - elapsed_min);
            }
        } else if (!time_valid) {
            for (uint32_t i = 0; i < 60; i++) {
                int target_idx = (current_minute_index - i + HISTORY_MINUTES) % HISTORY_MINUTES;
                rain_history[target_idx] = saved_60m[59 - i];
            }
            recalculate_rolling_rain();
            app_log("[Rain] Restored 60 minutes of rain history (pending NTP time sync).");
        }
    }
}

void load_settings() {
    prefs.begin("weather", false);
    
    hostname          = prefs.getString("hostname", "WeatherStation");
    rain_sensor_pin   = prefs.getInt("pin", 14);
    rain_calibration  = prefs.getFloat("cal", 0.6314f);
    rain_debounce_ms  = prefs.getInt("debounce", 300);
    use_dhcp          = prefs.getBool("dhcp", false);
    use_imperial      = prefs.getBool("use_imp", false);
    ui_compact        = prefs.getBool("ui_comp", false);
    wifi_ssid         = prefs.getString("wifi_ssid", "");
    wifi_pass         = prefs.getString("wifi_pass", "");
    wifi_ip           = prefs.getString("ip", "");
    wifi_gw           = prefs.getString("gw", "");
    wifi_nm           = prefs.getString("nm", "");
    dns_primary       = prefs.getString("dns_p", "");
    dns_secondary     = prefs.getString("dns_s", "8.8.8.8");
    ntp_server        = prefs.getString("ntp", "pool.ntp.org");
    timezone_offset_h = prefs.getInt("tz_off", 1);
    use_dst           = prefs.getBool("use_dst", false);

    // I2C / Environmental sensors
    i2c_sda_pin           = prefs.getInt("sda", 4);
    i2c_scl_pin           = prefs.getInt("scl", 5);
    i2c_clock_khz         = prefs.getInt("i2c_clk", 100);
    i2c_recovery_errors   = prefs.getInt("i2c_rec_err", 3);
    if (i2c_recovery_errors < 0) i2c_recovery_errors = 0;
    altitude_m            = prefs.getInt("alt", 0);
    temp_offset           = prefs.getFloat("t_offset", 0.0f);
    hum_offset            = prefs.getFloat("h_offset", 0.0f);
    press_offset          = prefs.getFloat("p_offset", 0.0f);
    sensor_read_interval_s = prefs.getInt("sens_int", 5);

    // Wind / Anemometer sensor
    wind_sensor_pin   = prefs.getInt("w_pin", 12);
    wind_radius_mm    = prefs.getInt("w_rad", 80);
    wind_magnets      = prefs.getInt("w_mag", 1);
    wind_factor       = prefs.getFloat("w_fac", 3.0f);
    wind_calibration  = prefs.getFloat("w_cal", 5.42867f);
    wind_debounce_ms  = prefs.getInt("w_deb", 15);
    wind_dir_offset   = prefs.getInt("w_dir_off", 0);
    wind_speed_avg_samples = prefs.getInt("w_spd_avg", 5);
    wind_dir_avg_samples   = prefs.getInt("w_dir_avg", 5);
    wind_speed_interval_s  = prefs.getInt("w_spd_int", 2);
    gust_reset_hour        = prefs.getInt("w_rst_hr", 0);
    wind_gust_kmh          = prefs.getFloat("w_gust", 0.0f);
    temp_min_c             = prefs.getFloat("t_min", 999.0f);
    temp_max_c             = prefs.getFloat("t_max", -999.0f);

    // Lux sensor calibration
    lux_cal_factor    = prefs.getFloat("lux_cal", 1.0f);

    // MQTT
    mqtt_publish_interval_s = prefs.getInt("mqtt_int", 15);
    mqtt_decimals           = prefs.getInt("mqtt_dec", 1);
    prefs.end();

    // Restore rain persistence stats and 60-min history from flash
    restore_rain_persistence();

    weather_set_hostname(hostname);
    
    prefs.begin("weather", false);
    opt_in_crash_dump  = prefs.getBool("crash_opt", true);
    is_reboot_pending  = prefs.getBool("reboot_pending", false);
    if (is_reboot_pending) {
        prefs.putBool("reboot_pending", false);
    }
    prefs.end();
}

static unsigned long last_i2c_recovery_ms = 0;
static uint8_t i2c_consecutive_failures = 0;

// Recovers a locked I2C bus (SDA held LOW by a stalled slave) per NXP AN10216.
// Works on both ESP8266 and ESP32 by clocking SCL until SDA is released, then issuing a STOP.
void recover_i2c_bus(bool reinit_wire) {
    if (reinit_wire) {
#if defined(ESP32)
        Wire.end(); // Release ESP32 hardware I2C peripheral from GPIO matrix before bit-banging
#endif
    }

    // Ensure GPO output latches are 0 (critical for ESP8266 software I2C which assumes GPO=0)
    // and release both lines using open-drain INPUT_PULLUP (never drive HIGH in push-pull mode).
    digitalWrite(i2c_sda_pin, LOW);
    digitalWrite(i2c_scl_pin, LOW);
    pinMode(i2c_sda_pin, INPUT_PULLUP);
    pinMode(i2c_scl_pin, INPUT_PULLUP);
    delayMicroseconds(10);

    bool was_stuck = (digitalRead(i2c_sda_pin) == LOW);
    if (was_stuck) {
        app_log("[I2C] SDA stuck LOW detected. Running bus recovery...");

        // Clock SCL up to 16 times using open-drain (OUTPUT+LOW for low, INPUT_PULLUP for high)
        for (int i = 0; i < 16; i++) {
            digitalWrite(i2c_scl_pin, LOW);
            pinMode(i2c_scl_pin, OUTPUT);
            delayMicroseconds(10);
            pinMode(i2c_scl_pin, INPUT_PULLUP);
            delayMicroseconds(10);
            if (digitalRead(i2c_sda_pin) == HIGH) {
                break;
            }
        }

        // Generate manual STOP condition (SDA LOW -> SCL HIGH -> SDA HIGH) using open-drain
        digitalWrite(i2c_sda_pin, LOW);
        pinMode(i2c_sda_pin, OUTPUT);
        delayMicroseconds(10);
        pinMode(i2c_scl_pin, INPUT_PULLUP);
        delayMicroseconds(10);
        pinMode(i2c_sda_pin, INPUT_PULLUP);
        delayMicroseconds(10);

        if (digitalRead(i2c_sda_pin) == HIGH) {
            app_log("[I2C] Bus recovery succeeded (SDA is HIGH).");
        } else {
            app_log("[I2C] Warning: SDA still LOW after recovery pulses.");
        }
    }

    if (reinit_wire) {
        Wire.begin(i2c_sda_pin, i2c_scl_pin);
        Wire.setClock(i2c_clock_khz * 1000);
        delay(50);

        // Force re-initialization of I2C sensors on the recovered bus
        has_aht20 = false;
        has_bmp280 = false;
        has_ens160 = false;

        Wire.beginTransmission(0x36);
        has_as5600 = (Wire.endTransmission() == 0);

        Wire.beginTransmission(0x23);
        if (Wire.endTransmission() == 0) {
            has_bh1750 = true;
            Wire.beginTransmission(0x23);
            Wire.write(0x10); // Continuous H-resolution mode
            Wire.endTransmission();
        } else {
            has_bh1750 = false;
        }
    }
}

uint16_t read_as5600_raw_angle() {
    Wire.beginTransmission(0x36);
    Wire.write(0x0C); // RAW ANGLE register
    if (Wire.endTransmission() != 0) {
        return 0xFFFF; // Error
    }
    Wire.requestFrom(0x36, 2);
    if (Wire.available() >= 2) {
        uint16_t raw = Wire.read();
        raw <<= 8;
        raw |= Wire.read();
        return raw & 0x0FFF; // 12-bit
    }
    return 0xFFFF;
}

void read_wind_direction() {
    static uint8_t as5600_err_count = 0;
    int err_thresh = (i2c_recovery_errors > 0) ? i2c_recovery_errors : 3;

    if (has_as5600) {
        uint16_t raw = read_as5600_raw_angle();
        if (raw != 0xFFFF) {
            as5600_err_count = 0;
            float deg = (float)raw * 360.0f / 4096.0f;
            float calibrated_deg = deg - wind_dir_offset;
            if (calibrated_deg < 0.0f)   calibrated_deg += 360.0f;
            if (calibrated_deg >= 360.0f) calibrated_deg -= 360.0f;

            // Push into ring buffer
            int n = max(1, min(wind_dir_avg_samples, WIND_AVG_MAX_SAMPLES));
            wind_dir_buf[wind_dir_buf_idx] = calibrated_deg;
            wind_dir_buf_idx = (wind_dir_buf_idx + 1) % n;
            if (wind_dir_buf_count < n) wind_dir_buf_count++;

            // Circular mean to handle 0°/360° wrap-around correctly
            float sin_sum = 0.0f, cos_sum = 0.0f;
            for (int i = 0; i < wind_dir_buf_count; i++) {
                float rad = wind_dir_buf[i] * (3.14159265f / 180.0f);
                sin_sum += sinf(rad);
                cos_sum += cosf(rad);
            }
            float mean_deg = atan2f(sin_sum, cos_sum) * (180.0f / 3.14159265f);
            if (mean_deg < 0.0f) mean_deg += 360.0f;
            wind_dir_deg = mean_deg;

            if (debug_logs_enabled) {
                app_log("[I2C Debug] [AS5600] Raw: %u, Instant: %.1f deg, Avg(%d): %.1f deg",
                        raw, calibrated_deg, wind_dir_buf_count, wind_dir_deg);
            }
        } else {
            as5600_err_count++;
            i2c_consecutive_failures++;
            if (debug_logs_enabled) {
                app_log("[I2C Debug] [AS5600] Discarded - Read failed (%u/%d)", as5600_err_count, err_thresh);
            }
            if (as5600_err_count >= err_thresh) {
                has_as5600 = false;
                as5600_err_count = 0;
                app_log("[AS5600] Repeated read failures. Resetting sensor status...");
            }
        }
    }
}
void read_lux_sensor() {
    static uint8_t bh1750_err_count = 0;
    int err_thresh = (i2c_recovery_errors > 0) ? i2c_recovery_errors : 3;

    if (has_bh1750) {
        Wire.requestFrom(0x23, 2);
        if (Wire.available() >= 2) {
            bh1750_err_count = 0;
            uint16_t raw = Wire.read();
            raw <<= 8;
            raw |= Wire.read();
            float raw_lux = (float)raw / 1.2f;
            if (lux_cal_factor > 0.001f) {
                lux = raw_lux / lux_cal_factor;
            } else {
                lux = raw_lux;
            }
            solar_radiation_wm2 = lux / 126.7f;
            if (debug_logs_enabled) {
                app_log("[I2C Debug] [BH1750] Accepted read - Raw: %u, Lux: %s lx, Solar Rad: %s W/m²", raw, String(lux, 1).c_str(), String(solar_radiation_wm2, 1).c_str());
            }
        } else {
            bh1750_err_count++;
            i2c_consecutive_failures++;
            if (debug_logs_enabled) {
                app_log("[I2C Debug] [BH1750] Discarded - Read failed (%u/%d)", bh1750_err_count, err_thresh);
            }
            if (bh1750_err_count >= err_thresh) {
                has_bh1750 = false;
                bh1750_err_count = 0;
                app_log("[BH1750] Repeated read failures. Resetting sensor status...");
            }
        }
    } else {
        lux = 0.0f;
        solar_radiation_wm2 = 0.0f;
    }
}
void read_environmental_sensors() {
    static uint8_t aht_err_count = 0;
    static uint8_t bmp_err_count = 0;
    int err_thresh = (i2c_recovery_errors > 0) ? i2c_recovery_errors : 3;

    // Recover locked I2C bus if enabled (>0) and SDA is held LOW while idle or active sensors fail repeatedly
    if (i2c_recovery_errors > 0) {
        unsigned long now_ms = millis();
        bool sda_stuck_low = (digitalRead(i2c_sda_pin) == LOW);
        if ((sda_stuck_low || i2c_consecutive_failures >= (uint8_t)i2c_recovery_errors) &&
            (now_ms - last_i2c_recovery_ms >= 30000UL)) {
            last_i2c_recovery_ms = now_ms;
            i2c_consecutive_failures = 0;
            app_log("[I2C] Triggering runtime bus recovery (SDA=%s)...", sda_stuck_low ? "LOW" : "HIGH");
            recover_i2c_bus(true);
        }
    }

    bool any_i2c_ok = false;
    bool aht_read_ok = false;
    bool bmp_read_ok = false;
    float aht_temp_c = 0.0f;
    float aht_hum_pct = 0.0f;
    float bmp_temp_c = 0.0f;
    float bmp_press_hpa = 0.0f;

    // Read & validate AHT20 once per cycle; tolerate transient glitches before resetting has_aht20
    if (has_aht20) {
        sensors_event_t humidity = {0};
        sensors_event_t temp = {0};
        if (aht.getEvent(&humidity, &temp)) {
            if (temp.temperature < -45.0f || temp.temperature > 80.0f || 
                humidity.relative_humidity < 0.0f || humidity.relative_humidity > 100.0f) {
                aht_err_count++;
                i2c_consecutive_failures++;
                if (debug_logs_enabled) {
                    app_log("[I2C Debug] [AHT20] Discarded invalid read (%u/%d) - Temp: %s C, Hum: %s %%", 
                            aht_err_count, err_thresh,
                            String(temp.temperature, 1).c_str(), String(humidity.relative_humidity, 1).c_str());
                }
                if (aht_err_count >= err_thresh) {
                    app_log("[AHT20] Invalid readings (T: %s C, H: %s %%). Resetting sensor status...", 
                            String(temp.temperature, 1).c_str(), String(humidity.relative_humidity, 1).c_str());
                    has_aht20 = false;
                    aht_err_count = 0;
                }
            } else {
                aht_err_count = 0;
                aht_read_ok = true;
                any_i2c_ok = true;
                aht_temp_c = temp.temperature;
                aht_hum_pct = humidity.relative_humidity;
                if (debug_logs_enabled) {
                    app_log("[I2C Debug] [AHT20] Accepted read - Temp: %s C, Hum: %s %%", 
                            String(aht_temp_c, 1).c_str(), String(aht_hum_pct, 1).c_str());
                }
            }
        } else {
            aht_err_count++;
            i2c_consecutive_failures++;
            if (debug_logs_enabled) {
                app_log("[I2C Debug] [AHT20] Discarded - Read event failed (%u/%d)", aht_err_count, err_thresh);
            }
            if (aht_err_count >= err_thresh) {
                app_log("[AHT20] Read event failed. Resetting sensor status...");
                has_aht20 = false;
                aht_err_count = 0;
            }
        }
    }

    // Dynamic initialization of AHT20 if not present
    if (!has_aht20) {
        if (aht.begin()) {
            has_aht20 = true;
            aht_err_count = 0;
            any_i2c_ok = true;
            app_log("AHT20 sensor dynamically initialized successfully.");
        }
    }

    // Read & validate BMP280 once per cycle; discard single-read I2C glitches without dropping to N/A
    if (has_bmp280) {
        float temp = bmp.readTemperature();
        float press = bmp.readPressure() / 100.0f; // Pa to hPa
        if (temp > 80.0f || temp < -40.0f || press < 800.0f || press > 1200.0f) {
            bmp_err_count++;
            i2c_consecutive_failures++;
            if (debug_logs_enabled) {
                app_log("[I2C Debug] [BMP280] Discarded invalid read (%u/%d) - Temp: %s C, Press: %s hPa", 
                        bmp_err_count, err_thresh,
                        String(temp, 1).c_str(), String(press, 1).c_str());
            }
            if (bmp_err_count >= err_thresh) {
                app_log("[BMP280] Invalid readings (T: %s C, P: %s hPa). Resetting sensor status...", 
                        String(temp, 1).c_str(), String(press, 1).c_str());
                has_bmp280 = false;
                bmp_err_count = 0;
            }
        } else {
            bmp_err_count = 0;
            bmp_read_ok = true;
            any_i2c_ok = true;
            bmp_temp_c = temp;
            bmp_press_hpa = press;
            if (debug_logs_enabled) {
                app_log("[I2C Debug] [BMP280] Accepted read - Temp: %s C, Press: %s hPa", 
                        String(bmp_temp_c, 1).c_str(), String(bmp_press_hpa, 1).c_str());
            }
        }
    }

    if (any_i2c_ok) {
        i2c_consecutive_failures = 0;
    }

    // Dynamic initialization of BMP280 if not present
    if (!has_bmp280) {
        if (bmp.begin(0x76) || bmp.begin(0x77)) {
            has_bmp280 = true;
            bmp_err_count = 0;
            app_log("BMP280 sensor dynamically initialized successfully.");
        }
    }

    // Dynamic initialization of AS5600 and BH1750 if missed at boot or reset after errors
    if (!has_as5600) {
        Wire.beginTransmission(0x36);
        if (Wire.endTransmission() == 0) {
            has_as5600 = true;
            app_log("AS5600 wind direction sensor dynamically initialized successfully.");
        }
    }
    if (!has_bh1750) {
        Wire.beginTransmission(0x23);
        if (Wire.endTransmission() == 0) {
            has_bh1750 = true;
            Wire.beginTransmission(0x23);
            Wire.write(0x10); // Continuous H-resolution mode
            Wire.endTransmission();
            app_log("BH1750 lux sensor dynamically initialized successfully.");
        }
    }

    // Update temperature using validated readings (preserve previous value on transient single-read glitch)
    if (bmp_read_ok || (aht_read_ok && !has_bmp280)) {
        float raw_temp = bmp_read_ok ? bmp_temp_c : aht_temp_c;
        temperature_c = raw_temp + temp_offset;
        bool temp_updated = false;
        if (temperature_c < temp_min_c) {
            temp_min_c = temperature_c;
            temp_updated = true;
        }
        if (temperature_c > temp_max_c) {
            temp_max_c = temperature_c;
            temp_updated = true;
        }
        if (temp_updated) {
            prefs.begin("weather", false);
            prefs.putFloat("t_min", temp_min_c);
            prefs.putFloat("t_max", temp_max_c);
            prefs.end();
        }
    } else if (!has_aht20 && !has_bmp280) {
        temperature_c = 0.0f;
    }

    // Update humidity using validated AHT20 reading
    if (aht_read_ok) {
        humidity_pct = aht_hum_pct + hum_offset;
        if (humidity_pct < 0.0f) humidity_pct = 0.0f;
        if (humidity_pct > 100.0f) humidity_pct = 100.0f;
    } else if (!has_aht20) {
        humidity_pct = 0.0f;
    }

    // Update pressure using validated BMP280 reading
    if (bmp_read_ok) {
        if (altitude_m > 0) {
            // NOAA sea level pressure formula
            pressure_hpa = bmp_press_hpa * pow(1.0f - (0.0065f * altitude_m) / (temperature_c + 0.0065f * altitude_m + 273.15f), -5.257f);
        } else {
            pressure_hpa = bmp_press_hpa;
        }
        pressure_hpa += press_offset;
    } else if (!has_bmp280) {
        pressure_hpa = 0.0f;
    }

    // Dynamic initialization of ENS160 if it wasn't ready at boot
    if (!has_ens160) {
        ens160.begin(&Wire, 0x53);
        if (ens160.init()) {
            has_ens160 = true;
            ens160.startStandardMeasure();
            app_log("ENS160 gas sensor dynamically initialized at 0x53.");
        } else {
            ens160.begin(&Wire, 0x52);
            if (ens160.init()) {
                has_ens160 = true;
                ens160.startStandardMeasure();
                app_log("ENS160 gas sensor dynamically initialized at 0x52.");
            }
        }
    }

    // Read ENS160 if present
    if (has_ens160) {
        // Write compensation only when temp or humidity changes noticeably (prevents constant I2C compensation writes)
        static float last_comp_t = -999.0f;
        static float last_comp_h = -999.0f;
        if (has_aht20 || has_bmp280) {
            float comp_h = has_aht20 ? humidity_pct : 50.0f;
            if (fabs(temperature_c - last_comp_t) >= 0.2f || fabs(comp_h - last_comp_h) >= 1.0f) {
                uint16_t t_comp = Ens16x_CalcTempInFromCelsius(temperature_c);
                uint16_t h_comp = Ens16x_CalcRhIn(comp_h);
                ens160.writeCompensation(t_comp, h_comp);
                last_comp_t = temperature_c;
                last_comp_h = comp_h;
            }
        }
        
        ens160.update();
        uint16_t raw_tvoc = ens160.getTvoc();
        uint16_t raw_eco2 = ens160.getEco2();
        uint8_t  raw_aqi  = (uint8_t)ens160.getAirQualityIndex_UBA();

        if (raw_aqi >= 1 && raw_aqi <= 5) {
            ens160_tvoc = raw_tvoc;
            ens160_eco2 = raw_eco2;
            ens160_aqi  = raw_aqi;
        }

        if (debug_logs_enabled) {
            app_log("[I2C Debug] [ENS160] Library update read - TVOC: %u ppb, eCO2: %u ppm, AQI: %d", 
                    raw_tvoc, raw_eco2, raw_aqi);
        }
    } else {
        ens160_tvoc = 0;
        ens160_eco2 = 0;
        ens160_aqi = 0;
    }

    // Read AS5600 wind direction
    read_wind_direction();

    // Read BH1750 ambient light
    read_lux_sensor();
}

void setup() {
    

    // Configure onboard blue LED (active-LOW on ESP8266, active-HIGH on ESP32)
    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, WEATHER_LED_OFF); // Start OFF
    start_led_fast_blink(); // Fast flash indicating boot/connecting

    Serial.begin(115200);
    delay(500);
    
    app_log("=== SMART WEATHER STATION BOOT ===");
    app_log("[System] CPU Frequency: %d MHz", weather_cpu_frequency_mhz());
    app_log("[System] Reset Reason: %s", weather_reset_reason().c_str());
    app_log("[System] Reset Info: %s", weather_reset_info().c_str());
#if !defined(ESP32)
    if (SaveCrash.count() > 0) {
        app_log("[System] Crash dumps saved in memory: %d", SaveCrash.count());
    }
#endif
    
    load_settings();
    app_log("[System] Device UUID: %s", get_ping_device_id().c_str());

    // Recover I2C bus if enabled (>0) in case a sensor was holding SDA LOW before reset, then initialize Wire
    if (i2c_recovery_errors > 0) {
        recover_i2c_bus(false);
    }
    Wire.begin(i2c_sda_pin, i2c_scl_pin);
    Wire.setClock(i2c_clock_khz * 1000);
    delay(150); // Give I2C devices time to power on and stabilize
    
    if (aht.begin()) {
        has_aht20 = true;
        app_log("AHT20 sensor initialized successfully.");
    } else {
        app_log("AHT20 sensor not found!");
    }

    if (bmp.begin(0x76) || bmp.begin(0x77)) {
        has_bmp280 = true;
        app_log("BMP280 sensor initialized successfully.");
    } else {
        app_log("BMP280 sensor not found!");
    }

    // Initialize ENS160 gas sensor (giving it a short delay to boot)
    delay(200);
    ens160.begin(&Wire, 0x53);
    if (ens160.init()) {
        has_ens160 = true;
        ens160.startStandardMeasure();
        app_log("ENS160 gas sensor initialized successfully at 0x53.");
    } else {
        ens160.begin(&Wire, 0x52);
        if (ens160.init()) {
            has_ens160 = true;
            ens160.startStandardMeasure();
            app_log("ENS160 gas sensor initialized successfully at 0x52.");
        } else {
            app_log("ENS160 gas sensor not found at boot (will retry in loop).");
        }
    }

    // Initialize AS5600 wind vane sensor
    Wire.beginTransmission(0x36);
    if (Wire.endTransmission() == 0) {
        has_as5600 = true;
        app_log("AS5600 wind direction sensor initialized successfully.");
    } else {
        app_log("AS5600 sensor not found!");
    }

    // Initialize BH1750 lux sensor
    Wire.beginTransmission(0x23);
    if (Wire.endTransmission() == 0) {
        has_bh1750 = true;
        // Start continuous H-resolution mode (1 lx resolution)
        Wire.beginTransmission(0x23);
        Wire.write(0x10);
        Wire.endTransmission();
        app_log("BH1750 lux sensor initialized successfully.");
        delay(200); // Wait for the first measurement to complete
    } else {
        app_log("BH1750 sensor not found!");
    }

    read_environmental_sensors();
    
    // Setup rain sensor hardware interrupt
    attach_sensor_interrupt();

    // Setup wind sensor hardware interrupt
#if defined(ESP32)
    weather_attach_falling_isr(wind_sensor_pin, wind_sensor_isr);
#else
    pinMode(wind_sensor_pin, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(wind_sensor_pin), wind_sensor_isr, FALLING);
#endif
    app_log("Wind sensor interrupt configured on GPIO %d", wind_sensor_pin);

    // Setup FLASH button (GPIO 0) for 10-second hold factory reset
    pinMode(0, INPUT_PULLUP);

    // Configure WiFi radio settings for maximum reliability during association
    WiFi.persistent(true);
    weather_disable_wifi_sleep(); // Disable modem sleep to avoid dropped 4-way handshake packets

    // Register WiFi event handlers for precise SDK diagnostic logs on both ESP32 and ESP8266
#if defined(ESP32)
    WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
        switch (event) {
            case ARDUINO_EVENT_WIFI_STA_CONNECTED: {
                char ssid_buf[33] = {0};
                size_t len = info.wifi_sta_connected.ssid_len;
                if (len > 32) len = 32;
                memcpy(ssid_buf, info.wifi_sta_connected.ssid, len);
                const uint8_t* b = info.wifi_sta_connected.bssid;
                app_log("[WiFi EVENT] Associated with SSID: '%s' | BSSID: %02X:%02X:%02X:%02X:%02X:%02X | Channel: %d",
                        ssid_buf, b[0], b[1], b[2], b[3], b[4], b[5],
                        info.wifi_sta_connected.channel);
                break;
            }
            case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
                char ssid_buf[33] = {0};
                size_t len = info.wifi_sta_disconnected.ssid_len;
                if (len > 32) len = 32;
                memcpy(ssid_buf, info.wifi_sta_disconnected.ssid, len);
                uint8_t reason = info.wifi_sta_disconnected.reason;
                app_log("[WiFi EVENT DIAGNOSTIC] Disconnected from SSID: '%s' | Reason Code: %d (%s)",
                        ssid_buf, (int)reason, get_wifi_disconnection_reason_str(reason));
                
                // Immediately trigger all-channel rescan and reconnect on AP channel-hopping / beacon timeout
                if (wifi_ssid.length() > 0 && (reason == 200 || reason == 202 || reason == 201 || reason == 8)) {
                    WiFi.disconnect(false, false);
                    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
                    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
                    WiFi.begin(wifi_ssid.c_str(), wifi_pass.c_str());
                }
                break;
            }
            case ARDUINO_EVENT_WIFI_STA_GOT_IP: {
                IPAddress ip(info.got_ip.ip_info.ip.addr);
                IPAddress mask(info.got_ip.ip_info.netmask.addr);
                IPAddress gw(info.got_ip.ip_info.gw.addr);
                app_log("[WiFi EVENT] Got IP: %s | Subnet: %s | Gateway: %s",
                        ip.toString().c_str(), mask.toString().c_str(), gw.toString().c_str());
                break;
            }
            default:
                break;
        }
    });
#else
    onStationConnectedHandler = WiFi.onStationModeConnected([](const WiFiEventStationModeConnected& evt) {
        weather_disable_wifi_sleep(); // Enforce WIFI_NONE_SLEEP immediately upon association to prevent beacon drops
        app_log("[WiFi EVENT] Associated with SSID: '%s' | BSSID: %02X:%02X:%02X:%02X:%02X:%02X | Channel: %d",
                evt.ssid.c_str(),
                evt.bssid[0], evt.bssid[1], evt.bssid[2],
                evt.bssid[3], evt.bssid[4], evt.bssid[5],
                evt.channel);
    });

    onStationDisconnectedHandler = WiFi.onStationModeDisconnected([](const WiFiEventStationModeDisconnected& evt) {
        app_log("[WiFi EVENT DIAGNOSTIC] Disconnected from SSID: '%s' | Reason Code: %d (%s)",
                evt.ssid.c_str(),
                (int)evt.reason,
                get_wifi_disconnection_reason_str(evt.reason));
    });

    onStationGotIPHandler = WiFi.onStationModeGotIP([](const WiFiEventStationModeGotIP& evt) {
        app_log("[WiFi EVENT] Got IP: %s | Subnet: %s | Gateway: %s",
                evt.ip.toString().c_str(),
                evt.mask.toString().c_str(),
                evt.gw.toString().c_str());
    });
#endif

    // Ensure hostname is set in SDK before station mode initialization
#if !defined(ESP32)
    wifi_station_set_hostname(hostname.c_str());
#endif
    weather_set_hostname(hostname);
    WiFi.persistent(true);
    WiFi.mode(WIFI_STA);
    weather_disable_wifi_sleep(); // Essential for FRITZ!Box 4-way handshake
#if defined(ESP32)
    // Scan all 2.4GHz channels and pick the strongest AP (prevents channel-lock on Mesh/auto-channel routers)
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
#endif
    WiFi.setAutoReconnect(true);

    bool direct_connected = false;

    // Attempt direct connection only if saved wifi_ssid exists
    if (wifi_ssid.length() > 0) {
        IPAddress target_ip, target_gw, target_nm, target_dns1, target_dns2;
        bool has_static_config = target_ip.fromString(wifi_ip) && 
                                 target_gw.fromString(wifi_gw) && 
                                 target_nm.fromString(wifi_nm);
        if (!target_dns1.fromString(dns_primary) || target_dns1 == IPAddress(0, 0, 0, 0)) {
            target_dns1 = target_gw;
        }
        if (!target_dns2.fromString(dns_secondary) || target_dns2 == IPAddress(0, 0, 0, 0)) {
            target_dns2 = IPAddress(1, 1, 1, 1);
        }

        if (use_dhcp || !has_static_config) {
            app_log("[WiFi] Mode: DHCP (Automatic IP)");
            WiFi.disconnect(true);
            delay(100);
#if !defined(ESP32)
            wifi_station_dhcpc_stop();
            wifi_station_dhcpc_start();
#endif
        } else {
            app_log("[WiFi] Mode: Static IP (%s) | DNS1: %s | DNS2: %s", 
                    wifi_ip.c_str(), target_dns1.toString().c_str(), target_dns2.toString().c_str());
            WiFi.config(target_ip, target_gw, target_nm, target_dns1, target_dns2);
        }

#if defined(ESP32)
        WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
        WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
#endif
        WiFi.setAutoReconnect(true);
        WiFi.begin(wifi_ssid.c_str(), wifi_pass.c_str());
        weather_disable_wifi_sleep(); // Prevent ESP8266 WiFi.begin() from reverting to MODEM_SLEEP
        WiFi.setAutoReconnect(true);
        app_log("[WiFi] Connecting to '%s'...", wifi_ssid.c_str());

        unsigned long wifi_start = millis();
        while (millis() - wifi_start < 15000) {
            if (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
                direct_connected = true;
                break;
            }
            delay(250);
        }
    }

    if (direct_connected) {
        set_led_connected();
        app_log("[WiFi SUCCESS] Connected to '%s'! IP: %s | Channel: %d | RSSI: %d dBm",
                WiFi.SSID().c_str(),
                WiFi.localIP().toString().c_str(),
                WiFi.channel(),
                WiFi.RSSI());
    } else {
        app_log("[WiFi] Starting WiFi autoconnect portal '%s_Setup'...", hostname.c_str());
        
        WiFiManager wm;
        wm.setDebugOutput(true);
        wm.setCleanConnect(true);
        wm.setWiFiAutoReconnect(true);
        wm.setHostname(hostname.c_str());
        wm.setConfigPortalTimeout(180);

        WiFiManagerParameter custom_header("<h3>Static IP parameter (Required if you have issue whit DHCP)</h3>");
        // inputmode="decimal" triggers numeric keypad with decimal point on iOS/Android
        WiFiManagerParameter custom_ip("ip", "Static IP", wifi_ip.c_str(), 16, "inputmode=\"decimal\" pattern=\"[0-9.]*\" placeholder=\"es. 192.168.1.100\"");
        WiFiManagerParameter custom_gw("gw", "Gateway (Router)", wifi_gw.c_str(), 16, "inputmode=\"decimal\" pattern=\"[0-9.]*\" placeholder=\"es. 192.168.1.1\"");
        WiFiManagerParameter custom_nm("nm", "Subnet Mask", wifi_nm.c_str(), 16, "inputmode=\"decimal\" pattern=\"[0-9.]*\" placeholder=\"es. 255.255.255.0\"");
        WiFiManagerParameter custom_dns("dns", "DNS", dns_primary.c_str(), 16, "inputmode=\"decimal\" pattern=\"[0-9.]*\" placeholder=\"es. 8.8.8.8\"");

        wm.addParameter(&custom_header);
        wm.addParameter(&custom_ip);
        wm.addParameter(&custom_gw);
        wm.addParameter(&custom_nm);
        wm.addParameter(&custom_dns);

        wm.setAPCallback([](WiFiManager *myWiFiManager) {
            app_log("[WiFi] Config portal activated! AP SSID: '%s', AP IP: %s",
                    myWiFiManager->getConfigPortalSSID().c_str(),
                    WiFi.softAPIP().toString().c_str());
        });

        wm.setSaveParamsCallback([&custom_ip, &custom_gw, &custom_nm, &custom_dns]() {
            app_log("[WiFi] Network parameters saved from WiFiManager portal!");
            prefs.begin("weather", false);
            if (strlen(custom_ip.getValue()) > 0 && strlen(custom_gw.getValue()) > 0) {
                prefs.putBool("dhcp", false);
                prefs.putString("ip", custom_ip.getValue());
                prefs.putString("gw", custom_gw.getValue());
                wifi_ip = custom_ip.getValue();
                wifi_gw = custom_gw.getValue();
            }
            if (strlen(custom_nm.getValue()) > 0) {
                prefs.putString("nm", custom_nm.getValue());
                wifi_nm = custom_nm.getValue();
            }
            if (strlen(custom_dns.getValue()) > 0) {
                prefs.putString("dns_p", custom_dns.getValue());
                dns_primary = custom_dns.getValue();
            }
            prefs.end();
        });

        String ap_name = hostname + "_Setup";
        if (!wm.autoConnect(ap_name.c_str())) {
            app_log("[WiFi ERROR] WiFiManager portal timed out. Restarting ESP in 5 seconds...");
            delay(5000);
            ESP.restart();
        }

        // Save newly connected WiFi credentials
        prefs.begin("weather", false);
        prefs.putString("wifi_ssid", WiFi.SSID());
        prefs.putString("wifi_pass", WiFi.psk());
        prefs.end();

        set_led_connected();
        app_log("[WiFi SUCCESS] Connected via WiFiManager! Restarting cleanly to finalize network routing...");
        delay(1000);
        ESP.restart();
    }
    

    apply_time_zone_config();

    // Initialize systems
    setup_web_server();
    setup_mqtt();
    setup_weather_services();

    last_minute_update = millis();
    app_log("Initialization completed successfully!");
}

void loop() {
    // Check 10-second FLASH button press for Factory Reset (Flash Erase & Restart)
    static unsigned long flash_button_press_start = 0;
    if (digitalRead(0) == LOW) { // FLASH button pressed (GPIO 0 connected to GND)
        if (flash_button_press_start == 0) {
            flash_button_press_start = millis();
            app_log("[Button] FLASH button pressed. Hold for 10 seconds to factory reset...");
        } else if (millis() - flash_button_press_start >= 10000) {
            app_log("[FACTORY RESET] FLASH button held for 10 seconds! Erasing flash preferences and restarting...");
            
            // Rapid visual LED feedback (Fast Blink for 2 seconds)
            for (int i = 0; i < 20; i++) {
                digitalWrite(LED_PIN, WEATHER_LED_ON);  // ON
                delay(50);
                digitalWrite(LED_PIN, WEATHER_LED_OFF); // OFF
                delay(50);
            }

            // Clear NVS preferences (erases WiFi SSID/Pass, IP config, all saved settings)
            prefs.begin("weather", false);
            prefs.clear();
            prefs.end();

            WiFi.disconnect(true);
            delay(500);
            ESP.restart();
        }
    } else {
        flash_button_press_start = 0; // Reset timer when button is released
    }

    // Check and send crash dump and boot/reboot cloud ping once Wi-Fi is connected
    static bool crash_checked = false;
    static bool ping_boot_sent = false;
    static unsigned long wifi_ready_time = 0;
    static unsigned long last_ping_boot_attempt = 0;

    if (WiFi.status() == WL_CONNECTED) {
        if (wifi_ready_time == 0) {
            wifi_ready_time = millis();
        }

        // 1. Check/send crash dump 5 seconds after Wi-Fi connection is established
        if (!crash_checked && (millis() - wifi_ready_time > 5000UL)) {
            crash_checked = true;
            check_and_send_crash_dump();
        }

        // 2. Send boot/reboot ping 8 seconds after Wi-Fi connection (retries every 20s if failed; does not require MQTT)
        if (!ping_boot_sent && (millis() - wifi_ready_time > 8000UL)) {
            if (last_ping_boot_attempt == 0 || millis() - last_ping_boot_attempt >= 20000UL) {
                last_ping_boot_attempt = millis();
                if (send_cloud_ping(is_reboot_pending ? "reboot" : "boot")) {
                    ping_boot_sent = true;
                }
            }
        }
    }

    // Daily alive ping
    static unsigned long last_alive_sent = 0;
    if (WiFi.status() == WL_CONNECTED) {
        if (last_alive_sent == 0) {
            last_alive_sent = millis();
        } else if (millis() - last_alive_sent >= 86400000UL) {
            last_alive_sent = millis();
            send_cloud_ping("alive");
        }
    }

    // Manage LED state and non-blocking Wi-Fi auto-reconnect watchdog (handles AP channel hops & mesh roaming)
    static bool last_wifi_connected = false;
    static unsigned long wifi_disconnected_since = 0;
    static unsigned long last_wifi_reconnect_try = 0;
    bool current_wifi_connected = (WiFi.status() == WL_CONNECTED);
    if (current_wifi_connected != last_wifi_connected) {
        last_wifi_connected = current_wifi_connected;
        if (current_wifi_connected) {
            set_led_connected();
            wifi_disconnected_since = 0;
        } else {
            start_led_fast_blink();
            wifi_disconnected_since = millis();
            last_wifi_reconnect_try = millis();
        }
    }

    if (!current_wifi_connected && wifi_ssid.length() > 0) {
        unsigned long now_ms = millis();
        if (wifi_disconnected_since == 0) {
            wifi_disconnected_since = now_ms;
            last_wifi_reconnect_try = now_ms;
        } else if (now_ms - last_wifi_reconnect_try >= 8000UL) {
            last_wifi_reconnect_try = now_ms;
            unsigned long down_sec = (now_ms - wifi_disconnected_since) / 1000UL;
            app_log("[WiFi WATCHDOG] Disconnected for %lu s. Triggering all-channel reconnect to '%s'...",
                    down_sec, wifi_ssid.c_str());
#if defined(ESP32)
            WiFi.disconnect(false, false);
            WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
            WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
            WiFi.setAutoReconnect(true);
            WiFi.begin(wifi_ssid.c_str(), wifi_pass.c_str());
#else
            // On ESP8266, SDK auto-reconnect handles channel roaming automatically.
            // Only force an SDK reconnect cycle if disconnected for more than 30 seconds.
            if (down_sec >= 30) {
                WiFi.reconnect();
            }
#endif
        }
    }

    // Process client requests
    handle_web_server();
    
    // Handle MQTT loop and reconnects
    handle_mqtt();

    // 1. Check if the interrupt detected new tips
    uint32_t current_tips = total_bucket_tips;
    if (current_tips > last_processed_tips) {
        uint32_t diff = current_tips - last_processed_tips;
        
        // Add tips to the current minute slot
        rain_history[current_minute_index] += diff;
        last_processed_tips = current_tips;
        total_rain_mm = current_tips * rain_calibration;

        // Recalculate rain totals immediately
        recalculate_rolling_rain();

        // Persist rain data to flash
        save_rain_persistence();

        app_log("[Rain] Tip detected! Incremented by %u, Total tips: %u, Total rain: %s mm", diff, current_tips, String(total_rain_mm, 2).c_str());
    }

    // 2. Manage 1-minute sliding window updates
    unsigned long now_ms = millis();
    if (now_ms - last_minute_update >= 60000) {
        // Correct for possible drift (instead of resetting to now_ms)
        last_minute_update += 60000;

        // Advance sliding window minute pointer
        current_minute_index = (current_minute_index + 1) % HISTORY_MINUTES;
        
        // Clear the bin we just landed on (the oldest bin from 24h ago)
        rain_history[current_minute_index] = 0;

        // Reset daily wind gust and min/max temperature at configured hour (NTP time or 1440-minute rollover)
        time_t now_t = time(nullptr);
        struct tm timeinfo;
        if (localtime_r(&now_t, &timeinfo) && timeinfo.tm_year > 120) {
            static int last_reset_day = -1;
            if (timeinfo.tm_mday != last_reset_day && timeinfo.tm_hour == gust_reset_hour && timeinfo.tm_min == 0) {
                last_reset_day = timeinfo.tm_mday;
                day_start_tips = total_bucket_tips;
                rain_day_key = timeinfo.tm_mday;
                reset_wind_gust();
                reset_daily_temp_min_max();
            }
        } else {
            if (current_minute_index == 0) {
                day_start_tips = total_bucket_tips;
                reset_wind_gust();
                reset_daily_temp_min_max();
            }
        }

        // Recalculate rain statistics and save state to flash
        recalculate_rolling_rain();
        save_rain_persistence();
        
        app_log("[System] Minute ticked. History index: %d | Hourly rain: %s mm | 24h rain: %s mm", 
                current_minute_index, String(rolling_rain_hour, 2).c_str(), String(rolling_rain_day, 2).c_str());
    }

    // 3. Periodic MQTT Telemetry
    static unsigned long last_mqtt_publish = 0;
    if (millis() - last_mqtt_publish >= (unsigned long)mqtt_publish_interval_s * 1000) {
        last_mqtt_publish = millis();
        if (WiFi.status() == WL_CONNECTED) {
            publish_weather_data();
        }
    }

    // 4. Wind speed: own timer, independent of I2C sensor read interval
    static unsigned long last_wind_speed_read = 0;
    if (millis() - last_wind_speed_read >= (unsigned long)wind_speed_interval_s * 1000) {
        unsigned long wind_elapsed_ms = millis() - last_wind_speed_read;
        last_wind_speed_read = millis();

        noInterrupts();
        uint32_t pulses = wind_pulse_count;
        wind_pulse_count = 0;
        interrupts();

        float elapsed_s = (float)wind_elapsed_ms / 1000.0f;
        if (elapsed_s <= 0.05f) elapsed_s = (float)wind_speed_interval_s;
        float hz = (float)pulses / elapsed_s;
        float instant_speed = hz * wind_calibration;
        record_weather_service_wind_sample(instant_speed);

        // Push into speed ring buffer and compute rolling average
        int n = max(1, min(wind_speed_avg_samples, WIND_AVG_MAX_SAMPLES));
        wind_speed_buf[wind_speed_buf_idx] = instant_speed;
        wind_speed_buf_idx = (wind_speed_buf_idx + 1) % n;
        if (wind_speed_buf_count < n) wind_speed_buf_count++;

        float speed_sum = 0.0f;
        for (int i = 0; i < wind_speed_buf_count; i++) speed_sum += wind_speed_buf[i];
        wind_speed_kmh = speed_sum / wind_speed_buf_count;

        // Update daily gust using instantaneous speed (not averaged)
        if (instant_speed > wind_gust_kmh) {
            wind_gust_kmh = instant_speed;
            prefs.begin("weather", false);
            prefs.putFloat("w_gust", wind_gust_kmh);
            prefs.end();
        }
    }

    // 5. Periodic I2C environmental sensor readings (temperature, humidity, pressure, gas, lux, wind direction)
    static unsigned long last_sensor_read = 0;
    if (millis() - last_sensor_read >= (unsigned long)sensor_read_interval_s * 1000) {
        last_sensor_read = millis();
        read_environmental_sensors();
    }

    // External services consume the fully updated observation snapshot.
    handle_weather_services();

#if !defined(ESP32)
    ESP.wdtFeed(); // Feed ESP8266 software watchdog at end of each loop
#endif
    delay(10); // Small delay to yield to background tasks
}

void reset_ens160_baseline() {
    uint8_t addr = 0x53;
    Wire.beginTransmission(0x53);
    if (Wire.endTransmission() != 0) {
        addr = 0x52;
    }
    
    // 1. Put ENS160 in IDLE mode (0x01)
    Wire.beginTransmission(addr);
    Wire.write(0x10); // OPMODE register
    Wire.write(0x01); // IDLE mode
    Wire.endTransmission();
    delay(20);
    
    // 2. Issue CLEAR BASELINE command (0xCC) to COMMAND register (0x12)
    Wire.beginTransmission(addr);
    Wire.write(0x12); // COMMAND register
    Wire.write(0xCC); // Clear Baseline
    Wire.endTransmission();
    delay(50);
    
    // 3. Issue Soft Reset command (0xF0) to COMMAND register (0x12)
    Wire.beginTransmission(addr);
    Wire.write(0x12); // COMMAND register
    Wire.write(0xF0); // Soft Reset
    Wire.endTransmission();
    delay(100);
    
    // 4. Set OPMODE register (0x10) to Standard Operation (0x02)
    Wire.beginTransmission(addr);
    Wire.write(0x10); // OPMODE register
    Wire.write(0x02); // Standard mode
    Wire.endTransmission();
    delay(50);
    
    // Re-initialize library driver
    ens160.begin(&Wire, addr);
    if (ens160.init()) {
        has_ens160 = true;
        ens160.startStandardMeasure();
    }
    
    // Reset global measurement variables immediately to clean air baseline
    ens160_tvoc = 0;
    ens160_eco2 = 400;
    ens160_aqi  = 1;
    
    app_log("[ENS160] Complete Hardware Baseline Wipe (0xCC + 0xF0) executed on 0x%02X.", addr);
}

void get_ens160_resistances(uint32_t& rs0, uint32_t& rs1, uint32_t& rs2, uint32_t& rs3) {
    if (has_ens160) {
        ens160.update();
        rs0 = ens160.getRs0();
        rs1 = ens160.getRs1();
        rs2 = ens160.getRs2();
        rs3 = ens160.getRs3();
    } else {
        rs0 = rs1 = rs2 = rs3 = 0;
    }
}
