// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <chrono>
using std::min;
using std::max;
constexpr int LOW = 0, HIGH = 1, OUTPUT = 1;
inline int fakePinStates[64] = {};
inline void digitalWrite(int pin, int value) { fakePinStates[pin] = value; }
inline void pinMode(int, int) {}
inline void delay(unsigned long) {}
inline uint32_t millis() {
  static const auto start = std::chrono::steady_clock::now();
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}
