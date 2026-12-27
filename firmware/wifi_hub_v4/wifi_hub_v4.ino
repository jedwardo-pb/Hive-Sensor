// Hive-Sensor WiFi gateway hub — Heltec WiFi LoRa 32 V4 (ESP32-S3 + SX1262, 915 MHz).
// V4 PORT of wifi_hub_v3.ino (2026-12-26): identical except onboard LED = GPIO45 (not 35),
// and build FQBN heltec_wifi_lora_32_V4:CDCOnBoot=cdc (16MB, native USB-CDC = /dev/ttyACM*).
// SX1262 (8/9/10/11/12/13/14), OLED (SDA17/SCL18/RST21), Vext36, battery (GPIO37/GPIO1 x4.9)
// are the same as the V3 per the Heltec core variant. OLED/banner say "Hive WiFi Hub".
//
// Runs the same WiFi gateway role: hears sensors directly, ACKs over LoRa, relays to the
// whole job that used to take a yard hub + a USB-tethered server hub: it hears the sensors
// directly over LoRa, ACKs them over LoRa so they stop retrying, and relays every reading
// to the logger computer over WiFi/TCP instead of a USB cable. It also still accepts
// readings forwarded by the solar yard hubs, so the existing mesh keeps working.
//
// Transport to the logger: a raw TCP connection to monitor/hub_bridge.py on the logger computer.
// hub_bridge is a transparent byte pipe to a PTY the logger reads, so the full serial
// protocol (SYNC clock handshake, ROLE, PKT/HUB, PING) works exactly as over USB.
//
// Lines it sends to the logger (over TCP):
//   PKT,<sensor id>,<seq>,<temp C>,<humidity %>,<rssi dBm>,<snr dB>,<uptime ms>,<battery mV>,<age s>,<collecting hub>,<audio>
//   HUB,<hub id>,<seq>,<battery mV>,<uptime s>,<collected>,<delivered>,<queued>,<dropped>,<hops>,<rssi>,<snr>,<uptime ms>
//   SYNC,<uptime ms>          (reply to the logger's "SYNC")
//   ROLE,<PRIMARY|BACKUP>     (reply to "ROLE[,<role>]"; also at connect)
// Lines it reads from the logger: SYNC, ROLE[,PRIMARY|BACKUP], PING,<hub id>,<ping id>
//
// USB serial is for setup + diagnostics only (the logger feed is over WiFi):
//   WIFI,<ssid>,<password>    join WiFi (password may contain commas); stored in NVS
//   HOST,<ip>,<port>          logger (hub_bridge) address; stored in NVS
//   WIFI?  /  STATUS          print WiFi + logger-link status
//   OTAPASS,<password>        set the OTA password (recommended)
//   WIFIOFF                   forget WiFi (board keeps running LoRa, just can't relay)
//   SYNC                      bench: reply SYNC,<uptime> on USB
//   #...                      diagnostics (also mirrors each logger line as "# >> ...")
//
// Build: arduino-cli compile --fqbn Heltec-esp32:esp32:heltec_wifi_lora_32_V3
//   (default USB CDC off, so Serial is the CP2102 UART on /dev/ttyUSB0 for setup/diagnostics)
// Libraries: RadioLib 7.7.1, Adafruit SSD1306 + Adafruit GFX (OLED).
//
// Display (this variant): large "Hubs: N" and "Sens: N" live counts — other hubs heard and
// sensors serviced within SERVICING_WINDOW_MS — with a small rotating sensor/link line below.

#include <Wire.h>
#include <SPI.h>
#include <RadioLib.h>
#include <esp_timer.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <Preferences.h>
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <time.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ---- LoRa settings: must match the sensors and the rest of the hubs ----
#define LORA_FREQUENCY_MHZ 915.0
#define LORA_BANDWIDTH_KHZ 125.0
#define LORA_SPREADING_FACTOR 9
#define LORA_CODING_RATE 7          // 4/7
#define LORA_SYNC_WORD 0x12
#define LORA_POWER_DBM 22
#define LORA_PREAMBLE_SYMBOLS 8
#define ACK_SUPPRESS_MS 10000       // one ACK per reading per 10 s, however many copies arrive
#define BACKUP_ACK_DELAY_MS 2500    // if ever run as backup: wait for the primary's ACK

// ---- Receiver self-heal (keep the SX1262 from silently going deaf after a TX) ----
#define RX_REARM_MS (5UL * 60 * 1000)
#define RX_DEAF_MS  (45UL * 60 * 1000)

// ---- Heltec WiFi LoRa 32 V3 SX1262 wiring (same as the Stick Lite V3) ----
#define LORA_CS 8
#define LORA_SCK 9
#define LORA_MOSI 10
#define LORA_MISO 11
#define LORA_RST 12
#define LORA_BUSY 13
#define LORA_DIO1 14

// ---- Heltec WiFi LoRa 32 V3 OLED (SSD1306 128x64) ----
#define OLED_SDA 17
#define OLED_SCL 18
#define OLED_RST 21
#define OLED_VEXT 36                // drives OLED power; active LOW
#define OLED_ADDR 0x3C

// ---- Onboard LED ----
#define LED_PIN 45          // V4 port: onboard LED is GPIO45 on the WiFi LoRa 32 V4 (GPIO35 on V3)

// ---- Battery sense (Heltec V3): GPIO37 switches a 390k/100k divider into GPIO1 ----
#define VBAT_ADC_PIN 1
#define VBAT_CTRL_PIN 37
#define VBAT_MULTIPLIER 4.9

// ---- Logger relay (WiFi/TCP) ----
#define WIFI_RETRY_MS 15000UL
#define LOGGER_RETRY_MS 5000UL      // between TCP (re)connect attempts
#define LOGGER_CONNECT_TIMEOUT_MS 4000
#define RELAY_BUF_LINES 48          // readings buffered while the link is down
#define RELAY_LINE_LEN 180
#define SELF_STATUS_FIRST_MS 15000UL
#define SELF_STATUS_INTERVAL_MS (5UL * 60 * 1000)   // our own HUB status to the dashboard

