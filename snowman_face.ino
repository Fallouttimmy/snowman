/*
  ============================================================================
   SNOWMAN FACE  -  ESP32-C3 SuperMini + 1.28" round GC9A01 (240x240)
   made by timmethy
  ============================================================================
   Arduino IDE settings
     Board ............ ESP32C3 Dev Module
     USB CDC On Boot .. Enabled   (for Serial monitor)
     Partition Scheme . "Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS)"  <- required for OTA
   Libraries (Library Manager): Adafruit GFX Library, Adafruit GC9A01A
   Wiring: SCLK=4  MOSI=6  DC=3  CS=7  RST=5  (BL tied to 3.3V)  BOOT button = GPIO9

   Controls
     Snowman screen : tap BOOT = open settings
     Settings       : tap = scroll down (wraps) / hold ~0.48 s = open or select

   OTA (GitHub)
     Put two files in the root of your repo:
        version.txt   -> just the version text, e.g.  1.0.1
        firmware.bin  -> Sketch > Export Compiled Binary (the plain .ino.bin, NOT the merged/bootloader one)
     Raise the number in version.txt whenever you push a new firmware.bin.
     (raw.githubusercontent.com caches for a few minutes; a cache-buster is already added.)
  ============================================================================
*/

#include <SPI.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Update.h>
#include <Adafruit_GFX.h>
#include <Adafruit_GC9A01A.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <math.h>
#include <cstdio>
#include <cstring>

// ============================== USER CONFIG ================================
String GITHUB_REPO_URL = "https://github.com/Fallouttimmy/snowman";
const char* CURRENT_FIRMWARE_VERSION = "1.0.7";

// 0 = OFF: at boot the sketch connects to Wi-Fi and checks your repo but never installs by itself.
//          (If an update is found you can hold BOOT on the "Update available" screen to install it.)
// 1 = ON : installs automatically when version.txt differs (at boot and every 30 s while running).
const int AUTO_UPDATE = 1;
// ===========================================================================

static const int TFT_SCLK = 4;
static const int TFT_MOSI = 6;
static const int TFT_DC   = 3;
static const int TFT_CS   = 7;
static const int TFT_RST  = 5;
static const int BOOT_BTN = 9;

static const uint16_t WEB_PORT        = 1236;
static const uint32_t OTA_INTERVAL_MS = 30000;
static const uint32_t HOLD_MS         = 480;
static const uint32_t SPLASH_MS       = 5200;
static const uint32_t MOOD_PERIOD_MS  = 18000;
static const uint32_t BOOT_WIFI_TIMEOUT_MS = 20000;  // show the Wi-Fi animation for up to 20 seconds
static const uint32_t BOOT_CHECK_MIN_MS = 1400;      // keep the cog visible long enough to read
static const uint32_t BOOT_CHECK_MAX_MS = 14000;     // give up if the GitHub request stalls

// ---- eye / motion tuning ----
static const int   EYE_R      = 16;      // eye radius in pixels (was 11)
static const float LOOK_K     = 190.0f;  // eye spring stiffness (higher = snappier)
static const float LOOK_C     = 15.0f;   // eye spring damping
static const float LOOK_AMP_X = 7.5f;    // how far the eyes travel sideways (px)
static const float LOOK_AMP_Y = 6.0f;    // ... and vertically (px)

#define SCR_W 240
#define SCR_H 240

SPIClass spi = SPIClass(FSPI);
Adafruit_GC9A01A tft(&spi, TFT_DC, TFT_CS, TFT_RST);
GFXcanvas16 canvas(SCR_W, SCR_H);
static uint16_t* FB = nullptr;
WebServer server(WEB_PORT);
Preferences prefs;

// ------------------------------ settings -----------------------------------
static uint8_t cBright = 3, cSnow = 0, cExpr = 0, cEye = 0, cNose = 1, cCheeks = 1;
static const uint8_t BRIGHT_PCT[4] = {25, 50, 75, 100};

const char* const O_BRIGHT[] = {"25%", "50%", "75%", "100%"};
const char* const O_SNOW[]   = {"Sometimes", "Gentle", "Off"};
const char* const O_EXPR[]   = {"Auto", "Happy", "Wink", "Shiver", "Sleepy", "Grumpy"};
const char* const O_EYE[]    = {"Coal", "Blue", "Amber", "Emerald"};
const char* const O_NOSE[]   = {"Small", "Classic", "Long"};
const char* const O_CHEEK[]  = {"Soft", "Rosy", "None"};

struct Cat { const char* name; const char* key; const char* const* opts; uint8_t n; uint8_t* val; };
Cat CATS[6] = {
  {"Brightness", "bright", O_BRIGHT, 4, &cBright},
  {"Snowfall",   "snow",   O_SNOW,   3, &cSnow},
  {"Expression", "expr",   O_EXPR,   6, &cExpr},
  {"Eye Color",  "eye",    O_EYE,    4, &cEye},
  {"Carrot Nose","nose",   O_NOSE,   3, &cNose},
  {"Cheeks",     "cheeks", O_CHEEK,  3, &cCheeks}
};

static String savedSsid, savedPass;

