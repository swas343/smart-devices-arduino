#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>

// ----------------------------------------------------------
// CONFIG
// ----------------------------------------------------------
const char *WIFI_SSID = "###";
const char *WIFI_PASS = "###";
const char *MQTT_HOST = "###";
const int MQTT_PORT = 8883; // Secure port for HiveMQ Cloud

// MQTT Authentication
const char *MQTT_USERNAME = "###";
const char *MQTT_PASSWORD = "###";

// Number of sockets you want
#define SOCKET_COUNT 4

// GPIO mapping (change when you connect real relays)
int socketPins[SOCKET_COUNT] = {12, 14, 26, 27};

// Topic base paths
String controlBase = "esp32/extension/control/";
String statusBase = "esp32/extension/status/";
String deviceStatusTopic = "device/status/";

WiFiClientSecure espClient;
PubSubClient client(espClient);

// ----------------------------------------------------------
// HELPERS
// ----------------------------------------------------------
void publishStatus(int socketIndex, bool state)
{
  String topic = statusBase + "socket" + String(socketIndex + 1);
  String payload = state ? "on" : "off";
  client.publish(topic.c_str(), payload.c_str(), false);
  Serial.printf("Published socket status: %s → %s\n", topic.c_str(), payload.c_str());
}

void setSocket(int socketIndex, bool turnOn)
{
  digitalWrite(socketPins[socketIndex], turnOn ? LOW : HIGH);

  // Publish status update
  publishStatus(socketIndex, turnOn);
}

void publishDeviceStatus()
{
  String status = "online";
  if (WiFi.status() != WL_CONNECTED)
  {
    status = "offline";
  }
  else if (!client.connected())
  {
    status = "offline";
  }

  client.publish(deviceStatusTopic.c_str(), status.c_str(), false);
  Serial.printf("Published device status: %s → %s\n", deviceStatusTopic.c_str(), status.c_str());
}

// ----------------------------------------------------------
// MQTT CALLBACK
// ----------------------------------------------------------
void callback(char *topic, byte *payload, unsigned int length)
{
  String msg;
  for (unsigned int i = 0; i < length; i++)
    msg += (char)payload[i];

  Serial.printf("MQTT IN → %s : %s\n", topic, msg.c_str());

  String t = String(topic);

  // Handle device status request
  if (t == deviceStatusTopic + "get")
  {
    publishDeviceStatus();
    return;
  }

  // Handle individual socket status requests
  for (int i = 0; i < SOCKET_COUNT; i++)
  {
    String statusRequestTopic = statusBase + "get/socket" + String(i + 1);
    if (t == statusRequestTopic)
    {
      // Read current socket state and publish it
      bool currentState = digitalRead(socketPins[i]);
      publishStatus(i, !currentState);
      return;
    }
  }

  // Check which socket control was targeted
  for (int i = 0; i < SOCKET_COUNT; i++)
  {
    String expectedTopic = controlBase + "socket" + String(i + 1);

    if (t == expectedTopic)
    {
      if (msg == "ON")
        setSocket(i, true);
      if (msg == "OFF")
        setSocket(i, false);
    }
  }
}

// ----------------------------------------------------------
// ENSURE MQTT CONNECTION
// ----------------------------------------------------------
void reconnect()
{
  while (!client.connected())
  {
    Serial.println("Connecting to MQTT...");

    if (client.connect("ESP32_SMART_EXTENSION", MQTT_USERNAME, MQTT_PASSWORD))
    {
      Serial.println("MQTT connected!");

      // Publish online status
      client.publish(deviceStatusTopic.c_str(), "online", false);
      Serial.println("Published online status");

      // Publish initial socket statuses
      for (int i = 0; i < SOCKET_COUNT; i++)
      {
        bool currentState = digitalRead(socketPins[i]);
        publishStatus(i, !currentState);
      }

      // Subscribe to all socket control topics
      for (int i = 0; i < SOCKET_COUNT; i++)
      {
        String subTopic = controlBase + "socket" + String(i + 1);
        client.subscribe(subTopic.c_str());
        Serial.printf("Subscribed → %s\n", subTopic.c_str());

        // Subscribe to status request topics
        String statusRequestTopic = statusBase + "get/socket" + String(i + 1);
        client.subscribe(statusRequestTopic.c_str());
        Serial.printf("Subscribed → %s\n", statusRequestTopic.c_str());
      }

      // Subscribe to device status request topic
      client.subscribe("device/status/get");
      Serial.println("Subscribed → device/status/get");
    }
    else
    {
      Serial.print("MQTT failed, rc=");
      Serial.print(client.state());
      Serial.println(" retrying in 2 seconds");
      delay(2000);
    }
  }
}

// ----------------------------------------------------------
// SETUP
// ----------------------------------------------------------
void setup()
{
  Serial.begin(115200);

  // Init GPIOs
  for (int i = 0; i < SOCKET_COUNT; i++)
  {
    pinMode(socketPins[i], OUTPUT);
    digitalWrite(socketPins[i], HIGH); // all sockets OFF
  }

  // WiFi connect
  Serial.printf("Connecting to WiFi %s...\n", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  while (WiFi.status() != WL_CONNECTED)
  {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWiFi connected!");

  // MQTT setup - Configure SSL
  espClient.setInsecure(); // Skip SSL certificate verification (for testing only)
  client.setServer(MQTT_HOST, MQTT_PORT);
  client.setCallback(callback);
}

// ----------------------------------------------------------
// LOOP
// ----------------------------------------------------------
void loop()
{
  if (!client.connected())
  {
    reconnect();
  }
  client.loop();
}
