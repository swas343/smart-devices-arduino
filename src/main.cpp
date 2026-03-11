#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <time.h>
#include "credentials.h"

// ----------------------------------------------------------
// CONFIG
// ----------------------------------------------------------
const char *mqtt_host     = MQTT_HOST;
const int   MQTT_PORT     = 8883;
const char *mqtt_username = MQTT_USERNAME;
const char *mqtt_password = MQTT_PASSWORD;
const char *deviceId      = DEVICE_ID;

#define SOCKET_COUNT 4
int socketPins[SOCKET_COUNT] = {12, 14, 26, 27};
// Active-low relay: LOW = ON, HIGH = OFF

// ----------------------------------------------------------
// TOPIC HELPERS
// Returns String objects built from DEVICE_ID at runtime.
// ----------------------------------------------------------
inline String controlTopic(int i)   { return String(deviceId) + "/control/socket"    + (i + 1); }
inline String statusTopic(int i)    { return String(deviceId) + "/status/socket"     + (i + 1); }
inline String statusGetTopic(int i) { return String(deviceId) + "/status/get/socket" + (i + 1); }
inline String deviceOnlineTopic()   { return "device/" + String(deviceId) + "/status";           }
inline String deviceStatusGetTopic(){ return "device/" + String(deviceId) + "/status/get";       }
inline String scheduleTopic()       { return String(deviceId) + "/schedule/set";                 }

WiFiClientSecure espClient;
PubSubClient     client(espClient);
Preferences      prefs;

int findBestKnownNetwork()
{
  int scanCount = WiFi.scanNetworks();
  if (scanCount <= 0)
  {
    Serial.println("[WiFi] No networks found during scan.");
    return -1;
  }

  int bestCredentialIndex = -1;
  int bestRssi = -1000;

  for (int i = 0; i < scanCount; i++)
  {
    String scannedSsid = WiFi.SSID(i);
    int scannedRssi = WiFi.RSSI(i);

    for (size_t j = 0; j < WIFI_CREDENTIAL_COUNT; j++)
    {
      if (scannedSsid == WIFI_CREDENTIALS[j].ssid && scannedRssi > bestRssi)
      {
        bestRssi = scannedRssi;
        bestCredentialIndex = (int)j;
      }
    }
  }

  WiFi.scanDelete();
  return bestCredentialIndex;
}

bool connectBestKnownWiFi()
{
  const int maxSelectionAttempts = 5;

  for (int attempt = 1; attempt <= maxSelectionAttempts; attempt++)
  {
    int selectedIndex = findBestKnownNetwork();
    if (selectedIndex < 0)
    {
      Serial.printf("[WiFi] No known SSID found (attempt %d/%d).\n", attempt, maxSelectionAttempts);
      delay(1500);
      continue;
    }

    const char *ssid = WIFI_CREDENTIALS[selectedIndex].ssid;
    const char *password = WIFI_CREDENTIALS[selectedIndex].password;

    Serial.printf("[WiFi] Connecting to strongest known SSID: %s\n", ssid);
    WiFi.begin(ssid, password);

    unsigned long startedAt = millis();
    const unsigned long connectTimeoutMs = 15000;
    while (WiFi.status() != WL_CONNECTED && millis() - startedAt < connectTimeoutMs)
    {
      delay(500);
      Serial.print(".");
    }

    if (WiFi.status() == WL_CONNECTED)
    {
      Serial.printf("\n[WiFi] Connected! IP: %s\n", WiFi.localIP().toString().c_str());
      return true;
    }

    Serial.printf("\n[WiFi] Failed to connect to %s\n", ssid);
    WiFi.disconnect();
    delay(1000);
  }

  return false;
}

// ----------------------------------------------------------
// SCHEDULE STRUCT
// ----------------------------------------------------------
#define MAX_SCHEDULES 32

struct Schedule {
  int  socketNum;        // 1–4
  char type[20];         // "repeating_daily" | "one_time"
  char triggerAt[30];    // "HH:MM" for daily, ISO-8601 for one_time
  char action[5];        // "on" | "off"
  bool enabled;
  bool triggered;        // one_time dedup flag (reset on reboot)
};

Schedule schedules[MAX_SCHEDULES];
int      scheduleCount = 0;

unsigned long lastScheduleCheck = 0;
#define SCHEDULE_CHECK_INTERVAL_MS 30000UL  // check every 30 s

unsigned long reconnectLastAttempt    = 0;
unsigned long wifiReconnectLastAttempt = 0;
#define RECONNECT_INTERVAL_MS      5000UL
#define WIFI_RECONNECT_INTERVAL_MS 10000UL

// ----------------------------------------------------------
// NVS: RELAY STATE
// ----------------------------------------------------------
void saveRelayState(int i, bool on)
{
  prefs.begin("relay", false);
  String key = "s" + String(i + 1);
  prefs.putBool(key.c_str(), on);
  prefs.end();
  Serial.printf("[NVS] Saved socket%d → %s\n", i + 1, on ? "ON" : "OFF");
}

