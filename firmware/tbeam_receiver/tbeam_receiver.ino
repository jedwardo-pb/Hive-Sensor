// Hive-Sensor server hub for the LilyGO T-Beam Supreme (ESP32-S3 + SX1262, 915 MHz).
//
// Only accepts packets forwarded by the solar yard hubs (rak_relay_hub); sensors heard
// directly are ignored, since the yard hubs do all sensor collection.
//
// Every reading it hears is ACKed over LoRa ("ACK,<sensor id>,<seq>,<ack id>,<hops>");
// the hubs carry the ACK back to the collecting hub, which retries until it gets one.
//
// Two server hubs can run side by side. The primary ACKs straight away; a backup waits
// ~3 s and only ACKs if it didn't hear anyone else ACK that reading, so the pair never
// talk over each other while the primary is healthy. The role is stored in flash and
// set by the logger ("ROLE,PRIMARY" / "ROLE,BACKUP"; the board answers "ROLE,<role>").
//
// Serial lines for monitor/hive_logger.py:
//   PKT,<sensor id>,<seq>,<temp C>,<humidity %>,<rssi dBm>,<snr dB>,<receiver uptime ms>,<battery mV>,<age s>,<collecting hub>,<audio>
//   HUB,<hub id>,<seq>,<battery mV>,<uptime s>,<collected>,<delivered>,<queued>,<dropped>,<hops>,<rssi>,<snr>,<receiver uptime ms>
//   SYNC,<uptime ms>          (reply to the logger's "SYNC" line)
//   ROLE,<PRIMARY|BACKUP>     (reply to "ROLE[,<role>]"; also printed at boot)
//   # ...                     (diagnostics, ignored by the logger)
//
// Arduino IDE settings (Espressif "esp32" board package):
//   Board: ESP32S3 Dev Module     USB CDC On Boot: Enabled
//   Flash Size: 8MB               PSRAM: OPI PSRAM
// Library needed besides RadioLib: "XPowersLib" (Lewis He) for the AXP2101 power chip.
//
// Library needed for the 1.3" SH1106 OLED: "Adafruit SH110X" (+ Adafruit GFX).
// The OLED shows the most recent packet; the serial output is unchanged.

#include <Wire.h>
#include <SPI.h>
#include <RadioLib.h>
#include <esp_timer.h>
#include <Preferences.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SH110X.h>

#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>

// ---- LoRa settings: must match the sensor (RadioLib ConfigLoRa_t defaults + 915 MHz) ----
#define LORA_FREQUENCY_MHZ 915.0
#define LORA_BANDWIDTH_KHZ 125.0
#define LORA_SPREADING_FACTOR 9
#define LORA_CODING_RATE 7          // 4/7
#define LORA_SYNC_WORD 0x12         // RadioLib private sync word
#define LORA_POWER_DBM 22           // ACKs must reach the yard hubs
#define LORA_PREAMBLE_SYMBOLS 8
#define ACK_SUPPRESS_MS 10000       // one ACK per reading per 10 s, however many hubs deliver it
#define BACKUP_ACK_DELAY_MS 2500    // backup waits this long (+0-1 s) for the primary's ACK

// ---- T-Beam Supreme pins (verify against LilyGO's T-Beam-Supreme examples if init fails) ----
#define PMU_SDA 42
#define PMU_SCL 41
#define LORA_SCK 12
#define LORA_MISO 13
#define LORA_MOSI 11
#define LORA_CS 10
#define LORA_RST 5
#define LORA_DIO1 1
#define LORA_BUSY 4
#define OLED_SDA 17
#define OLED_SCL 18
#define OLED_ADDR 0x3D          // this board's SH1106 answers at 0x3D (something else also ACKs 0x3C)

XPowersPMU PMU;
SX1262 radio = new Module(LORA_CS, LORA_DIO1, LORA_RST, LORA_BUSY);
Adafruit_SH1106G display(128, 64, &Wire, -1);
bool displayOk = false;
bool backupRole = false;            // loaded from flash; see setRole()
Preferences prefs;

