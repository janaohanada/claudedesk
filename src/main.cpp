// ClaudeDesk - Claude Code desk monitor
// Freenove ESP32 Mini TV (FNK0112): ESP32-WROOM-32E + ST7789 1.54" 240x240 IPS
//
// 5 dashboards (tap the touch key to switch, auto-rotation otherwise):
//   1 Geral  2 Weather & Relogio  3 Agentes  4 Usage  5 Mascote
// Boot: "Feliz Natal!" (hat + snow) only in December with a synced date,
//       otherwise a normal ClaudeDesk welcome screen.
// Wi-Fi + city are configured through a captive portal (AP "ClaudeDesk").
// The PC companion (companion/claudedesk_companion.py) pushes Claude Code state
// via HTTP POST /api/claude (or a UDP JSON packet on port 4210).
//
// The TV also serves the companion and one-line installers for macOS / Windows / Linux
// (http://claudedesk.local, /companion.py, /install-*.{sh,bat}, /setup), embedded at
// build time from companion/ and web/ by tools/embed_assets.py.
//
// Seasonal hats change automatically with the date (or are fixed on the web page).
// OTA: checks github.com/<repo>/releases/latest for version.txt + firmware.bin (tools/release.py).
//
// Touch key (GPIO32): tap = next screen, double tap = pin this screen / back to the cycle, hold 2 s on the Mascote screen = next pet,
// hold 10 s = forget Wi-Fi and reopen portal.
// v2.4: attention border when Claude waits for you, rest mode (dim backlight after 30 min without
// activity), streak + daily record, Tamagotchi hearts and a small celebration when a task ends.

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <WiFiUdp.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <TFT_eSPI.h>
#include <time.h>
#include "assets_gen.h"
#include <HTTPUpdate.h>
#include "github_ca.h"

// ---------------------------------------------------------------- hardware
#define TFT_VCC_PIN 21          // display power enable, active LOW (Freenove sketches)
#define TOUCH_PIN 32            // capacitive touch key (Freenove Sketch_02.2)
#define BOOT_KEY_PIN 0           // the physical BOOT button works as the same key
#define BL_PIN 19                // backlight, ACTIVE LOW (TFT_BACKLIGHT_ON=LOW)
#define BL_CH 4                  // LEDC channel (timer 2) for the backlight PWM
#define BL_FREQ 20000            // Hz: above hearing, far from the touch sensor's timing

static const char *DEVICE_NAME = "ClaudeDesk";
static const char *AP_NAME = "ClaudeDesk";
static const char *HOSTNAME = "claudedesk";
static const uint16_t UDP_PORT = 4210;
static const char *FW_VERSION = "2.4.1";

// ---------------------------------------------------------------- colours
constexpr uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}
const uint16_t C_BG = rgb(20, 20, 19);
const uint16_t C_PANEL = rgb(36, 35, 33);
const uint16_t C_LINE = rgb(60, 58, 54);
const uint16_t C_ORANGE = rgb(217, 119, 87);
const uint16_t C_ORANGE_D = rgb(120, 62, 44);
const uint16_t C_CREAM = rgb(240, 238, 230);
const uint16_t C_DIM = rgb(150, 147, 138);
const uint16_t C_GREEN = rgb(120, 196, 120);
const uint16_t C_RED = rgb(206, 52, 48);
const uint16_t C_BLUE = rgb(120, 170, 230);
const uint16_t C_YELLOW = rgb(245, 196, 80);
const uint16_t C_EYE = rgb(20, 20, 19);

// ---------------------------------------------------------------- globals
TFT_eSPI tft;
TFT_eSprite spr(&tft);
int STRIP_H = 120;   // screen is rendered in horizontal strips to save RAM
int OY = 0;          // y offset of the strip being rendered

WiFiManager wm;
WebServer server(80);
WiFiUDP udp;
Preferences prefs;

char cityBuf[48] = "Lisboa";
WiFiManagerParameter cityParam("city", "Cidade (para a meteorologia)", cityBuf, 47);
WiFiManagerParameter petParam("pet", "", "0", 2, "type='hidden'");
WiFiManagerParameter *petSelect = nullptr;   // raw HTML <select>, built at runtime

struct ClaudeState {
  int working = 0, done = 0, idle = 0;
  uint32_t tokens = 0, limit = 0;
  int pct = -1;            // session usage % (tokens vs limit)
  int blockPct = 0;        // elapsed time of 5h window %
  int resetMin = -1;       // minutes until 5h window resets
  int tasks = 0;           // tasks completed today
  int todoDone = 0, todoTotal = 0;
  char model[24] = "";
  char project[32] = "";
  char activity[48] = "";
  bool attn = false;       // Claude waits for the user (permission / question)
  int streak = -1;         // from the companion (-1 = old companion, unknown)
  int best = 0;
  bool activeToday = false;
  char today[12] = "";
  int inputIdle = -1;      // s since the last keyboard/mouse input on the computer
  char cv[12] = "";        // companion version
  uint32_t lastUpdate = 0;
  bool ever = false;
} cs;

// attention, rest mode, streak, hearts, celebration (v2.4)
bool attnDismissed = false;     // a tap hides the border until the next request
uint32_t lastActivity = 0;      // millis of the last Claude/computer/touch activity
uint32_t lastWorkMs = 0;        // millis of the last update with Claude working
bool resting = false;
bool swallowRelease = false;    // the press that woke the screen does nothing else
uint8_t brightPref = 100;       // % normal brightness
uint8_t restMin = 30;           // minutes without activity until rest (0 = never)
const uint8_t REST_BRIGHT = 10; // % while resting
float blLevel = 0;              // current backlight level 0..255 (fades to blTarget)
int blTarget = 255;
int stDay = 0, stLen = 0, stBest = 0;   // persistent streak (day number) and record
bool streakKnown = false;
uint32_t celebrateUntil = 0;
uint16_t toastCol = 0;
const char *toastSub = nullptr;

struct Weather {
  bool valid = false;
  float temp = 0, tmax = 0, tmin = 0, wind = 0;
  int hum = 0, code = 0;
  bool isDay = true;
  uint32_t fetched = 0;
} wx;

float geoLat = NAN, geoLon = NAN;
int32_t utcOffset = 0;        // seconds, from Open-Meteo (handles DST)
char cityName[48] = "";       // resolved name shown on screen
bool needGeocode = true;

enum Screen { SCR_GENERAL, SCR_WEATHER, SCR_AGENTS, SCR_USAGE, SCR_MASCOT, SCR_COUNT };
int screen = SCR_GENERAL;
uint32_t screenSince = 0;
uint32_t manualUntil = 0;
uint32_t frame = 0;
const uint32_t ROTATE_MS = 12000;
bool pinned = false;            // double tap: stay on this screen (no auto rotation, no auto jumps)
uint32_t pendingTapAt = 0;      // first tap of a possible double tap
const uint32_t DOUBLE_TAP_MS = 400;   // max gap between the 1st release and the 2nd press
uint32_t toastUntil = 0;        // short message at the bottom of the screen
const char *toastMsg = "";
bool attnShown();
int hearts();
int streakNow();

// boot splash
bool splashXmas = false;
bool splashNewYear = false;
const char *bootStatus = "";

// touch
int touchBase = 0;
// sampled by inputTask (own FreeRTOS task, every 15 ms) so short taps are never missed
volatile uint32_t holdMs = 0;      // how long the key has been held (0 = not pressed)
volatile uint8_t evTap = 0;        // short presses not handled yet
volatile uint8_t evLong = 0;       // 1-3 s presses not handled yet
volatile bool evReset = false;     // held 10 s

// particles: snow on the Christmas splash, confetti on the mascot "done" screen
struct Flake { float x, y, v; uint8_t r; };
Flake flakes[36];

// ---------------------------------------------------------------- draw helpers (strip aware)
inline void fRect(int x, int y, int w, int h, uint16_t c) { spr.fillRect(x, y - OY, w, h, c); }
inline void fRRect(int x, int y, int w, int h, int r, uint16_t c) { spr.fillRoundRect(x, y - OY, w, h, r, c); }
inline void dRRect(int x, int y, int w, int h, int r, uint16_t c) { spr.drawRoundRect(x, y - OY, w, h, r, c); }
inline void fCircle(int x, int y, int r, uint16_t c) { spr.fillCircle(x, y - OY, r, c); }
inline void dCircle(int x, int y, int r, uint16_t c) { spr.drawCircle(x, y - OY, r, c); }
inline void hLine(int x, int y, int w, uint16_t c) { spr.drawFastHLine(x, y - OY, w, c); }
inline void dLine(int x0, int y0, int x1, int y1, uint16_t c) { spr.drawLine(x0, y0 - OY, x1, y1 - OY, c); }
inline void fTri(int x0, int y0, int x1, int y1, int x2, int y2, uint16_t c) {
  spr.fillTriangle(x0, y0 - OY, x1, y1 - OY, x2, y2 - OY, c);
}
void txt(const char *s, int x, int y, uint16_t c, uint8_t datum, int font) {
  spr.setFreeFont(NULL);
  spr.setTextFont(font);
  spr.setTextColor(c);
  spr.setTextDatum(datum);
  spr.drawString(s, x, y - OY);
}
void txtF(const char *s, int x, int y, uint16_t c, uint8_t datum, const GFXfont *f) {
  spr.setFreeFont(f);
  spr.setTextColor(c);
  spr.setTextDatum(datum);
  spr.drawString(s, x, y - OY);
  spr.setFreeFont(NULL);
}
int txtWidth(const char *s, int font) {
  spr.setFreeFont(NULL);
  spr.setTextFont(font);
  return spr.textWidth(s);
}
// copy s into out, truncated with ".." so it fits maxW pixels
void fitText(const char *s, char *out, size_t outSz, int font, int maxW) {
  strlcpy(out, s, outSz);
  if (txtWidth(out, font) <= maxW) return;
  size_t n = strlen(out);
  while (n > 0) {
    out[--n] = 0;
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%s..", out);
    if (txtWidth(tmp, font) <= maxW) { strlcpy(out, tmp, outSz); return; }
  }
}
// small degree sign after a number drawn with TC/TL datum
void degree(int x, int y, int r) {
  dCircle(x, y, r, C_ORANGE);
  dCircle(x, y, r - 1, C_ORANGE);
}

void renderFrame(void (*fn)()) {
  for (OY = 0; OY < 240; OY += STRIP_H) {
    spr.fillSprite(C_BG);
    fn();
    spr.pushSprite(0, OY);
  }
  OY = 0;
}

// ---------------------------------------------------------------- mascots (pixel art, 12x9 grid)
// chars: X body, D dark accent, W white/belly, N nose/beak, E eye, T tongue, w whiskers, . empty
enum Mood { M_IDLE, M_WORK, M_DONE, M_SLEEP };
const uint16_t C_PINK = rgb(240, 140, 160);
const uint16_t C_BUBBLE = rgb(170, 215, 240);

enum PetFlags : uint8_t {
  F_LEGS = 1,     // rows 7-8 are legs (hidden behind the keyboard, animated when walking)
  F_ARMS = 2,     // rows 4-5 outer cells are arms/flippers, raised when celebrating
  F_FLAP = 4,     // alternate frame = wings up: flaps when working/celebrating, sometimes when idle
  F_BUBBLES = 8,  // fish: bubbles rising from the mouth
  F_SWIM = 16,    // alternate frame (tail) also wiggles slowly when idle
};

struct Pet {
  const char *name;      // shown on the TFT (ASCII only)
  const char *webName;   // shown on web pages (HTML)
  const char *rows[9];
  uint8_t altFrom, altN; // alternate pose replaces rows altFrom .. altFrom+altN-1
  const char *alt[4];
  uint16_t body, dark, white, nose, eyeBg;
  uint8_t hatCol, hatW, hatRow;  // Santa hat placement, in grid cells
  uint8_t flags;
};