void loadRelayStates()
{
  prefs.begin("relay", true);
  for (int i = 0; i < SOCKET_COUNT; i++)
  {
    String key = "s" + String(i + 1);
    bool   on  = prefs.getBool(key.c_str(), false);
    digitalWrite(socketPins[i], on ? LOW : HIGH);
    Serial.printf("[NVS] Restored socket%d → %s\n", i + 1, on ? "ON" : "OFF");
  }
  prefs.end();
}

// ----------------------------------------------------------
// NVS: SCHEDULES
// ----------------------------------------------------------
void saveSchedulesToNVS(const String &json)
{
  prefs.begin("sched", false);
  prefs.putString("json", json.c_str());
  prefs.end();
  Serial.println("[NVS] Schedules saved.");
}

String loadSchedulesFromNVS()
{
  prefs.begin("sched", true);
  String json = prefs.getString("json", "[]");
  prefs.end();
  return json;
}

// ----------------------------------------------------------
// SCHEDULE PARSING
// ----------------------------------------------------------
void parseSchedules(const String &json)
{
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, json);
  if (err)
  {
    Serial.printf("[Schedule] Parse error: %s\n", err.c_str());
    return;
  }

  JsonArray arr  = doc.as<JsonArray>();
  scheduleCount  = 0;

  for (JsonObject item : arr)
  {
    if (scheduleCount >= MAX_SCHEDULES) break;
    Schedule &s = schedules[scheduleCount];
    s.socketNum = item["socketNumber"] | 0;
    strlcpy(s.type,      item["type"]      | "", sizeof(s.type));
    strlcpy(s.triggerAt, item["triggerAt"] | "", sizeof(s.triggerAt));
    strlcpy(s.action,    item["action"]    | "", sizeof(s.action));
    s.enabled   = item["enabled"] | true;
    s.triggered = false;   // always reset on reparse
    scheduleCount++;
  }

  Serial.printf("[Schedule] Loaded %d schedule(s).\n", scheduleCount);
}

// ----------------------------------------------------------
// MQTT PUBLISH HELPERS
// ----------------------------------------------------------
void publishStatus(int i, bool on)
{
  String topic   = statusTopic(i);
  const char *pl = on ? "on" : "off";
  client.publish(topic.c_str(), pl, true);   // retain = true
  Serial.printf("[MQTT] Published %s → %s\n", topic.c_str(), pl);
}

void setSocket(int i, bool turnOn)
{
  digitalWrite(socketPins[i], turnOn ? LOW : HIGH);
  saveRelayState(i, turnOn);
  publishStatus(i, turnOn);
}

void publishDeviceStatus(bool online)
{
  String topic = deviceOnlineTopic();
  client.publish(topic.c_str(), online ? "online" : "offline", true);
  Serial.printf("[MQTT] Published %s → %s\n", topic.c_str(), online ? "online" : "offline");
}

// ----------------------------------------------------------
// MQTT CALLBACK
// ----------------------------------------------------------
void callback(char *topic, byte *payload, unsigned int length)
{
  String msg;
  for (unsigned int i = 0; i < length; i++) msg += (char)payload[i];
  Serial.printf("[MQTT] IN → %s : %s\n", topic, msg.c_str());

  String t = String(topic);

  // ---- Device status request
  if (t == deviceStatusGetTopic())
  {
    publishDeviceStatus(true);
    return;
  }

  // ---- Individual socket status requests
  for (int i = 0; i < SOCKET_COUNT; i++)
  {
    if (t == statusGetTopic(i))
    {
      bool on = (digitalRead(socketPins[i]) == LOW);
      publishStatus(i, on);
      return;
    }
  }

  // ---- Schedule update
  if (t == scheduleTopic())
  {
    parseSchedules(msg);
    saveSchedulesToNVS(msg);
    Serial.println("[Schedule] Updated from MQTT and saved to NVS.");
    return;
  }

  // ---- Socket control
  for (int i = 0; i < SOCKET_COUNT; i++)
  {
    if (t == controlTopic(i))
    {
      if (msg == "ON")  setSocket(i, true);
      if (msg == "OFF") setSocket(i, false);
      return;
    }
  }
}

// ----------------------------------------------------------
// MQTT RECONNECT  (non-blocking — call every loop() iteration)
// ----------------------------------------------------------
void reconnect()
{
  if (client.connected()) return;

  unsigned long now = millis();
  if (now - reconnectLastAttempt < RECONNECT_INTERVAL_MS) return;
  reconnectLastAttempt = now;

  Serial.println("[MQTT] Connecting...");
  String clientId  = String("ESP32_") + deviceId;
  String willTopic = deviceOnlineTopic();

  if (client.connect(
        clientId.c_str(),
        mqtt_username,
        mqtt_password,
        willTopic.c_str(),
        1,
        true,
        "offline"
      ))
  {
    Serial.println("[MQTT] Connected!");

    publishDeviceStatus(true);

    // Publish retained socket states
    for (int i = 0; i < SOCKET_COUNT; i++)
    {
      bool on = (digitalRead(socketPins[i]) == LOW);
      publishStatus(i, on);
    }

    // Subscribe to control topics (QoS 1)
    for (int i = 0; i < SOCKET_COUNT; i++)
    {
      client.subscribe(controlTopic(i).c_str(),   1);
      client.subscribe(statusGetTopic(i).c_str(), 1);
      Serial.printf("[MQTT] Subscribed → %s\n", controlTopic(i).c_str());
    }
    client.subscribe(deviceStatusGetTopic().c_str(), 1);
    client.subscribe(scheduleTopic().c_str(),         1);
    Serial.println("[MQTT] All subscriptions active.");
  }
  else
  {
    Serial.printf("[MQTT] Failed rc=%d — retry in %lu ms\n", client.state(), RECONNECT_INTERVAL_MS);
  }
}

