// INA219 sampler: runs alone on core 1, polls every conversion, makes 1 s records.
#pragma once
#include <Arduino.h>
#include <atomic>
#include "record.h"

namespace Sampler {

struct __attribute__((packed)) BurstSample {
  uint32_t tUs;   // since burst start
  int16_t raw;    // shunt register, offset NOT subtracted
};

enum : uint8_t { IDLE = 0, ARMED, RUNNING, DONE };

// Starts I2C, the INA219, and the sampler task. offsetRaw is in shunt counts.
void begin(float offsetRaw);

QueueHandle_t queue();     // Record items, one a second
bool inaOk();
float offsetRaw();
float lsbMa();             // mA per shunt count
uint16_t pgaRangeMv();
float conversionUs();      // measured conversion period
uint32_t nextSeq();

// Zero: request(), then poll state; when DONE read result and call ack().
std::atomic<uint8_t> &zeroState();
void zeroRequest();
float zeroResultRaw();
uint32_t zeroSamples();
void zeroAck();

// Burst: arm with a buffer the caller owns; when DONE read count and call ack().
std::atomic<uint8_t> &burstState();
bool burstArm(BurstSample *buf, uint32_t capacity, uint32_t durationUs);
uint32_t burstCount();
uint32_t burstDurationUs();
void burstAck();

}  // namespace Sampler
