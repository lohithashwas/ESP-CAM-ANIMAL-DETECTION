// ============================================================
//  ESP32 — Animal Detection Node v1
//
//  Hardware: ESP32 + PIR Sensor + LED
//
//  Flow:
//   1. ESP32 reads PIR every loop
//   2. Sends status to Supabase (sensor_readings) every 10s
//   3. On PIR trigger → writes a capture_request to Supabase
//   4. ESP-CAM polls capture_requests and takes the photo
//   5. Website shows popup when new photo is available
//
//  NO LoRa — direct WiFi to Supabase only.
// ============================================================

#include <WiFi.h>
#include <WiFiUdp.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>

// ── Pin Definitions ──────────────────────────────────────────
#define TRIG_PIN      14    // Ultrasonic TRIG → GPIO14
#define ECHO_PIN      12    // Ultrasonic ECHO → GPIO12
#define GREEN_LED_PIN 27    // No Trigger LED (Green) → GPIO27
#define RED_LED_PIN   26    // Trigger LED (Red) → GPIO26

// ── WiFi ─────────────────────────────────────────────────────
const char* WIFI_SSID     = "S Balaji";
const char* WIFI_PASSWORD = "2127230701019";

// ── Firebase ──────────────────────────────────────────────────
const char* FB_BASE   = "https://animal-detection-9c3f0-default-rtdb.asia-southeast1.firebasedatabase.app";
const char* FB_SECRET = "J5cvTqGXX6DwupHDuczOME3qD7oZqol8nM7kfjLf";

// ── Intervals ────────────────────────────────────────────────
#define READING_INTERVAL_MS  3000    // Read distance every 3 seconds

// ── UDP Settings ─────────────────────────────────────────────
#define UDP_PORT 4210
WiFiUDP udp;

// ── State ─────────────────────────────────────────────────────
unsigned long lastReadingTime = 0;
bool          wifiConnected   = false;
int           detectionCount  = 0;

// ─────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n===== ESP32 Animal Detection v1 =====");

  // Pin setup
  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  pinMode(GREEN_LED_PIN, OUTPUT);
  pinMode(RED_LED_PIN, OUTPUT);
  digitalWrite(GREEN_LED_PIN, LOW);
  digitalWrite(RED_LED_PIN, LOW);

  // Connect WiFi
  Serial.print("[WiFi] Connecting to ");
  Serial.print(WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(500);
    Serial.print(".");
  }

  wifiConnected = (WiFi.status() == WL_CONNECTED);
  if (wifiConnected) {
    Serial.println("\n[WiFi] Connected — IP: " + WiFi.localIP().toString());
    udp.begin(UDP_PORT);
  } else {
    Serial.println("\n[WiFi] FAILED — will retry in loop");
  }

  // Startup blink: 3 fast blinks = ready
  for (int i = 0; i < 3; i++) {
    digitalWrite(GREEN_LED_PIN, HIGH); delay(120);
    digitalWrite(GREEN_LED_PIN, LOW);  delay(120);
  }

  Serial.println("===== Ready =====\n");
}

