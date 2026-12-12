#include <esp_heap_caps.h>
// Wi-Fi: setup portal (phone connects to the watch's own AP), periodic NTP + weather sync.
// Wi-Fi is only switched on while syncing, to save battery.
// Weather: Open-Meteo (no API key). Location comes from the city typed in the portal.
#include "watch.h"
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <ArduinoJson.h>

NetState net;

static WebServer server(80);
static DNSServer dns;
static volatile bool syncReq = false, portalStartReq = false, portalStopReq = false, portalSaved = false;
static bool handlersRegistered = false;
static String scanOptions;
static char pass[65] = "";
static float lat = 0, lon = 0;
static uint32_t nextSyncAt = 0;
static const uint32_t SYNC_EVERY_MS = 60UL * 60 * 1000;   // hourly: each sync is ~10 s of Wi-Fi at ~100 mA
// Failed syncs back off 5 -> 15 -> 60 min: an unreachable router costs ~15 s of Wi-Fi at ~100 mA per
// attempt and keeps the CPU out of light sleep, which was ~5 mA on average with 5-minute retries.
static uint8_t syncFails = 0;
static uint32_t syncAttempts = 0;   // for the battery log
uint32_t netSyncAttempts() { return syncAttempts; }
static uint32_t retryDelayMs() {
  static const uint32_t steps[] = {5, 15, 60};
  return steps[min<uint8_t>(syncFails, 2)] * 60UL * 1000;
}
static void syncFailed() { nextSyncAt = millis() + retryDelayMs(); if (syncFails < 255) syncFails++; }

const char *weatherText(int c) {
  if (c < 0) return "--";
  if (c == 0) return "Clear";
  if (c <= 2) return "Partly cloudy";
  if (c == 3) return "Cloudy";
  if (c <= 48) return "Fog";
  if (c <= 57) return "Drizzle";
  if (c <= 67) return "Rain";
  if (c <= 77) return "Snow";
  if (c <= 82) return "Showers";
  if (c <= 86) return "Snow showers";
  return "Thunderstorm";
}

static void loadCreds() {
  Preferences p;
  p.begin("net", true);
  p.getString("ssid", net.ssid, sizeof(net.ssid));
  p.getString("pass", pass, sizeof(pass));
  p.getString("city", net.city, sizeof(net.city));
  lat = p.getFloat("lat", 0);
  lon = p.getFloat("lon", 0);
  net.utcOffset = p.getInt("off", 0);
  p.end();
}

static void saveLocation() {
  Preferences p;
  p.begin("net", false);
  p.putFloat("lat", lat);
  p.putFloat("lon", lon);
  p.putInt("off", net.utcOffset);
  p.end();
}

static void setStatus(const char *s) { strlcpy(net.status, s, sizeof(net.status)); }

static String urlEncode(const char *s) {
  String o;
  for (; *s; s++) {
    if (isalnum((unsigned char)*s) || *s == '-' || *s == '.' || *s == '_') o += *s;
    else { char b[4]; snprintf(b, sizeof b, "%%%02X", (unsigned char)*s); o += b; }
  }
  return o;
}

