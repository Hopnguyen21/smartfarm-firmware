/*
 * SmartFarm ESP32-C3 Gateway v2
 *
 * Firmware v2 keeps the original C3 firmware untouched.  Gateway identity and
 * Node routing are loaded at runtime through Serial and persisted in NVS.
 * No Farm, Zone, Gateway or Node name is compiled into this firmware.
 *
 * Send one JSON object through Serial Monitor (115200), for example:
 * {"gatewayId":"...","gatewaySerial":"...","farmId":"...","zoneId":"...",
 *  "mqtt":{"host":"192.168.1.160","port":1883,"clientId":"...","fingerprint":"..."},
 *  "nodes":[{"deviceId":"...","hardwareAddress":"...","loraAddress":1,"deviceType":"SensorNode"}]}
 */
#include <WiFi.h>
#include <HTTPClient.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <Update.h>
#include <mbedtls/sha256.h>
#include <vector>
#include <time.h>
#include "esp_ota_ops.h"
#include "version.h"
// Use the Arduino IDE USB CDC serial channel for diagnostics and commands.
// Enable "USB CDC On Boot" in the IDE.
#ifdef SMARTFARM_FIRMWARE_VERSION
static const char* FIRMWARE_VERSION = SMARTFARM_FIRMWARE_VERSION;
#else
static const char* FIRMWARE_VERSION = "dev";
#endif
// E32 wiring kept compatible with the original C3 firmware.
static const uint8_t LORA_NETWORK_ID = 0x11;
static const uint8_t LORA_CHANNEL = 0x1A;
static const int PIN_E32_RX = 6;
static const int PIN_E32_TX = 7;
// Current Gateway wiring: GPIO4=M0, GPIO5=M1, GPIO6=RX, GPIO7=TX.
static const int PIN_E32_M0 = 4;
static const int PIN_E32_M1 = 5;
// Allow enough time for the E32 air-rate and the UNO node sensor loop.
static constexpr unsigned long MQTT_RECONNECT_INTERVAL_MS = 5000;
static constexpr unsigned long OTA_IDLE_TIMEOUT_MS = 15000;
static constexpr unsigned long E32_UART_BAUD = 9600;
static constexpr uint8_t E32_GATEWAY_ADDRESS = 0x00;
static constexpr uint8_t E32_SPED = 0x1A;
static constexpr uint8_t E32_OPTION = 0xC4;
static constexpr char NTP_PRIMARY[] = "pool.ntp.org";
static constexpr char NTP_SECONDARY[] = "time.nist.gov";
Preferences prefs;
struct NodeRoute { String deviceId; String hardwareAddress; uint8_t loraAddress; String deviceType; };

String backendUrl() {
  String url = prefs.getString("backendUrl", "");
  url.trim();
  while (url.endsWith("/")) url.remove(url.length() - 1);
  return url;
}

bool normalizeBackendUrl(String& url) {
  url.trim();
  while (url.endsWith("/")) url.remove(url.length() - 1);
  const int schemeLength = url.startsWith("https://") ? 8 : url.startsWith("http://") ? 7 : 0;
  if (!schemeLength || url.length() <= schemeLength) return false;
  for (size_t i = schemeLength; i < url.length(); ++i) {
    const unsigned char c = url[i];
    if (c <= ' ' || c >= 127 || c == '?' || c == '#' || c == '\\' || c == '|' || c == '@') return false;
  }
  const int pathStart = url.indexOf('/', schemeLength);
  const String authority = pathStart < 0 ? url.substring(schemeLength) : url.substring(schemeLength, pathStart);
  const int portStart = authority.indexOf(':');
  const String host = portStart < 0 ? authority : authority.substring(0, portStart);
  if (host.isEmpty()) return false;
  for (size_t i = 0; i < host.length(); ++i) {
    const char c = host[i];
    if (!isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '.') return false;
  }
  if (portStart < 0) return true;
  const String port = authority.substring(portStart + 1);
  if (port.isEmpty() || port.length() > 5) return false;
  for (size_t i = 0; i < port.length(); ++i) if (!isdigit(port[i])) return false;
  const long number = port.toInt();
  return number >= 1 && number <= 65535;
}

void saveBackendCommand(String url) {
  if (!normalizeBackendUrl(url)) { Serial.println("BACKEND_INVALID"); return; }
  if (url != backendUrl() && !prefs.getString("bootstrapToken", "").isEmpty()) {
    Serial.println("BACKEND_CHANGE_REQUIRES_ENROLL");
    return;
  }
  if (!prefs.putString("backendUrl", url)) { Serial.println("BACKEND_SAVE_FAILED"); return; }
  Serial.println("BACKEND_SAVED_RESTART_REQUIRED");
}

void printBackend() {
  const String url = backendUrl();
  if (url.isEmpty()) Serial.println("BACKEND_CONFIG_REQUIRED");
  else Serial.printf("BACKEND=%s\n", url.c_str());
}

struct GatewayConfig {
  String gatewayId, gatewaySerial, farmId, zoneId, mqttHost, mqttClientId, fingerprint;
  uint16_t mqttPort = 1883;
  int configVersion = 1;
  int telemetryIntervalSec = 60;
  int samplesPerInterval = 1;
  int pollingIntervalSeconds = 60;
  int heartbeatIntervalSeconds = 15;
  int responseTimeoutMs = 3000;
  int telemetryResponseTimeoutMs = 5000;
  int retryCount = 2;
  std::vector<NodeRoute> nodes;
};
bool parseRuntimeConfig(const String& raw, GatewayConfig& candidate);
GatewayConfig config;
const char* lastConfigRefresh = "NOT_ATTEMPTED";
WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);
HardwareSerial e32Serial(1);
String serialLine;
unsigned long lastPublish = 0;
unsigned long lastMqttAttempt = 0;
unsigned long lastOtaPoll = 0;
uint8_t otaApplyFailures = 0;
unsigned long otaRetryAfter = 0;
size_t currentNodeIndex = 0;
bool enrollmentHandshakeVerified = false;
bool otaBootWasPending = false;
static const uint8_t COMMAND_CACHE_SIZE = 16;
String completedCommandIds[COMMAND_CACHE_SIZE];
uint8_t completedCommandCursor = 0;
static const uint8_t FEEDBACK_QUEUE_SIZE = 8;
struct PendingFeedback { String topic; String payload; };
PendingFeedback feedbackQueue[FEEDBACK_QUEUE_SIZE];
uint8_t feedbackQueueCount = 0;
static const uint8_t ACTUATOR_QUEUE_SIZE = 8;
struct PendingActuatorCommand {
  String commandId, deviceId, hardwareAddress, action, cutoff;
  int relayChannel = 1;
  uint16_t duration = 0;
  uint8_t loraAddress = 0;
};
PendingActuatorCommand actuatorQueue[ACTUATOR_QUEUE_SIZE];
uint8_t actuatorQueueHead = 0, actuatorQueueTail = 0, actuatorQueueCount = 0;
PendingActuatorCommand activeActuator;
bool actuatorActive = false;
uint8_t actuatorFrame[8] = {};
uint8_t actuatorRx[32] = {};
uint8_t actuatorRxLength = 0;
uint8_t actuatorAttempt = 0;
unsigned long actuatorWaitStarted = 0;

