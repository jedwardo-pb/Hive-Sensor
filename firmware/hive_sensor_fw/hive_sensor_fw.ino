// ===========================================================================
// Hive sensor firmware (hybrid build)
//   Board : Heltec Wireless Stick Lite V3 (ESP32-S3 + SX1262), v2.2 carrier PCB
//   Reads : SHT3x temp/humidity, INMP441 hive sound (FFT bands), battery
//   Sends : ASCII-CSV LoRa packet, read by every hub in this repository
//           <HS-id>,<seq>,<temp>,<hum>,<battmV>,<dB>|<peakHz>|<b1..b6>
//   Power : deep sleep between reports, Ve-gated sensors, low-battery backoff
//   Bench : hold PRG at boot (or send 'bench' within 3 s) for an interactive mode
//
// Sends are fire-and-forget: the sensor does not listen for the hubs' ACKs.
//
// All tunables are in config.h; the pin map is in pins.h.
// Build: arduino-cli compile/upload --fqbn Heltec-esp32:esp32:heltec_wireless_stick_lite_V3 \
//        --build-property "compiler.cpp.extra_flags=-DWireless_Stick_Lite_V3" -p /dev/ttyUSB0
// ===========================================================================
#include <Wire.h>
#include <SPI.h>
#include <Adafruit_SHT31.h>
#include <RadioLib.h>
#include <ESP_I2S.h>
#include <arduinoFFT.h>
#include <Preferences.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <math.h>
#include <time.h>
#include <sys/time.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>

#include "config.h"
#include "pins.h"
#include "solartime.h"

// Epochs below this (2025-01-01) mean "clock never set" (power loss / fresh).
#define TIME_IS_KNOWN(e)   ((long)(e) > 1735689600L)

// ---- devices --------------------------------------------------------------
Adafruit_SHT31 sht31 = Adafruit_SHT31(&Wire1);
SX1262 radio = new Module(PIN_LORA_NSS, PIN_LORA_DIO1, PIN_LORA_RST, PIN_LORA_BUSY);
I2SClass i2s;
Preferences prefs;

// ---- persisted across deep sleep (cleared on power loss) ------------------
// NOTE: the ESP32 system clock (settimeofday) also survives deep sleep and is
// only lost on power loss, which is exactly when these RTC vars reset too.
RTC_DATA_ATTR uint32_t rtcSeq = 0;
RTC_DATA_ATTR uint32_t rtcBootCount = 0;
RTC_DATA_ATTR int      rtcLastSyncYday = -1;   // local day-of-year of last WiFi sync

// ---- runtime config (defaults from config.h, overridable in NVS/bench) ----
char     sensorId[16];
uint32_t cfgIntervalMin = CFG_REPORT_INTERVAL_MIN;   // fallback when clock unknown
uint32_t cfgDayInt      = CFG_DAY_INTERVAL_MIN;      // daylight cadence
uint32_t cfgNightInt    = CFG_NIGHT_INTERVAL_MIN;    // night cadence
int      cfgTxDbm       = CFG_LORA_TX_DBM;
String   cfgIdOverride  = "";          // hex MAC portion, e.g. "ACA70439F9E4"

// ---- audio analysis state -------------------------------------------------
static const float AUDIO_BAND_EDGES_HZ[] = CFG_AUDIO_BAND_EDGES;
#define BIN_HZ         ((float)CFG_MIC_SAMPLE_RATE / CFG_MIC_WINDOW)
#define PEAK_FIRST_BIN ((int)(CFG_PEAK_MIN_HZ / BIN_HZ))
#define PEAK_LAST_BIN  ((int)(CFG_PEAK_MAX_HZ / BIN_HZ))

int32_t micBuf[256];
float   fftReal[CFG_MIC_WINDOW], fftImag[CFG_MIC_WINDOW];
ArduinoFFT<float> fft(fftReal, fftImag, CFG_MIC_WINDOW, CFG_MIC_SAMPLE_RATE);

double soundEnergySum = 0;
double bandEnergySum[CFG_AUDIO_BANDS];
float  peakSpectrumSum[PEAK_LAST_BIN - PEAK_FIRST_BIN + 1];
unsigned long soundWindows = 0;
float  lastSoundDb = NAN;
float  lastPeakHz  = NAN;

bool shtOk = false;
bool shtAt45 = false;

