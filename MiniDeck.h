#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <TJpg_Decoder.h>
#include <SPI.h>
#include <WebServer.h>
#include <esp_timer.h>
#include <esp_arduino_version.h>
#include <atomic>
#include <time.h>
#include "Config.h"
#if ESP_ARDUINO_VERSION_MAJOR < 4
#error "Install esp32 by Espressif Systems 4.0.0 or newer (built-in CA bundle required)."
#endif

constexpr int TFT_CS = 5, TFT_RST = 4, TFT_DC = 2;
constexpr uint16_t GREEN = 0x1DE9, DIM = 0x8410, DARK = 0x18E3;
constexpr size_t BODY_CAP = 24576, JPEG_CAP = 16384;
Adafruit_ST7735 tft(TFT_CS, TFT_DC, TFT_RST);  // Hardware SPI
GFXcanvas16 strip(152, 12);
Preferences prefs;
SemaphoreHandle_t stateLock;
QueueHandle_t commands;
std::atomic<bool> updating(false), commandBusy(false);
WebServer web(80);
String csrf;
bool servicesStarted = false, otaEnabled = false, webEnabled = false;

// Only POD crosses the task boundary. No shared String or display/SPI access.
struct DeckState {
  char title[192] = "Spotify Mini Deck";
  char artist[192] = "Waiting for Wi-Fi";
  char album[192] = "";
  char status[64] = "Starting";
  char control[80] = "No command yet";
  bool active = false, playing = false, progressKnown = false;
  uint32_t duration = 0, progress = 0, revision = 1, artRevision = 1;
  uint64_t sampled = 0, blockedUntil = 0;
  uint16_t art[64 * 64] = {};
};
DeckState published, worker, ui;
struct Command { char action[12]; uint64_t queued; };
uint16_t decoded[64 * 64];  // Worker-only decoder target
// Reserve once in static RAM: no large contiguous heap allocation after TLS.
// The smallest Spotify cover is selected; oversized responses fail safely.
uint8_t jpegBuffer[JPEG_CAP];  // Worker-only; never free() this buffer
String accessToken, refreshToken, artURL;
uint64_t expiresAt = 0, gateUntil = 0, nextPoll = 0, nextArt = 0;
uint32_t errorBackoff = 2000;
bool authStopped = false, artPending = false;
unsigned artAttempts = 0, unauthorizedCount = 0;

