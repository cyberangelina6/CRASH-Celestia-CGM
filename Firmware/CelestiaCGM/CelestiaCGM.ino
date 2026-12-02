/*
  CYBER Celestia CGM - main program
  Board: Arduino Nano ESP32 (Tools > Board > Arduino ESP32 Boards > Arduino Nano ESP32)
  Library: "LSM6" by Pololu

  Wiring (every input: one leg to its pin, the other to GND)
    IMU:      VIN -> 3.3V, GND -> GND, SDA -> A4, SCL -> A5
    Trigger:  microswitch C -> GND, NO -> D2     (left click)
    ADS:      microswitch C -> GND, NO -> D3     (hold right click)
    Reload:   tactile button -> D4 and GND       (R)
    Infuse:   tactile button -> D5 and GND       (F)
    Recenter: tactile button -> D6 and GND       (sets "level" for leaning)
  Buttons that aren't wired yet do nothing, so it's safe to upload now.

  Plug it in holding the gun LEVEL and STILL for 2 seconds (orange LED on).

  Aiming: turn = mouse left/right, tilt = mouse up/down. Turns are measured
  against gravity, so aiming stays straight even if you hold the gun canted.
  Leaning: twist the gun left past LEAN_START_DEG to hold Q, right to hold E;
  untwist to let go.
*/

#include <Wire.h>
#include <LSM6.h>
#include "USB.h"
#include "USBHIDMouse.h"
#include "USBHIDKeyboard.h"

USBHIDMouse Mouse;
USBHIDKeyboard Keyboard;
LSM6 imu;

// ---------- settings you can change ----------
const float COUNTS_PER_DEG = 15.0;  // aim speed
const float DEADZONE_DPS = 2.0;     // tiny speeds are eased in, not cut off
const float SMOOTH_SLOW_HZ = 4.0;   // smoothing when aiming slowly (lower = steadier)
const float SMOOTH_FAST = 0.08;     // how fast smoothing drops away at speed
const int YAW_SIGN = -1;            // already checked on your build
const int PITCH_SIGN = -1;

const bool LEAN_ON = true;
const float LEAN_START_DEG = 20.0;  // twist this far to start leaning
const float LEAN_STOP_DEG = 14.0;   // untwist below this to stop (gap stops flicker)
const int LEAN_SIGN = 1;            // flip to -1 if twisting left gives E instead of Q
const char LEAN_LEFT_KEY = 'q';
const char LEAN_RIGHT_KEY = 'e';
const char RELOAD_KEY = 'r';
const char INFUSE_KEY = 'f';
// ----------------------------------------------

const float DPS_PER_LSB = 0.035;            // gyro at 1000 deg/s
const unsigned long SAMPLE_US = 1000;       // read the IMU every 1 ms
const unsigned long REPORT_US = 5000;       // send the mouse a move every 5 ms
const unsigned long DEBOUNCE_MS = 8;
const float ACC_SMOOTH_S = 0.12;            // gravity direction smoothing (lean response)

enum Kind { MOUSE_BTN, KEY_BTN, RECENTER_BTN };
struct Button {
  int pin;
  Kind kind;
  uint8_t code;
  bool down, lastRead;
  unsigned long changedAt;
};
Button buttons[] = {
  {D2, MOUSE_BTN, MOUSE_LEFT, false, false, 0},     // trigger
  {D3, MOUSE_BTN, MOUSE_RIGHT, false, false, 0},    // ADS
  {D4, KEY_BTN, (uint8_t)RELOAD_KEY, false, false, 0},
  {D5, KEY_BTN, (uint8_t)INFUSE_KEY, false, false, 0},
  {D6, RECENTER_BTN, 0, false, false, 0},
};
const int NUM_BUTTONS = sizeof(buttons) / sizeof(buttons[0]);

bool imuOk = false;
float bias[3] = {0, 0, 0};                  // gyro resting offset, raw counts
float up[3] = {0, 0, 1};                    // smoothed gravity direction ("up")
float levelSign = 1;                        // which way the board's z axis faces when level
float rollZero = 0;                         // twist angle that counts as level
float smoothYaw = 0, smoothPitch = 0;
float carryX = 0, carryY = 0;
int leaning = 0;                            // -1 left, 0 none, 1 right
unsigned long lastSample = 0, lastReport = 0, stillSince = 0;

float rollDeg() {                           // twist around the barrel, degrees
  return atan2(levelSign * up[1], levelSign * up[2]) * 180.0 / PI;
}

void recenter() { rollZero = rollDeg(); }

void onButton(Button &b, bool pressed) {
  switch (b.kind) {
    case MOUSE_BTN:
      if (pressed) Mouse.press(b.code); else Mouse.release(b.code);
      break;
    case KEY_BTN:
      if (pressed) Keyboard.press(b.code); else Keyboard.release(b.code);
      break;
    case RECENTER_BTN:
      if (pressed) recenter();
      break;
  }
}

void updateButton(Button &b) {
  bool pressed = digitalRead(b.pin) == LOW;
  unsigned long now = millis();
  if (pressed != b.lastRead) { b.lastRead = pressed; b.changedAt = now; }
  if (pressed != b.down && now - b.changedAt >= DEBOUNCE_MS) {
    b.down = pressed;
    onButton(b, pressed);
  }
}