constexpr size_t LEGACY_TELEMETRY_SIZE = 13;
constexpr size_t COMPACT_TELEMETRY_SIZE = 7;
constexpr size_t POLL_RX_BUDGET = 32;
constexpr unsigned long POLL_RETRY_DELAY_MS = 300;
constexpr uint8_t MAX_POLL_ATTEMPTS = 2;
struct PendingNodePoll {
  bool active = false;
  bool retryPending = false;
  uint8_t attempt = 0;
  NodeRoute node;
  unsigned long startedAt = 0;
  unsigned long timeoutMs = 0;
  unsigned long retryScheduledAt = 0;
  uint32_t receivedBytes = 0;
  uint32_t configRevision = 0;
  uint8_t frame[LEGACY_TELEMETRY_SIZE] = {};
  size_t length = 0;
};
PendingNodePoll pendingPoll;
uint32_t configRevision = 0;

bool commandWasCompleted(const String& commandId) {
  if (commandId.isEmpty()) return false;
  for (const auto& value : completedCommandIds) if (value == commandId) return true;
  return false;
}

void rememberCompletedCommand(const String& commandId) {
  if (commandId.isEmpty() || commandWasCompleted(commandId)) return;
  completedCommandIds[completedCommandCursor] = commandId;
  completedCommandCursor = (completedCommandCursor + 1) % COMMAND_CACHE_SIZE;
}

void enqueueFeedback(const String& topic, const String& payload) {
  if (feedbackQueueCount >= FEEDBACK_QUEUE_SIZE) {
    Serial.println("ACTUATOR_FEEDBACK_QUEUE_FULL");
    return;
  }
  feedbackQueue[feedbackQueueCount++] = {topic, payload};
  Serial.printf("ACTUATOR_FEEDBACK_QUEUED count=%u\n", feedbackQueueCount);
}

void flushFeedbackQueue() {
  if (!mqtt.connected()) return;
  while (feedbackQueueCount > 0) {
    if (!mqtt.publish(feedbackQueue[0].topic.c_str(), feedbackQueue[0].payload.c_str())) {
      Serial.println("ACTUATOR_FEEDBACK_RETRY_FAILED");
      return;
    }
    for (uint8_t i = 1; i < feedbackQueueCount; i++) feedbackQueue[i - 1] = feedbackQueue[i];
    feedbackQueue[--feedbackQueueCount] = {};
    Serial.printf("ACTUATOR_FEEDBACK_RETRY_OK remaining=%u\n", feedbackQueueCount);
  }
}

void reportOtaResult(const String& version, const char* result, const char* errorCode = nullptr, const char* errorMessage = nullptr, const String& commandId = "") {
  if (mqtt.connected() && !config.gatewayId.isEmpty()) {
    StaticJsonDocument<384> mqttDoc;
    mqttDoc["commandId"] = commandId.isEmpty() ? prefs.getString("pendingOtaCommandId", "") : commandId;
    mqttDoc["macAddress"] = WiFi.macAddress();
    mqttDoc["version"] = version;
    mqttDoc["result"] = result;
    if (errorCode) mqttDoc["errorCode"] = errorCode;
    if (errorMessage) mqttDoc["errorMessage"] = errorMessage;
    String mqttPayload; serializeJson(mqttDoc, mqttPayload);
    const String topic = "smartfarm/gateways/" + config.gatewayId + "/ota-result";
    if (mqtt.publish(topic.c_str(), mqttPayload.c_str())) { Serial.print("OTA_RESULT_MQTT_REPORTED "); Serial.println(result); return; }
  }
  if (WiFi.status() != WL_CONNECTED || String(FIRMWARE_VERSION) == "dev") return;
  const String backend = backendUrl();
  if (backend.isEmpty()) { Serial.println("BACKEND_CONFIG_REQUIRED"); return; }
  HTTPClient http;
  if (!http.begin(backend + "/api/v1/gateway-runtime/ota-result")) return;
  http.addHeader("Content-Type", "application/json");
  StaticJsonDocument<384> doc;
  doc["macAddress"] = WiFi.macAddress();
  doc["commandId"] = commandId.isEmpty() ? prefs.getString("pendingOtaCommandId", "") : commandId;
  doc["version"] = version;
  doc["result"] = result;
  if (errorCode) doc["errorCode"] = errorCode;
  if (errorMessage) doc["errorMessage"] = errorMessage;
  String payload; serializeJson(doc, payload);
  const int status = http.POST(payload);
  http.end();
  if (status >= 200 && status < 300) { Serial.print("OTA_RESULT_REPORTED "); Serial.println(result); }
  else Serial.printf("OTA_RESULT_REPORT_FAILED status=%d\n", status);
}

void reportRuntimeBoot() { if (otaBootWasPending) { reportOtaResult(String(FIRMWARE_VERSION), "Succeeded"); prefs.remove("pendingOtaCommandId"); } }

void prepareOtaBoot() {
  if (!prefs.getBool("otaPending", false)) return;
  otaBootWasPending = true;
  uint8_t boots = prefs.getUChar("otaBoots", 0) + 1;
  prefs.putUChar("otaBoots", boots);
  Serial.printf("OTA_PENDING_BOOT attempt=%u\n", boots);
  if (boots <= 3) return;
  const esp_partition_t* current = esp_ota_get_running_partition();
  const esp_partition_t* previous = esp_ota_get_next_update_partition(current);
  if (previous && esp_ota_set_boot_partition(previous) == ESP_OK) {
    prefs.putBool("otaRollbackReport", true);
    prefs.putString("otaRollbackVersion", prefs.getString("pendingOtaVersion", "unknown"));
    prefs.remove("otaPending"); prefs.remove("otaBoots");
    Serial.println("OTA_ROLLBACK_RESTARTING"); delay(100); ESP.restart();
  }
}

void confirmOtaBoot() {
  if (!prefs.getBool("otaPending", false) || WiFi.status() != WL_CONNECTED) return;
  prefs.remove("otaPending"); prefs.remove("otaBoots");
  prefs.remove("pendingOtaVersion");
  esp_ota_mark_app_valid_cancel_rollback();
  Serial.println("OTA_BOOT_CONFIRMED");
}