static bool getJson(const String &url, JsonDocument &doc) {
  WiFiClientSecure client;
  client.setInsecure();   // public weather data only; no secrets sent
  HTTPClient http;
  http.setTimeout(8000);
  http.useHTTP10(true);   // no chunked encoding, so the JSON can be parsed straight from the stream
  if (!http.begin(client, url)) return false;
  int code = http.GET();
  DeserializationError err = DeserializationError::Ok;
  if (code == 200) err = deserializeJson(doc, http.getStream());
  bool ok = code == 200 && !err;
  char tlsErr[96] = "";
  if (code < 0) client.lastError(tlsErr, sizeof tlsErr);
  Serial.printf("[net] GET %s -> %d %s %s (int free %u, largest %u)\n", url.substring(0, 60).c_str(), code, err.c_str(), tlsErr,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  http.end();
  return ok;
}

static void doSync() {
  syncAttempts++;
  net.syncing = true;
  setStatus("Connecting...");
  WiFi.mode(WIFI_STA);
  WiFi.begin(net.ssid, pass);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) vTaskDelay(pdMS_TO_TICKS(200));
  if (WiFi.status() != WL_CONNECTED) {
    setStatus("Wi-Fi failed");
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    syncFailed();
    net.syncing = false;
    return;
  }

  setStatus("Syncing time...");
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  t0 = millis();
  while (time(nullptr) < 1767225600 && millis() - t0 < 10000) vTaskDelay(pdMS_TO_TICKS(200));  // 2026-01-01
  bool timeOk = time(nullptr) >= 1767225600;
  if (timeOk) net.rtcNeedsWrite = true;

  if (net.city[0] && lat == 0 && lon == 0) {
    setStatus("Finding city...");
    // Open-Meteo only matches a bare place name: "Monterrey, Mexico" -> "Monterrey"
    String name = net.city;
    int comma = name.indexOf(',');
    if (comma > 0) name = name.substring(0, comma);
    name.trim();
    JsonDocument g;
    bool found = getJson("https://geocoding-api.open-meteo.com/v1/search?count=1&name=" + urlEncode(name.c_str()), g) &&
                 !g["results"][0].isNull();
    Serial.printf("[net] city found: %d\n", found);
    if (found) {
      lat = g["results"][0]["latitude"];
      lon = g["results"][0]["longitude"];
      strlcpy(net.city, g["results"][0]["name"] | net.city, sizeof(net.city));
      saveLocation();
    }
  }

  bool wxOk = false;
  if (lat != 0 || lon != 0) {
    setStatus("Getting weather...");
    char url[512];
    snprintf(url, sizeof url,
             "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,wind_speed_10m,is_day"
             "&hourly=temperature_2m,weather_code,precipitation_probability&forecast_hours=12"
             "&daily=temperature_2m_max,temperature_2m_min,weather_code,sunrise,sunset,uv_index_max,precipitation_probability_max"
             "&temperature_unit=fahrenheit&wind_speed_unit=mph&timezone=auto&forecast_days=5",
             lat, lon);
    JsonDocument w;
    if (getJson(url, w)) {
      JsonObject cur = w["current"], daily = w["daily"], hourly = w["hourly"];
      net.temp = cur["temperature_2m"];
      net.feels = cur["apparent_temperature"];
      net.humidity = cur["relative_humidity_2m"];
      net.wcode = cur["weather_code"];
      net.wind = cur["wind_speed_10m"];
      net.isDay = (int)cur["is_day"] != 0;
      net.tmax = daily["temperature_2m_max"][0];
      net.tmin = daily["temperature_2m_min"][0];
      net.uv = daily["uv_index_max"][0];
      net.rainPct = daily["precipitation_probability_max"][0] | 0;
      auto minutesOf = [](const char *iso) { return iso && strlen(iso) >= 16 ? atoi(iso + 11) * 60 + atoi(iso + 14) : -1; };
      net.sunrise = minutesOf(daily["sunrise"][0] | "");
      net.sunset = minutesOf(daily["sunset"][0] | "");
      int n = 0;
      for (size_t i = 0; i < hourly["time"].size() && n < 12; i++, n++) {
        const char *t = hourly["time"][i] | "";
        net.hours[n] = {(int8_t)(strlen(t) >= 13 ? atoi(t + 11) : 0), (int16_t)lroundf(hourly["temperature_2m"][i] | 0.0f),
                        (int8_t)(hourly["weather_code"][i] | 0), (uint8_t)(hourly["precipitation_probability"][i] | 0)};
      }
      net.nHours = n;
      n = 0;
      for (size_t i = 0; i < daily["time"].size() && n < 5; i++, n++) {
        const char *d = daily["time"][i] | "2026-01-01";
        struct tm dt = {};
        dt.tm_year = atoi(d) - 1900; dt.tm_mon = atoi(d + 5) - 1; dt.tm_mday = atoi(d + 8); dt.tm_hour = 12;
        time_t tt = mktime(&dt);   // TZ is UTC; only the weekday is used
        struct tm o; gmtime_r(&tt, &o);
        net.days[n] = {(int8_t)o.tm_wday, (int16_t)lroundf(daily["temperature_2m_max"][i] | 0.0f), (int16_t)lroundf(daily["temperature_2m_min"][i] | 0.0f),
                       (int8_t)(daily["weather_code"][i] | 0), (uint8_t)(daily["precipitation_probability_max"][i] | 0)};
      }
      net.nDays = n;
      net.utcOffset = w["utc_offset_seconds"];
      net.updatedAt = millis();
      net.weatherOk = wxOk = true;
      saveLocation();
    }
  }

  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);

  if (timeOk) {
    struct tm l;
    time_t t = time(nullptr) + net.utcOffset;
    gmtime_r(&t, &l);
    char s[48];
    snprintf(s, sizeof s, "Synced %02d:%02d%s", l.tm_hour, l.tm_min, (net.city[0] && !wxOk) ? " (no weather)" : "");
    setStatus(s);
    nextSyncAt = millis() + SYNC_EVERY_MS;
    syncFails = 0;
  } else {
    setStatus("Time sync failed");
    syncFailed();
  }
  net.syncing = false;
}

// ---------- setup portal ----------
static String htmlEscape(const String &s) {
  String o;
  for (char c : s) {
    if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else if (c == '&') o += "&amp;";
    else if (c == '"') o += "&quot;"; else o += c;
  }
  return o;
}