const Pet PETS[] = {
  {"Cao", "C&atilde;o",
   {"..XXXXXXXX..",
    ".DXXXXXXXXD.",
    "DDXEXXXXEXDD",
    "DDXXXWWXXXDD",
    "DD.XWNNWX.DD",
    "...XWTTWX...",
    "..XXXXXXXX..",
    "..X.X..X.X..",
    "..W.W..W.W.."},
   7, 2, {".X..X..X..X.", ".W..W..W..W."},
   rgb(200, 145, 85), rgb(110, 70, 40), C_CREAM, rgb(25, 25, 25), rgb(200, 145, 85), 2, 8, 0, F_LEGS},
  {"Gato", "Gato",
   {"..X......X..",
    "..XX....XX..",
    "..XXXXXXXX..",
    "w.XEXXXXEX.w",
    "wwXXXNNXXXww",
    "..XXXXXXXX.D",
    "..XXXXXXXXD.",
    "..X.X..X.X..",
    "..X.X..X.X.."},
   7, 2, {".X..X..X..X.", ".X..X..X..X."},
   rgb(160, 160, 172), rgb(100, 100, 112), C_CREAM, C_PINK, rgb(160, 160, 172), 2, 8, 0, F_LEGS},
  {"Pinguim", "Pinguim",
   {"...XXXXXX...",
    "..XXXXXXXX..",
    "..XWEWWEWX..",
    "..XWWNNWWX..",
    ".XXWWWWWWXX.",
    "XXXWWWWWWXXX",
    "..XWWWWWWX..",
    "..XXXXXXXX..",
    "...NN..NN..."},
   7, 2, {"..XXXXXXXX..", "..NN....NN.."},
   rgb(70, 86, 120), rgb(40, 50, 70), C_CREAM, rgb(245, 170, 60), C_CREAM, 3, 6, 0, F_LEGS | F_ARMS},
  {"Raposa", "Raposa",
   {"..X......X..",
    "..XD....DX..",
    "..XXXXXXXX..",
    "..XEXXXXEX..",
    ".WWWXXXXWWW.",
    "..WWWNNWWW.W",
    "..XXWWWWXXXX",
    "..D.D..D.D..",
    "..D.D..D.D.."},
   7, 2, {".D..D..D..D.", ".D..D..D..D."},
   rgb(232, 122, 52), rgb(70, 45, 35), C_CREAM, rgb(25, 25, 25), rgb(232, 122, 52), 2, 8, 0, F_LEGS},
  {"Peixe", "Peixe",
   {"............",
    ".....DD.....",
    "...XXXXXX...",
    "D.XXWXXXEXX.",
    "DDXXWXXXXXXX",
    "D.XXWXXXXXN.",
    "...XXXXXX...",
    "....DD......",
    "............"},
   3, 3, {".DXXWXXXEXX.", ".DXXWXXXXXXX", ".DXXWXXXXXN."},
   rgb(80, 180, 210), rgb(40, 110, 150), C_CREAM, rgb(40, 110, 150), rgb(80, 180, 210), 3, 6, 2,
   F_BUBBLES | F_SWIM},
  {"Passaro", "P&aacute;ssaro",
   {".....XX.....",
    "...XXXXXX...",
    "..XXEXXEXX..",
    "..XXXNNXXX..",
    ".DXXWWWWXXD.",
    "DDXWWWWWWXDD",
    "..XXWWWWXX..",
    "....N..N....",
    "...NN..NN..."},
   2, 4, {"D.XXEXXEXX.D", "DDXXXNNXXXDD", ".DXXWWWWXXD.", "..XWWWWWWX.."},
   rgb(95, 155, 225), rgb(50, 90, 160), C_CREAM, rgb(245, 170, 60), rgb(95, 155, 225), 3, 6, 0,
   F_LEGS | F_FLAP},
};
const int PET_COUNT = sizeof(PETS) / sizeof(PETS[0]);
int petIdx = 0;   // 0 = Cao (default)

uint16_t petColor(const Pet &m, char ch) {
  switch (ch) {
    case 'D': return m.dark;
    case 'W': return m.white;
    case 'N': return m.nose;
    case 'T': return C_PINK;
    case 'w': return C_DIM;
    case 'E': return C_EYE;
    default: return m.body;
  }
}

// ---------------------------------------------------------------- seasonal hats
bool localTm(struct tm &t);
enum Hat : uint8_t { HAT_NONE, HAT_SANTA, HAT_PARTY, HAT_HEARTS, HAT_JESTER, HAT_BUNNY, HAT_STRAW,
                     HAT_SUN, HAT_WITCH, HAT_COUNT };
const char *HAT_WEB[HAT_COUNT] = {
    "Sem chap&eacute;u", "Gorro de Natal (1-30 dez)", "Chap&eacute;u de festa (Ano Novo, 31 dez - 6 jan)",
    "Cora&ccedil;&otilde;es (S. Valentim, 10-14 fev)", "Bobo da corte (Carnaval)",
    "Orelhas de coelho (P&aacute;scoa)", "Chap&eacute;u de palha (Santos Populares, junho)",
    "&Oacute;culos de sol (julho e agosto)", "Chap&eacute;u de bruxa (Halloween, 20-31 out)"};
uint8_t hatPref = 0;   // 0 = automatic (by date), 1 = never, 2.. = always hat (hatPref - 1)

int ydayOf(int y, int mon, int d) {   // 0-based day of year, like tm_yday
  static const int cum[] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
  bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
  return cum[mon - 1] + d - 1 + ((leap && mon > 2) ? 1 : 0);
}
int easterYday(int y) {   // anonymous Gregorian algorithm
  int a = y % 19, b = y / 100, c = y % 100, d = b / 4, e = b % 4, f = (b + 8) / 25, g = (b - f + 1) / 3;
  int h = (19 * a + b - d - g + 15) % 30, i = c / 4, k = c % 4, l = (32 + 2 * e + 2 * i - h - k) % 7;
  int m = (a + 11 * h + 22 * l) / 451;
  int month = (h + l - 7 * m + 114) / 31, day = ((h + l - 7 * m + 114) % 31) + 1;
  return ydayOf(y, month, day);
}
uint8_t seasonalHat() {
  struct tm t;
  if (!localTm(t)) return HAT_NONE;
  int m = t.tm_mon + 1, d = t.tm_mday, yd = t.tm_yday, e = easterYday(t.tm_year + 1900);
  if ((m == 12 && d == 31) || (m == 1 && d <= 6)) return HAT_PARTY;
  if (m == 12) return HAT_SANTA;
  if (yd >= e - 50 && yd <= e - 47) return HAT_JESTER;   // Saturday .. Carnival Tuesday
  if (yd >= e - 2 && yd <= e + 1) return HAT_BUNNY;      // Good Friday .. Easter Monday
  if (m == 2 && d >= 10 && d <= 14) return HAT_HEARTS;
  if (m == 6) return HAT_STRAW;
  if (m == 7 || m == 8) return HAT_SUN;
  if (m == 10 && d >= 20) return HAT_WITCH;
  return HAT_NONE;
}
uint8_t activeHat() {
  if (hatPref == 0) return seasonalHat();
  if (hatPref == 1) return HAT_NONE;
  return hatPref - 1 < HAT_COUNT ? hatPref - 1 : HAT_NONE;
}
void setHatPref(int v) {
  if (v < 0 || v > HAT_COUNT) return;
  hatPref = v;
  prefs.putUChar("hat", hatPref);
}

void drawHeart(int xc, int yc, int s, uint16_t c) {
  int r = max(1, s / 2);
  fCircle(xc - r, yc, r, c);
  fCircle(xc + r, yc, r, c);
  fTri(xc - 2 * r, yc + r / 2, xc + 2 * r, yc + r / 2, xc, yc + 2 * r + r / 2, c);
}

// hx,hw = hat column start/width in px, hy = top of the head in px
void drawHat(uint8_t kind, int hx, int hw, int hy, int p) {
  const uint16_t PURPLE = rgb(120, 70, 170), PURPLE_D = rgb(60, 35, 90), STRAW = rgb(228, 192, 112),
                 STRAW_D = rgb(180, 140, 70);
  int cx = hx + hw / 2;
  switch (kind) {
    case HAT_SANTA:
      fTri(hx + p / 2, hy, hx + hw - p / 2, hy, hx + hw + p * 2, hy - 5 * p, C_RED);
      fRRect(hx - p / 2, hy - p, hw + p, p + p / 2, p / 2, C_CREAM);
      fCircle(hx + hw + p * 2, hy - 5 * p, p, C_CREAM);
      break;
    case HAT_PARTY: {
      int ax = cx + p, ay = hy - 5 * p;
      fTri(cx - 2 * p, hy, cx + 2 * p, hy, ax, ay, C_BLUE);
      fCircle(cx - p / 2, hy - p, max(1, p / 3), C_YELLOW);
      fCircle(cx + p, hy - 2 * p, max(1, p / 3), C_CREAM);
      fCircle(cx + p / 3, hy - 3 * p, max(1, p / 3), C_YELLOW);
      uint16_t pom = (frame / 4) % 2 ? C_YELLOW : C_ORANGE;
      fCircle(ax, ay, max(2, p * 3 / 4), pom);
      break;
    }
    case HAT_HEARTS: {
      fRect(hx, hy - p / 2, hw, max(1, p / 2), C_RED);
      int bob = (int)(sinf(frame * 0.3f) * p / 2);
      for (int i = -1; i <= 1; i += 2) {
        int bx = cx + i * 2 * p, by = hy - 4 * p + (i > 0 ? bob : -bob);
        dLine(cx + i * p, hy - p / 2, bx, by + p, C_LINE);
        drawHeart(bx, by, p + p / 3, i > 0 ? C_PINK : C_RED);
      }
      break;
    }
    case HAT_JESTER: {
      fTri(hx, hy - p, cx, hy - p, hx - 2 * p, hy - 5 * p, PURPLE);
      fTri(cx, hy - p, hx + hw, hy - p, hx + hw + 2 * p, hy - 5 * p, C_GREEN);
      fRect(hx - p / 2, hy - p - p / 2, hw + p, p + p / 2, C_YELLOW);
      for (int i = 0; i < hw / p; i += 2) fRect(hx + i * p, hy - p - p / 2, p, p + p / 2, C_RED);
      int jig = (frame / 3) % 2;
      fCircle(hx - 2 * p, hy - 5 * p + jig, max(2, p * 2 / 3), C_YELLOW);
      fCircle(hx + hw + 2 * p, hy - 5 * p + (1 - jig), max(2, p * 2 / 3), C_YELLOW);
      break;
    }
    case HAT_BUNNY: {
      int wig = ((frame / 10) % 6 == 0) ? p / 2 : 0;   // an ear twitches now and then
      int ex[2] = {cx - 3 * p, cx + p};
      for (int i = 0; i < 2; i++) {
        int top = hy - 6 * p + (i == 1 ? wig : 0);
        fRRect(ex[i], top, 2 * p, hy - top + p / 2, p, C_CREAM);
        fRRect(ex[i] + p / 2, top + p, p, hy - top - p, p / 2, C_PINK);
      }
      break;
    }
    case HAT_STRAW:
      fRRect(hx + p, hy - 3 * p, hw - 2 * p, 3 * p, p / 2, STRAW);
      fRect(hx + p, hy - 2 * p + p / 3, hw - 2 * p, max(1, p * 2 / 3), C_RED);
      fRRect(hx - 2 * p, hy - p, hw + 4 * p, p + p / 2, p / 2, STRAW);
      hLine(hx - 2 * p + p / 2, hy + p / 4, hw + 3 * p, STRAW_D);
      break;
    case HAT_WITCH:
      fTri(hx + p, hy - p, hx + hw - p, hy - p, cx + 3 * p, hy - 6 * p, PURPLE_D);
      fRect(hx + p + p / 2, hy - 2 * p - p / 3, hw - 3 * p, p, C_ORANGE);
      fRect(cx - p / 2, hy - 2 * p - p / 3, p, p, C_YELLOW);
      fRRect(hx - 2 * p, hy - p - p / 3, hw + 4 * p, p, p / 2, PURPLE_D);
      break;
    default:
      break;
  }
}

