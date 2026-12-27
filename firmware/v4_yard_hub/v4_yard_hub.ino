// Hive-Sensor yard hub — Heltec WiFi LoRa 32 (V4) (ESP32-S3 + SX1262, 915 MHz).
//
// V4 variant of stick_yard_hub. The V4's SX1262 wiring (SS8/SCK9/MOSI10/MISO11/RST12/BUSY13/DIO14)
// is IDENTICAL to the Wireless Stick Lite V3, so all LoRa/forwarding/ACK/ping/WiFi-OTA logic is
// unchanged from the field-proven stick hub. Only the hardware trim differs:
//   - onboard LED is GPIO45 on the V4 (GPIO35 on the stick)
//   - native USB (ESP32-S3 USB-CDC) -> build with CDCOnBoot=cdc, flashes/enumerates as ttyACM*
//   - battery divider pins are UNVERIFIED on the V4 (kept at the stick's GPIO1/GPIO37 x4.9); the
//     radio is unaffected, but confirm the reported battery mV against a meter before trusting it.
//
// Port of rak_relay_hub (RAK4631/nRF52) to the Heltec stick. Same on-air protocol and
// forwarding/delivery logic, so it interoperates with the existing sensors and the
// T-Beam server hub (tbeam_receiver) unchanged. Name it on
// the monitor page, or with: hive_logger.py name HR-<id> "<yard name>"
//
// Collects readings from the sensors in its yard and gets them to the server hub,
// directly or through other yard hubs. Every hub runs this same firmware.
//
// Packets on the air (all comma-separated text):
//   Sensor -> hub:   <sensor id>,<seq>,<temp C>,<humidity %>[,<battery mV>[,<audio>]]
//   Hub -> hubs:     <sensor id>,<seq>,<temp C>,<humidity %>,<battery mV>,<hops>,<hub id>,<attempt>,<collecting hub>,<audio>,<age s>
//   Server -> hubs:  ACK,<sensor id>,<seq>,<ack id>,<hops>
//   Hub status:      HUB,<hub id>,<seq>,<battery mV>,<uptime s>,<collected>,<delivered>,<queued>,<dropped>,<hops>
//
// With no sensors in range it still beacons its own battery + uptime in the HUB status,
// so it shows up on the dashboard as a live hub with collected=0.
//
// arduino-cli: --fqbn Heltec-esp32:esp32:heltec_wifi_lora_32_V4:CDCOnBoot=cdc   (library: RadioLib 7.7.1)

#include <SPI.h>
#include <RadioLib.h>
#include <ctype.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <Preferences.h>

// ---- WiFi OTA (bench updates only; LoRa operation is independent) ----
// Credentials are NOT compiled in. They live in NVS and are set over USB serial with:
//   WIFI,<ssid>,<password>     connect + enable OTA (password may contain commas)
//   OTAPASS,<password>         require this password for OTA pushes (recommended)
//   WIFI?                      print WiFi/OTA status
//   WIFIOFF                    forget credentials, disable WiFi/OTA (LoRa-only)
// With no credentials stored the radio stays off and the hub runs LoRa-only.
#define WIFI_RETRY_MS 15000UL

// ---- LoRa settings: must match the sensors and the server hub ----
#define LORA_FREQUENCY_MHZ 915.0
#define LORA_BANDWIDTH_KHZ 125.0
#define LORA_SPREADING_FACTOR 9
#define LORA_CODING_RATE 7          // 4/7
#define LORA_SYNC_WORD 0x12         // RadioLib private sync word
#define LORA_POWER_DBM 22           // full power to reach the next hub
#define LORA_PREAMBLE_SYMBOLS 8

// ---- Forwarding ----
#define RELAY_MAX_HOPS 3            // data/status is transmitted by at most this many hubs
#define ACK_MAX_HOPS 4              // ACKs get one extra hop of slack on the way back
#define RELAY_DELAY_MIN_MS 200      // random wait before transmitting, so hubs that heard
#define RELAY_DELAY_MAX_MS 1500     // the same packet don't all transmit at once
#define SEEN_WINDOW_MS (30UL * 60 * 1000)   // forget a packet id after this long
#define SEEN_SLOTS 128
#define PENDING_SLOTS 16