bool applyOtaUpdate(const String& firmwareUrl, const String& expectedSha256, const String& commandId = "") {
  if (firmwareUrl.isEmpty() || expectedSha256.length() != 64) {
    Serial.println("OTA_REJECTED:INVALID_METADATA");
    return false;
  }
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(firmwareUrl)) { Serial.println("OTA_DOWNLOAD_FAILED:BEGIN"); return false; }
  const int status = http.GET();
  if (status != HTTP_CODE_OK) { Serial.printf("OTA_DOWNLOAD_FAILED status=%d\n", status); http.end(); return false; }
  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha); mbedtls_sha256_starts(&sha, 0);
  const int downloadLength = http.getSize();
  uint8_t buffer[1024]; size_t total = 0; unsigned long lastData = millis();
  WiFiClient* stream = http.getStreamPtr();
  while ((downloadLength <= 0 || total < (size_t)downloadLength) && millis() - lastData < OTA_IDLE_TIMEOUT_MS) {
    const int available = stream->available();
    if (available <= 0) { delay(10); continue; }
    const size_t remaining = downloadLength > 0 ? (size_t)downloadLength - total : (size_t)available;
    const size_t readCount = stream->readBytes(buffer, min(sizeof(buffer), min((size_t)available, remaining)));
    if (!readCount) break;
    mbedtls_sha256_update(&sha, buffer, readCount); total += readCount; lastData = millis();
  }
  uint8_t digest[32]; mbedtls_sha256_finish(&sha, digest); mbedtls_sha256_free(&sha); http.end();
  String actual; actual.reserve(64);
  for (uint8_t b : digest) { if (b < 16) actual += '0'; actual += String(b, HEX); }
  if (!total || (downloadLength > 0 && total != (size_t)downloadLength) || !actual.equalsIgnoreCase(expectedSha256)) {
    if (downloadLength > 0 && total != (size_t)downloadLength) Serial.printf("OTA_DOWNLOAD_TRUNCATED received=%u expected=%d\n", (unsigned)total, downloadLength);
    Serial.println("OTA_SHA256_MISMATCH");
    return false;
  }
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(firmwareUrl)) { Serial.println("OTA_DOWNLOAD_FAILED:BEGIN_WRITE"); return false; }
  const int writeStatus = http.GET();
  const int contentLength = http.getSize();
  Serial.printf("OTA_WRITE_BEGIN status=%d size=%d freeSketch=%u\n", writeStatus, contentLength, (unsigned)ESP.getFreeSketchSpace());
  const size_t updateSize = contentLength > 0 ? (size_t)contentLength : UPDATE_SIZE_UNKNOWN;
  if (writeStatus != HTTP_CODE_OK || !Update.begin(updateSize)) { Serial.printf("OTA_WRITE_FAILED status=%d size=%d error=%s\n", writeStatus, contentLength, Update.errorString()); http.end(); return false; }
  Serial.printf("OTA_WRITE_SLOT_OK size=%u\n", (unsigned)updateSize);
  WiFiClient* writeStream = http.getStreamPtr();
  uint8_t writeBuffer[1024]; size_t written = 0; unsigned long lastWriteData = millis();
  while ((contentLength <= 0 || written < (size_t)contentLength) && millis() - lastWriteData < OTA_IDLE_TIMEOUT_MS) {
    const int available = writeStream->available();
    if (available <= 0) { delay(10); continue; }
    const size_t want = contentLength > 0 ? min((size_t)sizeof(writeBuffer), (size_t)contentLength - written) : min((size_t)sizeof(writeBuffer), (size_t)available);
    const size_t readCount = writeStream->readBytes(writeBuffer, want);
    if (!readCount) continue;
    const size_t accepted = Update.write(writeBuffer, readCount);
    written += accepted; lastWriteData = millis();
    if (accepted != readCount) { Serial.println("OTA_WRITE_FAILED:SHORT_WRITE"); break; }
  }
  Serial.printf("OTA_WRITE_COMPLETE written=%u expected=%d\n", (unsigned)written, contentLength);
  const bool ok = written > 0 && (contentLength <= 0 || written == (size_t)contentLength) && Update.end(true) && Update.isFinished();
  if (!ok) Serial.printf("OTA_WRITE_FAILED written=%u expected=%d error=%s\n", (unsigned)written, contentLength, Update.errorString());
  http.end();
  if (!ok) { Serial.println("OTA_WRITE_FAILED:VERIFY"); return false; }
  prefs.putBool("otaPending", true); prefs.putUChar("otaBoots", 0); prefs.putString("pendingOtaCommandId", commandId);
  Serial.println("OTA_APPLIED"); delay(500); ESP.restart(); return true;
}

uint16_t calculateCRC16(const uint8_t* data, size_t length) {
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < length; i++) {
    crc ^= (uint16_t)data[i] << 8;
    for (uint8_t bit = 0; bit < 8; bit++) crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
  }
  return crc;
}
void sendE32Frame(uint8_t address, const uint8_t* payload, size_t length) {
  // Match the original working Gateway: allow E32 to leave config/previous
  // TX state before accepting the fixed-transmission header.
  delay(25);
  // Fixed transmission header: [ADDH, ADDL, CHANNEL].
  Serial.print("LORA_TX_BEGIN addh=0x");
  if (LORA_NETWORK_ID < 16) Serial.print('0');
  Serial.print(LORA_NETWORK_ID, HEX);
  Serial.print(" addl=0x");
  if (address < 16) Serial.print('0');
  Serial.print(address, HEX);
  Serial.print(" channel=0x");
  if (LORA_CHANNEL < 16) Serial.print('0');
  Serial.print(LORA_CHANNEL, HEX);
  Serial.print(" bytes=");
  Serial.print(3 + length);
  Serial.print(" data=");
  Serial.print(LORA_NETWORK_ID, HEX); Serial.print(' ');
  Serial.print(address, HEX); Serial.print(' ');
  Serial.print(LORA_CHANNEL, HEX);
  for (size_t i = 0; i < length; i++) {
    Serial.print(' ');
    if (payload[i] < 16) Serial.print('0');
    Serial.print(payload[i], HEX);
  }
  Serial.println();
  e32Serial.write(LORA_NETWORK_ID);
  e32Serial.write(address);
  e32Serial.write(LORA_CHANNEL);
  e32Serial.write(payload, length);
  e32Serial.flush();
  Serial.println("LORA_TX_FLUSHED");
}
void publishActuatorFeedback(const String& commandId, const String& deviceId, const String& nodeHardwareAddress, int relayChannel, const char* status, const char* observedState, const char* errorCode = nullptr) {
  if (!mqtt.connected()) return;
  StaticJsonDocument<512> doc;
  doc["commandId"] = commandId;
  doc["deviceId"] = deviceId;
  doc["nodeHardwareAddress"] = nodeHardwareAddress;
  doc["relayChannel"] = relayChannel;
  doc["status"] = status;
  doc["observedState"] = observedState;
  time_t now = time(nullptr);
  if (now > 0) {
    struct tm utc;
    gmtime_r(&now, &utc);
    char timestamp[25];
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
    doc["occurredAtUtc"] = timestamp;
  }
  if (errorCode) doc["errorCode"] = errorCode;
  String payload; serializeJson(doc, payload);
  const String topic = "smartfarm/gateways/" + config.gatewayId + "/actuator-feedback";
  if (!mqtt.connected() || !mqtt.publish(topic.c_str(), payload.c_str())) enqueueFeedback(topic, payload);
  Serial.print("ACTUATOR_FEEDBACK "); Serial.println(payload);
}
void dispatchActuatorCommand(JsonDocument& command) {
  const String commandId = command["commandId"] | "";
  if (commandWasCompleted(commandId)) {
    Serial.print("MQTT_COMMAND_DUPLICATE commandId="); Serial.println(commandId);
    return;
  }
  if (actuatorQueueCount >= ACTUATOR_QUEUE_SIZE) { Serial.println("ACTUATOR_QUEUE_FULL"); return; }
  PendingActuatorCommand& queued = actuatorQueue[actuatorQueueTail];
  queued.commandId = commandId;
  queued.deviceId = command["deviceId"] | "";
  queued.hardwareAddress = command["nodeHardwareAddress"] | "";
  queued.relayChannel = command["relayChannel"] | 1;
  queued.action = command["action"] | "TurnOff";
  queued.duration = min((int)(command["durationSeconds"] | 0), 1800);
  queued.cutoff = command["hardwareCutoffAtUtc"] | "";
  actuatorQueueTail = (actuatorQueueTail + 1) % ACTUATOR_QUEUE_SIZE;
  actuatorQueueCount++;
  Serial.printf("ACTUATOR_QUEUED id=%s count=%u\n", commandId.c_str(), actuatorQueueCount);
}

