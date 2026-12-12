#include <SPI.h>
#include <MFRC522.h>
#include <Servo.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>

// LCD
LiquidCrystal_I2C lcd(0x27, 16, 2);

// RFID
#define SS_PIN 53
#define RST_PIN 5

MFRC522 rfid(SS_PIN, RST_PIN);

// Servos
Servo door;
Servo roof;

const int doorPin = 3;
const int roofPin = 2;

// Door angles
int closedAngle = 90;
int openAngle = 0;

// Roof angles (same as the rain code: 0 = closed)
const int roofClosedAngle = 0;
const int roofOpenAngle = 90;

// Joystick
const int joystickPin = A0;
int joystickRight = 700;
int joystickLeft = 300;

int currentAngle = 0;     // the roof starts closed

// Rain sensor and buzzer
const int rainPin = A1;
const int buzzerPin = 6;
const int rainThreshold = 400;

// TMP35
const int tempPin = A2;

// RGB LED
const int redPin = 9;
const int greenPin = 10;
const int bluePin = 11;

// LCD page button
const int buttonPin = 18;
unsigned long lastLow = 0;              // last time the button was seen pressed
const unsigned long BUTTON_GAP_MS = 600;   // bigger = less sensitive
unsigned int on = 0;                    // counts button presses

// System states
bool doorOpen = false;
bool roofIsOpen = false;  
bool raining = false;

// Authorized card
byte authorizedUID[] = {
  0x00, 0x00, 0x00, 0x00   // replace with your card UID
};

// ==============================================================
// FIREBASE ADDITION: settings and state
// Serial3 is the link to the ESP8266 (115200 baud).
// ==============================================================


const bool HAS_FAN   = true;
const bool HAS_LIGHT = true;
const bool HAS_SOIL  = true;

const int fanPin   = 22;   // fan relay IN
const bool FAN_ACTIVE_HIGH = true;   // set false for an active-low relay
const int lightPin = A3;   // light sensor
const int soilPin  = A7;   // soil moisture sensor (AO)

// ==============================================================
// WATER PUMP - AUTOMATIC (LED for now, relay later)
// ==============================================================
const int pumpPin = 32;
const bool RELAY_ACTIVE_LOW = false;   // keep false for the LED

// Soil moisture in %, same formula as the website (0% = dry, 100% = wet)
const int PUMP_BELOW_PERCENT = 60;   // pump turns on below this

const unsigned long PUMP_MAX_MS  = 5000;    // longest single watering
const unsigned long PUMP_REST_MS = 30000;   // pause so the water can soak in

bool pumpOn = false;
bool hasWatered = false;
unsigned long pumpStarted = 0;
unsigned long pumpStopped = 0;
int soilValue = 0;     // raw sensor reading 0-1023 (sent to the website)
int soilPercent = 0;   // moisture in %


bool fanOn = false;
bool sendNow = false;
unsigned long lastSend = 0;
const unsigned long SEND_INTERVAL = 2000;   // send data to the ESP8266 every 2 s

char espBuf[40];
byte espLen = 0;

float lastTemperature = 0;

// ==============================================================
// TEMPERATURE: averaged reading plus a calibration offset
// ==============================================================

// This number is ADDED to the TMP35 reading.
// Compare with a real thermometer and adjust it if needed.
const float TEMP_OFFSET_C = 0.0;

float readTemperature() {
  analogRead(tempPin);   // throw-away read so the ADC settles after switching pins
  delay(5);

  long sum = 0;
  for (int i = 0; i < 16; i++) {   // average 16 reads to remove noise
    sum += analogRead(tempPin);
    delay(2);
  }

  float reading = sum / 16.0;
  float voltage = reading * (5.0 / 1023.0);
  float rawC = voltage * 100.0;

  Serial.print("Temp uncorrected: ");
  Serial.print(rawC, 1);
  Serial.println(" C");

  return rawC + TEMP_OFFSET_C;
}

void closeRoof() {
  for (int angle = currentAngle; angle >= roofClosedAngle; angle--) {
    roof.write(angle);
    delay(20);
  }
  currentAngle = roofClosedAngle;
  roofIsOpen = false;
  sendNow = true;
  Serial.println("ROOF CLOSED");
}

