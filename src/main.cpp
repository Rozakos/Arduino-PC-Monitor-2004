#include <Arduino.h>
#include <stdint.h>

/*
 * PC Monitor -- Arduino Nano (ATmega168P / 328P, 2004-only)
 * Multi-LCD 2004 I2C support, runtime-configured via Python GUI.
 * Built with PlatformIO. Default env: nanoatmega168 (1 KB SRAM, 14 KB flash).
 *
 * Wiring:  A4=SDA  A5=SCL  5V=VCC  GND=GND
 * Set unique I2C addresses via A0/A1/A2 jumpers on each backpack.
 *
 * LAYOUT (20x4, "hybrid"):
 *   Each screen shows TWO metrics stacked, each as a 2-row block:
 *     row N   : text label  (usage / temp / mem / speed)
 *     row N+1 : full-width smooth bar
 *   An LCD groups its assigned pages into consecutive pairs and
 *   rotates through the pairs. Odd page out -> bottom block cleared.
 *
 * GRAPHICS:
 *   Smooth sub-character bars. 4 custom chars give 1/5..4/5 partial
 *   cells, the built-in solid block (0xFF) is a full cell, space is
 *   empty. Bars therefore fill column-by-column at 1/5-cell res.
 *
 * 168P DIET: no printf/scanf (hand-rolled parse + format), no debug
 *   output, line parsed in place. Keeps flash + RAM within 168P limits.
 *
 * MIXED SCREENS: the PC app sends LCD2004=<decimal addresses> for the
 *   screens the user marked 20x4. When that field is present, every
 *   screen NOT listed is driven as a 16x2: one metric per page (label row +
 *   bar), rotating through its pages. Without the field all screens are
 *   20x4, as before.
 *
 * GPU label logic:
 *   IF temp has decimals -> Usage% + decimal temp (e.g. 50.5C)
 *   ELSE                 -> Usage% + integer temp (e.g. 50C)
 *   VRAM ratio is shown in the middle of the label row when it fits.
 */

#include <new.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>

// ── Limits ────────────────────────────────────────────────────────────────────
#define MAX_LCDS   4
#define MAX_PAGES  4

// ── Display size ──────────────────────────────────────────────────────────────
#define COLS       20
#define ROWS        4
#define SMALL_COLS 16   // a 16x2 on a mixed setup

// ── Page IDs ──────────────────────────────────────────────────────────────────
#define PG_CPU  0
#define PG_GPU  1
#define PG_RAM  2
#define PG_NET  3

// ── Custom char slots ───────────────────────────────────────────────────────--
//   Slots 1..6 = segmented bar cells (L/M/R, full/empty).  Slot 7 = degree.
//   (Slot 0 deliberately unused — registering a char on slot 0 during init
//    wedged the LCD and hung the boot; slots 1..7 are safe.)
#define DEG     7

// ── Defaults ──────────────────────────────────────────────────────────────────
#define BAUD                 115200
#define LED_PIN              LED_BUILTIN
#define DEFAULT_PAGE_INTERVAL 3000
#define DEFAULT_PAGE_MASK     0x0F

// ── Bar widths ────────────────────────────────────────────────────────────────


// ════════════════════════════════════════════════════════════════════════════
//  LCD REGISTRY
// ════════════════════════════════════════════════════════════════════════════
// Fixed memory, no heap: malloc() keeps 128 bytes below the stack for itself and has
// nothing left on the 168P. `new` then returned NULL and the boot hung (two or more screens).
uint8_t  lcdMem[MAX_LCDS][sizeof(LiquidCrystal_I2C)];
LiquidCrystal_I2C* lcds[MAX_LCDS];
uint8_t  lcdAddrs[MAX_LCDS];
uint8_t  numLcds = 0;
uint8_t  lcdSmall = 0;                  // bit i set = screen i is a 16x2