// --------------------------- math / colour helpers --------------------------
static int16_t SINT[1024];                       // 1024 units = full circle, value -256..256
static inline int isin(int a) { return SINT[a & 1023]; }
static inline int icos(int a) { return SINT[(a + 256) & 1023]; }
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline int imod(int a, int n) { return ((a % n) + n) % n; }
static inline uint16_t C565(int r, int g, int b) {
  r = clampi(r, 0, 255); g = clampi(g, 0, 255); b = clampi(b, 0, 255);
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
static inline float easeIO(float t) {
  t = clampf(t, 0.0f, 1.0f);
  if (t < 0.5f) return 4.0f * t * t * t;
  float u = -2.0f * t + 2.0f;
  return 1.0f - (u * u * u) * 0.5f;
}
static inline float easeOut(float t) { t = clampf(t, 0.0f, 1.0f); float u = 1.0f - t; return 1.0f - u * u * u; }

// a = 0..255 : 0 = keep bg, 255 = fg
static inline uint16_t blend565(uint16_t bg, uint16_t fg, uint8_t a) {
  uint32_t al = ((uint32_t)a + 4) >> 3; if (al > 32) al = 32;
  uint32_t b = ((uint32_t)bg | ((uint32_t)bg << 16)) & 0x07E0F81Fu;
  uint32_t f = ((uint32_t)fg | ((uint32_t)fg << 16)) & 0x07E0F81Fu;
  uint32_t r = (((f - b) * al) >> 5) + b;
  r &= 0x07E0F81Fu;
  return (uint16_t)((r >> 16) | r);
}
// s32 = 0..32  (32 = unchanged)
static inline uint16_t dim565(uint16_t c, int s32) {
  uint32_t v = ((uint32_t)c | ((uint32_t)c << 16)) & 0x07E0F81Fu;
  v = (v * (uint32_t)s32) >> 5; v &= 0x07E0F81Fu;
  return (uint16_t)((v >> 16) | v);
}
static void scaleFB(int s32) {
  if (s32 >= 32) return;
  if (s32 < 0) s32 = 0;
  for (uint32_t i = 0; i < (uint32_t)SCR_W * SCR_H; i++) {
    uint32_t p = FB[i];
    uint32_t v = (p | (p << 16)) & 0x07E0F81Fu;
    v = (v * (uint32_t)s32) >> 5; v &= 0x07E0F81Fu;
    FB[i] = (uint16_t)((v >> 16) | v);
  }
}

static uint16_t SNOW_LUT[256];
static uint16_t CARROT_LUT[256];
static uint8_t  FALL[33];
static uint16_t EYE_MAIN[4], EYE_DARK[4];

static void buildGradient(uint16_t* lut, const uint8_t* idx, const uint8_t col[][3], int n) {
  for (int i = 0; i < 256; i++) {
    int k = 0;
    while (k < n - 2 && i > idx[k + 1]) k++;
    int span = idx[k + 1] - idx[k];
    int f = span ? ((i - idx[k]) * 256) / span : 0;
    f = clampi(f, 0, 256);
    int r = col[k][0] + ((((int)col[k + 1][0] - col[k][0]) * f) >> 8);
    int g = col[k][1] + ((((int)col[k + 1][1] - col[k][1]) * f) >> 8);
    int b = col[k][2] + ((((int)col[k + 1][2] - col[k][2]) * f) >> 8);
    lut[i] = C565(r, g, b);
  }
}

static void buildTables() {
  for (int i = 0; i < 1024; i++) SINT[i] = (int16_t)lroundf(sinf(i * 6.2831853f / 1024.0f) * 256.0f);
  static const uint8_t si[5] = {0, 40, 90, 160, 255};
  static const uint8_t sc[5][3] = {{255, 255, 255}, {246, 250, 255}, {226, 237, 250}, {190, 210, 238}, {140, 166, 208}};
  buildGradient(SNOW_LUT, si, sc, 5);
  static const uint8_t ci[5] = {0, 70, 130, 200, 255};
  static const uint8_t cc[5][3] = {{200, 92, 22}, {255, 178, 72}, {244, 128, 34}, {206, 88, 18}, {150, 62, 12}};
  buildGradient(CARROT_LUT, ci, cc, 5);
  for (int i = 0; i <= 32; i++) { float x = i / 32.0f; float v = 1.0f - sqrtf(x); FALL[i] = (uint8_t)(v * v * 255.0f); }
  EYE_MAIN[0] = C565(24, 26, 34);  EYE_DARK[0] = C565(12, 13, 18);
  EYE_MAIN[1] = C565(48, 124, 245); EYE_DARK[1] = C565(16, 48, 128);
  EYE_MAIN[2] = C565(235, 158, 30); EYE_DARK[2] = C565(128, 76, 8);
  EYE_MAIN[3] = C565(36, 182, 108); EYE_DARK[3] = C565(12, 84, 50);
}

// ------------------------------ drawing helpers -----------------------------
static void blendBlob(int cx, int cy, int r, uint16_t col, int maxA) {
  if (maxA <= 0 || r <= 0) return;
  int r2 = r * r;
  int inv = (32 << 16) / r2;
  int y0 = clampi(cy - r, 0, SCR_H - 1), y1 = clampi(cy + r, 0, SCR_H - 1);
  int x0 = clampi(cx - r, 0, SCR_W - 1), x1 = clampi(cx + r, 0, SCR_W - 1);
  for (int y = y0; y <= y1; y++) {
    int dy = y - cy;
    for (int x = x0; x <= x1; x++) {
      int dx = x - cx;
      int d2 = dx * dx + dy * dy;
      if (d2 >= r2) continue;
      int idx = (d2 * inv) >> 16;
      if (idx > 32) idx = 32;
      int a = (FALL[idx] * maxA) >> 8;
      if (a > 2) { uint16_t* p = &FB[y * SCR_W + x]; *p = blend565(*p, col, (uint8_t)a); }
    }
  }
}

static void fillSnow(int lx, int ly) {
  for (int y = 0; y < SCR_H; y++) {
    int dy = y - ly; int dy2 = dy * dy;
    uint16_t* row = FB + y * SCR_W;
    for (int x = 0; x < SCR_W; x++) {
      int dx = x - lx;
      int d = (dx * dx + dy2) >> 7;
      row[x] = SNOW_LUT[d > 255 ? 255 : d];
    }
  }
}

static void drawRing(int cx, int cy, int r, int th, float frac, uint16_t col) {
  if (frac <= 0.0f) return;
  if (frac > 1.0f) frac = 1.0f;
  const int steps = 260;
  int n = (int)(frac * steps + 0.5f);
  int rad = th / 2; if (rad < 1) rad = 1;
  for (int i = 0; i <= n && i < steps + 1; i++) {
    int a = (i * 1024) / steps - 256;
    int x = cx + ((icos(a) * r) >> 8);
    int y = cy + ((isin(a) * r) >> 8);
    canvas.fillCircle(x, y, rad, col);
  }
}

static void textCenter(const char* s, int cx, int baseline, uint16_t col) {
  int16_t x1, y1; uint16_t w, h;
  canvas.getTextBounds(s, 0, 0, &x1, &y1, &w, &h);
  canvas.setTextColor(col);
  canvas.setCursor(cx - (int)w / 2 - x1, baseline);
  canvas.print(s);
}
static void textCenterDefault(const char* s, int cx, int top, int size, uint16_t col) {
  canvas.setFont(NULL);
  canvas.setTextSize(size);
  int16_t x1, y1; uint16_t w, h;
  canvas.getTextBounds(s, 0, 0, &x1, &y1, &w, &h);
  canvas.setTextColor(col);
  canvas.setCursor(cx - (int)w / 2 - x1, top - y1);
  canvas.print(s);
  canvas.setTextSize(1);
}

static void present(float fade) {
  float s = (BRIGHT_PCT[cBright] * 0.01f) * fade;
  int s32 = (int)(s * 32.0f + 0.5f);
  scaleFB(s32);
  tft.drawRGBBitmap(0, 0, FB, SCR_W, SCR_H);
}

// ------------------------------ liquid wave ---------------------------------
static void drawWave(uint32_t ms, int yOff) {
  memset(FB, 0, (size_t)SCR_W * SCR_H * 2);
  int t1 = (int)((ms * 11u) >> 6), t2 = (int)((ms * 7u) >> 6);
  int t3 = (int)((ms * 5u) >> 6),  t4 = (int)((ms * 13u) >> 6);
  for (int x = 0; x < SCR_W; x++) {
    int cy  = 120 + yOff + ((isin(x * 3 + t1) * 26) >> 8) + ((isin(x * 7 - t2) * 8) >> 8);
    int top = cy - 22 - ((isin(x * 5 + t3 + 200) * 15) >> 8);
    int bot = cy + 18 + ((isin(x * 4 - t2 + 90) * 18) >> 8);
    int sp  = 140 + ((isin(x * 2 + t1 + 120) * 100) >> 8);       // specular strength
    int h = bot - top; if (h < 4) h = 4;
    int inv = 65536 / h;
    int patch = isin(x * 3 + t3 + 300);
    int glowAmp = 90 + ((patch * 70) >> 8);

    // faint cyan halo above the top edge
    for (int k = 3; k >= 1; k--) {
      int y = top - k; if (y < 0 || y >= SCR_H) continue;
      int i = (sp * (4 - k) * (4 - k)) / 48;
      FB[y * SCR_W + x] = C565((i * 190) >> 8, (i * 235) >> 8, (i * 245) >> 8);
    }
    // crisp silver-cyan specular edge (2 rows)
    for (int r = 0; r < 2; r++) {
      int y = top + r; if (y < 0 || y >= SCR_H) continue;
      int lv = r == 0 ? sp : (sp * 45) / 100;
      FB[y * SCR_W + x] = C565((lv * 215) >> 8, (lv * 245) >> 8, (lv * 255) >> 8);
    }
    // glossy body
    int ys = top + 2; if (ys < 0) ys = 0;
    int ye = bot; if (ye > SCR_H - 1) ye = SCR_H - 1;
    for (int y = ys; y <= ye; y++) {
      int v = ((y - top) * inv) >> 8; if (v > 256) v = 256;
      int r, g, b;
      if (v < 128) { int f = v * 2; r = 46 + (((10 - 46) * f) >> 8); g = 86 + (((26 - 86) * f) >> 8); b = 96 + (((34 - 96) * f) >> 8); }
      else { int f = (v - 128) * 2; r = 10 + (((16 - 10) * f) >> 8); g = 26 + (((22 - 26) * f) >> 8); b = 34 + (((30 - 34) * f) >> 8); }
      int m = isin(x * 5 + y * 7 + t4);
      r += (m * 4) >> 8; g += (m * 10) >> 8; b += (m * 12) >> 8;
      int hl = isin(x * 3 - y * 5 + t1) - 170;
      if (hl > 0) { int hh = (hl * 90) >> 8; r += hh >> 1; g += hh; b += hh; }
      int cu = patch - 40;
      if (cu > 0) { cu = (cu * v) >> 9; r += (cu * 230) >> 8; g += (cu * 95) >> 8; b += (cu * 25) >> 8; }
      FB[y * SCR_W + x] = C565(r, g, b);
    }
    // warm copper glow underneath
    for (int k = 1; k <= 24; k++) {
      int y = bot + k; if (y >= SCR_H) break; if (y < 0) continue;
      int q = 24 - k;
      int i = (q * q * glowAmp) / 576;
      FB[y * SCR_W + x] = C565((i * 235) >> 8, (i * 105) >> 8, (i * 30) >> 8);
    }
  }
}

// =============================== SNOWMAN ====================================
enum { M_EYEL, M_EYER, M_TILT, M_BROW, M_CURVE, M_SHIVER, M_BLUE, M_CHEEK, M_SLEEPY, M_LOOK, NM };
static const float MOODS[5][NM] = {
  /* Happy  */ {1.00f, 1.00f,  0.00f, 0.00f,  1.00f, 0.0f, 0.0f, 1.00f, 0.0f, 1.00f},
  /* Wink   */ {1.00f, 0.00f,  0.00f, 0.00f,  0.85f, 0.0f, 0.0f, 1.15f, 0.0f, 0.80f},
  /* Shiver */ {1.00f, 1.00f, -0.35f, 0.55f, -0.25f, 1.0f, 1.0f, 1.20f, 0.0f, 0.45f},
  /* Sleepy */ {0.26f, 0.26f,  0.00f, 0.00f,  0.12f, 0.0f, 0.0f, 0.85f, 1.0f, 0.15f},
  /* Grumpy */ {0.70f, 0.70f,  1.00f, 1.00f, -0.95f, 0.0f, 0.0f, 0.55f, 0.0f, 0.55f}
};
static float mCur[NM], mFrom[NM];
static int   mTo = 0;
static float mP = 1.0f;
static uint32_t moodStart = 0;

static void requestMood(int idx) { memcpy(mFrom, mCur, sizeof(mCur)); mTo = idx; mP = 0.0f; }
static void updateMood(float dt, uint32_t now) {
  if (cExpr == 0) {
    if (now - moodStart >= MOOD_PERIOD_MS) { moodStart = now; requestMood((mTo + 1) % 5); }
  } else if (mTo != (int)cExpr - 1) {
    requestMood((int)cExpr - 1);
  }
  if (mP < 1.0f) { mP += dt / 2.6f; if (mP > 1.0f) mP = 1.0f; }
  float e = easeIO(mP);
  for (int k = 0; k < NM; k++) mCur[k] = mFrom[k] + (MOODS[mTo][k] - mFrom[k]) * e;
}

// blink / look / surprise / nose springs
static float blinkT = -1.0f, blinkV = 0.0f;
static uint32_t nextBlink = 0, nextLook = 0;
static float lookX = 0, lookY = 0, lookVX = 0, lookVY = 0, lookTX = 0, lookTY = 0;
static float surprise = 0, surpriseTimer = 0, surpriseCool = 0;
static float nb = 0, nbv = 0, nbx = 0, nbxv = 0;
static int tipX = 120, tipY = 160;
static int eyeCX[2] = {78, 162}, eyeCY = 94, eyeRad = 11;

// snow
struct Flake { float x, y, ph, vy; uint8_t sz; bool on; };
static Flake flakes[34];
static float spawnAcc = 0, windNow = 0;
static bool flurry = false;
static uint32_t flurryEnd = 0, nextFlurry = 0;

// zZ
struct ZZ { float x, y, age; char c; bool on; };
static ZZ zs[4];
static float zSpawn = 0;

static void spawnFlake() {
  for (int i = 0; i < 34; i++) if (!flakes[i].on) {
    flakes[i].on = true; flakes[i].x = (float)random(-10, 250); flakes[i].y = -6.0f;
    flakes[i].vy = (float)random(28, 60); flakes[i].ph = random(0, 628) / 100.0f; flakes[i].sz = (uint8_t)random(0, 3);
    return;
  }
}

static void pickLook(uint32_t now) {
  int best = -1; float bd = 1e9f;
  if (random(0, 100) < 70) {
    for (int i = 0; i < 34; i++) if (flakes[i].on && flakes[i].y > 20 && flakes[i].y < 200) {
      float dx = flakes[i].x - 120, dy = flakes[i].y - 100; float d = dx * dx + dy * dy;
      if (d < bd) { bd = d; best = i; }
    }
  }
  if (best >= 0) { lookTX = clampf((flakes[best].x - 120) / 60.0f, -1, 1); lookTY = clampf((flakes[best].y - 100) / 50.0f, -1, 1); }
  else { lookTX = random(-100, 101) / 100.0f; lookTY = random(-70, 71) / 100.0f; }
  nextLook = now + (uint32_t)random(350, 1300);
}

static void triggerBoop(bool strong) {
  surpriseTimer = strong ? 1.5f : 1.1f; surpriseCool = 1.4f;
  nbv = strong ? -210.0f : -170.0f; nbxv = 70.0f;
}

static void updateSnowman(float dt, uint32_t now) {
  float t = now * 0.001f;
  updateMood(dt, now);

  // blinking
  if (blinkT < 0.0f) { if (now >= nextBlink) blinkT = 0.0f; }
  else { blinkT += dt; if (blinkT >= 0.16f) { blinkT = -1.0f; nextBlink = now + (uint32_t)random(1400, 4000); } }
  blinkV = blinkT < 0.0f ? 0.0f : sinf(3.14159f * blinkT / 0.16f);

  // eye tracking springs
  if (now >= nextLook) pickLook(now);
  float ax = LOOK_K * (lookTX - lookX) - LOOK_C * lookVX;
  float ay = LOOK_K * (lookTY - lookY) - LOOK_C * lookVY;
  lookVX += ax * dt; lookX += lookVX * dt;
  lookVY += ay * dt; lookY += lookVY * dt;

  // surprise + nose bounce
  surpriseTimer -= dt; if (surpriseCool > 0) surpriseCool -= dt;
  float tgt = surpriseTimer > 0 ? 1.0f : 0.0f;
  float rate = tgt > surprise ? 14.0f : 2.6f;
  surprise += (tgt - surprise) * clampf(dt * rate, 0.0f, 1.0f);
  nbv += (-300.0f * nb - 11.0f * nbv) * dt; nb += nbv * dt;
  nbxv += (-260.0f * nbx - 9.0f * nbxv) * dt; nbx += nbxv * dt;

  // snowfall
  windNow = 14.0f * sinf(t * 0.33f) + 7.0f * sinf(t * 0.91f + 1.0f);
  float srate = 0;
  if (cSnow == 1) srate = 3.2f;
  else if (cSnow == 0) {
    if (!flurry && now >= nextFlurry) { flurry = true; flurryEnd = now + (uint32_t)random(6000, 10000); }
    if (flurry) { srate = 6.0f; if (now >= flurryEnd) { flurry = false; nextFlurry = now + (uint32_t)random(22000, 42000); } }
  }
  spawnAcc += srate * dt;
  while (spawnAcc >= 1.0f) { spawnAcc -= 1.0f; spawnFlake(); }
  for (int i = 0; i < 34; i++) {
    Flake& f = flakes[i]; if (!f.on) continue;
    f.y += f.vy * dt;
    f.x += (windNow * (0.6f + f.sz * 0.2f) + 9.0f * sinf(f.ph + t * 1.8f)) * dt;
    float dx = f.x - 120, dy = f.y - 120;
    if (f.y > 252 || f.x < -14 || f.x > 254 || (f.y > 20 && dx * dx + dy * dy > 150.0f * 150.0f)) { f.on = false; continue; }
    // carrot tip hit
    float tx = f.x - tipX, ty = f.y - (tipY - 3);
    if (surpriseCool <= 0 && tx * tx + ty * ty <= 81.0f) { triggerBoop(false); f.on = false; continue; }
    // eye hit -> blink
    for (int e = 0; e < 2; e++) {
      float ex = f.x - eyeCX[e], ey = f.y - eyeCY;
      float rr = eyeRad + 2 + f.sz;
      if (ex * ex + ey * ey <= rr * rr) { if (blinkT < 0.0f) blinkT = 0.0f; f.on = false; break; }
    }
  }

  // sleepy zZ
  if (mCur[M_SLEEPY] > 0.6f) {
    zSpawn -= dt;
    if (zSpawn <= 0) {
      zSpawn = 1.3f;
      for (int i = 0; i < 4; i++) if (!zs[i].on) {
        zs[i].on = true; zs[i].x = 150.0f + random(0, 12); zs[i].y = 60.0f; zs[i].age = 0; zs[i].c = (random(0, 2) ? 'Z' : 'z'); break;
      }
    }
  }
  for (int i = 0; i < 4; i++) if (zs[i].on) {
    zs[i].age += dt; zs[i].x += 5.0f * dt; zs[i].y -= 15.0f * dt;
    if (zs[i].age > 2.8f) zs[i].on = false;
  }
}

// ---- eye -------------------------------------------------------------------
static uint16_t eyeBG[77 * 77];

static void drawEye(int cx, int cy, int lx, int ly, float cover, float slope, int R) {
  const int HB = 38, SZ = 77;
  blendBlob(cx, cy, R + 17, C565(110, 135, 185), 75);           // soft socket shadow
  int x0 = cx - HB, y0 = cy - HB;
  for (int j = 0; j < SZ; j++) {
    int yy = y0 + j;
    for (int i = 0; i < SZ; i++) {
      int xx = x0 + i;
      eyeBG[j * SZ + i] = (xx >= 0 && xx < SCR_W && yy >= 0 && yy < SCR_H) ? FB[yy * SCR_W + xx] : 0;
    }
  }
  int ex = cx + lx, ey = cy + ly;
  canvas.fillCircle(ex, ey, R, EYE_DARK[cEye]);
  if (cEye != 0) canvas.fillCircle(ex, ey, R - 4, EYE_MAIN[cEye]);
  else canvas.fillCircle(ex, ey, R - 2, EYE_MAIN[0]);
  int pr = (R * 42) / 100; if (pr < 3) pr = 3;
  canvas.fillCircle(ex, ey, pr, C565(6, 6, 10));
  int hr = R / 5; if (hr < 1) hr = 1;
  canvas.fillCircle(ex - R / 3, ey - R / 3, hr, C565(255, 255, 255));
  canvas.fillCircle(ex + R / 3, ey + R / 3, hr > 2 ? hr / 2 : 1, C565(150, 162, 185));

  // eyelids: upper + lower close towards the middle line; restore the saved snow
  float c = clampf(cover, 0.0f, 1.0f);
  float LT = -(float)(R + 6), LB = (float)(R + 6), YC = 4.0f;
  float upper = cy + LT + c * (YC - LT);
  float lower = cy + LB - c * (LB - YC);
  float dk = clampf((c - 0.5f) / 0.4f, 0.0f, 1.0f);
  uint16_t lineCol = C565(150 + (int)((30 - 150) * dk), 172 + (int)((34 - 172) * dk), 205 + (int)((46 - 205) * dk));
  bool showLine = (c > 0.03f) || (fabsf(slope) > 0.04f);
  int rl = (R + 1) * (R + 1);
  int rb = R + 7, rb2 = rb * rb;
  for (int dx = -34; dx <= 34; dx++) {
    int px = cx + dx; if (px < 0 || px >= SCR_W) continue;
    int q = rb2 - dx * dx; if (q < 0) q = 0;
    int eu = (int)upper + (4 * q) / rb2 + (int)(slope * dx);
    int el = (int)lower - (3 * q) / rb2;
    for (int py = y0; py < y0 + SZ; py++) {
      if (py < 0 || py >= SCR_H) continue;
      if (py < eu || py > el) FB[py * SCR_W + px] = eyeBG[(py - y0) * SZ + (px - x0)];
    }
    if (showLine) {
      int ddx = px - ex;
      int ddy = eu - ey;
      if (eu >= 0 && eu < SCR_H && ddx * ddx + ddy * ddy <= rl) {
        FB[eu * SCR_W + px] = lineCol;
        if (c > 0.8f && eu + 1 < SCR_H) FB[(eu + 1) * SCR_W + px] = lineCol;
      }
      if (c > 0.05f && c < 0.9f) {
        int ddy2 = el - ey;
        if (el >= 0 && el < SCR_H && ddx * ddx + ddy2 * ddy2 <= rl) FB[el * SCR_W + px] = lineCol;
      }
    }
  }
}

static void drawBrow(int cx, int cy, int sign, float tilt, float amt, float raise) {
  int th = (int)(amt * 5.0f + 0.5f);
  if (th <= 0) return;
  int ix = cx + sign * 18, ox = cx - sign * 24;
  int iy = (int)(cy - 36 - raise + tilt * 9.0f);
  int oy = (int)(cy - 36 - raise - tilt * 6.0f);
  uint16_t col = C565(34, 38, 50);
  for (int k = -(th / 2); k <= th / 2; k++) canvas.drawLine(ix, iy + k, ox, oy + k, col);
  canvas.fillCircle(ix, iy, th / 2, col);
  canvas.fillCircle(ox, oy, th / 2, col);
}

// ---- carrot nose ------------------------------------------------------------
static void drawCarrot(int cx, int by, int len, int hw, int kx, int ky) {
  int tx = cx + kx, ty = by + len + ky;
  if (ty <= by + 4) ty = by + 4;
  tipX = tx; tipY = ty;
  blendBlob(cx + 4, by + len / 2 + 5, len / 2 + 9, C565(70, 90, 130), 50);   // soft drop shadow
  int L0 = cx - hw, R0 = cx + hw;
  static const uint8_t RU[3] = {70, 128, 190};
  static const uint8_t GR[3] = {72, 133, 190};     // groove rows (0..255 of length)
  int grooveY[3];
  for (int g = 0; g < 3; g++) grooveY[g] = by + ((ty - by) * GR[g]) / 255;
  for (int y = by; y <= ty; y++) {
    if (y < 0 || y >= SCR_H) continue;
    int f = ((y - by) << 8) / (ty - by);
    int l = L0 + (((tx - L0) * f) >> 8);
    int r = R0 + (((tx - R0) * f) >> 8);
    int w = r - l;
    if (w < 1) { if (l >= 0 && l < SCR_W) FB[y * SCR_W + l] = CARROT_LUT[128]; continue; }
    int invw = 65536 / w;
    for (int x = l; x <= r; x++) {
      if (x < 0 || x >= SCR_W) continue;
      int u = ((x - l) * invw) >> 8; if (u > 255) u = 255;
      uint16_t col = CARROT_LUT[u];
      if (y - by < 2) col = dim565(col, 22);                       // shadowed base lip
      if (x == l || x == r) col = C565(150, 62, 12);               // outline
      FB[y * SCR_W + x] = col;
    }
    if (w >= 6) {
      // ridge lines: positions are fractions of the row width, then clamped strictly inside (l, r)
      for (int k = 0; k < 3; k++) {
        int rx = l + ((w * RU[k]) >> 8) + (isin(y * 22 + k * 170) >> 7);
        if (rx <= l) rx = l + 1;
        if (rx >= r) rx = r - 1;
        if (rx > l && rx < r && ((y + k * 4) % 10) < 7) FB[y * SCR_W + rx] = C565(166, 70, 14);
      }
      // groove rings: short darker strokes that end well inside the triangle
      for (int g = 0; g < 3; g++) {
        if (y == grooveY[g]) {
          int xe = l + ((w * 150) >> 8);
          for (int x = l + 1; x <= xe && x < r; x++) if (x >= 0 && x < SCR_W) FB[y * SCR_W + x] = C565(178, 76, 16);
        }
      }
    }
  }
}

static void drawPebble(int x, int y, int r) {
  canvas.fillCircle(x, y, r, C565(26, 28, 36));
  canvas.drawPixel(x - 1, y - 1, C565(112, 120, 138));
}

static void drawMouth(int cx, int my, float curve, float shiv, float sp, uint32_t now) {
  const int NP = 7;
  float ph = now * 0.001f * 38.0f;
  for (int i = 0; i < NP; i++) {
    float tt = (i - 3) / 3.0f;
    float x = cx + tt * 46.0f;
    float y = my + curve * 11.0f * (1.0f - tt * tt);
    if (shiv > 0.02f) y += shiv * ((i & 1) ? 1.0f : -1.0f) * 3.0f * sinf(ph);   // chattering
    float a = i * 6.2832f / NP - 1.5708f;
    float ox = cx + cosf(a) * 11.0f, oy = my - 6.0f + sinf(a) * 13.0f;         // "O" ring
    x += (ox - x) * sp; y += (oy - y) * sp;
    drawPebble((int)(x + 0.5f), (int)(y + 0.5f), sp > 0.5f ? 4 : 3);
  }
}

static const uint8_t NOSE_LEN[3] = {28, 40, 54};
static const uint8_t NOSE_HW[3]  = {10, 13, 14};
static const uint8_t CHEEK_A[3]  = {95, 150, 0};

static void renderSnowman(uint32_t now) {
  float t = now * 0.001f;
  float shiv = mCur[M_SHIVER];
  float br = sinf(t * 2.1f);
  float lk = mCur[M_LOOK];
  int ox = (int)(shiv * 2.4f * sinf(t * 62.0f));
  int oy = (int)(shiv * 1.8f * sinf(t * 77.0f + 1.3f) + br * 1.8f);
  int fpx = (int)(lookX * 4.0f * lk), fpy = (int)(lookY * 2.5f * lk);   // whole face leans a little where he looks
  fillSnow(92 + ox - (int)(br * 3) + fpx, 74 + oy - (int)(br * 3) + fpy);

  // cheeks (icy blue when cold)
  if (cCheeks != 2) {
    float ca = CHEEK_A[cCheeks] * mCur[M_CHEEK]; if (ca > 235) ca = 235;
    float bl = clampf(mCur[M_BLUE], 0, 1);
    int rr = (int)(255 + (110 - 255) * bl), gg = (int)(140 + (178 - 140) * bl), bb = (int)(160 + (255 - 160) * bl);
    uint16_t cc = C565(rr, gg, bb);
    int rad = cCheeks == 1 ? 30 : 26;
    blendBlob(56 + ox + fpx / 2, 144 + oy + fpy / 3, rad, cc, (int)ca);
    blendBlob(184 + ox + fpx / 2, 144 + oy + fpy / 3, rad, cc, (int)ca);
  }

  // eyes (big, quick)
  float sp = surprise;
  int R = EYE_R + (int)(sp * 5.0f + 0.5f);
  int lx = (int)(lookX * LOOK_AMP_X * lk);
  int ly = (int)(lookY * LOOK_AMP_Y * lk);
  int ecy = 86 + oy + fpy / 3, elx = 74 + ox + fpx / 3, erx = 166 + ox + fpx / 3;
  float cl = (1.0f - mCur[M_EYEL] * (1.0f - blinkV)) * (1.0f - sp);
  float cr = (1.0f - mCur[M_EYER] * (1.0f - blinkV)) * (1.0f - sp);
  eyeCX[0] = elx + lx; eyeCX[1] = erx + lx; eyeCY = ecy + ly; eyeRad = R;
  float tilt = mCur[M_TILT];
  drawEye(elx, ecy, lx, ly, cl,  tilt * 0.30f, R);
  drawEye(erx, ecy, lx, ly, cr, -tilt * 0.30f, R);
  drawBrow(elx, ecy, +1, tilt, mCur[M_BROW], sp * 6.0f);
  drawBrow(erx, ecy, -1, tilt, mCur[M_BROW], sp * 6.0f);

  // carrot nose + mouth
  drawCarrot(120 + ox + fpx, 118 + oy + fpy / 2, NOSE_LEN[cNose], NOSE_HW[cNose], (int)nbx, (int)nb);
  drawMouth(120 + ox + (fpx * 2) / 3, 190 + oy + fpy / 3, mCur[M_CURVE], shiv, sp, now);

  // sleepy zZ
  for (int i = 0; i < 4; i++) if (zs[i].on) {
    float a = sinf(3.14159f * zs[i].age / 2.8f); if (a < 0) a = 0;
    int sz = 2 + (zs[i].age > 1.2f) + (zs[i].age > 2.0f);
    uint16_t col = C565((int)(235 + (70 - 235) * a), (int)(242 + (100 - 242) * a), (int)(252 + (185 - 252) * a));
    canvas.setFont(NULL); canvas.setTextSize(sz); canvas.setTextColor(col);
    canvas.setCursor((int)zs[i].x, (int)zs[i].y); canvas.print(zs[i].c);
    canvas.setTextSize(1);
  }

  // snowflakes
  for (int i = 0; i < 34; i++) if (flakes[i].on) {
    int r = 1 + (flakes[i].sz == 2 ? 1 : 0);
    int fx = (int)flakes[i].x, fy = (int)flakes[i].y;
    canvas.fillCircle(fx, fy, r + 1, C565(176, 198, 228));
    canvas.fillCircle(fx, fy, r, C565(255, 255, 255));
  }
}

static void snowmanReset(uint32_t now) {
  memcpy(mCur, MOODS[0], sizeof(mCur)); memcpy(mFrom, mCur, sizeof(mCur)); mTo = 0; mP = 1.0f;
  moodStart = now; nextBlink = now + 1800; nextLook = now + 800;
  nextFlurry = now + 9000; flurry = false;
  surprise = 0; surpriseTimer = 0; nb = nbv = nbx = nbxv = 0;
  for (int i = 0; i < 34; i++) flakes[i].on = false;
  for (int i = 0; i < 4; i++) zs[i].on = false;
}

// ================================ BUTTON ====================================
static bool btnDown = false, holdFired = false;
static uint32_t btnT0 = 0;

static void pollButton(uint32_t now, bool& tap, bool& hold) {
  static bool stable = false, last = false;
  static uint32_t chg = 0;
  bool raw = (digitalRead(BOOT_BTN) == LOW);
  if (raw != last) { last = raw; chg = now; }
  if (now - chg >= 22 && raw != stable) {
    stable = raw;
    if (stable) { btnDown = true; btnT0 = now; holdFired = false; }
    else { if (btnDown && !holdFired) tap = true; btnDown = false; }
  }
  if (btnDown && !holdFired && now - btnT0 >= HOLD_MS) { holdFired = true; hold = true; }
}
static float holdProgress(uint32_t now) {
  if (!btnDown || holdFired) return 0.0f;
  uint32_t e = now - btnT0;
  if (e < 140) return 0.0f;
  float p = (float)e / (float)HOLD_MS; return p > 1.0f ? 1.0f : p;
}

// =============================== MENU =======================================
enum { K_OPT = 0, K_INFO = 1, K_FORGET = 2, K_EXIT = 3, K_CHECK = 4 };
static char menuLabel[10][26];
static uint8_t menuKind[10];
static int menuCount = 0, menuLevel = 0, menuCat = 0, menuCheck = -1, lastMain = 0;
static int menuTarget = 0;
static float menuPos = 0, menuVel = 0;
static float cardT = 1.0f; static int cardDir = 0;

enum OtaStatus : uint8_t { OTA_IDLE, OTA_CHECKING, OTA_CURRENT, OTA_AVAILABLE, OTA_OFFLINE, OTA_FAILED, OTA_INSTALLING };
static volatile OtaStatus otaStatus = OTA_IDLE;
static volatile bool otaCheckRequested = false;
static char otaVer[28] = {0};

static bool requestOtaCheck();
static const char* otaStatusLabel();
static const char* otaStatusKey();

static void addItem(const char* s, uint8_t kind) {
  if (menuCount >= 10) return;
  strncpy(menuLabel[menuCount], s, 25); menuLabel[menuCount][25] = 0; menuKind[menuCount] = kind; menuCount++;
}
static void buildMenu(int level, int cat) {
  menuLevel = level; menuCat = cat; menuCheck = -1; menuCount = 0;
  char buf[32];
  if (level == 0) {
    for (int i = 0; i < 6; i++) addItem(CATS[i].name, K_OPT);
    addItem("Wi-Fi :1236", K_OPT);
    addItem("Version", K_INFO);
    addItem("Exit", K_EXIT);
    menuTarget = lastMain;
  } else if (cat < 6) {
    for (int j = 0; j < CATS[cat].n; j++) addItem(CATS[cat].opts[j], K_OPT);
    addItem("Exit", K_EXIT);
    menuCheck = *CATS[cat].val;
    menuTarget = menuCheck;
  } else if (cat == 6) {
    addItem("AP: snowman setup", K_INFO);
    addItem("192.168.4.1:1236", K_INFO);
    addItem("snowman.local:1236", K_INFO);
    if (WiFi.status() == WL_CONNECTED) {
      snprintf(buf, sizeof buf, "Home: %.14s", WiFi.SSID().c_str()); addItem(buf, K_INFO);
      snprintf(buf, sizeof buf, "%s:1236", WiFi.localIP().toString().c_str()); addItem(buf, K_INFO);
    } else addItem(savedSsid.length() ? "Home: connecting..." : "Home: not set", K_INFO);
    if (savedSsid.length()) addItem("Forget Wi-Fi", K_FORGET);
    addItem("Exit", K_EXIT);
    menuTarget = 0;
  } else {
    snprintf(buf, sizeof buf, "Firmware v%s", CURRENT_FIRMWARE_VERSION);
    addItem(buf, K_INFO);
    addItem("Check for update", K_CHECK);
    snprintf(buf, sizeof buf, "Status: %s", otaStatusLabel());
    addItem(buf, K_INFO);
    addItem("Exit", K_EXIT);
    menuTarget = 0;
  }
  menuPos = (float)menuTarget; menuVel = 0; cardT = 0.0f;
}

static void saveCfg() {
  prefs.putUChar("br", cBright); prefs.putUChar("sn", cSnow); prefs.putUChar("ex", cExpr);
  prefs.putUChar("ey", cEye); prefs.putUChar("no", cNose); prefs.putUChar("ch", cCheeks);
}
static void applySetting(int cat, int v) {
  if (cat < 0 || cat > 5 || v < 0 || v >= CATS[cat].n) return;
  *CATS[cat].val = (uint8_t)v;
  saveCfg();
  if (cat == 1) { flurry = false; nextFlurry = millis() + 2500; }
  if (cat == 2 && cExpr == 0) moodStart = millis();
}

static void forgetWifi() {
  savedSsid = ""; savedPass = "";
  prefs.remove("ssid"); prefs.remove("pass");
  WiFi.disconnect(false);
}

enum State { S_BOOT, S_WIFI_FAIL, S_OTA_CHECK, S_BOOT_RES, S_SPLASH, S_FACE_IN, S_SNOW, S_TO_MENU, S_MENU, S_TO_SNOW, S_OTA_COUNT, S_OTA_FAIL };
static State state = S_BOOT;
static uint32_t stStart = 0;

static void enterMenu() {
  buildMenu(0, 0); cardT = 1.0f; cardDir = 0;
  state = S_TO_MENU; stStart = millis();
}
static void leaveMenu() { state = S_TO_SNOW; stStart = millis(); }

static void menuSelect() {
  int idx = imod(menuTarget, menuCount); uint8_t k = menuKind[idx];
  if (menuLevel == 0) {
    if (idx < 6)       { lastMain = idx; buildMenu(1, idx); cardDir = 1; }
    else if (idx == 6) { lastMain = idx; buildMenu(1, 6);   cardDir = 1; }
    else if (idx == 7) { lastMain = idx; buildMenu(1, 7);   cardDir = 1; }
    else leaveMenu();
  } else {
    if (k == K_EXIT)        { buildMenu(0, 0); cardDir = -1; }
    else if (k == K_FORGET) { forgetWifi(); buildMenu(1, 6); cardDir = 1; }
    else if (k == K_OPT && menuCat < 6) { applySetting(menuCat, idx); buildMenu(0, 0); cardDir = -1; }
    else if (k == K_CHECK) { requestOtaCheck(); menuTarget = 2; menuVel += 2.5f; }
    else menuVel += 2.5f;                                           // info rows: small nudge
  }
}

static void renderMenu(uint32_t now, float dt) {
  if (menuLevel && menuCat == 7 && menuCount > 2)
    snprintf(menuLabel[2], sizeof menuLabel[2], "Status: %s", otaStatusLabel());

  // spring-damper scroll physics (sub-stepped)
  float rem = dt;
  while (rem > 0.0f) {
    float h = rem > 0.01f ? 0.01f : rem; rem -= h;
    float acc = 150.0f * ((float)menuTarget - menuPos) - 15.0f * menuVel;
    menuVel += acc * h; menuPos += menuVel * h;
  }
  if (cardT < 1.0f) { cardT += dt / 0.34f; if (cardT > 1.0f) cardT = 1.0f; }
  float e = easeOut(cardT);
  float xo = (1.0f - e) * 60.0f * cardDir;

  drawWave(now, 0);
  scaleFB(14);                                                      // darken wave behind the text

  int nearest = imod((int)floorf(menuPos + 0.5f), menuCount);
  canvas.setFont(&FreeSans9pt7b);
  const char* title = menuLevel == 0 ? "Settings" : (menuCat < 6 ? CATS[menuCat].name : (menuCat == 6 ? "Wi-Fi :1236" : "Version"));
  textCenter(title, 120 + (int)(xo * 0.4f), 30, C565((int)(110 * e), (int)(205 * e), (int)(225 * e)));

  for (int i = 0; i < menuCount; i++) {
    float d = i - menuPos;
    d -= menuCount * floorf((d + menuCount * 0.5f) / menuCount);
    if (fabsf(d) > 2.15f) continue;
    float yc = 122.0f + d * 36.0f;
    float dy = yc - 120.0f;
    float a = 1.0f - fabsf(d) * 0.36f; if (a < 0.08f) a = 0.08f; a *= e;
    bool big = (i == nearest);
    int16_t bx, by; uint16_t bw, bh;
    float rr = 106.0f * 106.0f - dy * dy; float cxo = rr > 0 ? sqrtf(rr) : 0.0f;
    int xs = (int)(120.0f - cxo + 20.0f + xo);
    canvas.setFont(big ? (const GFXfont*)&FreeSansBold12pt7b : (const GFXfont*)&FreeSans9pt7b);
    canvas.getTextBounds(menuLabel[i], 0, 0, &bx, &by, &bw, &bh);
    if (big) {
      float r2 = 112.0f * 112.0f - dy * dy; int re = 120 + (int)(r2 > 0 ? sqrtf(r2) : 0.0f) - 8;
      if (xs + (int)bw > re) { big = false; canvas.setFont(&FreeSans9pt7b); canvas.getTextBounds(menuLabel[i], 0, 0, &bx, &by, &bw, &bh); }
    }
    int base = (int)yc + (big ? 8 : 5);
    if (big) {
      // soft glowing capsule behind the selected row
      int gx0 = clampi(xs - 14, 0, SCR_W - 1), gx1 = clampi(xs + (int)bw + 14, 0, SCR_W - 1);
      for (int ry = -16; ry <= 16; ry++) {
        int py = (int)yc + ry; if (py < 0 || py >= SCR_H) continue;
        int al = (int)(40.0f * e * (1.0f - (ry * ry) / 289.0f));
        if (al < 3) continue;
        for (int px = gx0; px <= gx1; px++) { uint16_t* p = &FB[py * SCR_W + px]; *p = blend565(*p, C565(90, 220, 240), (uint8_t)al); }
      }
      canvas.fillCircle(xs - 18, (int)yc, 3, C565((int)(120 * e), (int)(235 * e), (int)(255 * e)));
    }
    uint16_t col = big ? C565((int)(235 * a), (int)(252 * a), (int)(255 * a)) : C565((int)(140 * a), (int)(172 * a), (int)(188 * a));
    canvas.setTextColor(col);
    canvas.setCursor(xs - bx, base);
    canvas.print(menuLabel[i]);
    if (menuCheck == i) canvas.fillCircle(xs + (int)bw + (big ? 22 : 12), (int)yc, big ? 4 : 3, C565((int)(100 * a), (int)(235 * a), (int)(190 * a)));
  }

  canvas.setFont(NULL); canvas.setTextSize(1);
  textCenterDefault("tap: next   hold: select", 120, 222, 1, C565(70, 100, 112));

  float hp = holdProgress(now);
  if (hp > 0.0f) {
    drawRing(120, 120, 114, 4, 1.0f, C565(22, 44, 52));
    drawRing(120, 120, 114, 5, hp, C565(130, 240, 255));
  }
}

// ============================== WEB / WIFI ===================================
static bool scanReq = false, wasConn = false;
static uint32_t lastConnTry = 0;

static const char* otaStatusLabel() {
  switch (otaStatus) {
    case OTA_CHECKING: return "Checking...";
    case OTA_CURRENT: return "Up to date";
    case OTA_AVAILABLE: return "Update found";
    case OTA_OFFLINE: return "No Wi-Fi connection";
    case OTA_FAILED: return "Check failed";
    case OTA_INSTALLING: return "Installing";
    default: return "Not checked";
  }
}

static const char* otaStatusKey() {
  switch (otaStatus) {
    case OTA_CHECKING: return "checking";
    case OTA_CURRENT: return "current";
    case OTA_AVAILABLE: return "available";
    case OTA_OFFLINE: return "offline";
    case OTA_FAILED: return "failed";
    case OTA_INSTALLING: return "installing";
    default: return "idle";
  }
}

static String jsonEsc(const String& s) {
  String o; o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if ((uint8_t)c < 0x20) o += ' ';
    else o += c;
  }
  return o;
}

