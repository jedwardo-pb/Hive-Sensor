#pragma once
// ---------------------------------------------------------------------------
// solartime.h  -  on-device sunrise/sunset + US-Central local time.
//
// The sensor only ever learns UTC epoch from the yard hub at the noon sync; it
// keeps time across deep sleep in its RTC. From epoch + a fixed site lat/lon it
// decides day vs night (for the report cadence) and local hour (for the sync
// trigger) with no network calls. Header-only so it drops into the sketch.
//
// Sunrise equation: Wikipedia "Sunrise equation" (NOAA low-precision form).
// Accurate to ~1 min, far tighter than the half-hour cadence needs.
// ---------------------------------------------------------------------------
#include <Arduino.h>
#include <math.h>
#include <time.h>

#ifndef CFG_SITE_LAT
#define CFG_SITE_LAT          39.8
#define CFG_SITE_LON         -98.6
#define CFG_TZ_STD_OFFSET_H   -6
#define CFG_TZ_USE_DST        1
#endif

// ---- civil <-> epoch (TZ-free, Howard Hinnant's days_from_civil) ----------
static inline time_t st_days_from_civil(int y, int m, int d) {
  y -= (m <= 2);
  int era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = (unsigned)(y - era * 400);
  unsigned doy = (153 * (unsigned)(m + (m > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (time_t)(era * 146097 + (int)doe - 719468);
}
// struct tm civil fields (interpreted as UTC) -> epoch. Like timegm().
static inline time_t st_timegm(const struct tm &t) {
  time_t days = st_days_from_civil(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
  return days * 86400 + (time_t)t.tm_hour * 3600 + (time_t)t.tm_min * 60 + t.tm_sec;
}

// ---- US DST (2nd Sun Mar 02:00 .. 1st Sun Nov 02:00), local standard ------
// day-of-week for a civil date (Sakamoto), 0=Sun..6=Sat.
static inline int st_dow(int y, int m, int d) {
  static const int t[] = {0,3,2,5,0,3,5,1,4,6,2,4};
  if (m < 3) y -= 1;
  return (y + y/4 - y/100 + y/400 + t[m-1] + d) % 7;
}

// Is US DST in effect at this UTC epoch, given the standard offset? We test the
// LOCAL-standard calendar date, which is all the month/day boundaries need.
static inline bool st_is_dst(time_t epochUtc, int stdOffsetH) {
#if !CFG_TZ_USE_DST
  (void)epochUtc; (void)stdOffsetH; return false;
#else
  time_t stdLocal = epochUtc + (time_t)stdOffsetH * 3600;
  struct tm tmv; gmtime_r(&stdLocal, &tmv);
  int y = tmv.tm_year + 1900, mon = tmv.tm_mon + 1, day = tmv.tm_mday, hr = tmv.tm_hour;
  if (mon < 3 || mon > 11) return false;      // Jan,Feb,Dec: never
  if (mon > 3 && mon < 11) return true;        // Apr..Oct: always
  if (mon == 3) {                              // 2nd Sunday
    int secondSun = 14 - ((st_dow(y,3,1) + 13) % 7);
    if (day > secondSun) return true;
    if (day < secondSun) return false;
    return hr >= 2;
  }
  // November: 1st Sunday
  int firstSun = 7 - ((st_dow(y,11,1) + 6) % 7);
  if (day < firstSun) return true;
  if (day > firstSun) return false;
  return hr < 2;
#endif
}

// Net local UTC offset (hours) including DST, for a given epoch.
static inline int st_local_offset_h(time_t epochUtc) {
  int off = CFG_TZ_STD_OFFSET_H;
  if (st_is_dst(epochUtc, CFG_TZ_STD_OFFSET_H)) off += 1;
  return off;
}

// Local civil time fields for an epoch.
static inline void st_local_tm(time_t epochUtc, struct tm &out) {
  time_t local = epochUtc + (time_t)st_local_offset_h(epochUtc) * 3600;
  gmtime_r(&local, &out);
}

// Local hour as a float (e.g. 12.5 = 12:30). Handy for the sync window.
static inline float st_local_hour(time_t epochUtc) {
  struct tm t; st_local_tm(epochUtc, t);
  return t.tm_hour + t.tm_min / 60.0f + t.tm_sec / 3600.0f;
}

// ---- Sunrise / sunset in UTC epoch, for the local civil date of `epochUtc` -
// Returns false only at extreme latitudes where the sun doesn't rise/set
// (never happens in the lower 48 states). rise/set are UTC epoch seconds.
static inline bool st_sun_rise_set(time_t epochUtc, double latDeg, double lonEastDeg,
                                   time_t &rise, time_t &set) {
  const double RAD = M_PI / 180.0;
  // Julian day number for the local date at solar-noon-ish (use the local date).
  time_t local = epochUtc + (time_t)st_local_offset_h(epochUtc) * 3600;
  double Jdate = (double)local / 86400.0 + 2440587.5;
  double n = floor(Jdate - 2451545.0 + 0.0008 + 0.5);
  double lw = -lonEastDeg;                        // west longitude, degrees
  double Jstar = n - lw / 360.0;                  // mean solar time
  double M = fmod(357.5291 + 0.98560028 * Jstar, 360.0);
  if (M < 0) M += 360.0;
  double Mr = M * RAD;
  double C = 1.9148 * sin(Mr) + 0.0200 * sin(2*Mr) + 0.0003 * sin(3*Mr);
  double lambda = fmod(M + C + 180.0 + 102.9372, 360.0) * RAD;
  double Jtransit = 2451545.0 + Jstar + 0.0053 * sin(Mr) - 0.0069 * sin(2*lambda);
  double decl = asin(sin(lambda) * sin(23.44 * RAD));
  double latR = latDeg * RAD;
  double cosW = (sin(-0.833 * RAD) - sin(latR) * sin(decl)) / (cos(latR) * cos(decl));
  if (cosW > 1.0 || cosW < -1.0) return false;    // polar day/night
  double w = acos(cosW) / RAD;                     // half-day arc, degrees
  double Jrise = Jtransit - w / 360.0;
  double Jset  = Jtransit + w / 360.0;
  rise = (time_t)llround((Jrise - 2440587.5) * 86400.0);
  set  = (time_t)llround((Jset  - 2440587.5) * 86400.0);
  return true;
}

// Is it daylight right now at the site? Unknown time -> caller decides.
static inline bool st_is_daytime(time_t epochUtc) {
  time_t rise, set;
  if (!st_sun_rise_set(epochUtc, CFG_SITE_LAT, CFG_SITE_LON, rise, set)) return true;
  return (epochUtc >= rise && epochUtc < set);
}
