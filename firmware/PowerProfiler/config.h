// Power Profiler configuration. See README.md.
#pragma once
#include <Arduino.h>

#define FW_VERSION "1.0.0"

// --- RAK16000 / INA219 ---
constexpr uint8_t INA219_ADDR = 0x41;       // RAK16000 default
// RAK16000 onboard shunt (nominal 0.1 ohm). The ONLY place the shunt value lives.
// 0.10175 is the effective value for the author's RAK16000, calibrated against a
// handheld meter with 22k-220R loads: at 0.1 it read +1.75% high (shunt tolerance
// plus INA219 gain error). For another RAK16000, start from 0.1 and calibrate it:
// see "Calibration" in README.md.
constexpr float SHUNT_OHMS = 0.10175f;
constexpr float MAX_CURRENT_MA = 400.0f;    // highest current to measure; picks the INA219 PGA range
constexpr uint32_t I2C_HZ = 400000;

// --- Sampling ---
constexpr uint32_t RECORD_PERIOD_US = 1000000;      // one record a second
constexpr uint32_t BUS_READ_PERIOD_US = 1000000;    // bus voltage once a second
constexpr uint16_t MAX_SAMPLES_PER_RECORD = 4096;   // ~1.9 kHz expected
constexpr uint32_t CONVERSION_US_NOMINAL = 532;     // INA219 12-bit conversion
constexpr uint32_t ZERO_SECONDS = 5;
constexpr uint32_t BURST_MAX_SECONDS = 60;
constexpr uint32_t BURST_MAX_RATE_HZ = 2200;        // sizes the burst buffer

// --- Network ---
constexpr uint16_t TCP_PORT = 4210;
constexpr int TCP_SLOTS = 2;   // e.g. the logger and the burst plotter at once; a third is refused
constexpr const char *MDNS_HOST = "powerprofiler";
constexpr const char *AP_SSID_PREFIX = "PowerProfiler-";
constexpr const char *NTP_SERVER = "pool.ntp.org";
constexpr uint32_t STA_REJOIN_AFTER_MS = 60000;     // kick WiFi.begin() again if still down

// --- 1 s record ring buffer (PSRAM) ---
constexpr uint32_t RING_TARGET_RECORDS = 24UL * 3600;  // 24 h if PSRAM allows
constexpr uint32_t RING_MIN_RECORDS = 6UL * 3600;      // spec minimum

// --- RAK3312 LEDs ---
constexpr uint8_t LED_LEVEL_ON = HIGH;
