// ============================================================
//  AnimalCam.ino — ESP32-CAM Animal Detection Node
//
//  Hardware : ESP32-CAM (AI-Thinker) + HC-SR04 Ultrasonic
//  Wiring   :
//    HC-SR04 TRIG → GPIO 14
//    HC-SR04 ECHO → GPIO 13
//    HC-SR04 VCC  → 5V (or 3.3V if sensor supports it)
//    HC-SR04 GND  → GND
//
//  Flow:
//    1. Ultrasonic reads distance every 1 second
//    2. If distance <= DETECT_CM → capture JPEG into RAM buffer
//    3. Laptop polls /status (JSON) every 1-2s
//    4. When triggered=true → laptop fetches /capture.jpg
//    5. Laptop pushes image + sensor data to Supabase
//    6. /capture.jpg automatically clears the triggered flag
//
//  Endpoints:
//    GET /status       → {"triggered":true,"distance":12,"detection_count":5,"rssi":-65}
//    GET /capture.jpg  → JPEG bytes (clears triggered flag on fetch)
//    GET /cam-hi.jpg   → live JPEG (800x600)
//    GET /cam-lo.jpg   → live JPEG (320x240)
// ============================================================

#include <WebServer.h>
#include <WiFi.h>
#include <esp32cam.h>

// ── WiFi ─────────────────────────────────────────────────────
const char* WIFI_SSID = "S Balaji";
const char* WIFI_PASS = "2127230701019";

// ── Ultrasonic Pins ───────────────────────────────────────────
#define TRIG_PIN   14
#define ECHO_PIN   13

// ── Detection Threshold ───────────────────────────────────────
#define DETECT_CM  15      // Animal within 15cm triggers capture

// ── Intervals ─────────────────────────────────────────────────
#define ULTRASONIC_MS  1000   // Read distance every 1 second
#define COOLDOWN_MS    5000   // Min time between captures (avoid spam)

// ── Camera Resolutions ────────────────────────────────────────
static auto loRes = esp32cam::Resolution::find(320, 240);
static auto hiRes = esp32cam::Resolution::find(800, 600);

// ── HTTP Server ───────────────────────────────────────────────
WebServer server(80);

// ── State ─────────────────────────────────────────────────────
const int LED_PIN = 4;       // Flash LED (AI-Thinker)

bool     triggered       = false;
int      lastDistance    = 999;
int      detectionCount  = 0;
int      wifiRssi        = 0;

unsigned long lastUltrasonicMs = 0;
unsigned long lastCaptureMs    = 0;
bool          capturing        = false;   // guard against reentrant capture

// ── Capture Buffer (heap) ─────────────────────────────────────
uint8_t* capBuf = nullptr;
size_t   capLen = 0;

// ─────────────────────────────────────────────────────────────
void captureToBuffer() {
  if (capturing) return;
  capturing = true;

  // Ensure we're in hi-res for the triggered capture (disabled dynamic switching)
  // esp32cam::Camera.changeResolution(hiRes);

  auto frame = esp32cam::capture();
  if (frame == nullptr) {
    Serial.println("[Capture] FAILED — frame is null");
    capturing = false;
    return;
  }

  // Free previous buffer
  if (capBuf) { free(capBuf); capBuf = nullptr; capLen = 0; }

  capLen = frame->size();
  capBuf = (uint8_t*)malloc(capLen);
  if (capBuf) {
    memcpy(capBuf, frame->data(), capLen);
    triggered = true;
    Serial.printf("[Capture] OK — %zu bytes\n", capLen);
  } else {
    Serial.println("[Capture] malloc FAILED");
    capLen = 0;
  }

  capturing = false;
}

// ─────────────────────────────────────────────────────────────
//  GET /status
//  Returns JSON: triggered, distance, detection_count, rssi
// ─────────────────────────────────────────────────────────────
void handleStatus() {
  String json  = "{";
  json += "\"triggered\":"       + String(triggered ? "true" : "false") + ",";
  json += "\"distance\":"        + String(lastDistance) + ",";
  json += "\"detection_count\":" + String(detectionCount) + ",";
  json += "\"rssi\":"            + String(wifiRssi);
  json += "}";
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", json);
}

// ─────────────────────────────────────────────────────────────
//  GET /capture.jpg
//  Returns the latest triggered JPEG and clears the flag.
//  Returns 404 if no capture is ready yet.
// ─────────────────────────────────────────────────────────────
void handleCaptureJpg() {
  if (!capBuf || capLen == 0) {
    server.send(404, "text/plain", "No capture ready\n");
    return;
  }
  triggered = false;   // Clear flag — laptop got the image
  server.setContentLength(capLen);
  server.send(200, "image/jpeg");
  WiFiClient client = server.client();
  client.write(capBuf, capLen);
  Serial.println("[Serve] /capture.jpg sent to laptop — flag cleared");
}

// ─────────────────────────────────────────────────────────────
//  GET /cam-hi.jpg  /  GET /cam-lo.jpg  — live snapshots
// ─────────────────────────────────────────────────────────────
void serveCurrentJpg() {
  auto frame = esp32cam::capture();
  if (frame == nullptr) {
    server.send(503, "text/plain", "Capture failed\n");
    return;
  }
  server.setContentLength(frame->size());
  server.send(200, "image/jpeg");
  WiFiClient client = server.client();
  frame->writeTo(client);
}

void handleJpgLo() {
  // Disabled dynamic switching due to hardware bugs. Serves current res.
  serveCurrentJpg();
}
void handleJpgHi() {
  // Disabled dynamic switching due to hardware bugs. Serves current res.
  serveCurrentJpg();
}