void finishActuator() { actuatorActive = false; actuatorRxLength = 0; }

void processActuatorQueue() {
  if (!actuatorActive) {
    if (!actuatorQueueCount) return;
    activeActuator = actuatorQueue[actuatorQueueHead];
    actuatorQueueHead = (actuatorQueueHead + 1) % ACTUATOR_QUEUE_SIZE;
    actuatorQueueCount--;
    const String now = utcNow();
    if (!activeActuator.cutoff.isEmpty() && !now.isEmpty() && activeActuator.cutoff <= now) {
      publishActuatorFeedback(activeActuator.commandId, activeActuator.deviceId, activeActuator.hardwareAddress, activeActuator.relayChannel, "Failed", "Unknown", "HARDWARE_CUTOFF_EXPIRED");
      rememberCompletedCommand(activeActuator.commandId); return;
    }
    NodeRoute* target = nullptr;
    for (auto& node : config.nodes) if ((!activeActuator.deviceId.isEmpty() && node.deviceId == activeActuator.deviceId) || (!activeActuator.hardwareAddress.isEmpty() && node.hardwareAddress == activeActuator.hardwareAddress)) { target = &node; break; }
    if (!target || activeActuator.relayChannel < 1 || activeActuator.relayChannel > 8) {
      publishActuatorFeedback(activeActuator.commandId, activeActuator.deviceId, activeActuator.hardwareAddress, activeActuator.relayChannel, "Failed", "UnknownNode", "NODE_ROUTE_NOT_FOUND");
      rememberCompletedCommand(activeActuator.commandId); return;
    }
    activeActuator.hardwareAddress = target->hardwareAddress;
    activeActuator.loraAddress = target->loraAddress;
    actuatorFrame[0]=0xAA; actuatorFrame[1]=0x20; actuatorFrame[2]=activeActuator.relayChannel;
    actuatorFrame[3]=(activeActuator.action == "TurnOn" ? 1 : 0); actuatorFrame[4]=activeActuator.duration >> 8; actuatorFrame[5]=activeActuator.duration;
    const uint16_t crc=calculateCRC16(actuatorFrame,6); actuatorFrame[6]=crc>>8; actuatorFrame[7]=crc;
    actuatorAttempt=0; actuatorRxLength=0; actuatorActive=true;
    sendE32Frame(target->loraAddress, actuatorFrame, sizeof(actuatorFrame));
    actuatorWaitStarted=millis();
  }
  while (e32Serial.available() && actuatorRxLength < sizeof(actuatorRx)) actuatorRx[actuatorRxLength++] = (uint8_t)e32Serial.read();
  for (uint8_t i=0; i+7<=actuatorRxLength; i++) if (actuatorRx[i]==0xAA && actuatorRx[i+1]==0x21 && calculateCRC16(&actuatorRx[i],5)==(((uint16_t)actuatorRx[i+5]<<8)|actuatorRx[i+6])) {
    const bool on=actuatorRx[i+3]==1; const bool ok=actuatorRx[i+4]==0;
    publishActuatorFeedback(activeActuator.commandId, activeActuator.deviceId, activeActuator.hardwareAddress, activeActuator.relayChannel, ok?"Acknowledged":"Failed", on?"Running":"Off", ok?nullptr:"NODE_RELAY_FAILED");
    rememberCompletedCommand(activeActuator.commandId); finishActuator(); return;
  }
  if (millis()-actuatorWaitStarted >= (unsigned long)constrain(config.responseTimeoutMs,500,10000)) {
    if (++actuatorAttempt < constrain(config.retryCount,0,5)+1) { sendE32Frame(activeActuator.loraAddress, actuatorFrame, sizeof(actuatorFrame)); actuatorRxLength=0; actuatorWaitStarted=millis(); }
    else { publishActuatorFeedback(activeActuator.commandId, activeActuator.deviceId, activeActuator.hardwareAddress, activeActuator.relayChannel, "Failed", "Unknown", "NODE_ACK_TIMEOUT"); rememberCompletedCommand(activeActuator.commandId); finishActuator(); }
  }
}
void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  Serial.print("MQTT_COMMAND topic=");
  Serial.print(topic);
  Serial.print(" payload=");
  for (unsigned int i = 0; i < length; i++) Serial.print((char)payload[i]);
  Serial.println();
  String raw;
  raw.reserve(length + 1);
  for (unsigned int i = 0; i < length; i++) raw += (char)payload[i];
  StaticJsonDocument<8192> command;
  if (deserializeJson(command, raw)) return;
  const String type = command["type"] | "";
  if (type.isEmpty()) { dispatchActuatorCommand(command); return; }
  if (type == "OTA") {
    const String commandId = command["commandId"] | "";
    const String version = command["version"] | "";
    const String firmwareUrl = command["firmwareUrl"] | "";
    const String sha = command["artifactSha256"] | "";
    if (commandId.isEmpty() || version.isEmpty() || firmwareUrl.isEmpty() || sha.length() != 64) {
      Serial.println("OTA_COMMAND_REJECTED:INVALID_METADATA");
      return;
    }
    if (prefs.getString("lastOtaCommand", "") == commandId) {
      Serial.println("OTA_COMMAND_DUPLICATE");
      return;
    }
    prefs.putString("lastOtaCommand", commandId);
    prefs.putString("pendingOtaVersion", version);
    Serial.printf("OTA_COMMAND_ACCEPTED id=%s version=%s\n", commandId.c_str(), version.c_str());
    reportOtaResult(version, "Started", nullptr, nullptr, commandId);
    if (!applyOtaUpdate(firmwareUrl, sha, commandId)) {
      reportOtaResult(version, "Failed", "OTA_APPLY_FAILED", "Firmware download, checksum or flash failed", commandId);
    }
    return;
  }
  if (type != "CONFIG") return;
  const int requestedVersion = command["configVersion"] | 0;
  if (requestedVersion <= config.configVersion) {
    Serial.printf("CONFIG_IGNORED version=%d current=%d\n", requestedVersion, config.configVersion);
    return;
  }
  if (!saveConfig(raw)) { Serial.println("CONFIG_REJECTED"); return; }
  StaticJsonDocument<256> ack;
  ack["type"] = "CONFIG_ACK";
  ack["gatewayId"] = config.gatewayId;
  ack["configVersion"] = config.configVersion;
  String ackPayload; serializeJson(ack, ackPayload);
  String ackTopic = "smartfarm/gateways/" + config.gatewayId + "/config-ack";
  mqtt.publish(ackTopic.c_str(), ackPayload.c_str());
  Serial.printf("CONFIG_APPLIED version=%d\n", config.configVersion);
}
void setE32ConfigMode(bool enabled) {
  digitalWrite(PIN_E32_M0, enabled ? HIGH : LOW);
  digitalWrite(PIN_E32_M1, enabled ? HIGH : LOW);
  delay(50);
}
bool checkAndConfigureE32() {
  Serial.println("LORA_CHECK_START");
  setE32ConfigMode(true);
  while (e32Serial.available()) e32Serial.read();
  const uint8_t readCommand[3] = {0xC1, 0xC1, 0xC1};
  e32Serial.write(readCommand, sizeof(readCommand));
  e32Serial.flush();
  uint8_t response[6]{};
  uint8_t count = 0;
  const unsigned long started = millis();
  while (millis() - started < 700 && count < sizeof(response)) {
    if (e32Serial.available()) response[count++] = (uint8_t)e32Serial.read();
    delay(2);
  }
  if (count < 6 || (response[0] != 0xC0 && response[0] != 0xC2)) {
    setE32ConfigMode(false);
    Serial.println("LORA_CHECK_FAILED reason=NO_E32_RESPONSE");
    return false;
  }
  Serial.printf("LORA_CONFIG_RAW C0 %02X %02X %02X %02X %02X\n",
                response[1], response[2], response[3], response[4], response[5]);
  Serial.printf("LORA_CONFIG_READ ADDH=0x%02X ADDL=0x%02X SPED=0x%02X CHANNEL=0x%02X OPTION=0x%02X\n",
                response[1], response[2], response[3], response[4], response[5]);
  // Original firmware uses the Network ID as E32 ADDH.
  // SPED: 0x1A = 9600 bps UART + 2.4 kbps Air rate
  if (response[1] != LORA_NETWORK_ID || response[2] != E32_GATEWAY_ADDRESS || response[3] != E32_SPED ||
      response[4] != LORA_CHANNEL || response[5] != E32_OPTION) {
    Serial.println("LORA_CONFIG_WARNING: Config mismatch, applying board radio profile...");
    uint8_t writeCmd[6] = {0xC0, LORA_NETWORK_ID, E32_GATEWAY_ADDRESS, E32_SPED, LORA_CHANNEL, E32_OPTION};
    e32Serial.write(writeCmd, sizeof(writeCmd));
    e32Serial.flush();
    delay(100);
    // Read response
    count = 0;
    while (e32Serial.available() && count < sizeof(response)) response[count++] = (uint8_t)e32Serial.read();
    Serial.printf("LORA_CONFIG_UPDATED C0 %02X %02X %02X %02X %02X\n",
                  response[1], response[2], response[3], response[4], response[5]);
  }
  setE32ConfigMode(false);
  delay(100);
  Serial.println("LORA_CHECK_OK");
  return true;
}
String utcNow() {
  struct tm timeInfo;
  if (!getLocalTime(&timeInfo, 1000)) return "";
  char buffer[25];
  strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &timeInfo);
  return String(buffer);
}
bool validHex64(const String& value) {
  if (value.length() != 64) return false;
  for (size_t i = 0; i < value.length(); i++) if (!isxdigit(value[i])) return false;
  return true;
}
bool parseRuntimeConfig(const String& raw, GatewayConfig& candidate) {
  StaticJsonDocument<8192> doc;
  const DeserializationError error = deserializeJson(doc, raw);
  if (error) { Serial.printf("CONFIG_ERR:JSON_%s\n", error.c_str()); return false; }
  candidate.gatewayId = doc["gatewayId"] | "";
  candidate.gatewaySerial = doc["gatewaySerial"] | "";
  candidate.farmId = doc["farmId"] | "";
  candidate.zoneId = doc["zoneId"] | "";
  candidate.mqttHost = doc["mqtt"]["host"] | "";
  candidate.mqttPort = doc["mqtt"]["port"] | candidate.mqttPort;
  candidate.mqttClientId = doc["mqtt"]["clientId"] | "";
  candidate.fingerprint = doc["mqtt"]["fingerprint"] | "";
  candidate.configVersion = doc["configVersion"] | candidate.configVersion;
  candidate.telemetryIntervalSec = doc["telemetryIntervalSec"] | candidate.telemetryIntervalSec;
  candidate.samplesPerInterval = doc["samplesPerInterval"] | candidate.samplesPerInterval;
  candidate.pollingIntervalSeconds = doc["pollingIntervalSeconds"] | candidate.pollingIntervalSeconds;
  candidate.heartbeatIntervalSeconds = doc["heartbeatIntervalSeconds"] | candidate.heartbeatIntervalSeconds;
  candidate.responseTimeoutMs = doc["responseTimeoutMs"] | candidate.responseTimeoutMs;
  candidate.retryCount = doc["retryCount"] | candidate.retryCount;
  candidate.telemetryResponseTimeoutMs = doc["telemetryResponseTimeoutMs"] | candidate.telemetryResponseTimeoutMs;
  for (JsonObject n : doc["nodes"].as<JsonArray>()) {
    NodeRoute route;
    // Backend firmware-config responses may contain either camelCase JSON
    // names or the record's CLR PascalCase names. Accept both so a valid
    // CONFIG is never applied with an empty node registry.
    route.deviceId = n["deviceId"] | "";
    if (route.deviceId.isEmpty()) route.deviceId = n["DeviceId"] | "";
    route.hardwareAddress = n["hardwareAddress"] | "";
    if (route.hardwareAddress.isEmpty()) route.hardwareAddress = n["HardwareAddress"] | "";
    // Do not chain JsonVariant fallbacks here: ArduinoJson can convert the
    // fallback variant itself and produce an incorrect value (1 instead of
    // 101). Select the actual present key, then convert explicitly.
    JsonVariant lora = n["loraAddress"];
    if (lora.isNull()) lora = n["LoraAddress"];
    route.loraAddress = lora.isNull() ? 0 : lora.as<uint8_t>();
    route.deviceType = n["deviceType"] | "SensorNode";
    if (route.deviceType == "SensorNode" && !n["DeviceType"].isNull()) route.deviceType = n["DeviceType"] | "SensorNode";
    if (!route.deviceId.isEmpty() && route.loraAddress > 0) candidate.nodes.push_back(route);
  }
  if (candidate.gatewayId.isEmpty() || candidate.zoneId.isEmpty() ||
      candidate.mqttHost.isEmpty() || candidate.mqttClientId.isEmpty() ||
      !validHex64(candidate.fingerprint)) {
    Serial.println("CONFIG_ERR:IDENTITY_OR_MQTT");
    return false;
  }
  return true;
}