// x,y = top-left of the 12x9 grid, p = pixel size
// legs=false hides the legs (used when the pet sits behind the keyboard)
void drawPet(int x, int y, int p, Mood mood, uint8_t hat, bool legs = true) {
  const Pet &m = PETS[petIdx];
  bool useAlt = false;
  if (mood == M_WORK) useAlt = (frame / 2) % 2;
  else if (mood == M_DONE) useAlt = (m.flags & (F_FLAP | F_SWIM)) && (frame / 2) % 2;
  else if (mood == M_IDLE) useAlt = ((m.flags & F_FLAP) && (frame % 50) >= 40 && (frame / 2) % 2) ||
                                   ((m.flags & F_SWIM) && (frame / 6) % 2);
  else if (mood == M_SLEEP) useAlt = (m.flags & F_SWIM) && (frame / 16) % 2;
  bool armsUp = (m.flags & F_ARMS) && mood == M_DONE && ((frame / 3) % 2);
  bool closed = (mood == M_SLEEP) || (mood == M_IDLE && (frame % 40) < 2);
  bool happy = mood == M_DONE;
  bool tongue = mood == M_WORK || mood == M_DONE;
  if (mood == M_WORK && useAlt) y -= p / 2 + 1;   // bounce while working
  int eTop = -1, eBot = -1;
  for (int r = 0; r < 9; r++)
    if (strchr(m.rows[r], 'E')) { if (eTop < 0) eTop = r; eBot = r; }
  for (int r = 0; r < 9; r++) {
    if (r >= 7 && !legs && (m.flags & F_LEGS)) continue;
    const char *row = m.rows[r];
    if (useAlt && r >= m.altFrom && r < m.altFrom + m.altN) row = m.alt[r - m.altFrom];
    for (int c = 0; c < 12; c++) {
      char ch = row[c];
      if (ch == '.') continue;
      if (armsUp && (r == 4 || r == 5) && (c < 2 || c > 9)) continue;  // arms raised instead
      int px = x + c * p, py = y + r * p;
      if (ch == 'E') {
        if (closed) {        // eyes shut: thin line at the bottom
          fRect(px, py, p, p, m.eyeBg);
          if (r == eBot) fRect(px, py + p / 2, p, p - p / 2, C_EYE);
        } else if (happy) {  // happy eyes: thin line at the top
          fRect(px, py, p, p, m.eyeBg);
          if (r == eTop) fRect(px, py, p, (p + 1) / 2, C_EYE);
        } else {
          fRect(px, py, p, p, C_EYE);
        }
        continue;
      }
      if (ch == 'T' && !tongue) ch = 'W';
      fRect(px, py, p, p, petColor(m, ch));
    }
  }
  if (armsUp) {             // celebrate: arms up
    fRect(x + 0 * p, y + 2 * p, p, 2 * p, m.body);
    fRect(x + 1 * p, y + 3 * p, p, 2 * p, m.body);
    fRect(x + 11 * p, y + 2 * p, p, 2 * p, m.body);
    fRect(x + 10 * p, y + 3 * p, p, 2 * p, m.body);
  }
  if (m.flags & F_BUBBLES) {  // bubbles rising from the mouth
    int speed = mood == M_SLEEP ? 1 : (mood == M_IDLE ? 2 : 4);
    int n = mood == M_DONE ? 4 : 3;
    for (int i = 0; i < n; i++) {
      int t = (int)((frame * speed / 2 + i * 17) % 48);   // 0..47 = age of the bubble
      int bx = x + 11 * p + (int)(sinf((frame + i * 23) * 0.15f) * p / 3);
      int by = y + 4 * p - t * p / 8;
      int br = max(1, p / 5 + t * p / 120);
      dCircle(bx, by, br, C_BUBBLE);
      if (br > 2) fCircle(bx - br / 3, by - br / 3, max(1, br / 4), C_CREAM);
    }
  }
  if (hat == HAT_SUN && eTop >= 0) {   // sunglasses over the eyes
    const char *er = (useAlt && eTop >= m.altFrom && eTop < m.altFrom + m.altN) ? m.alt[eTop - m.altFrom] : m.rows[eTop];
    int ey = y + eTop * p - p / 4, prev = -1;
    for (int c = 0; c < 12; c++) {
      if (er[c] != 'E') continue;
      int lx = x + c * p - p / 2;
      fRRect(lx, ey, 2 * p, p + p / 2, max(1, p / 3), rgb(25, 25, 35));
      fRect(lx + p / 3, ey + p / 4, max(1, p / 3), max(1, p / 3), C_CREAM);
      if (prev >= 0) fRect(prev, ey + p / 3, lx - prev, max(1, p / 4), rgb(25, 25, 35));
      else if (m.flags & F_BUBBLES) fRect(x + 3 * p, ey + p / 3, lx - x - 3 * p, max(1, p / 4), rgb(25, 25, 35));
      prev = lx + 2 * p;
    }
  } else if (hat) {
    drawHat(hat, x + m.hatCol * p, m.hatW * p, y + m.hatRow * p, p);
  }
}

// small twinkling 4-point star
void drawStar(int x, int y, int s, uint16_t c) {
  fRect(x - s, y, 2 * s + 1, 1, c);
  fRect(x, y - s, 1, 2 * s + 1, c);
  fRect(x - 1, y - 1, 3, 3, c);
}
bool celebrating() { return millis() < celebrateUntil; }
// stars around a pet drawn at (x, y), w x h pixels
void drawCelebration(int x, int y, int w, int h) {
  static const int8_t P[4][2] = {{-8, 10}, {104, 0}, {-4, 70}, {108, 62}};
  static const uint16_t cols[] = {C_YELLOW, C_CREAM, C_ORANGE, C_YELLOW};
  for (int i = 0; i < 4; i++) {
    if (((frame + i * 3) / 2) % 3 == 0) continue;   // twinkle
    int sx = x + P[i][0] * w / 100, sy = y + P[i][1] * h / 100;
    drawStar(sx, sy, ((frame / 2 + i) % 2) ? 3 : 2, cols[i]);
  }
}
// "!" speech bubble (attention)
void drawBang(int cx, int cy, int r) {
  bool on = (frame / 4) % 2;
  fCircle(cx, cy, r, on ? C_ORANGE : C_YELLOW);
  fTri(cx - r / 2, cy + r - 2, cx + 1, cy + r - 2, cx - r, cy + r + r / 2, on ? C_ORANGE : C_YELLOW);
  txt("!", cx + 1, cy - (r > 9 ? 12 : 7), C_BG, TC_DATUM, r > 9 ? 4 : 2);
}
// little flame (streak)
void drawFlame(int x, int y) {   // ~7x10 px, top-left at x,y
  fCircle(x + 3, y + 6, 3, C_ORANGE);
  fTri(x, y + 6, x + 6, y + 6, x + 3, y, C_ORANGE);
  fCircle(x + 3, y + 7, 1, C_YELLOW);
}

void setPet(int i) {
  if (i < 0 || i >= PET_COUNT) return;
  petIdx = i;
  prefs.putUChar("pet2", (uint8_t)i);   // "pet2": v2.1 list (Clawd removed, Cao = 0)
  Serial.printf("[pet] %s\n", PETS[i].name);
}

// ---------------------------------------------------------------- particles
void initFlakes() {
  for (auto &f : flakes) {
    f.x = random(240);
    f.y = random(240);
    f.v = 0.6f + random(100) / 70.0f;
    f.r = random(3) == 0 ? 2 : 1;
  }
}
void updateFlakes(float speed) {
  for (auto &f : flakes) {
    f.y += f.v * speed;
    f.x += sinf((frame + f.v * 50) * 0.08f) * 0.4f;
    if (f.y > 242) { f.y = -3; f.x = random(240); }
  }
}
void drawSnow() {
  for (auto &f : flakes) fCircle((int)f.x, (int)f.y, f.r, f.r == 2 ? C_CREAM : C_DIM);
}
void drawConfetti() {
  static const uint16_t cols[] = {C_ORANGE, C_YELLOW, C_GREEN, C_BLUE, C_CREAM};
  int i = 0;
  for (auto &f : flakes) {
    uint16_t c = cols[i++ % 5];
    if ((i + frame / 3) % 2) fRect((int)f.x, (int)f.y, 4, 2, c);
    else fRect((int)f.x + 1, (int)f.y - 1, 2, 4, c);
  }
}

// ---------------------------------------------------------------- time helpers
static const char *DOW[] = {"Dom", "Seg", "Ter", "Qua", "Qui", "Sex", "Sab"};
static const char *MON[] = {"Jan", "Fev", "Mar", "Abr", "Mai", "Jun",
                            "Jul", "Ago", "Set", "Out", "Nov", "Dez"};
bool localTm(struct tm &t) {
  time_t now = time(nullptr);
  if (now < 1700000000) return false;   // not synced yet
  now += utcOffset;
  gmtime_r(&now, &t);
  return true;
}
bool isDecemberSynced() {
  struct tm t;
  return localTm(t) && t.tm_mon == 11;
}

// ---------------------------------------------------------------- formatting
void fmtTok(uint32_t v, char *out, size_t n) {
  if (v >= 1000000) snprintf(out, n, "%.1fM", v / 1e6);
  else if (v >= 1000) snprintf(out, n, "%.0fk", v / 1e3);
  else snprintf(out, n, "%u", (unsigned)v);
}
bool claudeOnline() { return cs.ever && (millis() - cs.lastUpdate) < 90000; }
bool attnShown() { return claudeOnline() && cs.attn && !attnDismissed; }
int usagePct() {
  if (cs.pct >= 0) return cs.pct;
  if (cs.limit > 0) return (int)((uint64_t)cs.tokens * 100 / cs.limit);
  return -1;
}
Mood currentMood() {
  if (!claudeOnline()) return M_SLEEP;
  if (cs.working > 0) return M_WORK;
  if (cs.done > 0) return M_DONE;
  return M_SLEEP;   // idle -> the pet naps
}
const char *stateName() {
  if (!claudeOnline()) return "OFFLINE";
  if (cs.attn) return "ATENCAO";
  return cs.working > 0 ? "WORKING" : cs.done > 0 ? "DONE" : "IDLE";
}
uint16_t stateColor() {
  if (!claudeOnline()) return C_DIM;
  if (cs.attn) return C_YELLOW;
  return cs.working > 0 ? C_ORANGE : cs.done > 0 ? C_GREEN : C_CREAM;
}

// ---------------------------------------------------------------- shared widgets
void drawBar(int x, int y, int w, int h, int pct, uint16_t col) {
  fRRect(x, y, w, h, h / 2, C_PANEL);
  if (pct > 0) {
    int fw = max(h, (int)(w * min(pct, 100) / 100));
    fRRect(x, y, fw, h, h / 2, col);
  }
}
void header(const char *title, const char *right, uint16_t rightCol) {
  txt(title, 10, 8, C_ORANGE, TL_DATUM, 2);
  if (right) txt(right, 230, 8, rightCol, TR_DATUM, 2);
  hLine(10, 30, 220, C_ORANGE_D);
}
void drawDots() {
  const int y = 233, gap = 14, x0 = 120 - gap * (SCR_COUNT - 1) / 2;
  if (pinned) {   // little padlock left of the dots
    int lx = x0 - 18;
    dCircle(lx, y - 3, 3, C_ORANGE);
    fRRect(lx - 4, y - 2, 9, 7, 1, C_ORANGE);
  }
  for (int i = 0; i < SCR_COUNT; i++) {
    if (i == screen) fCircle(x0 + i * gap, y, 3, C_ORANGE);
    else fCircle(x0 + i * gap, y, 2, C_LINE);
  }
}
void liveBadge() {  // right side of header: dot + LIVE/OFFLINE
  bool on = claudeOnline();
  uint16_t dot = on ? C_GREEN : C_RED;
  if (on && cs.working > 0 && (frame / 3) % 2) dot = C_ORANGE;
  const char *s = on ? "LIVE" : "OFFLINE";
  int w = txtWidth(s, 2);
  fCircle(230 - w - 9, 15, 4, dot);
  txt(s, 230, 8, on ? C_CREAM : C_DIM, TR_DATUM, 2);
}
void activityLine(char *buf, size_t n, int maxW) {
  if (!claudeOnline()) fitText(cs.ever ? "PC sem sinal..." : "Abre claudedesk.local", buf, n, 2, maxW);
  else if (cs.activity[0]) fitText(cs.activity, buf, n, 2, maxW);
  else if (cs.project[0]) fitText(cs.project, buf, n, 2, maxW);
  else strlcpy(buf, "Tudo calmo", n);
}

// --- weather icons (s = scale 1.0 normal)
void drawCloud(int cx, int cy, int s, uint16_t c) {
  fCircle(cx - s / 2, cy + s / 6, s / 3, c);
  fCircle(cx, cy - s / 8, s / 2 - 2, c);
  fCircle(cx + s / 2, cy + s / 6, s / 3, c);
  fRect(cx - s / 2, cy + s / 6, s, s / 3 + 1, c);
}
void drawSun(int cx, int cy, int r) {
  for (int i = 0; i < 8; i++) {
    float a = i * PI / 4 + frame * 0.03f;
    dLine(cx + cosf(a) * (r + 4), cy + sinf(a) * (r + 4), cx + cosf(a) * (r + 10), cy + sinf(a) * (r + 10), C_YELLOW);
  }
  fCircle(cx, cy, r, C_YELLOW);
}
void drawMoon(int cx, int cy, int r) {
  fCircle(cx, cy, r, C_CREAM);
  fCircle(cx + r / 2, cy - r / 3, r - 2, C_BG);
}
void drawWeatherIcon(int cx, int cy, int code, bool day) {
  auto drops = [&](uint16_t c, bool snow) {
    for (int i = 0; i < 3; i++) {
      int dx = cx - 16 + i * 16, dy = cy + 24 + (int)((frame + i * 3) % 8);
      if (snow) fCircle(dx, dy, 3, c);
      else dLine(dx, dy, dx - 3, dy + 7, c), dLine(dx + 1, dy, dx - 2, dy + 7, c);
    }
  };
  if (code == 0) { day ? drawSun(cx, cy, 16) : drawMoon(cx, cy, 18); return; }
  if (code <= 2) {
    day ? drawSun(cx + 12, cy - 10, 12) : drawMoon(cx + 12, cy - 10, 13);
    drawCloud(cx - 4, cy + 6, 40, C_CREAM);
    return;
  }
  if (code == 3) { drawCloud(cx, cy, 48, C_DIM); return; }
  if (code == 45 || code == 48) {
    for (int i = 0; i < 4; i++) fRRect(cx - 26 + (i % 2) * 6, cy - 14 + i * 9, 46, 4, 2, C_DIM);
    return;
  }
  drawCloud(cx, cy - 6, 44, C_DIM);
  if (code >= 95) {
    fTri(cx - 2, cy + 14, cx - 12, cy + 30, cx + 2, cy + 28, C_YELLOW);
    fTri(cx + 2, cy + 26, cx - 4, cy + 42, cx + 10, cy + 24, C_YELLOW);
  } else if ((code >= 71 && code <= 77) || code == 85 || code == 86) {
    drops(C_CREAM, true);
  } else {
    drops(C_BLUE, false);
  }
}
const char *weatherText(int c) {
  if (c == 0) return "Ceu limpo";
  if (c == 1) return "Quase limpo";
  if (c == 2) return "Pouco nublado";
  if (c == 3) return "Nublado";
  if (c == 45 || c == 48) return "Nevoeiro";
  if (c >= 51 && c <= 57) return "Chuvisco";
  if (c >= 61 && c <= 67) return "Chuva";
  if (c >= 71 && c <= 77) return "Neve";
  if (c >= 80 && c <= 82) return "Aguaceiros";
  if (c == 85 || c == 86) return "Aguaceiros de neve";
  if (c >= 95) return "Trovoada";
  return "--";
}
const char *cityLabel() { return cityName[0] ? cityName : cityBuf; }