// ---- Midday sensor-sync AP (v3.0): time + config + OTA for the sensors ----
// The STA relay stays up 24/7; only the SoftAP + sensor HTTP endpoints are
// windowed around local noon, matching the sensors' sync window (which is
// 12:00..13:00 + clock drift). Admin endpoints stay reachable on the LAN side.
#define SYNC_AP_SSID       "HIVE-SYNC"
// Choose your own password (8 to 63 characters). It must be the same in the sensors
// (firmware/hive_sensor_fw/config.h) and in every WiFi hub. It won't build until you set one,
// because anyone who knows it can send the sensors new firmware.
#ifndef SYNC_AP_PASS
#define SYNC_AP_PASS       ""
#endif
static_assert(sizeof(SYNC_AP_PASS) > 8, "Set SYNC_AP_PASS: your own password, 8 characters or more");
#define SYNC_AP_OPEN_MIN   (11 * 60)              // bring the AP up at 11:00 local
#define SYNC_AP_CLOSE_MIN  (13 * 60 + 30)         // drop it at 13:30 local
#define NTP_SERVER1        "pool.ntp.org"
#define NTP_SERVER2        "time.nist.gov"
#define TZ_POSIX           "CST6CDT,M3.2.0,M11.1.0"  // US Central w/ DST
#define FW_STAGE_PATH      "/staged.bin"           // one staged image per hub (LittleFS)

// ---- Display ----
#define SERVICING_WINDOW_MS (2UL * 3600 * 1000)     // a sensor counts as "serviced" if heard within 2 h
#define SENSOR_SLOTS 16
#define ROWS_PER_PAGE 4
#define PAGE_DWELL_MS 3000

SX1262 radio = new Module(LORA_CS, LORA_DIO1, LORA_RST, LORA_BUSY);
Adafruit_SSD1306 display(128, 64, &Wire, OLED_RST);
bool displayOk = false;

char hubId[20];                     // "HR-<MAC>"
Preferences prefs;

// ---- WiFi / logger link state ----
bool wifiConfigured = false;
bool otaStarted = false;
uint32_t nextWifiRetryMs = 0;
String wifiSsid, wifiPass, otaPass;
String loggerHost;
uint16_t loggerPort = 9458;
WiFiClient logger;
uint32_t nextLoggerTryMs = 0;
String loggerLine;                  // inbound line buffer from the logger

// outbound relay ring buffer (lines waiting for the link)
char relayBuf[RELAY_BUF_LINES][RELAY_LINE_LEN];
int relayHead = 0, relayCount = 0;
unsigned long relayDropped = 0;

bool backupRole = false;

// ---- v3.0 sensor-sync AP + staged firmware/config ----
WebServer syncServer(80);
bool      syncServerStarted = false;
bool      apUp = false;
bool      ntpStarted = false;
bool      fsOk = false;
uint32_t  gDayInt = 30, gNightInt = 120;           // global cadence pushed to sensors
String    fwVariant = "", fwVersion = "";          // metadata for the staged image
uint32_t  fwSize = 0;

// ---- counters (reported in our HUB status) ----
unsigned long collectedCount = 0, deliveredCount = 0, forwardedCount = 0;
unsigned long statusSeq = 0;
uint32_t nextSelfStatusMs = SELF_STATUS_FIRST_MS;

volatile bool receivedFlag = false;
unsigned long long lastRxMs = 0, lastArmMs = 0;
uint32_t lastDrawMs = 0, pageSinceMs = 0;
int displayPage = 0;

// ---- per-sensor last reading, for the display + count ----
struct SensorRow {
  bool used;
  char id[20];
  float temp, hum;
  unsigned int mv;
  unsigned long long lastMs;
} sensors[SENSOR_SLOTS];

// ---- other hubs we hear (their status or readings they forward), for the display + count ----
#define HUB_SLOTS 12
struct HubRow {
  bool used;
  char id[20];
  unsigned long long lastMs;
} otherHubs[HUB_SLOTS];

void IRAM_ATTR setFlag() { receivedFlag = true; }

unsigned long long uptimeMs() { return (unsigned long long)(esp_timer_get_time() / 1000); }

unsigned int readBatteryMv() {
  digitalWrite(VBAT_CTRL_PIN, HIGH);
  delay(2);
  int raw = analogReadMilliVolts(VBAT_ADC_PIN);
  digitalWrite(VBAT_CTRL_PIN, LOW);
  return (unsigned int)(raw * VBAT_MULTIPLIER);
}

// ===========================================================================
// Display
// ===========================================================================
void powerOled(bool on) {
  pinMode(OLED_VEXT, OUTPUT);
  digitalWrite(OLED_VEXT, on ? LOW : HIGH);   // Vext is active-low
  if (on) delay(50);
}

int servicingCount() {
  unsigned long long now = uptimeMs();
  int c = 0;
  for (SensorRow &s : sensors)
    if (s.used && now - s.lastMs < SERVICING_WINDOW_MS) c++;
  return c;
}

int hubServicingCount() {
  unsigned long long now = uptimeMs();
  int c = 0;
  for (HubRow &h : otherHubs)
    if (h.used && now - h.lastMs < SERVICING_WINDOW_MS) c++;
  return c;
}

void drawScreen() {
  if (!displayOk) return;
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  char buf[40];

  // --- title row + link glyph (small) ---
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("Hive WiFi Hub");
  display.setCursor(122, 0);
  display.print(logger.connected() ? "\x1A" : (WiFi.status() == WL_CONNECTED ? "~" : "x"));

  // --- the two counts, large (size 2) ---
  display.setTextSize(2);
  display.setCursor(0, 12);
  snprintf(buf, sizeof(buf), "Hubs: %d", hubServicingCount());
  display.print(buf);
  display.setCursor(0, 32);
  snprintf(buf, sizeof(buf), "Sens: %d", servicingCount());
  display.print(buf);

  // --- bottom detail line (small): rotate through the live sensors, or show the link ---
  display.setTextSize(1);
  SensorRow *order[SENSOR_SLOTS];
  int m = 0;
  for (SensorRow &s : sensors) if (s.used) order[m++] = &s;
  for (int i = 0; i < m - 1; i++)                          // sort newest first
    for (int j = i + 1; j < m; j++)
      if (order[j]->lastMs > order[i]->lastMs) { SensorRow *t = order[i]; order[i] = order[j]; order[j] = t; }

  display.setCursor(0, 56);
  if (m == 0) {
    display.print(WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str()
                                                : "waiting for sensors");
  } else {
    SensorRow *s = order[displayPage % m];                 // displayPage advances once per PAGE_DWELL_MS
    size_t L = strlen(s->id);
    const char *shortId = L > 6 ? s->id + (L - 6) : s->id; // last 6 hex of the id
    unsigned long ageS = (unsigned long)((uptimeMs() - s->lastMs) / 1000);
    char age[10];
    if (ageS < 60) snprintf(age, sizeof(age), "%lus", ageS);
    else if (ageS < 3600) snprintf(age, sizeof(age), "%lum", ageS / 60);
    else snprintf(age, sizeof(age), "%luh", ageS / 3600);
    snprintf(buf, sizeof(buf), "%s %.1fC %.0f%% %s", shortId, s->temp, s->hum, age);
    display.print(buf);
  }
  display.display();
}

