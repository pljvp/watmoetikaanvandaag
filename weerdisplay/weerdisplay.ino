// Weerdisplay voor op de kledingkast: LilyGO TTGO T5 V2.3.1 (ESP32 met 2,13 inch e-ink).
// Ververst vier keer per dag (zie config.h) en slaapt daartussen. Eén knop (GPIO 39) toont een infoscherm. Geen updates via wifi.
#include <Arduino.h>
#include "config.h"
#include "secrets.h"
#include <GxEPD2_BW.h>
#include "weather.h"
#include "ui.h"
#include "net.h"
#include "clock.h"
#include <Preferences.h>
#include <esp_timer.h>

// Aansluitingen van het e-ink-scherm op de T5 V2.3.1 (scherm DEPG0213BN)
#define EPD_CS   5
#define EPD_DC   17
#define EPD_RST  16
#define EPD_BUSY 4

GxEPD2_BW<GxEPD2_213_BN, GxEPD2_213_BN::HEIGHT> display(GxEPD2_213_BN(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));

// Blijft bewaard tijdens de slaap (niet bij helemaal stroomloos).
RTC_DATA_ATTR int32_t lastSlot = -1;        // laatste verversingsmoment dat is getoond (in minuten sinds 1970)
RTC_DATA_ATTR time_t lastAttemptTime = 0;   // laatste poging tot verversen (gelukt of mislukt)
RTC_DATA_ATTR bool lastFailed = false;      // die poging is mislukt
RTC_DATA_ATTR bool haveModel = false;
RTC_DATA_ATTR WeatherModel savedModel;      // het getoonde weer, om na het infoscherm terug te zetten
RTC_DATA_ATTR uint8_t failStreak = 0;       // aantal mislukte wakes op rij
RTC_DATA_ATTR bool wdFired = false;         // de vorige wake is door de bewaking afgebroken
RTC_DATA_ATTR time_t lastOkTime = 0;        // laatste gelukte wifi-verbinding
RTC_DATA_ATTR int8_t lastOkRssi = 0;

static WeatherModel model;

// Klok: hoeveel echte seconden duurt een gevraagde seconde slaap, en de gegevens van de laatste slaap.
RTC_DATA_ATTR float clockRatio = 1.0f;
RTC_DATA_ATTR bool clockCalibrated = false;
RTC_DATA_ATTR time_t sleepStartReal = 0;    // echte tijd bij het begin van de laatste slaap (direct na een sync)
RTC_DATA_ATTR int32_t sleepAskedS = 0;
RTC_DATA_ATTR bool sleepFromSync = false;

static void sleepFor(long seconds) {
  if (seconds < 5) seconds = 5;
  esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)INFO_BUTTON_PIN, 0);   // knop (actief laag) wekt het bord
  esp_deep_sleep_start();
}

// Slaap in één keer tot vlak voor het volgende verversingsmoment, met de gemeten klokcorrectie.
// synced = true als de klok net via internet gelijk is gezet (dan kan de volgende slaap de klok meten).
static void sleepUntilNextRefresh(bool synced) {
  time_t nowT = time(nullptr);
  if (nowT < 1700000000) { sleepFromSync = false; sleepFor(15 * 60); }      // klok onbekend: later opnieuw
  long left = secondsUntilWake(nowT);
  long asked = askedSleep(left, clockRatio, clockCalibrated);
  sleepFromSync = synced;
  sleepStartReal = nowT;
  sleepAskedS = (int32_t)asked;
  sleepFor(asked);
}

// ---------- Klokdata-logboek in het flashgeheugen (7 dagen) ----------

static int loadClockLog(Preferences& p, ClockEntry* a) {
  size_t bytes = p.getBytesLength("log2");       // "log" was het oude, kortere formaat: niet meer gebruikt
  if (bytes == 0 || bytes > CLOCK_LOG_MAX * sizeof(ClockEntry) || bytes % sizeof(ClockEntry)) return 0;
  p.getBytes("log2", a, bytes);
  return (int)(bytes / sizeof(ClockEntry));
}