// ===========================================================================
// Power / sensor rail
// ===========================================================================
void veOn()  { gpio_hold_dis((gpio_num_t)PIN_VE); pinMode(PIN_VE, OUTPUT); digitalWrite(PIN_VE, VE_ON); }
void veOff() { pinMode(PIN_VE, OUTPUT); digitalWrite(PIN_VE, VE_OFF); }

uint16_t readBatteryMv() {
  pinMode(PIN_VBAT_CTRL, OUTPUT);
  digitalWrite(PIN_VBAT_CTRL, VBAT_CTRL_ON);
  delay(10);
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(PIN_VBAT_ADC);
  digitalWrite(PIN_VBAT_CTRL, VBAT_CTRL_OFF);
  return (uint16_t)(sum / 16.0 * CFG_VBAT_MULTIPLIER);
}

// ===========================================================================
// Identity
// ===========================================================================
void computeSensorId() {
  if (cfgIdOverride.length() >= 12) {
    snprintf(sensorId, sizeof(sensorId), "HS-%s", cfgIdOverride.c_str());
    return;
  }
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(sensorId, sizeof(sensorId), "HS-%02X%02X%02X%02X%02X%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

// ===========================================================================
// SHT3x
// ===========================================================================
bool shtBegin() {
  shtAt45 = false;
  if (sht31.begin(0x44)) return (shtOk = true);
#if CFG_SHT_TRY_0X45
  if (sht31.begin(0x45)) { shtAt45 = true; return (shtOk = true); }
#endif
  return (shtOk = false);
}

// Reads temp/humidity into t,h. Returns true if both are valid. Retries once.
bool readSht(float &t, float &h) {
  if (!shtOk) shtBegin();
  for (int attempt = 0; attempt < 2; attempt++) {
    if (!shtOk) { shtBegin(); if (!shtOk) return false; }
    t = sht31.readTemperature();
    h = sht31.readHumidity();
    if (!isnan(t) && !isnan(h)) return true;
    shtOk = false;   // force a re-begin on the retry
  }
  return false;
}

// ===========================================================================
// Audio: one FFT window -> running totals. Returns window dB SPL or NAN.
// (Ported verbatim from the deployed sensor so dB values stay consistent.)
// ===========================================================================
float measureAudio() {
  size_t count = 0;
  double sum = 0;
  while (count < CFG_MIC_WINDOW) {
    size_t bytes = i2s.readBytes((char *)micBuf, sizeof(micBuf));
    if (bytes == 0) return NAN;
    for (size_t i = 0; i < bytes / 4 && count < CFG_MIC_WINDOW; i++) {
      float sample = micBuf[i] >> 8;          // 24-bit sample, MSB-aligned in 32 bits
      fftReal[count++] = sample;
      sum += sample;
    }
  }
  float mean = sum / CFG_MIC_WINDOW;
  double sumSq = 0, windowSq = 0;
  for (int i = 0; i < CFG_MIC_WINDOW; i++) {
    float x = fftReal[i] - mean;
    sumSq += (double)x * x;
    float w = 0.5f - 0.5f * cosf(2 * PI * i / (CFG_MIC_WINDOW - 1));
    windowSq += (double)w * w;
    fftReal[i] = x * w;
    fftImag[i] = 0;
  }
  double meanSquare = sumSq / CFG_MIC_WINDOW;
  if (meanSquare < 4) { lastPeakHz = NAN; return NAN; }

  fft.compute(FFTDirection::Forward);
  double scale = 2.0 / (CFG_MIC_WINDOW * windowSq);
  for (int b = 0; b < CFG_AUDIO_BANDS; b++) {
    int first = ceilf(AUDIO_BAND_EDGES_HZ[b] / BIN_HZ);
    int last  = ceilf(AUDIO_BAND_EDGES_HZ[b + 1] / BIN_HZ) - 1;
    double energy = 0;
    for (int k = first; k <= last; k++)
      energy += (double)fftReal[k] * fftReal[k] + (double)fftImag[k] * fftImag[k];
    bandEnergySum[b] += energy * scale;
  }
  int peakBin = PEAK_FIRST_BIN; float peakPower = -1;
  for (int k = PEAK_FIRST_BIN; k <= PEAK_LAST_BIN; k++) {
    float power = fftReal[k] * fftReal[k] + fftImag[k] * fftImag[k];
    peakSpectrumSum[k - PEAK_FIRST_BIN] += power * scale;
    if (power > peakPower) { peakPower = power; peakBin = k; }
  }
  lastPeakHz = peakBin * BIN_HZ;
  soundEnergySum += meanSquare;
  soundWindows++;
  return 10 * log10(meanSquare / (CFG_MIC_FULL_SCALE * CFG_MIC_FULL_SCALE)) + CFG_MIC_DBFS_TO_SPL;
}

float msToDb(double meanSquare) {
  return 10 * log10(fmax(meanSquare, 1e-3) / (CFG_MIC_FULL_SCALE * CFG_MIC_FULL_SCALE)) + CFG_MIC_DBFS_TO_SPL;
}

void resetAudioAccum() {
  soundEnergySum = 0; soundWindows = 0;
  memset(bandEnergySum, 0, sizeof(bandEnergySum));
  memset(peakSpectrumSum, 0, sizeof(peakSpectrumSum));
}

// "<dB>|<peakHz>|<b1>|..|<b6>" averaged since the last call, then reset. Empty if no mic data.
String takeAudioSummary() {
  String out;
  if (soundWindows) {
    int peak = 0;
    for (int k = 1; k <= PEAK_LAST_BIN - PEAK_FIRST_BIN; k++)
      if (peakSpectrumSum[k] > peakSpectrumSum[peak]) peak = k;
    out = String(msToDb(soundEnergySum / soundWindows), 1) + "|" +
          String((int)roundf((peak + PEAK_FIRST_BIN) * BIN_HZ));
    for (int b = 0; b < CFG_AUDIO_BANDS; b++)
      out += "|" + String(msToDb(bandEnergySum[b] / soundWindows), 1);
  }
  resetAudioAccum();
  return out;
}

bool i2sStart() {
  i2s.setPins(PIN_MIC_SCK, PIN_MIC_WS, -1, PIN_MIC_SD);
  return i2s.begin(I2S_MODE_STD, CFG_MIC_SAMPLE_RATE, I2S_DATA_BIT_WIDTH_32BIT,
                   I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT);
}

// After a deep-sleep TIMER wake the INMP441 + I2S DMA often aren't delivering
// samples yet in the first warm-up window, so the old code bailed to nomic and
// sent an empty audio field (every field cycle). Poll until the DMA actually
// returns data; if it stays empty, tear down and re-init I2S once and retry.
bool i2sCaptureReady() {
  for (int attempt = 0; attempt < 2; attempt++) {
    uint32_t t0 = millis();
    while (millis() - t0 < 400) {
      if (i2s.readBytes((char *)micBuf, sizeof(micBuf)) > 0) return true;
      delay(5);
    }
    i2s.end(); delay(20);                       // DMA never filled: full re-init
    if (!i2sStart()) return false;
    delay(CFG_MIC_WARMUP_MS);
  }
  return false;
}

// Capture ~CFG_AUDIO_WINDOWS windows of audio into the accumulators.
void captureAudio() {
  if (!i2sStart()) { Serial.println("# I2S init failed"); lastSoundDb = NAN; return; }
  delay(CFG_MIC_WARMUP_MS);
  if (!i2sCaptureReady()) {                     // mic produced no data this wake
    Serial.println("# mic: no I2S data after warmup"); i2s.end(); lastSoundDb = NAN; return;
  }
  measureAudio(); resetAudioAccum();           // throw away the warm-up window
  float last = NAN;
  for (int i = 0; i < CFG_AUDIO_WINDOWS; i++) {
    float v = measureAudio();
    if (!isnan(v)) last = v;                    // keep the last VALID window, not a trailing NAN
  }
  lastSoundDb = last;
  i2s.end();
}

// ===========================================================================
// Radio
// ===========================================================================
bool radioInit() {
  SPI.begin(PIN_LORA_SCK, PIN_LORA_MISO, PIN_LORA_MOSI, PIN_LORA_NSS);
  ConfigLoRa_t cfg;                 // defaults: BW125, SF9, CR4/7, sync 0x12, preamble 8
  cfg.frequency = CFG_LORA_FREQ_MHZ;
  cfg.power     = cfgTxDbm;
  int st = radio.begin(cfg);
  if (st != RADIOLIB_ERR_NONE) { Serial.printf("# LoRa init failed (%d)\n", st); return false; }
  return true;
}

String buildPayload(float t, float h, uint16_t batt, const String &audio, uint32_t seq) {
  return String(sensorId) + "," + String(seq) + "," +
         String(t, 2) + "," + String(h, 2) + "," + String(batt) + "," + audio;
}

bool sendPayload(String payload) {
  int st = radio.transmit(payload);
  if (st == RADIOLIB_ERR_NONE) { Serial.println("# TX \"" + payload + "\""); return true; }
  Serial.printf("# TX failed (%d)\n", st);
  return false;
}

// ===========================================================================
// Midday WiFi sync: time + config + OTA, against the yard hub SoftAP.
// All payloads are plain "key=value" tokens (space-separated) so parsing on
// the MCU is trivial and robust; the hub and dashboard speak the same format.
// ===========================================================================
// Value of key in a "a=1 b=2" body, "" if absent.
String kvGet(const String &body, const char *key) {
  String k = String(key) + "=";
  int i = body.indexOf(k);
  if (i < 0) return "";
  i += k.length();
  int e = i;
  while (e < (int)body.length() && body[e] != ' ' && body[e] != '&' &&
         body[e] != '\n' && body[e] != '\r') e++;
  return body.substring(i, e);
}
long kvLong(const String &body, const char *key, long def) {
  String v = kvGet(body, key);
  return v.length() ? v.toInt() : def;
}

String httpGetBody(const String &path) {
  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(CFG_SYNC_HTTP_MS);
  http.setTimeout(CFG_SYNC_HTTP_MS);
  if (!http.begin(client, String(CFG_HUB_HTTP_BASE) + path)) return "";
  int code = http.GET();
  String body = (code == 200) ? http.getString() : "";
  if (code != 200) Serial.printf("# sync: GET %s -> %d\n", path.c_str(), code);
  http.end();
  return body;
}

void applyConfigKv(const String &body) {
  long d = kvLong(body, "day", -1);
  long n = kvLong(body, "night", -1);
  bool changed = false;
  if (d > 0 && (uint32_t)d != cfgDayInt)   { cfgDayInt = d; changed = true; }
  if (n > 0 && (uint32_t)n != cfgNightInt) { cfgNightInt = n; changed = true; }
  if (changed) { saveConfig(); Serial.printf("# sync: config applied day=%lu night=%lu\n",
                 (unsigned long)cfgDayInt, (unsigned long)cfgNightInt); }
  else Serial.println("# sync: config unchanged");
}

// Connect to the hub AP and run time -> config -> OTA. On a successful OTA the
// device reboots inside httpUpdate and never returns here.
bool wifiSync() {
  Serial.printf("# sync: joining %s ...\n", CFG_HUB_AP_SSID);
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.begin(CFG_HUB_AP_SSID, CFG_HUB_AP_PASS);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < CFG_WIFI_CONNECT_MS) delay(100);
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("# sync: hub AP not reachable");
    WiFi.disconnect(true); WiFi.mode(WIFI_OFF); return false;
  }
  Serial.printf("# sync: joined, ip=%s\n", WiFi.localIP().toString().c_str());

  // 1) time
  long epoch = atol(httpGetBody("/time").c_str());
  if (TIME_IS_KNOWN(epoch)) {
    struct timeval tv = { .tv_sec = (time_t)epoch, .tv_usec = 0 };
    settimeofday(&tv, nullptr);
    Serial.printf("# sync: clock set epoch=%ld (local %.2fh)\n", epoch, st_local_hour(epoch));
  } else {
    Serial.println("# sync: no usable time from hub");
  }

  // 2) config
  String cfg = httpGetBody("/config?id=" + String(sensorId) + "&variant=" + CFG_FW_VARIANT);
  if (cfg.length()) applyConfigKv(cfg);

  // 3) firmware (IP-backhaul yards only; hub answers version= empty if none)
  String meta = httpGetBody("/fw/meta?id=" + String(sensorId) +
                            "&variant=" + CFG_FW_VARIANT + "&ver=" + CFG_FW_VERSION);
  String newVer = kvGet(meta, "version");
  if (newVer.length() && newVer != String(CFG_FW_VERSION)) {
    Serial.printf("# sync: OTA %s -> %s\n", CFG_FW_VERSION, newVer.c_str());
    WiFiClient client;
    httpUpdate.rebootOnUpdate(true);
    String url = String(CFG_HUB_HTTP_BASE) + "/fw/image?variant=" + CFG_FW_VARIANT;
    t_httpUpdate_return r = httpUpdate.update(client, url);   // reboots on success
    Serial.printf("# sync: OTA result=%d err=%s\n", (int)r, httpUpdate.getLastErrorString().c_str());
  } else {
    Serial.printf("# sync: firmware current (%s)\n", CFG_FW_VERSION);
  }

  WiFi.disconnect(true); WiFi.mode(WIFI_OFF);
  return true;
}

