// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#include "draw.h"
#include <Arduino.h>
#include "../display/region_renderer.h"
#include <math.h>
#include <string.h>

// ---------- weather condition icons (~16x16, drawn from top-left x,y) ----------
static void drawWxSun(RegionCanvas &canvas, int x, int y) {
  int cx = x + 8, cy = y + 8, r = 3;
  canvas.drawDisc(cx, cy, r, U8G2_DRAW_ALL);
  for (int i = 0; i < 8; i++) {
    float a = i * 0.7854f;  // every 45 deg
    canvas.drawLine(cx + (int)((r + 2) * cos(a)), cy + (int)((r + 2) * sin(a)),
                   cx + (int)((r + 4) * cos(a)), cy + (int)((r + 4) * sin(a)));
  }
}
static void drawWxCloud(RegionCanvas &canvas, int x, int y) {
  canvas.drawDisc(x + 4, y + 6, 3, U8G2_DRAW_ALL);
  canvas.drawDisc(x + 8, y + 4, 4, U8G2_DRAW_ALL);
  canvas.drawDisc(x + 12, y + 6, 3, U8G2_DRAW_ALL);
  canvas.drawBox(x + 3, y + 6, 10, 3);
}
static void drawWxPartly(RegionCanvas &canvas, int x, int y) {
  int cx = x + 5, cy = y + 5, r = 2;  // small sun peeking from the top-left
  canvas.drawDisc(cx, cy, r, U8G2_DRAW_ALL);
  for (int i = 0; i < 8; i++) {
    float a = i * 0.7854f;
    canvas.drawLine(cx + (int)((r + 1) * cos(a)), cy + (int)((r + 1) * sin(a)),
                   cx + (int)((r + 3) * cos(a)), cy + (int)((r + 3) * sin(a)));
  }
  drawWxCloud(canvas, x + 2, y + 5);  // cloud in front, lower-right
}
static void drawWxRain(RegionCanvas &canvas, int x, int y) {
  drawWxCloud(canvas, x + 1, y);
  for (int i = 0; i < 3; i++) {
    int dx = x + 4 + i * 4;
    canvas.drawLine(dx, y + 11, dx - 1, y + 15);  // slanted drops
  }
}
static void drawWxFlake(RegionCanvas &canvas, int cx, int cy) {
  canvas.drawHLine(cx - 2, cy, 5);
  canvas.drawVLine(cx, cy - 2, 5);
  canvas.drawPixel(cx - 1, cy - 1);
  canvas.drawPixel(cx + 1, cy + 1);
  canvas.drawPixel(cx - 1, cy + 1);
  canvas.drawPixel(cx + 1, cy - 1);
}
static void drawWxSnow(RegionCanvas &canvas, int x, int y) {
  drawWxCloud(canvas, x + 1, y);
  drawWxFlake(canvas, x + 5, y + 13);
  drawWxFlake(canvas, x + 11, y + 13);
}
static void drawWxStorm(RegionCanvas &canvas, int x, int y) {
  drawWxCloud(canvas, x + 1, y);
  canvas.drawLine(x + 9, y + 10, x + 6, y + 13);  // lightning bolt
  canvas.drawLine(x + 6, y + 13, x + 9, y + 13);
  canvas.drawLine(x + 9, y + 13, x + 6, y + 15);
}
static void drawWxWind(RegionCanvas &canvas, int x, int y) {
  canvas.drawHLine(x + 2, y + 4, 8);  // three streaks with a small curl at the right end
  canvas.drawPixel(x + 10, y + 3); canvas.drawPixel(x + 11, y + 4); canvas.drawPixel(x + 10, y + 5);
  canvas.drawHLine(x + 2, y + 8, 11);
  canvas.drawPixel(x + 13, y + 7); canvas.drawPixel(x + 14, y + 8); canvas.drawPixel(x + 13, y + 9);
  canvas.drawHLine(x + 2, y + 12, 7);
  canvas.drawPixel(x + 9, y + 11); canvas.drawPixel(x + 10, y + 12); canvas.drawPixel(x + 9, y + 13);
}

