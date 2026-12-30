#include <WiFi.h>
#include <PubSubClient.h>
#include "DHT.h"
#include <ESPmDNS.h>
#include "secrets.h"
#include <NetworkClientSecure.h>
#include <time.h>

// ---- Network settings (fill in) ----
// const char* WIFI_SSID = "BabaMamaUMobile 2.4G";
// const char* WIFI_SSID = "BabaMamaUMobile 5G"; esp32 cant connect to a 5Ghz band
// const char* WIFI_PASS = "B@m@.mobile!";
// const char* WIFI_SSID = "UniKL MIIT 2026";

// WIFI_SSID, WIFI_PASS, MQTT_USER and MQTT_PASS now in secrets.h

// const char* WIFI_PASS = "uniklmiit";
// const char* WIFI_SSID = "kerupuk";
// const char* WIFI_PASS = "12345678";
const char* MQTT_HOST = "gw-serverroom"; //ever changing, check ip on server each time, no need ip anymore connect via name
const int   MQTT_PORT = 8883;
const char* DEVICE_ID = "sensor01";
// added credential on node red
// const char* MQTT_USER = "sensor01";
// const char* MQTT_PASS = "iot1234";

// ---- Pins ----
const int RED_LED = 25, YELLOW_LED = 33, BLUE_LED = 26;
const int BUZZER = 32, REED = 27, DHTPIN = 14;
DHT dht(DHTPIN, DHT22);

// ---- Buzzer ----
const int BUZ_FREQ = 2000;
const int BUZ_DUTY = 20;

// ---- Thresholds ----
// const float TEMP_WARN = 33.0, TEMP_DANGER = 34.0;
const float TEMP_WARN = 33.0, TEMP_DANGER = 34.0;
const float HUM_LOW = 50.0, HUM_HIGH = 88.0;
const float HYST_T = 0.5, HYST_H = 2.0;

// ---- Timing ----
const unsigned long WARN_LED_PERIOD = 500,  WARN_LED_ON = 250;
const unsigned long WARN_BUZ_PERIOD = 1000, WARN_BUZ_ON = 500;
const unsigned long DANGER_LED_PERIOD = 500, DANGER_LED_ON = 250;
const unsigned long DANGER_BUZ_PERIOD = 500, DANGER_BUZ_ON = 250;
const unsigned long FAULT_PERIOD = 500;
const unsigned long DHT_INTERVAL = 2000, DOOR_INTERVAL = 20;
const unsigned long TELEMETRY_INTERVAL = 5000;
const unsigned long WIFI_RETRY = 10000, MQTT_RETRY = 5000;

// ---- Topics ----
const char* T_TELEMETRY = "serverroom/telemetry";
const char* T_DOOR      = "serverroom/door";
const char* T_STATUS    = "serverroom/status";

NetworkClientSecure tlsClient;
PubSubClient mqtt(tlsClient);

float lastTemp = NAN, lastHum = NAN;
int failCount = 0;
bool warnTemp = false, dangerTemp = false, humHigh = false, humLow = false;
String doorStable = "CLOSED", prevDoor = "CLOSED", prevStatus = "";
int doorCandidate = LOW, doorCount = 0;
bool buzzerOn = false;
unsigned long lastDht = 0, lastDoor = 0, lastPrint = 0;
unsigned long lastTelemetry = 0, lastWifiTry = 0, lastMqttTry = 0;

void readDoor() {
  int raw = digitalRead(REED);
  if (raw == doorCandidate) { if (doorCount < 5) doorCount++; }
  else { doorCandidate = raw; doorCount = 1; }
  if (doorCount >= 5) doorStable = (doorCandidate == LOW) ? "CLOSED" : "OPEN";
}

