// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#include "src/bsp/ST7305_U8g2.h"
#include "src/display/region_renderer.h"
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

// Emulate the controller's address windows. Compare partial transfers with a
// full transfer of the same U8g2 buffer, without assuming panel orientation.
using Panel = std::array<uint8_t, 200 * 25 * 3>;
static Panel panel;
static int colStart, colEnd, rowStart, rowEnd;
static size_t transferred;
void fakeSpiData(uint8_t command, const uint8_t *data, size_t length) {
  if (command == 0x2A) { colStart = data[0]; colEnd = data[1]; }
  if (command == 0x2B) { rowStart = data[0]; rowEnd = data[1]; }
  if (command != 0x2C) return;
  assert(length == size_t((rowEnd - rowStart + 1) * (colEnd - colStart + 1) * 3));
  size_t pos = 0;
  for (int row = rowStart; row <= rowEnd; ++row)
    for (int col = colStart; col <= colEnd; ++col)
      for (int b = 0; b < 3; ++b) {
        assert(row >= 0 && row < 200 && col >= 0x12 && col <= 0x2A);
        panel[(row * 25 + col - 0x12) * 3 + b] = data[pos++];
      }
  transferred += length;
}

static bool pixel(U8G2 &display, int x, int y) {
  // These compositor tests use R0, with a 304-byte native buffer stride.
  return (display.getBufferPtr()[(y / 8) * 304 + x] >> (y % 8)) & 1;
}

static void testLocalCoordinates() {
  ST7305_U8g2 lcd;
  lcd.begin(0, U8G2_R0);
  U8G2 &display = *lcd.getU8g2();
  display.setClipWindow(0, 0, 300, 400);
  drawRegion(display, {20, 30, 10, 12}, [](RegionCanvas &canvas) {
    assert(canvas.width() == 10 && canvas.height() == 12);
    canvas.drawBox(0, 0, 50, 50);  // intentionally exceeds the canvas
    canvas.drawRegion({3, 4, 20, 20}, [](RegionCanvas &nested) {
      nested.setDrawColor(0);
      nested.drawBox(0, 0, 20, 20);
    }, false);
    canvas.drawPixel(1, 11);  // nested clip has been restored
  });
  for (int y = 0; y < 400; ++y)
    for (int x = 0; x < 300; ++x) {
      bool expected = x >= 20 && x < 30 && y >= 30 && y < 42;
      if (x >= 23 && y >= 34) expected = false;
      if (x == 21 && y == 41) expected = true;
      assert(pixel(display, x, y) == expected);
    }
  assert(display.getU8g2()->clip_x1 == 300);
  assert(display.getU8g2()->clip_y1 == 400);
  bool called = false;
  drawRegion(display, {-20, -20, 3, 3}, [&](RegionCanvas &) { called = true; });
  assert(!called);
}

static void testSchedulingAndLayers() {
  ST7305_U8g2 lcd;
  lcd.begin(0, U8G2_R0);
  U8G2 &display = *lcd.getU8g2();
  std::vector<DrawRegion> flushed;
  RegionRenderer renderer(display, [&](const DrawRegion &r) { flushed.push_back(r); });
  int fast = 0, slow = 0, overlay = 0;
  bool popup = false, filled = true;
  assert(renderer.add({10, 20, 30, 30}, 2, [&](RegionCanvas &canvas) {
    ++fast;
    if (filled) canvas.drawBox(0, 0, 30, 30);
  }));
  assert(renderer.add({80, 20, 10, 10}, 0.25f, [&](RegionCanvas &) { ++slow; }));
  assert(renderer.add({15, 25, 10, 10}, 0, [&](RegionCanvas &canvas) {
    ++overlay;
    canvas.setDrawColor(0);
    canvas.drawBox(0, 0, 10, 10);
    canvas.setDrawColor(1);
    canvas.drawPixel(2, 2);
  }, [&] { return popup; }));
  assert(!renderer.add({0, 0, 0, 1}, 1, [](RegionCanvas &) {}));
  assert(!renderer.add({0, 0, 1, 1}, NAN, [](RegionCanvas &) {}));
  assert(!renderer.add({0, 0, 1, 1}, -1, [](RegionCanvas &) {}));
  renderer.update(0);
  assert(fast == 1 && slow == 1 && overlay == 0 && flushed.size() == 1);
  flushed.clear();
  renderer.update(499);
  assert(flushed.empty());
  renderer.update(500);
  assert(fast == 2 && slow == 1 && flushed.size() == 1);
  assert(flushed[0].x == 10 && flushed[0].y == 20 && flushed[0].w == 30);
  popup = true;
  renderer.update(501);
  assert(overlay == 1 && !pixel(display, 15, 25) && pixel(display, 17, 27));
  renderer.update(1001); // lower layer due, event-only overlay must be repainted
  assert(overlay == 2 && !pixel(display, 15, 25) && pixel(display, 17, 27));
  popup = false;
  renderer.update(1002);
  assert(pixel(display, 15, 25)); // dismissal restores the underlying region
  filled = false;
  renderer.update(1502);
  assert(!pixel(display, 10, 20)); // old pixels are erased before the callback
  int slowBefore = slow;
  renderer.update(5002);
  assert(slow == slowBefore + 1); // fractional FPS
  int fastBefore = fast;
  renderer.update(60000);
  assert(fast == fastBefore + 1); // missed frames coalesce
  renderer.invalidate();
  renderer.update(UINT32_MAX - 100);
  fastBefore = fast;
  renderer.update(398);
  assert(fast == fastBefore);
  renderer.update(399);
  assert(fast == fastBefore + 1); // millis wrap
}