// Epoch at which today's (or the next) noon sync window opens.
time_t nextSyncWindowOpen(time_t now, bool skipToday) {
  struct tm lt; st_local_tm(now, lt);
  lt.tm_hour = CFG_SYNC_HOUR_LOCAL; lt.tm_min = 0; lt.tm_sec = 0;
  time_t openUtc = st_timegm(lt) - (time_t)st_local_offset_h(now) * 3600;
  if (skipToday || now >= openUtc + (time_t)CFG_SYNC_WINDOW_MIN * 60) openUtc += 86400;
  return openUtc;
}

// True if right now falls in today's noon window and we haven't synced today.
bool shouldSyncNow(time_t now) {
#if !CFG_SYNC_ENABLE
  (void)now; return false;
#else
  if (!TIME_IS_KNOWN(now)) return false;
  float h = st_local_hour(now);
  bool inWindow = (h >= CFG_SYNC_HOUR_LOCAL &&
                   h <  CFG_SYNC_HOUR_LOCAL + CFG_SYNC_WINDOW_MIN / 60.0f);
  struct tm lt; st_local_tm(now, lt);
  return inWindow && (rtcLastSyncYday != lt.tm_yday);
#endif
}

// ===========================================================================
// Deep sleep
// ===========================================================================
uint32_t jitterMs(uint32_t baseMs) { return baseMs + (esp_random() % (baseMs / (100 / CFG_INTERVAL_JITTER_PCT) + 1)); }

