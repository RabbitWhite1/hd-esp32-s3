// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#include "src/bsp/ST7305_U8g2.h"
#include "src/display/region_renderer.h"
#include "src/display/display_presenter.h"
#include "src/refresh/refresh.h"
#include "src/bsp/i2c_bsp.h"
#include "src/bsp/codec_bsp.h"               // CodecPort
#include "src/version/version.h"                 // FW_VERSION — stamped by CI
#include "src/logging/logging.h"             // logDebug / logInfo / logWarn / logError
#include "src/wifi_net/wifi_net.h"           // wifiBegin / wifiConnected / wifiIP / wifiSSID
#include "src/time_sync/time_sync.h"         // timeBegin / timeFormatDateTime
#include "src/weather/weather.h"             // City, cities[], weatherUpdateAll
#include "src/weather/draw.h"                // drawWeatherRow (weather rendering)
#include "src/weather/carousel.h"
#include "src/sensors/sensors.h"             // sensorsBegin / sensorsPresent / sensorsRead
#include "src/battery/battery.h"             // batteryBegin / batteryUpdate / batteryPercent
#include "src/web_ui/web_ui.h"               // webBegin / webHandle / webTodo*
#include "src/claude_usage/claude_usage.h"   // aliased Claude accounts + usage fetch/results
#include "src/claude_usage/clawd_icon.h"      // clawd_icon_bits — mascot drawn left of the usage gauges
#include "src/codex_usage/codex_usage.h"    // codexUsageUpdate / codexPrimaryPercent — Codex (ChatGPT) limits
#include "src/codex_usage/codex_icon.h"     // codex_icon_bits — OpenAI mark drawn left of the Codex gauges
#include "src/gdoc/gdoc.h"                    // gdocUpdate / gdocLineCount / gdocLine — Google Doc notes
#include "src/ota/ota.h"                     // otaBegin / otaHandle — LAN firmware updates
#include "src/sdcard/sdcard.h"                // sdBegin / sdFormat / sdReadText / sdWriteText — microSD storage
#include "src/config/config.h"               // configBegin — shared persistent settings store (esp32.json)
#include "src/asset_cache/asset_cache.h"     // assetsEnsureFresh — cache Bootstrap on SD for offline web UI
#include "src/history/history.h"             // historyAdd/historyAddBattery — per-year CSV logging
#include "src/ota/github_update.h"            // ghLoadCache — restore the release list from SD at boot
#include "src/diagnostics/diagnostics.h"     // reset reason + retained operation breadcrumb

// TLS, web rendering and configuration now share this one application task.
// Give their deepest call paths more room than Arduino's default 8 KB.
SET_LOOP_TASK_STACK_SIZE(16 * 1024);

// ---------- RLCD SPI pins ----------
#define RLCD_SCK_PIN 11
#define RLCD_MOSI_PIN 12
#define RLCD_DC_PIN 5
#define RLCD_CS_PIN 40
#define RLCD_RST_PIN 41

// ---------- buttons (active-low; see Waveshare button_bsp) ----------
#define KEY_PIN 18   // "GP18" button
#define BOOT_PIN 0   // BOOT button; also the download strapping pin. Cycles the on-screen view.

#define DISP_W 400
#define DISP_H 300

// On-screen x centers of the three top-edge buttons, which run KEY, PWR, BOOT
// from left to right. Their measured positions are independent of the clock
// text, which uses the fixed-width 6x13 font from x=12.
// Extrapolating the 42 px KEY-to-PWR pitch put BOOT at 249, which read a touch too far
// left against the real button, so it is trimmed by eye: nudge BTN_BOOT_X alone
// if the popup's [x] still doesn't line up. Used to line an on-screen control up
// with the button that works it.
#define BTN_KEY_X 165
#define BTN_PWR_X 207
#define BTN_BOOT_X 257

// One I2C bus shared by the SHTC3 sensor and the audio codec (scl=14, sda=13, port 0)
I2cMasterBus I2cbus(14, 13, 0);
CodecPort *codec = nullptr;

ST7305_U8g2 lcd(RLCD_SCK_PIN, RLCD_MOSI_PIN, RLCD_DC_PIN, RLCD_CS_PIN, RLCD_RST_PIN);
DisplayPresenter presenter(lcd);
ClockOverlay clockOverlay;
void publishScreen(const DrawRegion *damage, uint8_t count);
RegionRenderer screen(*lcd.getU8g2(), [](const DrawRegion &region) {
  if (presenter.ready()) {
    publishScreen(&region, 1);
  } else lcd.updateRegion(region.x, region.y, region.w, region.h);
});

const unsigned long SAMPLE_INTERVAL = 10 * 1000;
const unsigned long SAMPLE_PRINT_INTERVAL = 10UL * 60 * 1000;  // log temp/humidity once per this span (a multiple of SAMPLE_INTERVAL)
const unsigned long HISTORY_INTERVAL = 60UL * 1000;            // append one temp/humidity + battery sample to the yearly CSVs per minute
const unsigned long WEATHER_INTERVAL = 10UL * 60 * 1000;
// Claude-usage, Codex-usage and Google-Doc refresh intervals are user-configurable
// (minutes) and live in esp32.json — see claudeUsageIntervalMin() /
// codexUsageIntervalMin() / gdocIntervalMin().
unsigned long lastSample = 0;
unsigned long lastHistory = 0;
unsigned long lastWeather = 0;
unsigned long lastClaudeUsage = 0;
unsigned long lastCodexUsage = 0;
unsigned long lastGdoc = 0;
unsigned long sampleCount = 0;

// latest sensor readings cached for redraw
float lastTemp = NAN, lastHum = NAN;
bool sensorOK = false;

// KEY debounce state
int keyPrev = HIGH;
unsigned long keyLastChange = 0;

