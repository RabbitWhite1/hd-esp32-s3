// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang
#include "clock_overlay.h"
#include <algorithm>
#include <cstdio>

void drawClockOverlay(U8G2 &surface, const ClockOverlay &clock, time_t now) {
  const DrawRegion &r = clock.region;
  if (r.w <= 0 || r.h <= 0) return;
  char text[80];
  if (!timeFormatClock(clock.clock, now, text, sizeof(text)))
    snprintf(text, sizeof(text), "Syncing time...");
  // Divide at layer edges. Each resulting cell is either wholly covered or
  // wholly visible, including when a popup covers only part of the clock.
  int xs[2 + 2 * RegionRenderer::MAX_REGIONS], ys[2 + 2 * RegionRenderer::MAX_REGIONS];
  int nx = 2, ny = 2;
  xs[0] = r.x; xs[1] = r.x + r.w;
  ys[0] = r.y; ys[1] = r.y + r.h;
  const int count = std::min(clock.occluderCount, RegionRenderer::MAX_REGIONS);
  for (int i = 0; i < count; ++i) {
    const auto &o = clock.occluders[i];
    xs[nx++] = std::max<int>(r.x, std::min<int>(r.x + r.w, o.x));
    xs[nx++] = std::max<int>(r.x, std::min<int>(r.x + r.w, o.x + o.w));
    ys[ny++] = std::max<int>(r.y, std::min<int>(r.y + r.h, o.y));
    ys[ny++] = std::max<int>(r.y, std::min<int>(r.y + r.h, o.y + o.h));
  }
  std::sort(xs, xs + nx); std::sort(ys, ys + ny);
  nx = std::unique(xs, xs + nx) - xs;
  ny = std::unique(ys, ys + ny) - ys;
  for (int y = 0; y < ny - 1; ++y) for (int x = 0; x < nx - 1; ++x) {
    bool covered = false;
    for (int i = 0; i < count; ++i) {
      const auto &o = clock.occluders[i];
      if (xs[x] >= o.x && xs[x] < o.x + o.w && ys[y] >= o.y && ys[y] < o.y + o.h) {
        covered = true; break;
      }
    }
    if (covered) continue;
    drawRegion(surface, {(int16_t)xs[x], (int16_t)ys[y],
                         (int16_t)(xs[x+1]-xs[x]), (int16_t)(ys[y+1]-ys[y])}, [&](RegionCanvas &) {
      drawRegion(surface, r, [&](RegionCanvas &canvas) {
        canvas.setFont(u8g2_font_6x13_tf);
        canvas.drawStr(0, 24, text);
      });
    }, false);
  }
}
