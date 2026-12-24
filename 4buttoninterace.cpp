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

// 16x2 I2C LCD (change 0x27 to 0x3F if screen stays blank)
LiquidCrystal_I2C lcd(0x27, 16, 2);

// Pin definitions
const int ledPin = 2;          // Built-in blue LED
const int relayPin = 26;       // HW-482 Relay 'S' pin
const int flowSensorPin = 27;  // YF-S401 Yellow signal pin
const int buzzerPin = 25;      // Buzzer signal pin

// 3 Push Buttons (Btn 1 = 100 mL, Btn 2 = 200 mL, Btn 3 = Variable)
const int btnPins[3] = {32, 33, 14};

// Buzzer settings (swap HIGH/LOW if your 3-pin module is Active-LOW)
const int BUZZER_ON = HIGH;
const int BUZZER_OFF = LOW;

bool soundEnabled = true;      // Saved persistently in flash
int beepsRemaining = 0;
bool buzzerActive = false;
unsigned long buzzerTimer = 0;
const unsigned long BEEP_ON_MS = 20;   // Duration of each tick (ms)
const unsigned long BEEP_OFF_MS = 120; // Pause between ticks (ms)

// Calibration & coast compensation
const float PULSES_PER_LITER = 5880.0;
const float COAST_ML = 10.0;   // Stops pump early to compensate for spin-down/drain

volatile unsigned long pulseCount = 0;
volatile int64_t lastPulseTimeUs = 0;
const int64_t MIN_PULSE_INTERVAL_US = 800;

unsigned long lastPulses = 0;

bool ledState = false;
bool pumpState = false;
bool autoDispensing = false;
float targetMilliLitres = 0.0;
float dynamicMilliLitres = 500.0; // Default for 3rd variable button

int selectedBtn = 0; // 0 = 100mL, 1 = 200mL, 2 = Variable 3rd button

float flowRateLPM = 0.0;
float totalMilliLitres = 0.0;
unsigned long oldTime = 0;

// Button debounce for 3 buttons
int lastBtnState[3] = {HIGH, HIGH, HIGH};
unsigned long lastBtnTime[3] = {0, 0, 0};
const unsigned long DEBOUNCE_MS = 50;

// LCD refresh, temporary notice timer & live bar tracker
unsigned long lastLcdUpdate = 0;
unsigned long lcdNoticeUntil = 0;
int lastFilledBlocks = 0;

void IRAM_ATTR pulseCounter() {
  int64_t now = esp_timer_get_time();
  if (now - lastPulseTimeUs >= MIN_PULSE_INTERVAL_US) {
    pulseCount++;
    lastPulseTimeUs = now;
  }
}

void playTurboReady() {
  if (!soundEnabled) return;

  // Notes: D5, F#5, A5, B5, D6, F#6, D6
  int notes[]     = { 587, 740, 880, 988, 1175, 1480, 1175 };
  int durations[] = {  85,  85,  90,  95,  110,  180,  400 };
  const int gap   = 18;
  const int count = sizeof(notes) / sizeof(notes[0]);

  for (int i = 0; i < count; i++) {
    tone(buzzerPin, notes[i], durations[i]);
    delay(durations[i] + gap);
  }
  noTone(buzzerPin);

  // Reset pin cleanly for digitalWrite ticks
  pinMode(buzzerPin, OUTPUT);
  digitalWrite(buzzerPin, BUZZER_OFF);
}

void playPourDone() {
  if (!soundEnabled) return;

  // Classic Appliance Done: F#5, A5, D6, F#6
  int notes[]     = { 740, 880, 1175, 1480 };
  int durations[] = {  80,  80,  100,  360 };
  const int gap   = 20;
  const int count = sizeof(notes) / sizeof(notes[0]);

  for (int i = 0; i < count; i++) {
    tone(buzzerPin, notes[i], durations[i]);
    delay(durations[i] + gap);
  }
  noTone(buzzerPin);

  // Reset pin cleanly for digitalWrite button ticks
  pinMode(buzzerPin, OUTPUT);
  digitalWrite(buzzerPin, BUZZER_OFF);
}