// ---------------------------------------------------------------- boot splash
void drawSplash() {
  if (splashXmas) {
    drawSnow();
    hLine(20, 18, 200, C_ORANGE_D);
    txt(DEVICE_NAME, 120, 10, C_ORANGE, TC_DATUM, 1);
    drawPet(120 - 36, 74, 6, M_IDLE, HAT_SANTA);
    txtF("Feliz Natal!", 120, 150, C_ORANGE, TC_DATUM, &FreeSansBold18pt7b);
    struct tm t;
    char line[48];
    if (localTm(t) && t.tm_mday < 25) {
      int d = 25 - t.tm_mday;
      snprintf(line, sizeof(line), d == 1 ? "Falta 1 dia para o Natal" : "Faltam %d dias para o Natal", d);
    } else {
      strlcpy(line, "Boas festas & bons prompts!", sizeof(line));
    }
    txt(line, 120, 192, C_CREAM, TC_DATUM, 2);
  } else if (splashNewYear) {
    drawConfetti();
    hLine(20, 18, 200, C_ORANGE_D);
    txt(DEVICE_NAME, 120, 10, C_ORANGE, TC_DATUM, 1);
    drawPet(120 - 36, 74, 6, M_DONE, HAT_PARTY);
    struct tm t;
    char line[24] = "Feliz Ano Novo!";
    if (localTm(t)) snprintf(line, sizeof(line), "Feliz %d!", t.tm_year + 1900 + (t.tm_mon == 11 ? 1 : 0));
    txtF(line, 120, 150, C_ORANGE, TC_DATUM, &FreeSansBold18pt7b);
    txt("Bons prompts para o ano novo!", 120, 192, C_CREAM, TC_DATUM, 2);
  } else {
    hLine(20, 18, 200, C_ORANGE_D);
    drawPet(120 - 36, 56, 6, M_IDLE, activeHat());
    txtF(DEVICE_NAME, 120, 128, C_ORANGE, TC_DATUM, &FreeSansBold18pt7b);
    txt("o teu monitor do Claude Code", 120, 168, C_CREAM, TC_DATUM, 2);
    for (int i = 0; i < 3; i++)  // loading dots
      fCircle(108 + i * 12, 196, 3, ((frame / 6) % 4) > i ? C_ORANGE : C_PANEL);
  }
  if (bootStatus && bootStatus[0]) txt(bootStatus, 120, 222, C_DIM, TC_DATUM, 1);
}

// ---------------------------------------------------------------- screen 1: Geral
void drawGeneral() {
  char buf[64];
  struct tm t;
  bool tv = localTm(t);
  if (tv) snprintf(buf, sizeof(buf), "%s %d %s", DOW[t.tm_wday], t.tm_mday, MON[t.tm_mon]);
  header("CLAUDEDESK", tv ? buf : nullptr, C_CREAM);

  if (tv) snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
  else strlcpy(buf, "--:--", sizeof(buf));
  txt(buf, 120, 40, tv ? C_CREAM : C_DIM, TC_DATUM, 7);

  // weather card
  fRRect(10, 98, 107, 48, 6, C_PANEL);
  fitText(cityLabel(), buf, sizeof(buf), 1, 95);
  txt(buf, 18, 104, C_DIM, TL_DATUM, 1);
  if (wx.valid) {
    snprintf(buf, sizeof(buf), "%d", (int)roundf(wx.temp));
    txt(buf, 18, 116, C_CREAM, TL_DATUM, 4);
    int w = txtWidth(buf, 4);
    degree(18 + w + 5, 120, 3);
    fitText(weatherText(wx.code), buf, sizeof(buf), 1, 60);
    txt(buf, 110, 126, C_DIM, TR_DATUM, 1);
  } else {
    txt("--", 18, 116, C_DIM, TL_DATUM, 4);
  }
  // agent card
  fRRect(123, 98, 107, 48, 6, C_PANEL);
  txt("AGENTE", 131, 104, C_DIM, TL_DATUM, 1);
  fCircle(222, 107, 3, claudeOnline() ? C_GREEN : C_RED);
  txt(stateName(), 131, 120, stateColor(), TL_DATUM, 2);
  if (claudeOnline() && cs.working + cs.done + cs.idle > 0) {
    snprintf(buf, sizeof(buf), "%dW %dD %dI", cs.working, cs.done, cs.idle);
    txt(buf, 131, 136, C_DIM, TL_DATUM, 1);
  }

  // usage bar
  int pct = usagePct();
  txt("USO 5H", 10, 156, C_DIM, TL_DATUM, 2);
  if (pct >= 0) snprintf(buf, sizeof(buf), "%d%%", pct);
  else strlcpy(buf, "--", sizeof(buf));
  txt(buf, 230, 156, pct >= 90 ? C_RED : C_CREAM, TR_DATUM, 2);
  drawBar(10, 174, 220, 10, max(pct, 0), pct >= 90 ? C_RED : C_ORANGE);
  if (cs.resetMin >= 0) {
    snprintf(buf, sizeof(buf), "reset em %dh%02dm", cs.resetMin / 60, cs.resetMin % 60);
    txt(buf, 230, 189, C_DIM, TR_DATUM, 1);
  }

  hLine(10, 202, 220, C_LINE);
  activityLine(buf, sizeof(buf), 220);
  txt(buf, 120, 208, C_DIM, TC_DATUM, 2);
}

// ---------------------------------------------------------------- screen 2: Weather & Relogio
void drawWeather() {
  char buf[48];
  struct tm t;
  bool tv = localTm(t);
  fitText(cityLabel(), buf, sizeof(buf), 2, 120);
  txt(buf, 10, 8, C_ORANGE, TL_DATUM, 2);
  if (tv) {
    snprintf(buf, sizeof(buf), "%s %d %s", DOW[t.tm_wday], t.tm_mday, MON[t.tm_mon]);
    txt(buf, 230, 8, C_CREAM, TR_DATUM, 2);
  }
  hLine(10, 30, 220, C_ORANGE_D);

  if (tv) {
    snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
    txt(buf, 112, 40, C_CREAM, TC_DATUM, 7);
    snprintf(buf, sizeof(buf), "%02d", t.tm_sec);
    txt(buf, 228, 70, C_ORANGE, TR_DATUM, 4);
  } else {
    txt("--:--", 112, 40, C_DIM, TC_DATUM, 7);
    txt("A sincronizar hora...", 120, 90, C_DIM, TC_DATUM, 1);
  }
  hLine(10, 100, 220, C_LINE);

  if (!wx.valid) {
    txt("A obter meteorologia...", 120, 150, C_DIM, TC_DATUM, 2);
    return;
  }
  drawWeatherIcon(62, 136, wx.code, wx.isDay);
  snprintf(buf, sizeof(buf), "%d", (int)roundf(wx.temp));
  txt(buf, 168, 110, C_CREAM, TC_DATUM, 6);
  int tw = txtWidth(buf, 6);
  degree(168 + tw / 2 + 7, 116, 4);
  txt(weatherText(wx.code), 168, 162, C_DIM, TC_DATUM, 2);

  hLine(10, 184, 220, C_LINE);
  struct { const char *l; char v[12]; } st[4];
  st[0].l = "MAX"; snprintf(st[0].v, 12, "%d", (int)roundf(wx.tmax));
  st[1].l = "MIN"; snprintf(st[1].v, 12, "%d", (int)roundf(wx.tmin));
  st[2].l = "HUM"; snprintf(st[2].v, 12, "%d%%", wx.hum);
  st[3].l = "KM/H"; snprintf(st[3].v, 12, "%d", (int)roundf(wx.wind));
  for (int i = 0; i < 4; i++) {
    int cx = 34 + i * 57;
    txt(st[i].l, cx, 191, C_DIM, TC_DATUM, 1);
    txt(st[i].v, cx, 203, i < 2 ? C_ORANGE : C_CREAM, TC_DATUM, 2);
  }
}

// ---------------------------------------------------------------- screen 3: Agentes
void drawAgents() {
  char buf[64];
  txt("AGENTES", 10, 8, C_ORANGE, TL_DATUM, 2);
  liveBadge();
  hLine(10, 30, 220, C_ORANGE_D);

  int py = 42;
  if (celebrating()) py -= (int)(fabsf(sinf(frame * 0.6f)) * 6);
  drawPet(12, py, 4, celebrating() ? M_DONE : currentMood(), HAT_NONE);
  if (celebrating()) drawCelebration(12, 42, 48, 36);
  if (attnShown()) drawBang(58, 44, 8);
  txt(stateName(), 70, 40, stateColor(), TL_DATUM, 4);
  activityLine(buf, sizeof(buf), 160);
  txt(buf, 70, 68, C_DIM, TL_DATUM, 2);
  if (currentMood() == M_WORK)
    for (int i = 0; i < 3; i++) fCircle(74 + i * 10, 90, 2, ((frame / 2) % 4) > i ? C_ORANGE : C_PANEL);

  bool on = claudeOnline();
  struct { const char *lbl; int n; uint16_t c; } boxes[3] = {
    {"Working", cs.working, C_ORANGE}, {"Done", cs.done, C_GREEN}, {"Idle", cs.idle, C_DIM}};
  for (int i = 0; i < 3; i++) {
    int bx = 10 + i * 75;
    fRRect(bx, 100, 70, 44, 6, C_PANEL);
    fRect(bx + 8, 106, 4, 4, boxes[i].c);
    snprintf(buf, sizeof(buf), "%d", on ? boxes[i].n : 0);
    txt(buf, bx + 64, 104, on ? C_CREAM : C_DIM, TR_DATUM, 4);
    txt(boxes[i].lbl, bx + 8, 126, C_DIM, TL_DATUM, 2);
  }

  txt("TODOS", 10, 154, C_DIM, TL_DATUM, 2);
  if (cs.todoTotal > 0) {
    snprintf(buf, sizeof(buf), "%d/%d", cs.todoDone, cs.todoTotal);
    txt(buf, 230, 154, C_ORANGE, TR_DATUM, 2);
    drawBar(10, 172, 220, 10, cs.todoDone * 100 / cs.todoTotal, C_ORANGE);
  } else {
    txt("sem lista ativa", 230, 154, C_DIM, TR_DATUM, 2);
    drawBar(10, 172, 220, 10, 0, C_ORANGE);
  }

  hLine(10, 192, 220, C_LINE);
  if (streakKnown) {
    txt("Tarefas hoje", 10, 197, C_CREAM, TL_DATUM, 2);
    int st = streakNow();
    int x = 10;
    bool rec = millis() < celebrateUntil + 3000 && cs.tasks >= stBest && stBest > 0;
    if (st > 0) {
      drawFlame(x, 214);
      snprintf(buf, sizeof(buf), st == 1 ? "1 dia" : "%d dias", st);
      txt(buf, x + 10, 216, C_ORANGE, TL_DATUM, 1);
      x += 14 + txtWidth(buf, 1) + 8;
    }
    snprintf(buf, sizeof(buf), "recorde %d", stBest);
    txt(buf, x, 216, rec && (frame / 3) % 2 ? C_YELLOW : C_DIM, TL_DATUM, 1);
  } else {
    txt("Tarefas hoje", 10, 202, C_CREAM, TL_DATUM, 2);
  }
  snprintf(buf, sizeof(buf), "%d", cs.tasks);
  txt(buf, 230, 198, C_ORANGE, TR_DATUM, 4);
}