bool loadConfig() {
  const String raw = prefs.getString("config", "");
  GatewayConfig candidate;
  if (raw.isEmpty() || !parseRuntimeConfig(raw, candidate)) return false;
  candidate.telemetryResponseTimeoutMs = constrain(candidate.telemetryResponseTimeoutMs, 500, 10000);
  config = std::move(candidate);
  return true;
}

bool saveConfig(const String& raw) {
  GatewayConfig candidate;
  if (!parseRuntimeConfig(raw, candidate)) return false;
  if (candidate.configVersion < 1 || candidate.pollingIntervalSeconds < 10 ||
      candidate.heartbeatIntervalSeconds < 5 || candidate.responseTimeoutMs < 500 ||
      candidate.telemetryResponseTimeoutMs < 500 || candidate.telemetryResponseTimeoutMs > 10000 ||
      candidate.retryCount < 0 || candidate.retryCount > 5) {
    Serial.println("CONFIG_ERR:RUNTIME_LIMITS");
    return false;
  }
  if (!prefs.putString("config", raw)) {
    Serial.println("CONFIG_ERR:SAVE_FAILED");
    return false;
  }
  config = std::move(candidate);
  ++configRevision;
  return true;
}
void clearConfig() {
  mqtt.disconnect();
  prefs.remove("config");
  config = GatewayConfig();
  ++configRevision;
  Serial.println("CONFIG_CLEARED");
}
bool saveWifiCommand(const String& command) {
  if (!command.startsWith("WIFI|")) return false;
  int separator = command.indexOf('|', 5);
  if (separator <= 5 || separator >= (int)command.length() - 1) return false;
  String ssid = command.substring(5, separator);
  String password = command.substring(separator + 1);
  if (ssid.isEmpty() || password.length() < 8) return false;
  prefs.putString("wifiSsid", ssid);
  prefs.putString("wifiPassword", password);
  return true;
}
bool saveEnrollmentCommand(const String& command) {
  if (!command.startsWith("ENROLL|")) return false;
  int first = command.indexOf('|', 7);
  int second = command.indexOf('|', first + 1);
  if (first <= 7 || second <= first + 1 || second >= (int)command.length() - 1) return false;
  String backendUrl = command.substring(7, first);
  String enrollmentId = command.substring(first + 1, second);
  String token = command.substring(second + 1);
  enrollmentId.trim(); token.trim();
  if (!normalizeBackendUrl(backendUrl) || enrollmentId.isEmpty() || token.isEmpty()) return false;
  if (!prefs.putString("backendUrl", backendUrl)) return false;
  prefs.putString("enrollmentId", enrollmentId);
  prefs.putString("bootstrapToken", token);
  return true;
}
bool verifyEnrollmentHandshake() {
  if (WiFi.status() != WL_CONNECTED) return false;
  const String backend = backendUrl();
  String enrollmentId = prefs.getString("enrollmentId", "");
  String token = prefs.getString("bootstrapToken", "");
  if (backend.isEmpty() || enrollmentId.isEmpty() || token.isEmpty()) {
    Serial.println("ENROLLMENT_CONFIG_REQUIRED");
    return false;
  }
  HTTPClient http;
  String url = backend + "/api/v1/gateway-enrollment/" + enrollmentId + "/handshake";
  if (!http.begin(url)) { Serial.println("ENROLLMENT_HTTP_INIT_FAILED"); return false; }
  http.addHeader("Content-Type", "application/json");
  StaticJsonDocument<512> doc;
  doc["macAddress"] = WiFi.macAddress();
  doc["chipId"] = String((uint32_t)ESP.getEfuseMac(), HEX);
  doc["bootstrapToken"] = token;
  String payload; serializeJson(doc, payload);
  int status = http.POST(payload);
  String response = http.getString();
  http.end();
  if (status >= 200 && status < 300) {
    enrollmentHandshakeVerified = true;
    prefs.remove("bootstrapToken");
    Serial.printf("ENROLLMENT_HANDSHAKE_OK status=%d\n", status);
    return true;
  }
  Serial.printf("ENROLLMENT_HANDSHAKE_FAILED status=%d response=%s\n", status, response.c_str());
  return false;
}
void printConfigStatus() {
  Serial.printf("CONFIG %s | gatewayId=%s | zoneId=%s | nodes=%u\n", config.gatewayId.isEmpty() ? "MISSING" : "VALID", config.gatewayId.c_str(), config.zoneId.c_str(), (unsigned)config.nodes.size());
}
void printStatus() {
  Serial.printf("VERSION=%s MAC=%s WIFI=%s BACKEND=%s MQTT=%s CONFIG_VERSION=%d REFRESH=%s\n",
                FIRMWARE_VERSION, WiFi.macAddress().c_str(),
                WiFi.status() == WL_CONNECTED ? "CONNECTED" : "DISCONNECTED",
                backendUrl().isEmpty() ? "MISSING" : "CONFIGURED",
                mqtt.connected() ? "CONNECTED" : "DISCONNECTED", config.configVersion, lastConfigRefresh);
  printConfigStatus();
}

