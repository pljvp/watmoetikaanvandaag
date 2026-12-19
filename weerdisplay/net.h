#pragma once
// Wifi, tijd en ophalen van het weer. Alleen uitgaande verbindingen; er luistert niets.
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <time.h>
#include "config.h"
#include "secrets.h"
#include "certs.h"

// Onthouden tijdens de slaap: kanaal en toegangspunt van de vorige verbinding.
// Met die gegevens hoeft het bord niet eerst alle netwerken te zoeken, en dat scheelt seconden wifi.
RTC_DATA_ATTR bool apKnown = false;
RTC_DATA_ATTR uint8_t apBssid[6];
RTC_DATA_ATTR int32_t apChannel = 0;

// Instellingen voor de robuustheid (mogen in config.h worden overschreven).
#ifndef WAKE_TRIES
#define WAKE_TRIES 2          // pogingen per wake (wifi, tijd en weer samen), met een korte pauze ertussen
#endif
#ifndef WATCHDOG_S
#define WATCHDOG_S 150        // hangt een wake langer, dan gaat het bord slapen en probeert het later opnieuw
#endif

static bool waitConnected(int tries) {          // elke 100 ms kijken
  for (int i = 0; i < tries; i++) {
    if (WiFi.status() == WL_CONNECTED) return true;
    delay(100);
  }
  return false;
}

struct ApInfo { uint8_t bssid[6]; int32_t channel; int rssi; };

// Zoekt de toegangspunten (Deco-nodes) met onze netwerknaam, sterkste eerst. Duurt ongeveer 2 seconden.
// Geeft het aantal gevonden punten (0 = netwerk niet in de lucht).
static int scanNodes(ApInfo* out, int maxN) {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  int found = WiFi.scanNetworks(false, false, false, 120);
  int n = 0;
  for (int i = 0; i < found; i++) {
    if (WiFi.SSID(i) != WIFI_SSID) continue;
    ApInfo a; memcpy(a.bssid, WiFi.BSSID(i), 6); a.channel = WiFi.channel(i); a.rssi = WiFi.RSSI(i);
    int j;
    if (n < maxN) j = n++;
    else if (a.rssi > out[maxN - 1].rssi) j = maxN - 1;   // vol: de zwakste valt weg
    else continue;
    out[j] = a;
    while (j > 0 && out[j].rssi > out[j - 1].rssi) { ApInfo t = out[j]; out[j] = out[j - 1]; out[j - 1] = t; j--; }
  }
  WiFi.scanDelete();
  return n;
}

struct ConnInfo { bool fast; bool notFound; int status; uint8_t bssid[6]; int channel; int rssi; uint16_t ds; };

// Verbindt. attempt/skip kiezen welk toegangspunt: 0 = de sterkste, 1 = de op een na sterkste, enzovoort.
// Na een gelukte wake wordt het punt onthouden en gaat de volgende keer sneller (zonder zoeken).
static bool wifiConnect(int pick, ConnInfo& ci) {
  memset(&ci, 0, sizeof ci);
  uint32_t t0 = millis();
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  bool ok = false;
  if (apKnown) {                                 // snelle verbinding, maximaal 6 seconden
    WiFi.begin(WIFI_SSID, WIFI_PASS, apChannel, apBssid, true);
    ok = waitConnected(60);
    if (ok) ci.fast = true; else { WiFi.disconnect(false, false); apKnown = false; }
  }
  if (!ok) {
    ApInfo aps[6];
    int c = scanNodes(aps, 6);
    if (c <= 0) { ci.notFound = true; ci.status = (int)WiFi.status(); return false; }   // niet in de lucht: meteen opgeven
    const ApInfo& a = aps[pick % c];
    WiFi.begin(WIFI_SSID, WIFI_PASS, a.channel, a.bssid, true);
    ok = waitConnected(120);                     // maximaal ongeveer 12 seconden
    if (!ok) { ci.status = (int)WiFi.status(); WiFi.disconnect(false, false); return false; }
  }
  memcpy(ci.bssid, WiFi.BSSID(), 6);
  ci.channel = WiFi.channel();
  ci.rssi = WiFi.RSSI();
  ci.ds = (uint16_t)((millis() - t0) / 100);
  return true;
}

static void wifiOff() {
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
}

// Synchroniseert de klok via NTP. Geeft false als dat niet lukt.
static bool syncTime(struct tm& now) {
  configTzTime(TZ_INFO, "pool.ntp.org", "time.google.com");
  return getLocalTime(&now, 10000);
}

// Haalt het weer van vandaag en morgen op. Geeft false bij een fout; json blijft dan leeg.
static bool fetchWeather(String& json, int& code) {
  WiFiClientSecure client;
  client.setCACert(ROOT_CAS);                    // certificaat wordt gecontroleerd
  client.setTimeout(15);
  HTTPClient http;
  String url = String("https://api.open-meteo.com/v1/forecast")
    + "?latitude=" LATITUDE "&longitude=" LONGITUDE
    + "&timezone=" API_TIMEZONE
    + "&forecast_days=2&wind_speed_unit=kmh"
    + "&hourly=temperature_2m,precipitation_probability,precipitation,"
      "wind_speed_10m,wind_direction_10m,weather_code,is_day,cloud_cover"
    + "&daily=moon_phase";
  if (!http.begin(client, url)) return false;
  http.setTimeout(15000);
  code = http.GET();
  bool ok = (code == HTTP_CODE_OK);
  if (ok) json = http.getString();
  http.end();
  return ok && json.length() > 100;
}