// ─────────────────────────────────────────────────────────────
void loop() {
  // WiFi watchdog — reconnect if dropped
  if (WiFi.status() != WL_CONNECTED) {
    wifiConnected = false;
    static unsigned long lastReconnect = 0;
    if (millis() - lastReconnect > 15000) {
      lastReconnect = millis();
      Serial.println("[WiFi] Reconnecting...");
      WiFi.reconnect();
      delay(5000);
      wifiConnected = (WiFi.status() == WL_CONNECTED);
      if (wifiConnected) Serial.println("[WiFi] Reconnected!");
    }
  } else {
    wifiConnected = true;
  }

  // ── Periodic Distance Reading ──────────────────────────────
  if (millis() - lastReadingTime >= READING_INTERVAL_MS) {
    lastReadingTime = millis();

    // Trigger ultrasonic sensor
    digitalWrite(TRIG_PIN, LOW);
    delayMicroseconds(2);
    digitalWrite(TRIG_PIN, HIGH);
    delayMicroseconds(10);
    digitalWrite(TRIG_PIN, LOW);

    // Read echo pulse duration (in microseconds)
    long duration = pulseIn(ECHO_PIN, HIGH, 30000); // 30ms timeout
    
    // Calculate distance (speed of sound is 343 m/s or 0.034 cm/us)
    int distance = 0;
    if (duration > 0) {
      distance = duration * 0.034 / 2;
    } else {
      distance = 999; // Error or out of range
    }

    Serial.println("─────────────────────────────────────────");
    Serial.println("[Sensor] Distance measured: " + String(distance) + " cm");

    if (distance > 0 && distance <= 15) {
      // Trigger condition!
      detectionCount++;
      Serial.println("[Trigger] Animal detected within 15cm! Count: " + String(detectionCount));

      // Update LEDs
      digitalWrite(GREEN_LED_PIN, LOW);
      digitalWrite(RED_LED_PIN, HIGH);

      // INSTANT UDP BROADCAST
      if (wifiConnected) {
        udp.beginPacket(IPAddress(255, 255, 255, 255), UDP_PORT);
        udp.print("CAPTURE");
        udp.endPacket();
        Serial.println("[Trigger] Sent instant UDP broadcast -> 'CAPTURE'");
      }

      // Push detection event to Firebase
      if (wifiConnected) {
        String readingId = pushSensorReading(true);
        if (readingId.length() > 0) {
          Serial.println("[Trigger] Writing capture_request...");
          writeCaptureRequest("alert", readingId);
        }
      } else {
        Serial.println("[Trigger] WiFi not connected — can't push to Firebase");
      }
    } else {
      // No Trigger
      // Update LEDs
      digitalWrite(GREEN_LED_PIN, HIGH);
      digitalWrite(RED_LED_PIN, LOW);

      // Push clear status to Firebase
      if (wifiConnected) {
        pushSensorReading(false);
      }
    }
  }

  delay(100);
}

// ─────────────────────────────────────────────────────────────
//  Push a sensor_reading row to Firebase.
//  Returns the new row id as a String, empty on failure.
// ─────────────────────────────────────────────────────────────
String pushSensorReading(bool motionActive) {
  HTTPClient http;
  String url = String(FB_BASE) + "/sensor_readings.json?auth=" + String(FB_SECRET);
  http.begin(url);
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(10000);

  // We need current epoch time in milliseconds
  // We can just use millis() combined with a fixed start for demo, or a generic placeholder
  // A better approach is to let Firebase auto-timestamp or just pass the ESP's uptime
  
  StaticJsonDocument<256> doc;
  doc["motion_detected"] = motionActive;
  doc["detection_count"] = detectionCount;
  doc["rssi"]            = (int)WiFi.RSSI();
  doc["timestamp"]       = millis(); // Or real NTP time if configured

  String body;
  serializeJson(doc, body);

  int code = http.POST(body);
  String insertedId = "";

  if (code == 200) {
    String resp = http.getString();
    StaticJsonDocument<128> r;
    if (!deserializeJson(r, resp)) {
      insertedId = r["name"].as<String>();
    }
    Serial.println("[Firebase] Reading saved — id: " + insertedId +
                   " | Motion: " + (motionActive ? "YES" : "no") +
                   " | RSSI: " + String(WiFi.RSSI()));
  } else {
    Serial.println("[Firebase] Reading FAILED — HTTP " + String(code));
    Serial.println(http.getString());
    wifiConnected = false;
  }

  http.end();
  return insertedId;
}

// ─────────────────────────────────────────────────────────────
//  Write a capture_request row so the watcher picks it up.
//  Returns the new request id, empty on failure.
// ─────────────────────────────────────────────────────────────
String writeCaptureRequest(String trigger, String readingId) {
  HTTPClient http;
  String url = String(FB_BASE) + "/capture_requests.json?auth=" + String(FB_SECRET);
  http.begin(url);
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(10000);

  StaticJsonDocument<256> doc;
  doc["trigger"] = trigger;
  if (readingId.length() > 0) doc["reading_id"] = readingId;
  doc["status"] = "pending";
  doc["timestamp"] = millis();

  String body;
  serializeJson(doc, body);

  int code = http.POST(body);
  String reqId = "";

  if (code == 200) {
    String resp = http.getString();
    StaticJsonDocument<128> r;
    if (!deserializeJson(r, resp)) {
      reqId = r["name"].as<String>();
    }
    Serial.println("[Firebase] Capture request written — id: " + reqId);
  } else {
    Serial.println("[Firebase] Capture request FAILED — HTTP " + String(code));
  }

  http.end();
  return reqId;
}