void triggerBuzzer(int count) {
  if (!soundEnabled || count <= 0) return;
  beepsRemaining = count;
  buzzerActive = true;
  buzzerTimer = millis();
  digitalWrite(buzzerPin, BUZZER_ON);
}

void updateBuzzer() {
  if (beepsRemaining <= 0 && !buzzerActive) return;

  unsigned long now = millis();
  if (buzzerActive) {
    if (now - buzzerTimer >= BEEP_ON_MS) {
      digitalWrite(buzzerPin, BUZZER_OFF);
      buzzerActive = false;
      beepsRemaining--;
      buzzerTimer = now;
    }
  } else if (beepsRemaining > 0) {
    if (now - buzzerTimer >= BEEP_OFF_MS) {
      digitalWrite(buzzerPin, BUZZER_ON);
      buzzerActive = true;
      buzzerTimer = now;
    }
  }
}

void printLcdLine(int row, const char* text) {
  lcd.setCursor(0, row);
  int len = strlen(text);
  for (int i = 0; i < 16; i++) {
    lcd.print(i < len ? text[i] : ' ');
  }
}

void showLcdNotice(const char* line1, const char* line2, unsigned long durationMs = 2500) {
  lcdNoticeUntil = millis() + durationMs;
  printLcdLine(0, line1);
  printLcdLine(1, line2);
}

void updateLCD() {
  unsigned long now = millis();
  if (now < lcdNoticeUntil) return; // Keep Done/Stopped message visible

  // 40 ms (~25 FPS) while pouring for a smooth petrol-pump counter
  unsigned long refreshInterval = autoDispensing ? 40 : 200;
  if (now - lastLcdUpdate < refreshInterval) return;
  lastLcdUpdate = now;

  if (autoDispensing) {
    float stopAt = max(1.0f, targetMilliLitres - COAST_ML);
    float progress = totalMilliLitres / stopAt;
    if (progress > 0.99f) progress = 0.99f;

    int displayML = (int)(progress * targetMilliLitres);
    int pct = (int)(progress * 100.0f);
    int filled = pct / 10; // 0 to 10 blocks

    // 1. Update ONLY the 4-digit mL counter (col 5, row 0)
    char buf[5];
    snprintf(buf, sizeof(buf), "%4d", displayML);
    lcd.setCursor(5, 0);
    lcd.print(buf);

    // 2. Append ONLY new '#' blocks as they fill
    while (lastFilledBlocks < filled) {
      lcd.setCursor(1 + lastFilledBlocks, 1);
      lcd.print('#');
      lastFilledBlocks++;
    }

    // 3. Update ONLY the 3-digit percentage (col 12, row 1)
    snprintf(buf, sizeof(buf), "%3d", pct);
    lcd.setCursor(12, 1);
    lcd.print(buf);
    return;
  }

  char line1[17];
  char line2[17];

  if (pumpState) {
    snprintf(line1, sizeof(line1), "Manual Pour ON  ");
    snprintf(line2, sizeof(line2), "%5.1fmL %.2fL/m", totalMilliLitres, flowRateLPM);
  } else {
    // Idle view: 3 buttons with '*' on the selected one
    char s0 = (selectedBtn == 0) ? '*' : ' ';
    char s1 = (selectedBtn == 1) ? '*' : ' ';
    char s2 = (selectedBtn == 2) ? '*' : ' ';

    snprintf(line1, sizeof(line1), "%c100 %c200 %c%.0f", s0, s1, s2, dynamicMilliLitres);
    snprintf(line2, sizeof(line2), "Ready  Last:%3.0fm", totalMilliLitres);
  }

  printLcdLine(0, line1);
  printLcdLine(1, line2);
}