// ---------------------------------------------------------------- screen 4: Usage
void drawUsage() {
  char buf[48], a[16], b[16];
  fitText(cs.model[0] ? cs.model : "--", buf, sizeof(buf), 2, 120);
  header("USAGE", buf, C_CREAM);

  int pct = usagePct();
  uint16_t pc = pct >= 90 ? C_RED : C_ORANGE;
  if (pct >= 0) {
    snprintf(buf, sizeof(buf), "%d", pct);
    int w = txtWidth(buf, 6);
    int x = 120 - (w + 20) / 2;
    txt(buf, x, 40, pc, TL_DATUM, 6);
    txt("%", x + w + 2, 64, pc, TL_DATUM, 4);
  } else {
    txt("--", 120, 40, C_DIM, TC_DATUM, 6);
  }
  txt("da janela de 5 horas", 120, 92, C_DIM, TC_DATUM, 2);

  txt("TOKENS", 10, 116, C_DIM, TL_DATUM, 2);
  fmtTok(cs.tokens, a, sizeof(a));
  if (cs.limit) { fmtTok(cs.limit, b, sizeof(b)); snprintf(buf, sizeof(buf), "%s / %s", a, b); }
  else strlcpy(buf, a, sizeof(buf));
  txt(buf, 230, 116, C_CREAM, TR_DATUM, 2);
  drawBar(10, 134, 220, 12, max(pct, 0), pc);

  txt("JANELA 5H", 10, 160, C_DIM, TL_DATUM, 2);
  if (cs.resetMin >= 0) {
    snprintf(buf, sizeof(buf), "reset %dh%02dm", cs.resetMin / 60, cs.resetMin % 60);
    txt(buf, 230, 160, C_CREAM, TR_DATUM, 2);
  } else {
    txt("sem sessao ativa", 230, 160, C_DIM, TR_DATUM, 2);
  }
  drawBar(10, 178, 220, 12, cs.blockPct, C_ORANGE_D);
  int el = cs.resetMin >= 0 ? 300 - cs.resetMin : 0;
  snprintf(buf, sizeof(buf), "%dh%02dm decorridos", el / 60, el % 60);
  txt(buf, 10, 196, C_DIM, TL_DATUM, 1);
  if (!claudeOnline()) txt("offline", 230, 196, C_RED, TR_DATUM, 1);
  else if (pct >= 90) txt("quase no limite!", 230, 196, C_RED, TR_DATUM, 1);
}

// ---------------------------------------------------------------- screen 5: Mascote
void drawMascot() {
  Mood m = currentMood();
  const int p = 12, w = 12 * p;
  int x = 120 - w / 2, y = 62;
  int hs = hearts();
  bool sad = hs == 0 && m == M_SLEEP;
  if (celebrating() && m != M_WORK) m = M_DONE;
  if (m == M_DONE) {
    drawConfetti();
    y -= (int)(fabsf(sinf(frame * (celebrating() ? 0.6f : 0.35f))) * 14);   // jump
  } else if (m == M_SLEEP) {
    y += ((frame / (sad ? 16 : 8)) % 2);             // slow breathing (slower when sad)
  }
  txt(PETS[petIdx].name, 10, 8, C_DIM, TL_DATUM, 2);
  txt("2s = trocar", 10, 26, C_LINE, TL_DATUM, 1);
  for (int i = 0; i < 5; i++)                        // Tamagotchi hearts
    drawHeart(226 - (4 - i) * 13, 10, 5, i < hs ? C_RED : C_LINE);
  drawPet(x, y, p, m, activeHat(), m != M_WORK);
  if (celebrating()) drawCelebration(x, 62, w, 9 * p);
  if (attnShown()) drawBang(x + w + 6, 62, 13);

  if (m == M_WORK) {   // typing on a keyboard
    int ky = 62 + 7 * p - 4;
    fRRect(x - 10, ky, w + 20, 26, 5, C_PANEL);
    dRRect(x - 10, ky, w + 20, 26, 5, C_LINE);
    for (int r = 0; r < 2; r++)
      for (int c = 0; c < 10; c++) {
        bool lit = ((c * 7 + r * 3 + frame) % 9) == 0;
        fRect(x - 2 + c * 15, ky + 5 + r * 10, 11, 6, lit ? C_ORANGE : C_LINE);
      }
  } else if (m == M_SLEEP) {
    int phase = frame % 30;
    for (int i = 0; i < 3; i++) {
      int zp = (phase + i * 10) % 30;
      int zx = x + w + 2 + zp / 2, zy = y - zp;
      txt("z", zx, zy, i == 1 ? C_CREAM : C_DIM, TL_DATUM, zp > 15 ? 4 : 2);
    }
  }

  const char *label = !claudeOnline() ? (sad ? "Saudades..." : "Offline...") :
                      cs.attn ? "Precisa de ti!" : m == M_WORK ? "A trabalhar" :
                      m == M_DONE ? "Feito!" : sad ? "Saudades..." : "A dormir...";
  txt(label, 120, 190, stateColor(), TC_DATUM, 4);
  char buf[48];
  if (claudeOnline() && cs.project[0]) {
    fitText(cs.project, buf, sizeof(buf), 2, 200);
    txt(buf, 120, 214, C_DIM, TC_DATUM, 2);
  }
}

// ---------------------------------------------------------------- portal + overlay
void drawPortal() {
  txt("CONFIGURAR WI-FI", 10, 8, C_ORANGE, TL_DATUM, 2);
  hLine(10, 30, 220, C_ORANGE_D);
  drawPet(240 - 12 * 4 - 10, 40, 4, M_IDLE, HAT_NONE);
  txt("Ola! Vamos ligar-me", 10, 44, C_CREAM, TL_DATUM, 2);
  txt("a tua rede de casa.", 10, 62, C_CREAM, TL_DATUM, 2);

  txt("1. No telemovel, liga-te ao Wi-Fi:", 10, 92, C_DIM, TL_DATUM, 1);
  fRRect(10, 104, 220, 24, 5, C_PANEL);
  txt(AP_NAME, 120, 109, C_ORANGE, TC_DATUM, 2);
  txt("2. A pagina abre sozinha (ou vai a", 10, 138, C_DIM, TL_DATUM, 1);
  txt("   192.168.4.1 no browser).", 10, 150, C_DIM, TL_DATUM, 1);
  txt("3. 'Configure WiFi': escolhe a rede", 10, 166, C_DIM, TL_DATUM, 1);
  txt("   2.4 GHz, password e a tua cidade.", 10, 178, C_DIM, TL_DATUM, 1);
  txt("4. Save. Eu reinicio e fico pronto!", 10, 194, C_DIM, TL_DATUM, 1);
  hLine(10, 212, 220, C_LINE);
  txt(DEVICE_NAME, 120, 220, C_ORANGE, TC_DATUM, 2);
}

// shown after the Wi-Fi was configured in the portal: tell the user where to go next
char readyIp[24] = "";
void drawReady() {
  drawConfetti();
  txt("PRONTO!", 120, 10, C_GREEN, TC_DATUM, 4);
  drawPet(120 - 24, 44, 4, M_DONE, HAT_NONE);
  txt("Ja estou no teu Wi-Fi.", 120, 92, C_CREAM, TC_DATUM, 2);
  txt("No computador, abre:", 120, 116, C_DIM, TC_DATUM, 2);
  fRRect(10, 136, 220, 30, 6, C_PANEL);
  txt("http://claudedesk.local", 120, 143, C_ORANGE, TC_DATUM, 2);
  char buf[40];
  snprintf(buf, sizeof(buf), "(ou http://%s)", readyIp);
  txt(buf, 120, 174, C_DIM, TC_DATUM, 2);
  txt("e instala o companion", 120, 196, C_CREAM, TC_DATUM, 2);
  txt("(macOS, Windows ou Linux)", 120, 214, C_DIM, TC_DATUM, 1);
}

void drawHoldOverlay() {
  if (millis() < toastUntil) {
    uint16_t c = toastCol ? toastCol : C_ORANGE;
    fRRect(30, 186, 180, 36, 8, C_PANEL);
    dRRect(30, 186, 180, 36, 8, c);
    txt(toastMsg, 120, 191, toastCol ? toastCol : C_CREAM, TC_DATUM, 2);
    txt(toastSub ? toastSub : pinned ? "2 toques = voltar ao ciclo" : "2 toques = fixar ecra", 120, 208, C_DIM,
        TC_DATUM, 1);
  }
  if (screen == SCR_MASCOT && holdMs >= 1000 && holdMs < 3000) {
    fRRect(30, 96, 180, 40, 8, C_PANEL);
    dRRect(30, 96, 180, 40, 8, C_ORANGE);
    txt("Solta para trocar", 120, 102, C_CREAM, TC_DATUM, 2);
    txt("de mascote", 120, 120, C_DIM, TC_DATUM, 1);
    return;
  }
  if (holdMs < 3000) return;
  fRRect(16, 70, 208, 100, 10, C_PANEL);
  dRRect(16, 70, 208, 100, 10, C_ORANGE);
  txt("Repor Wi-Fi?", 120, 82, C_ORANGE, TC_DATUM, 4);
  txt("Continua a carregar 10s", 120, 114, C_CREAM, TC_DATUM, 2);
  int p = min(100, (int)((holdMs - 3000) * 100 / 7000));
  drawBar(34, 142, 172, 10, p, C_ORANGE);
}

// soft pulsing orange border while Claude waits for the user
void drawAttnBorder() {
  float k = 0.5f + 0.5f * sinf(millis() * 0.004f);   // ~1.6 s period
  uint16_t c = rgb(120 + (int)(97 * k), 62 + (int)(57 * k), 44 + (int)(43 * k));
  fRect(0, 0, 240, 3, c);
  fRect(0, 237, 240, 3, c);
  fRect(0, 0, 3, 240, c);
  fRect(237, 0, 3, 240, c);
}

// rest mode: dim screen with the clock and the pet asleep
void drawRest() {
  char buf[24];
  struct tm t;
  bool tv = localTm(t);
  if (tv) snprintf(buf, sizeof(buf), "%02d:%02d", t.tm_hour, t.tm_min);
  else strlcpy(buf, "--:--", sizeof(buf));
  txt(buf, 120, 46, C_DIM, TC_DATUM, 7);
  if (tv) {
    snprintf(buf, sizeof(buf), "%s %d %s", DOW[t.tm_wday], t.tm_mday, MON[t.tm_mon]);
    txt(buf, 120, 104, C_LINE, TC_DATUM, 2);
  }
  int x = 120 - 24, y = 150 + ((frame / 6) % 2);
  drawPet(x, y, 4, M_SLEEP, activeHat());
  int phase = frame % 24;
  for (int i = 0; i < 2; i++) {
    int zp = (phase + i * 12) % 24;
    txt("z", x + 52 + zp / 2, y - zp / 2, C_LINE, TL_DATUM, 2);
  }
  txt("toca para acordar", 120, 218, C_LINE, TC_DATUM, 1);
}

void drawCurrent() {
  if (resting) { drawRest(); return; }
  switch (screen) {
    case SCR_GENERAL: drawGeneral(); break;
    case SCR_WEATHER: drawWeather(); break;
    case SCR_AGENTS: drawAgents(); break;
    case SCR_USAGE: drawUsage(); break;
    case SCR_MASCOT: drawMascot(); break;
  }
  drawDots();
  if (holdMs > 0) dCircle(120 + 14 * (SCR_COUNT - 1) / 2 + 16, 233, 4, C_ORANGE);
  if (attnShown()) drawAttnBorder();
  drawHoldOverlay();
}

// ---------------------------------------------------------------- backlight (PWM) + rest mode
void blInit() {
  // TFT_eSPI drove the pin LOW (on); hand it to the LEDC peripheral. Active LOW: the pin is LOW
  // for (255 - duty)/255 of the time, so duty = 255 - level.
  ledcSetup(BL_CH, BL_FREQ, 8);
  ledcAttachPin(BL_PIN, BL_CH);
  blLevel = 255;
  blTarget = 255;
  ledcWrite(BL_CH, 0);
}
int pctToLevel(int pct) { return constrain(pct * 255 / 100, 8, 255); }
void blApply() {
  blTarget = pctToLevel(resting ? min<int>(REST_BRIGHT, brightPref) : brightPref);
}
void blPoll() {   // smooth fade towards the target
  static uint32_t last = 0;
  if (millis() - last < 15) return;
  last = millis();
  if ((int)blLevel == blTarget) return;
  float d = blTarget - blLevel;
  blLevel += fabsf(d) < 3 ? d : d * 0.12f;
  ledcWrite(BL_CH, 255 - (int)lroundf(blLevel));
}
void blNow(int pct) {   // immediate (OTA progress, Wi-Fi reset)
  blLevel = blTarget = pctToLevel(pct);
  ledcWrite(BL_CH, 255 - blTarget);
}
void activity() { lastActivity = millis(); }
void setResting(bool r) {
  if (r == resting) return;
  resting = r;
  Serial.printf("[rest] %s\n", r ? "dim" : "awake");
  if (!r) screenSince = millis();
  blApply();
}
void restPoll() {
  if (!resting && restMin && millis() - lastActivity > (uint32_t)restMin * 60000UL) setResting(true);
  else if (resting && (!restMin || millis() - lastActivity < 1000)) setResting(false);
}

// ---------------------------------------------------------------- streak + record + hearts
int dayNumber(int y, int m, int d) {   // days since 1970-01-01 (civil calendar)
  y -= m <= 2;
  int era = (y >= 0 ? y : y - 399) / 400;
  int yoe = y - era * 400;
  int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}
