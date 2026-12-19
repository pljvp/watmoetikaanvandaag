#pragma once
// Verversingsmomenten, slaaptijd met klokcorrectie en het klokdata-logboek.
// Alleen rekenwerk (geen hardware), zodat het ook op een computer getest kan worden.
#include <time.h>
#include <stdint.h>
#include <string.h>

#ifndef REFRESH_H0
#define REFRESH_H0 6
#endif
#ifndef REFRESH_H1
#define REFRESH_H1 11
#define REFRESH_H2 17
#define REFRESH_H3 23
#endif

// Het bord wordt zoveel seconden vóór een verversingsmoment wakker. Wordt het in dit venster
// wakker, dan ververst het meteen: een paar minuten verschil maakt voor het weer niets uit.
// Het venster is 30 seconden ruimer dan de wektijd, zodat een seconde te vroeg wakker worden geen tweede wake kost.
#define CLOCK_EARLY_S  300
#define CLOCK_WINDOW_S 330

static const int REFRESH_HOURS[4] = {REFRESH_H0, REFRESH_H1, REFRESH_H2, REFRESH_H3};

// Tijdstip (seconden sinds 1970) van een verversing op dag t met uur h, dagverschuiving dayShift.
inline time_t refreshTime(const struct tm& t, int h, int dayShift) {
  struct tm x = t;
  x.tm_hour = h; x.tm_min = 0; x.tm_sec = 0;
  x.tm_mday += dayShift;
  x.tm_isdst = -1;
  return mktime(&x);
}

// Laatste verversingsmoment op of voor nowT.
inline time_t lastRefreshBefore(const struct tm& t, time_t nowT) {
  for (int i = 3; i >= 0; i--) {
    time_t r = refreshTime(t, REFRESH_HOURS[i], 0);
    if (r <= nowT) return r;
  }
  return refreshTime(t, REFRESH_HOURS[3], -1);          // gisteren de laatste
}

// Eerstvolgende verversingsmoment na nowT.
inline time_t nextRefreshAfter(const struct tm& t, time_t nowT) {
  for (int i = 0; i < 4; i++) {
    time_t r = refreshTime(t, REFRESH_HOURS[i], 0);
    if (r > nowT) return r;
  }
  return refreshTime(t, REFRESH_HOURS[0], 1);           // morgen de eerste
}

// "Effectieve tijd": nu plus het vroege venster. Daarmee bepalen we of er ververst moet worden
// en welke kolommen er horen (zie layoutFor in weather.h).
inline time_t effectiveTime(time_t nowT) { return nowT + CLOCK_WINDOW_S; }

inline int32_t refreshSlot(time_t nowT) {
  time_t eff = effectiveTime(nowT);
  struct tm t; localtime_r(&eff, &t);
  return (int32_t)(lastRefreshBefore(t, eff) / 60);
}

inline int effectiveHour(time_t nowT) {
  time_t eff = effectiveTime(nowT);
  struct tm t; localtime_r(&eff, &t);
  return t.tm_hour;
}

// Verversingsmoment dat het infoscherm als "volgende" toont.
inline time_t nextRefreshShown(time_t nowT) {
  time_t eff = effectiveTime(nowT);
  struct tm t; localtime_r(&eff, &t);
  return nextRefreshAfter(t, eff);
}

// Echte seconden tot we wakker moeten worden (verversing min het vroege venster). Kan <= 0 zijn.
inline long secondsUntilWake(time_t nowT) {
  time_t eff = nowT + CLOCK_EARLY_S;                    // de wektijd blijft 5 minuten; alleen het "is het al tijd"-venster is ruimer
  struct tm t; localtime_r(&eff, &t);
  return (long)(nextRefreshAfter(t, eff) - CLOCK_EARLY_S - nowT);
}

// ---------- Opnieuw proberen na een mislukking ----------
// streak = aantal mislukte wakes op rij (1 of meer). 5, 15, 30 minuten, daarna elk uur.
inline long retryLadder(int streak) { return streak <= 1 ? 300 : streak == 2 ? 900 : streak == 3 ? 1800 : 3600; }

// Wachttijd tot de volgende poging, nooit voorbij het volgende wekmoment voor een verversing.
inline long retryDelay(int streak, time_t nowT) {
  long d = retryLadder(streak);
  if (nowT >= 1700000000) { long w = secondsUntilWake(nowT); if (w > 5 && w < d) d = w; }
  return d;
}