static void logWake(const ClockEntry& e) {
  static ClockEntry a[CLOCK_LOG_MAX];
  Preferences p;
  if (!p.begin("klok", false)) return;
  p.remove("log");
  int n = loadClockLog(p, a);
  time_t t = e.epoch ? (time_t)e.epoch : time(nullptr);
  if (t >= 1700000000) n = trimClockLog(a, n, logCutoff(t));
  n = appendClockLog(a, n, e);
  p.putBytes("log2", a, n * sizeof(ClockEntry));
  p.end();
}

static const char* resultName(uint8_t r) {
  static const char* nm[] = {"ok", "geenNet", "mis", "-", "nvt"};
  return r < 5 ? nm[r] : "?";
}

// Bij opstarten met USB (reset of stroom aan) zet het logboek in de seriële monitor (115200). Tijden zijn lokale tijd.
static void printClockLog() {
  static ClockEntry a[CLOCK_LOG_MAX];
  Preferences p;
  if (!p.begin("klok", true)) { Serial.println("klokdata: geen geheugen"); return; }
  int n = loadClockLog(p, a);
  p.end();
  Serial.printf("\nKLOKDATA (laatste 7 dagen, %d regels); ratio nu %.4f%s\n", n, (double)clockRatio, clockCalibrated ? "" : " (nog niet gemeten)");
  Serial.println("wake: t=timer k=knop s=stroom b=onderspanning r=reset, !=vorige wake afgebroken | pad: z=snel x=zoeken | node = laatste 2 bytes van het adres van de Deco");
  Serial.println("datum       tijd      wake wifi    tijd   weer  p node  kan dBm  verb pad accu   gevraagd echt   ratio  vooraf detail");
  for (int i = 0; i < n; i++) {
    const ClockEntry& e = a[i];
    time_t t = (time_t)e.epoch;
    struct tm x; localtime_r(&t, &x);
    char ratio[12] = "-";
    if (e.asked > 0 && e.realElapsed > 0) snprintf(ratio, sizeof ratio, "%.4f", (double)e.realElapsed / e.asked);
    char w = "tksbr"[(e.wake & 0x7f) < 5 ? (e.wake & 0x7f) : 4];
    Serial.printf("%04d-%02d-%02d  %02d:%02d:%02d  %c%c   %-7s %-6s %-5s %u %04x  %-3u %-4d %3u.%u  %-3s %u.%02u  %-8ld %-6ld %-6s %+ld   %d\n",
                  x.tm_year + 1900, x.tm_mon + 1, x.tm_mday, x.tm_hour, x.tm_min, x.tm_sec,
                  w, (e.wake & 0x80) ? '!' : ' ', resultName(e.wifi), resultName(e.ntp), resultName(e.weather), e.attempts,
                  e.node, e.channel, e.rssi, e.connectDs / 10, e.connectDs % 10, e.node ? (e.path ? "x" : "z") : "-",
                  e.battMv / 1000, (e.battMv % 1000) / 10, (long)e.asked, (long)e.realElapsed, ratio, (long)e.preError, e.detail);
  }
  Serial.flush();
}

static void showModel(const WeatherModel& m) {
  display.init(0);
  display.setRotation(SCREEN_ROTATION);
  display.setFullWindow();
  display.firstPage();
  do {
    drawScreen(display, m);
  } while (display.nextPage());
  display.hibernate();
}

static void formatTime(time_t t, char* out, size_t n) {
  if (t < 1700000000) { snprintf(out, n, "--:--"); return; }   // klok nog niet gezet
  struct tm x;
  localtime_r(&t, &x);
  snprintf(out, n, "%02d:%02d", x.tm_hour, x.tm_min);
}

// Batterijspanning in volt via GPIO 35 (twee gelijke weerstanden: de helft van de spanning).
static float batteryVolts() {
  analogSetPinAttenuation(35, ADC_11db);
  uint32_t mv = 0;
  for (int k = 0; k < 16; k++) { mv += analogReadMilliVolts(35); delay(2); }
  return (mv / 16.0f) * 2.0f / 1000.0f;
}

// Ruwe schatting uit de spanning: 3,3 V is leeg, 4,2 V is vol; afgerond op 10%.
static int batteryPercent(float v) {
  float p = (v - 3.3f) / 0.9f * 100.0f;
  if (p < 0) p = 0;
  if (p > 100) p = 100;
  return ((int)(p + 5.0f) / 10) * 10;
}

