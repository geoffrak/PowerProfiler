// The 1 s record passed from the sampler to the network side.
#pragma once
#include <Arduino.h>

struct Record {
  uint32_t seq;        // increments every second from boot
  uint32_t uptimeMs;
  uint32_t utc;        // epoch seconds, 0 = unknown (filled by the network task)
  uint16_t n;          // samples in this second
  uint16_t missed;     // conversions that came and went unread
  uint16_t ovf;        // samples at the edge of the INA219 range
  uint16_t i2cErr;     // failed I2C transactions this second
  uint32_t qdrop;      // records dropped because the queue was full (cumulative)
  int8_t rssi;         // dBm in router mode, 0 = n/a (filled by the network task)
  float meanMa;        // time-weighted mean
  float minMa;
  float maxMa;
  float p10Ma;         // 10th percentile
  float baseMa;        // baseline: mean of the middle 80% of samples (interdecile mean)
  float vbusV;         // NAN if not read yet
  double mAh;          // charge since boot, from every sample
};