// ---- Delivery (readings this hub collected) ----
#define STORE_SLOTS 64
#define RETRY_FIRST_S 30
#define RETRY_MAX_S 1800
#define STORE_MAX_AGE_S (24UL * 3600)       // give up on a reading after a day
#define RETRY_GAP_MS 2000                   // spacing between our own retries
#define ACKED_SLOTS 64

// ---- Status reports ----
#define STATUS_FIRST_MS 60000UL
#define STATUS_INTERVAL_MS (30UL * 60 * 1000)

// ---- Heltec Wireless Stick Lite V3 SX1262 wiring ----
#define LORA_CS 8
#define LORA_SCK 9
#define LORA_MOSI 10
#define LORA_MISO 11
#define LORA_RST 12
#define LORA_BUSY 13
#define LORA_DIO1 14

// ---- Onboard LED (white, GPIO45 on the WiFi LoRa 32 V4). One LED here, used for RX and TX blinks. ----
#define LED_PIN 45

// ---- Battery sense (kept from the V3 stick; UNVERIFIED on V4): GPIO37 switches a divider into GPIO1 ----
#define VBAT_ADC_PIN 1
#define VBAT_CTRL_PIN 37
#define VBAT_MULTIPLIER 4.9

SX1262 radio = new Module(LORA_CS, LORA_DIO1, LORA_RST, LORA_BUSY);

char hubId[20];                     // "HR-<MAC>"

// ---- WiFi OTA state ----
Preferences prefs;
bool wifiConfigured = false;        // credentials present in NVS
bool otaStarted = false;            // ArduinoOTA.begin() has run
uint32_t nextWifiRetryMs = 0;
String wifiSsid, wifiPass, otaPass;

// Packet ids already handled: 'S' sensor (id, seq), 'D' hub data (id, seq, attempt),
// 'A' ack (sensor id, seq, ack id), 'H' hub status (hub id, seq)
struct Seen {
  char type;
  char id[20];
  unsigned long a, b;
  uint32_t atMs;
} seen[SEEN_SLOTS];
int seenNext = 0;

// Readings this hub collected and is still trying to deliver
struct Stored {
  bool used;
  char sensorId[20];
  unsigned long seq;
  char temp[12], hum[12], batt[8], audio[64];
  uint32_t collectedMs, nextTryMs;
  unsigned int attempts;
} store[STORE_SLOTS];

// (sensor, seq) pairs the server has acknowledged, so late retries from other hubs
// can be answered with an ACK instead of being forwarded again
struct Acked {
  char sensorId[20];
  unsigned long seq;
  uint32_t atMs;
} acked[ACKED_SLOTS];
int ackedNext = 0;

// Packets waiting to be forwarded (or our own status report)
struct Pending {
  bool used;
  char text[200];
  bool addAge;                      // data packets: append ",<age s>" at send time
  uint32_t ageBase, heldSinceMs;
  uint32_t dueMs;
} pending[PENDING_SLOTS];

unsigned long collectedCount = 0, deliveredCount = 0, droppedCount = 0, forwardedCount = 0;
unsigned long statusSeq = 0;
uint32_t nextStatusMs = STATUS_FIRST_MS, lastRetryMs = 0, lastSerialStatusMs = 0;

volatile bool receivedFlag = false;

void IRAM_ATTR setFlag(void) {
  receivedFlag = true;
}

// 64-bit uptime so PKT stamps never wrap (millis() wraps after ~49 days)
unsigned long long uptimeMs() {
  static uint32_t last = 0;
  static unsigned long long high = 0;
  uint32_t now = millis();
  if (now < last) high += 1ULL << 32;
  last = now;
  return high + now;
}

