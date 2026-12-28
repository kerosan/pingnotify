#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <lwip/icmp.h>
#include <lwip/inet_chksum.h>
#include <lwip/ip4.h>
#include <lwip/sockets.h>
#include <errno.h>
#include "secrets.h"
#include "web_ui.h"

namespace {

// Hardware
constexpr uint8_t LED_PIN = 8;  // ESP32-C3 SuperMini onboard blue LED (active LOW)

// Monitoring settings
constexpr uint32_t CPU_FREQ_MHZ = 80;       // Lowest CPU clock supported with Wi-Fi (reduces heat)
constexpr uint32_t PING_INTERVAL_MS = 10000;
constexpr uint32_t PING_TIMEOUT_MS = 2500;
constexpr uint32_t GATEWAY_TIMEOUT_MS = 1500;
constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 20000;
constexpr uint32_t WIFI_RETRY_INTERVAL_MS = 15000;
constexpr uint32_t TG_HTTP_TIMEOUT_MS = 8000;

// Anti-spam settings
constexpr int FAIL_THRESHOLD = 3;                      // Consecutive failed pings before DOWN (~30+ s)
constexpr int RECOVER_THRESHOLD = 2;                   // Consecutive OK pings before UP (~20 s)
constexpr uint32_t ALERT_COOLDOWN_MS = 60000;          // Min delay between repeated DOWN alerts per phase
constexpr uint32_t TG_RETRY_INTERVAL_MS = 10000;       // Min delay between Telegram retries
constexpr uint32_t WIFI_NOTIFY_MIN_OUTAGE_MS = 30000;  // Ignore brief Wi-Fi drops (<30 s)

// Web UI settings
constexpr uint16_t WEB_SERVER_PORT = 80;
constexpr uint32_t TG_TEST_COOLDOWN_MS = 10000;
constexpr size_t EVENT_LOG_SIZE = 15;

// Fixed ICMP echo settings
constexpr uint16_t ICMP_ECHO_ID = 0x504E;  // "PN"
constexpr size_t ICMP_DATA_LEN = 32;

struct EventEntry {
  uint32_t uptimeMs = 0;
  char msg[96] = {};
};

struct Phase {
  const char* name;
  const char* ip;
  bool known = false;
  bool down = false;
  bool reportedDown = false;
  bool alertSuppressed = false;
  bool hasAlertSent = false;
  int failCount = 0;
  int okCount = 0;
  uint32_t downSinceMs = 0;
  uint32_t lastAlertSentMs = 0;
  uint32_t lastSendAttemptMs = 0;
  uint32_t lastRttMs = 0;
  uint32_t downEventsTotal = 0;
  bool notifyPending = false;
  bool pendingIsAlert = false;
  bool hasSendAttempt = false;
  char pendingMsg[380] = {};
};

Phase gPhases[] = {
    {"Phase 1", "192.168.0.181"},
    {"Phase 2", "192.168.0.182"},
    {"Phase 3", "192.168.0.183"},
};

int gIcmpSock = -1;
uint16_t gIcmpSeq = 0;

bool gStartupReported = false;
bool gWifiWasDown = false;
uint32_t gWifiDownSinceMs = 0;
uint32_t gLastCycleMs = 0;
uint32_t gLastWifiRetryMs = 0;
bool gLedState = false;

// Diagnostic counters for Telegram telemetry, Serial logs, and Web UI
uint32_t gWifiDisconnectCount = 0;
uint32_t gGwSkipCount = 0;
uint32_t gTgFailCount = 0;
uint32_t gLastTgOkMs = 0;
bool gHasTgOk = false;
uint32_t gLastTgTestMs = 0;
bool gHasTgTest = false;
uint32_t gLastGwRttMs = 0;
int8_t gRssiMin = 0;
int8_t gRssiMax = -127;
bool gHasRssiSample = false;
uint8_t gRecordedDisconnectReason = 0;
bool gHasRecordedDisconnect = false;

EventEntry gEvents[EVENT_LOG_SIZE];
size_t gEventHead = 0;
size_t gEventCount = 0;

WebServer gWebServer(WEB_SERVER_PORT);
bool gWebStarted = false;
bool gRebootRequested = false;
uint32_t gRebootAtMs = 0;

volatile bool gHasDisconnectReason = false;
volatile uint8_t gLastDisconnectReason = 0;
volatile uint32_t gDisconnectEventCounter = 0;
bool gWifiEventRegistered = false;

void setLed(bool on) {
  gLedState = on;
  digitalWrite(LED_PIN, on ? LOW : HIGH);  // Active LOW
}

bool isConfigured(const char* value, const char* placeholder) {
  return value != nullptr && value[0] != '\0' && strcmp(value, placeholder) != 0;
}

void logEvent(const char* fmt, ...) {
  EventEntry& e = gEvents[gEventHead];
  e.uptimeMs = millis();
  va_list args;
  va_start(args, fmt);
  vsnprintf(e.msg, sizeof(e.msg), fmt, args);
  va_end(args);
  gEventHead = (gEventHead + 1) % EVENT_LOG_SIZE;
  if (gEventCount < EVENT_LOG_SIZE) {
    gEventCount++;
  }
}

void formatDuration(uint32_t ms, char* buf, size_t bufSize) {
  uint32_t totalSec = ms / 1000;
  uint32_t hours = totalSec / 3600;
  uint32_t mins = (totalSec % 3600) / 60;
  uint32_t secs = totalSec % 60;
  if (hours > 0) {
    snprintf(buf, bufSize, "%lu:%02lu:%02lu",
             static_cast<unsigned long>(hours),
             static_cast<unsigned long>(mins),
             static_cast<unsigned long>(secs));
  } else {
    snprintf(buf, bufSize, "%lu:%02lu",
             static_cast<unsigned long>(mins),
             static_cast<unsigned long>(secs));
  }
}

const char* resetReasonToString(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_POWERON:   return "PowerOn";
    case ESP_RST_EXT:       return "External";
    case ESP_RST_SW:        return "Software";
    case ESP_RST_PANIC:     return "Panic";
    case ESP_RST_INT_WDT:   return "IntWDT";
    case ESP_RST_TASK_WDT:  return "TaskWDT";
    case ESP_RST_WDT:       return "WDT";
    case ESP_RST_DEEPSLEEP: return "DeepSleep";
    case ESP_RST_BROWNOUT:  return "Brownout";
    case ESP_RST_SDIO:      return "SDIO";
    case ESP_RST_USB:       return "USB";
    default:                return "Unknown";
  }
}