void handleStream() {
  WiFiClient client = server.client();
  auto res = esp32cam::Camera.streamMjpeg(client);
  if (!res) {
    Serial.println("[Stream] Failed");
  } else {
    Serial.println("[Stream] Client disconnected");
  }
}

// ─────────────────────────────────────────────────────────────
//  GET /  — simple info page
// ─────────────────────────────────────────────────────────────
void handleRoot() {
  String html = "<!doctype html><title>AnimalCam</title>";
  html += "<h2>ESP32-CAM Animal Detection</h2><ul>";
  html += "<li><a href='/status'>/status</a> — sensor state (JSON)</li>";
  html += "<li><a href='/capture.jpg'>/capture.jpg</a> — latest triggered capture</li>";
  html += "<li><a href='/cam-hi.jpg'>/cam-hi.jpg</a> — live hi-res snapshot</li>";
  html += "<li><a href='/cam-lo.jpg'>/cam-lo.jpg</a> — live lo-res snapshot</li>";
  html += "<li><a href='/stream'>/stream</a> — live MJPEG stream</li>";
  html += "</ul>";
  html += "<p>Detections: " + String(detectionCount) + "</p>";
  html += "<p>Last distance: " + String(lastDistance) + " cm</p>";
  server.send(200, "text/html", html);
}

// ─────────────────────────────────────────────────────────────
//  setup()
// ─────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  Serial.println("\n===== AnimalCam v1 =====");

  // LED
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  // Ultrasonic pins
  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  digitalWrite(TRIG_PIN, LOW);

  // Camera init
  {
    using namespace esp32cam;
    Config cfg;
    cfg.setPins(pins::AiThinker);
    cfg.setResolution(hiRes); // Boot directly into hiRes to avoid dynamic switching bugs
    cfg.setBufferCount(1);    // Keep buffer count 1 to prevent DMA overflow
    cfg.setJpeg(70);
    bool ok = Camera.begin(cfg);
    Serial.println(ok ? "[Camera] OK" : "[Camera] FAIL — check wiring");
    if (!ok) {
      // Blink fast forever to signal camera failure
      while (true) {
        digitalWrite(LED_PIN, HIGH); delay(100);
        digitalWrite(LED_PIN, LOW);  delay(100);
      }
    }
  }

  // WiFi
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("[WiFi] Connecting");
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(500); Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    wifiRssi = WiFi.RSSI();
    Serial.println("\n[WiFi] Connected!");
    Serial.println("[WiFi] IP: http://" + WiFi.localIP().toString() + "/");
    Serial.println("       Status: http://" + WiFi.localIP().toString() + "/status");
    // 3 slow blinks = ready
    for (int i = 0; i < 3; i++) {
      digitalWrite(LED_PIN, HIGH); delay(300);
      digitalWrite(LED_PIN, LOW);  delay(300);
    }
  } else {
    Serial.println("\n[WiFi] FAILED — check SSID/password");
  }

  // HTTP routes
  server.on("/",            HTTP_GET, handleRoot);
  server.on("/status",      HTTP_GET, handleStatus);
  server.on("/capture.jpg", HTTP_GET, handleCaptureJpg);
  server.on("/cam-lo.jpg",  HTTP_GET, handleJpgLo);
  server.on("/cam-hi.jpg",  HTTP_GET, handleJpgHi);
  server.on("/stream",      HTTP_GET, handleStream);
  server.begin();
  Serial.println("[Server] Started on port 80");
}

// ─────────────────────────────────────────────────────────────
//  loop()
// ─────────────────────────────────────────────────────────────
void loop() {
  // Handle HTTP clients first (non-blocking)
  server.handleClient();

  // WiFi watchdog
  if (WiFi.status() != WL_CONNECTED) {
    static unsigned long lastReconnect = 0;
    if (millis() - lastReconnect > 15000) {
      lastReconnect = millis();
      Serial.println("[WiFi] Reconnecting...");
      WiFi.reconnect();
    }
  } else {
    // Update RSSI periodically
    static unsigned long lastRssi = 0;
    if (millis() - lastRssi > 10000) {
      lastRssi = millis();
      wifiRssi = WiFi.RSSI();
    }
  }

  // ── Ultrasonic Reading (every ULTRASONIC_MS) ──────────────
  if (millis() - lastUltrasonicMs >= ULTRASONIC_MS && !capturing) {
    lastUltrasonicMs = millis();

    // Pulse TRIG
    digitalWrite(TRIG_PIN, LOW);
    delayMicroseconds(2);
    digitalWrite(TRIG_PIN, HIGH);
    delayMicroseconds(10);
    digitalWrite(TRIG_PIN, LOW);

    // Measure ECHO (30ms timeout = ~5m max range)
    long duration = pulseIn(ECHO_PIN, HIGH, 30000);
    int  distance = (duration > 0) ? (int)(duration * 0.034 / 2) : 999;
    lastDistance  = distance;

    Serial.printf("[Ultrasonic] %d cm\n", distance);

    if (distance > 0 && distance <= DETECT_CM) {
      // ── TRIGGER ──────────────────────────────────────────
      bool cooldownOk = (millis() - lastCaptureMs >= COOLDOWN_MS);

      if (cooldownOk) {
        lastCaptureMs = millis();
        detectionCount++;
        Serial.printf("[TRIGGER] Animal detected! Count #%d\n", detectionCount);

        // Flash LED
        digitalWrite(LED_PIN, HIGH);

        // Capture photo into buffer
        captureToBuffer();

        digitalWrite(LED_PIN, LOW);
      } else {
        Serial.println("[TRIGGER] In cooldown — skipping duplicate capture");
      }
    }
  }
}