void connectWiFi() {
  // Wi-Fi credentials remain local device settings and are intentionally not part of the backend export.
  String ssid = prefs.getString("wifiSsid", "");
  String password = prefs.getString("wifiPassword", "");
  if (ssid.isEmpty()) { Serial.println("WIFI_CONFIG_REQUIRED"); return; }
  WiFi.mode(WIFI_STA); WiFi.begin(ssid.c_str(), password.c_str());
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) delay(250);
  Serial.println(WiFi.status() == WL_CONNECTED ? "WIFI_CONNECTED" : "WIFI_FAILED");
}
bool fetchRuntimeConfig() {
  const String backend = backendUrl();
  if (backend.isEmpty()) {
    lastConfigRefresh = "BACKEND_CONFIG_REQUIRED";
    Serial.println(lastConfigRefresh);
    return false;
  }
  if (WiFi.status() != WL_CONNECTED) {
    lastConfigRefresh = "WIFI_DISCONNECTED";
    Serial.println("CONFIG_FETCH_FAILED:WIFI_DISCONNECTED");
    return false;
  }
  Serial.println("CONFIG_FETCH_START");
  HTTPClient http;
  const String url = backend + "/api/v1/gateway-runtime/config?macAddress=" + WiFi.macAddress();
  if (!http.begin(url)) {
    lastConfigRefresh = "HTTP_INIT_FAILED";
    Serial.println("CONFIG_FETCH_FAILED:BEGIN");
    return false;
  }
  const int status = http.GET();
  if (status != HTTP_CODE_OK) {
    lastConfigRefresh = "HTTP_FAILED";
    Serial.printf("CONFIG_FETCH_FAILED status=%d\n", status);
    http.end();
    return false;
  }
  const String raw = http.getString();
  http.end();
  if (!saveConfig(raw)) {
    lastConfigRefresh = "CONFIG_REJECTED";
    Serial.println("CONFIG_FETCH_FAILED:INVALID");
    return false;
  }
  lastConfigRefresh = "OK";
  Serial.println("CONFIG_APPLIED_SOURCE=BACKEND");
  return true;
}
void connectMqtt() {
  if (WiFi.status() != WL_CONNECTED || config.mqttHost.isEmpty()) return;
  mqtt.setServer(config.mqttHost.c_str(), config.mqttPort);
  // The telemetry envelope contains several readings and is larger than the
  // PubSubClient default 256-byte packet buffer.
  mqtt.setBufferSize(1024);
  mqtt.setKeepAlive(30);
  mqtt.setCallback(onMqttMessage);
  Serial.print("MQTT_CONNECTING host=");
  Serial.print(config.mqttHost);
  Serial.print(" port=");
  Serial.print(config.mqttPort);
  Serial.print(" clientId=");
  Serial.println(config.mqttClientId);
  String topic = "smartfarm/gateways/" + config.gatewayId + "/commands";
  if (mqtt.connect(config.mqttClientId.c_str())) {
    mqtt.subscribe(topic.c_str());
    Serial.println("MQTT_CONNECTED");
  } else {
    Serial.print("MQTT_FAILED rc=");
    Serial.println(mqtt.state());
  }
}
void publishTelemetry(const NodeRoute& node, float soil, float temperature, float humidity, float ph, uint8_t battery) {
  if (!mqtt.connected()) return;
  StaticJsonDocument<1024> doc;
  doc["messageId"] = String(config.gatewayId + "-" + node.deviceId + "-" + String(millis()));
  doc["deviceId"] = node.deviceId;
  doc["zoneId"] = config.zoneId;
  const String capturedAtUtc = utcNow();
  if (capturedAtUtc.isEmpty()) {
    Serial.println("TELEMETRY_SKIPPED:TIME_NOT_SYNCED");
    return;
  }
  doc["capturedAtUtc"] = capturedAtUtc;
  JsonArray readings = doc.createNestedArray("readings");
  if (!isnan(soil)) { JsonObject r = readings.createNestedObject(); r["parameterCode"] = "SoilMoisture"; r["value"] = soil; r["unit"] = "%"; }
  if (!isnan(temperature)) { JsonObject r = readings.createNestedObject(); r["parameterCode"] = "Temperature"; r["value"] = temperature; r["unit"] = "°C"; }
  if (!isnan(humidity)) { JsonObject r = readings.createNestedObject(); r["parameterCode"] = "AirHumidity"; r["value"] = humidity; r["unit"] = "%"; }
  if (!isnan(ph)) { JsonObject r = readings.createNestedObject(); r["parameterCode"] = "PH"; r["value"] = ph; r["unit"] = "pH"; }
  if (battery != 255) { JsonObject r = readings.createNestedObject(); r["parameterCode"] = "Battery"; r["value"] = battery; r["unit"] = "%"; }
  if (readings.size() == 0) { Serial.println("TELEMETRY_SKIPPED:NO_VALID_READINGS"); return; }
  String topic = "smartfarm/gateways/" + config.gatewayId + "/telemetry";
  String payload; serializeJson(doc, payload);
  const bool published = mqtt.publish(topic.c_str(), payload.c_str());
  Serial.print(published ? "TELEMETRY_PUBLISHED node=" : "TELEMETRY_PUBLISH_FAILED node=");
  Serial.print(node.hardwareAddress);
  Serial.print(" bytes=");
  Serial.print(payload.length());
  if (!published) {
    Serial.print(" mqttState=");
    Serial.print(mqtt.state());
    Serial.print(" connected=");
    Serial.print(mqtt.connected() ? "1" : "0");
  }
  Serial.println();
}
void sendNodePollAttempt() {
  const NodeRoute& node = pendingPoll.node;
  ++pendingPoll.attempt;
  Serial.printf("NODE_POLL address=%u id=%s attempt=%u\n",
                node.loraAddress, node.hardwareAddress.c_str(), pendingPoll.attempt);
  uint8_t request[4] = {0xAA, 0x10, 0, 0};
  const uint16_t crc = calculateCRC16(request, 2);
  request[2] = crc >> 8;
  request[3] = crc & 0xFF;

  pendingPoll.length = 0;
  pendingPoll.receivedBytes = 0;
  pendingPoll.retryPending = false;
  sendE32Frame(node.loraAddress, request, sizeof(request));
  pendingPoll.startedAt = millis();
  pendingPoll.active = true;
}