const char* wifiPsModeToString() {
  wifi_ps_type_t mode = WIFI_PS_NONE;
  if (esp_wifi_get_ps(&mode) != ESP_OK) {
    return "ERR";
  }
  switch (mode) {
    case WIFI_PS_NONE:      return "OFF";
    case WIFI_PS_MIN_MODEM: return "MIN";
    case WIFI_PS_MAX_MODEM: return "MAX";
    default:                return "?";
  }
}

const char* wifiReasonToString(uint8_t reason) {
  switch (reason) {
    case 2:   return "AUTH_EXPIRE";
    case 3:   return "AUTH_LEAVE";
    case 4:   return "ASSOC_EXPIRE";
    case 8:   return "ASSOC_LEAVE";
    case 15:  return "4WAY_TIMEOUT";
    case 200: return "BEACON_TIMEOUT";
    case 201: return "NO_AP_FOUND";
    case 202: return "AUTH_FAIL";
    case 203: return "ASSOC_FAIL";
    case 204: return "HANDSHAKE_TO";
    case 205: return "CONN_FAIL";
    default:  return "OTHER";
  }
}

void sampleRssi() {
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }
  int8_t rssi = static_cast<int8_t>(WiFi.RSSI());
  if (!gHasRssiSample) {
    gRssiMin = rssi;
    gRssiMax = rssi;
    gHasRssiSample = true;
  } else {
    if (rssi < gRssiMin) gRssiMin = rssi;
    if (rssi > gRssiMax) gRssiMax = rssi;
  }
}

float getTxPowerDbm() {
  int8_t pwr = 0;
  if (esp_wifi_get_max_tx_power(&pwr) == ESP_OK) {
    return pwr * 0.25f;
  }
  return -1.0f;
}

void buildChipTelemetryShort(char* buf, size_t bufSize) {
  sampleRssi();
  char up[24];
  formatDuration(millis(), up, sizeof(up));
  char discBuf[48];
  if (gHasRecordedDisconnect) {
    snprintf(discBuf, sizeof(discBuf), "disc:%lu(%u)",
             static_cast<unsigned long>(gWifiDisconnectCount),
             static_cast<unsigned>(gRecordedDisconnectReason));
  } else {
    snprintf(discBuf, sizeof(discBuf), "disc:0");
  }
  snprintf(buf, bufSize,
           "\n[%.1f °C | %d dBm (min %d/max %d) | AP %s | gw %lu ms | skip %lu | %s | Heap %lu KB | up %s]",
           static_cast<double>(temperatureRead()),
           WiFi.RSSI(),
           static_cast<int>(gRssiMin),
           static_cast<int>(gRssiMax),
           WiFi.BSSIDstr().c_str(),
           static_cast<unsigned long>(gLastGwRttMs),
           static_cast<unsigned long>(gGwSkipCount),
           discBuf,
           static_cast<unsigned long>(ESP.getFreeHeap() / 1024),
           up);
}

