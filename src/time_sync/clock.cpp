// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang
#include "clock.h"
#include <stdio.h>

bool timeFormatClock(const ClockSnapshot &clock, time_t now, char *buf, size_t len) {
  if (!clock.valid || now < 1700000000) return false;
  time_t primary = now + clock.primaryOffset, secondary = now + clock.secondaryOffset;
  struct tm pt, st;
  if (!gmtime_r(&primary, &pt) || !gmtime_r(&secondary, &st)) return false;
  char date[20], primaryTime[9], secondaryTime[9];
  strftime(date, sizeof(date), "%a %b %e", &pt);
  strftime(primaryTime, sizeof(primaryTime), "%H:%M:%S", &pt);
  strftime(secondaryTime, sizeof(secondaryTime), "%H:%M:%S", &st);
  snprintf(buf, len, "%s %s %s  (%s %s)", date, primaryTime,
           clock.primaryZone, secondaryTime, clock.secondaryZone);
  return true;
}
