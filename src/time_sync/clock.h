// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <time.h>

// Immutable settings for independent clock rendering. Capture on the Arduino
// task; formatting uses only gmtime_r(), never the process-wide TZ environment.
struct ClockSnapshot {
  bool valid = false;
  int32_t primaryOffset = 0, secondaryOffset = 0;
  char primaryZone[8] = {}, secondaryZone[8] = {};
};
bool timeFormatClock(const ClockSnapshot &clock, time_t now, char *buf, size_t len);