void buildChipTelemetryFull(char* buf, size_t bufSize) {
  sampleRssi();
  char up[24];
  formatDuration(millis(), up, sizeof(up));
  char discBuf[64];
  if (gHasRecordedDisconnect) {
    snprintf(discBuf, sizeof(discBuf), "%lu (last %u %s)",
             static_cast<unsigned long>(gWifiDisconnectCount),
             static_cast<unsigned>(gRecordedDisconnectReason),
             wifiReasonToString(gRecordedDisconnectReason));
  } else {
    snprintf(discBuf, sizeof(discBuf), "0");
  }
  snprintf(buf, bufSize,
           "\n📊 Chip & Network:\n"
           "• Temp: %.1f °C\n"
           "• Model: %s rev%d (%lu MHz)\n"
           "• Flash: %lu MB | Heap: %lu KB (min %lu, max blk %lu)\n"
           "• Wi-Fi: %d dBm (min %d / max %d), ch %d, TX %.1f dBm, sleep=%s\n"
           "• AP (BSSID): %s\n"
           "• Gateway: %s (%lu ms, skipped %lu)\n"
           "• Wi-Fi disconnects: %s | TG errors: %lu\n"
           "• Reset: %s | Uptime: %s",
           static_cast<double>(temperatureRead()),
           ESP.getChipModel(),
           static_cast<int>(ESP.getChipRevision()),
           static_cast<unsigned long>(ESP.getCpuFreqMHz()),
           static_cast<unsigned long>(ESP.getFlashChipSize() / (1024 * 1024)),
           static_cast<unsigned long>(ESP.getFreeHeap() / 1024),
           static_cast<unsigned long>(ESP.getMinFreeHeap() / 1024),
           static_cast<unsigned long>(ESP.getMaxAllocHeap() / 1024),
           WiFi.RSSI(),
           static_cast<int>(gRssiMin),
           static_cast<int>(gRssiMax),
           static_cast<int>(WiFi.channel()),
           static_cast<double>(getTxPowerDbm()),
           wifiPsModeToString(),
           WiFi.BSSIDstr().c_str(),
           WiFi.gatewayIP().toString().c_str(),
           static_cast<unsigned long>(gLastGwRttMs),
           static_cast<unsigned long>(gGwSkipCount),
           discBuf,
           static_cast<unsigned long>(gTgFailCount),
           resetReasonToString(esp_reset_reason()),
           up);
}

String jsonEscape(const char* input) {
  String out;
  size_t len = strlen(input);
  out.reserve(len + 16);
  for (size_t i = 0; i < len; ++i) {
    char c = input[i];
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '"':  out += "\\\""; break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:   out += c;      break;
    }
  }
  return out;
}

bool sendTelegramMessage(const char* text) {
  if (!isConfigured(TG_BOT_TOKEN, "YOUR_BOT_TOKEN") ||
      !isConfigured(TG_CHAT_ID, "YOUR_CHAT_ID")) {
    Serial.println("[TG] Bot token or chat ID not configured");
    return false;
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[TG] Wi-Fi not connected");
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(TG_HTTP_TIMEOUT_MS / 1000);

  HTTPClient http;
  String url = String("https://api.telegram.org/bot") + TG_BOT_TOKEN + "/sendMessage";
  http.setTimeout(TG_HTTP_TIMEOUT_MS);

  if (!http.begin(client, url)) {
    Serial.println("[TG] http.begin() failed");
    return false;
  }

  http.addHeader("Content-Type", "application/json");
  String payload = "{\"chat_id\":\"" + jsonEscape(TG_CHAT_ID) +
                   "\",\"text\":\"" + jsonEscape(text) + "\"}";

  int code = http.POST(payload);
  bool ok = (code == HTTP_CODE_OK);
  if (ok) {
    gHasTgOk = true;
    gLastTgOkMs = millis();
    Serial.println("[TG] Sent OK");
  } else {
    gTgFailCount++;
    logEvent("Telegram send failed (HTTP %d)", code);
    Serial.printf("[TG] Send failed, HTTP %d\n", code);
  }

  http.end();
  return ok;
}

// Single persistent raw ICMP socket: no background tasks, no semaphores, no dangling callbacks.
void closeIcmpSocket() {
  if (gIcmpSock >= 0) {
    closesocket(gIcmpSock);
    gIcmpSock = -1;
  }
}

bool ensureIcmpSocket() {
  if (gIcmpSock >= 0) {
    return true;
  }
  gIcmpSock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
  if (gIcmpSock < 0) {
    Serial.printf("[PING] socket() failed, errno=%d\n", errno);
    return false;
  }
  return true;
}

bool pingIp(IPAddress targetIp, uint32_t timeoutMs, uint32_t& outRttMs) {
  outRttMs = 0;
  if (targetIp == IPAddress(0, 0, 0, 0)) {
    return false;
  }
  if (!ensureIcmpSocket()) {
    return false;
  }

  struct sockaddr_in dest = {};
  dest.sin_family = AF_INET;
  dest.sin_addr.s_addr = static_cast<uint32_t>(targetIp);

  uint8_t sendBuf[sizeof(struct icmp_echo_hdr) + ICMP_DATA_LEN];
  auto* hdr = reinterpret_cast<struct icmp_echo_hdr*>(sendBuf);
  const uint16_t seq = ++gIcmpSeq;

  ICMPH_TYPE_SET(hdr, ICMP_ECHO);
  ICMPH_CODE_SET(hdr, 0);
  hdr->chksum = 0;
  hdr->id = htons(ICMP_ECHO_ID);
  hdr->seqno = htons(seq);
  for (size_t i = 0; i < ICMP_DATA_LEN; ++i) {
    sendBuf[sizeof(struct icmp_echo_hdr) + i] = static_cast<uint8_t>('a' + (i % 26));
  }
  hdr->chksum = inet_chksum(sendBuf, sizeof(sendBuf));

  uint32_t sentMs = millis();
  int sent = sendto(gIcmpSock, sendBuf, sizeof(sendBuf), 0,
                    reinterpret_cast<struct sockaddr*>(&dest), sizeof(dest));
  if (sent < 0) {
    Serial.printf("[PING] sendto(%s) failed, errno=%d\n",
                  targetIp.toString().c_str(), errno);
    closeIcmpSocket();
    return false;
  }

  uint8_t recvBuf[128];
  while (true) {
    uint32_t elapsed = millis() - sentMs;
    if (elapsed >= timeoutMs) {
      return false;
    }
    uint32_t remainMs = timeoutMs - elapsed;
    struct timeval tv = {};
    tv.tv_sec = static_cast<long>(remainMs / 1000);
    tv.tv_usec = static_cast<long>((remainMs % 1000) * 1000);
    setsockopt(gIcmpSock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in from = {};
    socklen_t fromLen = sizeof(from);
    int n = recvfrom(gIcmpSock, recvBuf, sizeof(recvBuf), 0,
                     reinterpret_cast<struct sockaddr*>(&from), &fromLen);
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return false;
      }
      Serial.printf("[PING] recvfrom failed, errno=%d\n", errno);
      closeIcmpSocket();
      return false;
    }

    if (n < static_cast<int>(sizeof(struct ip_hdr))) {
      continue;
    }
    auto* ip = reinterpret_cast<struct ip_hdr*>(recvBuf);
    int ipHdrLen = IPH_HL(ip) * 4;
    if (ipHdrLen < static_cast<int>(sizeof(struct ip_hdr)) ||
        n < ipHdrLen + static_cast<int>(sizeof(struct icmp_echo_hdr))) {
      continue;
    }

    auto* reply = reinterpret_cast<struct icmp_echo_hdr*>(recvBuf + ipHdrLen);
    if (from.sin_addr.s_addr == dest.sin_addr.s_addr &&
        ICMPH_TYPE(reply) == ICMP_ER &&
        reply->id == htons(ICMP_ECHO_ID) &&
        reply->seqno == htons(seq)) {
      outRttMs = millis() - sentMs;
      return true;
    }
  }
}

