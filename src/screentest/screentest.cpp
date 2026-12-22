// Display test v2 for the Freenove ESP32 Mini TV (FNK0112).
// Result of v1: only GPIO19 = HIGH lights the panel (backlight active HIGH), but just a flash.
// This test keeps each state for 5 s with a big step number, to see whether the
// image stays on and whether a dimmer (PWM) backlight behaves differently.
//   1 = backlight PWM 20%  (red)
//   2 = backlight PWM 50%  (green)
//   3 = backlight 100% HIGH (blue)
//   4 = backlight HIGH + display re-init (white, top) / black (bottom)
//   5 = backlight OFF (should be black)
#include <Arduino.h>
#include <TFT_eSPI.h>

TFT_eSPI tft;
const int PIN_VCC = 21, PIN_BL = 19, BL_CH = 0;

void bl_pwm(int duty) {  // 0..255
  ledcSetup(BL_CH, 5000, 8);
  ledcAttachPin(PIN_BL, BL_CH);
  ledcWrite(BL_CH, duty);
}
void bl_digital(int level) {
  ledcDetachPin(PIN_BL);
  pinMode(PIN_BL, OUTPUT);
  digitalWrite(PIN_BL, level);
}
void screen(int n, uint16_t bg, uint16_t fg, const char *label) {
  tft.fillScreen(bg);
  tft.setTextColor(fg);
  tft.setTextDatum(MC_DATUM);
  tft.drawNumber(n, 120, 100, 8);        // 75 px digits
  tft.drawString(label, 120, 175, 4);
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n[screentest2] start");
  pinMode(PIN_VCC, OUTPUT);
  digitalWrite(PIN_VCC, LOW);   // panel power on (active LOW)
  pinMode(PIN_BL, OUTPUT);
  digitalWrite(PIN_BL, LOW);    // backlight off during init
  delay(200);
  tft.init();
  tft.setRotation(0);
}

void loop() {
  Serial.println("[screentest2] PASSO 1: PWM 20%, vermelho");
  screen(1, TFT_RED, TFT_WHITE, "PWM 20%");
  bl_pwm(51);
  delay(5000);

  Serial.println("[screentest2] PASSO 2: PWM 50%, verde");
  screen(2, TFT_GREEN, TFT_BLACK, "PWM 50%");
  bl_pwm(128);
  delay(5000);

  Serial.println("[screentest2] PASSO 3: HIGH 100%, azul");
  screen(3, TFT_BLUE, TFT_WHITE, "100%");
  bl_digital(HIGH);
  delay(5000);

  Serial.println("[screentest2] PASSO 4: HIGH + re-init, branco/preto");
  tft.init();
  tft.fillRect(0, 0, 240, 120, TFT_WHITE);
  tft.fillRect(0, 120, 240, 120, TFT_BLACK);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_BLACK);
  tft.drawNumber(4, 120, 60, 8);
  tft.setTextColor(TFT_WHITE);
  tft.drawString("re-init", 120, 180, 4);
  delay(5000);

  Serial.println("[screentest2] PASSO 5: backlight OFF");
  screen(5, TFT_YELLOW, TFT_BLACK, "OFF");
  bl_digital(LOW);
  delay(3000);
}