// Kept from the RAK port for identical PKT formatting (ESP32 printf supports %llu too)
const char *u64str(unsigned long long v, char *out) {
  char tmp[21];
  int i = 0;
  do { tmp[i++] = '0' + v % 10; v /= 10; } while (v);
  for (int j = 0; j < i; j++) out[j] = tmp[i - 1 - j];
  out[i] = '\0';
  return out;
}

uint16_t readBatteryMv() {
  digitalWrite(VBAT_CTRL_PIN, HIGH);
  delay(10);
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(VBAT_ADC_PIN);
  digitalWrite(VBAT_CTRL_PIN, LOW);   // divider off between readings to save power
  return (uint16_t)(sum / 16.0 * VBAT_MULTIPLIER);
}

void copyStr(char *dst, const char *src, size_t len) {
  strncpy(dst, src, len - 1);
  dst[len - 1] = '\0';
}

bool isUnsigned(const char *s) {
  if (!*s) return false;
  for (; *s; s++) if (!isdigit((unsigned char)*s)) return false;
  return true;
}

// The sensor's audio block: numbers separated by '|', short enough to store
bool isAudioField(const char *s) {
  if (strlen(s) >= sizeof(((Stored *)0)->audio)) return false;
  for (; *s; s++) if (!isdigit((unsigned char)*s) && *s != '.' && *s != '-' && *s != '|') return false;
  return true;
}

bool isNumber(const char *s) {
  char *end;
  strtod(s, &end);
  return *s && !*end;
}

uint32_t randomDelay() {
  return random(RELAY_DELAY_MIN_MS, RELAY_DELAY_MAX_MS + 1);
}

// Has this packet id been handled recently? Records it if not.
bool alreadySeen(char type, const char *id, unsigned long a, unsigned long b = 0) {
  uint32_t now = millis();
  for (Seen &s : seen) {
    if (s.type == type && now - s.atMs < SEEN_WINDOW_MS && s.a == a && s.b == b && strcmp(s.id, id) == 0) {
      return true;
    }
  }
  Seen &s = seen[seenNext];
  seenNext = (seenNext + 1) % SEEN_SLOTS;
  s.type = type;
  copyStr(s.id, id, sizeof(s.id));
  s.a = a;
  s.b = b;
  s.atMs = now;
  return false;
}

bool isAcked(const char *sensorId, unsigned long seq) {
  for (Acked &k : acked) {
    if (k.sensorId[0] && k.seq == seq && millis() - k.atMs < SEEN_WINDOW_MS && strcmp(k.sensorId, sensorId) == 0) {
      return true;
    }
  }
  return false;
}

void markAcked(const char *sensorId, unsigned long seq) {
  if (isAcked(sensorId, seq)) return;
  Acked &k = acked[ackedNext];
  ackedNext = (ackedNext + 1) % ACKED_SLOTS;
  copyStr(k.sensorId, sensorId, sizeof(k.sensorId));
  k.seq = seq;
  k.atMs = millis();
}

void queuePending(const char *text, bool addAge = false, uint32_t ageBase = 0, uint32_t heldSinceMs = 0) {
  for (Pending &p : pending) {
    if (!p.used) {
      copyStr(p.text, text, sizeof(p.text));
      p.addAge = addAge;
      p.ageBase = ageBase;
      p.heldSinceMs = heldSinceMs;
      p.dueMs = millis() + randomDelay();
      p.used = true;
      return;
    }
  }
  Serial.println("# forward queue full, dropped a packet");
}

unsigned int storedCount() {
  unsigned int n = 0;
  for (Stored &s : store) if (s.used) n++;
  return n;
}

