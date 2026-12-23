#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>

// 1. ESP32 Hotspot credentials (password must be at least 8 characters)
const char* apSSID = "WaterDispenser";
const char* apPass = "12345678";

const byte DNS_PORT = 53;
DNSServer dnsServer;
WebServer server(80);

// Pin definitions
const int ledPin = 2;          // Built-in blue LED
const int relayPin = 26;       // HW-482 Relay 'S' pin
const int flowSensorPin = 27;  // YF-S401 Yellow signal pin

// Calibration: YF-S401 outputs ~5880 pulses per 1000 mL (1 Liter)
const float PULSES_PER_LITER = 5880.0;

volatile unsigned long pulseCount = 0;
volatile int64_t lastPulseTimeUs = 0;
const int64_t MIN_PULSE_INTERVAL_US = 800; // Ignores EMI spikes faster than 1250 Hz

unsigned long lastPulses = 0;

bool ledState = false;
bool pumpState = false;
bool autoDispensing = false;
float targetMilliLitres = 0.0;

float flowRateLPM = 0.0;
float totalMilliLitres = 0.0;
unsigned long oldTime = 0;

// Interrupt Service Routine (ISR) with EMI noise filter
void IRAM_ATTR pulseCounter() {
  int64_t now = esp_timer_get_time();
  if (now - lastPulseTimeUs >= MIN_PULSE_INTERVAL_US) {
    pulseCount++;
    lastPulseTimeUs = now;
  }
}

void stopPump() {
  pumpState = false;
  autoDispensing = false;
  digitalWrite(relayPin, LOW);
}

void startDispense(float targetML) {
  if (targetML <= 0) return;

  noInterrupts();
  pulseCount = 0;
  lastPulses = 0;
  lastPulseTimeUs = 0;
  interrupts();

  flowRateLPM = 0.0;
  totalMilliLitres = 0.0;
  targetMilliLitres = targetML;
  autoDispensing = true;
  pumpState = true;
  oldTime = millis();

  digitalWrite(relayPin, HIGH);
}

String getHTML() {
  String html = "<!DOCTYPE html><html><head>";
  html += "<meta name='viewport' content='width=device-width, initial-scale=1'>";
  html += "<style>";
  html += "body { font-family: Arial, sans-serif; text-align: center; margin-top: 20px; background: #121212; color: #ffffff; }";
  html += ".card { background: #1e1e1e; max-width: 380px; margin: 14px auto; padding: 18px; border-radius: 12px; }";
  html += ".btn { display: inline-block; padding: 12px 18px; font-size: 16px; margin: 5px; border: none; border-radius: 8px; cursor: pointer; text-decoration: none; color: white; }";
  html += ".preset { background-color: #007bff; font-weight: bold; }";
  html += ".on { background-color: #28a745; }";
  html += ".off { background-color: #dc3545; }";
  html += ".metric { font-size: 24px; font-weight: bold; color: #4db8ff; margin: 6px 0; }";
  html += "input[type='number'] { padding: 10px; font-size: 16px; width: 130px; border-radius: 6px; border: none; text-align: center; }";
  html += "</style>";

  html += "<script>";
  html += "setInterval(function() {";
  html += "  fetch('/flowdata').then(res => res.json()).then(data => {";
  html += "    document.getElementById('rate').innerText = data.rate + ' L/min';";
  html += "    document.getElementById('vol').innerText = data.vol + ' mL';";
  html += "    document.getElementById('target').innerText = data.target;";
  html += "    document.getElementById('pstatus').innerText = data.pump;";
  html += "  });";
  html += "}, 500);";
  html += "</script></head><body>";

  html += "<h1>Smart Water Dispenser</h1>";

  html += "<div class='card'>";
  html += "<h2>Auto Dispense</h2>";
  html += "<p>Quick Presets:</p>";
  html += "<a href='/dispense?ml=100'><button class='btn preset'>100 mL</button></a>";
  html += "<a href='/dispense?ml=200'><button class='btn preset'>200 mL</button></a>";
  html += "<a href='/dispense?ml=500'><button class='btn preset'>500 mL</button></a>";

  html += "<form action='/dispense' method='GET' style='margin-top: 15px;'>";
  html += "<input type='number' name='ml' step='10' min='10' max='20000' placeholder='e.g. 350' required> mL ";
  html += "<button type='submit' class='btn on'>DISPENSE</button>";
  html += "</form>";
  html += "<p style='color:#aaa; margin-top:10px;'>Target: <strong id='target'>" + (autoDispensing ? String(targetMilliLitres, 0) + " mL" : "None") + "</strong></p>";
  html += "</div>";

  html += "<div class='card'>";
  html += "<h2>Live Flow (GPIO 27)</h2>";
  html += "<div>Dispensed: <span id='vol' class='metric'>" + String(totalMilliLitres, 1) + " mL</span></div>";
  html += "<div>Flow Rate: <span id='rate' class='metric'>" + String(flowRateLPM, 2) + " L/min</span></div>";
  html += "<a href='/resetflow'><button class='btn preset'>RESET</button></a>";
  html += "</div>";

  html += "<div class='card'>";
  html += "<h2>Manual Pump (GPIO 26)</h2>";
  html += "<p>Pump Status: <strong id='pstatus'>" + String(pumpState ? "ON" : "OFF") + "</strong></p>";
  html += "<a href='/pumpon'><button class='btn on'>PUMP ON</button></a>";
  html += "<a href='/pumpoff'><button class='btn off'>STOP / OFF</button></a>";
  html += "</div>";

  html += "<div class='card'>";
  html += "<h2>Built-in LED (GPIO 2)</h2>";
  html += "<p>Status: <strong>" + String(ledState ? "ON" : "OFF") + "</strong></p>";
  html += "<a href='/on'><button class='btn on'>LED ON</button></a>";
  html += "<a href='/off'><button class='btn off'>LED OFF</button></a>";
  html += "</div>";

  html += "</body></html>";
  return html;
}

