// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#pragma once

#include "region_renderer.h"
#include "clock_overlay.h"
#include "../bsp/ST7305_U8g2.h"
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

// The Arduino task renders application data and publishes pixels. The display
// task owns SPI and a separate U8g2 surface, animating copied rectangles and
// rendering the clock from copied offsets/zone names and the system UTC clock.
// It never calls application callbacks or reads network/SD/configuration state.
class DisplayPresenter {
public:
  explicit DisplayPresenter(ST7305_U8g2 &lcd) : lcd_(lcd) {}
  ~DisplayPresenter();
  DisplayPresenter(const DisplayPresenter &) = delete;
  DisplayPresenter &operator=(const DisplayPresenter &) = delete;
  bool begin();
  void end();
  bool ready() const { return task_ != nullptr; }
  // Arduino task only. Indicators are already centered/filtered by the renderer.
  void publish(const DrawRegion *damage, uint8_t damageCount,
               const DrawRegion *indicators, uint8_t indicatorCount,
               const ClockOverlay *clock = nullptr);

private:
  static constexpr uint32_t FRAME_MS = 250;
  static constexpr uint8_t MAX_DAMAGE = RegionRenderer::MAX_REGIONS * 3;
  struct Damage {
    DrawRegion regions[MAX_DAMAGE];
    uint8_t count = 0;
    void add(const DrawRegion &region);
  };
  static void taskEntry(void *self);
  void run();
  ST7305_U8g2 &lcd_;
  U8G2 surface_;
  uint8_t *snapshot_ = nullptr, *pixels_ = nullptr;
  SemaphoreHandle_t mutex_ = nullptr, stopped_ = nullptr;
  TaskHandle_t task_ = nullptr;
  Damage pending_;
  DrawRegion indicators_[RegionRenderer::MAX_REGIONS];
  uint8_t indicatorCount_ = 0;
  ClockOverlay clock_;
  bool clockChanged_ = false;
  bool stopRequested_ = false;
};