void collect(const char *sensorId, unsigned long seq, const char *temp, const char *hum, const char *batt,
             const char *audio) {
  Stored *slot = nullptr;
  for (Stored &s : store) {
    if (!s.used) { slot = &s; break; }
  }
  if (!slot) {
    // Full (server unreachable for a long time): drop the oldest reading
    slot = &store[0];
    for (Stored &s : store) if (s.collectedMs < slot->collectedMs) slot = &s;
    Serial.printf("# store full, dropped %s #%lu\n", slot->sensorId, slot->seq);
    droppedCount++;
  }
  slot->used = true;
  copyStr(slot->sensorId, sensorId, sizeof(slot->sensorId));
  slot->seq = seq;
  copyStr(slot->temp, temp, sizeof(slot->temp));
  copyStr(slot->hum, hum, sizeof(slot->hum));
  copyStr(slot->batt, batt, sizeof(slot->batt));
  copyStr(slot->audio, audio, sizeof(slot->audio));
  slot->collectedMs = millis();
  slot->nextTryMs = millis() + randomDelay();
  slot->attempts = 0;
  collectedCount++;
}

void blink(uint8_t led) {
  digitalWrite(led, HIGH);
  delay(20);
  digitalWrite(led, LOW);
}

// Listen before talk, then transmit. Returns false if the channel was busy.
bool sendPacket(const char *text) {
  int16_t cad = radio.scanChannel();
  receivedFlag = false;                            // CAD-done also fires DIO1
  if (cad == RADIOLIB_LORA_DETECTED) {
    radio.startReceive();
    return false;
  }
  digitalWrite(LED_PIN, HIGH);
  int state = radio.transmit(text);
  digitalWrite(LED_PIN, LOW);
  radio.startReceive();
  receivedFlag = false;                            // TX-done also fires DIO1
  if (state != RADIOLIB_ERR_NONE) {
    Serial.printf("# transmit failed, code %d\n", state);
  }
  return true;
}

bool startRadio() {
  SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_CS);

  // Heltec V3's SX1262 has a 1.8 V TCXO; fall back to no-TCXO if a board revision differs.
  const float tcxoTries[] = {1.8, 0.0};
  int16_t state = RADIOLIB_ERR_UNKNOWN;
  for (float tcxo : tcxoTries) {
    state = radio.begin(LORA_FREQUENCY_MHZ, LORA_BANDWIDTH_KHZ, LORA_SPREADING_FACTOR,
                        LORA_CODING_RATE, LORA_SYNC_WORD, LORA_POWER_DBM,
                        LORA_PREAMBLE_SYMBOLS, tcxo);
    if (state == RADIOLIB_ERR_NONE) {
      Serial.printf("# LoRa radio up (TCXO %.1f V)\n", tcxo);
      break;
    }
    Serial.printf("# LoRa init failed with TCXO %.1f V, code %d\n", tcxo, state);
  }
  if (state != RADIOLIB_ERR_NONE) return false;

  radio.setDio2AsRfSwitch(true);                   // DIO2 drives the antenna switch
  radio.setCurrentLimit(140);
  radio.setPacketReceivedAction(setFlag);
  return radio.startReceive() == RADIOLIB_ERR_NONE;
}

// ---- WiFi OTA (all non-blocking; LoRa keeps running throughout) ----

void loadWifiConfig() {
  prefs.begin("hubcfg", true);          // read-only
  wifiSsid = prefs.getString("ssid", "");
  wifiPass = prefs.getString("pass", "");
  otaPass  = prefs.getString("otapass", "");
  prefs.end();
  wifiConfigured = wifiSsid.length() > 0;
}

void saveWifiConfig() {
  prefs.begin("hubcfg", false);
  prefs.putString("ssid", wifiSsid);
  prefs.putString("pass", wifiPass);
  prefs.putString("otapass", otaPass);
  prefs.end();
}

void setupOta() {
  ArduinoOTA.setHostname(hubId);
  if (otaPass.length()) ArduinoOTA.setPassword(otaPass.c_str());
  ArduinoOTA.onStart([]() { Serial.println("# OTA: update starting"); });
  ArduinoOTA.onEnd([]()   { Serial.println("# OTA: done, rebooting"); });
  ArduinoOTA.onError([](ota_error_t e) { Serial.printf("# OTA: error %u\n", e); });
  ArduinoOTA.begin();
  otaStarted = true;
  Serial.printf("# OTA ready: host %s, ip %s%s\n", hubId,
                WiFi.localIP().toString().c_str(),
                otaPass.length() ? ", password set" : ", NO PASSWORD (anyone on this LAN can flash)");
}