bool pingHost(const char* ipStr, uint32_t timeoutMs, uint32_t& outRttMs) {
  IPAddress ip;
  if (!ip.fromString(ipStr)) {
    Serial.printf("[PING] Invalid IP: %s\n", ipStr);
    return false;
  }
  return pingIp(ip, timeoutMs, outRttMs);
}

void onWifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    gLastDisconnectReason = info.wifi_sta_disconnected.reason;
    gHasDisconnectReason = true;
    gDisconnectEventCounter = gDisconnectEventCounter + 1;
  }
}

void printWifiDisconnectIfAny() {
  if (!gHasDisconnectReason) {
    return;
  }
  uint8_t reason = gLastDisconnectReason;
  gHasDisconnectReason = false;
  gRecordedDisconnectReason = reason;
  gHasRecordedDisconnect = true;
  gWifiDisconnectCount = gDisconnectEventCounter;
  Serial.printf("[WIFI] Disconnected #%lu, reason=%u (%s)\n",
                static_cast<unsigned long>(gWifiDisconnectCount),
                static_cast<unsigned>(reason),
                wifiReasonToString(reason));
  logEvent("Wi-Fi disconnected #%lu (%u %s)",
           static_cast<unsigned long>(gWifiDisconnectCount),
           static_cast<unsigned>(reason),
           wifiReasonToString(reason));
}

void configureAndStartWifi() {
  if (!gWifiEventRegistered) {
    WiFi.onEvent(onWifiEvent);
    gWifiEventRegistered = true;
  }
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);  // Stability fix for ESP32-C3 SuperMini PCB antenna
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(true);  // WIFI_PS_MIN_MODEM: cool & stable (MAX_MODEM caused jitter/panics)
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

bool connectWifiBlocking() {
  if (!isConfigured(WIFI_SSID, "YOUR_WIFI_SSID")) {
    Serial.println("[WIFI] WIFI_SSID is not configured in include/secrets.h");
    return false;
  }

  Serial.printf("[WIFI] Connecting to %s", WIFI_SSID);
  configureAndStartWifi();

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - start < WIFI_CONNECT_TIMEOUT_MS)) {
    setLed(!gLedState);
    delay(250);
    Serial.print('.');
    if (gHasDisconnectReason) {
      Serial.println();
      printWifiDisconnectIfAny();
    }
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    setLed(false);
    sampleRssi();
    Serial.printf("[WIFI] Connected, IP: %s, GW: %s, RSSI: %d dBm, ps=%s\n",
                  WiFi.localIP().toString().c_str(),
                  WiFi.gatewayIP().toString().c_str(),
                  WiFi.RSSI(),
                  wifiPsModeToString());
    logEvent("Wi-Fi connected: %s (%d dBm)", WiFi.BSSIDstr().c_str(), WiFi.RSSI());
    return true;
  }

  Serial.printf("[WIFI] Connection failed (status=%d)\n", static_cast<int>(WiFi.status()));
  return false;
}