// ════════════════════════════════════════════════════════════════════════════
//  PAGE ASSIGNMENT
// ════════════════════════════════════════════════════════════════════════════
uint8_t  lcdPages[MAX_LCDS][MAX_PAGES];
uint8_t  lcdPageCount[MAX_LCDS];
uint8_t  lcdViewIndex[MAX_LCDS];        // which pair (view) is showing
uint8_t  enabledPages[MAX_PAGES];
uint8_t  numEnabled   = 0;
uint8_t  pageMask     = DEFAULT_PAGE_MASK;
uint32_t pageInterval = DEFAULT_PAGE_INTERVAL;


// ════════════════════════════════════════════════════════════════════════════
//  SERIAL BUFFER
// ════════════════════════════════════════════════════════════════════════════
// 176: a busy PC's frame (6-digit DL/UL, 5-digit RAM/VRAM, PGORD) is ~151
// chars; 192 also covers the current four-LCD, large-value sender frame.
// Paid for by -DTWI_BUFFER_LENGTH=8 in platformio.ini (the LCDs only ever
// send one byte per I2C transaction), so static RAM still went down.
char     rxLine[192];
uint8_t  rxLen      = 0;
bool     lineReady  = false;
bool     rxOverflow = false;   // line too long: discard it up to the newline


// ════════════════════════════════════════════════════════════════════════════
//  STATS — 32-bit values cover the sender's supported ranges
// ════════════════════════════════════════════════════════════════════════════
int  cpu10  = 0, ram10  = 0, gpu10  = 0;
int32_t  dlKB = 0, ulKB = 0;
uint32_t ramMB = 0, ramTotalMB = 0;
int32_t  vramMB = 0;
int32_t  vramTotalMB = -1;
int  temp10 = -1, gput10 = -1;
int32_t  linkSpeedMbps = 1000;
bool gotData = false;


// ════════════════════════════════════════════════════════════════════════════
//  TIMING
// ════════════════════════════════════════════════════════════════════════════
uint32_t lastPageFlip = 0;
uint32_t lastHB       = 0;
bool     ledState     = false;


// ════════════════════════════════════════════════════════════════════════════
//  I2C SCAN & LCD INIT
// ════════════════════════════════════════════════════════════════════════════

// Free a wedged I2C bus: if a slave is holding SDA low, clock SCL up to 9
// times to let it finish its byte, then issue a STOP. Run BEFORE Wire.begin().
void i2cBusRecover() {
  pinMode(SDA, INPUT_PULLUP);
  pinMode(SCL, INPUT_PULLUP);
  delayMicroseconds(10);
  if (digitalRead(SDA) == HIGH) return;          // bus already free

  for (uint8_t i = 0; i < 9 && digitalRead(SDA) == LOW; i++) {
    pinMode(SCL, OUTPUT); digitalWrite(SCL, LOW); delayMicroseconds(5);
    pinMode(SCL, INPUT_PULLUP);                   delayMicroseconds(5);
  }
  // STOP condition: SDA low -> high while SCL high
  pinMode(SDA, OUTPUT); digitalWrite(SDA, LOW); delayMicroseconds(5);
  pinMode(SCL, INPUT_PULLUP);                   delayMicroseconds(5);
  pinMode(SDA, INPUT_PULLUP);                   delayMicroseconds(5);
}

bool probeAddress(uint8_t addr) {
  Wire.beginTransmission(addr);
  return (Wire.endTransmission() == 0);
}