static String stateJson() {
  String s = "{\"fw\":\""; s += CURRENT_FIRMWARE_VERSION; s += "\",\"cfg\":{";
  for (int i = 0; i < 6; i++) { s += "\""; s += CATS[i].key; s += "\":"; s += String((int)*CATS[i].val); if (i < 5) s += ","; }
  bool c = (WiFi.status() == WL_CONNECTED);
  s += "},\"wifi\":{\"connected\":"; s += c ? "true" : "false";
  s += ",\"ssid\":\""; s += c ? jsonEsc(WiFi.SSID()) : String(""); s += "\"";
  s += ",\"ip\":\""; s += c ? WiFi.localIP().toString() : String(""); s += "\"";
  s += ",\"saved\":\""; s += jsonEsc(savedSsid); s += "\"";
  s += ",\"rssi\":"; s += String(c ? WiFi.RSSI() : 0);
  s += ",\"ap\":\"snowman setup\"},\"ota\":{\"status\":\""; s += otaStatusKey();
  s += "\",\"latest\":\""; s += jsonEsc(String(otaVer)); s += "\"}}";
  return s;
}

static void sendJson(const String& body) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", body);
}

static void handleSet() {
  String k = server.arg("k"); int v = server.arg("v").toInt();
  for (int i = 0; i < 6; i++) if (k == CATS[i].key) { applySetting(i, v); break; }
  sendJson(stateJson());
}
static void handleScan() {
  if (server.hasArg("rescan")) { WiFi.scanDelete(); WiFi.scanNetworks(true); scanReq = true; }
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_FAILED && !scanReq) { WiFi.scanNetworks(true); scanReq = true; n = WIFI_SCAN_RUNNING; }
  String out;
  if (n == WIFI_SCAN_RUNNING) out = "{\"scanning\":true,\"networks\":[]}";
  else if (n < 0) { scanReq = false; out = "{\"scanning\":false,\"networks\":[]}"; }
  else {
    out = "{\"scanning\":false,\"networks\":[";
    bool first = true; int shown = 0;
    for (int i = 0; i < n && shown < 24; i++) {
      String ss = WiFi.SSID(i);
      if (!ss.length()) continue;
      bool dup = false;
      for (int j = 0; j < i; j++) if (WiFi.SSID(j) == ss) { dup = true; break; }
      if (dup) continue;
      if (!first) out += ",";
      first = false; shown++;
      out += "{\"ssid\":\""; out += jsonEsc(ss); out += "\",\"rssi\":"; out += String(WiFi.RSSI(i));
      out += ",\"lock\":"; out += (WiFi.encryptionType(i) != WIFI_AUTH_OPEN) ? "true" : "false"; out += "}";
    }
    out += "]}";
  }
  sendJson(out);
}
static void handleWifiConnect() {
  String s = server.arg("ssid"), p = server.arg("pass");
  if (!s.length()) { server.send(400, "application/json", "{\"ok\":false}"); return; }
  savedSsid = s; savedPass = p;
  prefs.putString("ssid", s); prefs.putString("pass", p);
  WiFi.disconnect(false);
  WiFi.begin(savedSsid.c_str(), savedPass.c_str());
  lastConnTry = millis();
  sendJson("{\"ok\":true}");
}
static void handleWifiForget() { forgetWifi(); sendJson("{\"ok\":true}"); }
static void handleBoop() { triggerBoop(true); sendJson("{\"ok\":true}"); }
static void handleOtaCheck() {
  if (requestOtaCheck() || otaStatus == OTA_CHECKING) { sendJson("{\"ok\":true,\"status\":\"checking\"}"); return; }
  if (otaStatus == OTA_OFFLINE) {
    server.send(503, "application/json", "{\"ok\":false,\"error\":\"wifi_disconnected\"}");
    return;
  }
  server.send(409, "application/json", "{\"ok\":false,\"error\":\"update_in_progress\"}");
}