// Clamp the chosen sleep so a wake lands inside the next noon window (unless we
// already synced today). With the 30-min daytime cadence this rarely bites,
// but it guarantees a sync even after battery-backoff lengthens the interval.
uint32_t planSleepMinutes(uint32_t desiredMin) {
#if CFG_SYNC_ENABLE
  time_t now = time(nullptr);
  if (TIME_IS_KNOWN(now)) {
    struct tm lt; st_local_tm(now, lt);
    bool syncedToday = (rtcLastSyncYday == lt.tm_yday);
    time_t winOpen = nextSyncWindowOpen(now, syncedToday);
    time_t wakeAt  = now + (time_t)desiredMin * 60;
    if (winOpen < wakeAt) {
      long secs = winOpen - now;
      if (secs < 60) secs = 60;
      return (uint32_t)((secs + 59) / 60);
    }
  }
#endif
  return desiredMin;
}

void goDeepSleep(uint32_t minutes) {
  uint64_t us = (uint64_t)jitterMs(minutes * 60UL * 1000UL) * 1000ULL;
  radio.sleep();
  veOff();
  gpio_hold_en((gpio_num_t)PIN_VE);     // keep sensors off through sleep
  gpio_deep_sleep_hold_en();
  Serial.printf("# deep sleep ~%lu min\n", (unsigned long)minutes);
  Serial.flush();
  esp_sleep_enable_timer_wakeup(us);
  esp_deep_sleep_start();               // never returns
}