// Slots 1..7: bar cells with rounded ends, degree sign
const uint8_t CHARS[7][8] PROGMEM = {
  { 0b01111,0b11111,0b11111,0b11111,0b11111,0b11111,0b01111,0b00000 },  // left, full
  { 0b01111,0b10000,0b10000,0b10000,0b10000,0b10000,0b01111,0b00000 },  // left, empty
  { 0b11110,0b11110,0b11110,0b11110,0b11110,0b11110,0b11110,0b00000 },  // middle, full
  { 0b11110,0b00000,0b00000,0b00000,0b00000,0b00000,0b11110,0b00000 },  // middle, empty
  { 0b11110,0b11111,0b11111,0b11111,0b11111,0b11111,0b11110,0b00000 },  // right, full
  { 0b11110,0b00001,0b00001,0b00001,0b00001,0b00001,0b11110,0b00000 },  // right, empty
  { 0b00110,0b01001,0b01001,0b00110,0b00000,0b00000,0b00000,0b00000 },  // degree sign
};

void scanAndInitLcds() {
  numLcds = 0;
  for (uint8_t i = 0; i < 16 && numLcds < MAX_LCDS; i++) {
    uint8_t addr = (i < 8 ? 0x27 : 0x47) - i;      // 0x27..0x20, then 0x3F..0x38
    if (!probeAddress(addr)) continue;

    lcdAddrs[numLcds] = addr;
    lcds[numLcds] = new (lcdMem[numLcds]) LiquidCrystal_I2C(addr, COLS, ROWS);

    lcds[numLcds]->init();
    lcds[numLcds]->backlight();

    for (uint8_t c = 0; c < 7; c++)                // this overload reads from flash
      lcds[numLcds]->createChar(c + 1, (const char*)CHARS[c]);
    lcds[numLcds]->clear();

    Serial.print(F("FOUND_LCD=0x"));
    Serial.println(addr, HEX);
    numLcds++;
  }
}


// ════════════════════════════════════════════════════════════════════════════
//  PAGE DISTRIBUTION
// ════════════════════════════════════════════════════════════════════════════

void distributePages() {
  for (uint8_t i = 0; i < MAX_LCDS; i++) { lcdPageCount[i] = 0; }
  if (numLcds == 0 || numEnabled == 0) return;

  if (numEnabled <= numLcds) {
    for (uint8_t i = 0; i < numEnabled; i++) {
      lcdPages[i][0] = enabledPages[i]; lcdPageCount[i] = 1;
    }
  } else {
    uint8_t fixed = numLcds - 1;
    for (uint8_t i = 0; i < fixed; i++) {
      lcdPages[i][0] = enabledPages[i]; lcdPageCount[i] = 1;
    }
    uint8_t lastIdx = numLcds - 1;
    uint8_t rem     = numEnabled - fixed;
    for (uint8_t i = 0; i < rem; i++) lcdPages[lastIdx][i] = enabledPages[fixed + i];
    lcdPageCount[lastIdx] = rem;
  }
}

void rebuildEnabledPages(uint8_t mask) {
  if (mask == 0) mask = 1;
  pageMask = mask; numEnabled = 0;
  for (uint8_t i = 0; i < MAX_PAGES; i++)
    if (mask & (1 << i)) enabledPages[numEnabled++] = i;
  distributePages();
}

void applyPageOrder(const char* p) {
  numEnabled = 0;
  uint8_t newMask = 0;
  while (*p && numEnabled < MAX_PAGES) {
    while (*p && (*p < '0' || *p > '9')) {
      if (*p == ';') { p = ""; break; }   // stop at field separator
      p++;
    }
    if (!*p) break;
    uint8_t id = 0;
    while (*p >= '0' && *p <= '9') id = id * 10 + (*p++ - '0');
    if (*p == ',') p++;
    if (id < MAX_PAGES) {
      enabledPages[numEnabled++] = id;
      newMask |= (1 << id);
    }
  }
  if (numEnabled == 0) { enabledPages[0] = 0; numEnabled = 1; newMask = 1; }
  pageMask = newMask;
  distributePages();
}


// ════════════════════════════════════════════════════════════════════════════
//  KEY=VALUE PARSER (in place, boundary-aware)
//    Matches KEY only when preceded by start-of-string or ';' and
//    followed by '='. So "RAM" won't match inside "VRAM"/"RAMU"/"RAMT",
//    and "PG" won't match inside "PGORD".
// ════════════════════════════════════════════════════════════════════════════