void showBoot(const char *l1, const char *l2 = "", const char *l3 = "") {
  if (!displayOk) return;
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 0);  display.println("Hive WiFi Hub");
  display.setCursor(0, 20); display.println(l1);
  display.setCursor(0, 34); display.println(l2);
  display.setCursor(0, 48); display.println(l3);
  display.display();
}

// upsert a sensor's latest reading into the table
void noteSensor(const char *id, float temp, float hum, unsigned int mv) {
  unsigned long long now = uptimeMs();
  SensorRow *slot = nullptr, *oldest = &sensors[0];
  for (SensorRow &s : sensors) {
    if (s.used && strcmp(s.id, id) == 0) { slot = &s; break; }
    if (!s.used) { slot = slot ? slot : &s; }
    if (s.lastMs < oldest->lastMs) oldest = &s;
  }
  if (!slot) slot = oldest;                                 // table full: reuse the stalest row
  slot->used = true;
  strncpy(slot->id, id, sizeof(slot->id) - 1);
  slot->id[sizeof(slot->id) - 1] = '\0';
  slot->temp = temp; slot->hum = hum; slot->mv = mv;
  slot->lastMs = now;
}

// upsert another hub we just heard from (ignore our own id and non-hub ids)
void noteHub(const char *id) {
  if (!id || strncmp(id, "HR-", 3) != 0 || strcmp(id, hubId) == 0) return;
  unsigned long long now = uptimeMs();
  HubRow *slot = nullptr, *oldest = &otherHubs[0];
  for (HubRow &h : otherHubs) {
    if (h.used && strcmp(h.id, id) == 0) { slot = &h; break; }
    if (!h.used) { slot = slot ? slot : &h; }
    if (h.lastMs < oldest->lastMs) oldest = &h;
  }
  if (!slot) slot = oldest;                                 // table full: reuse the stalest row
  slot->used = true;
  strncpy(slot->id, id, sizeof(slot->id) - 1);
  slot->id[sizeof(slot->id) - 1] = '\0';
  slot->lastMs = now;
}

// ===========================================================================
// Radio
// ===========================================================================
bool startRadio() {
  SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_CS);
  const float tcxoTries[] = {1.8, 0.0};
  int16_t state = RADIOLIB_ERR_UNKNOWN;
  for (float tcxo : tcxoTries) {
    state = radio.begin(LORA_FREQUENCY_MHZ, LORA_BANDWIDTH_KHZ, LORA_SPREADING_FACTOR,
                        LORA_CODING_RATE, LORA_SYNC_WORD, LORA_POWER_DBM,
                        LORA_PREAMBLE_SYMBOLS, tcxo);
    if (state == RADIOLIB_ERR_NONE) { Serial.printf("# LoRa radio up (TCXO %.1f V)\n", tcxo); break; }
    Serial.printf("# LoRa init failed with TCXO %.1f V, code %d\n", tcxo, state);
  }
  if (state != RADIOLIB_ERR_NONE) return false;
  radio.setDio2AsRfSwitch(true);
  radio.setCurrentLimit(140);
  radio.setPacketReceivedAction(setFlag);
  return radio.startReceive() == RADIOLIB_ERR_NONE;
}

bool armReceive() {
  int16_t st = radio.startReceive();
  lastArmMs = uptimeMs();
  if (st == RADIOLIB_ERR_NONE) return true;
  Serial.printf("# startReceive failed (code %d); re-initialising radio\n", st);
  bool ok = startRadio();
  lastArmMs = uptimeMs();
  Serial.println(ok ? "# radio re-initialised" : "# radio re-init FAILED, will retry");
  return ok;
}

void reinitRadio(const char *why) {
  Serial.printf("# %s; forcing full radio re-init\n", why);
  startRadio();
  lastRxMs = lastArmMs = uptimeMs();
}

// ===========================================================================
// Logger link (WiFi/TCP) — all logger-bound lines go through loggerSend()
// ===========================================================================
void relayPush(const char *line) {
  if (relayCount >= RELAY_BUF_LINES) {                      // drop oldest
    relayHead = (relayHead + 1) % RELAY_BUF_LINES;
    relayCount--;
    relayDropped++;
  }
  int idx = (relayHead + relayCount) % RELAY_BUF_LINES;
  strncpy(relayBuf[idx], line, RELAY_LINE_LEN - 1);
  relayBuf[idx][RELAY_LINE_LEN - 1] = '\0';
  relayCount++;
}

bool loggerWriteLine(const char *line) {                   // returns false if the socket failed
  if (!logger.connected()) return false;
  size_t len = strlen(line);
  if (logger.write((const uint8_t *)line, len) != len) return false;
  if (logger.write((const uint8_t *)"\n", 1) != 1) return false;
  return true;
}

void loggerSend(const char *line) {
  Serial.printf("# >> %s\n", line);                        // mirror to USB for bench visibility
  if (logger.connected()) {
    if (loggerWriteLine(line)) return;
    Serial.println("# logger link write failed; buffering");
    logger.stop();
  }
  relayPush(line);
}

void flushRelay() {
  while (relayCount > 0 && logger.connected()) {
    if (!loggerWriteLine(relayBuf[relayHead])) { logger.stop(); return; }
    relayHead = (relayHead + 1) % RELAY_BUF_LINES;
    relayCount--;
  }
}