// ===========================================================================
// One measure -> send cycle. Returns the interval (min) to sleep afterwards.
// ===========================================================================
uint32_t runCycle(bool benchTx) {
  veOn();
  Wire1.begin(PIN_SHT_SDA, PIN_SHT_SCL);
  // The SHT3x does not ACK on I2C until its Ve rail (and the breakout's
  // pull-ups, also powered from Ve) have settled - about 100 ms on this
  // carrier. A fixed 20 ms wait read it too early and dropped the sensor
  // on every field cycle (bench mode hid it by retrying for seconds).
  // Poll both possible addresses until one answers, capped at ~300 ms.
  for (int k = 0; k < 24; k++) {
    Wire1.beginTransmission(0x44);
    bool ack = (Wire1.endTransmission() == 0);
#if CFG_SHT_TRY_0X45
    if (!ack) { Wire1.beginTransmission(0x45); ack = (Wire1.endTransmission() == 0); }
#endif
    if (ack) break;
    delay(12);
  }

  float t = NAN, h = NAN;
  bool haveSht = readSht(t, h);

  uint16_t batt = readBatteryMv();

  bool skipAudio = (batt > 0 && batt < CFG_BATT_SKIP_AUDIO_MV);
  if (skipAudio) { Serial.println("# low battery - skipping audio"); lastSoundDb = NAN; }
  else captureAudio();

  veOff();

  String audio = skipAudio ? String("") : takeAudioSummary();

  if (haveSht) {
    rtcSeq++;
    String payload = buildPayload(t, h, batt, audio, rtcSeq);
    Serial.printf("# T=%.2fC H=%.2f%% batt=%umV sound=%s%s seq=%lu\n",
                  t, h, batt, isnan(lastSoundDb) ? "nomic" : String(lastSoundDb,1).c_str(),
                  shtAt45 ? " (SHT@0x45)" : "", (unsigned long)rtcSeq);
    sendPayload(payload);
  } else {
    Serial.printf("# no SHT reading (SDA=%d SCL=%d, 0x44/0x45); batt=%umV; not sending\n",
                  PIN_SHT_SDA, PIN_SHT_SCL, batt);
    if (benchTx) {                       // bench: still TX so a receiver can be tested
      rtcSeq++;
      sendPayload(buildPayload(t, h, batt, audio, rtcSeq));
    }
  }

  // base cadence: day/night from on-device sunrise/sunset once the clock is
  // known; otherwise the compiled fallback until the next noon WiFi sync.
  time_t now = time(nullptr);
  uint32_t interval;
#if CFG_DAYNIGHT_ENABLE
  if (TIME_IS_KNOWN(now)) {
    bool day = st_is_daytime(now);
    interval = day ? cfgDayInt : cfgNightInt;
    Serial.printf("# cadence=%s interval=%lumin (local %.2fh)\n",
                  day ? "DAY" : "NIGHT", (unsigned long)interval, st_local_hour(now));
  } else {
    interval = cfgIntervalMin;
    Serial.printf("# cadence=UNKNOWN-TIME interval=%lumin (fallback)\n", (unsigned long)interval);
  }
#else
  interval = cfgIntervalMin;
#endif

  // battery backoff on top of the chosen cadence
  if (batt > 0 && batt < CFG_BATT_CRITICAL_MV) return CFG_BATT_CRITICAL_SLEEP_H * 60;
  if (batt > 0 && batt < CFG_BATT_DOUBLE_INT_MV) interval *= 2;
  return interval;
}