void openRoof() {
  for (int angle = currentAngle; angle <= roofOpenAngle; angle++) {
    roof.write(angle);
    delay(20);
  }
  currentAngle = roofOpenAngle;
  roofIsOpen = true;
  sendNow = true;
  Serial.println("ROOF OPENED");
}

void remoteRoof(bool wantOpen) {
  // Same rule as the joystick: do not open the roof while it is raining.
  if (wantOpen && raining) {
    Serial.println("REMOTE ROOF OPEN BLOCKED - RAINING");
    return;
  }

  if (wantOpen && !roofIsOpen) openRoof();
  else if (!wantOpen && roofIsOpen) closeRoof();
}

void remoteDoor(bool wantOpen) {
  if (wantOpen == doorOpen) return;

  doorOpen = wantOpen;
  door.write(doorOpen ? openAngle : closedAngle);
  Serial.println(doorOpen ? "REMOTE DOOR OPENED" : "REMOTE DOOR CLOSED");
}

void setFan(bool on) {
  if (!HAS_FAN) return;

  fanOn = on;
  digitalWrite(fanPin, (on == FAN_ACTIVE_HIGH) ? HIGH : LOW);
  Serial.println(on ? "REMOTE FAN ON" : "REMOTE FAN OFF");

  // The relay/fan noise can freeze the LCD, so restart it
  delay(200);
  lcd.init();
  lcd.backlight();
}

void handleESPLine(const char* line) {
  bool handled = true;

  if      (strcmp(line, "CMD:DOOR:OPEN")  == 0) remoteDoor(true);
  else if (strcmp(line, "CMD:DOOR:CLOSE") == 0) remoteDoor(false);
  else if (strcmp(line, "CMD:ROOF:OPEN")  == 0) remoteRoof(true);
  else if (strcmp(line, "CMD:ROOF:CLOSE") == 0) remoteRoof(false);
  else if (strcmp(line, "CMD:FAN:ON")     == 0) setFan(true);
  else if (strcmp(line, "CMD:FAN:OFF")    == 0) setFan(false);
  else handled = false;   // PUMP commands, PONG, etc. are ignored

  if (handled) sendNow = true;   // report the new state quickly
}

// Reads lines from the ESP8266 without blocking.
void readESP() {
  while (Serial3.available()) {
    char c = Serial3.read();

    if (c == '\n') {
      espBuf[espLen] = 0;
      handleESPLine(espBuf);
      espLen = 0;
    } else if (c != '\r') {
      if (espLen < sizeof(espBuf) - 1) {
        espBuf[espLen++] = c;
      } else {
        espLen = 0;   // line too long: throw it away
      }
    }
  }
}

int readLight() {
  if (!HAS_LIGHT) return 0;

  analogRead(lightPin);   // throw-away read so the ADC settles after switching pins
  delay(5);

  long sum = 0;
  for (int i = 0; i < 10; i++) {
    sum += analogRead(lightPin);
    delay(5);
  }
  return sum / 10;
}

int readSoil() {
  if (!HAS_SOIL) return 0;

  analogRead(soilPin);   // throw-away read so the ADC settles after switching pins
  delay(5);
  return analogRead(soilPin);
}

// Website formula: 100 - round(raw / 1023 * 100)
int soilToPercent(int raw) {
  return 100 - (raw * 100L + 511) / 1023;
}

void setPump(bool on) {
  pumpOn = on;
  digitalWrite(pumpPin, (on != RELAY_ACTIVE_LOW) ? HIGH : LOW);
  Serial.println(on ? "PUMP ON" : "PUMP OFF");
  sendNow = true;   // report the new pump state quickly
}

void updatePump() {
  if (!HAS_SOIL) return;

  soilValue = readSoil();
  soilPercent = soilToPercent(soilValue);
  Serial.print("Soil: ");
  Serial.print(soilValue);
  Serial.print(" = ");
  Serial.print(soilPercent);
  Serial.println("%");

  if (pumpOn) {
    // Stop when wet enough, or after the time limit
    if (soilPercent >= PUMP_BELOW_PERCENT || millis() - pumpStarted >= PUMP_MAX_MS) {
      setPump(false);
      pumpStopped = millis();
    }
  } else if (soilPercent < PUMP_BELOW_PERCENT &&
             (!hasWatered || millis() - pumpStopped >= PUMP_REST_MS)) {
    // Soil is dry and the rest time is over: water
    setPump(true);
    pumpStarted = millis();
    hasWatered = true;
  }
}

