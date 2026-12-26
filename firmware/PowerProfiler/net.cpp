#include "net.h"
#include <ESPmDNS.h>
#include <WiFi.h>
#include <time.h>
#include "config.h"
#include "record.h"
#include "sampler.h"
#include "settings.h"

using Settings::WifiMode;

namespace Net {
namespace {

// ---------------- Record ring (PSRAM) ----------------
Record *ring = nullptr;
uint32_t ringCap = 0;
uint32_t ringNext = 0;  // seq after the newest stored record

uint32_t ringOldest() { return ringNext > ringCap ? ringNext - ringCap : 0; }

void ringPush(const Record &r) {
  ring[r.seq % ringCap] = r;
  ringNext = r.seq + 1;
}

// ---------------- Channels: USB serial and TCP_SLOTS TCP clients ----------------
struct Channel {
  const char *name;
  bool isTcp;
  WiFiClient client{};
  bool wasActive = false;
  uint32_t cursor = 0;  // next seq to send
  char in[192] = {};
  uint16_t inLen = 0;
  bool burstSending = false;
  uint32_t burstIdx = 0;
};
Channel usb{"USB", false};
Channel tcp[TCP_SLOTS] = {{"TCP1", true}, {"TCP2", true}};
static_assert(TCP_SLOTS == 2, "tcp[] initialiser lists two slots");

// The USB driver's connected flag can flicker during a burst, so USB only counts
// as gone once the flag has been down for a while.
uint32_t usbUpMs = 0;
bool usbUp = false;

bool usbActive() {
  if (Serial) {
    usbUp = true;
    usbUpMs = millis();
  } else if (millis() - usbUpMs > 1000) {
    usbUp = false;
  }
  return usbUp;
}

bool active(Channel &ch) { return ch.isTcp ? bool(ch.client) && ch.client.connected() : usbActive(); }

// False if the text didn't go out; the connection is then treated as closed.
bool send(Channel &ch, const char *s, size_t len) {
  if (!active(ch)) return false;
  if (ch.isTcp) {
    if (ch.client.write(reinterpret_cast<const uint8_t *>(s), len) == len) return true;
    ch.client.stop();
    return false;
  }
  // Wait for room rather than let the USB driver drop bytes (bursts outrun it).
  const uint32_t t0 = millis();
  while (size_t(Serial.availableForWrite()) < len || !Serial) {
    if (millis() - t0 > 500) {
      // Nobody is reading. This write makes the driver notice and clear its flag.
      Serial.write(reinterpret_cast<const uint8_t *>(s), len);
      usbUp = false;
      usbUpMs = millis() - 2000;
      return false;
    }
    vTaskDelay(1);
  }
  return Serial.write(reinterpret_cast<const uint8_t *>(s), len) == len;
}

void sendf(Channel &ch, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sendf(Channel &ch, const char *fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (n > 0) send(ch, buf, n < int(sizeof buf) ? n : sizeof buf - 1);
}

#define BROADCAST(...)                          \
  do {                                          \
    sendf(usb, __VA_ARGS__);                    \
    for (auto &t_ : tcp) sendf(t_, __VA_ARGS__); \
  } while (0)

int tcpClients() {
  int n = 0;
  for (auto &t : tcp) n += active(t) ? 1 : 0;
  return n;
}

uint32_t bootId = 0;  // random per boot, so a client can tell the profiler restarted

// ---------------- Wi-Fi ----------------
WiFiServer server(TCP_PORT);
WifiMode activeMode = WifiMode::STA;
const char *modeReason = "setting";
bool staWasConnected = false;
uint32_t staDownSince = 0;
bool mdnsTried = false;
bool ntpStarted = false;

const char *modeName(WifiMode m) { return m == WifiMode::STA ? "STA" : "AP"; }

void startMdns() {
  MDNS.end();
  if (MDNS.begin(MDNS_HOST)) {
    MDNS.addService("powerprofiler", "tcp", TCP_PORT);
  } else {
    BROADCAST("# MDNS FAILED\n");
  }
  mdnsTried = true;
}

void dropBurstOwner(Channel &ch);

void wifiStart() {
  for (auto &t : tcp) {
    if (t.client) t.client.stop();
    dropBurstOwner(t);
  }
  MDNS.end();
  mdnsTried = false;
  WiFi.disconnect(true);
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(100);

  const bool wantSta = Settings::wifiMode() == WifiMode::STA;
  if (wantSta && Settings::staSsid().length()) {
    activeMode = WifiMode::STA;
    modeReason = "setting";
    WiFi.setHostname(MDNS_HOST);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setAutoReconnect(true);
    WiFi.begin(Settings::staSsid().c_str(), Settings::staPass().c_str());
    staWasConnected = false;
    staDownSince = millis();
    BROADCAST("# WIFI MODE=STA JOINING SSID=%s\n", Settings::staSsid().c_str());
  } else {
    activeMode = WifiMode::AP;
    modeReason = wantSta ? "no-router-credentials" : "setting";
    WiFi.mode(WIFI_AP);
    WiFi.softAP(Settings::apSsid().c_str(), Settings::apPass().c_str());
    WiFi.setSleep(false);
    BROADCAST("# WIFI MODE=AP SSID=%s IP=%s REASON=%s\n", Settings::apSsid().c_str(),
              WiFi.softAPIP().toString().c_str(), modeReason);
  }
  server.end();
  server.begin();
  server.setNoDelay(true);
}

void wifiService() {
  if (activeMode == WifiMode::AP) {
    if (!mdnsTried) startMdns();
    return;
  }
  const bool up = WiFi.status() == WL_CONNECTED;
  if (up && !staWasConnected) {
    BROADCAST("# WIFI CONNECTED IP=%s RSSI=%d\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    if (!ntpStarted) {
      configTime(0, 0, NTP_SERVER);
      ntpStarted = true;
    }
    startMdns();
  } else if (!up && staWasConnected) {
    BROADCAST("# WIFI LOST\n");
    staDownSince = millis();
  } else if (!up && millis() - staDownSince > STA_REJOIN_AFTER_MS) {
    WiFi.disconnect();
    WiFi.begin(Settings::staSsid().c_str(), Settings::staPass().c_str());
    staDownSince = millis();
  }
  staWasConnected = up;
}

String ipString() {
  if (activeMode == WifiMode::AP) return WiFi.softAPIP().toString();
  return WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("none");
}

// ---------------- Output ----------------
void sendStatus(Channel &ch) {
  const bool staUp = activeMode == WifiMode::STA && WiFi.status() == WL_CONNECTED;
  sendf(ch,
        "STATUS FW=%s BOOT=%08lx UP_S=%.3f INA=%s MODE=%s MODE_SETTING=%s MODE_REASON=%s SSID=%s IP=%s PORT=%u RSSI=%d "
        "AP_CLIENTS=%d TCP_CLIENTS=%d/%d PSRAM_KB=%u SHUNT_OHMS=%.4f PGA_MV=%u LSB_MA=%.4f "
        "OFFSET_MA=%.4f OFFSET_SAVED=%d RING=%lu/%lu NEXT_SEQ=%lu CONV_US=%.1f\n",
        FW_VERSION, (unsigned long)bootId, millis() / 1000.0, Sampler::inaOk() ? "OK" : "FAIL", modeName(activeMode),
        modeName(Settings::wifiMode()), modeReason,
        activeMode == WifiMode::AP ? Settings::apSsid().c_str() : Settings::staSsid().c_str(),
        ipString().c_str(), TCP_PORT, staUp ? WiFi.RSSI() : 0,
        activeMode == WifiMode::AP ? WiFi.softAPgetStationNum() : 0, tcpClients(), TCP_SLOTS,
        unsigned(ESP.getPsramSize() / 1024), SHUNT_OHMS, Sampler::pgaRangeMv(), Sampler::lsbMa(),
        Sampler::offsetRaw() * Sampler::lsbMa(), Settings::hasOffset() ? 1 : 0,
        (unsigned long)(ringNext - ringOldest()), (unsigned long)ringCap, (unsigned long)ringNext,
        Sampler::conversionUs());
  if (!ch.isTcp) sendf(ch, "# AP_SSID=%s AP_PASS=%s\n", Settings::apSsid().c_str(), Settings::apPass().c_str());
}

void sendBanner(Channel &ch) {
  sendf(ch, "# PowerProfiler FW=%s on %s. Type HELP for commands.\n", FW_VERSION, ch.name);
  sendStatus(ch);
}

bool sendRecord(Channel &ch, const Record &r) {
  char buf[400];
  int n = snprintf(buf, sizeof buf,
                   "SEQ=%lu UP_S=%.3f N=%u MEAN_MA=%.4f BASE_MA=%.4f MIN_MA=%.2f MAX_MA=%.2f P10_MA=%.2f ",
                   (unsigned long)r.seq, r.uptimeMs / 1000.0, r.n, r.meanMa, r.baseMa, r.minMa, r.maxMa, r.p10Ma);
  if (isnan(r.vbusV))
    n += snprintf(buf + n, sizeof buf - n, "VBUS_V=NA ");
  else
    n += snprintf(buf + n, sizeof buf - n, "VBUS_V=%.3f ", r.vbusV);
  n += snprintf(buf + n, sizeof buf - n, "MAH=%.6f MISS=%u OVF=%u I2CERR=%u QDROP=%lu", r.mAh, r.missed,
                r.ovf, r.i2cErr, (unsigned long)r.qdrop);
  if (r.rssi) n += snprintf(buf + n, sizeof buf - n, " RSSI=%d", r.rssi);
  if (r.utc) {
    time_t t = r.utc;
    struct tm tm;
    gmtime_r(&t, &tm);
    n += strftime(buf + n, sizeof buf - n, " UTC=%Y-%m-%dT%H:%M:%SZ", &tm);
  }
  n += snprintf(buf + n, sizeof buf - n, "\n");
  return send(ch, buf, n);
}

// ---------------- Burst ----------------
Sampler::BurstSample *burstBuf = nullptr;
Channel *burstOwner = nullptr;

// A burst's requester is gone (or its slot is being reused): don't send it to anyone else.
void dropBurstOwner(Channel &ch) {
  if (burstOwner == &ch) {
    burstOwner = nullptr;
    ch.burstSending = false;
  }
}

void burstFinish() {
  free(burstBuf);
  burstBuf = nullptr;
  if (burstOwner) {
    burstOwner->burstSending = false;
    burstOwner = nullptr;
  }
  Sampler::burstAck();
}

// Returns true if it sent anything (keeps the loop busy).
bool burstService() {
  if (!burstBuf) return false;
  if (!burstOwner || !active(*burstOwner)) {
    // Requester went away: let a running capture finish, then drop it.
    if (Sampler::burstState().load() == Sampler::DONE) burstFinish();
    return false;
  }
  if (Sampler::burstState().load() != Sampler::DONE) return false;
  Channel &ch = *burstOwner;
  const uint32_t n = Sampler::burstCount();
  const float lsb = Sampler::lsbMa(), off = Sampler::offsetRaw();
  if (!ch.burstSending) {
    ch.burstSending = true;
    ch.burstIdx = 0;
    const float secs = n ? burstBuf[n - 1].tUs / 1e6f : 0;
    sendf(ch, "BURST_BEGIN N=%lu SECONDS=%.3f RATE_HZ=%.1f OFFSET_MA=%.4f COLUMNS=t_us,ma\n", (unsigned long)n,
          secs, secs > 0 ? (n - 1) / secs : 0.0f, off * lsb);
  }
  char buf[1400];
  int len = 0;
  const uint32_t from = ch.burstIdx;
  for (int i = 0; i < 64 && ch.burstIdx < n; i++, ch.burstIdx++) {
    const auto &s = burstBuf[ch.burstIdx];
    len += snprintf(buf + len, sizeof buf - len, "%lu,%.2f\n", (unsigned long)s.tUs, (s.raw - off) * lsb);
  }
  if (!send(ch, buf, len)) {
    ch.burstIdx = from;  // not sent: try again, unless the requester has gone
    return true;
  }
  if (ch.burstIdx >= n) {
    sendf(ch, "BURST_END N=%lu\n", (unsigned long)n);
    burstFinish();
  }
  return true;
}

// ---------------- Per-channel record output ----------------
// Run before readInput(), so a SINCE sent right after connecting isn't overwritten.
void connCheck(Channel &ch) {
  const bool on = active(ch);
  if (on && !ch.wasActive) {
    ch.cursor = ringNext;  // a new connection starts live; SINCE asks for history
    ch.inLen = 0;
    sendBanner(ch);
  }
  ch.wasActive = on;
}

bool pump(Channel &ch) {
  if (!active(ch) || ch.burstSending) return false;
  bool sent = false;
  for (int budget = 20; budget > 0 && ch.cursor < ringNext; budget--) {
    const uint32_t oldest = ringOldest();
    if (ch.cursor < oldest) {
      sendf(ch, "# GAP FROM=%lu TO=%lu REASON=buffer\n", (unsigned long)ch.cursor, (unsigned long)(oldest - 1));
      ch.cursor = oldest;
      continue;
    }
    const Record &r = ring[ch.cursor % ringCap];
    if (r.seq != ch.cursor) {
      sendf(ch, "# GAP FROM=%lu TO=%lu REASON=dropped\n", (unsigned long)ch.cursor, (unsigned long)ch.cursor);
    } else if (!sendRecord(ch, r)) {
      return sent;  // not sent, so keep the cursor here
    }
    ch.cursor++;
    sent = true;
  }
  return sent;
}

// ---------------- Commands ----------------
int tokenize(char *s, char *argv[], int max) {
  int n = 0;
  while (*s && n < max) {
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) break;
    if (*s == '"') {
      argv[n++] = ++s;
      while (*s && *s != '"') s++;
    } else {
      argv[n++] = s;
      while (*s && *s != ' ' && *s != '\t') s++;
    }
    if (*s) *s++ = 0;
  }
  return n;
}

void cmdHelp(Channel &ch) {
  sendf(ch,
        "# Commands:\n"
        "#   STATUS\n"
        "#   ZERO                      average %lu s with the device's battery lead OPEN, store offset\n"
        "#   BURST <seconds>           capture raw samples (1-%lu s), then send them\n"
        "#   SINCE <seq>               replay 1 s records from <seq>, then carry on live\n"
        "#   WIFIMODE STA|AP           router or own access point (over TCP add CONFIRM)\n"
        "#   WIFI \"<ssid>\" \"<pass>\"    router credentials (USB only)\n"
        "#   APPASS \"<pass>\"           own-AP password, 8+ chars (USB only)\n",
        (unsigned long)ZERO_SECONDS, (unsigned long)BURST_MAX_SECONDS);
}

void handleLine(Channel &ch, char *line) {
  char *argv[4];
  const int argc = tokenize(line, argv, 4);
  if (!argc) return;
  String cmd(argv[0]);
  cmd.toUpperCase();

  if (cmd == "HELP") {
    cmdHelp(ch);
  } else if (cmd == "STATUS") {
    sendStatus(ch);
  } else if (cmd == "ZERO") {
    if (!Sampler::inaOk()) return sendf(ch, "ERR ZERO INA219 not responding\n");
    if (Sampler::zeroState().load() != Sampler::IDLE) return sendf(ch, "ERR ZERO already running\n");
    Sampler::zeroRequest();
    sendf(ch, "OK ZERO SECONDS=%lu (device battery lead must be open)\n", (unsigned long)ZERO_SECONDS);
  } else if (cmd == "BURST") {
    const long secs = argc > 1 ? atol(argv[1]) : 0;
    if (secs < 1 || secs > long(BURST_MAX_SECONDS))
      return sendf(ch, "ERR BURST seconds must be 1-%lu\n", (unsigned long)BURST_MAX_SECONDS);
    if (burstBuf || Sampler::burstState().load() != Sampler::IDLE) return sendf(ch, "ERR BURST busy\n");
    const uint32_t cap = secs * BURST_MAX_RATE_HZ + 16;
    burstBuf = static_cast<Sampler::BurstSample *>(ps_malloc(cap * sizeof(Sampler::BurstSample)));
    if (!burstBuf) return sendf(ch, "ERR BURST no memory\n");
    burstOwner = &ch;
    Sampler::burstArm(burstBuf, cap, secs * 1000000UL);
    sendf(ch, "OK BURST SECONDS=%ld\n", secs);
  } else if (cmd == "SINCE") {
    if (argc < 2) return sendf(ch, "ERR SINCE needs a seq\n");
    uint32_t from = strtoul(argv[1], nullptr, 10);
    if (from > ringNext) from = ringNext;
    ch.cursor = from;
    sendf(ch, "OK SINCE FROM=%lu OLDEST=%lu NEXT=%lu\n", (unsigned long)from, (unsigned long)ringOldest(),
          (unsigned long)ringNext);
  } else if (cmd == "WIFIMODE") {
    if (argc < 2) return sendf(ch, "ERR WIFIMODE needs STA or AP\n");
    String m(argv[1]);
    m.toUpperCase();
    if (m != "STA" && m != "AP") return sendf(ch, "ERR WIFIMODE needs STA or AP\n");
    if (ch.isTcp) {
      String c(argc > 2 ? argv[2] : "");
      c.toUpperCase();
      if (c != "CONFIRM")
        return sendf(ch, "ERR WIFIMODE drops this connection; send WIFIMODE %s CONFIRM\n", m.c_str());
    }
    Settings::setWifiMode(m == "STA" ? WifiMode::STA : WifiMode::AP);
    sendf(ch, "OK WIFIMODE %s\n", m.c_str());
    delay(200);
    wifiStart();
  } else if (cmd == "WIFI") {
    if (ch.isTcp) return sendf(ch, "ERR WIFI is USB only\n");
    if (argc < 3) return sendf(ch, "ERR usage: WIFI \"<ssid>\" \"<password>\"\n");
    Settings::setSta(argv[1], argv[2]);
    sendf(ch, "OK WIFI SSID=%s stored\n", argv[1]);
    if (Settings::wifiMode() == WifiMode::STA)
      wifiStart();
    else
      sendf(ch, "# In AP mode; send WIFIMODE STA to join the router\n");
  } else if (cmd == "APPASS") {
    if (ch.isTcp) return sendf(ch, "ERR APPASS is USB only\n");
    if (argc < 2 || strlen(argv[1]) < 8 || strlen(argv[1]) > 63)
      return sendf(ch, "ERR APPASS must be 8-63 characters\n");
    Settings::setApPass(argv[1]);
    sendf(ch, "OK APPASS stored\n");
    if (activeMode == WifiMode::AP) wifiStart();
  } else {
    sendf(ch, "ERR unknown command %s (try HELP)\n", argv[0]);
  }
}

void readInput(Channel &ch) {
  if (!active(ch)) return;
  Stream &s = ch.isTcp ? static_cast<Stream &>(ch.client) : static_cast<Stream &>(Serial);
  while (s.available()) {
    const int c = s.read();
    if (c < 0) break;
    if (c == '\r' || c == '\n') {
      if (ch.inLen) {
        ch.in[ch.inLen] = 0;
        ch.inLen = 0;
        handleLine(ch, ch.in);
        if (!active(ch)) return;
      }
    } else if (ch.inLen < sizeof ch.in - 1) {
      ch.in[ch.inLen++] = char(c);
    }
  }
}

// ---------------- LEDs ----------------
uint32_t greenOffAt = 0;

void ledsService(bool newRecord) {
  const bool client = tcpClients() > 0;
  digitalWrite(LED_BLUE, client ? LED_LEVEL_ON : !LED_LEVEL_ON);
  if (newRecord && !client) {
    digitalWrite(LED_GREEN, LED_LEVEL_ON);
    greenOffAt = millis() + 40;
  }
  if (greenOffAt && int32_t(millis() - greenOffAt) >= 0) {
    digitalWrite(LED_GREEN, !LED_LEVEL_ON);
    greenOffAt = 0;
  }
}

// ---------------- Main loop ----------------
void task(void *) {
  // Started here, not in setup(): the USB driver's interrupt must run on the same
  // core as the task that writes, or the two collide and bytes go missing.
  Serial.setTxBufferSize(4096);
  Serial.begin(115200);
  if (ringCap < RING_MIN_RECORDS)
    Serial.printf("# WARNING ring buffer holds only %lu s (spec wants %lu)\n", (unsigned long)ringCap,
                  (unsigned long)RING_MIN_RECORDS);
  wifiStart();
  bootId = esp_random();  // RF is on now, so this is truly random
  for (;;) {
    // New records from the sampler
    bool newRecord = false;
    Record r;
    while (xQueueReceive(Sampler::queue(), &r, 0) == pdTRUE) {
      const time_t now = time(nullptr);
      r.utc = now > 1700000000 ? uint32_t(now) : 0;
      r.rssi = (activeMode == WifiMode::STA && WiFi.status() == WL_CONNECTED) ? int8_t(WiFi.RSSI()) : 0;
      ringPush(r);
      newRecord = true;
    }

    // Zero finished?
    if (Sampler::zeroState().load() == Sampler::DONE) {
      Settings::setOffsetRaw(Sampler::zeroResultRaw());
      BROADCAST("ZERO OFFSET_MA=%.4f OFFSET_RAW=%.3f SAMPLES=%lu\n", Sampler::zeroResultRaw() * Sampler::lsbMa(),
                Sampler::zeroResultRaw(), (unsigned long)Sampler::zeroSamples());
      Sampler::zeroAck();
    }

    wifiService();

    // TCP: drop dead sockets, then give a new client a free slot (or refuse it)
    for (auto &t : tcp) {
      if (t.client && !t.client.connected()) {
        t.client.stop();
        dropBurstOwner(t);
      }
    }
    if (server.hasClient()) {
      WiFiClient nc = server.accept();
      Channel *slot = nullptr;
      for (auto &t : tcp)
        if (!active(t)) {
          slot = &t;
          break;
        }
      if (slot) {
        dropBurstOwner(*slot);
        slot->client = nc;
        slot->client.setNoDelay(true);
        slot->wasActive = false;
      } else {
        const char *msg = "ERR BUSY all TCP slots in use; try again later\n";
        nc.write(reinterpret_cast<const uint8_t *>(msg), strlen(msg));
        nc.stop();
      }
    }

    connCheck(usb);
    for (auto &t : tcp) connCheck(t);
    readInput(usb);
    for (auto &t : tcp) readInput(t);
    burstService();
    pump(usb);
    for (auto &t : tcp) pump(t);
    ledsService(newRecord);

    vTaskDelay(1);  // let core 0's idle task run (task watchdog)
  }
}

}  // namespace

void begin() {
  pinMode(LED_GREEN, OUTPUT);
  pinMode(LED_BLUE, OUTPUT);
  digitalWrite(LED_GREEN, !LED_LEVEL_ON);
  digitalWrite(LED_BLUE, !LED_LEVEL_ON);

  const size_t freePs = ESP.getFreePsram();
  uint32_t cap = freePs ? uint32_t(freePs * 6 / 10 / sizeof(Record)) : 0;
  if (cap > RING_TARGET_RECORDS) cap = RING_TARGET_RECORDS;
  if (cap) ring = static_cast<Record *>(ps_malloc(cap * sizeof(Record)));
  if (!ring) {
    cap = 600;  // no PSRAM: 10 minutes in internal RAM
    ring = static_cast<Record *>(malloc(cap * sizeof(Record)));
  }
  ringCap = cap;
  for (uint32_t i = 0; i < ringCap; i++) ring[i].seq = UINT32_MAX;

  xTaskCreatePinnedToCore(task, "net", 8192, nullptr, 2, nullptr, 0);
}

}  // namespace Net