// ===========================================================================
// Bench mode
// ===========================================================================
void i2cScan() {
  Serial.println("# i2c scan (Wire1 SDA/SCL = GPIO" + String(PIN_SHT_SDA) + "/" + String(PIN_SHT_SCL) + "):");
  int n = 0;
  for (uint8_t a = 1; a < 127; a++) {
    Wire1.beginTransmission(a);
    if (Wire1.endTransmission() == 0) { Serial.printf("#   found 0x%02X\n", a); n++; }
  }
  if (!n) Serial.println("#   (none)");
}

void printRadio() {
  Serial.printf("# radio: %.1f MHz, BW125 SF9 CR4/7 sync0x12 preamble8 CRC-on, TX %d dBm\n",
                (double)CFG_LORA_FREQ_MHZ, cfgTxDbm);
}

void printTime() {
  time_t now = time(nullptr);
  if (!TIME_IS_KNOWN(now)) { Serial.println("# time: UNKNOWN (clock not set; fallback cadence)"); return; }
  struct tm lt; st_local_tm(now, lt);
  time_t rise = 0, set = 0; st_sun_rise_set(now, CFG_SITE_LAT, CFG_SITE_LON, rise, set);
  struct tm r, s; st_local_tm(rise, r); st_local_tm(set, s);
  bool day = st_is_daytime(now);
  Serial.printf("# time: epoch=%ld local=%04d-%02d-%02d %02d:%02d:%02d %s  %s\n",
                (long)now, lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                lt.tm_hour, lt.tm_min, lt.tm_sec,
                st_is_dst(now, CFG_TZ_STD_OFFSET_H) ? "CDT" : "CST", day ? "[DAY]" : "[NIGHT]");
  Serial.printf("# sun: rise %02d:%02d  set %02d:%02d local -> day=%lumin night=%lumin\n",
                r.tm_hour, r.tm_min, s.tm_hour, s.tm_min,
                (unsigned long)cfgDayInt, (unsigned long)cfgNightInt);
}