const char* findField(const char* s, const char* key) {
  uint8_t kl = strlen(key);
  const char* p = s;
  while ((p = strstr(p, key)) != NULL) {
    bool boundary = (p == s) || (*(p - 1) == ';');
    if (boundary && p[kl] == '=') return p + kl + 1;
    p++;
  }
  return NULL;
}

long getLong(const char* s, const char* key, long def) {
  const char* p = findField(s, key);
  if (!p) return def;
  bool neg = false;
  if (*p == '-') { neg = true; p++; }
  if (*p < '0' || *p > '9') return def;
  long v = 0;
  while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
  return neg ? -v : v;
}


// ════════════════════════════════════════════════════════════════════════════
//  BAR DRAWING — segmented cells with rounded ends (slots 1..6, slot 0 unused)
// ════════════════════════════════════════════════════════════════════════════

void drawSmoothBar(LiquidCrystal_I2C* lcd, uint8_t row, uint8_t col,
                   uint8_t width, int val10) {
  // val10 is permille (0..1000). Each cell is full or empty.
  int filled = constrain((int)((long)val10 * width / 1000), 0, (int)width);
  lcd->setCursor(col, row);
  for (int i = 0; i < width; i++) {
    bool f = (i < filled);
    if      (i == 0)         lcd->write(byte(f ? 1 : 2));   // left end
    else if (i == width - 1) lcd->write(byte(f ? 5 : 6));   // right end
    else                     lcd->write(byte(f ? 3 : 4));   // middle
  }
}


// ════════════════════════════════════════════════════════════════════════════
//  HAND-ROLLED FORMATTERS (no printf)
// ════════════════════════════════════════════════════════════════════════════

// Append unsigned value, return new end pointer.
char* uAppend(char* p, unsigned long v) {
  char tmp[11]; uint8_t n = 0;
  if (v == 0) tmp[n++] = '0';
  while (v) { tmp[n++] = '0' + (v % 10); v /= 10; }
  while (n) *p++ = tmp[--n];
  return p;
}

// Append unsigned value right-justified to at least `width` (space padded).
char* uAppendW(char* p, unsigned long v, uint8_t width) {
  char tmp[11]; uint8_t n = 0;
  if (v == 0) tmp[n++] = '0';
  while (v) { tmp[n++] = '0' + (v % 10); v /= 10; }
  for (uint8_t i = n; i < width; i++) *p++ = ' ';
  while (n) *p++ = tmp[--n];
  return p;
}

// "  0%" .. "100%"  (4 chars)
void fmtPct4(char* b, int v) {
  int pct = v / 10;
  if (pct < 0) pct = 0;
  if (pct > 999) pct = 999;
  char* p = uAppendW(b, (unsigned long)pct, 3);
  *p++ = '%'; *p = '\0';
}

// Decimal temp (e.g. "50.5°C")
void fmtTempDec(char* b, int t) {
  char* p = b;
  if (t < 0) { *p++=' '; *p++='-'; *p++='-'; *p++='.'; *p++='-'; *p='\0'; return; }
  p = uAppendW(p, (unsigned long)(t / 10), 2);
  *p++ = '.';
  *p++ = '0' + (t % 10);
  *p++ = DEG; *p++ = 'C'; *p = '\0';
}

// Integer temp (e.g. "50°C")
void fmtTempInt(char* b, int t) {
  char* p = b;
  if (t < 0) { *p++=' '; *p++='-'; *p++='-'; *p++=' '; *p='\0'; return; }
  p = uAppendW(p, (unsigned long)(t / 10), 2);
  *p++ = DEG; *p++ = 'C'; *p = '\0';
}

