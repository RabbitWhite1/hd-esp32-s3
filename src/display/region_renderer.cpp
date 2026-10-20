// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#include "region_renderer.h"
#include <algorithm>
#include <cmath>
#include <utility>

namespace {
DrawRegion intersection(const DrawRegion &a, const DrawRegion &b) {
  int x = std::max<int>(a.x, b.x), y = std::max<int>(a.y, b.y);
  int right = std::min(a.x + a.w, b.x + b.w);
  int bottom = std::min(a.y + a.h, b.y + b.h);
  return {(int16_t)x, (int16_t)y, (int16_t)std::max(0, right - x),
          (int16_t)std::max(0, bottom - y)};
}

bool overlaps(const DrawRegion &a, const DrawRegion &b) {
  return a.x < b.x + b.w && b.x < a.x + a.w &&
         a.y < b.y + b.h && b.y < a.y + a.h;
}

DrawRegion unite(const DrawRegion &a, const DrawRegion &b) {
  int x = std::min(a.x, b.x), y = std::min(a.y, b.y);
  return {(int16_t)x, (int16_t)y,
          (int16_t)(std::max(a.x + a.w, b.x + b.w) - x),
          (int16_t)(std::max(a.y + a.h, b.y + b.h) - y)};
}
}

void drawRegion(U8G2 &display, const DrawRegion &region, const RegionDraw &draw,
                bool clear) {
  if (!draw || region.w <= 0 || region.h <= 0) return;
  u8g2_t *state = display.getU8g2();
  const auto x0 = state->clip_x0, y0 = state->clip_y0;
  const auto x1 = state->clip_x1, y1 = state->clip_y1;
  DrawRegion clipped = intersection(region, {0, 0, (int16_t)display.getDisplayWidth(),
                                                 (int16_t)display.getDisplayHeight()});
  // MaxClipWindow uses an unsigned sentinel; avoid narrowing it to int16_t.
  int left = std::max<int>(clipped.x, x0), top = std::max<int>(clipped.y, y0);
  int right = std::min<int>(clipped.x + clipped.w, x1);
  int bottom = std::min<int>(clipped.y + clipped.h, y1);
  if (left >= right || top >= bottom) return;

  const uint8_t color = display.getDrawColor();
  const uint8_t *font = state->font;
  display.setClipWindow(left, top, right, bottom);
  if (clear) {
    display.setDrawColor(0);
    display.drawBox(left, top, right - left, bottom - top);
  }
  display.setDrawColor(1);
  RegionCanvas canvas(display, region);
  draw(canvas);
  display.setDrawColor(color);
  if (font) display.setFont(font);
  else state->font = nullptr;
  display.setClipWindow(x0, y0, x1, y1);
}

void RegionCanvas::drawRegion(const DrawRegion &region, const RegionDraw &draw, bool clear) {
  ::drawRegion(display_, {(int16_t)px(region.x), (int16_t)py(region.y), region.w, region.h},
               draw, clear);
}

RegionRenderer::RegionRenderer(U8G2 &display, RegionFlush flush)
    : display_(display), flush_(std::move(flush)) {}

bool RegionRenderer::add(const DrawRegion &region, float fps, RegionDraw draw,
                         RegionVisible visible, bool refreshIndicator) {
  if (count_ == MAX_REGIONS || !draw || region.w <= 0 || region.h <= 0 ||
      !std::isfinite(fps) || fps < 0 || fps > 1000) return false;
  double interval = fps > 0 ? std::ceil(1000.0 / fps) : 0;
  // Keep intervals within half the millis() range for wrap-safe scheduling.
  if (interval > INT32_MAX) return false;
  Entry &entry = entries_[count_++];
  entry.region = region;
  entry.intervalMs = (uint32_t)interval;
  entry.draw = std::move(draw);
  entry.visible = std::move(visible);
  entry.refreshIndicator = refreshIndicator;
  invalid_ = true;
  return true;
}

void drawRefreshSpinner(RegionCanvas &canvas, uint8_t frame) {
  const int x = 2, y = 2, w = canvas.width() - 4, h = canvas.height() - 4;
  if (w < 2 || h < 2) return;
  frame %= 4;
  canvas.drawBox(x, frame < 2 ? y : y + h - 2, w, 2);
  canvas.drawBox(frame == 0 || frame == 3 ? x : x + w - 2, y, 2, h);
}

void RegionRenderer::setRefreshing(const DrawRegion &region, bool active) {
  if (region.w <= 0 || region.h <= 0) return;
  for (uint8_t i = 0; i < count_; ++i) {
    Entry &entry = entries_[i];
    const DrawRegion &r = entry.region;
    if (!entry.refreshIndicator || r.x < region.x || r.y < region.y ||
        r.x + r.w > region.x + region.w || r.y + r.h > region.y + region.h) continue;
    if (active) {
      if (entry.refreshDepth < UINT16_MAX) ++entry.refreshDepth;
    } else if (entry.refreshDepth) --entry.refreshDepth;
  }
}