void calibrate() {                          // hold level and still
  const int n = 1000;
  float g[3] = {0, 0, 0}, a[3] = {0, 0, 0};
  for (int i = 0; i < n; i++) {
    imu.read();
    g[0] += imu.g.x; g[1] += imu.g.y; g[2] += imu.g.z;
    a[0] += imu.a.x; a[1] += imu.a.y; a[2] += imu.a.z;
    delay(2);
  }
  for (int k = 0; k < 3; k++) bias[k] = g[k] / n;
  float an = sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
  if (an > 1) for (int k = 0; k < 3; k++) up[k] = a[k] / an;
  levelSign = up[2] >= 0 ? 1 : -1;
  recenter();
}

float easeIn(float rate) {
  float a = fabs(rate);
  if (a >= DEADZONE_DPS) return rate;
  float k = a / DEADZONE_DPS;
  return rate * k * k;
}

float smooth(float previous, float rate, float dt) {
  float cutoffHz = SMOOTH_SLOW_HZ + SMOOTH_FAST * fabs(rate) * 10.0;
  float tau = 1.0 / (2.0 * PI * cutoffHz);
  return previous + dt / (dt + tau) * (rate - previous);
}

int takeWhole(float &carry) {
  int whole = constrain((int)carry, -127, 127);
  carry -= whole;
  return whole;
}

void setLean(int dir) {
  if (dir == leaning) return;
  if (leaning == -1) Keyboard.release(LEAN_LEFT_KEY);
  if (leaning == 1) Keyboard.release(LEAN_RIGHT_KEY);
  if (dir == -1) Keyboard.press(LEAN_LEFT_KEY);
  if (dir == 1) Keyboard.press(LEAN_RIGHT_KEY);
  leaning = dir;
}

void setup() {
  for (int i = 0; i < NUM_BUTTONS; i++) pinMode(buttons[i].pin, INPUT_PULLUP);
  pinMode(LED_BUILTIN, OUTPUT);

  Mouse.begin();
  Keyboard.begin();
  USB.begin();
  delay(1000);

  Wire.begin();
  Wire.setClock(400000);
  imuOk = imu.init();
  if (imuOk) {
    imu.enableDefault();
    imu.writeReg(LSM6::CTRL2_G, 0b10001000);  // gyro 1.66 kHz, 1000 deg/s
    digitalWrite(LED_BUILTIN, HIGH);
    delay(300);
    calibrate();
    digitalWrite(LED_BUILTIN, LOW);
  }
  lastSample = lastReport = micros();
}

void loop() {
  for (int i = 0; i < NUM_BUTTONS; i++) updateButton(buttons[i]);

  if (!imuOk) {
    digitalWrite(LED_BUILTIN, (millis() / 250) % 2);   // blinking: check the IMU wires
    return;
  }

  unsigned long now = micros();
  if (now - lastSample >= SAMPLE_US) {
    float dt = (now - lastSample) / 1e6;
    lastSample = now;
    imu.read();

    // Gravity direction, smoothed so hand jolts don't throw it off
    float a[3] = {(float)imu.a.x, (float)imu.a.y, (float)imu.a.z};
    float an = sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    if (an > 1) {
      float k = dt / (dt + ACC_SMOOTH_S);
      for (int i = 0; i < 3; i++) up[i] += k * (a[i] / an - up[i]);
      float un = sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
      for (int i = 0; i < 3; i++) up[i] /= un;
    }

    // Turn rates in deg/s on the board's own axes
    float gx = (imu.g.x - bias[0]) * DPS_PER_LSB;
    float gy = (imu.g.y - bias[1]) * DPS_PER_LSB;
    float gz = (imu.g.z - bias[2]) * DPS_PER_LSB;

    // Turning = spin around "up"; tilting = spin around the level sideways
    // axis. Measuring against gravity keeps aim straight when the gun is canted.
    float yaw = levelSign * (gx * up[0] + gy * up[1] + gz * up[2]);
    float sideLen = sqrt(up[1] * up[1] + up[2] * up[2]);
    float pitch = sideLen > 0.3 ? levelSign * (gy * up[2] - gz * up[1]) / sideLen : gy;

    // Held still for a second? Slowly re-measure gyro drift.
    if (fabs(gx) < 1.0 && fabs(gy) < 1.0 && fabs(gz) < 1.0) {
      if (stillSince == 0) stillSince = millis();
      if (millis() - stillSince > 1000) {
        bias[0] += 0.0003 * (imu.g.x - bias[0]);
        bias[1] += 0.0003 * (imu.g.y - bias[1]);
        bias[2] += 0.0003 * (imu.g.z - bias[2]);
      }
    } else {
      stillSince = 0;
    }

    smoothYaw = smooth(smoothYaw, yaw, dt);
    smoothPitch = smooth(smoothPitch, pitch, dt);
    carryX += YAW_SIGN * easeIn(smoothYaw) * dt * COUNTS_PER_DEG;
    carryY += PITCH_SIGN * easeIn(smoothPitch) * dt * COUNTS_PER_DEG;

    if (LEAN_ON) {
      float roll = LEAN_SIGN * (rollDeg() - rollZero);
      if (leaning == 0 && roll < -LEAN_START_DEG) setLean(-1);
      else if (leaning == 0 && roll > LEAN_START_DEG) setLean(1);
      else if (leaning != 0 && fabs(roll) < LEAN_STOP_DEG) setLean(0);
    }
  }

  if (now - lastReport >= REPORT_US) {
    lastReport = now;
    int dx = takeWhole(carryX);
    int dy = takeWhole(carryY);
    if (dx != 0 || dy != 0) Mouse.move(dx, dy);
  }
}