// Tracks the Wi-Fi link so loop() can auto-refresh on the disconnected->connected
// edge. Seeded at the end of setup() so a boot-time connection doesn't re-refresh.
bool wifiWasConnected = false;

// Screen views, cycled by the BOOT button.
enum View { VIEW_OVERVIEW = 0, VIEW_GDOC, VIEW_TODO, VIEW_COUNT };
int currentView = VIEW_OVERVIEW;
WeatherCarousel weatherCarousel;

// Shared scene geometry for registration and explicit data-change redraws.
static constexpr DrawRegion SCREEN_CLOCK = {12, 0, 260, 30};
static constexpr DrawRegion SCREEN_STATUS = {272, 0, 120, 30};
static constexpr DrawRegion SCREEN_SENSORS = {12, 38, 178, 44};
static constexpr DrawRegion SCREEN_WEATHER = {12, 84, 172, 72};
static constexpr DrawRegion SCREEN_DOC = {190, 38, 202, 130};
static constexpr DrawRegion SCREEN_CLAUDE = {12, 174, 195, 44};
static constexpr DrawRegion SCREEN_CODEX = {12, 218, 195, 60};
static constexpr DrawRegion SCREEN_TODO = {207, 176, 185, 102};
static constexpr DrawRegion SCREEN_DETAIL = {12, 36, 380, 244};
static constexpr DrawRegion SCREEN_FOOTER = {12, 284, 380, 16};
static constexpr DrawRegion SCREEN_DOC_POPUP = {40, 2, 320, 238};
static constexpr DrawRegion SCREEN_OTA_POPUP = {70, 121, 260, 58};

int bootPrev = HIGH;
unsigned long bootLastChange = 0;

// ---------- chime ----------
// Play a sequence of notes as 16-bit stereo PCM through the codec, each note
// fading in/out so the transitions don't click.
static void playNotes(const int *noteFreqs, int numNotes, int noteMs) {
  if (!codec) return;
  DiagnosticPhase phase("chime");
  const int sampleRate = 16000;
  codec->CodecPort_SetInfo("es8311", 1, sampleRate, 2, 16);  // open playback
  codec->CodecPort_SetSpeakerVol(85);

  for (int n = 0; n < numNotes; n++) {
    int samples = sampleRate * noteMs / 1000;
    for (int i = 0; i < samples; i += 64) {
      int16_t buf[64 * 2];  // stereo interleaved
      int chunk = (samples - i < 64) ? (samples - i) : 64;
      for (int j = 0; j < chunk; j++) {
        float t = (float)(i + j) / sampleRate;
        // simple fade envelope to avoid clicks
        float env = 1.0f;
        int pos = i + j;
        if (pos < 200) env = pos / 200.0f;
        else if (pos > samples - 200) env = (samples - pos) / 200.0f;
        int16_t s = (int16_t)(env * 9000.0f * sinf(2 * PI * noteFreqs[n] * t));
        buf[j * 2] = s;
        buf[j * 2 + 1] = s;
      }
      codec->CodecPort_PlayWrite(buf, chunk * 2 * sizeof(int16_t));
    }
  }

  // Writes return once PCM is queued in I2S DMA, not once the speaker has played
  // it. Give the final queued frames time to drain before disabling the amp;
  // otherwise a short note can be cut off completely.
  delay(120);

  // `esp_codec_dev_open()` enables both I2S and the GPIO46 speaker power
  // amplifier. Leaving playback open after a chime keeps that load alive while
  // a KEY-requested refresh starts its first Wi-Fi/TLS handshake; on battery,
  // the combined current spike can brown out and restart the board a second or
  // two after the sound finishes. Closing is synchronous and the next chime
  // reopens playback above, so power the whole audio path down between sounds.
  codec->CodecPort_CloseSpeaker();
}

// Short single-note blip for immediate KEY-press feedback.
void playChimeShort() {
  const int notes[1] = { 1175 };  // D6
  playNotes(notes, 1, 90);
}

// Longer ascending jingle signalling a user-requested refresh finished.
void playChimeLong() {
  const int notes[4] = { 880, 1047, 1319, 1568 };  // A5 - C6 - E6 - G6
  playNotes(notes, 4, 140);
}

void drawThermometer(RegionCanvas &canvas, int x, int y, int h) {
  int sW = h / 6, bR = h / 6, sX = x + bR - sW / 2, sT = y, sB = y + h - 2 * bR;
  canvas.drawRFrame(sX, sT, sW, sB - sT, sW / 2);
  canvas.drawCircle(x + bR, y + h - bR, bR, U8G2_DRAW_ALL);
  canvas.drawDisc(x + bR, y + h - bR, bR - 2, U8G2_DRAW_ALL);
  int fT = sT + (sB - sT) / 2;
  canvas.drawBox(sX + 1, fT, sW - 2, sB - fT);
}
void drawDroplet(RegionCanvas &canvas, int x, int y, int h) {
  int r = h / 3, cx = x + r, cy = y + h - r;
  canvas.drawDisc(cx, cy, r, U8G2_DRAW_ALL);
  canvas.drawTriangle(cx, y, cx - r, cy, cx + r, cy);
}

