// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#include "src/bsp/ST7305_U8g2.h"
#include "src/display/region_renderer.h"
#include "src/display/display_presenter.h"
#include "src/refresh/refresh.h"
#include "src/weather/carousel.h"
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <string>

// Emulate controller RAM, including the MADCTL scan direction. A left-to-right
// fake incorrectly made mirrored partial writes look correct on the host.
// ST7305 datasheet sections 8.1.16 and 8.1.20:
// https://files.waveshare.com/wiki/common/ST_7305_V0_2.pdf
using Panel = std::array<uint8_t, 200 * 25 * 3>;
static Panel panel;
static int colStart, colEnd, rowStart, rowEnd;
static uint8_t madctl;
static size_t transferred;
static std::mutex panelMutex;
static std::condition_variable panelChanged;
static std::atomic<bool> workerOnly{false};
static std::thread::id mainThread;
void fakeSpiData(uint8_t command, const uint8_t *data, size_t length) {
  std::lock_guard<std::mutex> lock(panelMutex);
  if (workerOnly) assert(std::this_thread::get_id() != mainThread);
  if (command == 0x2A) { colStart = data[0]; colEnd = data[1]; }
  if (command == 0x2B) { rowStart = data[0]; rowEnd = data[1]; }
  if (command == 0x36) madctl = data[0];
  if (command != 0x2C) return;
  assert(length == size_t((rowEnd - rowStart + 1) * (colEnd - colStart + 1) * 3));
  size_t pos = 0;
  assert((madctl & 0x20) == 0); // this firmware uses column-first addressing
  for (int ri = 0; ri <= rowEnd - rowStart; ++ri)
    for (int ci = 0; ci <= colEnd - colStart; ++ci)
      for (int b = 0; b < 3; ++b) {
        int row = madctl & 0x80 ? rowEnd - ri : rowStart + ri;
        int col = madctl & 0x40 ? colEnd - ci : colStart + ci;
        assert(row >= 0 && row < 200 && col >= 0x12 && col <= 0x2A);
        panel[(row * 25 + col - 0x12) * 3 + b] = data[pos++];
      }
  transferred += length;
  panelChanged.notify_all();
}

static bool pixel(U8G2 &display, int x, int y) {
  // These compositor tests use R0, with a 304-byte native buffer stride.
  return (display.getBufferPtr()[(y / 8) * 304 + x] >> (y % 8)) & 1;
}

