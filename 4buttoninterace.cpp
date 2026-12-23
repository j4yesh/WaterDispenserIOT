#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <Preferences.h>

// 1. ESP32 Hotspot credentials
const char* apSSID = "WaterDispenser";
const char* apPass = "12345678";

const byte DNS_PORT = 53;
DNSServer dnsServer;
WebServer server(80);
Preferences prefs;

// 16x2 I2C LCD (Change 0x27 to 0x3F if your screen stays blank)
LiquidCrystal_I2C lcd(0x27, 16, 2);

// Existing Pin definitions
const int ledPin = 2;
const int relayPin = 26;
const int flowSensorPin = 27;

// Button Pin definitions (wired with 10k pull-up to 3.3V, pressed = LOW)
const int btn100Pin = 32;
const int btn200Pin = 33;
const int btn500Pin = 25;
const int btnDynPin = 14;

// Calibration: YF-S401 outputs ~5880 pulses per 1000 mL
const float PULSES_PER_LITER = 5880.0;

volatile unsigned long pulseCount = 0;
volatile int64_t lastPulseTimeUs = 0;
const int64_t MIN_PULSE_INTERVAL_US = 800;

unsigned long lastPulses = 0;

bool ledState = false;
bool pumpState = false;
bool autoDispensing = false;
float targetMilliLitres = 0.0;

// Dynamic button settings
float dynamicMilliLitres = 350.0;
const float dynPresets[] = {150.0, 250.0, 350.0, 750.0, 1000.0};
const int numDynPresets = 5;

float flowRateLPM = 0.0;
float totalMilliLitres = 0.0;
unsigned long oldTime = 0;

// LCD & Button timing
unsigned long lastLcdUpdate = 0;
unsigned long lcdNoticeUntil = 0;
String noticeLine1 = "";
String noticeLine2 = "";

// Debounce & long-press tracking
const unsigned long DEBOUNCE_MS = 50;
const unsigned long LONG_PRESS_MS = 1000;

int lastFixedState[3] = {HIGH, HIGH, HIGH};
unsigned long lastFixedTime[3] = {0, 0, 0};
const int fixedPins[3] = {btn100Pin, btn200Pin, btn500Pin};
const float fixedAmounts[3] = {100.0, 200.0, 500.0};

bool dynPressed = false;
bool dynLongHandled = false;
unsigned long dynPressStart = 0;
unsigned long lastDynBounce = 0;

void IRAM_ATTR pulseCounter() {
  int64_t now = esp_timer_get_time();
  if (now - lastPulseTimeUs >= MIN_PULSE_INTERVAL_US) {
    pulseCount++;
    lastPulseTimeUs = now;
  }
}

void showLcdNotice(String line1, String line2, unsigned long durationMs = 2000) {
  noticeLine1 = line1;
  noticeLine2 = line2;
  lcdNoticeUntil = millis() + durationMs;

  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print(line1.substring(0, 16));
  lcd.setCursor(0, 1);
  lcd.print(line2.substring(0, 16));
}

void saveDynamicML(float ml) {
  if (ml < 10) ml = 10;
  if (ml > 20000) ml = 20000;
  dynamicMilliLitres = ml;
  prefs.begin("dispenser", false);
  prefs.putFloat("dynML", dynamicMilliLitres);
  prefs.end();
}

void cycleDynamicPreset() {
  int nextIdx = 0;
  for (int i = 0; i < numDynPresets; i++) {
    if (dynamicMilliLitres < dynPresets[i] - 1.0) {
      nextIdx = i;
      break;
    }
    if (i == numDynPresets - 1) nextIdx = 0;
  }
  saveDynamicML(dynPresets[nextIdx]);
  showLcdNotice("Dynamic Btn Set:", String(dynamicMilliLitres, 0) + " mL (Saved)", 2000);
}

void stopPump(bool userStopped = false) {
  bool wasRunning = pumpState;
  pumpState = false;
  autoDispensing = false;
  digitalWrite(relayPin, LOW);

  if (wasRunning && userStopped) {
    showLcdNotice("Stopped by User", "Poured: " + String(totalMilliLitres, 1) + "mL", 2000);
  }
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
  lcdNoticeUntil = 0; // Clear any temporary notice immediately

  digitalWrite(relayPin, HIGH);
}

