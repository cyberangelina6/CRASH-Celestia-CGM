/*
  CYBER Celestia CGM - main program
  Board: Arduino Nano ESP32 (Tools > Board > Arduino ESP32 Boards > Arduino Nano ESP32)
  IMPORTANT: Tools > Pin Numbering > "By GPIO number (legacy)", or the LEDs stay dark.
  Libraries: "LSM6" by Pololu, and "Adafruit NeoPixel" by Adafruit
            (Sketch > Include Library > Manage Libraries)

  Wiring (every input: one leg to its pin, the other to GND)
    IMU:      VIN -> 3.3V, GND -> GND, SDA -> A4, SCL -> A5
    Trigger:  microswitch C -> GND, NO -> D2     (left click)
    ADS:      microswitch C -> GND, NO -> D3     (hold right click)
    Reload:   tactile button -> D4 and GND       (R)
    Infuse:   tactile button -> D5 and GND       (F)
    Recenter: tactile button -> D6 and GND       (sets "level" for leaning)
    LED stick: DIN -> 330 ohm resistor -> D7, 5V -> VBUS, GND -> GND
  Buttons that aren't wired yet do nothing, so it's safe to upload now.

  Plug it in holding the gun LEVEL and STILL for 2 seconds (orange LED on).

  Aiming: turn = mouse left/right, tilt = mouse up/down. Turns are measured
  against gravity, so aiming stays straight even if you hold the gun canted.
  Leaning: twist the gun left past LEAN_START_DEG to hold Q, right to hold E;
  untwist to let go.

  Lights: soft pink breathing glow. Fire = flash (keeps flashing while held),
  ADS = brighter hot pink, reload = a light runs along the stick,
  infuse = lavender sparkle. While calibrating, the stick fills up one LED
  at a time. All red and blinking = IMU not found (check its wires).
  If the LEDs stay dark but everything else works, set
  Tools > Pin Numbering > "By GPIO number (legacy)" and upload again.
*/

#include <Wire.h>
#include <LSM6.h>
#include "USB.h"
#include "USBHIDMouse.h"
#include "USBHIDKeyboard.h"
#include <Adafruit_NeoPixel.h>

USBHIDMouse Mouse;
USBHIDKeyboard Keyboard;
LSM6 imu;

const int LED_PIN = D7;
const int LED_COUNT = 8;
Adafruit_NeoPixel strip(LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);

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

const uint8_t LED_BRIGHTNESS = 60;  // 0-255. 60 is plenty behind the window and keeps current low
const bool LED_REVERSE = false;     // flip if the reload light runs the wrong way
const unsigned long FIRE_REPEAT_MS = 110;  // flash again this often while the trigger is held
// ----------------------------------------------

const float DPS_PER_LSB = 0.035;            // gyro at 1000 deg/s
const unsigned long SAMPLE_US = 1000;       // read the IMU every 1 ms
const unsigned long REPORT_US = 5000;       // send the mouse a move every 5 ms
const unsigned long DEBOUNCE_MS = 8;
const float ACC_SMOOTH_S = 0.12;            // gravity direction smoothing (lean response)

enum Kind { MOUSE_BTN, KEY_BTN, RECENTER_BTN };
enum Fx { FX_NONE, FX_FIRE, FX_ADS, FX_RELOAD, FX_INFUSE };
struct Button {
  int pin;
  Kind kind;
  uint8_t code;
  Fx fx;
  bool down, lastRead;
  unsigned long changedAt;
};
Button buttons[] = {
  {D2, MOUSE_BTN, MOUSE_LEFT, FX_FIRE, false, false, 0},     // trigger
  {D3, MOUSE_BTN, MOUSE_RIGHT, FX_ADS, false, false, 0},     // ADS
  {D4, KEY_BTN, (uint8_t)RELOAD_KEY, FX_RELOAD, false, false, 0},
  {D5, KEY_BTN, (uint8_t)INFUSE_KEY, FX_INFUSE, false, false, 0},
  {D6, RECENTER_BTN, 0, FX_NONE, false, false, 0},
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

// Light effect state
float flash = 0;                            // 1 right after a shot, fades to 0
bool firing = false, aiming = false, reloading = false, infusing = false;
unsigned long lastFlash = 0, reloadStart = 0, infuseStart = 0, lastLed = 0;
const unsigned long RELOAD_MS = 650, INFUSE_MS = 900, LED_FRAME_MS = 20;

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
  unsigned long now = millis();
  switch (b.fx) {
    case FX_FIRE:
      firing = pressed;
      if (pressed) { flash = 1; lastFlash = now; }
      break;
    case FX_ADS:
      aiming = pressed;
      break;
    case FX_RELOAD:
      if (pressed) { reloading = true; reloadStart = now; }
      break;
    case FX_INFUSE:
      if (pressed) { infusing = true; infuseStart = now; }
      break;
    default:
      break;
  }
}