void updateFlags() {
  dangerTemp = dangerTemp ? (lastTemp > TEMP_DANGER - HYST_T) : (lastTemp >= TEMP_DANGER);
  warnTemp   = warnTemp   ? (lastTemp > TEMP_WARN - HYST_T)   : (lastTemp >= TEMP_WARN);
  humHigh    = humHigh    ? (lastHum > HUM_HIGH - HYST_H)     : (lastHum >= HUM_HIGH);
  humLow     = humLow     ? (lastHum < HUM_LOW + HYST_H)      : (lastHum <= HUM_LOW);
}

void readDht() {
  float h = dht.readHumidity();
  float t = dht.readTemperature();
  if (isnan(h) || isnan(t)) { failCount++; }
  else { failCount = 0; lastTemp = t; lastHum = h; updateFlags(); }
}

String computeStatus() {
  if (failCount >= 3) return "SENSOR_FAULT";
  if (isnan(lastTemp)) return "STARTING";
  if (dangerTemp) return "DANGER";
  if (warnTemp || humHigh || humLow || doorStable == "OPEN") return "WARNING";
  return "NORMAL";
}

// ---- MQTT publishing ----
void publishStatus(const String& status) {
  char buf[128];
  snprintf(buf, sizeof(buf),
    "{\"device_id\":\"%s\",\"online\":true,\"device_status\":\"%s\"}",
    DEVICE_ID, status.c_str());
  mqtt.publish(T_STATUS, buf, true);          // retained
}

void publishDoor() {
  char buf[96];
  snprintf(buf, sizeof(buf),
    "{\"device_id\":\"%s\",\"door_state\":\"%s\"}", DEVICE_ID, doorStable.c_str());
  mqtt.publish(T_DOOR, buf);
}

void publishTelemetry(const String& status) {
  char buf[256];
  bool valid = (failCount < 3) && !isnan(lastTemp) && !isnan(lastHum);
  if (valid) {
    snprintf(buf, sizeof(buf),
      "{\"device_id\":\"%s\",\"temperature_c\":%.1f,\"humidity_pct\":%.1f,"
      "\"door_state\":\"%s\",\"device_status\":\"%s\"}",
      DEVICE_ID, lastTemp, lastHum, doorStable.c_str(), status.c_str());
  } else {
    snprintf(buf, sizeof(buf),
      "{\"device_id\":\"%s\",\"temperature_c\":null,\"humidity_pct\":null,"
      "\"door_state\":\"%s\",\"device_status\":\"%s\"}",
      DEVICE_ID, doorStable.c_str(), status.c_str());
  }
  mqtt.publish(T_TELEMETRY, buf);
}

// ---- Connection handling (non-blocking retries) ----
void handleConnections(unsigned long now, const String& status) {
  if (WiFi.status() != WL_CONNECTED) {
    if (now - lastWifiTry >= WIFI_RETRY || lastWifiTry == 0) {
      lastWifiTry = now ? now : 1;
      Serial.println("WiFi: connecting...");
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASS);
    }
    return;
  }
  if (!mqtt.connected()) {
    if (now - lastMqttTry >= MQTT_RETRY || lastMqttTry == 0) {
      lastMqttTry = now ? now : 1;
      Serial.println("MQTT: connecting...");
      String will = String("{\"device_id\":\"") + DEVICE_ID + "\",\"online\":false}";
    if (connectSecure() && mqtt.connect(DEVICE_ID, T_STATUS, 1, true, will.c_str())) {
      Serial.println("MQTT: connected");
      publishStatus(status);
      prevStatus = status;
      } else {
        Serial.print("MQTT: failed, rc=");
        Serial.println(mqtt.state());
      }
    }
  }
}