void sendDataToESP(float temperature) {
  int light = readLight();

  Serial.print("Light: ");
  Serial.println(light);

  Serial3.print("DATA:T=");
  Serial3.print(temperature, 1);
  Serial3.print(";R=");
  Serial3.print(raining ? 1 : 0);
  Serial3.print(";L=");
  Serial3.print(light);
  Serial3.print(";S=");
  Serial3.print(soilValue);
  Serial3.print(";D=");
  Serial3.print(doorOpen ? 'O' : 'C');
  Serial3.print(";RF=");
  Serial3.print(roofIsOpen ? 'O' : 'C');
  Serial3.print(";F=");
  Serial3.print(fanOn ? 1 : 0);
  Serial3.print(";P=");
  Serial3.println(pumpOn ? 1 : 0);
}

// =========================
// RGB LED CONTROL
// =========================

void updateRGB(float temperature) {

  if (temperature < 20) {

    // BLUE
    analogWrite(redPin, 0);
    analogWrite(greenPin, 0);
    analogWrite(bluePin, 255);

  }

  else if (temperature > 20 && temperature < 30) {

    // GREEN
    analogWrite(redPin, 0);
    analogWrite(greenPin, 255);
    analogWrite(bluePin, 0);

  }

  else if (temperature > 30) {

    // RED
    analogWrite(redPin, 255);
    analogWrite(greenPin, 0);
    analogWrite(bluePin, 0);

  }

  else {

    // EXACTLY 20 OR 30
    analogWrite(redPin, 0);
    analogWrite(greenPin, 0);
    analogWrite(bluePin, 0);

  }
}

// =========================
// LCD UPDATE AND BUTTON
// =========================

void updateLCD(float temperature) {

  if (on % 2 == 0) {
    // Page 1: door, fan and temperature
    char top[17];
    snprintf(top, sizeof(top), "D:%-6s  F:%-3s ", doorOpen ? "OPEN" : "CLOSED", fanOn ? "ON" : "OFF");
    lcd.setCursor(0, 0);
    lcd.print(top);

    lcd.setCursor(0, 1);
    lcd.print("Temp: ");
    lcd.print(temperature, 1);
    lcd.write(byte(223));
    lcd.print("C   ");
  } else if (on % 2 == 1) {
    // Page 2: roof, soil and pump
    lcd.setCursor(0, 0);
    lcd.print("Roof: ");
    lcd.print(roofIsOpen ? "OPEN      " : "CLOSED    ");

    char line[17];
    snprintf(line, sizeof(line), "Soil:%3d%% P:%-4s", soilPercent, pumpOn ? "ON" : "OFF");
    lcd.setCursor(0, 1);
    lcd.print(line);
  }
}

void checkButton() {
  if (digitalRead(buttonPin) != LOW) return;

  delay(20);                                  // ignore very short touches
  if (digitalRead(buttonPin) != LOW) return;

  // A new press only after the button was let go for BUTTON_GAP_MS
  if (millis() - lastLow > BUTTON_GAP_MS) {
    on++;
    Serial.println("BUTTON PRESSED");
    lcd.clear();
    updateLCD(lastTemperature);
  }

  lastLow = millis();
}

// Like delay(), but still answers the button and the website
void waitAndListen(unsigned long ms) {
  unsigned long start = millis();
  while (millis() - start < ms) {
    checkButton();
    readESP();
  }
}

// =========================
// SETUP
// =========================

void setup() {

  Serial.begin(9600);

  // FIREBASE ADDITION: link to the ESP8266
  Serial3.begin(115200);

  Wire.begin();
#if defined(WIRE_HAS_TIMEOUT)
  Wire.setWireTimeout(3000, true);   // never hang if noise disturbs the LCD wires
#endif
  lcd.init();
  lcd.backlight();

  lcd.setCursor(0, 0);
  lcd.print("SMART HOME");
  lcd.setCursor(0, 1);
  lcd.print("SYSTEM READY");

  SPI.begin();
  pinMode(53, OUTPUT);
  rfid.PCD_Init();

  door.attach(doorPin);

  door.write(closedAngle);
  roof.write(roofClosedAngle);   
  roof.attach(roofPin);

  pinMode(buzzerPin, OUTPUT);
  noTone(buzzerPin);

  // RGB setup
  pinMode(redPin, OUTPUT);
  pinMode(greenPin, OUTPUT);
  pinMode(bluePin, OUTPUT);

  analogWrite(redPin, 0);
  analogWrite(greenPin, 0);
  analogWrite(bluePin, 0);

  // FIREBASE ADDITION: fan starts OFF
  if (HAS_FAN) {
    pinMode(fanPin, OUTPUT);
    digitalWrite(fanPin, FAN_ACTIVE_HIGH ? LOW : HIGH);
  }

  // Pump starts OFF
  digitalWrite(pumpPin, RELAY_ACTIVE_LOW ? HIGH : LOW);
  pinMode(pumpPin, OUTPUT);

  // LCD page button
  pinMode(buttonPin, INPUT_PULLUP);

  delay(2000);
  lcd.clear();

  Serial.println("SMART HOME SYSTEM READY");
}