// Render the web-edited to-do list inside a framed box. Each item gets a small
// checkbox (X'd + struck through when done) and is clipped to the box width.
void drawTodoBox(RegionCanvas &canvas) {
  canvas.drawFrame(0, 0, canvas.width(), canvas.height());
  canvas.setFont(u8g2_font_wqy12_t_gb2312);
  canvas.drawRegion({1, 1, (int16_t)(canvas.width() - 2), (int16_t)(canvas.height() - 2)},
                    [](RegionCanvas &content) {
    content.drawUTF8(5, 12, "To-do");
    content.drawHLine(3, 16, content.width() - 6);
    int n = webTodoCount();
    if (n == 0) {
      content.drawUTF8(5, 30, "(empty)");
      return;
    }
    const int textX = 17, textRight = content.width() - 5;
    int ty = 30;
    for (int i = 0; i < n && ty <= content.height() - 2; i++, ty += 14) {
      const int cbx = 5, cby = ty - 8;
      content.drawFrame(cbx, cby, 8, 8);
      if (webTodoDone(i)) {
        content.drawLine(cbx, cby, cbx + 7, cby + 7);
        content.drawLine(cbx + 7, cby, cbx, cby + 7);
      }
      // Clip UTF-8 text rather than cutting mixed-width glyphs by byte count.
      const char *text = webTodoText(i);
      content.drawUTF8(textX, ty, text);
      if (webTodoDone(i)) {
        int tw = min(content.getUTF8Width(text), textRight - textX);
        if (tw > 0) content.drawHLine(textX, ty - 4, tw);
      }
    }
  }, false);
}

// Render the fetched Google Doc lines inside a framed box. Unlike the rest of the
// UI, this box uses a GB2312 font (ASCII + Chinese) and drawUTF8, so Chinese text
// renders here. Overflow is clipped to the box interior, so we don't have to
// char-count (which is unreliable with mixed half/full-width glyphs).
void drawDocBox(RegionCanvas &canvas) {
  canvas.drawFrame(0, 0, canvas.width(), canvas.height());
  canvas.setFont(u8g2_font_wqy12_t_gb2312);
  canvas.drawRegion({1, 1, (int16_t)(canvas.width() - 2), (int16_t)(canvas.height() - 2)},
                    [](RegionCanvas &content) {
    const char *title = gdocTitle();
    content.drawUTF8(5, 12, (title && title[0]) ? title : "Doc");
    content.drawHLine(3, 16, content.width() - 6);
    int n = gdocLineCount();
    if (n == 0) {
      content.drawUTF8(5, 30, gdocOk() ? "(empty)" : "(no data)");
    } else {
      int ty = 30;
      for (int i = 0; i < n && ty <= content.height() - 2; i++, ty += 14)
        content.drawUTF8(5, ty, gdocLine(i));
    }
  }, false);
}

// Popup listing what changed in the Google Doc since the previous revision. It is
// drawn last, on top of whatever view is showing, so the normal screen stays
// visible around it. The title bar carries a single [x] close control, placed at
// BOOT's own x and against the screen's top edge so it sits directly under the
// button that dismisses it (see loop()); the popup is up for as long as
// gdocDiffCount() is non-zero, and a further doc update just appends to the diff
// already waiting there.
// Overflowing content ends in "..." rather than being silently cut.
void drawDocPopup(RegionCanvas &canvas) {
  const int w = canvas.width();
  const int y = 0;
  const int h = canvas.height();
  const int x = 0;
  const int barH = 16;

  canvas.setDrawColor(0);
  canvas.drawBox(x, y, w, h);  // punch a hole in the view underneath
  canvas.setDrawColor(1);
  canvas.drawFrame(x, y, w, h);
  canvas.drawFrame(x + 1, y + 1, w - 2, h - 2);  // double border so it reads as "on top"
  canvas.drawHLine(x + 1, y + barH, w - 2);

  canvas.setFont(u8g2_font_6x12_tf);
  canvas.drawStr(x + 6, y + 12, "Doc updated");

  // Close control: a boxed cross centered on the BOOT button's column.
  const int bs = 11;  // button box side
  int bx = BTN_BOOT_X - SCREEN_DOC_POPUP.x - bs / 2, by = y + (barH - bs) / 2;
  canvas.drawFrame(bx, by, bs, bs);
  canvas.drawLine(bx + 3, by + 3, bx + bs - 4, by + bs - 4);
  canvas.drawLine(bx + bs - 4, by + 3, bx + 3, by + bs - 4);

  // Changed lines, in the GB2312 font so Chinese renders like the Notes box does.
  canvas.setFont(u8g2_font_wqy12_t_gb2312);
  canvas.drawRegion({2, (int16_t)(barH + 1), (int16_t)(w - 4), (int16_t)(h - barH - 3)},
                    [](RegionCanvas &content) {
    const int lineH = 14, firstBase = 12;
    int rows = (content.height() - 2 - firstBase) / lineH + 1;
    int n = gdocDiffCount();
    bool more = (n > rows) || gdocDiffTruncated();
    int shown = more ? rows - 1 : n;
    int ty = firstBase;
    for (int i = 0; i < shown; i++, ty += lineH)
      content.drawUTF8(4, ty, gdocDiffLine(i));
    if (more) content.drawUTF8(4, ty, "...");
  }, false);
}

// Progress box shown while an OTA image is being received. loop() is parked inside
// otaHandle() for the duration, so this is painted from the ota module's redraw
// hook rather than the normal draw cadence.
void drawOtaPopup(RegionCanvas &canvas) {
  const int w = canvas.width(), h = canvas.height();
  const int x = 0, y = 0;
  canvas.setDrawColor(0);
  canvas.drawBox(x, y, w, h);
  canvas.setDrawColor(1);
  canvas.drawFrame(x, y, w, h);
  canvas.drawFrame(x + 1, y + 1, w - 2, h - 2);
  canvas.setFont(u8g2_font_6x12_tf);
  canvas.drawStr(x + 10, y + 20, otaStatus());
  drawUsageBar(canvas, x + 10, y + 32, w - 20, "OTA", (float)otaPercent());
}