// Most recent good packet, for the OLED
struct {
  bool valid = false;
  char sensorId[20];
  unsigned long seq;
  float temperature, humidity, rssi, snr;
  unsigned int batteryMv;           // 0 = sensor didn't report one
  unsigned long long rxMs;
} lastPkt;
unsigned long packetCount = 0;
unsigned long long lastDrawMs = 0;

// Set by the radio's interrupt when a packet has fully arrived
volatile bool receivedFlag = false;

void IRAM_ATTR setFlag(void) {
  receivedFlag = true;
}

// Milliseconds since boot (64-bit, never wraps). Every PKT line is stamped with this
// so the logger can recover the true receive time even if output sat in a buffer.
unsigned long long uptimeMs() {
  return esp_timer_get_time() / 1000ULL;
}

// The LoRa radio is powered from an AXP2101 rail that is off until we switch it on.
bool powerUpRadio() {
  if (!PMU.begin(Wire1, AXP2101_SLAVE_ADDRESS, PMU_SDA, PMU_SCL)) {
    return false;
  }
  PMU.disableTSPinMeasure();                       // no battery thermistor on this board
  // LilyGO's T-Beam Supreme examples power the LoRa radio from ALDO3 and the
  // sensor/OLED bus from ALDO1/ALDO2. Turn all three on so the radio doesn't depend
  // on whatever state a previous firmware (e.g. Meshtastic) left the PMU in.
  PMU.setALDO1Voltage(3300);
  PMU.enableALDO1();
  PMU.setALDO2Voltage(3300);
  PMU.enableALDO2();
  PMU.setALDO3Voltage(3300);
  PMU.enableALDO3();
  delay(200);                                      // let the radio come out of reset
  return true;
}

// Show up to four lines of plain status text (startup and error screens)
void showStatus(const char *l1, const char *l2 = "", const char *l3 = "", const char *l4 = "") {
  if (!displayOk) return;
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SH110X_WHITE);
  display.setCursor(0, 0);
  display.println(l1);
  display.println();
  display.println(l2);
  display.println(l3);
  display.println(l4);
  display.display();
}

// "42s", "12m05s", "3h07m"
void formatAge(unsigned long long ms, char *out, size_t len) {
  unsigned long s = ms / 1000;
  if (s < 60) snprintf(out, len, "%lus", s);
  else if (s < 3600) snprintf(out, len, "%lum%02lus", s / 60, s % 60);
  else snprintf(out, len, "%luh%02lum", s / 3600, (s / 60) % 60);
}

void drawScreen() {
  if (!displayOk) return;
  char buf[24];
  display.clearDisplay();
  display.setTextColor(SH110X_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print(backupRole ? "Server BACKUP" : "Server PRIMARY");
  snprintf(buf, sizeof(buf), "%lu", packetCount);
  display.setCursor(128 - strlen(buf) * 6, 0);
  display.print(buf);

  if (!lastPkt.valid) {
    display.setCursor(0, 24);
    display.println("Waiting for packets");
    formatAge(uptimeMs(), buf, sizeof(buf));
    display.setCursor(0, 40);
    display.print("up ");
    display.print(buf);
    display.display();
    return;
  }

  display.setCursor(0, 12);
  display.print(lastPkt.sensorId);

  display.setTextSize(2);
  display.setCursor(0, 24);
  snprintf(buf, sizeof(buf), "%.1fC %.0f%%", lastPkt.temperature, lastPkt.humidity);
  display.print(buf);

  display.setTextSize(1);
  display.setCursor(0, 44);
  snprintf(buf, sizeof(buf), "RSSI %.0f SNR %.1f", lastPkt.rssi, lastPkt.snr);
  display.print(buf);

  display.setCursor(0, 56);
  char age[12];
  formatAge(uptimeMs() - lastPkt.rxMs, age, sizeof(age));
  if (lastPkt.batteryMv) {
    snprintf(buf, sizeof(buf), "#%lu %.2fV %s ago", lastPkt.seq, lastPkt.batteryMv / 1000.0, age);
  } else {
    snprintf(buf, sizeof(buf), "#%lu  %s ago", lastPkt.seq, age);
  }
  display.print(buf);

  display.display();
}

bool startRadio() {
  SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_CS);

  // The T-Beam's SX1262 has a TCXO on DIO3 (1.8 V). If that ever fails on a board
  // revision, fall back to running without a TCXO.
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
  if (state != RADIOLIB_ERR_NONE) {
    return false;
  }

  radio.setDio2AsRfSwitch(true);                   // DIO2 drives the antenna switch
  radio.setCurrentLimit(140);
  radio.setPacketReceivedAction(setFlag);
  return radio.startReceive() == RADIOLIB_ERR_NONE;
}

