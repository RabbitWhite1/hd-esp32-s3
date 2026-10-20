// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#pragma once

#include <U8g2lib.h>
#include <functional>
#include <stdint.h>

// Pixel rectangle relative to the containing canvas; right/bottom are excluded.
struct DrawRegion {
  int16_t x, y, w, h;
};

class RegionCanvas;
using RegionDraw = std::function<void(RegionCanvas &)>;
using RegionVisible = std::function<bool()>;
using RegionFlush = std::function<void(const DrawRegion &)>;

// Clear (optionally) and clip a callback to a region, intersecting any enclosing
// clip window. Restores clip, font and draw color afterward. Use this helper for
// nested clipping too; callbacks use coordinates local to their own canvas.
void drawRegion(U8G2 &display, const DrawRegion &region, const RegionDraw &draw,
                bool clear = true);
// Four clockwise frames: top+left, top+right, bottom+right, bottom+left.
void drawRefreshSpinner(RegionCanvas &canvas, uint8_t frame);

// Callback coordinates are local to this canvas. Nested regions inherit its
// clip window. The underlying U8g2 object stays private to prevent clip escapes.
class RegionCanvas {
public:
  int width() const { return region_.w; }
  int height() const { return region_.h; }
  void drawRegion(const DrawRegion &region, const RegionDraw &draw, bool clear = true);
  void setFont(const uint8_t *font) { display_.setFont(font); }
  void setDrawColor(uint8_t color) { display_.setDrawColor(color); }
  uint8_t getDrawColor() { return display_.getDrawColor(); }
  int getStrWidth(const char *s) { return display_.getStrWidth(s); }
  int getUTF8Width(const char *s) { return display_.getUTF8Width(s); }
  void drawStr(int x, int y, const char *s) { display_.drawStr(px(x), py(y), s); }
  void drawUTF8(int x, int y, const char *s) { display_.drawUTF8(px(x), py(y), s); }
  void drawPixel(int x, int y) { display_.drawPixel(px(x), py(y)); }
  void drawHLine(int x, int y, int w) { display_.drawHLine(px(x), py(y), w); }
  void drawVLine(int x, int y, int h) { display_.drawVLine(px(x), py(y), h); }
  void drawLine(int x, int y, int x1, int y1) {
    display_.drawLine(px(x), py(y), px(x1), py(y1));
  }
  void drawBox(int x, int y, int w, int h) { display_.drawBox(px(x), py(y), w, h); }
  void drawFrame(int x, int y, int w, int h) { display_.drawFrame(px(x), py(y), w, h); }
  void drawRFrame(int x, int y, int w, int h, int r) {
    display_.drawRFrame(px(x), py(y), w, h, r);
  }
  void drawCircle(int x, int y, int r, uint8_t options) {
    display_.drawCircle(px(x), py(y), r, options);
  }
  void drawDisc(int x, int y, int r, uint8_t options) {
    display_.drawDisc(px(x), py(y), r, options);
  }
  void drawTriangle(int x, int y, int x1, int y1, int x2, int y2) {
    display_.drawTriangle(px(x), py(y), px(x1), py(y1), px(x2), py(y2));
  }
  void drawXBMP(int x, int y, int w, int h, const uint8_t *bits) {
    display_.drawXBMP(px(x), py(y), w, h, bits);
  }

private:
  friend void drawRegion(U8G2 &, const DrawRegion &, const RegionDraw &, bool);
  RegionCanvas(U8G2 &display, const DrawRegion &region) : display_(display), region_(region) {}
  int px(int x) const { return region_.x + x; }
  int py(int y) const { return region_.y + y; }
  U8G2 &display_;
  DrawRegion region_;
};

// Full-buffer compositor, called only on the Arduino task. Registration order
// is back-to-front. Repaints intersecting layers whenever a region is due, so
// overlays remain intact. Visibility changes rebuild the screen to erase old
// views/popups. No task, delay, or catch-up loop is created.
class RegionRenderer {
public:
  static constexpr uint8_t MAX_REGIONS = 24;

  RegionRenderer(U8G2 &display, RegionFlush flush);
  // FPS may be fractional; 0 means initial/explicit redraws only. Returns false
  // for invalid arguments or a full registry. Captures must outlive the entry.
  // refreshIndicator defaults to true. Set false to omit the loading square
  // while keeping the region's normal drawing and refresh behavior.
  bool add(const DrawRegion &region, float fps, RegionDraw draw,
           RegionVisible visible = {}, bool refreshIndicator = true);
  void invalidate();
  // Explicit data changes can repaint a screen rectangle before its next frame.
  void invalidate(const DrawRegion &region);
  void update(uint32_t nowMs);
  // Mark entries contained by the screen rectangle. Nesting is reference-counted.
  // These only change metadata; they never run drawing/visibility callbacks.
  void setRefreshing(const DrawRegion &region, bool active);
  uint8_t refreshIndicators(DrawRegion *out, uint8_t capacity) const;
  // Cached visible layers above an exact registered rectangle; no callbacks.
  uint8_t occluders(const DrawRegion &region, DrawRegion *out, uint8_t capacity) const;

private:
  struct Entry {
    DrawRegion region;
    RegionDraw draw;
    RegionVisible visible;
    uint32_t intervalMs = 0, lastDrawMs = 0;
    bool shown = false;
    bool refreshIndicator = true;
    uint16_t refreshDepth = 0;
  };
  U8G2 &display_;
  RegionFlush flush_;
  Entry entries_[MAX_REGIONS];
  uint8_t count_ = 0;
  bool invalid_ = true;
  DrawRegion pending_ = {0, 0, 0, 0};
};