void fmtMemRatio(char* b, uint32_t used, uint32_t total) {
  char* p = b;
  if (total >= 1024) {
    p = uAppend(p, used / 1024);
    *p++ = '.';
    p = uAppend(p, (unsigned long)((used % 1024) * 10 / 1024));
    *p++ = '/';
    p = uAppend(p, total / 1024);
    *p++ = 'G';
  } else {
    p = uAppend(p, used);
    *p++ = '/';
    p = uAppend(p, total);
    *p++ = 'M';
  }
  *p = '\0';
}

void fmtVramRatio(char* b, int32_t used, int32_t total) {
  char* p = b;
  if (used < 0 || total <= 0) { b[0] = '\0'; return; }
  int32_t ug = used / 1024;
  int32_t tg = total / 1024;
  if (tg >= 10) {
    p = uAppend(p, (unsigned long)ug); *p++ = '/';
    p = uAppend(p, (unsigned long)tg); *p++ = 'G';
  } else if (tg > 0) {
    p = uAppend(p, (unsigned long)ug); *p++ = '.';
    p = uAppend(p, (unsigned long)((used % 1024) * 10 / 1024)); *p++ = '/';
    p = uAppend(p, (unsigned long)tg); *p++ = 'G';
  } else {
    p = uAppend(p, (unsigned long)used); *p++ = '/';
    p = uAppend(p, (unsigned long)total); *p++ = 'M';
  }
  *p = '\0';
}

// Network speed, ~5 chars: "1234K" / " 1.2M" / "1234M"
void fmtSpeed5(char* b, int32_t kb) {
  char* p = b;
  if (kb < 0) kb = 0;
  if (kb >= 10000) {
    p = uAppendW(p, (unsigned long)(kb / 1024), 4); *p++ = 'M';
  } else if (kb >= 1000) {
    int32_t m = kb * 10 / 1024;
    p = uAppend(p, (unsigned long)(m / 10)); *p++ = '.';
    *p++ = '0' + (m % 10); *p++ = 'M';
  } else {
    p = uAppendW(p, (unsigned long)kb, 4); *p++ = 'K';
  }
  *p = '\0';
}

int kbToPermille(int32_t kb) {
  if (linkSpeedMbps <= 0) return 0;
  int32_t value = kb * 8 / linkSpeedMbps;   // same as kb * 1000 / (Mbps * 125)
  if (value < 0) return 0;
  if (value > 1000) return 1000;
  return (int)value;
}

// Left-align `left`, right-align `right`, optionally center `mid` in the gap
// (dropped if it doesn't fit). Result is exactly `cols` chars + NUL.
void composeRow(char* row, const char* left, const char* mid,
                const char* right, uint8_t cols) {
  for (uint8_t i = 0; i < cols; i++) row[i] = ' ';
  row[cols] = '\0';

  uint8_t ll = strlen(left), rl = strlen(right), ml = strlen(mid);

  for (uint8_t i = 0; i < ll && i < cols; i++) row[i] = left[i];
  if (rl <= cols)
    for (uint8_t i = 0; i < rl; i++) row[cols - rl + i] = right[i];

  if (ml > 0) {
    uint8_t gapStart = ll + 1;                                 // 1 space after left
    uint8_t gapEnd   = (rl + 1 <= cols) ? cols - rl - 1 : 0;   // 1 space before right
    if (gapStart < gapEnd && ml <= (gapEnd - gapStart)) {
      uint8_t mstart = gapStart + ((gapEnd - gapStart) - ml) / 2;
      for (uint8_t i = 0; i < ml; i++) row[mstart + i] = mid[i];
    }
  }
}


// ════════════════════════════════════════════════════════════════════════════
//  BLOCK RENDERER — one metric = label row (top) + bar row (top+1)
// ════════════════════════════════════════════════════════════════════════════

inline bool isSmall(uint8_t lcdIdx) { return lcdSmall & (1 << lcdIdx); }