void serviceLoggerLink() {
  if (!wifiConfigured || WiFi.status() != WL_CONNECTED) return;
  if (!logger.connected()) {
    if ((int32_t)(millis() - nextLoggerTryMs) < 0) return;
    nextLoggerTryMs = millis() + LOGGER_RETRY_MS;
    if (loggerHost.length() == 0) return;
    logger.setTimeout(LOGGER_CONNECT_TIMEOUT_MS / 1000 ? LOGGER_CONNECT_TIMEOUT_MS / 1000 : 1);
    if (logger.connect(loggerHost.c_str(), loggerPort, LOGGER_CONNECT_TIMEOUT_MS)) {
      logger.setNoDelay(true);
      Serial.printf("# logger link up: %s:%u\n", loggerHost.c_str(), loggerPort);
      char role[24]; snprintf(role, sizeof(role), "ROLE,%s", backupRole ? "BACKUP" : "PRIMARY");
      loggerWriteLine(role);                               // announce role on connect
      flushRelay();
    }
    return;
  }
  flushRelay();
  // read inbound logger commands
  while (logger.available()) {
    char c = logger.read();
    if (c == '\n' || c == '\r') {
      if (loggerLine.length()) handleLoggerCommand(loggerLine);
      loggerLine = "";
    } else if (loggerLine.length() < 64) {
      loggerLine += c;
    }
  }
}

// SYNC / ROLE / PING from the logger
void handleLoggerCommand(const String &line) {
  if (line == "SYNC") {
    char b[32]; snprintf(b, sizeof(b), "SYNC,%llu", uptimeMs());
    loggerWriteLine(b);
  } else if (line.startsWith("ROLE")) {
    if (line == "ROLE,PRIMARY" || line == "ROLE,BACKUP") {
      bool b = (line == "ROLE,BACKUP");
      if (b != backupRole) { backupRole = b; prefs.begin("pbhub", false); prefs.putBool("backup", backupRole); prefs.end(); }
    }
    char b[24]; snprintf(b, sizeof(b), "ROLE,%s", backupRole ? "BACKUP" : "PRIMARY");
    loggerWriteLine(b);
  } else if (line.startsWith("PING,")) {
    int comma = line.indexOf(',', 5);
    if (comma > 5) {
      String target = line.substring(5, comma);
      String pingId = line.substring(comma + 1);
      if (target.startsWith("HR-") && pingId.length()) {
        char text[48]; snprintf(text, sizeof(text), "PING,%s,%s,0", target.c_str(), pingId.c_str());
        int16_t cad = radio.scanChannel();
        receivedFlag = false;
        if (cad != RADIOLIB_LORA_DETECTED) radio.transmit(text);
        armReceive();
        receivedFlag = false;
        Serial.printf("# sent PING to %s (id %s)\n", target.c_str(), pingId.c_str());
      }
    }
  }
}

// ===========================================================================
// WiFi / OTA
// ===========================================================================
void loadConfig() {
  prefs.begin("pbhub", true);
  wifiSsid   = prefs.getString("ssid", "");
  wifiPass   = prefs.getString("pass", "");
  otaPass    = prefs.getString("otapass", "");
  loggerHost = prefs.getString("host", "");
  loggerPort = prefs.getUShort("port", 9458);
  backupRole = prefs.getBool("backup", false);
  gDayInt    = prefs.getUInt("gday", 30);
  gNightInt  = prefs.getUInt("gnight", 120);
  fwVariant  = prefs.getString("fwvar", "");
  fwVersion  = prefs.getString("fwver", "");
  fwSize     = prefs.getUInt("fwsize", 0);
  prefs.end();
  wifiConfigured = wifiSsid.length() > 0;
}

void setupOta() {
  ArduinoOTA.setHostname(hubId);
  if (otaPass.length()) ArduinoOTA.setPassword(otaPass.c_str());
  ArduinoOTA.onStart([]() { Serial.println("# OTA: update starting"); });
  ArduinoOTA.onEnd([]()   { Serial.println("# OTA: done, rebooting"); });
  ArduinoOTA.begin();
  otaStarted = true;
  Serial.printf("# OTA ready: host %s, ip %s%s\n", hubId, WiFi.localIP().toString().c_str(),
                otaPass.length() ? ", password set" : ", NO PASSWORD");
}

void onWifiEvent(WiFiEvent_t e, WiFiEventInfo_t info) {
  if (e == ARDUINO_EVENT_WIFI_STA_DISCONNECTED)
    Serial.printf("# WiFi disconnected, reason %d\n", info.wifi_sta_disconnected.reason);
  else if (e == ARDUINO_EVENT_WIFI_STA_GOT_IP)
    Serial.printf("# WiFi got IP %s\n", WiFi.localIP().toString().c_str());
}

void beginWifi() {
  if (!wifiConfigured) return;
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(hubId);
  WiFi.setAutoReconnect(true);
  WiFi.begin(wifiSsid.c_str(), wifiPass.c_str());
  otaStarted = false;
  nextWifiRetryMs = millis() + WIFI_RETRY_MS;
  Serial.printf("# WiFi: connecting to \"%s\" as %s\n", wifiSsid.c_str(), hubId);
}

void serviceWifi() {
  if (!wifiConfigured) return;
  if (WiFi.status() == WL_CONNECTED) {
    if (!otaStarted) setupOta();
    ArduinoOTA.handle();
  } else if ((int32_t)(millis() - nextWifiRetryMs) >= 0) {
    nextWifiRetryMs = millis() + WIFI_RETRY_MS;
    WiFi.reconnect();
  }
}

void reportStatus() {
  Serial.printf("# WiFi ssid=\"%s\" %s ip=%s | logger %s:%u %s | buffered=%d dropped=%lu | role=%s\n",
                wifiSsid.c_str(),
                WiFi.status() == WL_CONNECTED ? "connected" : "down",
                WiFi.localIP().toString().c_str(),
                loggerHost.c_str(), loggerPort,
                logger.connected() ? "UP" : "down",
                relayCount, relayDropped,
                backupRole ? "BACKUP" : "PRIMARY");
  time_t now = time(nullptr);
  struct tm lt; localtime_r(&now, &lt);
  Serial.printf("# sync: clock=%s %02d:%02d local | AP=%s | cadence day=%lu night=%lu | staged fw=%s%s\n",
                clockValid() ? "ok" : "NOT-SET", lt.tm_hour, lt.tm_min,
                apUp ? "UP" : "down", (unsigned long)gDayInt, (unsigned long)gNightInt,
                fwVersion.length() ? fwVariant.c_str() : "(none)",
                fwVersion.length() ? (" v" + fwVersion).c_str() : "");
}

// ===========================================================================
// v3.0 sensor-sync server: time + config + firmware OTA to the sensors, and
// admin endpoints so the flasher page can stage config + firmware images.
// All sensor-facing payloads are plain "key=value" tokens.
// ===========================================================================
void startNtp() {
  configTzTime(TZ_POSIX, NTP_SERVER1, NTP_SERVER2);
  ntpStarted = true;
  Serial.println("# NTP: time sync requested");
}

