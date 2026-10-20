// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang
#pragma once
#include "region_renderer.h"
#include "../time_sync/clock.h"

struct ClockOverlay {
  DrawRegion region = {0, 0, 0, 0};
  ClockSnapshot clock;
  DrawRegion occluders[RegionRenderer::MAX_REGIONS];
  uint8_t occluderCount = 0;
};
// Draw only uncovered parts, preserving copied popup pixels above the clock.
void drawClockOverlay(U8G2 &surface, const ClockOverlay &clock, time_t now);