// Begin (or restart) the WiFi connection. Non-blocking: the connect finishes in the
// background and serviceWifi() starts OTA once it's up.
void beginWifi() {
  if (!wifiConfigured) return;
  WiFi.persistent(false);               // we manage credentials in our own NVS namespace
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
    WiFi.reconnect();                   // keep trying; office power, so no sleep concerns
  }
}

void reportWifi() {
  if (!wifiConfigured) { Serial.println("# WiFi: not configured (LoRa-only)"); return; }
  bool up = WiFi.status() == WL_CONNECTED;
  Serial.printf("# WiFi: ssid=\"%s\" status=%s%s ota=%s%s\n", wifiSsid.c_str(),
                up ? "connected" : "connecting",
                up ? (" ip=" + WiFi.localIP().toString()).c_str() : "",
                otaStarted ? "ready" : "pending",
                otaPass.length() ? " (password set)" : " (no password)");
}

void setup() {
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  pinMode(VBAT_CTRL_PIN, OUTPUT);
  digitalWrite(VBAT_CTRL_PIN, LOW);
  analogReadResolution(12);

  Serial.begin(115200);
  // Don't block on USB: out in the field there's no host
  for (int i = 0; i < 20 && !Serial; i++) delay(100);

  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(hubId, sizeof(hubId), "HR-%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  randomSeed(esp_random());
  Serial.printf("# Heltec WiFi LoRa 32 V4 yard hub %s starting\n", hubId);

  while (!startRadio()) {
    // Keep retrying so a glitch shows up on the LED/serial instead of a silent hang
    digitalWrite(LED_PIN, HIGH);
    delay(5000);
    digitalWrite(LED_PIN, LOW);
  }
  Serial.println("# Hub ready, waiting for packets");
  blink(LED_PIN);

  loadWifiConfig();
  if (wifiConfigured) beginWifi();
  else Serial.println("# WiFi: no credentials stored; LoRa-only (set with WIFI,<ssid>,<pass>)");
}

// Host sends "SYNC\n"; reply "SYNC,<uptime ms>" (same protocol as tbeam_receiver)
String hostLine;

void handleHostInput() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (hostLine == "SYNC") {
        char up[21];
        Serial.printf("SYNC,%s\n", u64str(uptimeMs(), up));
      } else if (hostLine.startsWith("WIFI,")) {
        String rest = hostLine.substring(5);
        int comma = rest.indexOf(',');
        if (comma > 0) {
          wifiSsid = rest.substring(0, comma);
          wifiPass = rest.substring(comma + 1);   // rest may itself contain commas
          wifiConfigured = true;
          saveWifiConfig();
          WiFi.disconnect(true);
          beginWifi();
          Serial.printf("# WiFi: saved ssid \"%s\", connecting (password not echoed)\n", wifiSsid.c_str());
        } else {
          Serial.println("# usage: WIFI,<ssid>,<password>");
        }
      } else if (hostLine.startsWith("OTAPASS,")) {
        otaPass = hostLine.substring(8);
        saveWifiConfig();
        Serial.printf("# OTA password %s (takes effect on next connect)\n",
                      otaPass.length() ? "set" : "cleared");
        if (otaStarted) { otaStarted = false; WiFi.reconnect(); }
      } else if (hostLine == "WIFI?") {
        reportWifi();
      } else if (hostLine == "WIFIOFF") {
        wifiSsid = ""; wifiPass = ""; wifiConfigured = false; otaStarted = false;
        saveWifiConfig();
        WiFi.disconnect(true);
        WiFi.mode(WIFI_OFF);
        Serial.println("# WiFi: disabled, credentials forgotten (LoRa-only)");
      }
      hostLine = "";
    } else if (hostLine.length() < 160) {   // room for SSID + WPA passphrase (<=63)
      hostLine += c;
    }
  }
}

