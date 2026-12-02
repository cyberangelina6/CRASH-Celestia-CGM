/*
  CYBER Celestia CGM - first test: aiming + trigger + ADS   (v2: smoother aim)
  Board: Arduino Nano ESP32 (Tools > Board > Arduino ESP32 Boards > Arduino Nano ESP32)
  Library: "LSM6" by Pololu (Sketch > Include Library > Manage Libraries, search LSM6)

  Wiring (solder straight to the Nano's holes, no headers):
    IMU VIN -> 3.3V     IMU GND -> GND
    IMU SDA -> A4       IMU SCL -> A5
    Trigger microswitch: C (COM) -> GND, NO -> D2
    ADS microswitch:     C (COM) -> GND, NO -> D3

  Plug it in and keep it STILL for 2 seconds while the orange LED is on.
  Trigger = left click, ADS = right click. Unplugging always stops it.

  v2 changes: reads the gyro 1660 times a second over fast I2C, smooths
  slow aiming more than fast flicks (so small moves are steady and big moves
  have no lag), keeps slow movements instead of cutting them off, sends the
  mouse a steady 200 updates a second, and re-measures the gyro's drift
  whenever the gun is held still.
*/

#include <Wire.h>
#include <LSM6.h>
#include "USB.h"
#include "USBHIDMouse.h"

USBHIDMouse Mouse;
LSM6 imu;

// ---------- settings you can change ----------
const int PIN_TRIGGER = D2;
const int PIN_ADS = D3;

const float COUNTS_PER_DEG = 15.0;  // aim speed: mouse counts per degree you turn
const float DEADZONE_DPS = 2.0;     // below this speed, movement is eased in (not cut off)
const float SMOOTH_SLOW_HZ = 4.0;   // smoothing when aiming slowly: lower = steadier, more lag
const float SMOOTH_FAST = 0.08;     // how quickly smoothing drops away as you move faster

const int YAW_SIGN = -1;            // you've checked these: leave as they are
const int PITCH_SIGN = -1;
#define GYRO_YAW   imu.g.z
#define GYRO_PITCH imu.g.y
// ----------------------------------------------

const float DPS_PER_LSB = 0.035;            // 1000 deg/s range
const unsigned long SAMPLE_US = 1000;       // read the gyro every 1 ms
const unsigned long REPORT_US = 5000;       // send the mouse a move every 5 ms
const unsigned long DEBOUNCE_MS = 8;

bool imuOk = false;
float biasYaw = 0, biasPitch = 0;
float smoothYaw = 0, smoothPitch = 0;       // filtered turn rates, deg/s
float carryX = 0, carryY = 0;               // movement not yet sent (fractions kept)
unsigned long lastSample = 0, lastReport = 0, stillSince = 0;

struct Button {
  int pin;
  uint8_t mouseButton;
  bool down;
  bool lastRead;
  unsigned long changedAt;
};
Button trigger = {PIN_TRIGGER, MOUSE_LEFT, false, false, 0};
Button ads = {PIN_ADS, MOUSE_RIGHT, false, false, 0};

void updateButton(Button &b) {
  bool pressed = digitalRead(b.pin) == LOW;   // pressed switch connects the pin to GND
  unsigned long now = millis();
  if (pressed != b.lastRead) {                // still bouncing: restart the timer
    b.lastRead = pressed;
    b.changedAt = now;
  }
  if (pressed != b.down && now - b.changedAt >= DEBOUNCE_MS) {
    b.down = pressed;
    if (pressed) Mouse.press(b.mouseButton);
    else Mouse.release(b.mouseButton);
  }
}

void calibrate() {
  const int n = 1000;                         // about 2 seconds
  long sumYaw = 0, sumPitch = 0;
  for (int i = 0; i < n; i++) {
    imu.readGyro();
    sumYaw += GYRO_YAW;
    sumPitch += GYRO_PITCH;
    delay(2);
  }
  biasYaw = sumYaw / (float)n;
  biasPitch = sumPitch / (float)n;
}

// Soft deadzone: tiny speeds (hand shake) are scaled down smoothly instead of
// being dropped, so slow deliberate aiming still arrives where you point.
float easeIn(float rate) {
  float a = fabs(rate);
  if (a >= DEADZONE_DPS) return rate;
  float k = a / DEADZONE_DPS;
  return rate * k * k;
}

// Speed-dependent smoothing: heavy when slow (steady), light when fast (no lag).
float smooth(float previous, float rate, float dt) {
  float cutoffHz = SMOOTH_SLOW_HZ + SMOOTH_FAST * fabs(rate) * 10.0;
  float tau = 1.0 / (2.0 * PI * cutoffHz);
  float alpha = dt / (dt + tau);
  return previous + alpha * (rate - previous);
}

int takeWhole(float &carry) {
  int whole = (int)carry;                     // send whole counts, keep the rest
  whole = constrain(whole, -127, 127);
  carry -= whole;
  return whole;
}

void setup() {
  pinMode(PIN_TRIGGER, INPUT_PULLUP);
  pinMode(PIN_ADS, INPUT_PULLUP);
  pinMode(LED_BUILTIN, OUTPUT);

  Mouse.begin();
  USB.begin();
  delay(1000);                                // let the computer finish recognising it

  Wire.begin();
  Wire.setClock(400000);                      // fast I2C: quicker, fresher readings
  imuOk = imu.init();
  if (imuOk) {
    imu.enableDefault();
    imu.writeReg(LSM6::CTRL2_G, 0b10001000);  // gyro 1.66 kHz, 1000 deg/s
    digitalWrite(LED_BUILTIN, HIGH);          // hold still...
    delay(300);
    calibrate();
    digitalWrite(LED_BUILTIN, LOW);
  }
  lastSample = lastReport = micros();
}

void loop() {
  updateButton(trigger);
  updateButton(ads);

  if (!imuOk) {
    digitalWrite(LED_BUILTIN, (millis() / 250) % 2);   // blinking: check the IMU wires
    return;
  }

  unsigned long now = micros();
  if (now - lastSample >= SAMPLE_US) {
    float dt = (now - lastSample) / 1e6;
    lastSample = now;

    imu.readGyro();
    float yaw = (GYRO_YAW - biasYaw) * DPS_PER_LSB;       // degrees per second
    float pitch = (GYRO_PITCH - biasPitch) * DPS_PER_LSB;

    // Held still for a second? Slowly re-measure the drift so it never creeps.
    if (fabs(yaw) < 1.0 && fabs(pitch) < 1.0) {
      if (stillSince == 0) stillSince = millis();
      if (millis() - stillSince > 1000) {
        biasYaw += 0.0003 * (GYRO_YAW - biasYaw);     // gentle: slow aiming is not mistaken for drift
        biasPitch += 0.0003 * (GYRO_PITCH - biasPitch);
      }
    } else {
      stillSince = 0;
    }

    smoothYaw = smooth(smoothYaw, yaw, dt);
    smoothPitch = smooth(smoothPitch, pitch, dt);
    carryX += YAW_SIGN * easeIn(smoothYaw) * dt * COUNTS_PER_DEG;
    carryY += PITCH_SIGN * easeIn(smoothPitch) * dt * COUNTS_PER_DEG;
  }

  if (now - lastReport >= REPORT_US) {
    lastReport = now;
    int dx = takeWhole(carryX);
    int dy = takeWhole(carryY);
    if (dx != 0 || dy != 0) Mouse.move(dx, dy);
  }
}