void updateLCD() {
  unsigned long now = millis();
  if (now < lcdNoticeUntil) return;           // Keep temporary message on screen
  if (now - lastLcdUpdate < 250) return;      // Refresh 4x per second
  lastLcdUpdate = now;

  char line1[17];
  char line2[17];

  if (autoDispensing) {
    int pct = (targetMilliLitres > 0) ? (int)((totalMilliLitres / targetMilliLitres) * 100.0) : 0;
    if (pct > 100) pct = 100;
    snprintf(line1, sizeof(line1), "Pour:%4.0f/%4.0fmL", totalMilliLitres, targetMilliLitres);
    snprintf(line2, sizeof(line2), "%.2f L/m   %3d%%", flowRateLPM, pct);
  } else if (pumpState) {
    snprintf(line1, sizeof(line1), "Manual Pour ON  ");
    snprintf(line2, sizeof(line2), "%.1fmL %.2fL/m", totalMilliLitres, flowRateLPM);
  } else {
    snprintf(line1, sizeof(line1), "Ready Dyn:%4.0fm", dynamicMilliLitres);
    snprintf(line2, sizeof(line2), "Last:%6.1f mL  ", totalMilliLitres);
  }

  lcd.setCursor(0, 0);
  lcd.print(line1);
  // Pad remaining characters with spaces to avoid leftover digits
  for (int i = strlen(line1); i < 16; i++) lcd.print(' ');

  lcd.setCursor(0, 1);
  lcd.print(line2);
  for (int i = strlen(line2); i < 16; i++) lcd.print(' ');
}

void handleButtons() {
  unsigned long now = millis();

  // 1. Check the 3 fixed preset buttons (100, 200, 500 mL)
  for (int i = 0; i < 3; i++) {
    int reading = digitalRead(fixedPins[i]);
    if (reading == LOW && lastFixedState[i] == HIGH && (now - lastFixedTime[i] > DEBOUNCE_MS)) {
      lastFixedTime[i] = now;
      if (pumpState) {
        stopPump(true); // Any button acts as emergency stop while pouring
      } else {
        startDispense(fixedAmounts[i]);
      }
    }
    lastFixedState[i] = reading;
  }

  // 2. Check the 4th Dynamic button (short press = pour, long press = cycle value)
  int dynReading = digitalRead(btnDynPin);
  if (dynReading == LOW && !dynPressed && (now - lastDynBounce > DEBOUNCE_MS)) {
    dynPressed = true;
    dynLongHandled = false;
    dynPressStart = now;
    lastDynBounce = now;
  } else if (dynReading == LOW && dynPressed && !dynLongHandled) {
    if (!pumpState && (now - dynPressStart >= LONG_PRESS_MS)) {
      dynLongHandled = true;
      cycleDynamicPreset();
    }
  } else if (dynReading == HIGH && dynPressed && (now - lastDynBounce > DEBOUNCE_MS)) {
    dynPressed = false;
    lastDynBounce = now;
    if (!dynLongHandled) {
      if (pumpState) {
        stopPump(true);
      } else {
        startDispense(dynamicMilliLitres);
      }
    }
  }
}