static ClockEntry ent;                                   // logregel van deze wake

static uint16_t batteryMv(float v) { return (uint16_t)(v * 1000.0f + 0.5f); }

// Knop ingedrukt: meet batterij en zoek het wifi-netwerk (zonder te verbinden), toon het infoscherm,
// wacht op de knop of de tijd, zet daarna het weer terug.
static void showInfoThenWeather() {
  float volt = batteryVolts();
  ent.battMv = batteryMv(volt);
  ApInfo aps[6];
  int found = scanNodes(aps, 6);
  wifiOff();
  if (found > 0) {
    ent.wifi = RES_OK; ent.rssi = (int8_t)aps[0].rssi; ent.channel = (uint8_t)aps[0].channel;
    ent.node = (uint16_t)(aps[0].bssid[4] << 8 | aps[0].bssid[5]);
  } else ent.wifi = RES_NOSSID;
  ent.ntp = ent.weather = RES_NOTDUE;

  time_t nowT = time(nullptr);
  char nowS[8], lastS[8], nextS[8], okS[8];
  formatTime(nowT, nowS, sizeof nowS);
  formatTime(lastAttemptTime, lastS, sizeof lastS);
  formatTime(lastOkTime, okS, sizeof okS);
  if (nowT < 1700000000) {
    snprintf(nextS, sizeof nextS, "--:--");
  } else {
    formatTime(nextRefreshShown(nowT), nextS, sizeof nextS);
  }
  InfoData d = {nowS, lastS, nextS, volt, batteryPercent(volt), found > 0, found > 0 ? aps[0].rssi : 0, lastFailed, okS, lastOkRssi};

  logWake(ent);
  display.init(0);
  display.setRotation(SCREEN_ROTATION);
  display.setFullWindow();
  display.firstPage();
  do {
    drawInfo(display, d);
  } while (display.nextPage());
  display.hibernate();

  pinMode(INFO_BUTTON_PIN, INPUT);                       // het bord heeft zelf een pull-up
  while (digitalRead(INFO_BUTTON_PIN) == LOW) delay(20); // eerst loslaten
  delay(50);
  unsigned long start = millis();
  while (millis() - start < INFO_SECONDS * 1000UL) {
    if (digitalRead(INFO_BUTTON_PIN) == LOW) break;      // nieuwe druk: terug naar het weer
    delay(20);
  }
  if (haveModel) showModel(savedModel);
}

// Bewaking: hangt een wake te lang, dan gaat het bord slapen en probeert het later opnieuw.
static void watchdogFired(void*) {
  wdFired = true;
  failStreak++;
  apKnown = false;
  sleepFromSync = false;
  lastFailed = true;
  esp_sleep_enable_timer_wakeup((uint64_t)retryDelay(failStreak, time(nullptr)) * 1000000ULL);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)INFO_BUTTON_PIN, 0);
  esp_deep_sleep_start();
}

static esp_timer_handle_t watchdog;

static void startWatchdog() {
  esp_timer_create_args_t args = {};
  args.callback = watchdogFired;
  args.name = "wd";
  if (esp_timer_create(&args, &watchdog) == ESP_OK) esp_timer_start_once(watchdog, (uint64_t)WATCHDOG_S * 1000000ULL);
}

