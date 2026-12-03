#include "settings.h"
#include <Preferences.h>
#include "config.h"

// Optional first defaults. Copy secrets.example.h to secrets.h (git-ignored).
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD ""
#endif
#ifndef AP_PASSWORD
#define AP_PASSWORD ""
#endif

namespace Settings {
namespace {
Preferences prefs;
WifiMode s_mode = WifiMode::STA;
String s_ssid, s_pass, s_apSsid, s_apPass;
float s_offset = 0;
bool s_hasOffset = false;
}  // namespace

void load() {
  prefs.begin("pprof", false);
  s_mode = WifiMode(prefs.getUChar("mode", uint8_t(WifiMode::STA)));
  s_ssid = prefs.isKey("ssid") ? prefs.getString("ssid") : String(WIFI_SSID);
  s_pass = prefs.isKey("pass") ? prefs.getString("pass") : String(WIFI_PASSWORD);

  const uint64_t mac = ESP.getEfuseMac();  // bytes little-endian: byte 5 is the last
  const uint8_t b4 = (mac >> 32) & 0xFF, b5 = (mac >> 40) & 0xFF, b3 = (mac >> 24) & 0xFF;
  char buf[32];
  snprintf(buf, sizeof buf, "%s%02X%02X", AP_SSID_PREFIX, b4, b5);
  s_apSsid = buf;

  if (prefs.isKey("appass")) {
    s_apPass = prefs.getString("appass");
  } else if (strlen(AP_PASSWORD) >= 8) {
    s_apPass = AP_PASSWORD;
  } else {
    snprintf(buf, sizeof buf, "pp-%02x%02x%02x", b3, b4, b5);  // printed in STATUS over USB
    s_apPass = buf;
  }

  s_hasOffset = prefs.isKey("offset");
  s_offset = prefs.getFloat("offset", 0);
}

WifiMode wifiMode() { return s_mode; }
void setWifiMode(WifiMode m) {
  s_mode = m;
  prefs.putUChar("mode", uint8_t(m));
}

const String &staSsid() { return s_ssid; }
const String &staPass() { return s_pass; }
void setSta(const String &ssid, const String &pass) {
  s_ssid = ssid;
  s_pass = pass;
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
}

const String &apSsid() { return s_apSsid; }
const String &apPass() { return s_apPass; }
void setApPass(const String &pass) {
  s_apPass = pass;
  prefs.putString("appass", pass);
}

float offsetRaw() { return s_offset; }
bool hasOffset() { return s_hasOffset; }
void setOffsetRaw(float raw) {
  s_offset = raw;
  s_hasOffset = true;
  prefs.putFloat("offset", raw);
}

}  // namespace Settings