void saveConfig() {
  prefs.begin(CFG_NVS_NAMESPACE, false);
  prefs.putUInt("interval", cfgIntervalMin);
  prefs.putUInt("dayint", cfgDayInt);
  prefs.putUInt("nightint", cfgNightInt);
  prefs.putInt("txdbm", cfgTxDbm);
  prefs.putString("idov", cfgIdOverride);
  prefs.end();
}

void loadConfig() {
  prefs.begin(CFG_NVS_NAMESPACE, true);
  cfgIntervalMin = prefs.getUInt("interval", CFG_REPORT_INTERVAL_MIN);
  cfgDayInt      = prefs.getUInt("dayint", CFG_DAY_INTERVAL_MIN);
  cfgNightInt    = prefs.getUInt("nightint", CFG_NIGHT_INTERVAL_MIN);
  cfgTxDbm       = prefs.getInt("txdbm", CFG_LORA_TX_DBM);
  cfgIdOverride  = prefs.getString("idov", "");
  prefs.end();
}

// audio raw <sec>: stream 16-bit PCM as hex, framed, for tools/capture_audio.py
void audioRaw(int seconds) {
  if (!i2sStart()) { Serial.println("# I2S init failed"); return; }
  delay(CFG_MIC_WARMUP_MS);
  Serial.printf("AUDIO_RAW_START sr=%d bits=16 sec=%d\n", CFG_MIC_SAMPLE_RATE, seconds);
  long target = (long)CFG_MIC_SAMPLE_RATE * seconds;
  long done = 0;
  while (done < target) {
    size_t bytes = i2s.readBytes((char *)micBuf, sizeof(micBuf));
    for (size_t i = 0; i < bytes / 4 && done < target; i++, done++) {
      int16_t s = (int16_t)(micBuf[i] >> 16);   // 24-bit MSB-aligned -> 16-bit
      Serial.printf("%04X", (uint16_t)s);
      if ((done & 0x1F) == 0x1F) Serial.println();
    }
  }
  Serial.println("\nAUDIO_RAW_END");
  i2s.end();
}

void handleBenchCommand(String line) {
  line.trim();
  if (!line.length()) return;
  int sp = line.indexOf(' ');
  String cmd = sp < 0 ? line : line.substring(0, sp);
  String arg = sp < 0 ? ""   : line.substring(sp + 1);
  arg.trim();
  if (cmd == "id")            { cfgIdOverride = arg; computeSensorId(); saveConfig(); Serial.println("# id -> " + String(sensorId)); }
  else if (cmd == "interval") { cfgIntervalMin = arg.toInt(); saveConfig(); Serial.printf("# interval(fallback) -> %lu min\n", (unsigned long)cfgIntervalMin); }
  else if (cmd == "dayint")   { cfgDayInt = arg.toInt(); saveConfig(); Serial.printf("# day interval -> %lu min\n", (unsigned long)cfgDayInt); }
  else if (cmd == "nightint") { cfgNightInt = arg.toInt(); saveConfig(); Serial.printf("# night interval -> %lu min\n", (unsigned long)cfgNightInt); }
  else if (cmd == "txpower")  { cfgTxDbm = arg.toInt(); saveConfig(); radio.setOutputPower(cfgTxDbm); Serial.printf("# txpower -> %d dBm\n", cfgTxDbm); }
  else if (cmd == "radio")    { printRadio(); }
  else if (cmd == "i2cscan")  { i2cScan(); }
  else if (cmd == "vext")     { if (arg == "on") { veOn(); Serial.println("# Ve ON"); } else { veOff(); Serial.println("# Ve OFF"); } }
  else if (cmd == "audio")    { if (arg.startsWith("raw")) { int s = arg.substring(3).toInt(); audioRaw(s > 0 ? s : 2); } }
  else if (cmd == "time")     { if (arg.length()) { long e = atol(arg.c_str()); struct timeval tv = { .tv_sec=(time_t)e, .tv_usec=0 }; settimeofday(&tv,nullptr); Serial.printf("# clock set epoch=%ld\n", e); } printTime(); }
  else if (cmd == "sync")     { Serial.println("# forcing WiFi sync"); bool ok = wifiSync(); if (ok) { struct tm lt; st_local_tm(time(nullptr),lt); rtcLastSyncYday = lt.tm_yday; } }
  else if (cmd == "ver")      { Serial.printf("# fw %s variant %s\n", CFG_FW_VERSION, CFG_FW_VARIANT); printTime(); }
  else if (cmd == "exit")     { Serial.println("# leaving bench; one cycle then sleep"); uint32_t m = planSleepMinutes(runCycle(false)); goDeepSleep(m); }
  else                        { Serial.println("# ? commands: id interval dayint nightint txpower radio i2cscan vext 'audio raw <s>' 'time [epoch]' sync ver exit"); }
}