void clearRows(LiquidCrystal_I2C* lcd, uint8_t startRow, uint8_t count) {
  for (uint8_t r = 0; r < count; r++) {
    lcd->setCursor(0, startRow + r);
    for (uint8_t c = 0; c < COLS; c++) lcd->write(' ');
  }
}

// One metric: label row at `top`, bar on the row below; `cols` = 20 or 16.
void renderBlock(LiquidCrystal_I2C* lcd, uint8_t top, uint8_t pageId, uint8_t cols) {
  char row[COLS + 1];
  const uint8_t barFull = cols, barHalf = cols / 2;

  switch (pageId) {

    case PG_CPU: {
      char tmp[10], left[10];
      char* p = left; *p++='C'; *p++='P'; *p++='U'; *p++=' '; *p='\0';
      fmtPct4(left + 4, cpu10);
      fmtTempDec(tmp, temp10);
      composeRow(row, left, "", tmp, cols);
      lcd->setCursor(0, top); lcd->print(row);
      drawSmoothBar(lcd, top + 1, 0, barFull, cpu10);
      break;
    }

    case PG_GPU: {
      char tmp[10], vram[24], left[10];
      bool hasDecimal = (gput10 >= 0) && (gput10 % 10 != 0);

      left[0]='G'; left[1]='P'; left[2]='U'; left[3]=' ';
      fmtPct4(left + 4, gpu10);

      if (hasDecimal) fmtTempDec(tmp, gput10);
      else            fmtTempInt(tmp, gput10);

      if (vramTotalMB > 0) fmtVramRatio(vram, vramMB, vramTotalMB);
      else                 vram[0] = '\0';

      composeRow(row, left, vram, tmp, cols);
      lcd->setCursor(0, top); lcd->print(row);
      drawSmoothBar(lcd, top + 1, 0, barFull, gpu10);
      break;
    }

    case PG_RAM: {
      char mem[24], left[10];
      left[0]='R'; left[1]='A'; left[2]='M'; left[3]=' ';
      fmtPct4(left + 4, ram10);
      fmtMemRatio(mem, ramMB, ramTotalMB);
      composeRow(row, left, "", mem, cols);
      lcd->setCursor(0, top); lcd->print(row);
      drawSmoothBar(lcd, top + 1, 0, barFull, ram10);
      break;
    }

    case PG_NET: {
      char left[16], right[16];
      left[0]='D'; left[1]='L';  fmtSpeed5(left + 2, dlKB);
      right[0]='U'; right[1]='L'; fmtSpeed5(right + 2, ulKB);
      composeRow(row, left, "", right, cols);
      lcd->setCursor(0, top); lcd->print(row);
      drawSmoothBar(lcd, top + 1, 0,        barHalf, kbToPermille(dlKB));
      drawSmoothBar(lcd, top + 1, barHalf, barHalf, kbToPermille(ulKB));
      break;
    }
  }
}


// ════════════════════════════════════════════════════════════════════════════
//  VIEW (pair of blocks) RENDERER
// ════════════════════════════════════════════════════════════════════════════

void showView(uint8_t lcdIdx) {
  LiquidCrystal_I2C* lcd = lcds[lcdIdx];
  uint8_t cnt = lcdPageCount[lcdIdx];
  if (!cnt) return;

  if (isSmall(lcdIdx)) {               // 16x2: one page at a time
    renderBlock(lcd, 0, lcdPages[lcdIdx][lcdViewIndex[lcdIdx] % cnt], SMALL_COLS);
    return;
  }

  uint8_t views  = (cnt + 1) / 2;
  uint8_t v      = lcdViewIndex[lcdIdx] % views;
  uint8_t topIdx = v * 2;

  renderBlock(lcd, 0, lcdPages[lcdIdx][topIdx], COLS);
  if (topIdx + 1 < cnt) renderBlock(lcd, 2, lcdPages[lcdIdx][topIdx + 1], COLS);
  else                  clearRows(lcd, 2, 2);
}