bool clockValid() { return time(nullptr) > 1735689600L; }   // > 2025-01-01

int localMinuteOfDay() {
  time_t now = time(nullptr);
  struct tm lt; localtime_r(&now, &lt);
  return lt.tm_hour * 60 + lt.tm_min;
}

// per-sensor cadence override, from /overrides.txt lines "HS-xxxx <day> <night>"
bool lookupOverride(const String &id, uint32_t &day, uint32_t &night) {
  if (!fsOk || !LittleFS.exists("/overrides.txt")) return false;
  File f = LittleFS.open("/overrides.txt", "r");
  bool found = false;
  while (f && f.available()) {
    String line = f.readStringUntil('\n'); line.trim();
    if (!line.startsWith(id)) continue;
    int s1 = line.indexOf(' '); if (s1 < 0) break;
    int s2 = line.indexOf(' ', s1 + 1); if (s2 < 0) break;
    day = line.substring(s1 + 1, s2).toInt();
    night = line.substring(s2 + 1).toInt();
    found = (day > 0 && night > 0);
    break;
  }
  if (f) f.close();
  return found;
}

void appendOverride(const String &id, uint32_t day, uint32_t night) {
  if (!fsOk) return;
  // rewrite without any existing line for this id, then append the new one
  String keep = "";
  if (LittleFS.exists("/overrides.txt")) {
    File f = LittleFS.open("/overrides.txt", "r");
    while (f && f.available()) {
      String line = f.readStringUntil('\n'); String t = line; t.trim();
      if (t.length() && !t.startsWith(id)) keep += t + "\n";
    }
    if (f) f.close();
  }
  File w = LittleFS.open("/overrides.txt", "w");
  if (w) { w.print(keep); w.printf("%s %lu %lu\n", id.c_str(), (unsigned long)day, (unsigned long)night); w.close(); }
}

void saveSyncConfig() {
  prefs.begin("pbhub", false);
  prefs.putUInt("gday", gDayInt);
  prefs.putUInt("gnight", gNightInt);
  prefs.putString("fwvar", fwVariant);
  prefs.putString("fwver", fwVersion);
  prefs.putUInt("fwsize", fwSize);
  prefs.end();
}

// ---- sensor-facing handlers ----
void handleTime() {
  char b[16]; snprintf(b, sizeof(b), "%ld", (long)time(nullptr));
  syncServer.send(clockValid() ? 200 : 503, "text/plain", b);
}

void handleConfig() {
  String id = syncServer.arg("id");
  uint32_t day = gDayInt, night = gNightInt;
  lookupOverride(id, day, night);
  char b[48]; snprintf(b, sizeof(b), "day=%lu night=%lu", (unsigned long)day, (unsigned long)night);
  syncServer.send(200, "text/plain", b);
}

void handleFwMeta() {
  String variant = syncServer.arg("variant");
  String ver     = syncServer.arg("ver");
  bool have = fsOk && LittleFS.exists(FW_STAGE_PATH) && fwVersion.length() &&
              fwVariant == variant && fwVersion != ver;
  char b[64];
  if (have) snprintf(b, sizeof(b), "version=%s size=%lu", fwVersion.c_str(), (unsigned long)fwSize);
  else      snprintf(b, sizeof(b), "version=");
  syncServer.send(200, "text/plain", b);
}

void handleFwImage() {
  String variant = syncServer.arg("variant");
  if (!fsOk || !LittleFS.exists(FW_STAGE_PATH) || fwVariant != variant) {
    syncServer.send(404, "text/plain", "no image"); return;
  }
  File f = LittleFS.open(FW_STAGE_PATH, "r");
  if (!f) { syncServer.send(500, "text/plain", "open failed"); return; }
  syncServer.streamFile(f, "application/octet-stream");
  f.close();
  Serial.printf("# sync: served firmware %s v%s to a sensor\n", fwVariant.c_str(), fwVersion.c_str());
}

// ---- admin handlers (reached from the flasher page over the LAN / STA side) ----
void handleAdminStatus() {
  char b[160];
  snprintf(b, sizeof(b),
           "hub=%s gday=%lu gnight=%lu fw_variant=%s fw_version=%s fw_size=%lu ap=%s epoch=%ld",
           hubId, (unsigned long)gDayInt, (unsigned long)gNightInt,
           fwVariant.c_str(), fwVersion.c_str(), (unsigned long)fwSize,
           apUp ? "up" : "down", (long)time(nullptr));
  syncServer.send(200, "text/plain", b);
}

void handleAdminConfig() {
  String id = syncServer.arg("id");
  long day = syncServer.hasArg("day") ? syncServer.arg("day").toInt() : -1;
  long night = syncServer.hasArg("night") ? syncServer.arg("night").toInt() : -1;
  if (id.length()) {                                   // per-sensor override
    uint32_t d = day > 0 ? day : gDayInt, n = night > 0 ? night : gNightInt;
    appendOverride(id, d, n);
    char b[64]; snprintf(b, sizeof(b), "ok override %s day=%lu night=%lu", id.c_str(),
                         (unsigned long)d, (unsigned long)n);
    syncServer.send(200, "text/plain", b);
  } else {                                             // global default
    if (day > 0) gDayInt = day;
    if (night > 0) gNightInt = night;
    saveSyncConfig();
    char b[48]; snprintf(b, sizeof(b), "ok day=%lu night=%lu",
                         (unsigned long)gDayInt, (unsigned long)gNightInt);
    syncServer.send(200, "text/plain", b);
  }
  Serial.printf("# admin: config set (id=%s day=%ld night=%ld)\n", id.c_str(), day, night);
}

File fwUpload;
void handleAdminFwDone() {
  syncServer.send(200, "text/plain", String("ok staged ") + fwVariant + " v" + fwVersion +
                  " (" + fwSize + " bytes)");
}
void handleAdminFwUpload() {
  HTTPUpload &up = syncServer.upload();
  if (up.status == UPLOAD_FILE_START) {
    fwVariant = syncServer.arg("variant");
    fwVersion = syncServer.arg("version");
    fwSize = 0;
    if (fsOk) { LittleFS.remove(FW_STAGE_PATH); fwUpload = LittleFS.open(FW_STAGE_PATH, "w"); }
    Serial.printf("# admin: fw upload start variant=%s version=%s\n", fwVariant.c_str(), fwVersion.c_str());
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (fwUpload) { fwUpload.write(up.buf, up.currentSize); fwSize += up.currentSize; }
  } else if (up.status == UPLOAD_FILE_END) {
    if (fwUpload) fwUpload.close();
    saveSyncConfig();
    Serial.printf("# admin: fw staged %s v%s (%lu bytes)\n", fwVariant.c_str(), fwVersion.c_str(),
                  (unsigned long)fwSize);
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    if (fwUpload) fwUpload.close();
    if (fsOk) LittleFS.remove(FW_STAGE_PATH);
    fwVersion = ""; fwSize = 0;
  }
}

