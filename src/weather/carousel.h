// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#pragma once
#include <stdint.h>

// Frontend paging state. It reads no backend data and never performs I/O.
class WeatherCarousel {
public:
  // Reset to the first pair after city edits or when returning to the overview.
  bool update(uint32_t nowMs, int cityCount, uint32_t revision, bool visible) {
    bool reset = cityCount != count_ || revision != revision_ || (visible && !visible_);
    count_ = cityCount;
    revision_ = revision;
    visible_ = visible;
    if (reset) {
      first_ = 0;
      lastChangeMs_ = nowMs;
      return true;
    }
    if (!visible || count_ <= 2) return false;
    uint32_t steps = (nowMs - lastChangeMs_) / 5000;
    if (!steps) return false;
    lastChangeMs_ += steps * 5000;
    int old = first_;
    first_ = ((first_ / 2 + steps) % ((count_ + 1) / 2)) * 2;
    return first_ != old;
  }
  int first() const { return first_; }
  int shown() const {
    int remaining = count_ - first_;
    return remaining > 2 ? 2 : (remaining > 0 ? remaining : 0);
  }
private:
  int first_ = 0, count_ = 0;
  uint32_t revision_ = 0, lastChangeMs_ = 0;
  bool visible_ = false;
};