int parseDay(const char *s) {
  int y, m, d;
  if (!s || sscanf(s, "%d-%d-%d", &y, &m, &d) != 3 || y < 2020 || m < 1 || m > 12 || d < 1 || d > 31) return 0;
  return dayNumber(y, m, d);
}
int todayNumber() {   // TV clock if synced, else the companion's date
  struct tm t;
  if (localTm(t)) return dayNumber(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
  return parseDay(cs.today);
}
int streakNow() { return stDay && stDay >= todayNumber() - 1 ? stLen : 0; }
void saveStreak() {
  prefs.putInt("stDay", stDay);
  prefs.putInt("stLen", stLen);
}
// the companion knows ~8 days of history; the TV keeps the streak and the record for longer
void updateStreak(int prevTasks) {
  if (cs.streak < 0) return;   // companion older than 2.4
  int T = parseDay(cs.today);
  if (!T) return;
  streakKnown = true;
  int cst = cs.streak;
  if (cst <= 0 && cs.activeToday) cst = 1;
  int E = cs.activeToday ? T : T - 1;   // last active day
  if (cst > 0 && stDay <= E) {
    int n = stDay == E ? max(stLen, cst) : stDay == E - 1 ? max(stLen + 1, cst) : cst;
    if (stDay != E || n != stLen) {
      stDay = E;
      stLen = n;
      saveStreak();
    }
  }
  int best = max(cs.best, cs.tasks);
  if (best > stBest) {
    bool record = stBest > 0 && cs.tasks > stBest && cs.tasks > prevTasks && prevTasks >= 0;
    stBest = best;
    prefs.putInt("best", stBest);
    if (record) {
      static char msg[32];
      snprintf(msg, sizeof(msg), "Novo recorde: %d!", stBest);
      toastMsg = msg;
      toastSub = "tarefas num so dia";
      toastCol = C_YELLOW;
      toastUntil = millis() + 3500;
    }
  }
}
// 0-5 hearts: fed by today's tasks and the streak, they fade after hours without work
int hearts() {
  int h = min(4, (cs.tasks + 1) / 2) + (streakNow() >= 2 ? 1 : 0);
  if (lastWorkMs || cs.ever) {
    uint32_t since = millis() - (lastWorkMs ? lastWorkMs : 0);
    h -= (int)(since / (2UL * 3600000UL));   // -1 every 2 h without Claude working
  } else {
    h = streakNow() >= 2 ? 1 : 0;
  }
  return constrain(h, 0, 5);
}

// ---------------------------------------------------------------- touch
void touchInit() {
  // Arduino-ESP32 2.0.17 bug: the first touchRead() initialises the pad with measure/sleep
  // swapped, so touchSetCycles(0xf000, 0x1000) before it (as in the Freenove sketch) really
  // means "measure 0x1000, sleep 0xf000" = one new reading every ~410 ms. Initialise first,
  // then set the same measure time (same readings, ~101 untouched) with a short sleep (~7 ms).
  touchRead(TOUCH_PIN);
  touchSetCycles(0x1000, 0x400);
  delay(60);
  long sum = 0;
  for (int i = 0; i < 16; i++) { sum += touchRead(TOUCH_PIN); delay(8); }
  touchBase = sum / 16;
  pinMode(BOOT_KEY_PIN, INPUT_PULLUP);
  Serial.printf("[touch] base=%d\n", touchBase);
}
// Measured on this board (2026-12-22): untouched 97-102, finger on the pad 77-90.
// So "touched" = reading at least 8% below the untouched baseline (Freenove's fixed 80 counts
// never triggers here).
float touchBaseF = 0;
int touchThreshold() { return max(6, touchBase * 8 / 100); }
int touchLast = 0;
bool touchDownRaw() {
  static bool lastDown = false;
  int v = touchRead(TOUCH_PIN);
  touchLast = v;
  // a real finger reads ~77-90 (base ~101); readings below half the base are glitches of the
  // touch FSM (seen: 2, 41): ignore them and keep the previous state
  if (touchBase > 20 && v < touchBase / 2) return lastDown || digitalRead(BOOT_KEY_PIN) == LOW;
  if (touchBaseF == 0) touchBaseF = touchBase;
  int drop = touchBase - v;
  bool down = drop > touchThreshold();
  if (v > touchBaseF) touchBaseF += (v - touchBaseF) * 0.125f;                 // follow upwards fast
  else if (drop <= 2) touchBaseF += (v - touchBaseF) * 0.01f;                  // slow drift
  touchBase = (int)lroundf(touchBaseF);
  lastDown = down;
  return down || digitalRead(BOOT_KEY_PIN) == LOW;
}

void inputTask(void *) {
  int stable = 0;
  bool was = false;
  uint32_t start = 0, lastLog = 0, iters = 0;
  int vmin = 9999;
  for (;;) {
    bool raw = touchDownRaw();
    // 3 samples (~25 ms) to press, 3 to release
    stable = raw ? min(stable + 1, 3) : max(stable - 1, 0);
    bool down = was ? stable > 0 : stable >= 3;
    uint32_t now = millis();
    iters++;
    if (down && !was) {
      start = now;
      Serial.printf("[touch] down (base=%d)\n", touchBase);
    }
    if (down) {
      holdMs = max<uint32_t>(1, now - start);
      if (holdMs >= 10000) evReset = true;
    } else if (was) {
      uint32_t h = now - start;
      Serial.printf("[touch] up after %u ms\n", (unsigned)h);
      if (h < 1000) evTap++;
      else if (h < 3000) evLong++;
      holdMs = 0;
    }
    was = down;
    vmin = min(vmin, touchLast);
    if (now - lastLog > 1000) {   // diagnostics: weak touches + sampling period
      if (touchBase - vmin > 3 && !down)
        Serial.printf("[touch] weak? min=%d base=%d thr=%d (%u ms/amostra)\n", vmin, touchBase, touchThreshold(),
                      (unsigned)((now - lastLog) / max<uint32_t>(1, iters)));
      vmin = 9999;
      iters = 0;
      lastLog = now;
    }
    vTaskDelay(pdMS_TO_TICKS(8));
  }
}

void setScreen(int s) {
  if (s != screen) { screen = s; screenSince = millis(); }
}
void savePin() {
  prefs.putBool("pinned", pinned);
  prefs.putUChar("pinScr", (uint8_t)screen);
}
void togglePin() {
  pinned = !pinned;
  toastMsg = pinned ? "Ecra fixo" : "Ciclo automatico";
  toastSub = nullptr;
  toastCol = 0;
  toastUntil = millis() + 2200;
  screenSince = millis();
  manualUntil = 0;
  savePin();
  Serial.printf("[screen] %s\n", pinned ? "pinned" : "cycling");
}
void nextScreen() {
  setScreen((screen + 1) % SCR_COUNT);
  if (pinned) savePin();   // pinned: the tap just moves the pin to the next screen
  manualUntil = millis() + 60000;  // pause auto rotation for a minute after a tap
}

void touchPoll() {   // handle the events produced by inputTask
  if (holdMs > 0 || evTap || evLong) activity();
  if (resting && (holdMs > 0 || evTap || evLong)) {   // first touch only wakes the screen
    setResting(false);
    evTap = evLong = 0;
    pendingTapAt = 0;
    swallowRelease = holdMs > 0;
    return;
  }
  if (swallowRelease) {
    if (holdMs > 0) return;
    swallowRelease = false;
    evTap = evLong = 0;
    return;
  }
  // single tap = next screen (after a short wait to see if a second tap follows),
  // double tap = pin / unpin the current screen
  while (evTap) {
    evTap--;
    uint32_t now = millis();
    if (pendingTapAt) { pendingTapAt = 0; togglePin(); }   // 2nd tap began inside the window
    else pendingTapAt = now ? now : 1;
  }
  // fire the single tap only if no second press started in the window (holdMs > 0 = finger down)
  if (pendingTapAt && holdMs == 0 && millis() - pendingTapAt >= DOUBLE_TAP_MS) {
    pendingTapAt = 0;
    if (attnShown()) {   // the tap acknowledges the warning (it comes back on the next request)
      attnDismissed = true;
      toastMsg = "Aviso escondido";
      toastSub = "volta no proximo pedido";
      toastCol = 0;
      toastUntil = millis() + 1800;
    } else {
      nextScreen();
    }
  }
  while (evLong) {
    evLong--;
    if (screen == SCR_MASCOT) setPet((petIdx + 1) % PET_COUNT);
  }
  if (evReset) {
    blNow(100);
    renderFrame([] {
      txt("A repor Wi-Fi...", 120, 100, C_ORANGE, TC_DATUM, 4);
      txt("Liga-te a", 120, 140, C_CREAM, TC_DATUM, 2);
      txt(AP_NAME, 120, 160, C_ORANGE, TC_DATUM, 2);
    });
    wm.resetSettings();
    delay(1500);
    ESP.restart();
  }
}

void autoRotate() {
  if (pinned || resting || attnShown() || millis() < manualUntil) return;
  if (millis() - screenSince > ROTATE_MS) setScreen((screen + 1) % SCR_COUNT);
}

// ---------------------------------------------------------------- Claude state input
void applyClaudeJson(JsonDocument &d) {
  int prevWorking = cs.working;
  int prevTasks = cs.ever ? cs.tasks : -1;
  bool wasOnline = claudeOnline();
  bool prevAttn = cs.attn;
  cs.working = d["working"] | 0;
  cs.done = d["done"] | 0;
  cs.idle = d["idle"] | 0;
  cs.tokens = d["tokens"] | 0;
  cs.limit = d["limit"] | 0;
  cs.pct = d["pct"] | -1;
  cs.blockPct = d["block_pct"] | 0;
  cs.resetMin = d["reset_min"] | -1;
  cs.tasks = d["tasks"] | 0;
  cs.todoDone = d["todo_done"] | 0;
  cs.todoTotal = d["todo_total"] | 0;
  strlcpy(cs.model, d["model"] | "", sizeof(cs.model));
  strlcpy(cs.project, d["project"] | "", sizeof(cs.project));
  strlcpy(cs.activity, d["activity"] | "", sizeof(cs.activity));
  cs.attn = (d["attn"] | 0) != 0;
  cs.streak = d["streak"] | -1;
  cs.best = d["best"] | 0;
  cs.activeToday = (d["active_today"] | 0) != 0;
  strlcpy(cs.today, d["today"] | "", sizeof(cs.today));
  cs.inputIdle = d["input_idle"] | -1;
  strlcpy(cs.cv, d["cv"] | "", sizeof(cs.cv));
  cs.lastUpdate = millis();
  cs.ever = true;

  // activity keeps the screen awake: Claude working / waiting, or someone using the computer
  if (cs.working > 0 || cs.attn || (cs.inputIdle >= 0 && cs.inputIdle < 120)) activity();
  if (cs.working > 0) lastWorkMs = millis();
  if (cs.attn && !prevAttn) {   // new request: show the warning (again) and go to Agentes
    attnDismissed = false;
    if (!pinned) { setScreen(SCR_AGENTS); manualUntil = 0; }
    Serial.println("[attn] Claude espera por ti");
  }
  // a task finished: small celebration (not while it waits for you)
  if (prevTasks >= 0 && cs.tasks > prevTasks && !cs.attn) celebrateUntil = millis() + 1500;
  updateStreak(prevTasks);
  // when Claude starts working, jump to the agents screen (unless the user just tapped)
  if (cs.working > 0 && (prevWorking == 0 || !wasOnline) && millis() >= manualUntil && !pinned) setScreen(SCR_AGENTS);
}

void udpPoll() {
  int n = udp.parsePacket();
  if (n <= 0) return;
  static char pkt[768];
  int len = udp.read(pkt, sizeof(pkt) - 1);
  if (len <= 0) return;
  pkt[len] = 0;
  if (strncmp(pkt, "CLAUDEDESK?", 11) == 0) {
    char reply[80];
    snprintf(reply, sizeof(reply), "CLAUDEDESK %s %s", WiFi.localIP().toString().c_str(), FW_VERSION);
    udp.beginPacket(udp.remoteIP(), udp.remotePort());
    udp.write((const uint8_t *)reply, strlen(reply));
    udp.endPacket();
  } else if (pkt[0] == '{') {
    JsonDocument d;
    if (!deserializeJson(d, pkt)) applyClaudeJson(d);
  }
}

// ---------------------------------------------------------------- weather (Open-Meteo, no key)
String urlEncode(const char *s) {
  String o;
  const char *hex = "0123456789ABCDEF";
  for (; *s; s++) {
    uint8_t c = *s;
    if (isalnum(c) || c == '-' || c == '_' || c == '.') o += (char)c;
    else if (c == ' ') o += "%20";
    else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
  }
  return o;
}

bool httpGetJson(const String &url, JsonDocument &doc, JsonDocument &filter) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(8000);
  http.useHTTP10(true);
  if (!http.begin(client, url)) return false;
  int code = http.GET();
  bool ok = false;
  if (code == 200) {
    DeserializationError e = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
    ok = !e;
    if (e) Serial.printf("[http] json error %s\n", e.c_str());
  } else {
    Serial.printf("[http] %s -> %d\n", url.c_str(), code);
  }
  http.end();
  return ok;
}