uint64_t clockMs() { return (uint64_t)esp_timer_get_time() / 1000ULL; }
void copyText(char* out, size_t cap, const String& s) {
  strlcpy(out, s.c_str(), cap);
}
bool placeholder(const char* s) { return !s[0] || strncmp(s, "YOUR_", 5) == 0; }
void publish() {
  worker.blockedUntil = gateUntil;
  xSemaphoreTake(stateLock, portMAX_DELAY);
  published = worker;
  xSemaphoreGive(stateLock);
}
void status(const char* s) { strlcpy(worker.status, s, sizeof(worker.status)); publish(); }
void placeholderArt() {
  for (int y = 0; y < 64; ++y)
    for (int x = 0; x < 64; ++x)
      worker.art[y * 64 + x] = ((x / 8 + y / 8) & 1) ? DARK : 0x0841;
  ++worker.artRevision;
}
String formEncode(const String& value) {
  String out;
  for (size_t i = 0; i < value.length(); ++i) {
    uint8_t c = value[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') out += char(c);
    else { char b[4]; snprintf(b, sizeof(b), "%%%02X", c); out += b; }
  }
  return out;
}

// Bounded destination: HTTPClient handles chunked transfer framing for us.
// A slow body is also bounded by elapsed time once data starts arriving.
class BoundedSink : public Stream {
 public:
  uint8_t* data; size_t capacity, used = 0; uint64_t started;
  BoundedSink(uint8_t* p, size_t n) : data(p), capacity(n), started(clockMs()) {}
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t* p, size_t n) override {
    if (n > capacity - used || clockMs() - started > 12000 || updating.load()) return 0;
    memcpy(data + used, p, n); used += n; return n;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
};
uint64_t retryDelay(const String& value) {
  // Spotify uses delta-seconds. Also accept an HTTP-date defensively.
  if (value.length()) {
    bool digits = true;
    for (size_t i = 0; i < value.length(); ++i) if (!isDigit(value[i])) digits = false;
    if (digits) {
      unsigned long long seconds = strtoull(value.c_str(), nullptr, 10);
      if (seconds > 31536000ULL) seconds = 31536000ULL;
      return (seconds ? seconds : 1) * 1000ULL;
    }
    struct tm t = {};
    if (strptime(value.c_str(), "%a, %d %b %Y %H:%M:%S GMT", &t)) {
      time_t target = mktime(&t); // configTime sets UTC
      time_t now = time(nullptr);
      if (target > now) return uint64_t(target - now) * 1000ULL;
    }
  }
  return 60000;
}

// 0/negative results are local/network failures; never log response bodies/tokens.
int request(const String& url, const char* method, const String& body,
            bool bearer, uint8_t* output, size_t cap, size_t& used,
            uint64_t& retryMs) {
  used = 0; retryMs = 0;
  WiFiClientSecure tls;
  tls.useBuiltinCACertBundle();  // Certificate chain AND hostname verification
  tls.setHandshakeTimeout(8);
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(5000);
  http.setReuse(false);
  http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
  if (!http.begin(tls, url)) return -100;
  const char* headers[] = {"Retry-After"};
  http.collectHeaders(headers, 1);
  if (bearer) http.addHeader("Authorization", "Bearer " + accessToken);
  if (body.length()) http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  int code = http.sendRequest(method, body);
  if (code == 429) retryMs = retryDelay(http.header("Retry-After"));
  if (output && code == 200) {
    if (http.getSize() > (int)cap) code = -101;
    else {
      BoundedSink sink(output, cap);
      int count = http.writeToStream(&sink);
      if (count < 0 || count != (int)sink.used) code = -102;
      else used = sink.used;
    }
  }
  http.end();
  return code;
}
void failed(int code, uint64_t retryMs, bool tokenEndpoint = false) {
  if (updating.load()) return;
  if (code == 429) {
    gateUntil = clockMs() + retryMs + 250;
    status("Rate limited; waiting");
  } else if (tokenEndpoint && (code == 400 || code == 401 || code == 403)) {
    authStopped = true;
    // Do not retry invalid grants. Preserve a durable stop across reboots.
    prefs.putBool("authstop", true);
    refreshToken = "";
    prefs.remove("refresh");
    status("Reauthorize Spotify");
  } else if (code == 401) {
    accessToken = "";
    gateUntil = clockMs() + (++unauthorizedCount > 1 ? 60000 : 2000);
    status("Access rejected; renewing");
  } else if (code == 403) {
    gateUntil = clockMs() + 300000;
    status("403: scope/account access");
  } else {
    gateUntil = clockMs() + errorBackoff + (esp_random() % 500);
    errorBackoff = errorBackoff < 60000 ? errorBackoff * 2 : 60000;
    if (errorBackoff > 60000) errorBackoff = 60000;
    char msg[64]; snprintf(msg, sizeof(msg), "API/network error %d", code); status(msg);
  }
  Serial.printf("Request status %d (no credentials logged)\n", code);
}
bool refreshAccess() {
  uint8_t* data = (uint8_t*)malloc(8192);
  if (!data) { failed(-103, 0); return false; }
  size_t len; uint64_t retry;
  String body = "grant_type=refresh_token&refresh_token=" + formEncode(refreshToken)
              + "&client_id=" + formEncode(SPOTIFY_CLIENT_ID);
  int code = request("https://accounts.spotify.com/api/token", "POST", body,
                     false, data, 8192, len, retry);
  if (updating.load()) { free(data); return false; }
  if (code != 200) { free(data); failed(code, retry, true); return false; }
  JsonDocument doc;
  auto error = deserializeJson(doc, static_cast<const uint8_t*>(data), len);
  free(data);
  const char* token = doc["access_token"] | "";
  uint32_t seconds = doc["expires_in"] | 0U;
  if (error || !token[0] || seconds == 0 || seconds > 86400) {
    failed(-104, 0); return false;
  }
  accessToken = token;
  const char* replacement = doc["refresh_token"] | "";
  if (replacement[0] && refreshToken != replacement) {
    refreshToken = replacement;
    if (prefs.putString("refresh", refreshToken) == 0)
      Serial.println("NVS token save failed; reauthorization may be needed after reboot");
  }
  expiresAt = clockMs() + uint64_t(seconds > 60 ? seconds - 60 : seconds) * 1000;
  return true;
}
String chooseImage(JsonArray images) {
  static uint64_t lastDiagnostic = 0;
  static bool firstDiagnostic = true;
  bool report = firstDiagnostic || clockMs() - lastDiagnostic >= 30000;
  if (report) {
    firstDiagnostic = false; lastDiagnostic = clockMs();
    Serial.printf("ART: metadata contains %u images\n", (unsigned)images.size());
  }
  String chosen; int best = INT_MAX;
  for (JsonObject image : images) {
    int w = image["width"] | 0, h = image["height"] | 0;
    const char* url = image["url"] | "";
    if (report) Serial.printf("ART: candidate %dx%d, URL present=%s, allowed host=%s\n",
      w, h, url[0] ? "yes" : "no", String(url).startsWith("https://i.scdn.co/") ? "yes" : "no");
    if (w > 0 && h > 0 && w <= 512 && h <= 512 && w < best &&
        String(url).startsWith("https://i.scdn.co/")) { best = w; chosen = url; }
  }
  if (report) Serial.println(chosen.length() ? "ART: image selected" : "ART: no eligible image; download skipped");
  return chosen;
}
void idle(const char* message) {
  if (worker.active || strcmp(worker.title, message)) {
    worker.active = false; worker.playing = false; worker.progressKnown = false;
    worker.duration = worker.progress = 0;
    strlcpy(worker.title, message, sizeof(worker.title));
    strlcpy(worker.artist, "Open Spotify to play", sizeof(worker.artist));
    worker.album[0] = 0; ++worker.revision;
    artURL = ""; artPending = false; placeholderArt();
  }
  worker.sampled = clockMs();
  status("Idle");
}
void fetchPlayback() {
  uint8_t* data = (uint8_t*)malloc(BODY_CAP);
  if (!data) { failed(-103, 0); return; }
  size_t len; uint64_t retry;
  int code = request("https://api.spotify.com/v1/me/player/currently-playing?additional_types=episode",
                     "GET", "", true, data, BODY_CAP, len, retry);
  if (code == 204) { free(data); errorBackoff = 2000; unauthorizedCount = 0; idle("Nothing playing"); nextPoll = clockMs() + IDLE_POLL_MS; return; }
  if (code != 200) { free(data); failed(code, retry); return; }
  // Const input makes ArduinoJson own strings before the HTTP buffer is freed.
  // Filter avoids allocating the full album/artist metadata tree.
  JsonDocument filter;
  filter["is_playing"] = true; filter["progress_ms"] = true;
  filter["currently_playing_type"] = true;
  filter["item"]["name"] = true; filter["item"]["type"] = true;
  filter["item"]["duration_ms"] = true;
  filter["item"]["artists"][0]["name"] = true;
  filter["item"]["album"]["name"] = true;
  filter["item"]["album"]["images"][0] = true;
  filter["item"]["images"][0] = true;
  filter["item"]["show"]["name"] = true;
  filter["item"]["show"]["publisher"] = true;
  JsonDocument doc;
  auto error = deserializeJson(doc, static_cast<const uint8_t*>(data), len, DeserializationOption::Filter(filter));
  free(data);
  if (error) { failed(-104, 0); return; }
  errorBackoff = 2000; unauthorizedCount = 0;
  JsonObject item = doc["item"].as<JsonObject>();
  String type = item["type"] | "";
  if (item.isNull() || (type != "track" && type != "episode")) {
    idle("No track information"); nextPoll = clockMs() + IDLE_POLL_MS; return;
  }
  String title = item["name"] | "Unknown title", artist, album;
  String url;
  if (type == "episode") {
    artist = item["show"]["publisher"] | "Podcast";
    album = item["show"]["name"] | "";
    url = chooseImage(item["images"].as<JsonArray>());
  } else {
    for (JsonObject a : item["artists"].as<JsonArray>()) {
      if (artist.length()) artist += ", ";
      artist += a["name"] | "Unknown artist";
      if (artist.length() >= 190) break;
    }
    album = item["album"]["name"] | "";
    url = chooseImage(item["album"]["images"].as<JsonArray>());
  }
  char titleBuf[192], artistBuf[192], albumBuf[192];
  copyText(titleBuf, sizeof(titleBuf), title);
  copyText(artistBuf, sizeof(artistBuf), artist);
  copyText(albumBuf, sizeof(albumBuf), album);
  if (!worker.active || strcmp(worker.title, titleBuf) || strcmp(worker.artist, artistBuf) ||
      strcmp(worker.album, albumBuf)) ++worker.revision;
  strlcpy(worker.title, titleBuf, sizeof(worker.title));
  strlcpy(worker.artist, artistBuf, sizeof(worker.artist));
  strlcpy(worker.album, albumBuf, sizeof(worker.album));
  worker.active = true;
  worker.playing = doc["is_playing"] | false;
  worker.duration = item["duration_ms"] | 0U;
  worker.progressKnown = !doc["progress_ms"].isNull();
  worker.progress = doc["progress_ms"] | 0U;
  if (worker.progress > worker.duration) worker.progress = worker.duration;
  worker.sampled = clockMs();
  if (url != artURL) {
    artURL = url; artAttempts = 0; nextArt = 0;
    artPending = url.length() > 0; placeholderArt();
  }
  status(worker.playing ? "Playing" : "Paused");
  nextPoll = clockMs() + (worker.playing ? PLAYING_POLL_MS : IDLE_POLL_MS);
}
bool jpegBlock(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* pixels) {
  for (uint16_t row = 0; row < h; ++row)
    for (uint16_t col = 0; col < w; ++col)
      if (x + col >= 0 && x + col < 64 && y + row >= 0 && y + row < 64)
        decoded[(y + row) * 64 + x + col] = pixels[row * w + col];
  return !updating.load();
}
void fetchArt() {
  ++artAttempts;
  Serial.printf("ART: download attempt %u, free heap %u\n", artAttempts, ESP.getFreeHeap());
  uint8_t* data = jpegBuffer;
  Serial.printf("ART: reserved JPEG buffer %u bytes\n", (unsigned)JPEG_CAP);
  size_t len; uint64_t retry;
  int code = request(artURL, "GET", "", false, data, JPEG_CAP, len, retry);
  Serial.printf("ART: download status %d, body %u bytes\n", code, (unsigned)len);
  bool ok = false;
  if (code == 200) {
    uint16_t w = 0, h = 0;
    JRESULT headerResult = TJpgDec.getJpgSize(&w, &h, data, len);
    Serial.printf("ART: JPEG header result %d, dimensions %ux%u\n", (int)headerResult, w, h);
    if (headerResult == JDR_OK && w && h && w <= 512 && h <= 512) {
      uint8_t scale = 1;
      while (scale < 8 && ((w + scale - 1) / scale > 64 || (h + scale - 1) / scale > 64)) scale *= 2;
      TJpgDec.setJpgScale(scale);
      memset(decoded, 0, sizeof(decoded));
      JRESULT decodeResult = TJpgDec.drawJpg((64 - w / scale) / 2, (64 - h / scale) / 2, data, len);
      Serial.printf("ART: decode result %d, scale %u\n", (int)decodeResult, scale);
      ok = decodeResult == JDR_OK;
    }
  }
  if (ok) {
    Serial.println("ART: decoded cover published to display");
    memcpy(worker.art, decoded, sizeof(decoded)); ++worker.artRevision;
    artPending = false; publish();
  } else {
    // Art failures never discard metadata. Only 3 attempts per URL; no flash cache.
    nextArt = clockMs() + (code == 429 ? retry + 250 : 30000);
    if (artAttempts >= 3) artPending = false;
    Serial.printf("Artwork unavailable (%d); keeping placeholder\n", code);
  }
}
void runCommand(const Command& cmd) {
  const char* method = (!strcmp(cmd.action, "next") || !strcmp(cmd.action, "previous")) ? "POST" : "PUT";
  size_t len; uint64_t retry;
  int code = request(String("https://api.spotify.com/v1/me/player/") + cmd.action,
                     method, "", true, nullptr, 0, len, retry);
  if (code == 204 || code == 200) {
    strlcpy(worker.control, "Command accepted by Spotify", sizeof(worker.control));
    nextPoll = clockMs() + 500;
  } else {
    snprintf(worker.control, sizeof(worker.control), "Command HTTP %d%s", code,
             code == 404 ? ": start a device in Spotify" : code == 403 ? ": check Premium/scope/device" : ": not retried");
    // Never replay next/previous after ambiguous failures or a refresh.
    failed(code, retry);
  }
  publish(); commandBusy.store(false);
}
void networkTask(void*) {
  bool nvs = prefs.begin("spotify", false);
  if (!nvs) { authStopped = true; status("NVS failed; restart"); }
  if (nvs) {
    if (prefs.getUInt("cfgver", 0) != TOKEN_CONFIG_VERSION ||
        prefs.getString("client", "") != SPOTIFY_CLIENT_ID) {
      // Intentionally replaces old/exposed credentials on first upgrade.
      bool saved = prefs.putString("refresh", INITIAL_REFRESH_TOKEN) > 0;
      saved = prefs.putBool("authstop", false) > 0 && saved;
      saved = prefs.putString("client", SPOTIFY_CLIENT_ID) > 0 && saved;
      if (saved) prefs.putUInt("cfgver", TOKEN_CONFIG_VERSION);
      else { authStopped = true; status("NVS configuration failed"); }
    }
    refreshToken = prefs.getString("refresh", "");
    authStopped = authStopped || prefs.getBool("authstop", false);
  }
  if (placeholder(SPOTIFY_CLIENT_ID) || placeholder(refreshToken.c_str())) {
    authStopped = true; status("Edit Config.h credentials");
  }
  TJpgDec.setCallback(jpegBlock); TJpgDec.setSwapBytes(false);
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(40));
    if (updating.load()) continue;
    Command cmd;
    if (xQueuePeek(commands, &cmd, 0) == pdTRUE && clockMs() - cmd.queued > 10000) {
      xQueueReceive(commands, &cmd, 0); commandBusy.store(false);
      strlcpy(worker.control, "Command expired; tap again", sizeof(worker.control)); publish();
    }
    if (WiFi.status() != WL_CONNECTED || authStopped) continue;
    if (time(nullptr) < 1735689600) { status("Waiting for NTP time"); continue; }
    if (clockMs() < gateUntil) continue;
    if (accessToken.isEmpty() || clockMs() >= expiresAt) {
      if (!refreshAccess()) continue;
    }
    // A queued command may have expired during the TLS token request.
    if (xQueueReceive(commands, &cmd, 0) == pdTRUE) {
      if (clockMs() - cmd.queued <= 10000) runCommand(cmd);
      else { commandBusy.store(false); strlcpy(worker.control, "Command expired; tap again", sizeof(worker.control)); publish(); }
      continue;
    }
    if (clockMs() >= nextPoll) { fetchPlayback(); continue; }
    if (artPending && clockMs() >= nextArt) fetchArt();
  }
}

