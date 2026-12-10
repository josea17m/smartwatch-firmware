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
static const uint32_t SYNC_EVERY_MS = 30UL * 60 * 1000;
static const uint32_t RETRY_MS = 5UL * 60 * 1000;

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
    nextSyncAt = millis() + RETRY_MS;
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
    char url[256];
    snprintf(url, sizeof url,
             "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,weather_code&daily=temperature_2m_max,temperature_2m_min"
             "&timezone=auto&forecast_days=1",
             lat, lon);
    JsonDocument w;
    if (getJson(url, w)) {
      net.temp = w["current"]["temperature_2m"];
      net.wcode = w["current"]["weather_code"];
      net.tmax = w["daily"]["temperature_2m_max"][0];
      net.tmin = w["daily"]["temperature_2m_min"][0];
      net.utcOffset = w["utc_offset_seconds"];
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
  } else {
    setStatus("Time sync failed");
    nextSyncAt = millis() + RETRY_MS;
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