// Pick a condition icon for a WMO weather code at top-left (x, y). Precipitation
// and storms take priority; an otherwise calm sky that is windy shows the wind icon.
static void drawWeatherIcon(RegionCanvas &canvas, int x, int y, int code, float wind) {
  if (code < 0) return;  // unknown -> draw nothing
  const float WINDY_KMH = 30.0f;
  if (code >= 95) {
    drawWxStorm(canvas, x, y);  // thunderstorm
  } else if ((code >= 71 && code <= 77) || code == 85 || code == 86) {
    drawWxSnow(canvas, x, y);  // snow / snow showers
  } else if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) {
    drawWxRain(canvas, x, y);  // drizzle / rain / rain showers
  } else if (wind >= WINDY_KMH) {
    drawWxWind(canvas, x, y);  // clear/cloudy/fog but strong wind
  } else if (code == 0) {
    drawWxSun(canvas, x, y);  // clear
  } else if (code == 1 || code == 2) {
    drawWxPartly(canvas, x, y);  // mainly clear / partly cloudy
  } else {
    drawWxCloud(canvas, x, y + 4);  // 3 overcast, 45/48 fog (centered in the icon box)
  }
}

// One city's weather as a horizontal temperature gauge shaped like the
// thermometer's stem (a rounded bar): "<city> <low> [==fill==] <high>", with the
// <current> value floating just above the fill tip and a condition icon at the right.
// City-name column: names are capped at this many chars; the column is sized to
// the longest shown name so the gauge gets the maximum remaining width.
static const int NAME_MAX_CHARS = 12;
static const int NAME_CHAR_W = 6;  // u8g2_font_6x10_tf is 6 px/char

int weatherNameColWidth(const City *list, int count) {
  int maxChars = 0;
  for (int i = 0; i < count; i++) {
    int n = (int)strlen(list[i].name);
    if (n > NAME_MAX_CHARS) n = NAME_MAX_CHARS;
    if (n > maxChars) maxChars = n;
  }
  return maxChars * NAME_CHAR_W;
}

void drawWeatherRow(RegionCanvas &canvas, int x, int y, int w, const City &c, int nameW) {
  int base = y + 21;  // baseline for the city/low/high text and the bar's bottom

  // The name column has a shared width (so gauges align); the gauge then fills
  // all the space between the low number and the high number.
  int iconSz = 16;
  int iconX = x + w - iconSz;
  int highX = iconX - 16;        // <high> sits just left of the icon
  int lowX = x + nameW + 6;      // <low> sits just right of the shared name column
  int barX = lowX + 16;          // gauge starts after the low number

  // City name, capped at the limit (fits in nameW, sized from the longest name).
  canvas.setFont(u8g2_font_6x10_tf);  // city name a bit larger than the values
  char nm[NAME_MAX_CHARS + 1];
  snprintf(nm, sizeof(nm), "%.*s", NAME_MAX_CHARS, c.name);
  canvas.drawStr(x, base, nm);

  canvas.setFont(u8g2_font_5x7_tf);   // low/high/current values + bar stay small
  if (!c.ok) {
    canvas.drawStr(lowX, base, "--");
    return;
  }

  char s[8];
  snprintf(s, sizeof(s), "%.0f", c.lo);
  canvas.drawStr(lowX, base, s);
  snprintf(s, sizeof(s), "%.0f", c.hi);
  canvas.drawStr(highX, base, s);

  int barH = 7;
  int barY = base - barH;
  int barW = highX - 6 - barX;  // as wide as possible up to <high>
  if (barW < 8) barW = 8;
  canvas.drawRFrame(barX, barY, barW, barH, barH / 2);

  // Fill from the left edge to where <current> falls between <low> and <high>.
  float span = c.hi - c.lo;
  float frac = (span > 0.01f) ? (c.cur - c.lo) / span : 0.0f;
  if (frac < 0) frac = 0;
  if (frac > 1) frac = 1;
  int fillW = (int)(frac * (barW - 2));
  if (fillW > 0) canvas.drawBox(barX + 1, barY + 1, fillW, barH - 2);

  // <current> centered just above the fill tip, kept within the gauge span.
  snprintf(s, sizeof(s), "%.0f", c.cur);
  int tw = (int)strlen(s) * 5;
  int curX = barX + 1 + fillW - tw / 2;
  if (curX < barX) curX = barX;
  if (curX + tw > highX) curX = highX - tw;
  canvas.drawStr(curX, barY - 2, s);

  // Condition icon at the right end, vertically centered on the gauge bar.
  drawWeatherIcon(canvas, iconX, barY + barH / 2 - iconSz / 2, c.code, c.wind);
}
