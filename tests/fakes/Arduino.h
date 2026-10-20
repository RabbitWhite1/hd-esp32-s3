// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
using std::min;
using std::max;
constexpr int LOW = 0, HIGH = 1, OUTPUT = 1;
inline int fakePinStates[64] = {};
inline void digitalWrite(int pin, int value) { fakePinStates[pin] = value; }
inline void pinMode(int, int) {}
inline void delay(unsigned long) {}