String getHTML() {
  String html = "<!DOCTYPE html><html><head>";
  html += "<meta name='viewport' content='width=device-width, initial-scale=1'>";
  html += "<style>";
  html += "body { font-family: Arial, sans-serif; text-align: center; margin-top: 20px; background: #121212; color: #ffffff; }";
  html += ".card { background: #1e1e1e; max-width: 380px; margin: 14px auto; padding: 18px; border-radius: 12px; }";
  html += ".btn { display: inline-block; padding: 12px 18px; font-size: 16px; margin: 5px; border: none; border-radius: 8px; cursor: pointer; text-decoration: none; color: white; }";
  html += ".preset { background-color: #007bff; font-weight: bold; }";
  html += ".dyn { background-color: #6f42c1; font-weight: bold; }";
  html += ".on { background-color: #28a745; }";
  html += ".off { background-color: #dc3545; }";
  html += ".metric { font-size: 24px; font-weight: bold; color: #4db8ff; margin: 6px 0; }";
  html += "input[type='number'] { padding: 10px; font-size: 16px; width: 120px; border-radius: 6px; border: none; text-align: center; }";
  html += "</style>";

  html += "<script>";
  html += "setInterval(function() {";
  html += "  fetch('/flowdata').then(res => res.json()).then(data => {";
  html += "    document.getElementById('rate').innerText = data.rate + ' L/min';";
  html += "    document.getElementById('vol').innerText = data.vol + ' mL';";
  html += "    document.getElementById('target').innerText = data.target;";
  html += "    document.getElementById('pstatus').innerText = data.pump;";
  html += "    document.getElementById('dynval').innerText = data.dyn + ' mL';";
  html += "  });";
  html += "}, 500);";
  html += "</script></head><body>";

  html += "<h1>Smart Water Dispenser</h1>";

  html += "<div class='card'>";
  html += "<h2>Auto Dispense</h2>";
  html += "<a href='/dispense?ml=100'><button class='btn preset'>100 mL</button></a>";
  html += "<a href='/dispense?ml=200'><button class='btn preset'>200 mL</button></a>";
  html += "<a href='/dispense?ml=500'><button class='btn preset'>500 mL</button></a>";
  html += "<br><a href='/dispense?ml=" + String(dynamicMilliLitres, 0) + "'><button class='btn dyn'>Dynamic: <span id='dynval'>" + String(dynamicMilliLitres, 0) + " mL</span></button></a>";

  html += "<form action='/dispense' method='GET' style='margin-top: 15px;'>";
  html += "<input type='number' name='ml' step='10' min='10' max='20000' placeholder='e.g. 350' required> mL ";
  html += "<button type='submit' class='btn on'>DISPENSE</button>";
  html += "</form>";
  html += "<p style='color:#aaa; margin-top:10px;'>Target: <strong id='target'>" + (autoDispensing ? String(targetMilliLitres, 0) + " mL" : "None") + "</strong></p>";
  html += "</div>";

  html += "<div class='card'>";
  html += "<h2>Set Dynamic Button (Btn 4)</h2>";
  html += "<form action='/setdynamic' method='GET'>";
  html += "<input type='number' name='ml' step='10' min='10' max='20000' value='" + String(dynamicMilliLitres, 0) + "' required> mL ";
  html += "<button type='submit' class='btn dyn'>SAVE</button>";
  html += "</form>";
  html += "<p style='color:#aaa; font-size:13px;'>Tip: Long-press Button 4 on the device to cycle presets.</p>";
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

void handleRoot() { server.send(200, "text/html", getHTML()); }

void handleDispense() {
  if (server.hasArg("ml")) {
    float requestedML = server.arg("ml").toFloat();
    if (requestedML > 0) startDispense(requestedML);
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleSetDynamic() {
  if (server.hasArg("ml")) {
    float newML = server.arg("ml").toFloat();
    if (newML >= 10) {
      saveDynamicML(newML);
      showLcdNotice("Web Updated Dyn:", String(dynamicMilliLitres, 0) + " mL (Saved)", 2000);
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
  json += "\"pump\":\"" + String(pumpState ? "ON" : "OFF") + "\",";
  json += "\"dyn\":\"" + String(dynamicMilliLitres, 0) + "\"";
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

void handleLedOn()  { ledState = true;  digitalWrite(ledPin, HIGH); server.sendHeader("Location", "/"); server.send(303); }
void handleLedOff() { ledState = false; digitalWrite(ledPin, LOW);  server.sendHeader("Location", "/"); server.send(303); }

void handlePumpOn() {
  autoDispensing = false;
  pumpState = true;
  digitalWrite(relayPin, HIGH);
  server.sendHeader("Location", "/");
  server.send(303);
}

void handlePumpOff() {
  stopPump(true);
  server.sendHeader("Location", "/");
  server.send(303);
}

void setup() {
  Serial.begin(115200);

  // Load saved dynamic button amount from flash
  prefs.begin("dispenser", true);
  dynamicMilliLitres = prefs.getFloat("dynML", 350.0);
  prefs.end();

  pinMode(ledPin, OUTPUT);
  digitalWrite(ledPin, LOW);

  pinMode(relayPin, OUTPUT);
  digitalWrite(relayPin, LOW);

  pinMode(flowSensorPin, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(flowSensorPin), pulseCounter, FALLING);

  // External 10k pull-up resistors are used, INPUT_PULLUP keeps them safe even if unplugged
  pinMode(btn100Pin, INPUT_PULLUP);
  pinMode(btn200Pin, INPUT_PULLUP);
  pinMode(btn500Pin, INPUT_PULLUP);
  pinMode(btnDynPin, INPUT_PULLUP);

  // Initialize 16x2 I2C LCD
  Wire.begin(21, 22);
  lcd.init();
  lcd.backlight();
  showLcdNotice("Water Dispenser", "IP: 192.168.4.1", 2500);

  // Start ESP32 Hotspot
  WiFi.mode(WIFI_AP);
  WiFi.softAP(apSSID, apPass);
  dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());

  server.on("/", handleRoot);
  server.on("/dispense", handleDispense);
  server.on("/setdynamic", handleSetDynamic);
  server.on("/flowdata", handleFlowData);
  server.on("/resetflow", handleResetFlow);
  server.on("/on", handleLedOn);
  server.on("/off", handleLedOff);
  server.on("/pumpon", handlePumpOn);
  server.on("/pumpoff", handlePumpOff);
  server.onNotFound(handleRoot);

  server.begin();
  oldTime = millis();
}

void loop() {
  dnsServer.processNextRequest();
  server.handleClient();
  handleButtons();

  noInterrupts();
  unsigned long currentPulses = pulseCount;
  interrupts();

  totalMilliLitres = (currentPulses / PULSES_PER_LITER) * 1000.0;

  if (autoDispensing && totalMilliLitres >= targetMilliLitres) {
    stopPump(false);
    showLcdNotice("Done! Dispensed:", String(totalMilliLitres, 1) + " mL", 2500);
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

  updateLCD();
}