// A labeled 0-100% utilization bar: "<label> [===    ] NN%", drawn from (x, y).
void drawUsageBar(RegionCanvas &canvas, int x, int y, int w, const char *label, float pct) {
  canvas.setFont(u8g2_font_6x10_tf);
  canvas.drawStr(x, y + 8, label);
  int barH = 8;
  int barX = x + 28;
  int pctW = 36;  // room for the trailing "NN%"
  int barW = (x + w) - pctW - barX;
  if (barW < 8) barW = 8;
  canvas.drawRFrame(barX, y, barW, barH, barH / 2);
  if (!isnan(pct)) {
    float f = pct / 100.0f;
    if (f < 0) f = 0;
    if (f > 1) f = 1;
    int fillW = (int)(f * (barW - 2));
    if (fillW > 0) canvas.drawBox(barX + 1, y + 1, fillW, barH - 2);
    char s[8];
    snprintf(s, sizeof(s), "%.0f%%", pct);
    canvas.drawStr(barX + barW + 6, y + 8, s);
  } else {
    canvas.drawStr(barX + barW + 6, y + 8, "--");
  }
}

// A usage section heading: "<Title>  As of yyyy-mm-dd hh:mm" on one baseline, the
// timestamp in a smaller font right after the title (or "never updated" before the
// first successful fetch).
void drawUsageHeading(RegionCanvas &canvas, int x, int y, const char *title, time_t asOf) {
  canvas.setFont(u8g2_font_6x12_tf);
  canvas.drawStr(x, y, title);
  int titleW = canvas.getStrWidth(title);  // measure while the title font is active
  canvas.setFont(u8g2_font_5x7_tf);
  if (asOf > 0) {
    struct tm asOfTm;
    localtime_r(&asOf, &asOfTm);
    char asOfStr[28];
    strftime(asOfStr, sizeof(asOfStr), "As of %Y-%m-%d %H:%M", &asOfTm);
    canvas.drawStr(x + titleW + 6, y, asOfStr);
  } else {
    canvas.drawStr(x + titleW + 6, y, "never updated");
  }
}

// A small lightning bolt (two interlocking filled triangles) drawn via XOR so it
// stays visible over either the filled or empty part of the battery glyph.
static void drawBolt(RegionCanvas &canvas, int cx, int y0) {
  canvas.setDrawColor(2);  // XOR
  canvas.drawTriangle(cx + 1, y0, cx - 2, y0 + 5, cx + 1, y0 + 5);
  canvas.drawTriangle(cx - 1, y0 + 9, cx + 2, y0 + 4, cx - 1, y0 + 4);
  canvas.setDrawColor(1);
}

// Battery indicator: a battery glyph filled proportionally to charge (held SoC
// while charging), the percentage just to its left, the realtime terminal
// voltage further left, and a bolt over the glyph while charging. rightX is the
// right edge of the glyph.
int drawBattery(RegionCanvas &canvas, int rightX, int topY) {
  const int bw = 22, bh = 11, nub = 2;  // body width/height + positive-terminal nub
  int bx = rightX - nub - bw;
  int pct = batteryPercent();
  bool chg = batteryCharging();
  canvas.drawFrame(bx, topY, bw, bh);
  canvas.drawBox(bx + bw, topY + (bh - 4) / 2, nub, 4);
  if (pct >= 0) {
    int fw = (bw - 4) * pct / 100;
    if (fw > 0) canvas.drawBox(bx + 2, topY + 2, fw, bh - 4);
  }
  if (chg) drawBolt(canvas, bx + bw / 2, topY + 1);

  canvas.setFont(u8g2_font_6x10_tf);
  int baseY = topY + bh - 1;

  // percentage just left of the glyph
  char s[8];
  if (pct >= 0) snprintf(s, sizeof(s), "%d%%", pct);
  else snprintf(s, sizeof(s), "--%%");
  int sx = bx - 4 - canvas.getStrWidth(s);
  canvas.drawStr(sx, baseY, s);

  // realtime terminal voltage, always shown, further left
  char v[10];
  if (!isnan(batteryVoltage())) snprintf(v, sizeof(v), "%.2fV", batteryVoltage());
  else snprintf(v, sizeof(v), "--V");
  int vx = sx - 5 - canvas.getStrWidth(v);
  canvas.drawStr(vx, baseY, v);
  return vx;  // leftmost x drawn, so the caller can place an icon to the left
}

// Small SD-card glyph at top-left (x,y): a chamfered-corner body with contact
// pins. When the card is absent it's crossed out with an X.
void drawSdcardIcon(RegionCanvas &canvas, int x, int y, bool present) {
  const int w = 9, h = 12, c = 3;  // body width/height + top-right chamfer
  canvas.drawLine(x, y, x + w - c, y);          // top edge up to the chamfer
  canvas.drawLine(x + w - c, y, x + w, y + c);  // chamfered corner
  canvas.drawVLine(x + w, y + c, h - c + 1);    // right edge
  canvas.drawHLine(x, y + h, w + 1);            // bottom edge
  canvas.drawVLine(x, y, h);                    // left edge
  for (int i = 0; i < 3; i++) canvas.drawVLine(x + 2 + i * 2, y + 2, 2);  // contact pins
  if (!present) {  // cross it out to mean "no card"
    canvas.drawLine(x, y, x + w, y + h);
    canvas.drawLine(x + w, y, x, y + h);
  }
}

void drawSensorSection(RegionCanvas &canvas) {
  const int mx = 0;
  char buf[40];

  // Temperature + humidity on one row in the upper-left under the date:
  // thermometer + value on the left, droplet + value on the right. Each icon is
  // offset by its own bulb radius so it sits centered over its column.
  const int icoH = 22, iconY = 8;    // ~80% icon, pulled up to keep the temp/humi band tight
  const int tempCx = mx + 14;         // thermometer column center
  const int humiCx = mx + 14 + 90;    // droplet column center, 90 px to the right
  const int textBase = iconY + icoH;  // value baseline at the icon bottom
  canvas.setFont(u8g2_font_helvB12_tf);

  drawThermometer(canvas, tempCx - icoH / 6, iconY, icoH);
  if (sensorOK && !isnan(lastTemp)) snprintf(buf, sizeof(buf), "%.1f C", lastTemp);
  else snprintf(buf, sizeof(buf), "-- C");
  canvas.drawStr(tempCx + 19, textBase, buf);

  drawDroplet(canvas, humiCx - icoH / 3, iconY, icoH);
  if (sensorOK && !isnan(lastHum)) snprintf(buf, sizeof(buf), "%.1f %%", lastHum);
  else snprintf(buf, sizeof(buf), "-- %%");
  canvas.drawStr(humiCx + 19, textBase, buf);
}

