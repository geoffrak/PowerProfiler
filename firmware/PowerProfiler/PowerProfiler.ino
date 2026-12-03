// Power Profiler: RAK3312 (ESP32-S3) + RAK19007 + RAK16000 (INA219).
// Measures a device's battery current and sends 1 s records over Wi-Fi (TCP)
// and USB serial. See README.md.
//
// Core 1: sampler task only (polls every INA219 conversion).
// Core 0: Wi-Fi, TCP, USB serial, commands, record ring buffer.

#include <SPI.h>
#include "config.h"
#include "net.h"
#include "sampler.h"
#include "settings.h"

// The onboard SX1262 is unused. Reset it and put it in cold sleep so it's in
// a known state, and power down its antenna switch.
static void loraSleep() {
  pinMode(LORA_ANT_SWITCH, OUTPUT);
  digitalWrite(LORA_ANT_SWITCH, LOW);
  pinMode(LORA_CS, OUTPUT);
  digitalWrite(LORA_CS, HIGH);
  pinMode(LORA_BUSY, INPUT);
  pinMode(LORA_RST, OUTPUT);
  digitalWrite(LORA_RST, LOW);
  delay(2);
  digitalWrite(LORA_RST, HIGH);
  const uint32_t t0 = millis();
  while (digitalRead(LORA_BUSY) && millis() - t0 < 100) delay(1);

  SPIClass spi(FSPI);
  spi.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_CS);
  spi.beginTransaction(SPISettings(2000000, MSBFIRST, SPI_MODE0));
  digitalWrite(LORA_CS, LOW);
  spi.transfer(0x84);  // SetSleep
  spi.transfer(0x00);  // cold start, no RTC wake
  digitalWrite(LORA_CS, HIGH);
  spi.endTransaction();
  spi.end();
}

void setup() {
  Serial.setTxBufferSize(4096);
  Serial.begin(115200);

  loraSleep();

  pinMode(WB_IO2, OUTPUT);  // sensor-slot power
  digitalWrite(WB_IO2, HIGH);
  delay(300);

  Settings::load();
  Sampler::begin(Settings::offsetRaw());
  Net::begin();
}

void loop() {
  vTaskDelete(nullptr);  // everything runs in the sampler and net tasks
}
