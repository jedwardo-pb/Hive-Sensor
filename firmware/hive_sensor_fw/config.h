#pragma once
// ---------------------------------------------------------------------------
// Every tunable for the hive sensor lives here.
// It sends the plain-text packets every hub in this folder understands.
// ---------------------------------------------------------------------------

// ---- Radio (must match every hub exactly) ---------------------------------
// These equal RadioLib's ConfigLoRa_t defaults, which the deployed sensor and
// hubs use; only the frequency and TX power are set explicitly.
#define CFG_LORA_FREQ_MHZ     915.0f   // US 915 MHz ISM (use 868.0 for EU)
#define CFG_LORA_TX_DBM       10       // deployed sensor uses the 10 dBm default; bench 'txpower' overrides
// Bandwidth 125 kHz, SF9, CR 4/7, sync 0x12 (private), preamble 8, CRC on,
// explicit header - all inherited from ConfigLoRa_t defaults, do not diverge.

// ---- Reporting cadence -----------------------------------------------------
#define CFG_REPORT_INTERVAL_MIN   30     // legacy/default period when time is unknown (bench 'interval' overrides)
#define CFG_INTERVAL_JITTER_PCT   10     // +0..10% random jitter per cycle so nodes don't lock step
#define CFG_ACK_UNUSED            1      // live hubs are fire-and-forget; no downlink ACK/time-sync

// ---- v3.0 day/night cadence (used once the clock is known) -----------------
// The sensor computes local sunrise/sunset on-device and reports fast by day,
// slow at night. If the clock has never been set (cold boot, battery swap)
// it falls back to CFG_REPORT_INTERVAL_MIN until the next noon WiFi sync.
#define CFG_DAYNIGHT_ENABLE       1
#define CFG_DAY_INTERVAL_MIN      30     // daylight report period (overridable via sync/bench)
#define CFG_NIGHT_INTERVAL_MIN    120    // night report period    (overridable via sync/bench)

// Location for the sunrise/sunset calc. CHANGE THIS to your own yard (one decimal is plenty).
// The default is the middle of the USA, US Central time.
// West longitude is negative. DST handled in solartime.h (US rules).
#define CFG_SITE_LAT              39.8
#define CFG_SITE_LON             -98.6
#define CFG_TZ_STD_OFFSET_H       -6      // CST = UTC-6 (CDT = UTC-5 applied automatically)
#define CFG_TZ_USE_DST            1

// ---- v3.0 midday WiFi sync (time + config + OTA) ---------------------------
// Once a day, near local noon, the sensor brings up WiFi, joins the yard hub's
// SoftAP and pulls the time, any pending config, and (IP-backhaul yards) a
// firmware image. One WiFi wake/day is cheap next to the LoRa cycles.
#define CFG_SYNC_ENABLE           1
#define CFG_SYNC_HOUR_LOCAL       12      // target local hour (noon)
#define CFG_SYNC_WINDOW_MIN       60      // wake to sync anywhere in [noon, noon+window]
#define CFG_FW_VERSION            "3.0.0" // reported to the hub for OTA comparison
#ifdef PCB_V3B
#define CFG_FW_VARIANT            "v3b"   // which image the hub should hand us
#else
#define CFG_FW_VARIANT            "v2.2"
#endif
#define CFG_HUB_AP_SSID           "HIVE-SYNC"   // the WiFi hub's sync network; same as SYNC_AP_SSID there
// Choose your own password (8 to 63 characters). It must be the same in the sensors
// and in every WiFi hub (SYNC_AP_PASS in wifi_hub_v3 / wifi_hub_v4). It won't build until you set one,
// because anyone who knows it can send the sensors new firmware.
#ifndef CFG_HUB_AP_PASS
#define CFG_HUB_AP_PASS           ""
#endif
static_assert(sizeof(CFG_HUB_AP_PASS) > 8, "Set CFG_HUB_AP_PASS in config.h: your own password, 8 characters or more");
#define CFG_HUB_HTTP_BASE         "http://192.168.4.1" // ESP32 SoftAP gateway
#define CFG_WIFI_CONNECT_MS       20000   // give up joining the hub AP after this
#define CFG_SYNC_HTTP_MS          8000     // per-request HTTP timeout

// ---- Audio (KEEP the current 6-band format - the logger/dashboard depend on it) ----
#define CFG_MIC_SAMPLE_RATE   16000
#define CFG_MIC_WINDOW        4096       // FFT size: 0.256 s/window, 3.9 Hz bins (matches deployed sensor)
#define CFG_MIC_WARMUP_MS     150        // discard the mic's power-up transient
#define CFG_AUDIO_WINDOWS     8          // ~2 s of analysis per report (8 x 0.256 s)
#define CFG_MIC_DBFS_TO_SPL   120.0      // INMP441 ~-26 dBFS @ 94 dB SPL (uncalibrated estimate)
#define CFG_MIC_FULL_SCALE    8388608.0  // 24-bit full scale
// 6 bands (7 edges). MUST stay equal to AUDIO_BAND_EDGES in monitor/hive_logger.py.
#define CFG_AUDIO_BANDS       6
#define CFG_AUDIO_BAND_EDGES  {100, 200, 300, 400, 500, 700, 1000}
#define CFG_PEAK_MIN_HZ       100
#define CFG_PEAK_MAX_HZ       1000

// ---- Battery rules (mV) ----------------------------------------------------
#define CFG_VBAT_MULTIPLIER       4.9    // calibrate against a meter, then set here
#define CFG_BATT_SKIP_AUDIO_MV    3500   // below: skip audio (flag it)
#define CFG_BATT_DOUBLE_INT_MV    3400   // below: also double the report interval
#define CFG_BATT_CRITICAL_MV      3300   // below: one last packet, then sleep 6 h at a time
#define CFG_BATT_CRITICAL_SLEEP_H 6

// ---- Behaviour -------------------------------------------------------------
#define CFG_CPU_MHZ           80         // lower clock to save power; radio/I2S unaffected
#define CFG_SHT_TRY_0X45      1          // ADR floats on this board: fall back to 0x45
#define CFG_BENCH_WAIT_MS     3000       // after boot, listen this long for a 'bench' command
#define CFG_BENCH_PRINT_MS    5000       // bench mode: print a readable line this often
#define CFG_ACK_WIN_MS        0          // no ACK listen window (fire-and-forget on current net)

// ---- NVS (Preferences) -----------------------------------------------------
#define CFG_NVS_NAMESPACE     "hivecfg"