void drawClaudeSection(RegionCanvas &canvas) {
  // The heading can use the 10px column gap; gauges keep their original width.
  const int mx = 0, halfW = canvas.width() - 10;
  const int iconGap = 6, iconSlotW = CLAWD_ICON_W;
  const int gaugeX = iconSlotW + iconGap;
  const int gaugeW = halfW - gaugeX;
  // The first (web-pinned) Claude account supplies the LCD gauges. Its alias in
  // the heading identifies which stored key the pair belongs to without ever
  // exposing the key itself. The mascot already identifies the service, so the
  // multi-account title is just the alias and still leaves room for the timestamp.
  int claudeIdx = claudeUsageDisplayIndex();
  char claudeTitle[24];
  if (claudeIdx >= 0 && claudeUsageAccountCount() > 1)
    snprintf(claudeTitle, sizeof(claudeTitle), "%.12s", claudeUsageAlias(claudeIdx).c_str());
  else
    snprintf(claudeTitle, sizeof(claudeTitle), "Claude Usage");
  drawUsageHeading(canvas, mx, 10, claudeTitle, claudeUsageAsOf(claudeIdx));
  canvas.drawXBMP(mx, 28 - CLAWD_ICON_H / 2, CLAWD_ICON_W, CLAWD_ICON_H, clawd_icon_bits);
  if (claudeIdx >= 0 && !claudeUsageOk(claudeIdx)) {
    // Show the latest fetch failure even when cached percentages remain. In
    // particular, an expired session must not look like current usage.
    canvas.setFont(u8g2_font_5x7_tf);
    canvas.drawStr(gaugeX, 28, claudeUsageStatus(claudeIdx));
  } else {
    drawUsageBar(canvas, gaugeX, 16, gaugeW, "5h", claudeFiveHour(claudeIdx));
    drawUsageBar(canvas, gaugeX, 32, gaugeW, "7d", claudeSevenDay(claudeIdx));
  }
}

void drawCodexSection(RegionCanvas &canvas) {
  const int mx = 0, halfW = canvas.width() - 10;
  const int iconGap = 6, iconSlotW = CLAWD_ICON_W;
  const int gaugeX = iconSlotW + iconGap;
  const int gaugeW = halfW - gaugeX;
  // Codex reports its windows generically (their lengths vary by plan, and Plus
  // has no secondary one), so the labels come from the reported window lengths;
  // with a single window its gauge is centred on the icon instead of paired.
  // Two spaces: 6x12 is fixed-width, so the extra cell makes up for "Codex" being
  // a character shorter than "Claude" and lines both "Usage" words up.
  drawUsageHeading(canvas, mx, 12, "Codex  Usage", codexUsageAsOf());
  canvas.drawXBMP(mx + (iconSlotW - CODEX_ICON_W) / 2, 30 - CODEX_ICON_H / 2, CODEX_ICON_W,
                 CODEX_ICON_H, codex_icon_bits);
  if (!codexUsageHasToken() || codexTokenExpired()) {
    // The token is relayed in by the machine running the Codex CLI, so say which
    // half of that is missing rather than silently drawing empty gauges -- and
    // name the README section that explains how to set the relay up.
    canvas.setFont(u8g2_font_5x7_tf);
    canvas.drawStr(gaugeX, 27, codexUsageHasToken() ? "access token expired"
                                                    : "no access token relayed yet");
    canvas.drawStr(gaugeX, 38, "see README: Codex usage relay");
  } else if (!codexUsageOk() && isnan(codexPrimaryPercent()) &&
             isnan(codexSecondaryPercent())) {
    canvas.setFont(u8g2_font_5x7_tf);
    canvas.drawStr(gaugeX, 30, codexUsageStatus());
  } else if (codexSecondaryWindowMin() > 0) {
    drawUsageBar(canvas, gaugeX, 18, gaugeW, codexPrimaryLabel(), codexPrimaryPercent());
    drawUsageBar(canvas, gaugeX, 34, gaugeW, codexSecondaryLabel(), codexSecondaryPercent());
  } else {
    drawUsageBar(canvas, gaugeX, 26, gaugeW, codexPrimaryLabel(), codexPrimaryPercent());
  }
}