// A sensor in this yard: collect the reading and start delivering it
void handleSensor(char **f, int n, float rssi, float snr, unsigned long long rxMs) {
  if (!f[0][0] || strlen(f[0]) >= 20 || !isUnsigned(f[1]) || !isNumber(f[2]) || !isNumber(f[3])) {
    Serial.println("# malformed sensor packet");
    return;
  }
  unsigned long seq = strtoul(f[1], nullptr, 10);
  if (alreadySeen('S', f[0], seq)) return;
  const char *batt = (n >= 5 && isUnsigned(f[4])) ? f[4] : "";
  const char *audio = (n == 6 && isAudioField(f[5])) ? f[5] : "";

  // PKT,<sensor id>,<seq>,<temp C>,<humidity %>,<rssi dBm>,<snr dB>,<uptime ms>,<battery mV>,<age s>,<collecting hub>,<audio>
  char rxStr[21];
  Serial.printf("PKT,%s,%lu,%s,%s,%.1f,%.1f,%s,%s,0,%s,%s\n", f[0], seq, f[2], f[3], rssi, snr,
                u64str(rxMs, rxStr), batt, hubId, audio);
  collect(f[0], seq, f[2], f[3], batt, audio);
}

// Another hub's data packet: forward it, or answer it if the server already ACKed it
void handleForwarded(char **f, int n) {
  const char *ageField = f[n - 1];
  if (!f[0][0] || strlen(f[0]) >= 20 || !isUnsigned(f[1]) || !isUnsigned(f[5]) ||
      !isUnsigned(f[7]) || strncmp(f[8], "HR-", 3) != 0 || !isUnsigned(ageField)) {
    Serial.println("# malformed hub packet");
    return;
  }
  unsigned long seq = strtoul(f[1], nullptr, 10);
  int hops = atoi(f[5]);
  unsigned long attempt = strtoul(f[7], nullptr, 10);
  if (alreadySeen('D', f[0], seq, attempt)) return;

  if (isAcked(f[0], seq)) {
    // The collecting hub missed the ACK; repeat it on the server's behalf
    char ack[64];
    snprintf(ack, sizeof(ack), "ACK,%s,%lu,%ld,0", f[0], seq, random(1, 1000000));
    queuePending(ack);
    Serial.printf("# %s #%lu already delivered, re-sending ACK\n", f[0], seq);
    return;
  }
  if (hops >= RELAY_MAX_HOPS) return;

  char text[200];
  if (n == 11) {
    snprintf(text, sizeof(text), "%s,%lu,%s,%s,%s,%d,%s,%lu,%s,%s", f[0], seq, f[2], f[3], f[4],
             hops + 1, hubId, attempt, f[8], f[9]);
  } else {
    snprintf(text, sizeof(text), "%s,%lu,%s,%s,%s,%d,%s,%lu,%s", f[0], seq, f[2], f[3], f[4],
             hops + 1, hubId, attempt, f[8]);
  }
  queuePending(text, true, strtoul(ageField, nullptr, 10), millis());
  Serial.printf("# forwarding %s #%lu (attempt %lu) from %s\n", f[0], seq, attempt, f[6]);
}