void benchLoop() {
  Serial.println("# === BENCH MODE ===  (id interval dayint nightint txpower radio i2cscan vext 'audio raw <s>' 'time [epoch]' sync ver exit)");
  printRadio();
  printTime();
  veOn();
  Wire1.begin(PIN_SHT_SDA, PIN_SHT_SCL);
  shtBegin();
  i2cScan();
  unsigned long lastPrint = 0;
  String line;
  for (;;) {
    while (Serial.available()) {
      char c = Serial.read();
      if (c == '\n' || c == '\r') { if (line.length()) { handleBenchCommand(line); line = ""; } }
      else line += c;
    }
    if (millis() - lastPrint >= CFG_BENCH_PRINT_MS) {
      lastPrint = millis();
      float t = NAN, h = NAN; bool ok = readSht(t, h);
      uint16_t batt = readBatteryMv();
      captureAudio();
      String audio = takeAudioSummary();
      String payload = buildPayload(ok ? t : NAN, ok ? h : NAN, batt, audio, rtcSeq + 1);
      Serial.printf("T=%s H=%s batt=%umV sound=%s peak=%sHz\n",
                    ok ? String(t,2).c_str() : "--", ok ? String(h,2).c_str() : "--",
                    batt, isnan(lastSoundDb) ? "nomic" : String(lastSoundDb,1).c_str(),
                    isnan(lastPeakHz) ? "--" : String(lastPeakHz,0).c_str());
      Serial.println("PKT " + payload);
      sendPayload(payload);               // bench always TX so a receiver can be tested
    }
    delay(5);
  }
}

bool benchRequested() {
  // PRG (GPIO0) held low at boot?
  pinMode(PIN_PRG, INPUT_PULLUP);
  delay(5);
  if (digitalRead(PIN_PRG) == LOW) return true;
  // or a 'bench' line on serial within the window
  unsigned long end = millis() + CFG_BENCH_WAIT_MS;
  String line;
  while (millis() < end) {
    while (Serial.available()) {
      char c = Serial.read();
      if (c == '\n' || c == '\r') { line.trim(); if (line == "bench") return true; line = ""; }
      else line += c;
    }
    delay(5);
  }
  return false;
}

// ===========================================================================
void setup() {
  Serial.begin(115200);
  setCpuFrequencyMhz(CFG_CPU_MHZ);
  rtcBootCount++;

  loadConfig();
  computeSensorId();

  pinMode(PIN_VBAT_CTRL, OUTPUT); digitalWrite(PIN_VBAT_CTRL, VBAT_CTRL_OFF);
  analogReadResolution(12);

  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  Serial.printf("\n# %s  boot#%lu  wake=%s\n", sensorId, (unsigned long)rtcBootCount,
                cause == ESP_SLEEP_WAKEUP_TIMER ? "timer" : "power/reset");

  Wire1.begin(PIN_SHT_SDA, PIN_SHT_SCL);

  if (!radioInit()) { /* radio dead: still sleep & retry next cycle */ }

  if (benchRequested()) { benchLoop(); return; }   // never returns

  // Near local noon, run the WiFi sync (time + config + OTA) before the normal
  // reading. A successful OTA reboots inside wifiSync() and never returns.
  time_t now = time(nullptr);
  if (shouldSyncNow(now)) {
    uint16_t b = readBatteryMv();                   // WiFi is power-hungry; don't risk a brownout
    if (b > 0 && b < CFG_BATT_DOUBLE_INT_MV) {
      Serial.printf("# noon window: sync SKIPPED, battery low (%umV) - will retry when charged\n", b);
    } else {
      Serial.println("# noon window: running WiFi sync");
      wifiSync();                                   // reboots inside on a successful OTA
      struct tm lt; st_local_tm(time(nullptr), lt);
      rtcLastSyncYday = lt.tm_yday;                 // mark done only when we actually tried
    }
  }

  uint32_t sleepMin = planSleepMinutes(runCycle(false));
  goDeepSleep(sleepMin);                            // never returns
}

void loop() { /* unreachable: setup() either benches forever or deep-sleeps */ }