// ════════════════════════════════════════════════════════════════════════════
//  WAITING SCREEN
// ════════════════════════════════════════════════════════════════════════════

void showWaiting(uint8_t lcdIdx) {
  LiquidCrystal_I2C* lcd = lcds[lcdIdx];
  if (isSmall(lcdIdx)) {
    lcd->setCursor(0,0); lcd->print(F("  Waiting PC... "));
    lcd->setCursor(0,1); lcd->print(F("                "));
    return;
  }
  lcd->setCursor(0,0); lcd->print(F("                    "));
  lcd->setCursor(0,1); lcd->print(F("   Waiting for PC   "));
  lcd->setCursor(0,2); lcd->print(F("        ...         "));
  lcd->setCursor(0,3); lcd->print(F("                    "));
}


// ════════════════════════════════════════════════════════════════════════════
//  REFRESH & ROTATE
// ════════════════════════════════════════════════════════════════════════════

void refreshAll() {
  static uint8_t hadPages[MAX_LCDS] = {0};
  for (uint8_t i = 0; i < numLcds; i++) {
    if (!lcdPageCount[i]) {
      if (hadPages[i]) { lcds[i]->clear(); hadPages[i] = 0; }
      continue;
    }
    hadPages[i] = 1;
    if (!gotData) showWaiting(i);
    else          showView(i);
  }
}

void rotatePages() {
  for (uint8_t i = 0; i < numLcds; i++) {
    uint8_t views = isSmall(i) ? lcdPageCount[i] : (lcdPageCount[i] + 1) / 2;
    if (views < 2) continue;
    lcdViewIndex[i] = (lcdViewIndex[i] + 1) % views;
    if (gotData) showView(i);
  }
}


// ════════════════════════════════════════════════════════════════════════════
//  SETUP
// ════════════════════════════════════════════════════════════════════════════

void setup() {
  pinMode(LED_PIN, OUTPUT);
  Serial.begin(BAUD);
  Serial.println(F("BOOT"));
  i2cBusRecover();                  // unstick a wedged bus before using Wire
  Wire.begin();
  Wire.setWireTimeout(25000, true); // 25 ms timeout, reset TWI on timeout — never hard-hang
  scanAndInitLcds();
  rebuildEnabledPages(DEFAULT_PAGE_MASK);

  for (uint8_t i = 0; i < numLcds; i++)
    if (lcdPageCount[i]) showWaiting(i);

  Serial.println(F("READY"));
  lastPageFlip = millis();
}


// ════════════════════════════════════════════════════════════════════════════
//  LOOP
// ════════════════════════════════════════════════════════════════════════════

