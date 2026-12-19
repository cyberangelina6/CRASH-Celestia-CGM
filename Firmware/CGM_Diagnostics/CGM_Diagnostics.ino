/*
  CYBER Celestia CGM - diagnostics: tests the LED stick and the 5 inputs on their own.
  Board: Arduino Nano ESP32
  IMPORTANT: Tools > Pin Numbering > "By GPIO number (legacy)"
  Library: "Adafruit NeoPixel"

  What you should see:
    LED stick: all 8 LEDs change colour every second: red, green, blue, white.
    Press the trigger (D2): the stick turns pink while held.
    Hold ADS (D3): the stick turns purple while held.
    Any input pressed: the Nano's orange light turns on.
  Serial Monitor (115200 baud) lists each input as "open" or "PRESSED" 5 times a second.

  This program doesn't move the mouse. Upload CelestiaCGM again when you're done.
*/

#include <Adafruit_NeoPixel.h>

const int LED_PIN = D7;
const int LED_COUNT = 8;
Adafruit_NeoPixel strip(LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);

const int NUM_INPUTS = 5;
const int pins[NUM_INPUTS] = {D2, D3, D4, D5, D6};
const char *names[NUM_INPUTS] = {"D2 trigger", "D3 ADS", "D4 reload", "D5 infuse", "D6 recenter"};

void setup() {
  Serial.begin(115200);
  for (int i = 0; i < NUM_INPUTS; i++) pinMode(pins[i], INPUT_PULLUP);
  pinMode(LED_BUILTIN, OUTPUT);
  strip.begin();
  strip.setBrightness(40);
  strip.clear();
  strip.show();
}

void loop() {
  unsigned long now = millis();
  bool pressed[NUM_INPUTS];
  bool any = false;
  for (int i = 0; i < NUM_INPUTS; i++) {
    pressed[i] = digitalRead(pins[i]) == LOW;
    if (pressed[i]) any = true;
  }
  digitalWrite(LED_BUILTIN, any ? HIGH : LOW);

  uint32_t c;
  if (pressed[0]) c = strip.Color(255, 40, 140);          // trigger: pink
  else if (pressed[1]) c = strip.Color(150, 0, 255);      // ADS: purple
  else {
    switch ((now / 1000) % 4) {
      case 0: c = strip.Color(255, 0, 0); break;          // red
      case 1: c = strip.Color(0, 255, 0); break;          // green
      case 2: c = strip.Color(0, 0, 255); break;          // blue
      default: c = strip.Color(255, 255, 255); break;     // white
    }
  }
  for (int i = 0; i < LED_COUNT; i++) strip.setPixelColor(i, c);
  strip.show();

  static unsigned long lastPrint = 0;
  if (now - lastPrint >= 200) {
    lastPrint = now;
    for (int i = 0; i < NUM_INPUTS; i++) {
      Serial.print(names[i]);
      Serial.print(pressed[i] ? ": PRESSED   " : ": open      ");
    }
    Serial.println();
  }
  delay(10);
}