void startNodePoll(const NodeRoute& node) {
  pendingPoll.node = node;
  pendingPoll.attempt = 0;
  pendingPoll.timeoutMs = config.telemetryResponseTimeoutMs;
  pendingPoll.configRevision = configRevision;
  sendNodePollAttempt();
}

bool matchesTelemetryFrame(const uint8_t* frame, size_t size, uint8_t type) {
  if (frame[0] != 0xAA || frame[1] != type) return false;
  const size_t crcOffset = size - 2;
  const uint16_t crc = (uint16_t(frame[crcOffset]) << 8) | frame[crcOffset + 1];
  return calculateCRC16(frame, crcOffset) == crc;
}

void acceptTelemetryFrame(const uint8_t* frame, size_t size) {
  pendingPoll.active = false;
  pendingPoll.retryPending = false;
  if (pendingPoll.configRevision != configRevision) return;

  float soil, temperature, humidity;
  float ph = NAN;
  uint8_t battery = 255;
  if (size == COMPACT_TELEMETRY_SIZE) {
    const uint32_t readings = (uint32_t(frame[2]) << 16) | (uint32_t(frame[3]) << 8) | frame[4];
    const uint8_t soilCode = readings >> 17;
    const uint8_t humidityCode = (readings >> 10) & 0x7F;
    const uint16_t temperatureCode = readings & 0x3FF;
    soil = soilCode <= 100 ? float(soilCode) : NAN;
    humidity = humidityCode <= 100 ? float(humidityCode) : NAN;
    temperature = temperatureCode == 1023 ? NAN : (int(temperatureCode) - 400) / 10.0f;
  } else {
    soil = ((uint16_t(frame[3]) << 8) | frame[4]) / 10.0f;
    const int16_t temperatureRaw = int16_t((uint16_t(frame[5]) << 8) | frame[6]);
    const uint16_t humidityRaw = (uint16_t(frame[7]) << 8) | frame[8];
    const uint16_t phRaw = (uint16_t(frame[9]) << 8) | frame[10];
    temperature = temperatureRaw == INT16_MIN ? NAN : temperatureRaw / 10.0f;
    humidity = humidityRaw == UINT16_MAX ? NAN : humidityRaw / 10.0f;
    ph = phRaw == UINT16_MAX ? NAN : phRaw / 100.0f;
    battery = frame[2];
  }
  Serial.printf("NODE_POLL_OK id=%s attempt=%u elapsedMs=%lu frameBytes=%u\n",
                pendingPoll.node.hardwareAddress.c_str(), pendingPoll.attempt,
                millis() - pendingPoll.startedAt, static_cast<unsigned>(size));
  publishTelemetry(pendingPoll.node, soil, temperature, humidity, ph, battery);
}

void processNodePoll() {
  if (!pendingPoll.active && !pendingPoll.retryPending) return;

  uint8_t* frame = pendingPoll.frame;
  for (size_t count = 0; count < POLL_RX_BUDGET && e32Serial.available(); ++count) {
    const uint8_t byteIn = e32Serial.read();
    Serial.printf("[GW_RX_RAW] 0x%02X\n", byteIn);
    ++pendingPoll.receivedBytes;
    frame[pendingPoll.length++] = byteIn;

    if (pendingPoll.length == LEGACY_TELEMETRY_SIZE &&
        matchesTelemetryFrame(frame, LEGACY_TELEMETRY_SIZE, 0x11)) {
      acceptTelemetryFrame(frame, LEGACY_TELEMETRY_SIZE);
      return;
    }
    if (pendingPoll.length >= COMPACT_TELEMETRY_SIZE) {
      const uint8_t* compact = frame + pendingPoll.length - COMPACT_TELEMETRY_SIZE;
      if (matchesTelemetryFrame(compact, COMPACT_TELEMETRY_SIZE, 0x12)) {
        acceptTelemetryFrame(compact, COMPACT_TELEMETRY_SIZE);
        return;
      }
    }
    if (pendingPoll.length == LEGACY_TELEMETRY_SIZE) {
      memmove(frame, frame + 1, LEGACY_TELEMETRY_SIZE - 1);
      --pendingPoll.length;
    }
  }

  const unsigned long now = millis();
  if (pendingPoll.active && now - pendingPoll.startedAt >= pendingPoll.timeoutMs) {
    pendingPoll.active = false;
    const bool retry = pendingPoll.attempt < MAX_POLL_ATTEMPTS && pendingPoll.configRevision == configRevision;
    pendingPoll.retryPending = retry;
    pendingPoll.retryScheduledAt = now;
    Serial.printf("%s id=%s attempt=%u rxBytes=%lu elapsedMs=%lu\n",
                  retry ? "NODE_POLL_RETRY_PENDING" : "NODE_POLL_TIMEOUT",
                  pendingPoll.node.hardwareAddress.c_str(), pendingPoll.attempt,
                  static_cast<unsigned long>(pendingPoll.receivedBytes), now - pendingPoll.startedAt);
  }
}