static void handleRoot() {
  String h =
      "<!DOCTYPE html><html><head><meta name=viewport content='width=device-width,initial-scale=1'>"
      "<title>Watch setup</title><style>body{font-family:-apple-system,system-ui,sans-serif;background:#000;color:#fff;"
      "max-width:420px;margin:auto;padding:24px}h1{font-size:28px}label{display:block;margin:18px 0 6px;color:#8e8e93}"
      "input,select{width:100%;padding:12px;font-size:17px;border-radius:12px;border:0;background:#1c1c1e;color:#fff;box-sizing:border-box}"
      "button{margin-top:28px;width:100%;padding:14px;font-size:17px;border:0;border-radius:14px;background:#ff9f0a;color:#000;font-weight:600}"
      "</style></head><body><h1>Watch setup</h1><form method=POST action=/save>"
      "<label>Wi-Fi network</label><select name=ssid>";
  h += scanOptions;
  h += "</select><label>Or type the network name</label><input name=ssid2 placeholder='Hidden network'>"
       "<label>Wi-Fi password</label><input name=pass type=password>"
       "<label>City (for weather and time zone)</label><input name=city value=\"";
  h += htmlEscape(net.city);
  h += "\" placeholder='e.g. Madrid'><button>Save</button></form></body></html>";
  server.send(200, "text/html", h);
}

static void handleSave() {
  String ssid = server.arg("ssid2").length() ? server.arg("ssid2") : server.arg("ssid");
  String city = server.arg("city");
  Preferences p;
  p.begin("net", false);
  p.putString("ssid", ssid);
  p.putString("pass", server.arg("pass"));
  if (city != String(net.city)) { p.putString("city", city); p.putFloat("lat", 0); p.putFloat("lon", 0); }
  p.end();
  server.send(200, "text/html",
              "<html><head><meta name=viewport content='width=device-width'></head>"
              "<body style='font-family:system-ui;background:#000;color:#fff;padding:24px'>"
              "<h2>Saved</h2><p>The watch is connecting now. You can close this page.</p></body></html>");
  portalSaved = true;
}

static void startPortal() {
  WiFi.mode(WIFI_AP_STA);
  int n = WiFi.scanNetworks();
  scanOptions = "";
  for (int i = 0; i < n; i++) {
    String s = htmlEscape(WiFi.SSID(i));
    if (!s.length() || scanOptions.indexOf("value=\"" + s + "\"") >= 0) continue;
    scanOptions += "<option value=\"" + s + "\"" + (s == net.ssid ? " selected" : "") + ">" + s + "</option>";
  }
  WiFi.scanDelete();
  // Stable per-watch password (derived from the MAC) so it never changes under the QR code.
  uint64_t mac = ESP.getEfuseMac();
  snprintf(net.apPass, sizeof net.apPass, "%08lu", (unsigned long)((mac ^ (mac >> 24)) % 100000000ULL));
  WiFi.softAP("Watch-Setup", net.apPass);
  dns.start(53, "*", WiFi.softAPIP());
  if (!handlersRegistered) {
    server.on("/", HTTP_GET, handleRoot);
    server.on("/save", HTTP_POST, handleSave);
    server.onNotFound([] {
      server.sendHeader("Location", "http://192.168.4.1/");
      server.send(302, "text/plain", "");
    });
    handlersRegistered = true;
  }
  server.begin();
  net.portalActive = true;
  setStatus("Setup mode");
}

static void stopPortal() {
  server.stop();
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  net.portalActive = false;
}

static void netTask(void *) {
  for (;;) {
    if (portalStartReq) { startPortal(); portalStartReq = false; }
    if (net.portalActive) {
      dns.processNextRequest();
      server.handleClient();
      if (portalSaved || portalStopReq) {
        bool saved = portalSaved;
        portalSaved = portalStopReq = false;
        vTaskDelay(pdMS_TO_TICKS(1500));   // let the "Saved" page reach the phone
        stopPortal();
        loadCreds();
        if (saved) syncReq = true;
        else setStatus(net.ssid[0] ? "Ready" : "Wi-Fi not set up");
      }
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }
    if (net.ssid[0] && (syncReq || (int32_t)(millis() - nextSyncAt) >= 0)) {
      syncReq = false;
      doSync();
    }
    vTaskDelay(pdMS_TO_TICKS(300));
  }
}

void netBegin() {
  loadCreds();
  if (net.ssid[0]) setStatus("Ready");
  nextSyncAt = millis() + 3000;
  WiFi.mode(WIFI_OFF);
  xTaskCreatePinnedToCore(netTask, "net", 12288, nullptr, 1, nullptr, 0);
}

void netRequestSync() { if (net.ssid[0]) syncReq = true; }
void netStartPortal() {
  if (net.portalActive || portalStartReq || net.syncing) return;
  setStatus("Starting setup...");
  portalStartReq = true;
}
void netStopPortal() { portalStopReq = true; }

// True while the net task has work now or due: the main loop must not light-sleep then.
bool netBusy() { return net.syncing || syncReq; }

bool netNeedsAwake() {
  return net.portalActive || net.syncing || syncReq || portalStartReq || portalStopReq ||
         (net.ssid[0] && (int32_t)(millis() - nextSyncAt) >= 0);
}

void netForget() {
  Preferences p;
  p.begin("net", false);
  p.clear();
  p.end();
  net.ssid[0] = net.city[0] = 0;
  pass[0] = 0;
  lat = lon = 0;
  net.weatherOk = false;
  setStatus("Wi-Fi not set up");
}