void queueNotification(Phase& phase, const char* msg, bool isAlert) {
  strncpy(phase.pendingMsg, msg, sizeof(phase.pendingMsg) - 1);
  phase.pendingMsg[sizeof(phase.pendingMsg) - 1] = '\0';
  phase.notifyPending = true;
  phase.pendingIsAlert = isAlert;
  phase.hasSendAttempt = false;
}

bool isAlertInCooldown(const Phase& phase, uint32_t now) {
  return phase.hasAlertSent && (now - phase.lastAlertSentMs < ALERT_COOLDOWN_MS);
}

void flushPendingNotifications() {
  uint32_t now = millis();
  for (auto& phase : gPhases) {
    if (!phase.notifyPending) {
      continue;
    }
    if (phase.hasSendAttempt && (now - phase.lastSendAttemptMs < TG_RETRY_INTERVAL_MS)) {
      continue;
    }
    phase.hasSendAttempt = true;
    phase.lastSendAttemptMs = now;

    if (sendTelegramMessage(phase.pendingMsg)) {
      if (phase.pendingIsAlert) {
        phase.hasAlertSent = true;
        phase.lastAlertSentMs = millis();
        phase.reportedDown = true;
        phase.alertSuppressed = false;
      } else {
        phase.reportedDown = false;
        phase.alertSuppressed = false;
      }
      phase.notifyPending = false;
      phase.pendingIsAlert = false;
      phase.pendingMsg[0] = '\0';
    }
  }
}

void runStartupReport() {
  char msg[896];
  uint32_t gwRtt = 0;
  pingIp(WiFi.gatewayIP(), GATEWAY_TIMEOUT_MS, gwRtt);
  gLastGwRttMs = gwRtt;
  int pos = snprintf(msg, sizeof(msg),
                     "🟢 PingNotify started\nESP32 IP: %s\n",
                     WiFi.localIP().toString().c_str());

  for (auto& phase : gPhases) {
    uint32_t rtt = 0;
    bool ok = false;
    // Allow 2 attempts on startup so initial ARP resolution doesn't cause false DOWN
    for (int attempt = 0; attempt < 2 && !ok; ++attempt) {
      ok = pingHost(phase.ip, PING_TIMEOUT_MS, rtt);
      if (!ok && attempt == 0) {
        delay(150);
      }
    }

    phase.known = true;
    if (ok) {
      phase.down = false;
      phase.failCount = 0;
      phase.okCount = RECOVER_THRESHOLD;
      pos += snprintf(msg + pos, sizeof(msg) - pos,
                      "%s (%s): ✅ OK (%lu ms)\n",
                      phase.name, phase.ip, static_cast<unsigned long>(rtt));
      Serial.printf("[CHECK] %s (%s): OK (%lu ms)\n",
                    phase.name, phase.ip, static_cast<unsigned long>(rtt));
    } else {
      phase.down = true;
      phase.failCount = FAIL_THRESHOLD;
      phase.okCount = 0;
      phase.downSinceMs = millis();
      pos += snprintf(msg + pos, sizeof(msg) - pos,
                      "%s (%s): ❌ NO RESPONSE\n",
                      phase.name, phase.ip);
      Serial.printf("[CHECK] %s (%s): FAIL\n", phase.name, phase.ip);
    }
  }

  buildChipTelemetryFull(msg + pos, sizeof(msg) - pos);
  Serial.println(msg);

  if (sendTelegramMessage(msg)) {
    uint32_t now = millis();
    for (auto& phase : gPhases) {
      if (phase.down) {
        phase.reportedDown = true;
        phase.hasAlertSent = true;
        phase.lastAlertSentMs = now;
      }
    }
    gStartupReported = true;
  } else if (!isConfigured(TG_BOT_TOKEN, "YOUR_BOT_TOKEN") ||
             !isConfigured(TG_CHAT_ID, "YOUR_CHAT_ID")) {
    gStartupReported = true;
  }
}

