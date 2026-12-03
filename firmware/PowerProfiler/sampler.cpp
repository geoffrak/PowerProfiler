#include "sampler.h"
#include <Wire.h>
#include <algorithm>
#include <cmath>
#include "config.h"

namespace Sampler {
namespace {

// INA219 registers and bits
constexpr uint8_t REG_CONFIG = 0x00;
constexpr uint8_t REG_SHUNT = 0x01;
constexpr uint8_t REG_BUS = 0x02;
constexpr uint8_t REG_POWER = 0x03;
constexpr uint16_t BUS_CNVR = 0x0002;
constexpr uint16_t ADC_12BIT = 0x3;
constexpr uint16_t MODE_SHUNT_CONT = 0x5;
constexpr uint16_t MODE_SHUNT_BUS_CONT = 0x7;

QueueHandle_t q = nullptr;     // finished Records -> network task
QueueHandle_t sumQ = nullptr;  // Summaries -> recorder task

// Raw-sample buffers handed from the sampler to the recorder task, which does
// the per-record work (percentile sort) on core 0 so the sampler never stalls.
// With POOL buffers and a summary queue POOL-2 deep, a buffer is never reused
// while the recorder might still be reading it.
constexpr int POOL = 4;
int16_t rawPool[POOL][MAX_SAMPLES_PER_RECORD];
struct Summary {
  Record r;        // everything except p10Ma and baseMa
  uint8_t buf;     // rawPool index
  uint16_t m;      // samples stored in it
  float offsetRaw;
};
std::atomic<uint32_t> s_qdrop{0};
std::atomic<bool> s_inaOk{false};
std::atomic<uint32_t> s_nextSeq{0};
volatile float s_offsetRaw = 0;
volatile float s_convUs = CONVERSION_US_NOMINAL;
uint16_t s_pg = 0;           // PGA code 0..3
uint16_t s_rangeMv = 40;
int16_t s_fsCounts = 4000;   // shunt counts at full scale
float s_lsbMa = 0;

std::atomic<uint8_t> s_zeroState{IDLE};
volatile float s_zeroRaw = 0;
volatile uint32_t s_zeroN = 0;

std::atomic<uint8_t> s_burstState{IDLE};
BurstSample *s_burstBuf = nullptr;
uint32_t s_burstCap = 0;
uint32_t s_burstDurUs = 0;
volatile uint32_t s_burstCount = 0;

uint8_t curPtr = 0xFF;  // INA219 register pointer, so repeat reads skip the pointer write

bool writeReg(uint8_t reg, uint16_t v) {
  Wire.beginTransmission(INA219_ADDR);
  Wire.write(reg);
  Wire.write(uint8_t(v >> 8));
  Wire.write(uint8_t(v & 0xFF));
  bool ok = Wire.endTransmission() == 0;
  curPtr = ok ? reg : 0xFF;
  return ok;
}

bool readReg(uint8_t reg, uint16_t &v) {
  if (curPtr != reg) {
    Wire.beginTransmission(INA219_ADDR);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) {
      curPtr = 0xFF;
      return false;
    }
    curPtr = reg;
  }
  if (Wire.requestFrom(INA219_ADDR, (uint8_t)2) != 2) {
    curPtr = 0xFF;
    return false;
  }
  uint16_t hi = Wire.read();
  v = (hi << 8) | uint16_t(Wire.read());
  return true;
}

uint16_t configWord(uint16_t mode) {
  // BRNG=0 (16 V), PGA, BADC 12-bit, SADC 12-bit single sample, mode
  return (s_pg << 11) | (ADC_12BIT << 7) | (ADC_12BIT << 3) | mode;
}

bool inaInit() {
  curPtr = 0xFF;
  if (!writeReg(REG_CONFIG, 0x8000)) return false;  // reset
  delay(2);
  if (!writeReg(REG_CONFIG, configWord(MODE_SHUNT_CONT))) return false;
  uint16_t back;
  if (!readReg(REG_CONFIG, back)) return false;
  return back == configWord(MODE_SHUNT_CONT);
}

inline float rawToMa(float raw) { return (raw - s_offsetRaw) * s_lsbMa; }

void task(void *) {
  while (!inaInit()) {
    s_inaOk = false;
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
  s_inaOk = true;

  uint8_t cur = 0;  // rawPool buffer being filled
  int16_t *rawBuf = rawPool[cur];
  uint32_t seq = 0;
  int64_t recStart = esp_timer_get_time();
  int64_t lastT = 0;
  // Bus reading half a second off the record boundary, so the two never coincide.
  int64_t nextBusT = recStart + RECORD_PERIOD_US / 2;
  bool busCycle = false;
  bool skipNext = true;
  double totalMaUs = 0;  // charge since boot, mA·µs

  // per-record accumulators
  double recMaUs = 0;
  int64_t recDtUs = 0;
  uint32_t n = 0;
  int16_t minRaw = INT16_MAX, maxRaw = INT16_MIN;
  uint32_t missed = 0, ovf = 0, i2cErr = 0;
  float lastMa = 0;
  float vbus = NAN;

  // zero / burst working state
  double zSum = 0;
  uint32_t zN = 0;
  int64_t zStart = 0;
  int64_t bStart = 0;
  uint32_t bIdx = 0;

  for (;;) {
    uint16_t bus;
    if (!readReg(REG_BUS, bus)) {
      i2cErr++;
      skipNext = true;
      if (i2cErr > 50 && n == 0) {  // sensor gone: re-init
        s_inaOk = false;
        while (!inaInit()) vTaskDelay(pdMS_TO_TICKS(1000));
        s_inaOk = true;
      }
      continue;
    }
    if (!(bus & BUS_CNVR)) continue;  // poll until the next conversion lands

    const int64_t t = esp_timer_get_time();
    uint16_t sh;
    if (!readReg(REG_SHUNT, sh)) {
      i2cErr++;
      skipNext = true;
      continue;
    }
    const bool skipThis = skipNext;  // this gap follows a config write or an I2C error
    skipNext = false;
    if (busCycle) {
      vbus = (bus >> 3) * 0.004f;
      writeReg(REG_CONFIG, configWord(MODE_SHUNT_CONT));  // back to shunt-only; clears CNVR
      busCycle = false;
      skipNext = true;
    } else {
      uint16_t dummy;
      if (!readReg(REG_POWER, dummy)) i2cErr++;  // reading POWER clears CNVR
    }

    const int16_t raw = int16_t(sh);
    const float ma = rawToMa(raw);
    const int64_t dt = lastT ? (t - lastT) : 0;

    if (!skipThis && dt > 0) {
      const float conv = s_convUs;
      if (dt > 1.5f * conv) {
        missed += lroundf(dt / conv) - 1;
      } else if (dt < 1.3f * CONVERSION_US_NOMINAL) {
        s_convUs = conv * 0.995f + dt * 0.005f;
      }
    }
    lastT = t;
    lastMa = ma;

    totalMaUs += double(ma) * dt;
    recMaUs += double(ma) * dt;
    recDtUs += dt;
    if (n < MAX_SAMPLES_PER_RECORD) rawBuf[n] = raw;
    n++;
    if (raw < minRaw) minRaw = raw;
    if (raw > maxRaw) maxRaw = raw;
    if (raw >= s_fsCounts - 1 || raw <= -s_fsCounts + 1) ovf++;

    // Zero
    uint8_t zs = s_zeroState.load();
    if (zs == ARMED) {
      zSum = 0;
      zN = 0;
      zStart = t;
      s_zeroState = RUNNING;
      zs = RUNNING;
    }
    if (zs == RUNNING) {
      zSum += raw;
      zN++;
      if (t - zStart >= int64_t(ZERO_SECONDS) * 1000000) {
        s_zeroRaw = float(zSum / zN);
        s_zeroN = zN;
        s_offsetRaw = s_zeroRaw;
        s_zeroState = DONE;
      }
    }

    // Burst
    uint8_t bs = s_burstState.load();
    if (bs == ARMED && !busCycle && !skipNext) {  // start on a clean sample, not mid bus reading
      bStart = t;
      bIdx = 0;
      s_burstState = RUNNING;
      bs = RUNNING;
    }
    if (bs == RUNNING) {
      s_burstBuf[bIdx++] = {uint32_t(t - bStart), raw};
      if (bIdx >= s_burstCap || t - bStart >= s_burstDurUs) {
        s_burstCount = bIdx;
        s_burstState = DONE;
      }
    }

    // Bus voltage once a second
    // Skipped while a burst is armed or running: switching the INA219 to read
    // the bus costs ~2 ms of shunt samples, which would put a hole in the waveform.
    // VBUS in the 1 s records just holds its last value until the burst ends.
    if (!busCycle && t >= nextBusT && bs != ARMED && bs != RUNNING) {
      if (writeReg(REG_CONFIG, configWord(MODE_SHUNT_BUS_CONT))) busCycle = true;
      nextBusT += BUS_READ_PERIOD_US;
      if (t >= nextBusT) nextBusT = t + BUS_READ_PERIOD_US;  // fell far behind: resync
      skipNext = true;
    }

    // 1 s record: summarise here, hand the samples to the recorder task
    if (t - recStart >= RECORD_PERIOD_US) {
      Summary sm;
      Record &r = sm.r;
      r = {};
      r.seq = seq++;
      r.uptimeMs = millis();
      r.n = n > 0xFFFF ? 0xFFFF : n;
      r.missed = missed > 0xFFFF ? 0xFFFF : missed;
      r.ovf = ovf > 0xFFFF ? 0xFFFF : ovf;
      r.i2cErr = i2cErr > 0xFFFF ? 0xFFFF : i2cErr;
      r.meanMa = recDtUs > 0 ? float(recMaUs / recDtUs) : lastMa;
      r.minMa = rawToMa(minRaw);
      r.maxMa = rawToMa(maxRaw);
      r.vbusV = vbus;
      r.mAh = totalMaUs / 3.6e9;
      sm.buf = cur;
      sm.m = n < MAX_SAMPLES_PER_RECORD ? n : MAX_SAMPLES_PER_RECORD;
      sm.offsetRaw = s_offsetRaw;
      if (xQueueSend(sumQ, &sm, 0) == pdTRUE) {
        cur = (cur + 1) % POOL;
        rawBuf = rawPool[cur];
      } else {
        s_qdrop++;  // recorder far behind: drop this second, keep the buffer
      }
      s_nextSeq = seq;

      recStart += RECORD_PERIOD_US;
      if (t - recStart >= RECORD_PERIOD_US) recStart = t;  // fell far behind: resync
      recMaUs = 0;
      recDtUs = 0;
      n = 0;
      minRaw = INT16_MAX;
      maxRaw = INT16_MIN;
      missed = ovf = i2cErr = 0;
    }
  }
}

// Core 0: finishes each record (P10 and the baseline) and queues it for the network task.
void recorderTask(void *) {
  Summary sm;
  for (;;) {
    if (xQueueReceive(sumQ, &sm, portMAX_DELAY) != pdTRUE) continue;
    int16_t *b = rawPool[sm.buf];
    if (sm.m) {
      // Baseline: mean of the middle 80% of samples (by rank). Short events
      // (<10% of the second) are trimmed off the top; trimming the bottom
      // equally keeps it unbiased by noise, and as a mean it resolves well
      // below the 0.1 mA step. P10 alone reads low by ~1.3 noise widths.
      std::sort(b, b + sm.m);
      const uint32_t lo = sm.m / 10, hi = sm.m - sm.m / 10;
      int32_t sum = 0;
      for (uint32_t i = lo; i < hi; i++) sum += b[i];
      sm.r.p10Ma = (b[lo] - sm.offsetRaw) * s_lsbMa;
      sm.r.baseMa = (float(sum) / float(hi - lo) - sm.offsetRaw) * s_lsbMa;
    } else {
      sm.r.p10Ma = sm.r.baseMa = NAN;
    }
    sm.r.qdrop = s_qdrop;  // drops before this record
    if (xQueueSend(q, &sm.r, 0) != pdTRUE) s_qdrop++;
  }
}

}  // namespace

void begin(float offsetRaw) {
  s_offsetRaw = offsetRaw;
  const float needMv = MAX_CURRENT_MA * SHUNT_OHMS;
  s_pg = needMv <= 40 ? 0 : needMv <= 80 ? 1 : needMv <= 160 ? 2 : 3;
  s_rangeMv = 40 << s_pg;
  s_fsCounts = s_rangeMv * 100;           // 10 µV per count
  s_lsbMa = 0.01f / SHUNT_OHMS;           // 10 µV / R, in mA
  q = xQueueCreate(64, sizeof(Record));
  sumQ = xQueueCreate(POOL - 2, sizeof(Summary));
  xTaskCreatePinnedToCore(recorderTask, "recorder", 4096, nullptr, 5, nullptr, 0);
  Wire.begin(SDA, SCL, I2C_HZ);
  Wire.setTimeOut(20);
  xTaskCreatePinnedToCore(task, "sampler", 6144, nullptr, configMAX_PRIORITIES - 2, nullptr, 1);
}

QueueHandle_t queue() { return q; }
bool inaOk() { return s_inaOk; }
float offsetRaw() { return s_offsetRaw; }
float lsbMa() { return s_lsbMa; }
uint16_t pgaRangeMv() { return s_rangeMv; }
float conversionUs() { return s_convUs; }
uint32_t nextSeq() { return s_nextSeq; }

std::atomic<uint8_t> &zeroState() { return s_zeroState; }
void zeroRequest() {
  uint8_t idle = IDLE;
  s_zeroState.compare_exchange_strong(idle, ARMED);
}
float zeroResultRaw() { return s_zeroRaw; }
uint32_t zeroSamples() { return s_zeroN; }
void zeroAck() { s_zeroState = IDLE; }

std::atomic<uint8_t> &burstState() { return s_burstState; }
bool burstArm(BurstSample *buf, uint32_t capacity, uint32_t durationUs) {
  if (s_burstState.load() != IDLE) return false;
  s_burstBuf = buf;
  s_burstCap = capacity;
  s_burstDurUs = durationUs;
  s_burstCount = 0;
  s_burstState = ARMED;
  return true;
}
uint32_t burstCount() { return s_burstCount; }
uint32_t burstDurationUs() { return s_burstDurUs; }
void burstAck() { s_burstState = IDLE; }

}  // namespace Sampler
