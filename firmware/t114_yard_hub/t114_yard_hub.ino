// Hive-Sensor solar yard hub for the Heltec Mesh Node T114 (HT-n5262:
// nRF52840 + SX1262, 915 MHz). Ported from the RAK4631 yard hub; the
// collect/relay/ACK/status/host logic is identical, only the board I/O differs.
//
// Collects readings from the sensors in its yard and gets them to the server hub
// (tbeam_receiver), directly or through other yard hubs. Every hub runs this same firmware.
//
// Packets on the air (all comma-separated text):
//   Sensor -> hub:   <sensor id>,<seq>,<temp C>,<humidity %>[,<battery mV>[,<audio>]]
//   Hub -> hubs:     <sensor id>,<seq>,<temp C>,<humidity %>,<battery mV>,<hops>,<hub id>,<attempt>,<collecting hub>,<audio>,<age s>
//                    (older hub firmware omits <audio>; both forms are forwarded as received)
//   <audio> is carried through unparsed, so the sensors' sound analysis can change without
//   reflashing hubs: today "<sound dB>|<peak Hz>|<band dB>|..." (digits . - | only, < 64 chars).
//   Server -> hubs:  ACK,<sensor id>,<seq>,<ack id>,<hops>
//   Hub status:      HUB,<hub id>,<seq>,<battery mV>,<uptime s>,<collected>,<delivered>,<queued>,<dropped>,<hops>
//
// Delivery: the hub that hears a sensor directly ("collecting hub") keeps the reading
// and re-sends it with exponential backoff (30 s .. 30 min, up to 24 h) until the
// server's ACK makes it back. <age s> is how long ago the reading was collected, so
// the server can stamp late deliveries with the real reading time.
//
// Forwarding: every hub re-broadcasts each data/ACK/status packet it hasn't seen
// before, once, after a short random wait, up to a hop limit. Data is de-duplicated
// per (sensor, seq, attempt) so retries still get through. The <hub id> field is
// always the last hub that transmitted it; <collecting hub> never changes, so the
// server knows which yard the reading came from.
//
// The collection queue lives in RAM: a hub that loses power drops readings it
// hasn't delivered yet.
//
// arduino-cli: board package "Heltec_nRF52:Heltec_nRF52"
//   --fqbn Heltec_nRF52:Heltec_nRF52:HT-n5262         (library: RadioLib)

#include <SPI.h>
#include <RadioLib.h>

// ---- LoRa settings: must match the sensors and the server hub ----
#define LORA_FREQUENCY_MHZ 915.0
#define LORA_BANDWIDTH_KHZ 125.0
#define LORA_SPREADING_FACTOR 9
#define LORA_CODING_RATE 7          // 4/7
#define LORA_SYNC_WORD 0x12         // RadioLib private sync word
#define LORA_POWER_DBM 22           // full power to reach the next hub
#define LORA_PREAMBLE_SYMBOLS 8
#define LORA_TCXO_V 1.8             // T114 SX1262 has a 1.8 V TCXO (board-config.h)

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

// ---- Heltec T114 internal SX1262 wiring (from the core's board-config.h) ----
// The radio sits on the default SPI bus (SCK 19 / MISO 23 / MOSI 22 = NRF_SPIM2).
#define LORA_CS   24
#define LORA_SCK  19
#define LORA_MOSI 22
#define LORA_MISO 23
#define LORA_RST  18
#define LORA_BUSY 17
#define LORA_DIO1 20

// ---- Status LED: the T114 has a single LED on pin 35 (LED_BUILTIN) ----
#define STATUS_LED LED_BUILTIN

// ---- Battery: PIN_BAT_ADC through the on-board divider, gated by PIN_BAT_ADC_CTL ----
// T114: drive the control pin HIGH to enable the divider, read, then drive it LOW.
// mv = adc * (3000/4096) * BAT_AMPLIFY   (12-bit, 3.0 V internal ref; BAT_AMPLIFY in variant.h)
#define VBAT_MV_PER_LSB (3000.0 / 4096)

SPIClass loraSpi(NRF_SPIM2, LORA_MISO, LORA_SCK, LORA_MOSI);
SX1262 radio = new Module(LORA_CS, LORA_DIO1, LORA_RST, LORA_BUSY, loraSpi);

char hubId[20];                     // "HR-<device id>"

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

void setFlag(void) {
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

// The nRF52 core's printf has no %llu, so 64-bit values are formatted by hand
const char *u64str(unsigned long long v, char *out) {
  char tmp[21];
  int i = 0;
  do { tmp[i++] = '0' + v % 10; v /= 10; } while (v);
  for (int j = 0; j < i; j++) out[j] = tmp[i - 1 - j];
  out[i] = '\0';
  return out;
}

uint16_t readBatteryMv() {
  pinMode(PIN_BAT_ADC_CTL, OUTPUT);
  digitalWrite(PIN_BAT_ADC_CTL, HIGH);            // enable the divider
  delay(10);
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogRead(PIN_BAT_ADC);
  digitalWrite(PIN_BAT_ADC_CTL, LOW);             // disable again to save power
  return (uint16_t)(sum / 16.0 * VBAT_MV_PER_LSB * BAT_AMPLIFY);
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
  digitalWrite(STATUS_LED, HIGH);
  int state = radio.transmit(text);
  digitalWrite(STATUS_LED, LOW);
  radio.startReceive();
  receivedFlag = false;                            // TX-done also fires DIO1
  if (state != RADIOLIB_ERR_NONE) {
    Serial.printf("# transmit failed, code %d\n", state);
  }
  return true;
}

bool startRadio() {
  loraSpi.begin();

  int16_t state = radio.begin(LORA_FREQUENCY_MHZ, LORA_BANDWIDTH_KHZ, LORA_SPREADING_FACTOR,
                              LORA_CODING_RATE, LORA_SYNC_WORD, LORA_POWER_DBM,
                              LORA_PREAMBLE_SYMBOLS, LORA_TCXO_V);
  if (state != RADIOLIB_ERR_NONE) {
    Serial.printf("# LoRa init failed, code %d\n", state);
    return false;
  }
  radio.setDio2AsRfSwitch(true);                   // DIO2 drives the antenna switch
  radio.setCurrentLimit(140);
  radio.setPacketReceivedAction(setFlag);
  return radio.startReceive() == RADIOLIB_ERR_NONE;
}

void setup() {
  pinMode(STATUS_LED, OUTPUT);
  analogReference(AR_INTERNAL_3_0);
  analogReadResolution(12);

  Serial.begin(115200);
  // Don't block on USB: out in the field there's no host
  for (int i = 0; i < 20 && !Serial; i++) delay(100);

  snprintf(hubId, sizeof(hubId), "HR-%08lX%08lX",
           (unsigned long)NRF_FICR->DEVICEID[1], (unsigned long)NRF_FICR->DEVICEID[0]);
  randomSeed(NRF_FICR->DEVICEID[0] ^ analogRead(PIN_BAT_ADC));
  Serial.printf("# Heltec T114 yard hub %s starting\n", hubId);

  while (!startRadio()) {
    // Keep retrying so a glitch shows up on the LED/serial instead of a silent hang
    digitalWrite(STATUS_LED, HIGH);
    delay(5000);
    digitalWrite(STATUS_LED, LOW);
  }
  Serial.println("# Hub ready, waiting for packets");
  blink(STATUS_LED);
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
      }
      hostLine = "";
    } else if (hostLine.length() < 32) {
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
  blink(STATUS_LED);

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

  delay(5);                                        // lets FreeRTOS idle (low power) between polls
}
