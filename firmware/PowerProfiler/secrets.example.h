// Copy to secrets.h (git-ignored) to give first-boot defaults.
// These are only used until you set values over USB with WIFI / APPASS,
// which are stored on the board and take priority.
#pragma once
#define WIFI_SSID "your-router-ssid"
#define WIFI_PASSWORD "your-router-password"
#define AP_PASSWORD "at-least-8-chars"