// Register back-to-front. Rates are in frames/second; 0 is event-only.
// Feed completion, view switches and redraw hooks may explicitly force a frame.
void registerScreenRegions() {
  auto overview = [] { return currentView == VIEW_OVERVIEW; };
  bool ok = true;
  ok &= screen.add({0, 0, DISP_W, DISP_H}, 0, [](RegionCanvas &canvas) {
    canvas.drawHLine(12, 30, 380);
    canvas.drawHLine(12, 283, 380);
    if (currentView == VIEW_OVERVIEW) {
      canvas.drawHLine(12, 82, 172);
      canvas.drawHLine(12, 172, 380);
    }
  }, {}, false);  // separators never get a refresh indicator
  ok &= screen.add(SCREEN_CLOCK, 1, [](RegionCanvas &canvas) {
    char buf[80];
    time_t now = time(nullptr);
    clockOverlay.region = SCREEN_CLOCK;
    clockOverlay.clock = timeClockSnapshot(now);
    canvas.setFont(u8g2_font_6x13_tf);
    canvas.drawStr(0, 24, timeFormatClock(clockOverlay.clock, now, buf, sizeof(buf)) ? buf : "Syncing time...");
  }, {}, false);
  ok &= screen.add(SCREEN_STATUS, 0.1f, [](RegionCanvas &canvas) {
    int left = drawBattery(canvas, canvas.width(), 12);
    drawSdcardIcon(canvas, left - 15, 12, sdMounted());
  }, {}, false);
  ok &= screen.add(SCREEN_SENSORS, 0.1f, drawSensorSection, overview, false);
  ok &= screen.add(SCREEN_WEATHER, 1.0f / 60, [](RegionCanvas &canvas) {
    int first = weatherCarousel.first(), shown = weatherCarousel.shown();
    int nameW = weatherNameColWidth(cities + first, shown);
    for (int row = 0; row < shown; ++row)
      drawWeatherRow(canvas, 0, 6 + row * 36, canvas.width(), cities[first + row], nameW);
  }, overview);
  ok &= screen.add(SCREEN_DOC, 0.1f, drawDocBox, overview);
  ok &= screen.add(SCREEN_CLAUDE, 1.0f / 60, drawClaudeSection, overview);
  ok &= screen.add(SCREEN_CODEX, 1.0f / 60, drawCodexSection, overview);
  ok &= screen.add(SCREEN_TODO, 0.1f, drawTodoBox, overview);
  ok &= screen.add(SCREEN_DETAIL, 0.1f, drawDocBox, [] { return currentView == VIEW_GDOC; });
  ok &= screen.add(SCREEN_DETAIL, 0.1f, drawTodoBox, [] { return currentView == VIEW_TODO; });
  ok &= screen.add(SCREEN_FOOTER, 1, [](RegionCanvas &canvas) {
    char buf[160];
    canvas.setFont(u8g2_font_5x7_tf);
    if (wifiConnected()) {
      snprintf(buf, sizeof(buf), "SSID: %s    IP: %s    mDNS: %s.local", wifiSSID(), wifiIP().c_str(), wifiHostname());
      canvas.drawStr(0, 10, buf);
    } else canvas.drawStr(0, 10, wifiStatus()[0] ? wifiStatus() : "WiFi: disconnected");
    int fwW = canvas.getStrWidth(FW_VERSION);
    canvas.setDrawColor(0);
    canvas.drawBox(canvas.width() - fwW - 3, 3, fwW + 3, 9);
    canvas.setDrawColor(1);
    canvas.drawStr(canvas.width() - fwW, 10, FW_VERSION);
  }, {}, false);
  ok &= screen.add(SCREEN_DOC_POPUP, 1, drawDocPopup,
                   [] { return !otaActive() && gdocDiffCount() > 0; });
  ok &= screen.add(SCREEN_OTA_POPUP, 1, drawOtaPopup, [] { return otaActive(); });
  if (!ok) logError("Screen region registration failed");
}

void updateWeatherCarousel() {
  if (weatherCarousel.update(millis(), weatherCityCount(), weatherCitiesRevision(),
                             currentView == VIEW_OVERVIEW))
    screen.invalidate(SCREEN_WEATHER);
}

void drawScreen() {
  updateWeatherCarousel();
  screen.invalidate();
  screen.update(millis());
}

void publishScreen(const DrawRegion *damage, uint8_t count) {
  DrawRegion indicators[RegionRenderer::MAX_REGIONS];
  uint8_t indicatorCount = screen.refreshIndicators(indicators, RegionRenderer::MAX_REGIONS);
  clockOverlay.occluderCount = screen.occluders(SCREEN_CLOCK, clockOverlay.occluders,
                                              RegionRenderer::MAX_REGIONS);
  presenter.publish(damage, count, indicators, indicatorCount, &clockOverlay);
}

// Called synchronously by backend RefreshScopes. Publish only existing pixels
// and busy metadata here: a scope can be nested inside a settings/SD mutation,
// where calling application drawing callbacks would observe intermediate state.
void screenRefreshStatus(RefreshSource source, bool active) {
  DrawRegion region = {0, 0, 0, 0};
  switch (source) {
    case RefreshSource::Weather: region = SCREEN_WEATHER; break;
    case RefreshSource::Claude: region = SCREEN_CLAUDE; break;
    case RefreshSource::Codex: region = SCREEN_CODEX; break;
    case RefreshSource::Document:
      if (currentView != VIEW_TODO) region = currentView == VIEW_GDOC ? SCREEN_DETAIL : SCREEN_DOC;
      break;
    case RefreshSource::Todo:
      if (currentView != VIEW_GDOC) region = currentView == VIEW_TODO ? SCREEN_DETAIL : SCREEN_TODO;
      break;
    case RefreshSource::Sensors: region = SCREEN_SENSORS; break;
    case RefreshSource::Battery:
    case RefreshSource::Storage: region = SCREEN_STATUS; break;
    case RefreshSource::Wifi:
    case RefreshSource::Assets: region = SCREEN_FOOTER; break;
    case RefreshSource::Time: region = SCREEN_CLOCK; break;
  }
  screen.setRefreshing(region, active);
  if (!active) screen.invalidate(region);
  if (presenter.ready()) {
    publishScreen(nullptr, 0);
  }
}

// ---------- sequential feed refresh ----------
// All application work runs on the Arduino task. In particular, no worker may
// read configDoc(), account Strings or cities[] while a web handler edits them,
// and no TLS handshake overlaps rendering, SD hotplug, OTA or a speaker chime.
// A fetch can pause application drawing; snapshot-based spinner animation runs
// independently, as does the clock; neither touches this task's mutable data.
static const uint32_t FETCH_TICK_MS = 200;
static bool forceWeather = false, forceClaude = false;
static bool forceCodex = false, forceGdoc = false;
static bool refreshInFlight = false;
static bool refreshChimePending = false;