void runPingCycle() {
  sampleRssi();
  uint32_t gwRtt = 0;
  IPAddress gw = WiFi.gatewayIP();
  if (!pingIp(gw, GATEWAY_TIMEOUT_MS, gwRtt)) {
    gGwSkipCount++;
    Serial.printf("[WIFI] Gateway %s unreachable (skip #%lu), RSSI=%d dBm, BSSID=%s\n",
                  gw.toString().c_str(),
                  static_cast<unsigned long>(gGwSkipCount),
                  WiFi.RSSI(),
                  WiFi.BSSIDstr().c_str());
    logEvent("Gateway unreachable (skip #%lu)", static_cast<unsigned long>(gGwSkipCount));
    return;
  }
  gLastGwRttMs = gwRtt;
  Serial.printf("[CYCLE] GW=%lu ms | RSSI=%d dBm | BSSID=%s | Temp=%.1f C\n",
                static_cast<unsigned long>(gwRtt),
                WiFi.RSSI(),
                WiFi.BSSIDstr().c_str(),
                static_cast<double>(temperatureRead()));

  uint32_t now = millis();
  char tel[220];
  char dur[24];
  char msg[380];

  for (auto& phase : gPhases) {
    if (gWebStarted) {
      gWebServer.handleClient();
    }
    uint32_t rtt = 0;
    bool ok = pingHost(phase.ip, PING_TIMEOUT_MS, rtt);
    phase.lastRttMs = rtt;

    if (ok) {
      phase.failCount = 0;
      phase.okCount++;
      Serial.printf("[PING] %s (%s): OK (%lu ms)\n",
                    phase.name, phase.ip, static_cast<unsigned long>(rtt));

      if (phase.down && phase.okCount >= RECOVER_THRESHOLD) {
        formatDuration(now - phase.downSinceMs, dur, sizeof(dur));
        buildChipTelemetryShort(tel, sizeof(tel));
        logEvent("%s recovered (down %s)", phase.name, dur);
        if (phase.notifyPending && phase.pendingIsAlert) {
          snprintf(msg, sizeof(msg),
                   "⚠️→✅ %s (%s) briefly dropped and recovered (%s)%s",
                   phase.name, phase.ip, dur, tel);
          queueNotification(phase, msg, false);
        } else if (phase.reportedDown) {
          snprintf(msg, sizeof(msg),
                   "✅ %s (%s) recovered (down for %s)%s",
                   phase.name, phase.ip, dur, tel);
          queueNotification(phase, msg, false);
        } else if (phase.alertSuppressed) {
          Serial.printf("[ANTI-SPAM] %s recovered during cooldown\n", phase.name);
        }
        phase.down = false;
        phase.alertSuppressed = false;
      }
      phase.known = true;
    } else {
      phase.okCount = 0;
      phase.failCount++;
      Serial.printf("[PING] %s (%s): TIMEOUT (%d/%d)\n",
                    phase.name, phase.ip, phase.failCount, FAIL_THRESHOLD);

      if (phase.failCount >= FAIL_THRESHOLD && !phase.down) {
        phase.down = true;
        phase.known = true;
        phase.downSinceMs = now;
        phase.downEventsTotal++;
        if (isAlertInCooldown(phase, now)) {
          phase.alertSuppressed = true;
          uint32_t remainSec = (ALERT_COOLDOWN_MS - (now - phase.lastAlertSentMs)) / 1000;
          Serial.printf("[ANTI-SPAM] %s alert suppressed (%lu s left)\n",
                        phase.name, static_cast<unsigned long>(remainSec));
          logEvent("%s DOWN (suppressed, %lus left)",
                   phase.name, static_cast<unsigned long>(remainSec));
        } else {
          logEvent("%s DOWN", phase.name);
          buildChipTelemetryShort(tel, sizeof(tel));
          snprintf(msg, sizeof(msg),
                   "⚠️ %s (%s) NOT RESPONDING!%s",
                   phase.name, phase.ip, tel);
          queueNotification(phase, msg, true);
        }
      } else if (phase.down && phase.alertSuppressed &&
                 !phase.notifyPending && !isAlertInCooldown(phase, now)) {
        formatDuration(now - phase.downSinceMs, dur, sizeof(dur));
        buildChipTelemetryShort(tel, sizeof(tel));
        logEvent("%s still DOWN (%s), sending deferred alert", phase.name, dur);
        snprintf(msg, sizeof(msg),
                 "⚠️ %s (%s) NOT RESPONDING (down for %s, repeated drop)!%s",
                 phase.name, phase.ip, dur, tel);
        queueNotification(phase, msg, true);
      }
    }
  }

  flushPendingNotifications();
}

void handleWebRoot() {
  gWebServer.send_P(200, "text/html; charset=utf-8", WEB_UI_HTML);
}

