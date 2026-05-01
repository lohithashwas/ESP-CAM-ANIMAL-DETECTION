// ============================================================
//  WifiCam.ino — ESP32-CAM Pure IP Camera Node
//
//  Hardware : ESP32-CAM (AI-Thinker)
//  Wiring   : Just 5V and GND
//
//  Flow:
//    1. Connects to WiFi
//    2. Streams MJPEG on /stream
//    3. Serves hi-res snapshot on /cam-hi.jpg
//
//  NO Ultrasonic sensor code. Extremely lightweight.
// ============================================================

#include <WebServer.h>
#include <WiFi.h>
#include <esp32cam.h>

// ── WiFi ─────────────────────────────────────────────────────
const char* WIFI_SSID = "S Balaji";
const char* WIFI_PASS = "2127230701019";

// ── Camera Resolutions ────────────────────────────────────────
// Using VGA (640x480) prevents the camera from drawing too much power
// and causing a "brownout reboot" during capture!
static auto hiRes = esp32cam::Resolution::find(640, 480);

// ── HTTP Server ───────────────────────────────────────────────
WebServer server(80);

// ── State ─────────────────────────────────────────────────────
const int LED_PIN = 4;       // Flash LED (AI-Thinker)
int wifiRssi = 0;

// ─────────────────────────────────────────────────────────────
void serveCurrentJpg() {
  auto frame = esp32cam::capture();
  if (frame == nullptr) {
    server.send(503, "text/plain", "Capture failed\n");
    return;
  }
  
  // BYPASS Arduino WebServer bugs by sending raw HTTP headers!
  WiFiClient client = server.client();
  client.println("HTTP/1.1 200 OK");
  client.println("Content-Type: image/jpeg");
  client.print("Content-Length: ");
  client.println(frame->size());
  client.println("Connection: keep-alive");
  client.println();
  
  // Write the actual JPEG data
  frame->writeTo(client);
  client.flush();
  // DO NOT call client.stop(). Let the Python Session reuse the socket!
}

void handleJpgHi() {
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
void handleRoot() {
  String html = "<!doctype html><title>WifiCam</title>";
  html += "<h2>ESP32-CAM Pure Camera</h2><ul>";
  html += "<li><a href='/stream'>/stream</a> — Live MJPEG Stream</li>";
  html += "<li><a href='/cam-hi.jpg'>/cam-hi.jpg</a> — Live snapshot</li>";
  html += "</ul>";
  server.send(200, "text/html", html);
}

// ─────────────────────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  Serial.println("\n===== WifiCam (Pure Camera) =====");

  // LED
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);

  // Camera init
  {
    using namespace esp32cam;
    Config cfg;
    cfg.setPins(pins::AiThinker);
    cfg.setResolution(hiRes);
    cfg.setBufferCount(1);    // Back to 1 buffer (stable boot)
    cfg.setJpeg(80);
    bool ok = Camera.begin(cfg);
    Serial.println(ok ? "[Camera] OK" : "[Camera] FAIL — check wiring");
    if (!ok) {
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
  server.on("/cam-hi.jpg",  HTTP_GET, handleJpgHi);
  server.on("/stream",      HTTP_GET, handleStream);
  server.begin();
  Serial.println("[Server] Started on port 80");
}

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
}