// Server ACK: stop retrying that reading, and pass the ACK on toward its collecting hub
void handleAck(char **f, int n) {
  if (n != 5 || !isUnsigned(f[2]) || !isUnsigned(f[3]) || !isUnsigned(f[4])) {
    Serial.println("# malformed ACK");
    return;
  }
  unsigned long seq = strtoul(f[2], nullptr, 10);
  unsigned long ackId = strtoul(f[3], nullptr, 10);
  int hops = atoi(f[4]);
  if (alreadySeen('A', f[1], seq, ackId)) return;
  markAcked(f[1], seq);

  bool mine = false;
  for (Stored &s : store) {
    if (s.used && s.seq == seq && strcmp(s.sensorId, f[1]) == 0) {
      s.used = false;
      mine = true;
      deliveredCount++;
      Serial.printf("# delivered %s #%lu after %u attempt(s)\n", s.sensorId, s.seq, s.attempts);
    }
  }
  if (mine) {
    // The server is reachable again: bring any backlog forward instead of waiting out the backoff
    uint32_t due = millis() + RETRY_GAP_MS;
    for (Stored &s : store) {
      if (s.used && (int32_t)(s.nextTryMs - due) > 0) {
        s.nextTryMs = due;
        due += RETRY_GAP_MS;
      }
    }
  }

  if (hops < ACK_MAX_HOPS) {
    char text[64];
    snprintf(text, sizeof(text), "ACK,%s,%lu,%lu,%d", f[1], seq, ackId, hops + 1);
    queuePending(text);
  }
}

// A ping request from the server ("PING,<target hub id>,<ping id>,<hops>"). If it's for us,
// report immediately (fresh HUB status + expedite any readings still queued) instead of waiting
// for the 30-min cycle. Otherwise forward it toward the target, like any other packet.
void handlePing(char **f, int n) {
  if (n != 4 || strncmp(f[1], "HR-", 3) != 0 || !isUnsigned(f[2]) || !isUnsigned(f[3])) {
    Serial.println("# malformed PING");
    return;
  }
  unsigned long pingId = strtoul(f[2], nullptr, 10);
  int hops = atoi(f[3]);
  if (alreadySeen('P', f[1], pingId)) return;
  if (strcmp(f[1], hubId) == 0) {
    Serial.printf("# ping %lu for us; reporting now\n", pingId);
    queueStatus();                                   // immediate fresh HUB status
    uint32_t due = millis();
    for (Stored &s : store) if (s.used) { s.nextTryMs = due; due += RETRY_GAP_MS; }
    return;
  }
  if (hops >= RELAY_MAX_HOPS) return;
  char text[48];
  snprintf(text, sizeof(text), "PING,%s,%lu,%d", f[1], pingId, hops + 1);
  queuePending(text);
}

// Another hub's status report: pass it on toward the server
void handleHubStatus(char **f, int n) {
  if (n != 10 || strncmp(f[1], "HR-", 3) != 0 || !isUnsigned(f[2]) || !isUnsigned(f[9])) {
    Serial.println("# malformed HUB status");
    return;
  }
  unsigned long seq = strtoul(f[2], nullptr, 10);
  int hops = atoi(f[9]);
  if (strcmp(f[1], hubId) == 0 || alreadySeen('H', f[1], seq)) return;
  if (hops >= RELAY_MAX_HOPS) return;

  char text[100];
  snprintf(text, sizeof(text), "HUB,%s,%s,%s,%s,%s,%s,%s,%s,%d", f[1], f[2], f[3], f[4], f[5],
           f[6], f[7], f[8], hops + 1);
  queuePending(text);
}

void handlePacket() {
  receivedFlag = false;
  unsigned long long rxMs = uptimeMs();

  String payload;
  int state = radio.readData(payload);
  float rssi = radio.getRSSI();
  float snr = radio.getSNR();
  radio.startReceive();

  if (state != RADIOLIB_ERR_NONE) {
    Serial.printf("# LoRa: read failed, code %d\n", state);
    return;
  }
  blink(LED_PIN);

  // Split into fields, keeping empty ones and the sender's own number formatting
  char buf[256];
  copyStr(buf, payload.c_str(), sizeof(buf));
  char *f[12] = {};
  int n = 0;
  for (char *p = buf; n < 12; ) {
    f[n++] = p;
    char *comma = strchr(p, ',');
    if (!comma) break;
    *comma = '\0';
    p = comma + 1;
  }

  if (strcmp(f[0], "ACK") == 0) handleAck(f, n);
  else if (strcmp(f[0], "HUB") == 0) handleHubStatus(f, n);
  else if (strcmp(f[0], "PING") == 0) handlePing(f, n);
  else if ((n == 10 || n == 11) && strncmp(f[6], "HR-", 3) == 0) handleForwarded(f, n);
  else if (n >= 4 && n <= 6) handleSensor(f, n, rssi, snr, rxMs);
  else Serial.println("# LoRa: unrecognized packet \"" + payload + "\"");
}