void setup() {
  Serial.begin(115200);
  delay(1500);                                     // give USB CDC a moment to enumerate
  Serial.println("# T-Beam Supreme receiver starting");
  prefs.begin("hive", false);
  backupRole = prefs.getBool("backup", false);
  Serial.printf("ROLE,%s\n", backupRole ? "BACKUP" : "PRIMARY");

  bool pmuOk = powerUpRadio();
  if (!pmuOk) {
    Serial.println("# PMU (AXP2101) init failed - check PMU_SDA/PMU_SCL");
  }

  // OLED shares no bus with the PMU; it sits on its own I2C pins
  Wire.begin(OLED_SDA, OLED_SCL);
  displayOk = display.begin(OLED_ADDR, true);
  if (displayOk) {
    display.setRotation(0);
    showStatus("Hive hub", "Starting...", pmuOk ? "" : "PMU init failed!");
  } else {
    Serial.println("# OLED not found at 0x3D - check OLED_SDA/OLED_SCL");
  }

  if (!startRadio()) {
    Serial.println("# LoRa radio init failed");
    showStatus("Hive hub", "LoRa radio init", "FAILED - retrying");
    // Keep retrying so a wiring or power glitch shows up in the log instead of a silent hang
    for (;;) {
      delay(5000);
      Serial.println("# LoRa radio still down, retrying");
      powerUpRadio();
      if (startRadio()) break;
    }
  }
  Serial.println("# Receiver ready, waiting for packets");
  drawScreen();
}

// Host sends "SYNC\n"; reply "SYNC,<uptime ms>" so it can map our clock to wall time
String hostLine;

void handleHostInput() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (hostLine == "SYNC") {
        Serial.printf("SYNC,%llu\n", uptimeMs());
      } else if (hostLine.startsWith("ROLE")) {
        if (hostLine == "ROLE,PRIMARY" || hostLine == "ROLE,BACKUP") {
          bool backup = hostLine == "ROLE,BACKUP";
          if (backup != backupRole) {
            backupRole = backup;
            prefs.putBool("backup", backupRole);
            drawScreen();
          }
        }
        Serial.printf("ROLE,%s\n", backupRole ? "BACKUP" : "PRIMARY");
      }
      hostLine = "";
    } else if (hostLine.length() < 32) {
      hostLine += c;
    }
  }
}

// ACKs waiting to go out (sent after a short random wait, listen-before-talk)
struct PendingAck {
  bool used;
  char sensorId[20];
  unsigned long seq;
  char text[64];
  unsigned long long dueMs;
} pendingAcks[8];

// Recently ACKed readings, so two hubs delivering the same attempt don't cost two ACKs
struct RecentAck {
  char sensorId[20];
  unsigned long seq;
  unsigned long long atMs;
} recentAcks[16];
int recentAckNext = 0;

void queueAck(const char *sensorId, unsigned long seq) {
  unsigned long long now = uptimeMs();
  for (RecentAck &r : recentAcks) {
    if (r.sensorId[0] && r.seq == seq && now - r.atMs < ACK_SUPPRESS_MS && strcmp(r.sensorId, sensorId) == 0) {
      return;
    }
  }
  RecentAck &r = recentAcks[recentAckNext];
  recentAckNext = (recentAckNext + 1) % 16;
  strncpy(r.sensorId, sensorId, sizeof(r.sensorId) - 1);
  r.sensorId[sizeof(r.sensorId) - 1] = '\0';
  r.seq = seq;
  r.atMs = now;

  for (PendingAck &a : pendingAcks) {
    if (!a.used) {
      // ACK,<sensor id>,<seq>,<ack id>,<hops>
      snprintf(a.text, sizeof(a.text), "ACK,%s,%lu,%lu,0", sensorId, seq, (unsigned long)(esp_random() % 1000000));
      strncpy(a.sensorId, sensorId, sizeof(a.sensorId) - 1);
      a.sensorId[sizeof(a.sensorId) - 1] = '\0';
      a.seq = seq;
      a.dueMs = now + (backupRole ? BACKUP_ACK_DELAY_MS + esp_random() % 1000 : 100 + esp_random() % 300);
      a.used = true;
      return;
    }
  }
  Serial.println("# ACK queue full");
}