// Independent per-pixel oracle for MADCTL=0x48, DTFORM=0x11. No driver packing
// code or full-transfer output is used to compute the expected controller RAM.
static Panel expectedPanel(U8G2 &display) {
  assert(madctl == 0x48);
  Panel expected{};
  for (int y = 0; y < 400; ++y)
    for (int x = 0; x < 300; ++x) {
      if (!pixel(display, x, y)) continue; // native coordinates, irrespective of U8g2 rotation
      int col = 24 - x / 12;
      int byte = (x % 12) / 4;
      int bit = 7 - (x % 4) * 2 - (y % 2);
      expected[((y / 2) * 25 + col) * 3 + byte] |= 1U << bit;
    }
  return expected;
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
  assert(panel == expectedPanel(display));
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
    const Panel expected = expectedPanel(display);
    display.sendBuffer();
    assert(panel == expected);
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

static void testScreenSectionPlacement() {
  ST7305_U8g2 lcd;
  lcd.begin(0, U8G2_R1);
  U8G2 &display = *lcd.getU8g2();
  display.sendBuffer();
  // Reproduce the photographed failure: a header refresh used to appear at
  // the bottom, and the footer at the top, corrupting other retained regions.
  const DrawRegion sections[] = {
    {12, 0, 260, 30}, {272, 0, 120, 30}, {12, 284, 380, 16},
    {190, 38, 202, 130}, {207, 176, 185, 102},
    {12, 174, 195, 44}, {12, 218, 195, 60},
    {12, 84, 172, 36}, {12, 120, 172, 36}
  };
  for (int pass = 0; pass < 2; ++pass)
    for (const auto &r : sections) {
      drawRegion(display, r, [pass](RegionCanvas &canvas) {
        if (pass) return; // clearing must erase the same place it drew before
        canvas.drawFrame(0, 0, canvas.width(), canvas.height());
        canvas.drawBox(2, 3, 7, 5); // asymmetric marker catches mirrored placement
      });
      lcd.updateRegion(r.x, r.y, r.w, r.h);
      assert(panel == expectedPanel(display)); // includes every untouched pixel
    }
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

static void testSpinnerGeometryAndVisibility() {
  ST7305_U8g2 lcd;
  lcd.begin(0, U8G2_R0);
  U8G2 &display = *lcd.getU8g2();
  for (int frame = 0; frame < 4; ++frame) {
    display.clearBuffer();
    drawRegion(display, {40, 60, 16, 16}, [frame](RegionCanvas &canvas) {
      drawRefreshSpinner(canvas, frame);
    });
    for (int y = 0; y < 400; ++y)
      for (int x = 0; x < 300; ++x) {
        int sx = x - 40, sy = y - 60;
        bool horizontal = sx >= 2 && sx < 14 && (frame < 2 ? sy >= 2 && sy < 4 : sy >= 12 && sy < 14);
        bool vertical = sy >= 2 && sy < 14 && (frame == 0 || frame == 3 ? sx >= 2 && sx < 4 : sx >= 12 && sx < 14);
        assert(pixel(display, x, y) == (horizontal || vertical));
      }
  }
  int callbacks = 0;
  bool popup = false;
  RegionRenderer renderer(display, {});
  renderer.add({0, 0, 300, 400}, 0, [](RegionCanvas &) {}, {}, false);
  renderer.add({40, 60, 80, 40}, 0, [&](RegionCanvas &) { ++callbacks; });
  renderer.add({75, 65, 20, 20}, 0, [](RegionCanvas &) {}, [&] { return popup; }, false);
  renderer.update(0);
  DrawRegion indicators[24];
  renderer.setRefreshing({40, 60, 80, 40}, true);
  renderer.setRefreshing({40, 60, 80, 40}, true);
  assert(renderer.refreshIndicators(indicators, 24) == 1);
  assert(indicators[0].x == 72 && indicators[0].y == 72);
  assert(callbacks == 1); // changing refresh metadata never executes app callbacks
  renderer.setRefreshing({40, 60, 80, 40}, false);
  assert(renderer.refreshIndicators(indicators, 24) == 1); // nested operation still active
  popup = true;
  renderer.update(1);
  assert(renderer.refreshIndicators(indicators, 24) == 0); // respect overlying popup
  popup = false;
  renderer.update(2);
  assert(renderer.refreshIndicators(indicators, 24) == 1);
  renderer.setRefreshing({40, 60, 80, 40}, false);
  assert(renderer.refreshIndicators(indicators, 24) == 0);
}

static void testIndependentAnimation() {
  ST7305_U8g2 lcd;
  lcd.begin(0, U8G2_R1);
  U8G2 &display = *lcd.getU8g2();
  drawRegion(display, {0, 0, 400, 300}, [](RegionCanvas &canvas) {
    canvas.drawBox(0, 0, canvas.width(), canvas.height());
  });
  std::array<uint8_t, 304 * 50> original;
  std::copy(display.getBufferPtr(), display.getBufferPtr() + original.size(), original.begin());
  const DrawRegion full = {0, 0, 400, 300};
  const DrawRegion indicators[] = {{72, 72, 16, 16}, {252, 182, 16, 16}};
  std::array<Panel, 4> expected, updatedExpected;
  // Precompute complete reference images before handing SPI to the worker.
  U8G2 reference;
  std::array<uint8_t, 304 * 50> pixels;
  lcd.setupSurface(reference, pixels.data());
  for (int frame = 0; frame < 4; ++frame) {
    pixels = original;
    for (const auto &r : indicators)
      drawRegion(reference, r, [frame](RegionCanvas &canvas) { drawRefreshSpinner(canvas, frame); });
    lcd.updateRegion(reference, 0, 0, 400, 300);
    expected[frame] = panel;
  }
  const DrawRegion changed = {10, 10, 20, 20};
  pixels = original;
  drawRegion(reference, changed, [](RegionCanvas &) {}); // clear this area
  const auto updated = pixels;
  lcd.updateRegion(reference, 0, 0, 400, 300);
  const Panel updatedBackground = panel;
  for (int frame = 0; frame < 4; ++frame) {
    pixels = updated;
    for (const auto &r : indicators)
      drawRegion(reference, r, [frame](RegionCanvas &canvas) { drawRefreshSpinner(canvas, frame); });
    lcd.updateRegion(reference, 0, 0, 400, 300);
    updatedExpected[frame] = panel;
  }
  lcd.updateRegion(0, 0, 400, 300);
  DisplayPresenter presenter(lcd);
  mainThread = std::this_thread::get_id();
  workerOnly = true;
  assert(presenter.begin());
  presenter.publish(&full, 1, indicators, 2);
  std::array<bool, 4> seen{};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  {
    // The calling task performs NO rendering, publication or event pumping
    // during this wait, just as when blocked inside HTTPS or an SD read.
    std::unique_lock<std::mutex> lock(panelMutex);
    while (std::chrono::steady_clock::now() < deadline) {
      panelChanged.wait_for(lock, std::chrono::milliseconds(20));
      for (int frame = 0; frame < 4; ++frame) if (panel == expected[frame]) seen[frame] = true;
      if (std::all_of(seen.begin(), seen.end(), [](bool value) { return value; })) break;
    }
    for (bool frame : seen) assert(frame);
  }
  assert(std::equal(original.begin(), original.end(), display.getBufferPtr()));
  // A committed data change is published while both indicators keep spinning.
  drawRegion(display, changed, [](RegionCanvas &) {});
  presenter.publish(&changed, 1, indicators, 2);
  {
    std::unique_lock<std::mutex> lock(panelMutex);
    assert(panelChanged.wait_for(lock, std::chrono::seconds(2), [&] {
      return std::find(updatedExpected.begin(), updatedExpected.end(), panel) != updatedExpected.end();
    }));
  }
  assert(std::equal(updated.begin(), updated.end(), display.getBufferPtr()));
  presenter.publish(nullptr, 0, nullptr, 0);
  {
    std::unique_lock<std::mutex> lock(panelMutex);
    assert(panelChanged.wait_for(lock, std::chrono::seconds(2), [&] { return panel == updatedBackground; }));
  }
  presenter.end();
  fakeJoinTasks();
  workerOnly = false;
}

static void testIndependentClock() {
  ClockOverlay clock;
  clock.region = {12, 0, 260, 30};
  clock.clock.valid = true;
  clock.clock.primaryOffset = -4 * 3600;
  clock.clock.secondaryOffset = 5 * 3600 + 30 * 60;
  snprintf(clock.clock.primaryZone, 8, "EDT");
  snprintf(clock.clock.secondaryZone, 8, "IST");
  char text[80];
  assert(timeFormatClock(clock.clock, 1792454399, text, sizeof(text)));
  assert(std::string(text) == "Mon Oct 19 19:59:59 EDT  (05:29:59 IST)");
  assert(timeFormatClock(clock.clock, 1792454400, text, sizeof(text)));
  assert(std::string(text) == "Mon Oct 19 20:00:00 EDT  (05:30:00 IST)");
  auto invalid = clock.clock;
  invalid.valid = false;
  assert(!timeFormatClock(invalid, 1792454400, text, sizeof(text)));

  ST7305_U8g2 lcd;
  lcd.begin(0, U8G2_R1);
  U8G2 &display = *lcd.getU8g2();
  const DrawRegion full = {0, 0, 400, 300};
  const DrawRegion spinner = {240, 180, 16, 16};
  const DrawRegion popup = {40, 2, 100, 26};
  auto drawPopup = [](RegionCanvas &canvas) {
    canvas.drawFrame(0, 0, canvas.width(), canvas.height());
    canvas.drawBox(4, 3, 13, 9);
  };
  bool showPopup = false;
  RegionRenderer renderer(display, [](const DrawRegion &) {});
  renderer.add(full, 0, [](RegionCanvas &) {});
  renderer.add(clock.region, 1, [](RegionCanvas &) {});
  renderer.add(popup, 0, drawPopup, [&] { return showPopup; });
  renderer.update(0);
  assert(renderer.occluders(clock.region, clock.occluders, 24) == 0);
  showPopup = true;
  renderer.update(1);
  clock.occluderCount = renderer.occluders(clock.region, clock.occluders, 24);
  assert(clock.occluderCount == 1);
  assert(clock.occluders[0].x == popup.x);
  const time_t start = time(nullptr);
  // Deliberately publish an old clock, as after a long-running fetch. The
  // worker must repair it even when only an unrelated area is damaged.
  drawClockOverlay(display, clock, start - 60);
  const std::array<uint8_t, 304 * 50> original = [&] {
    std::array<uint8_t, 304 * 50> result;
    std::copy(display.getBufferPtr(), display.getBufferPtr() + result.size(), result.begin());
    return result;
  }();
  U8G2 reference;
  std::array<uint8_t, 304 * 50> pixels;
  lcd.setupSurface(reference, pixels.data());
  std::array<Panel, 6> idle;
  std::array<std::array<Panel, 4>, 6> loading;
  for (int second = 0; second < 6; ++second) {
    pixels = original;
    // Independent layer order oracle: clock first, popup last.
    drawRegion(reference, clock.region, [&](RegionCanvas &canvas) {
      timeFormatClock(clock.clock, start + second, text, sizeof(text));
      canvas.setFont(u8g2_font_6x13_tf);
      canvas.drawStr(0, 24, text);
    });
    drawRegion(reference, popup, drawPopup);
    idle[second] = expectedPanel(reference);
    const auto background = pixels;
    for (int frame = 0; frame < 4; ++frame) {
      pixels = background;
      drawRegion(reference, spinner, [frame](RegionCanvas &canvas) { drawRefreshSpinner(canvas, frame); });
      loading[second][frame] = expectedPanel(reference);
    }
  }
  DisplayPresenter presenter(lcd);
  mainThread = std::this_thread::get_id();
  workerOnly = true;
  assert(presenter.begin());
  presenter.publish(&full, 1, nullptr, 0, &clock);
  auto waitForSeconds = [&](bool busy) {
    std::array<bool, 6> seen{};
    std::array<bool, 4> frames{};
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    std::unique_lock<std::mutex> lock(panelMutex);
    while (std::chrono::steady_clock::now() < deadline) {
      panelChanged.wait_for(lock, std::chrono::milliseconds(20));
      for (int second = 0; second < 6; ++second) {
        if (!busy && panel == idle[second]) seen[second] = true;
        if (busy) for (int frame = 0; frame < 4; ++frame)
          if (panel == loading[second][frame]) { seen[second] = true; frames[frame] = true; }
      }
      if (std::count(seen.begin(), seen.end(), true) >= 2 &&
          (!busy || std::all_of(frames.begin(), frames.end(), [](bool v) { return v; }))) return;
    }
    assert(false && "Clock stopped while caller was blocked");
  };
  waitForSeconds(false); // also ticks with no loading indicators
  presenter.publish(nullptr, 0, &spinner, 1, &clock);
  waitForSeconds(true); // no publication or application rendering during wait
  assert(std::equal(original.begin(), original.end(), display.getBufferPtr()));
  presenter.end();
  fakeJoinTasks();
  workerOnly = false;
}

static std::vector<std::pair<RefreshSource, bool>> refreshEvents;
static void recordRefresh(RefreshSource source, bool active) { refreshEvents.emplace_back(source, active); }
static void testRefreshScopes() {
  refreshSetHook(recordRefresh);
  {
    RefreshScope outer(RefreshSource::Weather);
    { RefreshScope nested(RefreshSource::Storage); }
  }
  refreshSetHook(nullptr);
  assert(refreshEvents.size() == 4);
  assert(refreshEvents[0] == std::make_pair(RefreshSource::Weather, true));
  assert(refreshEvents[1] == std::make_pair(RefreshSource::Storage, true));
  assert(refreshEvents[2] == std::make_pair(RefreshSource::Storage, false));
  assert(refreshEvents[3] == std::make_pair(RefreshSource::Weather, false));
}

static void testWeatherCarousel() {
  WeatherCarousel page;
  page.update(0, 5, 1, true);
  assert(page.first() == 0 && page.shown() == 2);
  assert(!page.update(4999, 5, 1, true));
  assert(page.update(5000, 5, 1, true));
  assert(page.first() == 2 && page.shown() == 2);
  page.update(10000, 5, 1, true);
  assert(page.first() == 4 && page.shown() == 1);
  page.update(15000, 5, 1, true);
  assert(page.first() == 0 && page.shown() == 2);
  page.update(20000, 5, 1, true);
  page.update(21000, 5, 2, true); // reorder with unchanged count resets the pair
  assert(page.first() == 0);
  assert(!page.update(25999, 5, 2, true));
  page.update(26000, 5, 2, true);
  assert(page.first() == 2);
  page.update(27000, 5, 2, false);
  page.update(90000, 5, 2, false);
  page.update(90001, 5, 2, true); // returning to overview gives the first pair five seconds
  assert(page.first() == 0);
  assert(!page.update(95000, 5, 2, true));
  page.update(95001, 5, 2, true);
  assert(page.first() == 2);
  page.update(100001, 2, 3, true); // remove cities while a later page was active
  assert(page.first() == 0 && page.shown() == 2);
  assert(!page.update(200001, 2, 3, true));
  page.update(200002, 1, 4, true);
  assert(page.first() == 0 && page.shown() == 1);
  page.update(200003, 0, 5, true);
  assert(page.shown() == 0);
  page.update(UINT32_MAX - 100, 16, 6, true);
  assert(!page.update(4898, 16, 6, true));
  assert(page.update(4899, 16, 6, true)); // wrap-safe five-second interval
  assert(page.first() == 2);
  page.update(9899, 16, 6, true);
  assert(page.first() == 4);
  page.update(39899, 16, 6, true); // missed frames coalesce while preserving the cycle
  assert(page.first() == 0);
}

int main() {
  testLocalCoordinates();
  testSchedulingAndLayers();
  testExplicitDamageAndCapacity();
  testSpinnerGeometryAndVisibility();
  testRefreshScopes();
  testWeatherCarousel();
  for (const auto *rotation : {U8G2_R0, U8G2_R1, U8G2_R2, U8G2_R3}) testTransfers(rotation);
  testScreenSectionPlacement();
  testIndependentAnimation();
  testIndependentClock();
  puts("Region renderer: clipping, scheduling, layers, rotations, spinner frames, independent animation and clock ticking passed");
}