void loop() {
  uint32_t now = millis();

  if (now - lastHB >= 500) {
    lastHB = now; ledState = !ledState;
    digitalWrite(LED_PIN, ledState);
  }

  if (gotData && (now - lastPageFlip >= pageInterval)) {
    lastPageFlip = now; rotatePages();
  }

  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') {
      if (rxOverflow) {                // tail of an over-long line: drop it all
        rxOverflow = false; rxLen = 0;
        Serial.println(F("ERR"));
        continue;
      }
      if (rxLen > 0 && rxLine[rxLen-1] == '\r') rxLen--;
      rxLine[rxLen] = '\0'; lineReady = true; break;
    } else if (!rxOverflow) {
      if (rxLen < sizeof(rxLine)-1) rxLine[rxLen++] = c;
      else rxOverflow = true;          // was: rxLen = 0, parsing the tail as a line
    }
  }

  if (!lineReady) return;
  lineReady = false;

  // ── IDENT command ──────────────────────────────────────────────────────
  if (strncmp(rxLine, "IDENT", 5) == 0) {
    char buf[21];
    for (uint8_t i = 0; i < numLcds; i++) {
      lcds[i]->clear();
      // "     Screen N"
      char* p = buf;
      for (uint8_t s = 0; s < 5; s++) *p++ = ' ';
      *p++='S'; *p++='c'; *p++='r'; *p++='e'; *p++='e'; *p++='n'; *p++=' ';
      p = uAppend(p, (unsigned long)(i + 1)); *p = '\0';
      uint8_t row0 = isSmall(i) ? 0 : 1;   // a 16x2 has no rows 2/3
      lcds[i]->setCursor(0, row0); lcds[i]->print(buf);
      // "     Addr 0xHH"
      p = buf;
      for (uint8_t s = 0; s < 5; s++) *p++ = ' ';
      *p++='A'; *p++='d'; *p++='d'; *p++='r'; *p++=' '; *p++='0'; *p++='x';
      uint8_t hi = lcdAddrs[i] >> 4, lo = lcdAddrs[i] & 0x0F;
      *p++ = hi < 10 ? '0' + hi : 'A' + hi - 10;
      *p++ = lo < 10 ? '0' + lo : 'A' + lo - 10;
      *p = '\0';
      lcds[i]->setCursor(0, row0 + 1); lcds[i]->print(buf);
    }
    delay(3000);
    gotData = false;
    rxLen = 0; lineReady = false;
    Serial.println(F("OK IDENT"));
    return;
  }

  // ── Data line: parsed in place, key=value, trailing fields ignored ──────
  if (findField(rxLine, "CPU")) {
    cpu10       = (int)getLong(rxLine, "CPU",  0);
    ram10       = (int)getLong(rxLine, "RAM",  0);
    gpu10       = (int)getLong(rxLine, "GPU",  0);
    dlKB        = (int32_t)getLong(rxLine, "DL",   0);
    ulKB        = (int32_t)getLong(rxLine, "UL",   0);
    ramMB       = (uint32_t)getLong(rxLine, "RAMU",  0);
    ramTotalMB  = (uint32_t)getLong(rxLine, "RAMT",  0);
    vramMB      = (int32_t)getLong(rxLine, "VRAM",  0);
    vramTotalMB = (int32_t)getLong(rxLine, "VRAMT", -1);
    temp10      = (int)getLong(rxLine, "TEMP", -1);
    gput10      = (int)getLong(rxLine, "GPUT", -1);

    long ls = getLong(rxLine, "LSPD", 0);
    if (ls > 0) linkSpeedMbps = (int32_t)ls;

    long pd = getLong(rxLine, "PDLY", -1);
    if (pd >= 500 && pd <= 60000) pageInterval = (uint32_t)pd;

    // Screen sizes: listed addresses are 20x4, the rest 16x2. No field = all 20x4.
    uint8_t small = 0;
    const char* big = findField(rxLine, "LCD2004");
    if (big) {
      small = (uint8_t)((1 << numLcds) - 1);
      while (*big >= '0' && *big <= '9') {
        uint8_t a = 0;
        while (*big >= '0' && *big <= '9') a = (uint8_t)(a * 10 + (*big++ - '0'));
        for (uint8_t i = 0; i < numLcds; i++)
          if (lcdAddrs[i] == a) small &= (uint8_t)~(1 << i);
        if (*big == ',') big++;
      }
    }
    if (small != lcdSmall) {           // a screen changed size: start it clean
      for (uint8_t i = 0; i < numLcds; i++)
        if ((small ^ lcdSmall) & (1 << i)) { lcds[i]->clear(); lcdViewIndex[i] = 0; }
      lcdSmall = small;
    }

    const char* pgord = findField(rxLine, "PGORD");
    if (pgord) {
      applyPageOrder(pgord);
    } else {
      long pg = getLong(rxLine, "PG", -1);
      if (pg >= 0 && (uint8_t)pg != pageMask) rebuildEnabledPages((uint8_t)pg);
    }

    gotData = true;
    refreshAll();
    Serial.println(F("OK"));
  } else {
    Serial.println(F("ERR"));
  }

  rxLen = 0;
}