const char INDEX_HTML[] PROGMEM = R"rawliteral(<!DOCTYPE html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<title>Snowman Remote</title>
<style>
:root{--g:rgba(255,255,255,.075);--b:rgba(255,255,255,.17);--ac:#6fe3f2;--ac2:#2a8aa6;--tx:#e9f6f8}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
html,body{margin:0;min-height:100%;background:#000;color:var(--tx);font-family:system-ui,-apple-system,"Segoe UI",Roboto,sans-serif}
#bg{position:fixed;inset:0;width:100%;height:100%;z-index:0}
main{position:relative;z-index:1;max-width:720px;margin:0 auto;padding:28px 16px 70px}
h1{margin:0;font-size:27px;font-weight:650;letter-spacing:.3px}
.sub{opacity:.6;font-size:13px;margin:4px 0 14px}
.card{background:var(--g);border:1px solid var(--b);border-radius:22px;padding:18px;margin:14px 0;backdrop-filter:blur(20px) saturate(150%);-webkit-backdrop-filter:blur(20px) saturate(150%);box-shadow:0 14px 44px rgba(0,0,0,.5),inset 0 1px 0 rgba(255,255,255,.14)}
.card h2{margin:0 0 12px;font-size:13px;font-weight:600;text-transform:uppercase;letter-spacing:1.6px;color:var(--ac)}
.group{margin:14px 0 4px}.group h3{margin:0 0 7px;font-size:14px;font-weight:500;opacity:.85}
.seg{display:flex;flex-wrap:wrap;gap:8px}
button,select,input{font:inherit;color:inherit}
.seg button,.btn{border:1px solid var(--b);background:rgba(255,255,255,.06);padding:9px 15px;border-radius:999px;cursor:pointer;transition:.18s}
.seg button:hover,.btn:hover{background:rgba(255,255,255,.15)}
.seg button.on{background:linear-gradient(135deg,var(--ac),var(--ac2));color:#02161b;border-color:transparent;font-weight:650;box-shadow:0 4px 18px rgba(111,227,242,.35)}
.btn.main{background:linear-gradient(135deg,#ffb067,#e0662b);color:#1d0a00;border-color:transparent;font-weight:650;padding:12px 20px}
select,input{width:100%;padding:11px 13px;border-radius:14px;border:1px solid var(--b);background:rgba(0,0,0,.38);outline:none}
select option{background:#0b1b20}
.row{display:flex;gap:8px;margin:9px 0;flex-wrap:wrap}.row>*{flex:1}
.small{font-size:12px;opacity:.62;margin-top:8px;line-height:1.5}
.st{font-size:13px;margin-top:10px;color:#bfe9ef;min-height:18px}
</style></head><body><canvas id="bg"></canvas><main>
<h1>&#9731;&#65039; Snowman Remote</h1><p class="sub" id="fw">connecting&hellip;</p>
<section class="card"><h2>Live control</h2><div id="ctl"></div>
<div class="row" style="margin-top:16px"><button class="btn main" id="boop">&#129365; Boop Carrot Nose</button></div></section>
<section class="card"><h2>Firmware update</h2>
<div class="row"><button class="btn main" id="ota-check">Check for update</button></div>
<div class="st" id="ota-st">Not checked</div>
</section>
<section class="card"><h2>Wi-Fi setup</h2>
<div class="row"><select id="ssid"><option>Scanning&hellip;</option></select><button class="btn" id="rescan" style="flex:0 0 auto">Rescan</button></div>
<input id="pass" type="password" placeholder="Password (empty for open networks)" autocomplete="off">
<div class="row"><button class="btn main" id="conn">Connect</button><button class="btn" id="forget">Forget</button></div>
<div class="st" id="wst"></div><div class="small" id="scanst"></div>
<div class="small">The open hotspot <b>snowman setup</b> stays on at 192.168.4.1:1236, even when connected to your home Wi-Fi (snowman.local:1236). Your link to the hotspot may blink for a moment while it connects.</div></section>
</main>
<script>
const $=s=>document.querySelector(s),sleep=ms=>new Promise(r=>setTimeout(r,ms));
const CATS=[["bright","Brightness",["25%","50%","75%","100%"]],["snow","Snowfall",["Sometimes","Gentle","Off"]],["expr","Expression",["Auto","Happy","Wink","Shiver","Sleepy","Grumpy"]],["eye","Eye Color",["Coal","Blue","Amber","Emerald"]],["nose","Carrot Nose",["Small","Classic","Long"]],["cheeks","Cheeks",["Soft","Rosy","None"]]];
async function api(u,o){const r=await fetch(u,o);return r.json()}
function build(){const box=$('#ctl');CATS.forEach(([k,label,opts])=>{const d=document.createElement('div');d.className='group';const h=document.createElement('h3');h.textContent=label;const seg=document.createElement('div');seg.className='seg';seg.id='seg-'+k;opts.forEach((o,i)=>{const b=document.createElement('button');b.textContent=o;b.dataset.i=i;b.onclick=()=>setv(k,i);seg.appendChild(b)});d.appendChild(h);d.appendChild(seg);box.appendChild(d)})}
function paint(s){$('#fw').textContent='Firmware v'+s.fw;for(const k in s.cfg)document.querySelectorAll('#seg-'+k+' button').forEach(b=>b.classList.toggle('on',+b.dataset.i===s.cfg[k]));
const w=s.wifi;$('#wst').textContent=w.connected?('Connected to '+w.ssid+' \u00b7 '+w.ip+' \u00b7 http://snowman.local:1236 \u00b7 '+w.rssi+' dBm'):(w.saved?('Saved: '+w.saved+' \u2013 not connected'):'Not connected to a home network');
const o=s.ota,labels={idle:'Not checked',checking:'Checking...',current:'Up to date',available:'Update found',offline:'Connect Snowman to Wi-Fi',failed:'Check failed',installing:'Installing...'};
$('#ota-st').textContent=(labels[o.status]||'Unknown')+(o.status==='available'&&o.latest?' (v'+o.latest+')':'');
$('#ota-check').disabled=['checking','available','installing'].includes(o.status)}
async function setv(k,i){try{paint(await api('/set?k='+k+'&v='+i))}catch(e){}}
let scanning=false;
async function scan(re){if(scanning)return;scanning=true;$('#scanst').textContent='Scanning\u2026';try{let d=await api('/scan'+(re?'?rescan=1':''));let n=0;while(d.scanning&&n++<40){await sleep(1200);d=await api('/scan')}
const sel=$('#ssid'),prev=sel.value;sel.innerHTML='';d.networks.forEach(x=>{const o=document.createElement('option');o.value=x.ssid;o.textContent=x.ssid+(x.lock?'  \ud83d\udd12':'')+'  ('+x.rssi+' dBm)';sel.appendChild(o)});
if(!d.networks.length){const o=document.createElement('option');o.textContent='No networks found \u2013 press Rescan';o.value='';sel.appendChild(o)}
if(prev)sel.value=prev;$('#scanst').textContent=d.networks.length+' network(s) found'}catch(e){$('#scanst').textContent='Scan failed'}scanning=false}
async function connect(){const ssid=$('#ssid').value;if(!ssid)return;$('#wst').textContent='Connecting\u2026';
try{await fetch('/wifi/connect',{method:'POST',body:new URLSearchParams({ssid:ssid,pass:$('#pass').value})})}catch(e){}
for(let i=0;i<25;i++){await sleep(1000);try{const s=await api('/api/state');paint(s);if(s.wifi.connected)break}catch(e){}}}
$('#boop').onclick=()=>fetch('/boop');$('#rescan').onclick=()=>scan(true);$('#conn').onclick=connect;
$('#ota-check').onclick=async()=>{try{const d=await api('/ota/check',{method:'POST'});if(!d.ok)$('#ota-st').textContent=d.error==='wifi_disconnected'?'Connect Snowman to home Wi-Fi first':'Update check unavailable'}catch(e){$('#ota-st').textContent='Could not request update check'}};
$('#forget').onclick=async()=>{try{await fetch('/wifi/forget')}catch(e){}};
build();scan(false);
async function poll(){try{paint(await api('/api/state'))}catch(e){}setTimeout(poll,2500)}poll();
// liquid wave background
const cv=$('#bg'),cx=cv.getContext('2d');function rs(){cv.width=innerWidth;cv.height=innerHeight}addEventListener('resize',rs);rs();
function frame(ms){const w=cv.width,h=cv.height,t=ms/1000;cx.globalCompositeOperation='source-over';cx.fillStyle='#000';cx.fillRect(0,0,w,h);
const N=Math.ceil(w/8)+1,T=[],B=[];
for(let i=0;i<=N;i++){const x=i*8,u=x/w*6.283;const c=h*.42+Math.sin(u*.9+t*.5)*h*.07+Math.sin(u*2.1-t*.7)*h*.025;const th=h*.075+Math.sin(u*1.4+t*.6+1)*h*.035;
T.push([x,c-th*.9]);B.push([x,c+th*1.2+Math.sin(u*1.1-t*.5)*h*.04])}
const y0=Math.min(...T.map(p=>p[1])),y1=Math.max(...B.map(p=>p[1]));
const g=cx.createLinearGradient(0,y0,0,y1);g.addColorStop(0,'rgba(64,112,124,.92)');g.addColorStop(.45,'rgba(10,26,34,.96)');g.addColorStop(.8,'rgba(26,22,24,.95)');g.addColorStop(1,'rgba(90,40,16,.9)');
cx.beginPath();T.forEach((p,i)=>i?cx.lineTo(p[0],p[1]):cx.moveTo(p[0],p[1]));for(let i=B.length-1;i>=0;i--)cx.lineTo(B[i][0],B[i][1]);cx.closePath();cx.fillStyle=g;cx.fill();
cx.save();cx.shadowBlur=34;cx.shadowColor='rgba(255,120,40,.8)';cx.strokeStyle='rgba(255,128,48,.55)';cx.lineWidth=3;cx.beginPath();B.forEach((p,i)=>i?cx.lineTo(p[0],p[1]):cx.moveTo(p[0],p[1]));cx.stroke();cx.restore();
cx.save();cx.shadowBlur=14;cx.shadowColor='rgba(150,235,245,.9)';const sg=cx.createLinearGradient(0,0,w,0);sg.addColorStop(0,'rgba(190,230,240,.25)');sg.addColorStop(.5,'rgba(225,250,255,.95)');sg.addColorStop(1,'rgba(190,230,240,.35)');cx.strokeStyle=sg;cx.lineWidth=2;cx.beginPath();T.forEach((p,i)=>i?cx.lineTo(p[0],p[1]):cx.moveTo(p[0],p[1]));cx.stroke();cx.restore();
requestAnimationFrame(frame)}requestAnimationFrame(frame);
</script></body></html>)rawliteral";

static void startWeb() {
  server.on("/", HTTP_GET, []() { server.sendHeader("Cache-Control", "no-store"); server.send_P(200, "text/html", INDEX_HTML); });
  server.on("/api/state", HTTP_GET, []() { sendJson(stateJson()); });
  server.on("/set", HTTP_GET, handleSet);
  server.on("/scan", HTTP_GET, handleScan);
  server.on("/boop", HTTP_GET, handleBoop);
  server.on("/ota/check", HTTP_POST, handleOtaCheck);
  server.on("/wifi/connect", HTTP_POST, handleWifiConnect);
  server.on("/wifi/forget", HTTP_GET, handleWifiForget);
  server.onNotFound([]() { server.send(404, "text/plain", "Not found"); });
  server.begin();
}

static void startWifi() {
  WiFi.persistent(false);
  WiFi.setHostname("snowman");
  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_8_5dBm);        // fixes flaky connections on many C3 SuperMini boards
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
  WiFi.softAP("snowman setup");              // open hotspot, no password
  if (savedSsid.length()) { WiFi.begin(savedSsid.c_str(), savedPass.c_str()); lastConnTry = millis(); }
  if (MDNS.begin("snowman")) MDNS.addService("http", "tcp", WEB_PORT);
}

static void wifiMaintain(uint32_t now) {
  bool c = (WiFi.status() == WL_CONNECTED);
  if (c && !wasConn) { MDNS.end(); if (MDNS.begin("snowman")) MDNS.addService("http", "tcp", WEB_PORT); }
  wasConn = c;
  if (!c && savedSsid.length() && now - lastConnTry > 25000) {
    WiFi.begin(savedSsid.c_str(), savedPass.c_str()); lastConnTry = now;
  }
}

// ================================ OTA ========================================
static volatile bool otaFound = false;
static volatile bool otaBusy = false;
static volatile uint32_t otaBackoffUntil = 0;
static char triedVer[28] = {0};

static String rawBase() {
  String u = GITHUB_REPO_URL; u.trim();
  while (u.endsWith("/")) u.remove(u.length() - 1);
  if (u.endsWith(".git")) u.remove(u.length() - 4);
  int p = u.indexOf("github.com/");
  if (p < 0) return "";
  return "https://raw.githubusercontent.com/" + u.substring(p + 11) + "/HEAD/";
}

static bool versionNewer(const char* remote, const char* local) {
  int remoteParts[4] = {0, 0, 0, 0};
  int localParts[4] = {0, 0, 0, 0};
  int remoteCount = sscanf(remote, "%d.%d.%d.%d",
                           &remoteParts[0], &remoteParts[1],
                           &remoteParts[2], &remoteParts[3]);
  int localCount = sscanf(local, "%d.%d.%d.%d",
                          &localParts[0], &localParts[1],
                          &localParts[2], &localParts[3]);
  if (remoteCount < 1 || localCount < 1) {
    return strcmp(remote, local) != 0;
  }
  for (int i = 0; i < 4; i++) {
    if (remoteParts[i] != localParts[i]) {
      return remoteParts[i] > localParts[i];
    }
  }
  return false;
}

static bool offered(const char* remote) {
  return versionNewer(remote, CURRENT_FIRMWARE_VERSION) &&
         strcmp(remote, triedVer) != 0;
}

static bool requestOtaCheck() {
  if (otaBusy || otaFound || otaStatus == OTA_CHECKING) return false;
  if (WiFi.status() != WL_CONNECTED) {
    otaVer[0] = 0;
    otaStatus = OTA_OFFLINE;
    return false;
  }
  otaVer[0] = 0;
  otaStatus = OTA_CHECKING;
  otaCheckRequested = true;
  return true;
}

static bool fetchRemoteVersion(char* out, size_t n) {
  String base = rawBase();
  if (!base.length()) {
    Serial.println("[ota] Invalid repository URL");
    return false;
  }
  String url = base + "version.txt?t=" + String(millis());
  Serial.printf("[ota] Checking version at %s, Wi-Fi=%d, IP=%s\n",
                url.c_str(), (int)WiFi.status(), WiFi.localIP().toString().c_str());
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  http.setTimeout(10000);
  if (!http.begin(client, url)) {
    Serial.println("[ota] Version request HTTP begin failed");
    return false;
  }
  int code = http.GET();
  bool ok = false;
  if (code == 200) {
    String v = http.getString(); v.trim();
    if (v.length() > 0 && v.length() < 24 && v.indexOf('<') < 0 && v.indexOf('\n') < 0) {
      strncpy(out, v.c_str(), n - 1); out[n - 1] = 0; ok = true;
      Serial.printf("[ota] Remote firmware version: %s\n", out);
    } else {
      Serial.printf("[ota] Invalid version response: length=%u\n", (unsigned)v.length());
    }
  } else {
    Serial.printf("[ota] Version request failed: HTTP code=%d (%s)\n",
                  code, http.errorToString(code).c_str());
  }
  http.end();
  return ok;
}

static volatile int bootWifiResult = 0;  // 0 connecting, 1 connected, 2 timed out
static volatile int bootResult = 0;     // 0 pending, 1 up to date, 2 update available, 3 failed

static void otaTask(void*) {
  // ---- connect to Wi-Fi before attempting the GitHub version check
  {
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < BOOT_WIFI_TIMEOUT_MS) {
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (WiFi.status() != WL_CONNECTED) {
      Serial.printf("[ota] Wi-Fi connection timed out after %u ms (status=%d)\n",
                    BOOT_WIFI_TIMEOUT_MS, (int)WiFi.status());
      bootWifiResult = 2;
      bootResult = 3;
      otaStatus = OTA_OFFLINE;
    }
    else {
      bootWifiResult = 1;
      bool placeholder = GITHUB_REPO_URL.indexOf("YOUR_USERNAME") >= 0;
      if (placeholder) {
        Serial.println("[ota] Boot check skipped: repository URL is a placeholder");
        bootResult = 3;
        otaStatus = OTA_FAILED;
      } else {
        otaStatus = OTA_CHECKING;
        Serial.printf("[ota] Wi-Fi connected to %s; checking GitHub\n", WiFi.SSID().c_str());
        char v[28];
        if (fetchRemoteVersion(v, sizeof v)) {
          if (offered(v)) {
            strncpy(otaVer, v, 27); otaVer[27] = 0;
            otaStatus = OTA_AVAILABLE;
            bootResult = 2;
          } else {
            otaStatus = OTA_CURRENT;
            bootResult = 1;
          }
        } else {
          Serial.println("[ota] Boot update check failed after Wi-Fi connected");
          otaStatus = OTA_FAILED;
          bootResult = 3;
        }
      }
    }
  }
  // ---- periodic and requested checks
  uint32_t last = millis();
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(500));
    bool manual = otaCheckRequested;
    if (!manual && !AUTO_UPDATE) continue;
    uint32_t now = millis();
    if (otaBusy) continue;
    if (!manual && (now - last < OTA_INTERVAL_MS || WiFi.status() != WL_CONNECTED || otaFound || now < otaBackoffUntil)) continue;
    if (manual) {
      otaCheckRequested = false;
      if (otaFound) { otaStatus = OTA_AVAILABLE; continue; }
      if (WiFi.status() != WL_CONNECTED) { otaStatus = OTA_OFFLINE; continue; }
    }
    last = now;
    if (GITHUB_REPO_URL.indexOf("YOUR_USERNAME") >= 0) { otaStatus = OTA_FAILED; continue; }
    otaStatus = OTA_CHECKING;
    otaVer[0] = 0;
    char v[28];
    if (fetchRemoteVersion(v, sizeof v)) {
      if (offered(v)) {
        strncpy(otaVer, v, 27); otaVer[27] = 0;
        otaStatus = OTA_AVAILABLE;
        if (AUTO_UPDATE) otaFound = true;
      } else {
        otaFound = false;
        otaStatus = OTA_CURRENT;
      }
    } else otaStatus = OTA_FAILED;
  }
}

static void drawOtaScreen(float frac, const char* top, const char* big, int bigSize, const char* bottom, uint16_t col) {
  memset(FB, 0, (size_t)SCR_W * SCR_H * 2);
  drawRing(120, 120, 102, 9, 1.0f, C565(16, 34, 42));
  drawRing(120, 120, 102, 9, frac, col);
  canvas.setFont(&FreeSans9pt7b);
  textCenter(top, 120, 76, C565(170, 215, 225));
  textCenterDefault(big, 120, 120 - (bigSize * 8) / 2 , bigSize, C565(240, 252, 255));
  canvas.setFont(&FreeSans9pt7b);
  textCenter(bottom, 120, 176, C565(130, 175, 190));
  present(1.0f);
}

static bool runUpdate() {
  otaBusy = true;
  otaStatus = OTA_INSTALLING;
  String base = rawBase();
  String url = base + "firmware.bin?t=" + String(millis());
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  http.setTimeout(15000);
  bool ok = false;
  drawOtaScreen(0.0f, "Updating", "0%", 5, "do not power off", C565(110, 235, 255));
  Serial.printf("[ota] Downloading firmware from %s\n", url.c_str());
  if (!http.begin(client, url)) {
    Serial.println("[ota] HTTP begin failed");
  } else {
    int code = http.GET();
    if (code == 200) {
      int len = http.getSize();
      Serial.printf("[ota] HTTP 200, image size=%d, free heap=%u\n", len, ESP.getFreeHeap());
      if (!Update.begin(len > 0 ? (size_t)len : UPDATE_SIZE_UNKNOWN)) {
        Serial.printf("[ota] Update.begin failed: error=%u (%s), free heap=%u\n",
                      Update.getError(), Update.errorString(), ESP.getFreeHeap());
      } else {
        WiFiClient* s = http.getStreamPtr();
        uint8_t buf[1024];
        size_t total = 0; uint32_t lastDraw = 0, lastData = millis(); bool bad = false;
        while (len < 0 || total < (size_t)len) {
          size_t av = s->available();
          if (av) {
            int rd = s->readBytes(buf, av > sizeof(buf) ? sizeof(buf) : av);
            if (rd <= 0) continue;
            size_t written = Update.write(buf, (size_t)rd);
            if (written != (size_t)rd) {
              Serial.printf("[ota] Flash write failed at %u/%d bytes: wrote %u/%d, error=%u (%s)\n",
                            (unsigned)total, len, (unsigned)written, rd,
                            Update.getError(), Update.errorString());
              bad = true;
              break;
            }
            total += rd; lastData = millis();
          } else {
            if (!http.connected()) break;
            if (millis() - lastData > 15000) {
              Serial.printf("[ota] Download timed out at %u/%d bytes\n", (unsigned)total, len);
              bad = true;
              break;
            }
            delay(1);
          }
          if (millis() - lastDraw > 70) {
            lastDraw = millis();
            float frac = len > 0 ? (float)total / (float)len : 0.0f;
            char pc[8]; snprintf(pc, sizeof pc, "%d%%", (int)(frac * 100.0f + 0.5f));
            drawOtaScreen(frac, "Updating", pc, 5, "do not power off", C565(110, 235, 255));
          }
        }
        if (!bad && (len < 0 || total == (size_t)len)) {
          if (Update.end(true)) {
            ok = true;
            Serial.printf("[ota] Firmware verified and written: %u bytes\n", (unsigned)total);
          } else {
            Serial.printf("[ota] Update.end failed after %u/%d bytes: error=%u (%s)\n",
                          (unsigned)total, len, Update.getError(), Update.errorString());
          }
        } else if (!bad) {
          Serial.printf("[ota] Download ended early: received %u/%d bytes\n", (unsigned)total, len);
        }
        if (!ok) Update.abort();
      }
    } else {
      Serial.printf("[ota] Firmware request failed: HTTP code=%d (%s)\n",
                    code, http.errorToString(code).c_str());
    }
  }
  http.end();
  if (ok) {
    prefs.putString("tried", String(otaVer));
    drawOtaScreen(1.0f, "Updated", "100%", 5, "rebooting...", C565(120, 255, 170));
    delay(900);
    ESP.restart();
  }
  otaBusy = false;
  return ok;
}

// ============================ BOOT / UPDATE ANIMATION =======================
static inline uint16_t sc565(int r, int g, int b, float f) { return C565((int)(r * f), (int)(g * f), (int)(b * f)); }

static void drawTrack(int cx, int cy, int r, uint16_t col) {
  for (int i = 0; i < 720; i++) {
    int a = (i * 1024) / 720;
    canvas.drawPixel(cx + ((icos(a) * r) >> 8), cy + ((isin(a) * r) >> 8), col);
  }
}
static void drawComet(int cx, int cy, int r, int head, int dir, int len, int step, int th, int R, int G, int B, float amt) {
  for (int i = len - 1; i >= 0; i--) {
    float fr = 1.0f - (float)i / len;
    int a = head - dir * i * step;
    int x = cx + ((icos(a) * r) >> 8), y = cy + ((isin(a) * r) >> 8);
    int rad = (int)(th * 0.5f * (0.35f + 0.65f * fr) + 0.5f); if (rad < 1) rad = 1;
    canvas.fillCircle(x, y, rad, sc565(R, G, B, fr * fr * amt));
  }
}

// "Checking for update" spinner. amt = 0..1 brightness (used to dissolve it into the result icon)
static void drawChecking(uint32_t now, float amt) {
  float t = now * 0.001f;
  memset(FB, 0, (size_t)SCR_W * SCR_H * 2);
  if (amt <= 0.0f) return;
  blendBlob(120, 120, 108, C565(16, 70, 90), (int)(70 * amt));
  drawTrack(120, 120, 100, sc565(30, 70, 80, amt));
  drawTrack(120, 120, 84,  sc565(30, 70, 80, amt));
  drawTrack(120, 120, 68,  sc565(30, 70, 80, amt));
  drawComet(120, 120, 100, (int)(t * 640.0f), +1, 44, 6, 8, 110, 235, 255, amt);
  drawComet(120, 120, 84,  (int)(t * 430.0f), -1, 40, 7, 7, 255, 150, 70, amt);
  drawComet(120, 120, 68,  (int)(t * 930.0f), +1, 36, 7, 6, 235, 252, 255, amt);
  canvas.setFont(&FreeSansBold12pt7b); textCenter("Checking", 120, 118, sc565(235, 252, 255, amt));
  canvas.setFont(&FreeSans9pt7b);      textCenter("for update", 120, 141, sc565(140, 200, 215, amt));
  for (int i = 0; i < 3; i++) {
    float ph = sinf(t * 6.0f - i * 0.9f);
    int rr = 2 + (int)((ph + 1.0f) * 1.2f);
    canvas.fillCircle(105 + i * 15, 161, rr, sc565(110, 235, 255, amt * (0.5f + 0.25f * (ph + 1.0f))));
  }
}

static void drawWifiArc(int cx, int cy, int r, uint16_t col) {
  float prev = 225.0f * 0.017453293f;
  int px = cx + (int)(cosf(prev) * r);
  int py = cy + (int)(sinf(prev) * r);
  for (int deg = 230; deg <= 315; deg += 5) {
    float a = deg * 0.017453293f;
    int x = cx + (int)(cosf(a) * r);
    int y = cy + (int)(sinf(a) * r);
    canvas.drawLine(px, py, x, y, col);
    px = x; py = y;
  }
}

static void drawWifiConnectScreen(uint32_t now, uint32_t elapsed) {
  canvas.fillScreen(0xFFFF);
  const int cx = 120, cy = 140;
  uint16_t idle = C565(220, 230, 234);
  uint16_t active = C565(35, 155, 190);
  const int radii[] = {22, 36, 50};
  for (int i = 0; i < 3; i++) drawWifiArc(cx, cy, radii[i], idle);
  int lit = (int)((now / 320) % 4);
  for (int i = 0; i < lit && i < 3; i++) drawWifiArc(cx, cy, radii[i], active);
  float pulse = 0.65f + 0.35f * sinf(now * 0.006f);
  canvas.fillCircle(cx, cy + 10, 6, sc565(35, 155, 190, pulse));

  canvas.setFont(&FreeSansBold12pt7b);
  textCenter("Connecting", 120, 183, C565(30, 48, 58));
  canvas.setFont(&FreeSans9pt7b);
  textCenter("to Wi-Fi / internet", 120, 204, C565(95, 116, 126));

  canvas.drawRoundRect(42, 218, 156, 8, 4, C565(210, 221, 226));
  float progress = (float)elapsed / (float)BOOT_WIFI_TIMEOUT_MS;
  if (progress > 1.0f) progress = 1.0f;
  int width = (int)(152.0f * progress);
  if (width > 0) canvas.fillRoundRect(44, 220, width, 4, 2, active);
}

static void drawWifiFailScreen() {
  canvas.fillScreen(0xFFFF);
  const int cx = 120, cy = 130;
  uint16_t pale = C565(220, 230, 234);
  uint16_t red = C565(220, 75, 70);
  drawWifiArc(cx, cy, 22, pale);
  drawWifiArc(cx, cy, 36, pale);
  drawWifiArc(cx, cy, 50, pale);
  canvas.fillCircle(cx, cy + 10, 6, pale);
  canvas.drawLine(87, 94, 153, 160, red);
  canvas.drawLine(153, 94, 87, 160, red);
  canvas.setFont(&FreeSansBold12pt7b);
  textCenter("Wi-Fi unavailable", 120, 188, red);
  canvas.setFont(&FreeSans9pt7b);
  textCenter("Check network settings", 120, 209, C565(95, 116, 126));
}

static void drawCog(int cx, int cy, float rotation, uint16_t col) {
  int px[32], py[32];
  for (int i = 0; i < 32; i++) {
    int phase = i % 4;
    int r = (phase == 1 || phase == 2) ? 42 : 33;
    float a = rotation + i * (6.283185307f / 32.0f);
    px[i] = cx + (int)(cosf(a) * r);
    py[i] = cy + (int)(sinf(a) * r);
  }
  for (int i = 0; i < 32; i++) {
    int j = (i + 1) % 32;
    canvas.fillTriangle(cx, cy, px[i], py[i], px[j], py[j], col);
  }
  canvas.fillCircle(cx, cy, 13, 0xFFFF);
  canvas.drawCircle(cx, cy, 13, C565(35, 155, 190));
  canvas.fillCircle(cx, cy, 4, C565(35, 155, 190));
}

static void drawUpdateCheckScreen(uint32_t now) {
  canvas.fillScreen(0xFFFF);
  float rotation = now * 0.0025f;
  drawCog(120, 112, rotation, C565(35, 155, 190));
  canvas.setFont(&FreeSansBold12pt7b);
  textCenter("Checking for updates", 120, 181, C565(30, 48, 58));
  canvas.setFont(&FreeSans9pt7b);
  textCenter("Connecting to GitHub", 120, 203, C565(95, 116, 126));
  int dots = (now / 350) % 4;
  for (int i = 0; i < dots; i++) canvas.fillCircle(105 + i * 10, 218, 2, C565(35, 155, 190));
}

// soft white that dissolves away (radial, slightly blue at the rim)
static void overlayWhite(int a) {
  if (a <= 0) return;
  if (a > 255) a = 255;
  for (int y = 0; y < SCR_H; y++) {
    int dy = y - 120; int dy2 = dy * dy;
    uint16_t* row = FB + y * SCR_W;
    for (int x = 0; x < SCR_W; x++) {
      int dx = x - 120; int d = (dx * dx + dy2) >> 7;
      row[x] = blend565(row[x], SNOW_LUT[d > 255 ? 255 : d], (uint8_t)a);
    }
  }
}

static void thickLine(int x0, int y0, int x1, int y1, float p, int th, uint16_t col) {
  if (p <= 0.0f) return;
  const int n = 28; int m = (int)(clampf(p, 0, 1) * n + 0.5f);
  for (int i = 0; i <= m; i++) canvas.fillCircle(x0 + (x1 - x0) * i / n, y0 + (y1 - y0) * i / n, th / 2, col);
}

// res: 1 = up to date (green check), 2 = update available (amber arrow), 3 = failed (red X)
static void drawBootResult(uint32_t now, float rt, int res) {
  float amt = 1.0f - rt / 0.35f; if (amt < 0) amt = 0;
  drawChecking(now, amt);                                           // spinner dissolves...
  int R = 255, G = 84, B = 72;
  if (res == 1) { R = 96; G = 235; B = 150; } else if (res == 2) { R = 255; G = 186; B = 72; }
  uint16_t col = C565(R, G, B);
  float p1 = easeOut((rt - 0.10f) / 0.70f);
  float p2 = easeOut((rt - 0.45f) / 0.55f);
  float p3 = easeOut((rt - 0.80f) / 0.45f);
  drawRing(120, 120, 100, 8, p1, col);                              // ...as the result ring draws in
  if (res == 3) {
    thickLine(101, 80, 139, 118, p2, 8, col);
    thickLine(139, 80, 101, 118, p3, 8, col);
  } else if (res == 1) {
    thickLine(99, 100, 115, 116, p2, 8, col);
    thickLine(115, 116, 142, 82, p3, 8, col);
  } else {
    thickLine(120, 76, 120, 116, p2, 8, col);
    thickLine(100, 98, 120, 118, p3, 8, col);
    thickLine(140, 98, 120, 118, p3, 8, col);
  }
  float ta = easeOut((rt - 0.90f) / 0.50f);
  if (ta > 0.01f) {
    canvas.setFont(&FreeSans9pt7b);
    uint16_t w1 = sc565(245, 250, 252, ta), w2 = sc565(R, G, B, ta * 0.9f);
    if (res == 3) {
      textCenter("Could not get", 120, 158, w1);
      textCenter("latest update", 120, 180, w2);
    } else if (res == 1) {
      canvas.setFont(&FreeSansBold12pt7b); textCenter("Up to date", 120, 166, w1);
      canvas.setFont(&FreeSans9pt7b);      char v[24]; snprintf(v, sizeof v, "v%s", CURRENT_FIRMWARE_VERSION); textCenter(v, 120, 190, w2);
    } else {
      char v[56]; snprintf(v, sizeof v, "%s > %s", CURRENT_FIRMWARE_VERSION, otaVer);
      textCenter("Update available", 120, 150, w1);
      textCenter(v, 120, 172, w2);
      textCenterDefault("hold BOOT to install", 120, 186, 1, sc565(150, 175, 185, ta));
    }
  }
}

// ================================ MAIN =======================================
static uint32_t lastFrame = 0;

static void loadCfg() {
  prefs.begin("snowman", false);
  {
    String tried = prefs.getString("tried", "");
    strncpy(triedVer, tried.c_str(), 27);
    triedVer[27] = 0;
  }
  cBright = clampi(prefs.getUChar("br", 3), 0, 3);
  cSnow   = clampi(prefs.getUChar("sn", 0), 0, 2);
  cExpr   = clampi(prefs.getUChar("ex", 0), 0, 5);
  cEye    = clampi(prefs.getUChar("ey", 0), 0, 3);
  cNose   = clampi(prefs.getUChar("no", 1), 0, 2);
  cCheeks = clampi(prefs.getUChar("ch", 1), 0, 2);
  savedSsid = prefs.getString("ssid", "");
  savedPass = prefs.getString("pass", "");
}

void setup() {
  Serial.begin(115200);
  { uint32_t w0 = millis(); while (!Serial && millis() - w0 < 1500) delay(10); }
  Serial.println("\n[snowman] boot, fw " + String(CURRENT_FIRMWARE_VERSION));
  pinMode(BOOT_BTN, INPUT_PULLUP);
  buildTables();
  loadCfg();
  Serial.println("[snowman] settings loaded, free heap " + String(ESP.getFreeHeap()));

  spi.begin(TFT_SCLK, -1, TFT_MOSI, -1);
  tft.begin(40000000);
  tft.setRotation(0);
  Serial.println("[snowman] display init done");
  tft.fillScreen(0);

  FB = canvas.getBuffer();
  if (!FB) {
    Serial.println("[snowman] canvas allocation FAILED");
    tft.fillScreen(0xF800);
    while (true) delay(1000);
  }
  Serial.println("[snowman] canvas ok, free heap " + String(ESP.getFreeHeap()));
  canvas.setTextWrap(false);
  canvas.fillScreen(0);

  randomSeed(esp_random());
  snowmanReset(millis());
  startWifi();
  Serial.println("[snowman] wifi up, AP 'snowman setup', free heap " + String(ESP.getFreeHeap()));
  startWeb();
  xTaskCreate(otaTask, "otachk", 12288, NULL, 1, NULL);
  Serial.println("[snowman] setup complete, free heap " + String(ESP.getFreeHeap()));

  state = S_BOOT; stStart = millis(); lastFrame = millis();
}

static int bootRes = 0;
static bool bootFlow = true;                 // true until the face has appeared once

static void gotoSplash(uint32_t now) { state = S_SPLASH; stStart = now; }
static void afterOta(uint32_t now) {
  if (bootFlow) gotoSplash(now);
  else { snowmanReset(now); state = S_SNOW; stStart = now; }
}

void loop() {
  uint32_t now = millis();
  float dt = (now - lastFrame) * 0.001f; lastFrame = now;
  if (dt > 0.05f) dt = 0.05f;
  if (dt < 0.0005f) dt = 0.0005f;

  server.handleClient();
  wifiMaintain(now);
  bool tap = false, hold = false;
  pollButton(now, tap, hold);

  switch (state) {
    case S_BOOT: {                                   // connect to Wi-Fi before checking GitHub
      uint32_t elapsed = now - stStart;
      drawWifiConnectScreen(now, elapsed);
      present(1.0f);
      if (bootWifiResult == 1 || WiFi.status() == WL_CONNECTED) {
        bootWifiResult = 1;
        state = S_OTA_CHECK;
        stStart = now;
      } else if (bootWifiResult == 2 || elapsed >= BOOT_WIFI_TIMEOUT_MS) {
        bootWifiResult = 2;
        bootRes = 3;
        state = S_WIFI_FAIL;
        stStart = now;
      }
      break;
    }
    case S_WIFI_FAIL: {
      drawWifiFailScreen();
      present(1.0f);
      if (now - stStart >= 3000) gotoSplash(now);
      break;
    }
    case S_OTA_CHECK: {
      uint32_t elapsed = now - stStart;
      drawUpdateCheckScreen(now);
      present(1.0f);
      bool done = (elapsed >= BOOT_CHECK_MIN_MS && bootResult != 0) || elapsed >= BOOT_CHECK_MAX_MS;
      if (done) {
        bootRes = bootResult ? bootResult : 3;
        if (AUTO_UPDATE && bootRes == 2) { otaFound = true; state = S_OTA_COUNT; stStart = now; }
        else { state = S_BOOT_RES; stStart = now; }
      }
      break;
    }
    case S_BOOT_RES: {                               // red X / green check / amber arrow, then fade out
      float rt = (now - stStart) * 0.001f;
      float dur = (bootRes == 2) ? 5.6f : 3.1f;
      if (bootRes == 2 && hold) { otaFound = true; state = S_OTA_COUNT; stStart = now; break; }
      drawBootResult(now, rt, bootRes);
      float fade = rt > dur - 0.5f ? 1.0f - (rt - (dur - 0.5f)) / 0.5f : 1.0f;
      present(clampf(fade, 0.0f, 1.0f));
      if (rt >= dur) gotoSplash(now);
      break;
    }
    case S_SPLASH: {                                 // "made by timmethy"
      float t = (now - stStart) * 0.001f;
      drawWave(now, 24);
      float ta = 0.0f;
      if (t < 0.8f) ta = 0; else if (t < 1.8f) ta = t - 0.8f; else if (t < 3.6f) ta = 1.0f; else if (t < 4.5f) ta = 1.0f - (t - 3.6f) / 0.9f;
      ta = easeIO(ta);
      if (ta > 0.01f) {
        canvas.setFont(&FreeSans9pt7b);
        textCenter("made by timmethy", 120, 62, C565((int)(185 * ta), (int)(235 * ta), (int)(245 * ta)));
      }
      float fade = 1.0f;
      if (t < 0.6f) fade = t / 0.6f; else if (t > 4.5f) fade = 1.0f - (t - 4.5f) / 0.7f;
      present(clampf(fade, 0.0f, 1.0f));
      if (now - stStart >= SPLASH_MS) { snowmanReset(now); state = S_FACE_IN; stStart = now; }
      break;
    }
    case S_FACE_IN: {                                // the face fades in
      float e = (now - stStart) * 0.001f;
      updateSnowman(dt, now);
      renderSnowman(now);
      present(easeIO(e / 1.0f));
      if (e >= 1.0f) { state = S_SNOW; stStart = now; bootFlow = false; }
      break;
    }
    case S_SNOW: {
      if (tap) { enterMenu(); break; }
      if (otaFound && now >= otaBackoffUntil) { state = S_OTA_COUNT; stStart = now; break; }
      updateSnowman(dt, now);
      renderSnowman(now);
      present(1.0f);
      break;
    }
    case S_TO_MENU: {
      float e = (now - stStart) * 0.001f;
      if (e < 0.4f) { updateSnowman(dt, now); renderSnowman(now); present(1.0f - e / 0.4f); }
      else { renderMenu(now, dt); present(clampf((e - 0.4f) / 0.5f, 0.0f, 1.0f)); if (e >= 0.9f) state = S_MENU; }
      break;
    }
    case S_MENU: {
      if (tap) { menuTarget++; menuVel += 1.5f; }
      if (hold) menuSelect();
      if (state == S_MENU) { renderMenu(now, dt); present(1.0f); }
      break;
    }
    case S_TO_SNOW: {
      float e = (now - stStart) * 0.001f;
      if (e < 0.4f) { renderMenu(now, dt); present(1.0f - e / 0.4f); }
      else {
        if (e - dt < 0.4f) snowmanReset(now);
        updateSnowman(dt, now); renderSnowman(now); present(clampf((e - 0.4f) / 0.5f, 0.0f, 1.0f));
        if (e >= 0.9f) { state = S_SNOW; stStart = now; }
      }
      break;
    }
    case S_OTA_COUNT: {
      float rem = 5.0f - (now - stStart) * 0.001f;
      if (tap) { otaFound = false; otaBackoffUntil = now + 300000u; afterOta(now); break; }   // tap = skip this update for 5 min
      if (rem <= 0.0f) {
        if (!runUpdate()) { state = S_OTA_FAIL; stStart = millis(); otaFound = false; otaStatus = OTA_FAILED; otaBackoffUntil = millis() + 300000u; }
        break;
      }
      char num[4]; snprintf(num, sizeof num, "%d", (int)ceilf(rem));
      char ver[48]; snprintf(ver, sizeof ver, "%s > %s", CURRENT_FIRMWARE_VERSION, otaVer);
      drawOtaScreen(rem / 5.0f, "Update found", num, 6, ver, C565(110, 235, 255));
      break;
    }
    case S_OTA_FAIL: {
      drawOtaScreen(1.0f, "Update failed", "!", 6, "will retry later", C565(255, 110, 90));
      if (now - stStart > 3000) afterOta(now);
      break;
    }
  }
  delay(1);
}