// Font has no Unicode coverage. Replace each unsupported UTF-8 codepoint with '?'.
String displayText(const char* source) {
  String out;
  for (const uint8_t* p = (const uint8_t*)source; *p; ++p) {
    if (*p >= 32 && *p < 127) out += char(*p);
    else if (*p >= 0xC0) out += '?';
  }
  return out;
}
uint64_t scrollStart = 0;
void textStrip(int x, int y, int width, const String& text, uint16_t color, bool scroll) {
  strip.fillScreen(0); strip.setTextWrap(false); strip.setTextSize(1); strip.setTextColor(color);
  int textWidth = text.length() * 6;
  int offset = 0;
  if (scroll && textWidth > width) {
    uint64_t elapsed = clockMs() - scrollStart;
    uint32_t travel = (textWidth + 24) * 45;
    uint32_t phase = elapsed % (travel + 1500);
    if (phase > 1500) offset = (phase - 1500) / 45;
  }
  strip.setCursor(-offset, 2); strip.print(text);
  if (offset) { strip.setCursor(textWidth + 24 - offset, 2); strip.print(text); }
  // Canvas is wider than narrow fields; send only the clipped part, row by row.
  for (int row = 0; row < 12; ++row)
    tft.drawRGBBitmap(x, y + row, strip.getBuffer() + row * 152, width, 1);
}
String timeLabel(uint32_t ms) {
  char b[16]; unsigned long sec = ms / 1000;
  snprintf(b, sizeof(b), "%lu:%02lu", sec / 60, sec % 60); return b;
}
void render() {
  static uint64_t lastFrame = 0, lastHeader = 0;
  static uint32_t seenRevision = 0, seenArt = 0;
  static int oldWidth = -1;
  static String lastTimes, lastStatus;
  uint64_t now = clockMs();
  if (now - lastFrame < 50) return;
  lastFrame = now;
  xSemaphoreTake(stateLock, portMAX_DELAY); ui = published; xSemaphoreGive(stateLock);
  bool stale = ui.active && now - ui.sampled > STALE_MS;
  if (ui.revision != seenRevision) {
    seenRevision = ui.revision; scrollStart = now; oldWidth = -1; lastTimes = "";
  }
  if (ui.artRevision != seenArt) {
    seenArt = ui.artRevision; tft.drawRGBBitmap(4, 19, ui.art, 64, 64);
  }
  textStrip(74, 20, 82, displayText(ui.title), ST77XX_WHITE, true);
  textStrip(74, 36, 82, displayText(ui.artist), GREEN, true);
  textStrip(74, 52, 82, displayText(ui.album), DIM, true);
  // Decorative animation only. No microphone, audio stream or beat analysis.
  tft.fillRect(74, 68, 82, 15, ST77XX_BLACK);
  for (int i = 0; i < 13; ++i) {
    int height = ui.playing && !stale ? 2 + ((now / 110 + i * 7) * (i + 3) % 13) : 2;
    tft.fillRect(74 + i * 6, 83 - height, 4, height, GREEN);
  }
  uint64_t progress = ui.progress;
  if (ui.playing && ui.progressKnown) {
    uint64_t elapsed = now - ui.sampled;
    progress += elapsed > STALE_MS ? STALE_MS : elapsed;
  }
  if (progress > ui.duration) progress = ui.duration;
  int width = ui.duration && ui.progressKnown ? progress * 152 / ui.duration : 0;
  if (width != oldWidth) {
    if (oldWidth < 0 || width < oldWidth) { tft.fillRect(4, 90, 152, 4, DARK); oldWidth = 0; }
    if (width > oldWidth) tft.fillRect(4 + oldWidth, 90, width - oldWidth, 4, GREEN);
    oldWidth = width;
  }
  String times = ui.progressKnown ? timeLabel(progress) + " / " + timeLabel(ui.duration) : "--:-- / --:--";
  if (times != lastTimes) { textStrip(4, 98, 152, times, DIM, false); lastTimes = times; }
  String label = WiFi.status() != WL_CONNECTED ? "Wi-Fi reconnecting" :
                 stale ? String("Stale: ") + ui.status : String(ui.status);
  if (label != lastStatus) { textStrip(4, 115, 152, label, GREEN, false); lastStatus = label; }
  if (now - lastHeader >= 1000) {
    lastHeader = now;
    tft.fillRect(0, 0, 160, 14, ST77XX_BLACK);
    tft.setTextSize(1); tft.setTextColor(GREEN); tft.setCursor(4, 3); tft.print("SPOTIFY DECK");
    int rssi = WiFi.RSSI();
    int bars = WiFi.status() != WL_CONNECTED ? 0 : rssi > -55 ? 4 : rssi > -67 ? 3 : rssi > -78 ? 2 : 1;
    for (int i = 0; i < 4; ++i) tft.fillRect(138 + i * 5, 12 - (i + 1) * 2, 3, (i + 1) * 2, i < bars ? GREEN : DARK);
  }
}
String htmlEscape(const char* s) {
  String out;
  for (; *s; ++s) {
    switch (*s) {
      case '&': out += "&amp;"; break; case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break; case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break; default: out += *s;
    }
  }
  return out;
}
bool webAuth() {
  web.sendHeader("Cache-Control", "no-store");
  web.sendHeader("X-Frame-Options", "DENY");
  web.sendHeader("X-Content-Type-Options", "nosniff");
  if (web.authenticate(WEB_USERNAME, WEB_PASSWORD)) return true;
  web.requestAuthentication(DIGEST_AUTH, "Spotify Mini Deck"); return false;
}
void startWeb() {
  csrf = "";
  for (int i = 0; i < 4; ++i) { char b[9]; snprintf(b, sizeof(b), "%08lx", (unsigned long)esp_random()); csrf += b; }
  web.on("/", HTTP_GET, []() {
    if (!webAuth()) return;
    // ui is exclusively accessed by loop task; no token/credentials in response.
    String page = "<!doctype html><meta charset='utf-8'><meta name='viewport' content='width=device-width'>"
                  "<title>Spotify Mini Deck</title><h1>Spotify Mini Deck</h1><p>";
    page += htmlEscape(ui.title) + "<br>" + htmlEscape(ui.artist) + "</p><p>";
    page += htmlEscape(ui.status) + "</p><p>" + htmlEscape(ui.control) + "</p>";
    page += "<form method='post' action='/control'><input type='hidden' name='csrf' value='" + csrf + "'>";
    const char* actions[] = {"previous", "play", "pause", "next"};
    for (const char* a : actions) page += String("<button name='action' value='") + a + "'>" + a + "</button> ";
    page += "</form><p>Commands affect your active Spotify device. Reload to see the result.</p><a href='/'>Reload</a>";
    web.send(200, "text/html; charset=utf-8", page);
  });
  web.on("/control", HTTP_POST, []() {
    if (!webAuth()) return;
    if (web.arg("csrf") != csrf) { web.send(403, "text/plain", "Invalid form token"); return; }
    String a = web.arg("action");
    if (a != "play" && a != "pause" && a != "next" && a != "previous") {
      web.send(400, "text/plain", "Unknown command"); return;
    }
    static uint64_t lastCommand = 0;
    if (updating.load() || WiFi.status() != WL_CONNECTED || clockMs() < ui.blockedUntil ||
        clockMs() - lastCommand < 1000 || commandBusy.exchange(true)) {
      web.send(503, "text/plain", "Busy/offline/backing off. Return to deck and try later."); return;
    }
    Command cmd = {}; copyText(cmd.action, sizeof(cmd.action), a); cmd.queued = clockMs();
    if (xQueueSend(commands, &cmd, 0) != pdTRUE) { commandBusy.store(false); web.send(503, "text/plain", "Queue busy"); return; }
    lastCommand = clockMs();
    web.send(202, "text/html", "Command queued, not yet confirmed.<p><a href='/'>Return to deck / check result</a>");
  });
  web.onNotFound([]() { if (webAuth()) web.send(404, "text/plain", "Not found"); });
  web.begin(); webEnabled = true;
}
void startServices() {
  if (servicesStarted) return;
  servicesStarted = true;
  configTime(0, 0, "pool.ntp.org", "time.google.com");
  if (!placeholder(OTA_PASSWORD) && strlen(OTA_PASSWORD) >= 16) {
    ArduinoOTA.setHostname(HOSTNAME); ArduinoOTA.setPassword(OTA_PASSWORD);
    ArduinoOTA.onStart([]() { updating.store(true); });
    ArduinoOTA.onError([](ota_error_t) { updating.store(false); });
    ArduinoOTA.begin(); otaEnabled = true;
  } else Serial.println("OTA disabled: set a unique password of at least 16 characters");
#if ENABLE_WEB_CONTROLS
  if (!placeholder(WEB_PASSWORD) && strlen(WEB_PASSWORD) >= 16) startWeb();
  else Serial.println("Web controls disabled: set a unique password of at least 16 characters");
#endif
}
void deckSetup() {
  Serial.begin(115200);
  SPI.begin(18, -1, 23, TFT_CS);
  tft.initR(INITR_BLACKTAB); tft.setRotation(1); tft.setTextWrap(false); tft.fillScreen(0);
  stateLock = xSemaphoreCreateMutex(); commands = xQueueCreate(1, sizeof(Command));
  if (!stateLock || !commands || !strip.getBuffer()) {
    tft.setTextColor(ST77XX_RED); tft.print("Memory init failed");
    while (true) delay(1000);
  }
  placeholderArt(); publish();
  WiFi.mode(WIFI_STA); WiFi.setHostname(HOSTNAME); WiFi.setAutoReconnect(true);
  if (!placeholder(WIFI_SSID) && !placeholder(WIFI_PASSWORD)) WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  // Same-core scheduling is supported too. The original target is a dual-core ESP32.
  if (xTaskCreate(networkTask, "spotify-net", 14336, nullptr, 1, nullptr) != pdPASS)
    status("Network task failed");
}
void deckLoop() {
  static bool wasConnected = false;
  static uint64_t lastReconnect = 0, reconnectDelay = 10000;
  bool connected = WiFi.status() == WL_CONNECTED;
  if (connected) {
    startServices();
    if (!wasConnected) {
      Serial.print("Mini Deck IP: "); Serial.println(WiFi.localIP()); reconnectDelay = 10000;
    }
    if (otaEnabled) ArduinoOTA.handle();
    if (webEnabled && !updating.load()) web.handleClient();
  } else if (clockMs() - lastReconnect >= reconnectDelay && !placeholder(WIFI_SSID)) {
    lastReconnect = clockMs(); WiFi.reconnect();
    reconnectDelay = reconnectDelay < 60000 ? reconnectDelay * 2 : 60000;
    if (reconnectDelay > 60000) reconnectDelay = 60000;
  }
  wasConnected = connected;
  if (!updating.load()) render();
  delay(2);
}