void handleAdminFwClear() {
  if (fsOk) LittleFS.remove(FW_STAGE_PATH);
  fwVariant = ""; fwVersion = ""; fwSize = 0;
  saveSyncConfig();
  syncServer.send(200, "text/plain", "ok cleared");
  Serial.println("# admin: staged firmware cleared");
}

void startSyncServer() {
  if (syncServerStarted) return;
  syncServer.on("/time", HTTP_GET, handleTime);
  syncServer.on("/config", HTTP_GET, handleConfig);
  syncServer.on("/fw/meta", HTTP_GET, handleFwMeta);
  syncServer.on("/fw/image", HTTP_GET, handleFwImage);
  syncServer.on("/admin/status", HTTP_GET, handleAdminStatus);
  syncServer.on("/admin/config", HTTP_POST, handleAdminConfig);
  syncServer.on("/admin/fw", HTTP_POST, handleAdminFwDone, handleAdminFwUpload);
  syncServer.on("/admin/fw/clear", HTTP_POST, handleAdminFwClear);
  syncServer.begin();
  syncServerStarted = true;
  Serial.println("# sync server listening on :80 (/time /config /fw/* /admin/*)");
}

// Bring the SoftAP up/down around local noon. STA relay is untouched.
void serviceSyncAp() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (!ntpStarted) startNtp();
  if (!clockValid()) return;                  // wait for NTP before windowing
  if (!syncServerStarted) startSyncServer();

  int m = localMinuteOfDay();
  bool want = (m >= SYNC_AP_OPEN_MIN && m < SYNC_AP_CLOSE_MIN);
  if (want && !apUp) {
    WiFi.mode(WIFI_AP_STA);                    // keep STA, add the AP
    apUp = WiFi.softAP(SYNC_AP_SSID, SYNC_AP_PASS);
    Serial.printf("# sync AP %s (%s)\n", apUp ? "UP" : "FAILED", WiFi.softAPIP().toString().c_str());
  } else if (!want && apUp) {
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    apUp = false;
    Serial.println("# sync AP down (window closed)");
  }
}

// ===========================================================================
// ACK machinery (direct-sensor + forwarded readings)
// ===========================================================================
struct PendingAck { bool used; char sensorId[20]; unsigned long seq; char text[64]; unsigned long long dueMs; } pendingAcks[8];
struct RecentAck  { char sensorId[20]; unsigned long seq; unsigned long long atMs; } recentAcks[16];
int recentAckNext = 0;

void queueAck(const char *sensorId, unsigned long seq) {
  unsigned long long now = uptimeMs();
  for (RecentAck &r : recentAcks)
    if (r.sensorId[0] && r.seq == seq && now - r.atMs < ACK_SUPPRESS_MS && strcmp(r.sensorId, sensorId) == 0) return;
  RecentAck &r = recentAcks[recentAckNext];
  recentAckNext = (recentAckNext + 1) % 16;
  strncpy(r.sensorId, sensorId, sizeof(r.sensorId) - 1); r.sensorId[sizeof(r.sensorId) - 1] = '\0';
  r.seq = seq; r.atMs = now;
  for (PendingAck &a : pendingAcks) {
    if (!a.used) {
      snprintf(a.text, sizeof(a.text), "ACK,%s,%lu,%lu,0", sensorId, seq, (unsigned long)(esp_random() % 1000000));
      strncpy(a.sensorId, sensorId, sizeof(a.sensorId) - 1); a.sensorId[sizeof(a.sensorId) - 1] = '\0';
      a.seq = seq;
      a.dueMs = now + (backupRole ? BACKUP_ACK_DELAY_MS + esp_random() % 1000 : 100 + esp_random() % 300);
      a.used = true;
      return;
    }
  }
  Serial.println("# ACK queue full");
}

void cancelAck(const char *sensorId, unsigned long seq) {
  for (PendingAck &a : pendingAcks)
    if (a.used && a.seq == seq && strcmp(a.sensorId, sensorId) == 0) {
      a.used = false;
      Serial.printf("# %s #%lu already ACKed by another server, skipping ours\n", sensorId, seq);
    }
}

void sendDueAck() {
  unsigned long long now = uptimeMs();
  for (PendingAck &a : pendingAcks) {
    if (!a.used || now < a.dueMs) continue;
    int16_t cad = radio.scanChannel();
    receivedFlag = false;
    if (cad == RADIOLIB_LORA_DETECTED) { a.dueMs = now + 200 + esp_random() % 800; armReceive(); return; }
    int state = radio.transmit(a.text);
    armReceive();
    receivedFlag = false;
    if (state != RADIOLIB_ERR_NONE) Serial.printf("# ACK transmit failed, code %d\n", state);
    a.used = false;
    return;
  }
}

// ===========================================================================
// Packet handlers
// ===========================================================================
static bool isUnsigned(const char *s) { if (!s || !*s) return false; for (; *s; s++) if (!isdigit((unsigned char)*s)) return false; return true; }

// A sensor heard directly: <sensor id>,<seq>,<temp>,<hum>[,<battery mV>[,<audio>]]
void handleDirectSensor(char **f, int n, float rssi, float snr, unsigned long long rxMs) {
  if (!f[0][0] || strlen(f[0]) >= 20 || !isUnsigned(f[1]) || !f[2][0] || !f[3][0]) {
    Serial.println("# LoRa: malformed direct sensor packet");
    return;
  }
  unsigned long seq = strtoul(f[1], nullptr, 10);
  const char *batt = (n >= 5 && isUnsigned(f[4])) ? f[4] : "";
  char sound[64] = "";
  if (n == 6 && strlen(f[5]) < sizeof(sound) && strspn(f[5], "0123456789.-|") == strlen(f[5])) strcpy(sound, f[5]);

  char line[RELAY_LINE_LEN];
  snprintf(line, sizeof(line), "PKT,%s,%lu,%s,%s,%.1f,%.1f,%llu,%s,0,%s,%s",
           f[0], seq, f[2], f[3], rssi, snr, rxMs, batt, hubId, sound);
  loggerSend(line);
  Serial.printf("# direct sensor %s #%lu (rssi %.0f)\n", f[0], seq, rssi);

  queueAck(f[0], seq);
  collectedCount++; deliveredCount++;
  noteSensor(f[0], atof(f[2]), atof(f[3]), batt[0] ? atoi(batt) : 0);
  drawScreen();
}