void handleRoot() {
  server.send(200, "text/html", getHTML());
}

void handleDispense() {
  if (server.hasArg("ml")) {
    float requestedML = server.arg("ml").toFloat();
    if (requestedML > 0) {
      startDispense(requestedML);
    }
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleFlowData() {
  String json = "{";
  json += "\"rate\":\"" + String(flowRateLPM, 2) + "\",";
  json += "\"vol\":\"" + String(totalMilliLitres, 1) + "\",";
  json += "\"target\":\"" + (autoDispensing ? String(targetMilliLitres, 0) + " mL" : "Done / Idle") + "\",";
  json += "\"pump\":\"" + String(pumpState ? "ON" : "OFF") + "\"";
  json += "}";
  server.send(200, "application/json", json);
}

void handleResetFlow() {
  noInterrupts();
  pulseCount = 0;
  lastPulses = 0;
  lastPulseTimeUs = 0;
  interrupts();

  flowRateLPM = 0.0;
  totalMilliLitres = 0.0;
  oldTime = millis();

  server.sendHeader("Location", "/");
  server.send(303);
}

void handleLedOn() {
  ledState = true;
  digitalWrite(ledPin, HIGH);
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleLedOff() {
  ledState = false;
  digitalWrite(ledPin, LOW);
  server.sendHeader("Location", "/");
  server.send(303);
}

void handlePumpOn() {
  autoDispensing = false;
  pumpState = true;
  digitalWrite(relayPin, HIGH);
  server.sendHeader("Location", "/");
  server.send(303);
}

void handlePumpOff() {
  stopPump();
  server.sendHeader("Location", "/");
  server.send(303);
}

void setup() {
  Serial.begin(115200);

  pinMode(ledPin, OUTPUT);
  digitalWrite(ledPin, LOW);

  pinMode(relayPin, OUTPUT);
  digitalWrite(relayPin, LOW);

  pinMode(flowSensorPin, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(flowSensorPin), pulseCounter, FALLING);

  // Start ESP32 as a standalone Wi-Fi Hotspot (always 192.168.4.1)
  WiFi.mode(WIFI_AP);
  WiFi.softAP(apSSID, apPass);

  // Captive Portal: redirect all domains to 192.168.4.1
  dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());

  Serial.println("\nHotspot Started!");
  Serial.print("Permanent IP: http://");
  Serial.println(WiFi.softAPIP());

  server.on("/", handleRoot);
  server.on("/dispense", handleDispense);
  server.on("/flowdata", handleFlowData);
  server.on("/resetflow", handleResetFlow);
  server.on("/on", handleLedOn);
  server.on("/off", handleLedOff);
  server.on("/pumpon", handlePumpOn);
  server.on("/pumpoff", handlePumpOff);

  // Catch-all for Android/iOS captive portal checks
  server.onNotFound(handleRoot);

  server.begin();
  oldTime = millis();
}

void loop() {
  dnsServer.processNextRequest(); // Handles captive portal redirects
  server.handleClient();

  noInterrupts();
  unsigned long currentPulses = pulseCount;
  interrupts();

  totalMilliLitres = (currentPulses / PULSES_PER_LITER) * 1000.0;

  if (autoDispensing && totalMilliLitres >= targetMilliLitres) {
    stopPump();
    Serial.print("Target reached! Stopped at: ");
    Serial.print(totalMilliLitres);
    Serial.println(" mL");
  }

  unsigned long now = millis();
  if ((now - oldTime) >= 1000) {
    unsigned long intervalPulses = (currentPulses >= lastPulses) ? (currentPulses - lastPulses) : currentPulses;
    lastPulses = currentPulses;

    unsigned long elapsedMs = now - oldTime;
    oldTime = now;

    float pulsesPerSec = (intervalPulses * 1000.0) / elapsedMs;
    flowRateLPM = (pulsesPerSec / PULSES_PER_LITER) * 60.0;
  }
}