// ---------- Klokcorrectie ----------
// ratio = echte seconden per gevraagde seconde slaap. 1.0 = klok loopt goed.

// Hoeveel slaap vragen we om 'real' echte seconden te slapen?
// Zolang de klok nog niet gemeten is, slapen we eerst 90% en meten dan (de tijd wordt toch gesynchroniseerd).
inline long askedSleep(long real, double ratio, bool calibrated) {
  if (real < 5) real = 5;
  if (!calibrated && real > 1800) return real * 90 / 100;
  long s = (long)(real / ratio + 0.5);
  return s < 5 ? 5 : s;
}

// Werkt de ratio bij na een slaap die direct na een synchronisatie begon. Geeft true als het gelukt is.
inline bool updateRatio(double& ratio, bool& calibrated, time_t sleepStartReal, long asked, time_t tReal) {
  if (asked < 1800 || sleepStartReal < 1700000000 || tReal <= sleepStartReal) return false;
  double r = (double)(tReal - sleepStartReal) / (double)asked;
  if (r < 0.8 || r > 1.25) return false;                // onwaarschijnlijk: negeren
  ratio = calibrated ? 0.5 * ratio + 0.5 * r : r;
  calibrated = true;
  return true;
}

// ---------- Klokdata-logboek (7 dagen) ----------

// Resultaat per stap. 3 = niet geprobeerd (een eerdere stap mislukte), 4 = niet nodig (nog niet aan de beurt).
enum { RES_OK = 0, RES_NOSSID = 1, RES_FAIL = 2, RES_SKIP = 3, RES_NOTDUE = 4 };

// Eén regel per wake: 32 bytes.
struct ClockEntry {
  uint32_t epoch;        // echte tijd (0 = klok onbekend)
  int32_t asked;         // gevraagde slaap vooraf in seconden (0 = onbekend)
  int32_t realElapsed;   // echt verstreken sinds het begin van die slaap (0 = onbekend)
  int32_t preError;      // klok van het bord min echte tijd vlak voor de sync, in seconden
  uint16_t node;         // laatste 2 bytes van het adres (BSSID) van het wifi-punt (0 = geen verbinding)
  uint16_t battMv;       // batterijspanning in millivolt
  uint16_t connectDs;    // tijd tot de wifi-verbinding, in tienden van seconden
  int16_t detail;        // bij een mislukking: wifi-status, HTTP-code (negatief = fout) of -100 (antwoord onleesbaar)
  int8_t rssi;           // signaal in dBm (0 = onbekend)
  uint8_t channel;       // wifi-kanaal
  uint8_t wake;          // 0 timer, 1 knop, 2 stroom aan, 3 onderspanning, 4 andere reset; +0x80 = vorige wake afgebroken door de bewaking
  uint8_t path;          // 0 snelle verbinding, 1 zoeken
  uint8_t wifi, ntp, weather;   // RES_OK ... RES_NOTDUE
  uint8_t attempts;      // aantal pogingen in deze wake
};
static_assert(sizeof(ClockEntry) == 32, "ClockEntry moet 32 bytes zijn");
#define CLOCK_LOG_MAX 96     // 96 x 32 bytes = 3 KB: past in één NVS-pagina

// Begin van de dag, 6 dagen geleden (lokale tijd): alles daarvoor wordt gewist.
// Op dag 8 verdwijnt zo dag 1; er blijven 7 dagen over (6 volle dagen plus vandaag).
inline time_t logCutoff(time_t nowT) {
  struct tm t; localtime_r(&nowT, &t);
  t.tm_hour = 0; t.tm_min = 0; t.tm_sec = 0; t.tm_mday -= 6; t.tm_isdst = -1;
  return mktime(&t);
}

// Regels zonder tijd (klok onbekend) blijven staan tot ze door nieuwere uit het logboek worden verdrongen.
inline int trimClockLog(ClockEntry* a, int n, time_t cutoff) {
  int k = 0;
  for (int i = 0; i < n; i++) if (a[i].epoch < 1700000000u || (time_t)a[i].epoch >= cutoff) a[k++] = a[i];   // klok onbekend: bewaren
  return k;
}

inline int appendClockLog(ClockEntry* a, int n, const ClockEntry& e) {
  if (n >= CLOCK_LOG_MAX) { memmove(a, a + 1, (CLOCK_LOG_MAX - 1) * sizeof(ClockEntry)); n = CLOCK_LOG_MAX - 1; }
  a[n] = e;
  return n + 1;
}