void handleWebStatus() {
  sampleRssi();
  uint32_t now = millis();
  char up[24];
  formatDuration(now, up, sizeof(up));

  String json;
  json.reserve(2048);
  json += "{\"phases\":[";
  for (size_t i = 0; i < sizeof(gPhases) / sizeof(gPhases[0]); ++i) {
    const Phase& p = gPhases[i];
    if (i > 0) json += ",";
    const char* st = !p.known ? "UNKNOWN" : (p.down ? "DOWN" : "UP");
    uint32_t downSec = p.down ? ((now - p.downSinceMs) / 1000) : 0;
    json += "{\"name\":\""; json += jsonEscape(p.name);
    json += "\",\"ip\":\""; json += jsonEscape(p.ip);
    json += "\",\"state\":\""; json += st;
    json += "\",\"rttMs\":"; json += p.lastRttMs;
    json += ",\"failCount\":"; json += p.failCount;
    json += ",\"okCount\":"; json += p.okCount;
    json += ",\"downSinceSec\":"; json += downSec;
    json += ",\"downEventsTotal\":"; json += p.downEventsTotal;
    json += ",\"alertSuppressed\":"; json += (p.alertSuppressed ? "true" : "false");
    json += ",\"notifyPending\":"; json += (p.notifyPending ? "true" : "false");
    json += "}";
  }

  json += "],\"gateway\":{\"ip\":\"";
  json += jsonEscape(WiFi.gatewayIP().toString().c_str());
  json += "\",\"rttMs\":"; json += gLastGwRttMs;
  json += ",\"skipCount\":"; json += gGwSkipCount;

  json += "},\"wifi\":{\"connected\":";
  json += (WiFi.status() == WL_CONNECTED ? "true" : "false");
  json += ",\"ssid\":\""; json += jsonEscape(WiFi.SSID().c_str());
  json += "\",\"ip\":\""; json += jsonEscape(WiFi.localIP().toString().c_str());
  json += "\",\"bssid\":\""; json += jsonEscape(WiFi.BSSIDstr().c_str());
  json += "\",\"rssi\":"; json += WiFi.RSSI();
  json += ",\"hasRssiSample\":"; json += (gHasRssiSample ? "true" : "false");
  json += ",\"rssiMin\":"; json += static_cast<int>(gRssiMin);
  json += ",\"rssiMax\":"; json += static_cast<int>(gRssiMax);
  json += ",\"channel\":"; json += WiFi.channel();
  json += ",\"txPowerDbm\":"; json += String(getTxPowerDbm(), 1);
  json += ",\"sleepMode\":\""; json += wifiPsModeToString();
  json += "\",\"disconnectCount\":"; json += gWifiDisconnectCount;
  json += ",\"hasDisconnect\":"; json += (gHasRecordedDisconnect ? "true" : "false");
  json += ",\"lastDisconnectReason\":"; json += static_cast<unsigned>(gRecordedDisconnectReason);
  json += ",\"lastDisconnectLabel\":\""; json += wifiReasonToString(gRecordedDisconnectReason);

  json += "\"},\"chip\":{\"model\":\""; json += jsonEscape(ESP.getChipModel());
  json += "\",\"revision\":"; json += static_cast<int>(ESP.getChipRevision());
  json += ",\"cpuMhz\":"; json += ESP.getCpuFreqMHz();
  json += ",\"tempC\":"; json += String(temperatureRead(), 1);
  json += ",\"flashMb\":"; json += (ESP.getFlashChipSize() / (1024 * 1024));
  json += ",\"freeHeapKb\":"; json += (ESP.getFreeHeap() / 1024);
  json += ",\"minFreeHeapKb\":"; json += (ESP.getMinFreeHeap() / 1024);
  json += ",\"maxAllocHeapKb\":"; json += (ESP.getMaxAllocHeap() / 1024);
  json += ",\"resetReason\":\""; json += resetReasonToString(esp_reset_reason());
  json += "\",\"uptimeSec\":"; json += (now / 1000);
  json += ",\"uptime\":\""; json += up;

  json += "\"},\"telegram\":{\"errors\":"; json += gTgFailCount;
  json += ",\"hasLastOk\":"; json += (gHasTgOk ? "true" : "false");
  json += ",\"lastOkAgoSec\":"; json += (gHasTgOk ? ((now - gLastTgOkMs) / 1000) : 0);

  json += "},\"config\":{\"pingIntervalMs\":"; json += PING_INTERVAL_MS;
  json += ",\"pingTimeoutMs\":"; json += PING_TIMEOUT_MS;
  json += ",\"failThreshold\":"; json += FAIL_THRESHOLD;
  json += ",\"recoverThreshold\":"; json += RECOVER_THRESHOLD;
  json += ",\"alertCooldownMs\":"; json += ALERT_COOLDOWN_MS;

  json += "},\"events\":[";
  for (size_t i = 0; i < gEventCount; ++i) {
    if (i > 0) json += ",";
    // Newest first
    size_t idx = (gEventHead + EVENT_LOG_SIZE - 1 - i) % EVENT_LOG_SIZE;
    char tbuf[24];
    formatDuration(gEvents[idx].uptimeMs, tbuf, sizeof(tbuf));
    json += "{\"time\":\""; json += tbuf;
    json += "\",\"msg\":\""; json += jsonEscape(gEvents[idx].msg);
    json += "\"}";
  }
  json += "]}";

  gWebServer.sendHeader("Cache-Control", "no-store");
  gWebServer.send(200, "application/json", json);
}

void handleWebTestTelegram() {
  uint32_t now = millis();
  if (gHasTgTest && (now - gLastTgTestMs < TG_TEST_COOLDOWN_MS)) {
    uint32_t waitSec = (TG_TEST_COOLDOWN_MS - (now - gLastTgTestMs) + 999) / 1000;
    String body = String("{\"ok\":false,\"message\":\"Wait ") + waitSec + " s before next test\"}";
    gWebServer.send(429, "application/json", body);
    return;
  }
  gHasTgTest = true;
  gLastTgTestMs = now;

  char tel[220];
  char msg[300];
  buildChipTelemetryShort(tel, sizeof(tel));
  snprintf(msg, sizeof(msg), "🧪 PingNotify test from Web UI%s", tel);
  bool ok = sendTelegramMessage(msg);
  logEvent(ok ? "Web UI test Telegram sent" : "Web UI test Telegram failed");
  gWebServer.send(ok ? 200 : 500, "application/json",
                  ok ? "{\"ok\":true,\"message\":\"Test message sent to Telegram\"}"
                     : "{\"ok\":false,\"message\":\"Failed to send Telegram message\"}");
}