// ----------------------------------------------------------
// SCHEDULE CHECKER  (called every SCHEDULE_CHECK_INTERVAL_MS)
// ----------------------------------------------------------
void checkSchedules()
{
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo))
  {
    Serial.println("[Schedule] NTP time not available yet.");
    return;
  }

  char nowHHMM[6];
  snprintf(nowHHMM, sizeof(nowHHMM), "%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min);

  char nowDate[11];
  snprintf(nowDate, sizeof(nowDate), "%04d-%02d-%02d",
           timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday);

  for (int i = 0; i < scheduleCount; i++)
  {
    Schedule &s = schedules[i];
    if (!s.enabled) continue;
    if (s.socketNum < 1 || s.socketNum > SOCKET_COUNT) continue;

    bool fire = false;

    if (strcmp(s.type, "repeating_daily") == 0)
    {
      fire = (strcmp(s.triggerAt, nowHHMM) == 0);
    }
    else if (strcmp(s.type, "one_time") == 0 && !s.triggered)
    {
      // triggerAt is ISO-8601 like "2026-02-27T08:00:00.000Z"
      // Extract date (chars 0-9) and time HH:MM (chars 11-15) from the T-split
      char schedDate[11] = {};
      char schedHHMM[6]  = {};
      strncpy(schedDate, s.triggerAt, 10);
      schedDate[10] = '\0';

      const char *tPtr = strchr(s.triggerAt, 'T');
      if (tPtr && strlen(tPtr) >= 6)
      {
        strncpy(schedHHMM, tPtr + 1, 5);
        schedHHMM[5] = '\0';
        fire = (strcmp(schedDate, nowDate) == 0 && strcmp(schedHHMM, nowHHMM) == 0);
      }
    }

    if (fire)
    {
      bool turnOn = (strcmp(s.action, "on") == 0);
      Serial.printf("[Schedule] Firing → socket%d %s\n", s.socketNum, s.action);
      setSocket(s.socketNum - 1, turnOn);

      if (strcmp(s.type, "one_time") == 0)
      {
        s.triggered = true;   // won't fire again this boot
      }
    }
  }
}

// ----------------------------------------------------------
// SETUP
// ----------------------------------------------------------
void setup()
{
  Serial.begin(115200);
  Serial.printf("\n[Boot] Device ID: %s\n", deviceId);

  // Init GPIOs — all relays OFF (HIGH = inactive for active-low relays)
  for (int i = 0; i < SOCKET_COUNT; i++)
  {
    pinMode(socketPins[i], OUTPUT);
    digitalWrite(socketPins[i], HIGH);
  }

  WiFi.mode(WIFI_STA);
  while (!connectBestKnownWiFi())
  {
    Serial.println("[WiFi] Retrying known-network selection...");
    delay(2000);
  }

  // Sync NTP time
  configTime(UTC_OFFSET_SEC, 0, "pool.ntp.org", "time.nist.gov");
  Serial.println("[NTP] Sync started...");

  // Restore relay states from NVS (do this AFTER GPIO init, BEFORE MQTT connects)
  loadRelayStates();

  // Restore schedules from NVS
  String savedSchedules = loadSchedulesFromNVS();
  parseSchedules(savedSchedules);

  // MQTT setup
  espClient.setInsecure();                     // TLS without cert verification
  client.setServer(mqtt_host, MQTT_PORT);
  client.setCallback(callback);
  client.setBufferSize(4096);                  // larger buffer for schedule JSON
  client.setKeepAlive(60);                     // 60 s keepalive → broker tolerates 90 s of silence
}

// ----------------------------------------------------------
// LOOP
// ----------------------------------------------------------
void loop()
{
  if (WiFi.status() != WL_CONNECTED)
  {
    unsigned long now = millis();
    if (now - wifiReconnectLastAttempt >= WIFI_RECONNECT_INTERVAL_MS)
    {
      Serial.println("[WiFi] Disconnected. Attempting reconnect...");
      client.disconnect();
      wifiReconnectLastAttempt = now;
      connectBestKnownWiFi();   // one attempt; if it fails we retry next gate window
    }
    return;   // skip MQTT work until WiFi is back
  }

  reconnect();   // non-blocking — returns immediately if not yet time to retry
  client.loop();

  unsigned long now = millis();
  if (now - lastScheduleCheck >= SCHEDULE_CHECK_INTERVAL_MS)
  {
    lastScheduleCheck = now;
    checkSchedules();
  }
}