// ---------- lights ----------
uint8_t clamp255(float v) { return v <= 0 ? 0 : (v >= 255 ? 255 : (uint8_t)v); }

void setLed(int i, float r, float g, float b) {
  strip.setPixelColor(i, clamp255(r), clamp255(g), clamp255(b));
}

void fillLeds(float r, float g, float b) {
  for (int i = 0; i < LED_COUNT; i++) setLed(i, r, g, b);
  strip.show();
}

void updateLeds() {
  unsigned long now = millis();
  if (now - lastLed < LED_FRAME_MS) return;
  float dt = (now - lastLed) / 1000.0;
  lastLed = now;

  if (firing && now - lastFlash >= FIRE_REPEAT_MS) { flash = 1; lastFlash = now; }
  flash *= exp(-dt / 0.06);                 // flash fades in about a fifth of a second

  float reloadP = reloading ? (now - reloadStart) / (float)RELOAD_MS : 0;
  if (reloadP >= 1) { reloading = false; reloadP = 0; }
  float infuseP = infusing ? (now - infuseStart) / (float)INFUSE_MS : 0;
  if (infuseP >= 1) { infusing = false; infuseP = 0; }

  float breathe = 0.35 + 0.15 * sin(now / 3000.0 * 2 * PI);   // slow 3 s breath
  for (int i = 0; i < LED_COUNT; i++) {
    int pos = LED_REVERSE ? LED_COUNT - 1 - i : i;
    float r, g, b;
    if (aiming) { r = 255 * 0.85; g = 0; b = 150 * 0.85; }      // ADS: hot pink
    else { r = 255 * breathe; g = 40 * breathe; b = 120 * breathe; }   // idle: soft pink

    if (reloading) {                        // a bright spot runs along the stick
      float head = reloadP * (LED_COUNT + 2) - 1;
      float glow = 1 - fabs(pos - head) / 1.5;
      if (glow < 0) glow = 0;
      r = r * 0.3 + 255 * glow; g = g * 0.3 + 200 * glow; b = b * 0.3 + 230 * glow;
    }
    if (infusing) {                         // lavender sparkle that fades out
      float e = 1 - infuseP;
      bool spark = random(100) < 25;
      float ir = spark ? 90 : 160, ig = spark ? 220 : 70, ib = 255;
      r += (ir - r) * e; g += (ig - g) * e; b += (ib - b) * e;
    }
    if (flash > 0.01) {                     // shot: white-pink flash on top
      r += (255 - r) * flash; g += (190 - g) * flash; b += (230 - b) * flash;
    }
    setLed(i, r, g, b);
  }
  strip.show();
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
    if (i % (n / LED_COUNT) == 0) {         // fill the stick as calibration runs
      int lit = i / (n / LED_COUNT) + 1;
      for (int k = 0; k < LED_COUNT; k++) {
        if (k < lit) setLed(k, 120, 60, 90); else setLed(k, 0, 0, 0);
      }
      strip.show();
    }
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

  strip.begin();
  strip.setBrightness(LED_BRIGHTNESS);
  strip.clear();
  strip.show();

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
    flash = 1;                              // ready: one flash
  }
  lastSample = lastReport = micros();
}

void loop() {
  for (int i = 0; i < NUM_BUTTONS; i++) updateButton(buttons[i]);

  if (!imuOk) {
    bool on = (millis() / 250) % 2;
    digitalWrite(LED_BUILTIN, on);          // blinking: check the IMU wires
    static bool wasOn = false;
    if (on != wasOn) { wasOn = on; fillLeds(on ? 200 : 0, 0, 0); }
    return;
  }

  updateLeds();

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