// One transmission per call, so received packets keep getting serviced in between
void transmitNext() {
  uint32_t now = millis();

  // 1. Packets from other hubs (and our status report)
  for (Pending &p : pending) {
    if (!p.used || (int32_t)(now - p.dueMs) < 0) continue;
    char text[224];
    if (p.addAge) {
      snprintf(text, sizeof(text), "%s,%lu", p.text,
               (unsigned long)(p.ageBase + (now - p.heldSinceMs) / 1000));
    } else {
      copyStr(text, p.text, sizeof(text));
    }
    if (!sendPacket(text)) {
      p.dueMs = now + randomDelay();               // channel busy, back off
      return;
    }
    p.used = false;
    forwardedCount++;
    return;
  }

  // 2. Our own collected readings: first attempt or a due retry
  if (now - lastRetryMs < RETRY_GAP_MS) return;
  for (Stored &s : store) {
    if (!s.used) continue;
    uint32_t ageS = (now - s.collectedMs) / 1000;
    if (ageS > STORE_MAX_AGE_S) {
      Serial.printf("# giving up on %s #%lu after %u attempts\n", s.sensorId, s.seq, s.attempts);
      s.used = false;
      droppedCount++;
      continue;
    }
    if ((int32_t)(now - s.nextTryMs) < 0) continue;

    char text[224];
    snprintf(text, sizeof(text), "%s,%lu,%s,%s,%s,1,%s,%u,%s,%s,%lu", s.sensorId, s.seq, s.temp, s.hum,
             s.batt, hubId, s.attempts + 1, hubId, s.audio, (unsigned long)ageS);
    lastRetryMs = now;
    if (!sendPacket(text)) {
      s.nextTryMs = now + randomDelay();
      return;
    }
    s.attempts++;
    alreadySeen('D', s.sensorId, s.seq, s.attempts);   // ignore other hubs' copies of it
    uint32_t backoffS = RETRY_FIRST_S << min(s.attempts - 1, 6U);
    if (backoffS > RETRY_MAX_S) backoffS = RETRY_MAX_S;
    s.nextTryMs = now + backoffS * 1000 + random(0, backoffS * 250);   // +0-25% jitter
    Serial.printf("# sent %s #%lu attempt %u\n", s.sensorId, s.seq, s.attempts);
    return;
  }
}

void queueStatus() {
  statusSeq++;
  char text[100];
  snprintf(text, sizeof(text), "HUB,%s,%lu,%u,%lu,%lu,%lu,%u,%lu,1", hubId, statusSeq, readBatteryMv(),
           (unsigned long)(uptimeMs() / 1000), collectedCount, deliveredCount, storedCount(), droppedCount);
  alreadySeen('H', hubId, statusSeq);
  queuePending(text);
}

void loop() {
  handleHostInput();
  serviceWifi();

  if (receivedFlag) {
    handlePacket();
  } else {
    transmitNext();
  }

  if ((int32_t)(millis() - nextStatusMs) >= 0) {
    nextStatusMs = millis() + STATUS_INTERVAL_MS + random(0, STATUS_INTERVAL_MS / 10);
    queueStatus();
  }

  if (millis() - lastSerialStatusMs >= 10UL * 60 * 1000 || lastSerialStatusMs == 0) {
    lastSerialStatusMs = millis() | 1;
    Serial.printf("# status: up %lus, battery %u mV, collected %lu, delivered %lu, queued %u, dropped %lu, forwarded %lu\n",
                  (unsigned long)(uptimeMs() / 1000), readBatteryMv(), collectedCount, deliveredCount,
                  storedCount(), droppedCount, forwardedCount);
  }

  delay(5);
}