bool geocode() {
  String url = "https://geocoding-api.open-meteo.com/v1/search?count=1&language=pt&format=json&name=" + urlEncode(cityBuf);
  JsonDocument filter;
  filter["results"][0]["name"] = true;
  filter["results"][0]["latitude"] = true;
  filter["results"][0]["longitude"] = true;
  JsonDocument doc;
  if (!httpGetJson(url, doc, filter)) return false;
  JsonVariant r = doc["results"][0];
  if (r.isNull()) {
    Serial.printf("[geo] city '%s' not found\n", cityBuf);
    snprintf(cityName, sizeof(cityName), "%s (?)", cityBuf);
    needGeocode = false;  // don't hammer the API; user can fix it on the web page
    return false;
  }
  geoLat = r["latitude"];
  geoLon = r["longitude"];
  strlcpy(cityName, r["name"] | cityBuf, sizeof(cityName));
  prefs.putFloat("lat", geoLat);
  prefs.putFloat("lon", geoLon);
  prefs.putString("cityName", cityName);
  needGeocode = false;
  Serial.printf("[geo] %s -> %.4f, %.4f\n", cityName, geoLat, geoLon);
  return true;
}

bool fetchWeather() {
  if (needGeocode && !geocode()) return false;
  if (isnan(geoLat)) return false;
  char url[320];
  snprintf(url, sizeof(url),
           "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
           "&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m,is_day"
           "&daily=temperature_2m_max,temperature_2m_min&timezone=auto&forecast_days=1",
           geoLat, geoLon);
  JsonDocument filter;
  filter["utc_offset_seconds"] = true;
  filter["current"] = true;
  filter["daily"]["temperature_2m_max"] = true;
  filter["daily"]["temperature_2m_min"] = true;
  JsonDocument doc;
  if (!httpGetJson(url, doc, filter)) return false;
  utcOffset = doc["utc_offset_seconds"] | utcOffset;
  prefs.putInt("utcoff", utcOffset);
  JsonObject c = doc["current"];
  wx.temp = c["temperature_2m"] | 0.0f;
  wx.hum = c["relative_humidity_2m"] | 0;
  wx.code = c["weather_code"] | 0;
  wx.wind = c["wind_speed_10m"] | 0.0f;
  wx.isDay = (c["is_day"] | 1) == 1;
  wx.tmax = doc["daily"]["temperature_2m_max"][0] | wx.temp;
  wx.tmin = doc["daily"]["temperature_2m_min"][0] | wx.temp;
  wx.valid = true;
  wx.fetched = millis();
  Serial.printf("[wx] %.1fC code=%d off=%d\n", wx.temp, wx.code, (int)utcOffset);
  return true;
}

void setCity(const char *c) {
  if (!c || !c[0]) return;
  if (strcmp(c, cityBuf) != 0 || isnan(geoLat)) {
    strlcpy(cityBuf, c, sizeof(cityBuf));
    prefs.putString("city", cityBuf);
    prefs.remove("lat");
    prefs.remove("lon");
    geoLat = geoLon = NAN;
    cityName[0] = 0;
    needGeocode = true;
    wx.valid = false;
    wx.fetched = 0;
  }
}

// ---------------------------------------------------------------- OTA (GitHub releases)
// A release must be the "latest" one and carry two assets: version.txt ("2.3.0") and firmware.bin.
// TLS is verified against the embedded root CAs (include/github_ca.h); on any error nothing changes.
#ifndef OTA_REPO
#define OTA_REPO ""        // "owner/repo"; can also be set on the web page
#endif
char otaRepo[64] = OTA_REPO;
bool otaAuto = true;
bool otaCheckNow = false;
uint32_t otaLastCheck = 0;
String otaLatest = "";
String otaStatus = "ainda nao verificado";
int otaPct = -1;
const char *otaNewVer = "";

int verCmp(const char *a, const char *b) {
  int x[3] = {0, 0, 0}, y[3] = {0, 0, 0};
  sscanf(a, "%d.%d.%d", &x[0], &x[1], &x[2]);
  sscanf(b, "%d.%d.%d", &y[0], &y[1], &y[2]);
  for (int i = 0; i < 3; i++)
    if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
  return 0;
}
bool validRepo(const char *r) {
  const char *slash = strchr(r, '/');
  if (!slash || slash == r || !slash[1] || strchr(slash + 1, '/')) return false;
  for (const char *c = r; *c; c++)
    if (!(isalnum((unsigned char)*c) || *c == '-' || *c == '_' || *c == '.' || *c == '/')) return false;
  return strlen(r) < sizeof(otaRepo);
}

void drawOta() {
  txt("ATUALIZACAO", 120, 20, C_ORANGE, TC_DATUM, 4);
  drawPet(120 - 24, 60, 4, M_WORK, HAT_NONE);
  char buf[40];
  snprintf(buf, sizeof(buf), "%s -> %s", FW_VERSION, otaNewVer);
  txt(buf, 120, 112, C_CREAM, TC_DATUM, 2);
  drawBar(20, 140, 200, 12, max(otaPct, 0), C_ORANGE);
  snprintf(buf, sizeof(buf), otaPct >= 100 ? "Feito! A reiniciar..." : "%d%%", max(otaPct, 0));
  txt(buf, 120, 162, C_CREAM, TC_DATUM, 2);
  txt("Nao desligues o ClaudeDesk", 120, 200, C_DIM, TC_DATUM, 2);
}

bool otaGetText(const String &url, String &out) {
  WiFiClientSecure c;
  c.setCACert(GITHUB_ROOT_CA);
  c.setTimeout(15);
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setUserAgent(String("ClaudeDesk/") + FW_VERSION);
  http.setTimeout(15000);
  if (!http.begin(c, url)) return false;
  int code = http.GET();
  if (code == 200) out = http.getString();
  http.end();
  Serial.printf("[ota] GET %s -> %d\n", url.c_str(), code);
  return code == 200;
}

void otaCheck(bool install) {
  otaLastCheck = millis();
  if (!otaRepo[0]) { otaStatus = "sem repositorio configurado"; return; }
  String base = String("https://github.com/") + otaRepo + "/releases/latest/download/";
  String v;
  if (!otaGetText(base + "version.txt", v)) { otaStatus = "nao consegui verificar (sem Internet ou sem releases)"; return; }
  v.trim();
  if (v.startsWith("v")) v.remove(0, 1);
  if (v.length() == 0 || v.length() > 16) { otaStatus = "version.txt invalido"; return; }
  otaLatest = v;
  if (verCmp(v.c_str(), FW_VERSION) <= 0) { otaStatus = "esta atualizado"; return; }
  otaStatus = "versao " + v + " disponivel";
  if (!install) return;

  static String nv;
  nv = v;
  otaNewVer = nv.c_str();
  otaPct = 0;
  blNow(100);
  renderFrame(drawOta);
  WiFiClientSecure c;
  c.setCACert(GITHUB_ROOT_CA);
  c.setTimeout(30);
  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  httpUpdate.rebootOnUpdate(false);
  httpUpdate.onProgress([](int cur, int total) {
    int pct = total > 0 ? (int)((int64_t)cur * 100 / total) : 0;
    if (pct != otaPct) {
      otaPct = pct;
      frame++;
      renderFrame(drawOta);
    }
  });
  Serial.printf("[ota] installing %s\n", otaNewVer);
  t_httpUpdate_return r = httpUpdate.update(c, base + "firmware.bin", FW_VERSION);
  if (r == HTTP_UPDATE_OK) {
    otaPct = 100;
    renderFrame(drawOta);
    Serial.println("[ota] done, restarting");
    delay(1500);
    ESP.restart();
  }
  otaPct = -1;
  blApply();
  otaStatus = "falhou: " + httpUpdate.getLastErrorString();
  Serial.printf("[ota] failed: %s\n", httpUpdate.getLastErrorString().c_str());
}

void otaPoll() {   // 2 min after boot, then every 12 h (or now, from the web page)
  if (!WiFi.isConnected()) return;
  bool due = otaAuto && millis() > 120000 && (otaLastCheck == 0 || millis() - otaLastCheck > 12UL * 3600000);
  if (otaCheckNow || due) {
    bool install = otaCheckNow || otaAuto;
    otaCheckNow = false;
    otaCheck(install);
  }
}

// ---------------------------------------------------------------- web server
String htmlEscape(const char *s) {
  String o;
  for (; *s; s++) {
    if (*s == '<') o += "&lt;";
    else if (*s == '>') o += "&gt;";
    else if (*s == '&') o += "&amp;";
    else if (*s == '"') o += "&quot;";
    else if (*s == '\'') o += "&#39;";
    else o += *s;
  }
  return o;
}

// Host the browser used to reach us (claudedesk.local or the IP), for the copy-paste commands
String requestHost() {
  String h = server.hostHeader();
  for (size_t i = 0; i < h.length(); i++) {
    char c = h[i];
    if (!(isalnum((unsigned char)c) || c == '.' || c == '-' || c == ':')) return WiFi.localIP().toString();
  }
  return h.length() ? h : WiFi.localIP().toString();
}

void handleRoot() {
  String h(ASSET_INDEX_HTML);
  String wxs;
  if (wx.valid) wxs = " &middot; " + String(wx.temp, 1) + "&deg;C " + weatherText(wx.code);
  String opts;
  for (int i = 0; i < PET_COUNT; i++)
    opts += "<option value=" + String(i) + (i == petIdx ? " selected" : "") + ">" + PETS[i].webName + "</option>";
  h.replace("{{STATE}}", stateName());
  h.replace("{{IP}}", WiFi.localIP().toString());
  h.replace("{{HOST}}", htmlEscape(requestHost().c_str()));
  h.replace("{{CITY}}", htmlEscape(cityLabel()));
  h.replace("{{WX}}", wxs);
  h.replace("{{FW}}", FW_VERSION);
  h.replace("{{HEAP}}", String(ESP.getFreeHeap() / 1024));
  h.replace("{{PET_OPTIONS}}", opts);
  String hats = String("<option value=0") + (hatPref == 0 ? " selected" : "") + ">Autom&aacute;tico pela data (hoje: " +
                HAT_WEB[seasonalHat()] + ")</option>";
  for (int i = 0; i < HAT_COUNT; i++)
    hats += "<option value=" + String(i + 1) + (hatPref == i + 1 ? " selected" : "") + ">" +
            (i == 0 ? String("Nunca") : String("Sempre: ") + HAT_WEB[i]) + "</option>";
  h.replace("{{HAT_OPTIONS}}", hats);
  h.replace("{{OTA_REPO}}", htmlEscape(otaRepo));
  h.replace("{{OTA_AUTO}}", otaAuto ? "checked" : "");
  h.replace("{{OTA_LATEST}}", otaLatest.length() ? htmlEscape(otaLatest.c_str()) : String("?"));
  h.replace("{{OTA_STATUS}}", htmlEscape(otaStatus.c_str()));
  String bo, ro;
  static const uint8_t BRIGHTS[] = {100, 75, 50, 25};
  for (uint8_t b : BRIGHTS) bo += "<option value=" + String(b) + (brightPref == b ? " selected" : "") + ">" + String(b) + "%</option>";
  static const uint8_t RESTS[] = {15, 30, 60, 0};
  for (uint8_t r : RESTS)
    ro += "<option value=" + String(r) + (restMin == r ? " selected" : "") + ">" +
          (r ? "Depois de " + String(r) + " min sem atividade" : String("Nunca")) + "</option>";
  h.replace("{{BRIGHT_OPTIONS}}", bo);
  h.replace("{{REST_OPTIONS}}", ro);
  String extra;
  if (streakKnown) extra = "Streak: <b>" + String(streakNow()) + "</b> dias &middot; recorde: <b>" + String(stBest) + "</b> tarefas<br>";
  if (cs.cv[0]) extra += "<small>Companion " + htmlEscape(cs.cv) + "</small><br>";
  else if (cs.ever) extra += "<small>Companion antigo (sem atualiza&ccedil;&atilde;o autom&aacute;tica): reinstala-o uma vez abaixo.</small><br>";
  h.replace("{{EXTRA}}", extra);
  server.send(200, "text/html; charset=utf-8", h);
}

// Stream an embedded file, replacing __CLAUDEDESK_IP__ / __CLAUDEDESK_HOST__ on the fly
void sendAsset(const char *data, size_t len, const char *ctype, const char *filename = nullptr) {
  String ip = WiFi.localIP().toString(), host = requestHost();
  static const char *T_IP = "__CLAUDEDESK_IP__", *T_HOST = "__CLAUDEDESK_HOST__";
  // exact Content-Length (some clients dislike chunked downloads)
  size_t total = 0;
  for (const char *p = data; (p = strstr(p, "__CLAUDEDESK_")) != nullptr;) {
    if (!strncmp(p, T_IP, strlen(T_IP))) { total += ip.length() - strlen(T_IP); p += strlen(T_IP); }
    else if (!strncmp(p, T_HOST, strlen(T_HOST))) { total += host.length() - strlen(T_HOST); p += strlen(T_HOST); }
    else p++;
  }
  total += len;
  if (filename) server.sendHeader("Content-Disposition", String("attachment; filename=\"") + filename + "\"");
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(total);
  server.send(200, ctype, "");
  const char *p = data, *end = data + len;
  while (p < end) {
    const char *q = strstr(p, "__CLAUDEDESK_");
    if (!q) q = end;
    while (p < q) {               // copy flash -> RAM in small chunks
      char buf[1024];
      size_t n = min((size_t)(q - p), sizeof(buf));
      memcpy(buf, p, n);
      server.sendContent(buf, n);
      p += n;
    }
    if (p >= end) break;
    if (!strncmp(p, T_IP, strlen(T_IP))) { server.sendContent(ip); p += strlen(T_IP); }
    else if (!strncmp(p, T_HOST, strlen(T_HOST))) { server.sendContent(host); p += strlen(T_HOST); }
    else { server.sendContent(p, 1); p++; }
  }
}