// A reading forwarded by a yard hub (solar hubs we kept): >=7 fields, f[6] is HR-...
void handleReading(char **f, int n, float rssi, float snr, unsigned long long rxMs, const String &payload) {
  char *end;
  unsigned long seq = strtoul(f[1], &end, 10);
  if (!f[0][0] || strlen(f[0]) >= 20 || !f[1][0] || *end || !f[2][0] || !f[3][0] || strncmp(f[6], "HR-", 3) != 0) {
    Serial.println("# LoRa: malformed hub payload \"" + payload + "\"");
    return;
  }
  const char *sensorId = f[0];
  unsigned int batteryMv = f[4][0] ? atoi(f[4]) : 0;
  int hops = atoi(f[5]);
  const char *hub = f[6];
  unsigned long attempt = (n >= 8) ? strtoul(f[7], nullptr, 10) : 1;
  bool hasCollector = n >= 10 && strncmp(f[8], "HR-", 3) == 0;
  const char *collector = hasCollector ? f[8] : hub;
  unsigned long ageS = hasCollector ? strtoul(f[n - 1], nullptr, 10) : (n >= 9 ? strtoul(f[8], nullptr, 10) : 0);
  char sound[64] = "";
  if (hasCollector && n == 11 && strlen(f[9]) < sizeof(sound) && strspn(f[9], "0123456789.-|") == strlen(f[9])) strcpy(sound, f[9]);

  char battery[8] = "";
  if (batteryMv) snprintf(battery, sizeof(battery), "%u", batteryMv);
  char line[RELAY_LINE_LEN];
  snprintf(line, sizeof(line), "PKT,%s,%lu,%s,%s,%.1f,%.1f,%llu,%s,%lu,%s,%s",
           sensorId, seq, f[2], f[3], rssi, snr, rxMs, battery, ageS, collector, sound);
  loggerSend(line);
  Serial.printf("# via %s (%d hop%s, attempt %lu)\n", hub, hops, hops == 1 ? "" : "s", attempt);

  queueAck(sensorId, seq);
  collectedCount++; deliveredCount++;
  noteSensor(sensorId, atof(f[2]), atof(f[3]), batteryMv);
  noteHub(hub);                                             // the yard hub that forwarded it
  if (hasCollector) noteHub(collector);                     // and the hub that first collected it
  drawScreen();
}

// Another hub's status: HUB,<hub id>,<seq>,...,<hops>  -> forward to the logger with rssi/snr/rxMs
void handleHubStatus(char **f, int n, float rssi, float snr, unsigned long long rxMs) {
  if (n != 10 || strncmp(f[1], "HR-", 3) != 0) { Serial.println("# LoRa: malformed HUB status"); return; }
  noteHub(f[1]);
  static struct { char id[20]; unsigned long seq; } seenHubs[16];
  static int seenNext = 0;
  unsigned long seq = strtoul(f[2], nullptr, 10);
  for (auto &h : seenHubs) if (h.seq == seq && strcmp(h.id, f[1]) == 0) return;
  strncpy(seenHubs[seenNext].id, f[1], sizeof(seenHubs[0].id) - 1);
  seenHubs[seenNext].seq = seq; seenNext = (seenNext + 1) % 16;
  char line[RELAY_LINE_LEN];
  snprintf(line, sizeof(line), "HUB,%s,%s,%s,%s,%s,%s,%s,%s,%s,%.1f,%.1f,%llu",
           f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], rssi, snr, rxMs);
  loggerSend(line);
}

// Our own status, so we appear on the dashboard as a live, named hub
void sendSelfStatus() {
  statusSeq++;
  char line[RELAY_LINE_LEN];
  snprintf(line, sizeof(line), "HUB,%s,%lu,%u,%lu,%lu,%lu,%d,%lu,1,0.0,0.0,%llu",
           hubId, statusSeq, readBatteryMv(), (unsigned long)(uptimeMs() / 1000),
           collectedCount, deliveredCount, relayCount, relayDropped, uptimeMs());
  loggerSend(line);
}

// ===========================================================================
// USB serial (setup + diagnostics)
// ===========================================================================
String usbLine;
void handleUsbInput() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (usbLine == "SYNC") {
        Serial.printf("SYNC,%llu\n", uptimeMs());
      } else if (usbLine == "WIFI?" || usbLine == "STATUS") {
        reportStatus();
      } else if (usbLine == "SCAN") {
        Serial.println("# scanning 2.4GHz...");
        int nn = WiFi.scanNetworks(false, true);
        for (int i = 0; i < nn; i++)
          Serial.printf("#  \"%s\" rssi %d ch %d enc %d\n", WiFi.SSID(i).c_str(),
                        WiFi.RSSI(i), WiFi.channel(i), (int)WiFi.encryptionType(i));
        Serial.printf("# scan done (%d APs; enc 2=WPA 3=WPA2 4=WPA/2 6=WPA3 7=WPA2/3)\n", nn);
        WiFi.scanDelete();
      } else if (usbLine.startsWith("WIFI,")) {
        String rest = usbLine.substring(5);
        int comma = rest.indexOf(',');
        if (comma > 0) {
          wifiSsid = rest.substring(0, comma);
          wifiPass = rest.substring(comma + 1);
          wifiConfigured = true;
          prefs.begin("pbhub", false); prefs.putString("ssid", wifiSsid); prefs.putString("pass", wifiPass); prefs.end();
          WiFi.disconnect(true); beginWifi();
          Serial.printf("# WiFi: saved ssid \"%s\", connecting (password not echoed)\n", wifiSsid.c_str());
        } else Serial.println("# usage: WIFI,<ssid>,<password>");
      } else if (usbLine.startsWith("HOST,")) {
        String rest = usbLine.substring(5);
        int comma = rest.indexOf(',');
        if (comma > 0) {
          loggerHost = rest.substring(0, comma);
          loggerPort = (uint16_t)rest.substring(comma + 1).toInt();
          prefs.begin("pbhub", false); prefs.putString("host", loggerHost); prefs.putUShort("port", loggerPort); prefs.end();
          if (logger.connected()) logger.stop();
          nextLoggerTryMs = millis();
          Serial.printf("# logger set to %s:%u\n", loggerHost.c_str(), loggerPort);
        } else Serial.println("# usage: HOST,<ip>,<port>");
      } else if (usbLine.startsWith("DAYNIGHT,")) {
        String rest = usbLine.substring(9);
        int comma = rest.indexOf(',');
        if (comma > 0) {
          gDayInt = rest.substring(0, comma).toInt();
          gNightInt = rest.substring(comma + 1).toInt();
          saveSyncConfig();
          Serial.printf("# cadence defaults -> day=%lu night=%lu min\n",
                        (unsigned long)gDayInt, (unsigned long)gNightInt);
        } else Serial.println("# usage: DAYNIGHT,<dayMin>,<nightMin>");
      } else if (usbLine.startsWith("OTAPASS,")) {
        otaPass = usbLine.substring(8);
        prefs.begin("pbhub", false); prefs.putString("otapass", otaPass); prefs.end();
        Serial.printf("# OTA password %s (next connect)\n", otaPass.length() ? "set" : "cleared");
      } else if (usbLine == "WIFIOFF") {
        wifiSsid = ""; wifiPass = ""; wifiConfigured = false; otaStarted = false;
        prefs.begin("pbhub", false); prefs.putString("ssid", ""); prefs.putString("pass", ""); prefs.end();
        if (logger.connected()) logger.stop();
        WiFi.disconnect(true); WiFi.mode(WIFI_OFF);
        Serial.println("# WiFi disabled; LoRa still running but not relaying");
      }
      usbLine = "";
    } else if (usbLine.length() < 160) {
      usbLine += c;
    }
  }
}