// Someone else (the other server hub, or a yard hub repeating it) already ACKed this reading
void cancelAck(const char *sensorId, unsigned long seq) {
  for (PendingAck &a : pendingAcks) {
    if (a.used && a.seq == seq && strcmp(a.sensorId, sensorId) == 0) {
      a.used = false;
      Serial.printf("# %s #%lu already ACKed by another server, skipping ours\n", sensorId, seq);
    }
  }
}

void sendDueAck() {
  unsigned long long now = uptimeMs();
  for (PendingAck &a : pendingAcks) {
    if (!a.used || now < a.dueMs) continue;
    int16_t cad = radio.scanChannel();
    receivedFlag = false;                          // CAD-done also fires DIO1
    if (cad == RADIOLIB_LORA_DETECTED) {
      a.dueMs = now + 200 + esp_random() % 800;    // channel busy, back off
      radio.startReceive();
      return;
    }
    int state = radio.transmit(a.text);
    radio.startReceive();
    receivedFlag = false;                          // TX-done also fires DIO1
    if (state != RADIOLIB_ERR_NONE) {
      Serial.printf("# ACK transmit failed, code %d\n", state);
    }
    a.used = false;
    return;
  }
}

// HUB,<hub id>,<seq>,<battery mV>,<uptime s>,<collected>,<delivered>,<queued>,<dropped>,<hops>
void handleHubStatus(char **f, int n, float rssi, float snr, unsigned long long rxMs) {
  if (n != 10 || strncmp(f[1], "HR-", 3) != 0) {
    Serial.println("# LoRa: malformed HUB status");
    return;
  }
  // Every hub in range may forward it; only report each (hub, seq) once
  static struct { char id[20]; unsigned long seq; } seenHubs[16];
  static int seenNext = 0;
  unsigned long seq = strtoul(f[2], nullptr, 10);
  for (auto &h : seenHubs) {
    if (h.seq == seq && strcmp(h.id, f[1]) == 0) return;
  }
  strncpy(seenHubs[seenNext].id, f[1], sizeof(seenHubs[0].id) - 1);
  seenHubs[seenNext].seq = seq;
  seenNext = (seenNext + 1) % 16;

  // HUB,<hub id>,<seq>,<battery mV>,<uptime s>,<collected>,<delivered>,<queued>,<dropped>,<hops>,<rssi>,<snr>,<receiver uptime ms>
  Serial.printf("HUB,%s,%s,%s,%s,%s,%s,%s,%s,%s,%.1f,%.1f,%llu\n", f[1], f[2], f[3], f[4], f[5], f[6],
                f[7], f[8], f[9], rssi, snr, rxMs);
}

