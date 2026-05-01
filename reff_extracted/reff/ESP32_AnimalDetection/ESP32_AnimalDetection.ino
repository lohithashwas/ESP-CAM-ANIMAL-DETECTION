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

// ── Supabase ─────────────────────────────────────────────────
const char* SB_BASE   = "https://cdcwteyyvtenviboyemx.supabase.co";
const char* SB_APIKEY = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJzdXBhYmFzZSIsInJlZiI6ImNkY3d0ZXl5dnRlbnZpYm95ZW14Iiwicm9sZSI6ImFub24iLCJpYXQiOjE3Nzc0Mzc2OTEsImV4cCI6MjA5MzAxMzY5MX0.AnHOWEdUB6vs8ITFrYZFiY2d9QS8HeBG2d3waa65J70";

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

      // Push detection event to Supabase
      if (wifiConnected) {
        long readingId = pushSensorReading(true);
        if (readingId > 0) {
          Serial.println("[Trigger] Writing capture_request...");
          writeCaptureRequest("alert", readingId);
        }
      } else {
        Serial.println("[Trigger] WiFi not connected — can't push to Supabase");
      }
    } else {
      // No Trigger
      // Update LEDs
      digitalWrite(GREEN_LED_PIN, HIGH);
      digitalWrite(RED_LED_PIN, LOW);

      // Push clear status to Supabase
      if (wifiConnected) {
        pushSensorReading(false);
      }
    }
  }

  delay(100);
}

// ─────────────────────────────────────────────────────────────
//  Push a sensor_reading row to Supabase.
//  Returns the new row id, -1 on failure.
// ─────────────────────────────────────────────────────────────
long pushSensorReading(bool motionActive) {
  HTTPClient http;
  http.begin(String(SB_BASE) + "/rest/v1/sensor_readings");
  http.addHeader("Content-Type",  "application/json");
  http.addHeader("apikey",        SB_APIKEY);
  http.addHeader("Authorization", "Bearer " + String(SB_APIKEY));
  http.addHeader("Prefer",        "return=representation");
  http.setTimeout(10000);

  // motion_detected maps to existing motion_detected column
  // detection_count: cumulative count stored in packet_id column (reusing schema)
  StaticJsonDocument<128> doc;
  doc["motion_detected"]  = motionActive;
  doc["detection_count"]  = detectionCount;
  doc["rssi"]             = (int)WiFi.RSSI();

  String body;
  serializeJson(doc, body);

  int  code      = http.POST(body);
  long insertedId = -1;

  if (code == 201) {
    String resp = http.getString();
    if (resp.length() > 2) {
      StaticJsonDocument<256> r;
      if (!deserializeJson(r, resp) && r.is<JsonArray>() && r.size() > 0) {
        insertedId = r[0]["id"].as<long>();
      }
    }
    Serial.println("[Supabase] Reading saved — id: " + String(insertedId) +
                   " | Motion: " + (motionActive ? "YES" : "no") +
                   " | RSSI: " + String(WiFi.RSSI()));
  } else {
    Serial.println("[Supabase] Reading FAILED — HTTP " + String(code));
    Serial.println(http.getString().substring(0, 120));
    wifiConnected = false;
  }

  http.end();
  return insertedId;
}

// ─────────────────────────────────────────────────────────────
//  Write a capture_request row so the ESP-CAM picks it up.
//  Returns the new request id, -1 on failure.
// ─────────────────────────────────────────────────────────────
long writeCaptureRequest(String trigger, long readingId) {
  HTTPClient http;
  http.begin(String(SB_BASE) + "/rest/v1/capture_requests");
  http.addHeader("Content-Type",  "application/json");
  http.addHeader("apikey",        SB_APIKEY);
  http.addHeader("Authorization", "Bearer " + String(SB_APIKEY));
  http.addHeader("Prefer",        "return=representation");
  http.setTimeout(10000);

  String body = "{\"trigger\":\"" + trigger + "\"";
  if (readingId > 0) body += ",\"reading_id\":" + String(readingId);
  body += ",\"status\":\"pending\"}";

  int  code  = http.POST(body);
  long reqId = -1;

  if (code == 201) {
    String resp = http.getString();
    int pos = resp.indexOf("\"id\":");
    if (pos >= 0) {
      reqId = resp.substring(pos + 5, resp.indexOf(',', pos)).toInt();
    }
    Serial.println("[Supabase] Capture request written — id: " + String(reqId));
  } else {
    Serial.println("[Supabase] Capture request FAILED — HTTP " + String(code));
  }

  http.end();
  return reqId;
}