void handleWebReboot() {
  logEvent("Reboot requested from Web UI");
  gWebServer.send(200, "application/json", "{\"ok\":true}");
  gRebootRequested = true;
  gRebootAtMs = millis() + 300;
}

void startWebServer() {
  if (gWebStarted) {
    return;
  }
  gWebServer.on("/favicon.ico", HTTP_GET, []() { gWebServer.send(204); });
  gWebServer.on("/", HTTP_GET, handleWebRoot);
  gWebServer.on("/api/status", HTTP_GET, handleWebStatus);
  gWebServer.on("/api/test-telegram", HTTP_POST, handleWebTestTelegram);
  gWebServer.on("/api/reboot", HTTP_POST, handleWebReboot);
  gWebServer.onNotFound([]() { gWebServer.send(404, "text/plain", "Not Found"); });
  gWebServer.begin();
  gWebStarted = true;
  Serial.printf("[WEB] Server started: http://%s/\n", WiFi.localIP().toString().c_str());
  logEvent("Web UI ready at http://%s/", WiFi.localIP().toString().c_str());
}

void updateStatusLed() {
  uint32_t now = millis();
  if (WiFi.status() != WL_CONNECTED) {
    setLed((now % 500) < 50);
    return;
  }

  bool anyDown = false;
  for (const auto& phase : gPhases) {
    if (phase.down) {
      anyDown = true;
      break;
    }
  }

  if (anyDown) {
    uint32_t phaseMs = now % 2000;
    setLed((phaseMs < 80) || (phaseMs >= 220 && phaseMs < 300));
  } else {
    setLed((now % 3000) < 30);
  }
}

}  // namespace

void setup() {
  setCpuFrequencyMhz(CPU_FREQ_MHZ);
  pinMode(LED_PIN, OUTPUT);
  setLed(false);

  Serial.begin(115200);
  const uint32_t start = millis();
  while (!Serial && (millis() - start < 3000)) {
    delay(10);
  }

  Serial.println();
  Serial.printf("=== PingNotify (raw ICMP, gw-check) ===\n");
  Serial.printf("Targets: %s, %s, %s | interval: %lu ms | timeout: %lu ms\n",
                gPhases[0].ip, gPhases[1].ip, gPhases[2].ip,
                static_cast<unsigned long>(PING_INTERVAL_MS),
                static_cast<unsigned long>(PING_TIMEOUT_MS));

  logEvent("PingNotify booting (reset=%s)", resetReasonToString(esp_reset_reason()));

  if (connectWifiBlocking()) {
    startWebServer();
    runStartupReport();
    gLastCycleMs = millis();
  } else {
    gWifiWasDown = true;
    gWifiDownSinceMs = millis();
    gLastWifiRetryMs = millis();
  }
}

void loop() {
  updateStatusLed();

  if (gRebootRequested && static_cast<int32_t>(millis() - gRebootAtMs) >= 0) {
    delay(50);
    ESP.restart();
  }

  if (gWebStarted) {
    gWebServer.handleClient();
  }

  if (WiFi.status() != WL_CONNECTED) {
    closeIcmpSocket();
    if (!gWifiWasDown) {
      gWifiWasDown = true;
      gWifiDownSinceMs = millis();
      Serial.println("[WIFI] Lost connection, pausing pings");
    }
    printWifiDisconnectIfAny();
    uint32_t now = millis();
    if (isConfigured(WIFI_SSID, "YOUR_WIFI_SSID") &&
        (now - gLastWifiRetryMs >= WIFI_RETRY_INTERVAL_MS)) {
      gLastWifiRetryMs = now;
      Serial.println("[WIFI] Reconnecting...");
      WiFi.disconnect(false);
      delay(100);
      configureAndStartWifi();
    }
    delay(50);
    return;
  }

  if (gWifiWasDown) {
    uint32_t outageMs = millis() - gWifiDownSinceMs;
    char dur[24];
    formatDuration(outageMs, dur, sizeof(dur));
    gWifiWasDown = false;
    startWebServer();
    Serial.printf("[WIFI] Reconnected after %s, IP: %s, ps=%s\n",
                  dur, WiFi.localIP().toString().c_str(), wifiPsModeToString());
    logEvent("Wi-Fi reconnected after %s (%d dBm)", dur, WiFi.RSSI());
    if (!gStartupReported) {
      runStartupReport();
    } else if (outageMs >= WIFI_NOTIFY_MIN_OUTAGE_MS) {
      char tel[220];
      char msg[340];
      buildChipTelemetryShort(tel, sizeof(tel));
      snprintf(msg, sizeof(msg), "ℹ️ Wi-Fi restored (down for %s)%s", dur, tel);
      sendTelegramMessage(msg);
    }
    gLastCycleMs = millis();
  }

  uint32_t now = millis();
  if (now - gLastCycleMs >= PING_INTERVAL_MS) {
    if (!gStartupReported) {
      runStartupReport();
    } else {
      runPingCycle();
    }
    gLastCycleMs = millis();
  }

  delay(20);
}