// <sensor id>,<seq>,<temp C>,<humidity %>,<battery mV>,<hops>,<hub id>,<attempt>,<collecting hub>[,<audio>],<age s>
void handleReading(char **f, int n, float rssi, float snr, unsigned long long rxMs, const String &payload) {
  char *end;
  unsigned long seq = strtoul(f[1], &end, 10);
  if (!f[0][0] || strlen(f[0]) >= 20 || !f[1][0] || *end || !f[2][0] || !f[3][0] || strncmp(f[6], "HR-", 3) != 0) {
    Serial.println("# LoRa: malformed hub payload \"" + payload + "\"");
    return;
  }
  const char *sensorId = f[0];
  float temperature = atof(f[2]);
  float humidity = atof(f[3]);
  unsigned int batteryMv = f[4][0] ? atoi(f[4]) : 0;
  int hops = atoi(f[5]);
  const char *hubId = f[6];
  unsigned long attempt = (n >= 8) ? strtoul(f[7], nullptr, 10) : 1;
  // Older hub firmware sent <age s> in place of <collecting hub>, and was always the collector
  bool hasCollector = n >= 10 && strncmp(f[8], "HR-", 3) == 0;
  const char *collector = hasCollector ? f[8] : hubId;
  unsigned long ageS = hasCollector ? strtoul(f[n - 1], nullptr, 10) : (n >= 9 ? strtoul(f[8], nullptr, 10) : 0);
  // Audio block from sensors with a microphone ("<sound dB>|<peak Hz>|<band dB>|..."), via hubs
  // new enough to carry it. Passed to the logger as-is; only digits . - | are allowed through.
  char sound[64] = "";
  if (hasCollector && n == 11 && strlen(f[9]) < sizeof(sound) && strspn(f[9], "0123456789.-|") == strlen(f[9])) {
    strcpy(sound, f[9]);
  }

  // PKT,<sensor id>,<seq>,<temp C>,<humidity %>,<rssi dBm>,<snr dB>,<receiver uptime ms>,<battery mV>,<age s>,<collecting hub>,<audio>
  // (battery/audio empty when the sensor didn't send one; rssi/snr are of the last hub hop;
  // age = how long before rx the hub collected it, so late retries keep their real time)
  char battery[8] = "";
  if (batteryMv) snprintf(battery, sizeof(battery), "%u", batteryMv);
  Serial.printf("PKT,%s,%lu,%.2f,%.2f,%.1f,%.1f,%llu,%s,%lu,%s,%s\n", sensorId, seq, temperature, humidity,
                rssi, snr, rxMs, battery, ageS, collector, sound);
  Serial.printf("# via %s (%d hop%s, attempt %lu)\n", hubId, hops, hops == 1 ? "" : "s", attempt);

  queueAck(sensorId, seq);

  lastPkt.valid = true;
  strncpy(lastPkt.sensorId, sensorId, sizeof(lastPkt.sensorId));
  lastPkt.seq = seq;
  lastPkt.temperature = temperature;
  lastPkt.humidity = humidity;
  lastPkt.rssi = rssi;
  lastPkt.snr = snr;
  lastPkt.batteryMv = batteryMv;
  lastPkt.rxMs = (ageS * 1000ULL < rxMs) ? rxMs - ageS * 1000ULL : 0;
  packetCount++;
  drawScreen();
}

void loop() {
  handleHostInput();

  // Refresh once a second so the "ago" counter ticks
  if (uptimeMs() - lastDrawMs >= 1000) {
    lastDrawMs = uptimeMs();
    drawScreen();
  }

  if (!receivedFlag) {
    sendDueAck();
    delay(1);
    return;
  }
  receivedFlag = false;
  unsigned long long rxMs = uptimeMs();

  String payload;
  int state = radio.readData(payload);
  float rssi = radio.getRSSI();
  float snr = radio.getSNR();

  // Radio must go back into listening mode after every read
  radio.startReceive();

  if (state != RADIOLIB_ERR_NONE) {
    Serial.print("# LoRa: read failed, code ");
    Serial.println(state);
    return;
  }

  // Split by hand so empty fields survive
  char buf[256];
  strncpy(buf, payload.c_str(), sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  char *f[12] = {};
  int n = 0;
  for (char *p = buf; n < 12; ) {
    f[n++] = p;
    char *comma = strchr(p, ',');
    if (!comma) break;
    *comma = '\0';
    p = comma + 1;
  }

  if (strcmp(f[0], "ACK") == 0) {
    if (n == 5) cancelAck(f[1], strtoul(f[2], nullptr, 10));
    return;
  } else if (strcmp(f[0], "HUB") == 0) {
    handleHubStatus(f, n, rssi, snr, rxMs);
  } else if (n >= 7) {
    handleReading(f, n, rssi, snr, rxMs, payload);
  } else {
    // Plain sensor packet heard directly (or garbage): only yard hubs feed the server
    Serial.println("# LoRa: ignored non-hub packet \"" + payload + "\"");
  }
}