// ===========================================================================
void setup() {
  pinMode(LED_PIN, OUTPUT); digitalWrite(LED_PIN, LOW);
  pinMode(VBAT_CTRL_PIN, OUTPUT); digitalWrite(VBAT_CTRL_PIN, LOW);
  analogReadResolution(12);

  Serial.begin(115200);
  delay(1200);

  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(hubId, sizeof(hubId), "HR-%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  randomSeed(esp_random());
  Serial.printf("# Hive WiFi Hub (V4) %s starting\n", hubId);

  // OLED
  powerOled(true);
  pinMode(OLED_RST, OUTPUT);
  digitalWrite(OLED_RST, LOW); delay(20); digitalWrite(OLED_RST, HIGH); delay(20);
  Wire.begin(OLED_SDA, OLED_SCL);
  displayOk = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  if (displayOk) { display.clearDisplay(); showBoot("Starting...", "radio + wifi"); }
  else Serial.println("# OLED not found at 0x3C");

  while (!startRadio()) { digitalWrite(LED_PIN, HIGH); delay(3000); digitalWrite(LED_PIN, LOW);
                          Serial.println("# LoRa still down, retrying"); if (displayOk) showBoot("LoRa init FAILED", "retrying..."); }
  lastRxMs = lastArmMs = uptimeMs();
  Serial.println("# Receiver ready, waiting for packets");

  fsOk = LittleFS.begin(true);                 // format on first boot if needed
  Serial.printf("# LittleFS %s\n", fsOk ? "mounted" : "FAILED (no firmware staging)");

  WiFi.onEvent(onWifiEvent);
  loadConfig();
  Serial.printf("# cadence defaults: day=%lu night=%lu min; staged fw: %s%s\n",
                (unsigned long)gDayInt, (unsigned long)gNightInt,
                fwVersion.length() ? fwVariant.c_str() : "(none)",
                fwVersion.length() ? (" v" + fwVersion).c_str() : "");
  if (wifiConfigured) beginWifi();
  else Serial.println("# WiFi not set; use WIFI,<ssid>,<pass> and HOST,<ip>,<port>");
  if (loggerHost.length()) Serial.printf("# logger target %s:%u\n", loggerHost.c_str(), loggerPort);
  drawScreen();
}

void loop() {
  handleUsbInput();
  serviceWifi();
  serviceLoggerLink();
  serviceSyncAp();
  if (syncServerStarted) syncServer.handleClient();

  if (uptimeMs() - lastDrawMs >= 1000) { lastDrawMs = uptimeMs(); drawScreen(); }
  if (millis() - pageSinceMs >= PAGE_DWELL_MS) { pageSinceMs = millis(); displayPage++; }

  if ((int32_t)(millis() - nextSelfStatusMs) >= 0) {
    nextSelfStatusMs = millis() + SELF_STATUS_INTERVAL_MS;
    sendSelfStatus();
  }

  if (!receivedFlag) {
    sendDueAck();
    unsigned long long now = uptimeMs();
    if (now - lastRxMs >= RX_DEAF_MS) reinitRadio("receiver silent too long");
    else if (now - lastArmMs >= RX_REARM_MS) armReceive();
    delay(1);
    return;
  }
  receivedFlag = false;
  unsigned long long rxMs = uptimeMs();

  String payload;
  int state = radio.readData(payload);
  float rssi = radio.getRSSI();
  float snr = radio.getSNR();
  armReceive();
  if (state != RADIOLIB_ERR_NONE) { Serial.printf("# LoRa: read failed, code %d\n", state); return; }
  lastRxMs = rxMs;
  digitalWrite(LED_PIN, HIGH); delay(2); digitalWrite(LED_PIN, LOW);

  char buf[256];
  strncpy(buf, payload.c_str(), sizeof(buf) - 1); buf[sizeof(buf) - 1] = '\0';
  char *f[12] = {}; int n = 0;
  for (char *p = buf; n < 12; ) { f[n++] = p; char *comma = strchr(p, ','); if (!comma) break; *comma = '\0'; p = comma + 1; }

  if (strcmp(f[0], "ACK") == 0) { if (n == 5) cancelAck(f[1], strtoul(f[2], nullptr, 10)); return; }
  else if (strcmp(f[0], "HUB") == 0) handleHubStatus(f, n, rssi, snr, rxMs);
  else if (strcmp(f[0], "PING") == 0) return;                      // our own ping echoed back
  else if (n >= 7) handleReading(f, n, rssi, snr, rxMs, payload);  // forwarded by a yard hub
  else if (n >= 4 && n <= 6) handleDirectSensor(f, n, rssi, snr, rxMs);  // sensor heard directly
  else Serial.println("# LoRa: unrecognized packet \"" + payload + "\"");
}