uint8_t RegionRenderer::refreshIndicators(DrawRegion *out, uint8_t capacity) const {
  uint8_t count = 0;
  for (uint8_t i = 0; i < count_ && count < capacity; ++i) {
    const Entry &entry = entries_[i];
    if (!entry.shown || !entry.refreshDepth) continue;
    int side = std::min<int>(16, std::min(entry.region.w, entry.region.h));
    if (side < 6) continue;
    DrawRegion spinner = {(int16_t)(entry.region.x + (entry.region.w - side) / 2),
                          (int16_t)(entry.region.y + (entry.region.h - side) / 2),
                          (int16_t)side, (int16_t)side};
    // A popup above this entry must also obscure its loading indicator. Hide an
    // indicator when any part of its square falls under a later visible layer.
    bool covered = false;
    for (uint8_t j = i + 1; j < count_; ++j)
      if (entries_[j].shown && overlaps(spinner, entries_[j].region)) { covered = true; break; }
    if (!covered) out[count++] = spinner;
  }
  return count;
}

uint8_t RegionRenderer::occluders(const DrawRegion &region, DrawRegion *out, uint8_t capacity) const {
  bool found = false;
  uint8_t count = 0;
  for (uint8_t i = 0; i < count_; ++i) {
    const auto &entry = entries_[i];
    const auto &r = entry.region;
    if (!found && r.x == region.x && r.y == region.y && r.w == region.w && r.h == region.h) {
      found = true;
      continue;
    }
    if (found && entry.shown && overlaps(region, r) && count < capacity) out[count++] = r;
  }
  return count;
}

void RegionRenderer::invalidate() { invalid_ = true; }

void RegionRenderer::invalidate(const DrawRegion &region) {
  DrawRegion clipped = intersection(region, {0, 0, (int16_t)display_.getDisplayWidth(),
                                                  (int16_t)display_.getDisplayHeight()});
  if (clipped.w && clipped.h)
    pending_ = pending_.w ? unite(pending_, clipped) : clipped;
}

void RegionRenderer::update(uint32_t nowMs) {
  DrawRegion damage[MAX_REGIONS];
  uint8_t damageCount = 0;
  for (uint8_t i = 0; i < count_; ++i) {
    Entry &entry = entries_[i];
    bool shown = !entry.visible || entry.visible();
    if (shown != entry.shown) invalid_ = true;
    entry.shown = shown;
  }
  const DrawRegion screen = {0, 0, (int16_t)display_.getDisplayWidth(),
                                   (int16_t)display_.getDisplayHeight()};
  const bool full = invalid_;
  invalid_ = false;
  if (!full && pending_.w) damage[damageCount++] = pending_;
  pending_ = {0, 0, 0, 0};
  for (uint8_t i = 0; i < count_; ++i) {
    Entry &entry = entries_[i];
    if (!entry.shown) continue;
    if (!full && (!entry.intervalMs || nowMs - entry.lastDrawMs < entry.intervalMs)) continue;
    entry.lastDrawMs = nowMs;
    if (full) continue;
    DrawRegion rect = intersection(entry.region, screen);
    if (!rect.w || !rect.h) continue;
    // Merge overlapping damage, restarting after a merge because the union may
    // now overlap an earlier rectangle. Each damaged pixel is composed once.
    for (uint8_t j = 0; j < damageCount;) {
      if (overlaps(rect, damage[j])) {
        rect = unite(rect, damage[j]);
        damage[j] = damage[--damageCount];
        j = 0;
      } else ++j;
    }
    if (damageCount == MAX_REGIONS) {
      // A pending explicit update plus disjoint scheduled regions can exceed
      // the list capacity. Coalesce them instead of allocating during a frame.
      for (uint8_t j = 0; j < damageCount; ++j) rect = unite(rect, damage[j]);
      damageCount = 0;
    }
    damage[damageCount++] = rect;
  }
  if (full) {
    damage[0] = screen;
    damageCount = 1;
  }
  // Compose ALL damage before transferring. Panel address alignment can expand
  // a transfer into a neighboring region, whose pixels must already be final.
  for (uint8_t d = 0; d < damageCount; ++d) {
    drawRegion(display_, damage[d], [&](RegionCanvas &) {
      for (uint8_t i = 0; i < count_; ++i) {
        const Entry &entry = entries_[i];
        if (entry.shown && overlaps(entry.region, damage[d]))
          drawRegion(display_, entry.region, entry.draw, false);
      }
    });
  }
  if (flush_)
    for (uint8_t d = 0; d < damageCount; ++d) flush_(damage[d]);
}
