// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#include "display_presenter.h"
#include <esp_heap_caps.h>
#include <algorithm>
#include <cstring>
#include <sys/time.h>

namespace {
bool overlaps(const DrawRegion &a, const DrawRegion &b) {
  return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}
DrawRegion unite(const DrawRegion &a, const DrawRegion &b) {
  int x = std::min(a.x, b.x), y = std::min(a.y, b.y);
  return {(int16_t)x, (int16_t)y, (int16_t)(std::max(a.x+a.w, b.x+b.w)-x),
          (int16_t)(std::max(a.y+a.h, b.y+b.h)-y)};
}
uint8_t *allocatePixels(size_t size) {
  auto *pixels = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!pixels) pixels = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_8BIT);
  return pixels;
}
}

void DisplayPresenter::Damage::add(const DrawRegion &region) {
  if (region.w <= 0 || region.h <= 0) return;
  DrawRegion merged = region;
  for (uint8_t i = 0; i < count;) {
    if (overlaps(merged, regions[i])) {
      merged = unite(merged, regions[i]);
      regions[i] = regions[--count];
      i = 0;
    } else ++i;
  }
  if (count == MAX_DAMAGE) {
    for (uint8_t i = 0; i < count; ++i) merged = unite(merged, regions[i]);
    count = 0;
  }
  regions[count++] = merged;
}

DisplayPresenter::~DisplayPresenter() { end(); }

bool DisplayPresenter::begin() {
  if (ready()) return true;
  if (!lcd_.getU8g2()->getBufferPtr()) return false;
  mutex_ = xSemaphoreCreateMutex();
  stopped_ = xSemaphoreCreateBinary();
  snapshot_ = allocatePixels(lcd_.bufferSize());
  pixels_ = allocatePixels(lcd_.bufferSize());
  if (!mutex_ || !stopped_ || !snapshot_ || !pixels_) { end(); return false; }
  std::memcpy(snapshot_, lcd_.getU8g2()->getBufferPtr(), lcd_.bufferSize());
  lcd_.setupSurface(surface_, pixels_);
  stopRequested_ = false;
  if (xTaskCreatePinnedToCore(taskEntry, "display", 4096, this, 1, &task_, 0) != pdPASS) {
    task_ = nullptr;
    end();
    return false;
  }
  return true;
}

void DisplayPresenter::end() {
  if (task_) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    stopRequested_ = true;
    xSemaphoreGive(mutex_);
    xTaskNotifyGive(task_);
    xSemaphoreTake(stopped_, portMAX_DELAY);
    task_ = nullptr;
  }
  if (mutex_) { vSemaphoreDelete(mutex_); mutex_ = nullptr; }
  if (stopped_) { vSemaphoreDelete(stopped_); stopped_ = nullptr; }
  heap_caps_free(snapshot_); snapshot_ = nullptr;
  heap_caps_free(pixels_); pixels_ = nullptr;
  pending_.count = indicatorCount_ = 0;
  clock_ = {};
  clockChanged_ = false;
}

void DisplayPresenter::publish(const DrawRegion *damage, uint8_t damageCount,
                               const DrawRegion *indicators, uint8_t indicatorCount,
                               const ClockOverlay *clock) {
  if (!ready()) return;
  indicatorCount = std::min(indicatorCount, RegionRenderer::MAX_REGIONS);
  xSemaphoreTake(mutex_, portMAX_DELAY);
  bool changed = indicatorCount != indicatorCount_;
  if (!changed && indicatorCount)
    changed = std::memcmp(indicators_, indicators, indicatorCount * sizeof(DrawRegion)) != 0;
  if (damageCount) {
    std::memcpy(snapshot_, lcd_.getU8g2()->getBufferPtr(), lcd_.bufferSize());
    for (uint8_t i = 0; i < damageCount; ++i) pending_.add(damage[i]);
  }
  if (indicatorCount) std::memcpy(indicators_, indicators, indicatorCount * sizeof(DrawRegion));
  indicatorCount_ = indicatorCount;
  if (clock) { clock_ = *clock; clockChanged_ = true; }
  xSemaphoreGive(mutex_);
  if (changed || damageCount || clock) xTaskNotifyGive(task_);
}

void DisplayPresenter::taskEntry(void *self) {
  static_cast<DisplayPresenter *>(self)->run();
  vTaskDelete(nullptr);
}

void DisplayPresenter::run() {
  DrawRegion previous[RegionRenderer::MAX_REGIONS];
  uint8_t previousCount = 0;
  uint32_t animationStart = 0;
  TickType_t wait = portMAX_DELAY;
  time_t previousSecond = 0;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, wait);
    Damage damage;
    DrawRegion indicators[RegionRenderer::MAX_REGIONS];
    uint8_t count;
    ClockOverlay clock;
    bool clockChanged;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    if (stopRequested_) {
      xSemaphoreGive(mutex_);
      xSemaphoreGive(stopped_);
      return;
    }
    damage = pending_;
    pending_.count = 0;
    count = indicatorCount_;
    clock = clock_;
    clockChanged = clockChanged_;
    clockChanged_ = false;
    if (count) std::memcpy(indicators, indicators_, count * sizeof(DrawRegion));
    // Always start from the unmodified snapshot, restoring old spinner pixels.
    std::memcpy(pixels_, snapshot_, lcd_.bufferSize());
    xSemaphoreGive(mutex_);

    uint32_t now = millis();
    struct timeval utc;
    gettimeofday(&utc, nullptr);
    bool hasClock = clock.region.w > 0 && clock.region.h > 0;
    if (hasClock) {
      drawClockOverlay(surface_, clock, utc.tv_sec);
      // A snapshot can contain an older main-loop clock even when this second
      // is unchanged, so always compose it; transfer only if pixels may differ.
      if (utc.tv_sec != previousSecond || damage.count || clockChanged) damage.add(clock.region);
      previousSecond = utc.tv_sec;
    }
    if (!previousCount && count) animationStart = now;
    uint8_t frame = ((now - animationStart) / FRAME_MS) % 4;
    for (uint8_t i = 0; i < previousCount; ++i) damage.add(previous[i]);
    for (uint8_t i = 0; i < count; ++i) {
      damage.add(indicators[i]);
      drawRegion(surface_, indicators[i], [frame](RegionCanvas &canvas) {
        drawRefreshSpinner(canvas, frame);
      });
    }
    // Only this task touches SPI after begin(). The Arduino task can fetch or
    // read SD while these small transfers run, without holding this mutex.
    for (uint8_t i = 0; i < damage.count; ++i) {
      const DrawRegion &r = damage.regions[i];
      lcd_.updateRegion(surface_, r.x, r.y, r.w, r.h);
    }
    previousCount = count;
    if (count) std::memcpy(previous, indicators, count * sizeof(DrawRegion));
    uint32_t delayMs = hasClock ? (1000000 - utc.tv_usec + 999) / 1000 : UINT32_MAX;
    if (count) delayMs = std::min(delayMs, FRAME_MS);
    wait = delayMs == UINT32_MAX ? portMAX_DELAY : std::max<TickType_t>(1, pdMS_TO_TICKS(delayMs));
  }
}