void setup() {
  setCpuFrequencyMhz(80);
  setenv("TZ", TZ_INFO, 1);                               // eerst: ook het logboek toont zo lokale tijd
  tzset();

  esp_reset_reason_t rr = esp_reset_reason();
  esp_sleep_wakeup_cause_t wake = esp_sleep_get_wakeup_cause();
  if (rr != ESP_RST_DEEPSLEEP) {                          // net aangezet of reset: logboek tonen als USB zit
    Serial.begin(115200);
    delay(1500);
    printClockLog();
  }

  memset(&ent, 0, sizeof ent);
  ent.wake = rr == ESP_RST_POWERON ? 2 : rr == ESP_RST_BROWNOUT ? 3 : rr == ESP_RST_DEEPSLEEP ? (wake == ESP_SLEEP_WAKEUP_EXT0 ? 1 : 0) : 4;
  if (wdFired) { ent.wake |= 0x80; wdFired = false; }
  ent.wifi = ent.ntp = ent.weather = RES_SKIP;
  time_t t0 = time(nullptr);
  ent.epoch = t0 >= 1700000000 ? (uint32_t)t0 : 0;

  if (wake == ESP_SLEEP_WAKEUP_EXT0) {
    showInfoThenWeather();
    sleepUntilNextRefresh(false);
  }

  startWatchdog();
  float volt = batteryVolts();                            // eerst meten, voordat wifi stroom vraagt
  ent.battMv = batteryMv(volt);

  time_t tReal = 0;
  bool synced = false, success = false;
  int32_t slot = -1;
  ConnInfo ci = {};
  ConnInfo okConn = {};

  for (int attempt = 0; attempt < WAKE_TRIES && !success; attempt++) {
    ent.attempts = attempt + 1;
    if (attempt > 0) { wifiOff(); delay(3000); }
    ent.wifi = RES_SKIP; ent.weather = RES_SKIP; if (!synced) ent.ntp = RES_SKIP;

    if (!wifiConnect(attempt + failStreak, ci)) {         // failStreak: na een mislukte wake een ander Deco-punt proberen
      ent.wifi = ci.notFound ? RES_NOSSID : RES_FAIL;
      ent.detail = (int16_t)ci.status;
      continue;
    }
    ent.wifi = RES_OK;
    okConn = ci;
    ent.node = (uint16_t)(ci.bssid[4] << 8 | ci.bssid[5]);
    ent.channel = (uint8_t)ci.channel; ent.rssi = (int8_t)ci.rssi; ent.connectDs = ci.ds; ent.path = ci.fast ? 0 : 1;

    if (!synced) {
      time_t tBefore = time(nullptr);                     // klok van het bord, vlak voor het gelijkzetten
      struct tm now;
      if (!syncTime(now)) { ent.ntp = RES_FAIL; ent.detail = 0; continue; }
      tReal = time(nullptr);                              // nu de echte tijd
      synced = true;
      ent.ntp = RES_OK;
      ent.epoch = (uint32_t)tReal;
      if (wake == ESP_SLEEP_WAKEUP_TIMER && sleepFromSync) {
        ent.asked = sleepAskedS;
        ent.realElapsed = (int32_t)(tReal - sleepStartReal);
        double r = clockRatio; bool c = clockCalibrated;
        if (updateRatio(r, c, sleepStartReal, sleepAskedS, tReal)) { clockRatio = (float)r; clockCalibrated = c; }
      }
      if (tBefore >= 1700000000) ent.preError = (int32_t)(tBefore - tReal);
      sleepFromSync = false;
      slot = refreshSlot(tReal);
    }

    if (slot == lastSlot) { wifiOff(); ent.weather = RES_NOTDUE; success = true; break; }

    String json;
    int code = 0;
    bool ok = fetchWeather(json, code);
    wifiOff();
    if (ok && parseForecast(json.c_str(), model, effectiveHour(tReal))) {
      ent.weather = RES_OK;
      showModel(model);
      savedModel = model;
      haveModel = true;
      lastAttemptTime = tReal;
      lastFailed = false;
      lastSlot = slot;
      success = true;
    } else {
      ent.weather = RES_FAIL;
      ent.detail = (int16_t)(ok ? -100 : code);
    }
  }

  esp_timer_stop(watchdog);
  wifiOff();
  if (success) {
    failStreak = 0;
    memcpy(apBssid, okConn.bssid, 6);                     // pas na een volledig gelukte wake onthouden we dit punt
    apChannel = okConn.channel;
    apKnown = true;
    lastOkTime = time(nullptr);
    lastOkRssi = (int8_t)okConn.rssi;
    logWake(ent);
    sleepUntilNextRefresh(true);
  }

  apKnown = false;                                        // elke mislukking: volgende keer opnieuw zoeken
  if (failStreak < 255) failStreak++;
  lastAttemptTime = time(nullptr);
  lastFailed = true;
  sleepFromSync = false;
  logWake(ent);
  sleepFor(retryDelay(failStreak, time(nullptr)));
}

void loop() {}