// =========================
// MAIN LOOP
// =========================

void loop() {

  // FIREBASE ADDITION: handle commands from the website
  readESP();
  checkButton();

  // RFID DOOR CONTROL

  if (rfid.PICC_IsNewCardPresent() &&
      rfid.PICC_ReadCardSerial()) {

    bool authorized = true;

    if (rfid.uid.size != 4) {
      authorized = false;
    } else {

      for (byte i = 0; i < 4; i++) {
        if (rfid.uid.uidByte[i] != authorizedUID[i]) {
          authorized = false;
          break;
        }
      }
    }

    if (authorized) {

      doorOpen = !doorOpen;

      if (doorOpen) {
        door.write(openAngle);
        Serial.println("DOOR OPENED");
      } else {
        door.write(closedAngle);
        Serial.println("DOOR CLOSED");
      }

    } else {
      Serial.println("ACCESS DENIED");
    }

    rfid.PICC_HaltA();
    rfid.PCD_StopCrypto1();

    waitAndListen(1000);
  }

  // RAIN SENSOR AND BUZZER

  int rainValue = analogRead(rainPin);

  Serial.print("Rain Sensor Value: ");
  Serial.println(rainValue);

  if (rainValue < rainThreshold) {

    raining = true;

    tone(buzzerPin, 1000);

    Serial.println("RAIN DETECTED - BUZZER ON");

    if (roofIsOpen) {
      Serial.println("RAIN DETECTED - CLOSING ROOF");
      closeRoof();
    }

  } else {

    raining = false;
    noTone(buzzerPin);

    Serial.println("NO RAIN - BUZZER OFF");
  }

  // JOYSTICK ROOF CONTROL

  int joystickValue = analogRead(joystickPin);

  if (!raining) {

    // Joystick RIGHT - move to angle 0 (CLOSE ROOF)

    if (joystickValue > joystickRight && roofIsOpen) {

      Serial.println("CLOSING ROOF");

      for (int angle = currentAngle; angle >= roofClosedAngle; angle--) {
        roof.write(angle);
        delay(20);
      }

      currentAngle = roofClosedAngle;
      roofIsOpen = false;
      sendNow = true;

      Serial.println("ROOF CLOSED");
    }

    // Joystick LEFT - move to angle 90 (OPEN ROOF)

    else if (joystickValue < joystickLeft && !roofIsOpen) {

      Serial.println("OPENING ROOF");

      for (int angle = currentAngle; angle <= roofOpenAngle; angle++) {
        roof.write(angle);
        delay(20);
      }

      currentAngle = roofOpenAngle;
      roofIsOpen = true;
      sendNow = true;

      Serial.println("ROOF OPENED");
    }
  }

  // SOIL MOISTURE AND AUTOMATIC WATER PUMP

  updatePump();

  // TMP35 TEMPERATURE SENSOR

  lastTemperature = readTemperature();

  Serial.print("Temperature: ");
  Serial.print(lastTemperature, 1);
  Serial.println(" C");

  // RGB LED TEMPERATURE CONTROL

  updateRGB(lastTemperature);

  // LCD UPDATE

  updateLCD(lastTemperature);

  // FIREBASE ADDITION: send data to the ESP8266 every 2 s, or right after a command
  if (sendNow || millis() - lastSend >= SEND_INTERVAL) {
    sendNow = false;
    lastSend = millis();
    sendDataToESP(lastTemperature);
  }

  Serial.println("----------------------");

  waitAndListen(500);
}