static void testTransfers(const u8g2_cb_t *rotation) {
  ST7305_U8g2 lcd;
  lcd.begin(0, rotation);
  U8G2 &display = *lcd.getU8g2();
  const int width = display.getDisplayWidth(), height = display.getDisplayHeight();
  display.sendBuffer();
  // Non-uniform data catches address reversal and edge/alignment mistakes.
  uint32_t seed = 0x12345678;
  for (int i = 0; i < 304 * 50; ++i) {
    seed = seed * 1664525u + 1013904223u;
    display.getBufferPtr()[i] = seed >> 24;
  }
  display.sendBuffer();
  const DrawRegion rects[] = {
    {11, 17, 19, 23}, {0, 0, 1, 1}, {(int16_t)(width-1), (int16_t)(height-1), 1, 1},
    {-2, -3, 10, 10}, {(int16_t)(width-10), (int16_t)(height-10), 20, 20},
    {0, 0, (int16_t)width, (int16_t)height}
  };
  for (const auto &rect : rects) {
    Panel before = panel;
    drawRegion(display, rect, [](RegionCanvas &canvas) {
      canvas.setDrawColor(2);
      canvas.drawBox(0, 0, canvas.width(), canvas.height());
    }, false);
    display.sendBuffer();
    Panel expected = panel;
    panel = before;
    transferred = 0;
    lcd.updateRegion(rect.x, rect.y, rect.w, rect.h);
    assert(panel == expected);
    if (rect.w == 1) assert(transferred < 15000 / 10);
  }
  transferred = 0;
  lcd.updateRegion(width, height, 20, 20);
  lcd.updateRegion(0, 0, 0, 20);
  assert(transferred == 0);
}

static void testExplicitDamageAndCapacity() {
  ST7305_U8g2 lcd;
  lcd.begin(0, U8G2_R0);
  U8G2 &display = *lcd.getU8g2();
  std::vector<DrawRegion> flushed;
  RegionRenderer renderer(display, [&](const DrawRegion &r) { flushed.push_back(r); });
  int draws = 0;
  for (int i = 0; i < RegionRenderer::MAX_REGIONS; ++i)
    assert(renderer.add({(int16_t)(i * 10), 100, 5, 5}, 1,
                        [&](RegionCanvas &canvas) {
      ++draws;
      canvas.drawBox(0, 0, canvas.width(), canvas.height());
    }));
  assert(!renderer.add({0, 0, 1, 1}, 1, [](RegionCanvas &) {}));
  renderer.update(0);
  assert(draws == RegionRenderer::MAX_REGIONS);
  flushed.clear();
  renderer.invalidate({1, 101, 2, 2});
  renderer.update(1);
  assert(flushed.size() == 1 && flushed[0].w == 2 && draws == RegionRenderer::MAX_REGIONS + 1);
  assert(pixel(display, 0, 100) && pixel(display, 1, 101));
  flushed.clear();
  renderer.invalidate({280, 100, 5, 5}); // disjoint pending + 24 due rectangles
  renderer.update(1000);
  assert(flushed.size() == 1 && flushed[0].x == 0 && flushed[0].w == 285);
  assert(draws == RegionRenderer::MAX_REGIONS * 2 + 1);
}

int main() {
  testLocalCoordinates();
  testSchedulingAndLayers();
  testExplicitDamageAndCapacity();
  for (const auto *rotation : {U8G2_R0, U8G2_R1, U8G2_R2, U8G2_R3}) testTransfers(rotation);
  puts("Region renderer: local coordinates, clipping, scheduling, layers and rotated transfers passed");
}