void stopPump(bool userStopped = false) {
  bool wasRunning = pumpState;
  pumpState = false;
  autoDispensing = false;
  digitalWrite(relayPin, LOW);

  if (wasRunning && userStopped) {
    delay(25);        // Let relay-off EMI spike settle
    lcd.init();       // Self-heal LCD if relay click scrambled it
    lcd.backlight();

    char l2[17];
    snprintf(l2, sizeof(l2), "Poured: %.1f mL", totalMilliLitres);
    showLcdNotice("STOPPED BY USER", l2, 2500);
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
  lcdNoticeUntil = 0;
  lastFilledBlocks = 0;

  // Draw static layout ONCE so live updates only rewrite the digits
  char l1[17];
  snprintf(l1, sizeof(l1), "Pour:   0/%4.0fmL", targetMilliLitres);
  printLcdLine(0, l1);
  printLcdLine(1, "[          ]  0%");

  digitalWrite(relayPin, HIGH);
}

void handleButtons() {
  unsigned long now = millis();
  float amounts[3] = {100.0, 200.0, dynamicMilliLitres};

  for (int i = 0; i < 3; i++) {
    int reading = digitalRead(btnPins[i]);

    if (reading == LOW && lastBtnState[i] == HIGH && (now - lastBtnTime[i] > DEBOUNCE_MS)) {
      lastBtnTime[i] = now;
      triggerBuzzer(1); // Single tick on button press (skipped if muted)

      if (pumpState) {
        stopPump(true);
        Serial.println("Button pressed: Pump STOPPED");
      } else {
        selectedBtn = i;
        startDispense(amounts[i]);
        Serial.print("Button ");
        Serial.print(i + 1);
        Serial.print(" pressed: Dispensing ");
        Serial.print(amounts[i]);
        Serial.println(" mL");
      }
    }

    lastBtnState[i] = reading;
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
  html += "  });";
  html += "}, 500);";
  html += "</script></head><body>";

  html += "<h1>Smart Water Dispenser</h1>";

  html += "<div class='card'>";
  html += "<h2>Auto Dispense</h2>";
  html += "<a href='/dispense?ml=100'><button class='btn preset'>100 mL</button></a>";
  html += "<a href='/dispense?ml=200'><button class='btn preset'>200 mL</button></a>";
  html += "<a href='/dispense?ml=" + String(dynamicMilliLitres, 0) + "'><button class='btn dyn'>" + String(dynamicMilliLitres, 0) + " mL (Btn 3)</button></a>";

  html += "<form action='/dispense' method='GET' style='margin-top: 15px;'>";
  html += "<input type='number' name='ml' step='10' min='10' max='20000' placeholder='e.g. 350' required> mL ";
  html += "<button type='submit' class='btn on'>DISPENSE</button>";
  html += "</form>";
  html += "<p style='color:#aaa; margin-top:10px;'>Target: <strong id='target'>" + (autoDispensing ? String(targetMilliLitres, 0) + " mL" : "None") + "</strong></p>";
  html += "</div>";

  html += "<div class='card'>";
  html += "<h2>Set 3rd Button (Variable)</h2>";
  html += "<form action='/setdynamic' method='GET'>";
  html += "<input type='number' name='ml' step='10' min='10' max='9999' value='" + String(dynamicMilliLitres, 0) + "' required> mL ";
  html += "<button type='submit' class='btn dyn'>SAVE</button>";
  html += "</form></div>";

  html += "<div class='card'>";
  html += "<h2>Buzzer Sound (GPIO 25)</h2>";
  html += "<p>Status: <strong>" + String(soundEnabled ? "ON" : "MUTED") + "</strong></p>";
  html += "<a href='/soundon'><button class='btn on'>SOUND ON</button></a>";
  html += "<a href='/soundoff'><button class='btn off'>MUTE</button></a>";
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
    if (requestedML > 0) {
      if (abs(requestedML - 100.0) < 0.5) selectedBtn = 0;
      else if (abs(requestedML - 200.0) < 0.5) selectedBtn = 1;
      else if (abs(requestedML - dynamicMilliLitres) < 0.5) selectedBtn = 2;
      startDispense(requestedML);
    }
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleSetDynamic() {
  if (server.hasArg("ml")) {
    float newML = server.arg("ml").toFloat();
    if (newML >= 10 && newML <= 9999) {
      dynamicMilliLitres = newML;
      prefs.begin("dispenser", false);
      prefs.putFloat("dynML", dynamicMilliLitres);
      prefs.end();

      selectedBtn = 2; // Highlight 3rd button with '*'
      char l2[17];
      snprintf(l2, sizeof(l2), "Saved: %.0f mL", dynamicMilliLitres);
      showLcdNotice("Btn 3 Updated", l2, 2000);
    }
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleSoundOn() {
  soundEnabled = true;
  prefs.begin("dispenser", false);
  prefs.putBool("soundOn", true);
  prefs.end();

  triggerBuzzer(1); // Confirmation tick
  showLcdNotice("Buzzer Sound:", "ENABLED (Saved)", 1500);
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleSoundOff() {
  soundEnabled = false;
  beepsRemaining = 0;
  buzzerActive = false;
  digitalWrite(buzzerPin, BUZZER_OFF);

  prefs.begin("dispenser", false);
  prefs.putBool("soundOn", false);
  prefs.end();

  showLcdNotice("Buzzer Sound:", "MUTED (Saved)", 1500);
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

void handleLedOn()  { ledState = true;  digitalWrite(ledPin, HIGH); server.sendHeader("Location", "/"); server.send(303); }
void handleLedOff() { ledState = false; digitalWrite(ledPin, LOW);  server.sendHeader("Location", "/"); server.send(303); }

void handlePumpOn() {
  autoDispensing = false;
  pumpState = true;
  lcdNoticeUntil = 0;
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

  prefs.begin("dispenser", true);
  dynamicMilliLitres = prefs.getFloat("dynML", 500.0);
  soundEnabled = prefs.getBool("soundOn", true);
  prefs.end();

  pinMode(ledPin, OUTPUT);
  digitalWrite(ledPin, LOW);

  pinMode(relayPin, OUTPUT);
  digitalWrite(relayPin, LOW);

  pinMode(flowSensorPin, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(flowSensorPin), pulseCounter, FALLING);

  for (int i = 0; i < 3; i++) {
    pinMode(btnPins[i], INPUT_PULLUP);
  }

  pinMode(buzzerPin, OUTPUT);
  digitalWrite(buzzerPin, BUZZER_OFF);

  // Initialize 16x2 I2C LCD at standard 100 kHz
  Wire.begin(21, 22);
  lcd.init();
  lcd.backlight();
  showLcdNotice("Water Dispenser", "IP: 192.168.4.1", 2500);

  // Play startup melody (skipped if muted)
  playTurboReady();

  WiFi.mode(WIFI_AP);
  WiFi.softAP(apSSID, apPass);
  dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());

  server.on("/", handleRoot);
  server.on("/dispense", handleDispense);
  server.on("/setdynamic", handleSetDynamic);
  server.on("/soundon", handleSoundOn);
  server.on("/soundoff", handleSoundOff);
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
  updateBuzzer(); // Non-blocking buzzer ticks

  noInterrupts();
  unsigned long currentPulses = pulseCount;
  interrupts();

  totalMilliLitres = (currentPulses / PULSES_PER_LITER) * 1000.0;

  float stopAt = max(0.0f, targetMilliLitres - COAST_ML);
  if (autoDispensing && totalMilliLitres >= stopAt) {
    stopPump(false);
    delay(25);        // Let relay-off EMI spike settle
    lcd.init();       // Self-heal LCD if relay click scrambled it
    lcd.backlight();

    // Snap the LCD to 100% while the melody plays
    char l1[17];
    snprintf(l1, sizeof(l1), "Pour:%4.0f/%4.0fmL", targetMilliLitres, targetMilliLitres);
    printLcdLine(0, l1);
    printLcdLine(1, "[##########]100%");

    playPourDone(); // Melody plays while user sees the full 100% bar

    snprintf(l1, sizeof(l1), "Done! %.0f mL", targetMilliLitres);
    showLcdNotice(l1, "Target Reached", 2500);

    Serial.print("Target reached! Stopped pump at: ");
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