void handleClaudePost() {
  JsonDocument d;
  if (deserializeJson(d, server.arg("plain"))) {
    server.send(400, "application/json", "{\"ok\":false}");
    return;
  }
  applyClaudeJson(d);
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleStatus() {
  JsonDocument d;
  d["device"] = "claudedesk";
  d["fw"] = FW_VERSION;
  d["ip"] = WiFi.localIP().toString();
  d["city"] = cityLabel();
  d["claude_online"] = claudeOnline();
  d["screen"] = screen + 1;
  d["pet"] = PETS[petIdx].name;
  d["hat"] = activeHat();
  d["pinned"] = pinned;
  d["attn"] = attnShown();
  d["resting"] = resting;
  d["bright"] = brightPref;
  d["rest_min"] = restMin;
  if (streakKnown) {
    d["streak"] = streakNow();
    d["best"] = stBest;
  }
  d["hearts"] = hearts();
  d["companion"] = cs.cv;
  d["ota_repo"] = otaRepo;
  d["ota_status"] = otaStatus;
  d["ota_latest"] = otaLatest;
  d["heap"] = ESP.getFreeHeap();
  d["uptime_s"] = millis() / 1000;
  String out;
  serializeJson(d, out);
  server.send(200, "application/json", out);
}

void setupServer() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/claude", HTTP_POST, handleClaudePost);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/companion.py", HTTP_GET, [] {
    sendAsset(ASSET_COMPANION_PY, ASSET_COMPANION_PY_LEN, "text/x-python; charset=utf-8", "claudedesk_companion.py");
  });
  server.on("/install-mac.sh", HTTP_GET, [] {
    sendAsset(ASSET_INSTALL_MAC, ASSET_INSTALL_MAC_LEN, "text/plain; charset=utf-8");
  });
  server.on("/install-linux.sh", HTTP_GET, [] {
    sendAsset(ASSET_INSTALL_LINUX, ASSET_INSTALL_LINUX_LEN, "text/plain; charset=utf-8");
  });
  server.on("/install-win.bat", HTTP_GET, [] {
    sendAsset(ASSET_INSTALL_WIN, ASSET_INSTALL_WIN_LEN, "application/octet-stream", "instalar-claudedesk.bat");
  });
  server.on("/setup", HTTP_GET, [] {
    sendAsset(ASSET_SETUP_TXT, ASSET_SETUP_TXT_LEN, "text/plain; charset=utf-8");
  });
  server.on("/pet", HTTP_POST, [] {
    setPet(server.arg("pet").toInt());
    setScreen(SCR_MASCOT);
    manualUntil = millis() + 30000;
    server.sendHeader("Location", "/");
    server.send(303);
  });
  server.on("/hat", HTTP_POST, [] {
    setHatPref(server.arg("hat").toInt());
    setScreen(SCR_MASCOT);
    manualUntil = millis() + 30000;
    server.sendHeader("Location", "/");
    server.send(303);
  });
  server.on("/ota", HTTP_POST, [] {
    String r = server.arg("repo");
    r.trim();
    if (r.startsWith("https://github.com/")) r.remove(0, 19);
    while (r.endsWith("/")) r.remove(r.length() - 1);
    if (r.endsWith(".git")) r.remove(r.length() - 4);
    if (r.length() == 0) {             // empty field = back to the built-in repository
      strlcpy(otaRepo, OTA_REPO, sizeof(otaRepo));
      prefs.remove("otarepo");
    } else if (validRepo(r.c_str())) {
      strlcpy(otaRepo, r.c_str(), sizeof(otaRepo));
      prefs.putString("otarepo", otaRepo);
    }
    otaAuto = server.hasArg("auto");
    prefs.putBool("otaauto", otaAuto);
    if (server.arg("action") == "now") {
      otaCheckNow = true;
      otaStatus = "a verificar...";
    }
    server.sendHeader("Location", "/");
    server.send(303);
  });
  server.on("/display", HTTP_POST, [] {
    int b = server.arg("bright").toInt();
    if (b >= 10 && b <= 100) { brightPref = b; prefs.putUChar("bright", brightPref); }
    if (server.hasArg("rest")) {
      int r = server.arg("rest").toInt();
      if (r >= 0 && r <= 240) { restMin = r; prefs.putUChar("restMin", restMin); }
    }
    activity();
    setResting(false);
    blApply();
    server.sendHeader("Location", "/");
    server.send(303);
  });
  server.on("/city", HTTP_POST, [] {
    setCity(server.arg("city").c_str());
    server.sendHeader("Location", "/");
    server.send(303);
  });
  server.on("/reset-wifi", HTTP_POST, [] {
    server.send(200, "text/html; charset=utf-8", "<meta charset=utf-8>A repor... liga-te ao Wi-Fi ClaudeDesk.");
    delay(500);
    wm.resetSettings();
    ESP.restart();
  });
  server.onNotFound([] { server.send(404, "text/plain", "not found"); });
  server.begin();
}

// ---------------------------------------------------------------- Wi-Fi
bool portalUsed = false;   // Wi-Fi was just configured: show the "Pronto!" screen
void saveParams() {
  setCity(cityParam.getValue());
  const char *pv = petParam.getValue();
  if (pv && pv[0]) setPet(atoi(pv));
  Serial.printf("[wm] city=%s\n", cityBuf);
}

void setupWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(HOSTNAME);
  wm.setHostname(HOSTNAME);
  wm.setTitle(DEVICE_NAME);
  wm.setDarkMode(true);
  wm.setCustomHeadElement(
      "<style>button,input[type=submit]{background-color:#d97757!important;border-color:#d97757!important;color:#141413!important}"
      "h1,h3{color:#d97757}a{color:#d97757}</style>");
  wm.addParameter(&cityParam);
  static String sel;
  sel = "<label for='psel'>Mascote</label><select id='psel' style='width:100%;padding:6px;margin:6px 0 12px' "
        "onchange=\"document.getElementById('pet').value=this.value\">";
  for (int i = 0; i < PET_COUNT; i++)
    sel += "<option value='" + String(i) + "'" + (i == petIdx ? " selected" : "") + ">" + PETS[i].webName + "</option>";
  sel += "</select>";
  static char pv[4];
  snprintf(pv, sizeof(pv), "%d", petIdx);
  petParam.setValue(pv, 2);
  petSelect = new WiFiManagerParameter(sel.c_str());
  wm.addParameter(petSelect);
  wm.addParameter(&petParam);
  wm.setSaveParamsCallback(saveParams);
  wm.setSaveConfigCallback(saveParams);
  wm.setConnectTimeout(25);
  wm.setConfigPortalTimeout(600);   // after 10 min without setup, reboot and retry
  static std::vector<const char *> menu = {"wifi", "info", "exit"};
  wm.setMenu(menu);
  wm.setAPCallback([](WiFiManager *) {
    Serial.println("[wm] portal started");
    portalUsed = true;
    renderFrame(drawPortal);
  });
  bootStatus = "A ligar ao Wi-Fi...";
  renderFrame(drawSplash);
  if (!wm.autoConnect(AP_NAME)) {
    Serial.println("[wm] portal timeout, restarting");
    ESP.restart();
  }
  WiFi.setAutoReconnect(true);
  Serial.printf("[wifi] connected %s\n", WiFi.localIP().toString().c_str());
}

void animateSplash(uint32_t ms, bool stopWhenTimeValid = false) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    if (stopWhenTimeValid && time(nullptr) > 1700000000) break;
    frame++;
    updateFlakes(1.0f);
    renderFrame(drawSplash);
    delay(30);
  }
}

// ---------------------------------------------------------------- setup / loop
void setup() {
  Serial.begin(115200);
  delay(50);
  Serial.println("\n[claudedesk] boot");

  pinMode(TFT_VCC_PIN, OUTPUT);
  digitalWrite(TFT_VCC_PIN, LOW);  // power the display
  delay(50);
  tft.init();
  tft.setRotation(0);
  tft.fillScreen(C_BG);
  blInit();

  spr.setColorDepth(16);
  while (!spr.createSprite(240, STRIP_H) && STRIP_H > 20) STRIP_H /= 2;
  Serial.printf("[gfx] strip=%d heap=%u\n", STRIP_H, ESP.getFreeHeap());

  prefs.begin("claudedesk", false);
  String c = prefs.getString("city", "Lisboa");
  strlcpy(cityBuf, c.c_str(), sizeof(cityBuf));
  cityParam.setValue(cityBuf, 47);
  geoLat = prefs.getFloat("lat", NAN);
  geoLon = prefs.getFloat("lon", NAN);
  utcOffset = prefs.getInt("utcoff", 0);
  strlcpy(cityName, prefs.getString("cityName", "").c_str(), sizeof(cityName));
  needGeocode = isnan(geoLat);
  petIdx = prefs.getUChar("pet2", 0);
  hatPref = prefs.getUChar("hat", 0);
  if (hatPref > HAT_COUNT) hatPref = 0;
  if (prefs.isKey("otarepo") && prefs.getString("otarepo").length())   // empty = use the built-in default
    strlcpy(otaRepo, prefs.getString("otarepo").c_str(), sizeof(otaRepo));
  otaAuto = prefs.getBool("otaauto", true);
  if (petIdx >= PET_COUNT) petIdx = 0;
  brightPref = constrain(prefs.getUChar("bright", 100), 10, 100);
  restMin = prefs.getUChar("restMin", 30);
  stDay = prefs.getInt("stDay", 0);
  stLen = prefs.getInt("stLen", 0);
  stBest = prefs.getInt("best", 0);
  streakKnown = stDay > 0;

  randomSeed(esp_random());
  initFlakes();
  touchInit();
  xTaskCreatePinnedToCore(inputTask, "input", 3072, nullptr, 2, nullptr, 1);

  // Boot splash: Christmas only in December and only if the date is already known
  splashXmas = seasonalHat() == HAT_SANTA;
  splashNewYear = seasonalHat() == HAT_PARTY;
  bootStatus = "";
  animateSplash(3000);

  setupWiFi();

  configTime(0, 0, "pool.ntp.org", "time.google.com", "time.cloudflare.com");
  if (MDNS.begin(HOSTNAME)) {
    MDNS.addService("http", "tcp", 80);
    MDNS.addService("claudedesk", "tcp", 80);
  }
  setupServer();
  udp.begin(UDP_PORT);

  // wait (briefly) for NTP so the date is known, then re-apply the month rule
  bootStatus = "A acertar a hora...";
  animateSplash(6000, true);
  splashXmas = seasonalHat() == HAT_SANTA;
  splashNewYear = seasonalHat() == HAT_PARTY;
  static char ipStatic[48];
  snprintf(ipStatic, sizeof(ipStatic), "Ligado! %s  -  %s.local", WiFi.localIP().toString().c_str(), HOSTNAME);
  bootStatus = ipStatic;
  animateSplash(4000);
  if (portalUsed) {   // first setup: show where to install the companion (tap to skip)
    strlcpy(readyIp, WiFi.localIP().toString().c_str(), sizeof(readyIp));
    uint32_t t0 = millis();
    while (millis() - t0 < 30000) {
      server.handleClient();
      frame++;
      updateFlakes(2.0f);
      renderFrame(drawReady);
      if ((evTap || evLong) && millis() - t0 > 1500) break;
      delay(40);
    }
  }

  pinned = prefs.getBool("pinned", false);
  screen = pinned ? min((int)prefs.getUChar("pinScr", 0), SCR_COUNT - 1) : SCR_GENERAL;
  screenSince = millis();
  evTap = evLong = 0;    // ignore presses made during boot / portal
  evReset = false;
  activity();
  blApply();
}

void loop() {
  server.handleClient();
  udpPoll();
  touchPoll();

  // weather every 15 min (retry each minute on failure)
  static uint32_t lastTry = 0;
  if (WiFi.isConnected()) {
    uint32_t interval = wx.valid ? 15UL * 60000 : 60000;
    if (lastTry == 0 || millis() - lastTry > interval) {
      lastTry = millis();
      fetchWeather();
    }
  }

  restPoll();
  blPoll();
  autoRotate();
  otaPoll();

  static uint32_t lastFrame = 0;
  bool anim = screen == SCR_MASCOT && !resting;
  uint32_t fi = anim ? 50 : 120;
  if (celebrating() || attnShown()) fi = 50;
  if (resting) fi = 250;
  if (holdMs > 0) fi = 60;
  if (millis() - lastFrame >= fi) {
    lastFrame = millis();
    frame++;
    if (anim) updateFlakes(2.0f);
    renderFrame(drawCurrent);
  }
  delay(2);
}
