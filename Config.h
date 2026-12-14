#pragma once
// Replace placeholders locally. Never share a configured copy.
static const char WIFI_SSID[] = "Wifi name";
static const char WIFI_PASSWORD[] = "Wif password";
static const char SPOTIFY_CLIENT_ID[] = "Client ID";
static const char INITIAL_REFRESH_TOKEN[] = "token";
static const char OTA_PASSWORD[] = "Password";
static const char HOSTNAME[] = "spotify-mini-deck";

// Increment whenever replacing INITIAL_REFRESH_TOKEN or changing Spotify app.
// Stored rotated tokens otherwise take precedence, preserving them across OTA.
static const uint32_t TOKEN_CONFIG_VERSION = 3;
#ifndef ENABLE_WEB_CONTROLS
#define ENABLE_WEB_CONTROLS 0
#endif
static const char WEB_USERNAME[] = "deck";
static const char WEB_PASSWORD[] = "YOUR_NEW_LONG_WEB_PASSWORD";
static const uint32_t PLAYING_POLL_MS = 5000;
static const uint32_t IDLE_POLL_MS = 2000;
static const uint32_t STALE_MS = 20000;