void setup() {
  Serial.setRxBufferSize(4096);
  Serial.begin(115200); delay(500);
  // Keep this marker before any peripheral/configuration work so a serial
  // capture can distinguish a boot failure from a later Wi-Fi/MQTT hang.
  Serial.print("RUNTIME_BOOT_ENTRY version="); Serial.println(FIRMWARE_VERSION);
  prefs.begin("smartfarm", false);
  prepareOtaBoot();
  Serial.print("RUNTIME_STARTED version="); Serial.println(FIRMWARE_VERSION);
  pinMode(PIN_E32_M0, OUTPUT);
  pinMode(PIN_E32_M1, OUTPUT);
  digitalWrite(PIN_E32_M0, LOW);
  digitalWrite(PIN_E32_M1, LOW);
  delay(100);
  e32Serial.begin(E32_UART_BAUD, SERIAL_8N1, PIN_E32_RX, PIN_E32_TX);
  checkAndConfigureE32();
  if (loadConfig()) printConfigStatus(); else Serial.println("CONFIG_REQUIRED");
  connectWiFi();
  if (WiFi.status() == WL_CONNECTED) {
    configTime(0, 0, NTP_PRIMARY, NTP_SECONDARY);
    Serial.println("NTP_SYNC_REQUESTED");
    if (!prefs.getString("bootstrapToken", "").isEmpty()) verifyEnrollmentHandshake();
  }
  fetchRuntimeConfig();
  connectMqtt();
  if (prefs.getBool("otaRollbackReport", false) && WiFi.status() == WL_CONNECTED) {
    reportOtaResult(prefs.getString("otaRollbackVersion", "unknown"), "RolledBack", "OTA_BOOT_FAILED", "New firmware failed health-check and previous firmware was restored", prefs.getString("pendingOtaCommandId", ""));
    prefs.remove("otaRollbackReport");
    prefs.remove("otaRollbackVersion");
    prefs.remove("pendingOtaCommandId");
  }
  confirmOtaBoot();
  reportRuntimeBoot();
}
void loop() {
  if (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (!serialLine.isEmpty()) {
        if (serialLine == "WIFI?" || serialLine == "HELP") {
          Serial.println("WIFI|SSID|PASSWORD");
          Serial.println("CONFIG=<one-line JSON from SmartFarm>");
          Serial.println("ENROLL|BACKEND_URL|ENROLLMENT_ID|BOOTSTRAP_TOKEN");
          Serial.println("CONFIG_CLEAR / CONFIG_REFRESH");
          Serial.println("BACKEND|BASE_URL (restart required) / BACKEND?");
          Serial.println("STATUS / HELP");
        } else if (serialLine == "STATUS") {
          printStatus();
        } else if (serialLine == "BACKEND?") {
          printBackend();
        } else if (serialLine.startsWith("BACKEND|")) {
          saveBackendCommand(serialLine.substring(8));
        } else if (serialLine == "CONFIG_REFRESH") {
          const String previousHost = config.mqttHost;
          const String previousClientId = config.mqttClientId;
          const String previousGatewayId = config.gatewayId;
          const uint16_t previousPort = config.mqttPort;
          if (fetchRuntimeConfig()) {
            if (previousHost != config.mqttHost || previousPort != config.mqttPort ||
                previousClientId != config.mqttClientId || previousGatewayId != config.gatewayId) {
              mqtt.disconnect();
            }
            if (!mqtt.connected()) connectMqtt();
          }
        } else if (serialLine == "CONFIG_CLEAR") {
          clearConfig();
        } else if (saveWifiCommand(serialLine)) {
          Serial.println("WIFI_SAVED_RESTART_REQUIRED");
        } else if (saveEnrollmentCommand(serialLine)) {
          Serial.println("ENROLLMENT_SAVED_RESTART_REQUIRED");
        } else {
          String candidate = serialLine;
          if (candidate.startsWith("CONFIG=")) candidate = candidate.substring(7);
          if (saveConfig(candidate)) {
            mqtt.disconnect();
            Serial.println("CONFIG_SAVED_RESTART_REQUIRED");
            printConfigStatus();
          } else {
            Serial.println("CONFIG_INVALID");
          }
        }
        /* The previous firmware accepted only raw JSON. Keep the explicit
           CONFIG= form documented by HELP, and do not let MQTT retries block
           serial reconfiguration. */
        /* legacy branch intentionally removed */
        /* } else if (saveConfig(serialLine)) {
          Serial.println("CONFIG_SAVED_RESTART_REQUIRED");
        } else {
          Serial.println("CONFIG_INVALID");
        } */
        serialLine = "";
      }
    }
    else serialLine += c;
  }
  if (!mqtt.connected() && millis() - lastMqttAttempt >= MQTT_RECONNECT_INTERVAL_MS) {
    lastMqttAttempt = millis();
    connectMqtt();
  }
  mqtt.loop();
  flushFeedbackQueue();
  processNodePoll();

  // A poll response has no node ID. Let the current exchange finish before
  // giving the radio to backend commands, and start no new poll ahead of them.
  if (pendingPoll.active) return;
  if (pendingPoll.retryPending &&
      (actuatorQueueCount || pendingPoll.configRevision != configRevision)) {
    pendingPoll.retryPending = false;
    Serial.printf("NODE_POLL_RETRY_SKIPPED id=%s reason=%s\n",
                  pendingPoll.node.hardwareAddress.c_str(),
                  actuatorQueueCount ? "ACTUATOR_QUEUED" : "CONFIG_CHANGED");
  }
  processActuatorQueue();
  if (pendingPoll.retryPending) {
    // Allow a late reply during the short gap before resending to the same node.
    if (millis() - pendingPoll.retryScheduledAt >= POLL_RETRY_DELAY_MS) sendNodePollAttempt();
    return;
  }
  const unsigned long pollIntervalMs = (unsigned long)max(1, config.pollingIntervalSeconds) * 1000UL;
  if (!actuatorActive && actuatorQueueCount == 0 && millis() - lastPublish > pollIntervalMs && !config.nodes.empty()) {
    lastPublish = millis();
    if (currentNodeIndex >= config.nodes.size()) currentNodeIndex = 0;
    startNodePoll(config.nodes[currentNodeIndex++]);
  }
}