void requestRefreshAll(bool chimeWhenDone = false) {
  forceWeather = forceClaude = forceCodex = forceGdoc = true;
  refreshInFlight = true;
  if (chimeWhenDone) refreshChimePending = true;
}

static bool maybeRefresh(bool &force, unsigned long &stamp, unsigned long intervalMs,
                         void (*update)(), const DrawRegion &region) {
  if (!force && millis() - stamp < intervalMs) return false;
  force = false;
  update();  // Fetch + Commit together on the same task as every reader/writer
  stamp = millis();
  screen.invalidate(region);
  if (update == gdocUpdate && gdocDiffCount() > 0)
    screen.invalidate(SCREEN_DOC_POPUP);
  screen.update(millis());
  return true;
}

static void refreshOneFeed() {
  static unsigned long lastTick = 0;
  if (!wifiConnected() || otaActive() || millis() - lastTick < FETCH_TICK_MS) return;
  // Short-circuit after ONE feed. The next loop services OTA, web, buttons and
  // sampling before another potentially slow request. No recursive web polling
  // from inside a fetch: that would reintroduce overlapping state/TLS lifetimes.
  // Hidden feed panels need no transfer; their next visibility change rebuilds
  // them. Google Doc changes can also change popup visibility during update().
  const DrawRegion hidden = {0, 0, 0, 0};
  const bool overview = currentView == VIEW_OVERVIEW;
  const DrawRegion docRegion = currentView == VIEW_TODO ? hidden :
      (overview ? SCREEN_DOC : SCREEN_DETAIL);
  maybeRefresh(forceClaude, lastClaudeUsage, claudeUsageIntervalMin() * 60UL * 1000UL,
               claudeUsageUpdate, overview ? SCREEN_CLAUDE : hidden) ||
      maybeRefresh(forceCodex, lastCodexUsage, codexUsageIntervalMin() * 60UL * 1000UL,
                   codexUsageUpdate, overview ? SCREEN_CODEX : hidden) ||
      maybeRefresh(forceWeather, lastWeather, WEATHER_INTERVAL, weatherUpdateAll,
                   overview ? SCREEN_WEATHER : hidden) ||
      maybeRefresh(forceGdoc, lastGdoc, gdocIntervalMin() * 60UL * 1000UL, gdocUpdate, docRegion);
  lastTick = millis();  // leave a gap AFTER a slow fetch as well
  if (refreshInFlight && !forceWeather && !forceClaude && !forceCodex && !forceGdoc) {
    refreshInFlight = false;
    if (refreshChimePending) {
      refreshChimePending = false;
      playChimeLong();
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(300);
  logInfo("hd-esp32-s3 firmware %s", FW_VERSION);

  diagnosticsBegin();

  lcd.begin(0, U8G2_R1);
  if (!presenter.begin()) logError("Display task unavailable; falling back to synchronous transfers");
  registerScreenRegions();
  drawScreen();
  refreshSetHook(screenRefreshStatus);

  pinMode(KEY_PIN, INPUT_PULLUP);
  pinMode(BOOT_PIN, INPUT_PULLUP);  // BOOT button cycles the on-screen view

  // SHTC3 + codec share I2cbus
  sensorsBegin(I2cbus);
  sensorOK = sensorsPresent();
  if (sensorOK) sensorsRead(&lastTemp, &lastHum);  // populate temp/humidity before the first drawScreen (no Wi-Fi needed)
  batteryBegin();                                  // prime the battery reading before the first drawScreen
  codec = new CodecPort(I2cbus, "S3_RLCD_4_2");

  // microSD: mount, then load persisted creds + saved Wi-Fi networks BEFORE
  // connecting, so wifiBegin() can try the saved networks.
  sdBegin();
  configBegin();   // load small persistent settings (esp32.json) before features read them
  historyBegin();  // ensure /sdcard/sensor_data exists for the temp/humidity logs
  ghLoadCache();   // firmware picker renders from the card until the first live listing

  // ============================ ONE-TIME SD FORMAT ============================
  // Wipes the card to a fresh FAT filesystem on EVERY boot — here only to prepare
  // a raw/unreadable card. >>> COMMENT OUT the sdFormat() line below <<< once the
  // card is prepared, otherwise the persisted settings + Wi-Fi list are erased
  // each boot. The line after it re-seeds a network so the freshly wiped card
  // isn't left empty; harmless to keep (or remove together).
  // sdFormat();
  // ===========================================================================

  // Settings that come from config (esp32.json) need configBegin() first (done above).
  claudeUsageLoad();  // restore aliased Claude accounts from config
  codexUsageLoad();   // restore the relayed Codex access token from config
  wifiLoadHostname();  // restore the mDNS label before the first connection advertises it
  wifiLoadNetworks();
  gdocLoadUrl();  // restore the configured Google Doc URL before the first gdocUpdate()
  timeLoadZones();  // restore the selected primary/secondary time zones before timeBegin()
  weatherLoadCities();  // restore the configured weather cities before the first weatherUpdateAll()

  drawScreen();
  wifiSetRedrawHook([] {  // show "Trying <ssid>" while wifiBegin() blocks
    screen.invalidate(SCREEN_FOOTER);
    screen.update(millis());
  });
  wifiBegin();
  otaSetRedrawHook([] {  // paint OTA progress while loop() is parked
    screen.invalidate(SCREEN_OTA_POPUP);
    screen.update(millis());
  });
  otaBegin();                    // listen for `arduino-cli upload -p esp32.local` pushes
  timeBegin();
  drawScreen();

  // Start the LAN server FIRST, before the slow/hang-prone network fetches below
  // (asset cache, weather, Claude, gdoc). Requests are serviced when setup
  // finishes; no recursive web handling is allowed during these operations.
  // The page falls back to the CDN for any asset not cached yet.
  webBegin();
  drawScreen();

  assetsEnsureFresh();  // refresh the cached web-UI assets (Bootstrap/Chart.js) if stale + online
  drawScreen();

  weatherUpdateAll();
  lastWeather = millis();
  drawScreen();

  claudeUsageUpdate();
  lastClaudeUsage = millis();
  drawScreen();

  codexUsageUpdate();
  lastCodexUsage = millis();
  drawScreen();

  gdocUpdate();
  lastGdoc = millis();
  drawScreen();

  wifiWasConnected = wifiConnected();  // seed the edge detector; boot already refreshed

  diagnosticsSetPhase("idle");
}

// Re-read everything persisted on the SD card (call after a card is (re)mounted).
// configBegin() must run first since the other loaders read from the config store.
void reloadFromSd() {
  DiagnosticPhase phase("SD reload");
  configBegin();
  claudeUsageLoad();
  codexUsageLoad();
  wifiLoadHostname();
  wifiLoadNetworks();
  const String oldDocUrl = gdocUrl();
  gdocLoadUrl();
  if (gdocUrl() != oldDocUrl) forceGdoc = true;  // different doc: fetch it soon
  timeLoadZones();
  weatherLoadCities();
  webReloadTodo();
  historyBegin();  // recreate sensor_data/ on the (possibly new/blank) card
  ghLoadCache();   // a new card may carry a different (or no) release cache
  drawScreen();
}

// Detect the SD card being pulled or (re)inserted at runtime and reload data on
// re-insert. Polls at a slow cadence: presence is a quick CMD13, but a remount
// attempt with no card blocks briefly, so we don't want to do it every loop.
void sdHotplugCheck() {
  static unsigned long lastCheck = 0;
  if (millis() - lastCheck < 3000) return;
  lastCheck = millis();
  if (sdMounted()) {
    if (!sdCardPresent()) {
      logWarn("SD card removed");
      sdUnmount();
    }
  } else if (sdRemount()) {
    logInfo("SD card inserted -> reloading data");
    reloadFromSd();
  }
}


void loop() {
  {
    DiagnosticPhase phase("WiFi reconnect");
    wifiEnsureConnected();
  }
  wifiLoop();   // tear down the first-time setup AP once a real network is joined
  {
    DiagnosticPhase phase("OTA handle");
    otaHandle();
  }
  {
    DiagnosticPhase phase("web request");
    webHandle();
  }
  {
    DiagnosticPhase phase("SD hotplug");
    sdHotplugCheck();
  }

  // Auto-refresh silently on the disconnected->connected edge (e.g. just after
  // first-time setup), so the screen fills in as soon as we're online.
  bool wifiNow = wifiConnected();
  if (wifiNow && !wifiWasConnected) {
    logInfo("WiFi connected -> auto refresh");
    requestRefreshAll();
  }
  wifiWasConnected = wifiNow;

  // KEY button: debounce; on press (HIGH->LOW) chime + force-refresh weather/Claude usage
  int k = digitalRead(KEY_PIN);
  if (k != keyPrev && millis() - keyLastChange > 40) {
    keyLastChange = millis();
    if (k == LOW) {
      logInfo("KEY pressed -> chime + refresh");
      playChimeShort();    // immediate press feedback
      requestRefreshAll(true);  // arm completion feedback for the sequential round
    }
    keyPrev = k;
  }

  // BOOT button: debounce; on press cycle the view (overview -> gdoc -> to-do).
  int b = digitalRead(BOOT_PIN);
  if (b != bootPrev && millis() - bootLastChange > 40) {
    bootLastChange = millis();
    if (b == LOW) {
      // While the doc-update popup is up BOOT is its close button (the on-screen
      // [x] is drawn right under it) instead of the view cycler.
      if (gdocDiffCount() > 0) {
        logInfo("BOOT pressed -> dismiss doc-update popup");
        gdocDiffClear();
      } else {
        currentView = (currentView + 1) % VIEW_COUNT;
        logInfo("BOOT pressed -> view %d", currentView);
      }
      drawScreen();
    }
    bootPrev = b;
  }

  unsigned long now = millis();

  if (now - lastSample >= SAMPLE_INTERVAL) {
    DiagnosticPhase phase("sensor sample and history");
    lastSample = now;
    batteryUpdate();  // refresh the battery gauge alongside the temp/humidity sample
    bool gotReading = sensorOK && sensorsRead(&lastTemp, &lastHum);
    // print temp/humidity once every SAMPLE_PRINT_INTERVAL (= every Nth sample)
    if (gotReading && ++sampleCount % (SAMPLE_PRINT_INTERVAL / SAMPLE_INTERVAL) == 0)
      logInfo("Temperature: %.2f C  Humidity: %.2f %%", lastTemp, lastHum);

    // Append a sample to the yearly CSVs once a minute, but only after the clock
    // is set so the timestamps are real wall-clock time.
    if (time(nullptr) > 1700000000 && now - lastHistory >= HISTORY_INTERVAL) {
      lastHistory = now;
      time_t ts = time(nullptr);
      if (gotReading) historyAdd(ts, lastTemp, lastHum);
      // Battery has its own CSV, so it keeps being logged even on a boot where
      // the SHTC3 never answers.
      historyAddBattery(ts, batteryVoltage(), batteryPercent(), batteryCharging());
    }
    screen.invalidate(SCREEN_STATUS);
    if (currentView == VIEW_OVERVIEW) screen.invalidate(SCREEN_SENSORS);
  }
  updateWeatherCarousel();
  screen.update(millis());
  refreshOneFeed();
  // A real tick sleep lets the idle task run; delay(0)/yield() only hands time
  // to tasks of equal or higher priority and can still starve the watchdog.
  delay(1);
}