bool connectSecure() {
  static bool mdnsStarted = false, ntpStarted = false;
  if (WiFi.status() != WL_CONNECTED) return false;

  if (!ntpStarted) { configTime(0, 0, "pool.ntp.org", "time.google.com"); ntpStarted = true; }
  if (time(nullptr) < 1700000000) { Serial.println("Waiting for NTP time"); return false; }

  if (!mdnsStarted) mdnsStarted = MDNS.begin(DEVICE_ID);
  if (!mdnsStarted) return false;

  IPAddress ip = MDNS.queryHost(MQTT_HOST, 1000);
  if (ip.toString() == "0.0.0.0") { Serial.println("Broker name not found"); return false; }
  Serial.print("Broker found at "); Serial.println(ip);

  tlsClient.stop();
  if (!tlsClient.connect(ip, MQTT_PORT, MQTT_HOST, CA_CERT, CLIENT_CERT, CLIENT_KEY)) {
  // if (!tlsClient.connect(ip, MQTT_PORT, "wrong-name", CA_CERT, CLIENT_CERT, CLIENT_KEY)) {    //test connect MQTT_HOST with "wrong-name"
    char err[100];
    tlsClient.lastError(err, sizeof(err));
    Serial.print("TLS failed: "); Serial.println(err);
    return false;
  }
  mqtt.setServer(ip, MQTT_PORT);
  return true;
}

void setup() {
  Serial.begin(115200);
  pinMode(RED_LED, OUTPUT); pinMode(YELLOW_LED, OUTPUT); pinMode(BLUE_LED, OUTPUT);
  pinMode(REED, INPUT);
  ledcAttach(BUZZER, BUZ_FREQ, 8);
  ledcWrite(BUZZER, 0);
  dht.begin();
  WiFi.mode(WIFI_STA);
  mqtt.setBufferSize(512);
  tlsClient.setHandshakeTimeout(10);
}

void loop() {
  unsigned long now = millis();
  if (now - lastDoor >= DOOR_INTERVAL) { lastDoor = now; readDoor(); }
  if (now - lastDht >= DHT_INTERVAL)   { lastDht = now;  readDht(); }

  String status = computeStatus();

  // ---- Local indicators (unchanged) ----
  bool warnLedPulse   = (now % WARN_LED_PERIOD) < WARN_LED_ON;
  bool dangerLedPulse = (now % DANGER_LED_PERIOD) < DANGER_LED_ON;
  bool faultBlink     = (now % FAULT_PERIOD) < (FAULT_PERIOD / 2);

  digitalWrite(BLUE_LED, doorStable == "CLOSED");
  digitalWrite(YELLOW_LED, status == "WARNING" && warnLedPulse);
  if (status == "DANGER")            digitalWrite(RED_LED, dangerLedPulse);
  else if (status == "SENSOR_FAULT") digitalWrite(RED_LED, faultBlink);
  else                               digitalWrite(RED_LED, LOW);

  bool wantBuzzer = false;
  if (status == "WARNING")     wantBuzzer = (now % WARN_BUZ_PERIOD) < WARN_BUZ_ON;
  else if (status == "DANGER") wantBuzzer = (now % DANGER_BUZ_PERIOD) < DANGER_BUZ_ON;
  if (wantBuzzer != buzzerOn) {
    buzzerOn = wantBuzzer;
    ledcWrite(BUZZER, buzzerOn ? BUZ_DUTY : 0);
  }

  // ---- Network ----
  handleConnections(now, status);
  if (mqtt.connected()) {
    mqtt.loop();
    if (doorStable != prevDoor) { publishDoor(); }
    if (status != prevStatus)   { publishStatus(status); prevStatus = status; }
    if (now - lastTelemetry >= TELEMETRY_INTERVAL) {
      lastTelemetry = now;
      publishTelemetry(status);
    }
  }
  prevDoor = doorStable;

  if (now - lastPrint >= 2000) {
    lastPrint = now;
    Serial.print("status="); Serial.print(status);
    Serial.print(" door="); Serial.print(doorStable);
    Serial.print(" temp="); Serial.print(lastTemp);
    Serial.print(" hum="); Serial.print(lastHum);
    Serial.print(" wifi="); Serial.print(WiFi.status() == WL_CONNECTED);
    Serial.print(" mqtt="); Serial.println(mqtt.connected());
  }
}