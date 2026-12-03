// Settings kept in NVS (survive power-off).
#pragma once
#include <Arduino.h>

namespace Settings {

enum class WifiMode : uint8_t { STA = 0, AP = 1 };

void load();

WifiMode wifiMode();
void setWifiMode(WifiMode m);

const String &staSsid();
const String &staPass();
void setSta(const String &ssid, const String &pass);

const String &apSsid();   // PowerProfiler-XXXX, from the MAC
const String &apPass();
void setApPass(const String &pass);

float offsetRaw();        // shunt counts; 0 if never zeroed
bool hasOffset();
void setOffsetRaw(float raw);

}  // namespace Settings
