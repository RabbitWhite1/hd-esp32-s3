// SPDX-License-Identifier: MIT
#pragma once
#include "Arduino.h"
constexpr int HSPI = 1, MSBFIRST = 1, SPI_MODE0 = 0;
void fakeSpiData(uint8_t command, const uint8_t *data, size_t length);
class SPISettings {
public:
  SPISettings(int, int, int) {}
};
class SPIClass {
  uint8_t command_ = 0;
public:
  explicit SPIClass(int) {}
  void begin(int, int, int, int) {}
  void end() {}
  void beginTransaction(SPISettings) {}
  void endTransaction() {}
  uint8_t transfer(uint8_t value) {
    if (fakePinStates[5] == LOW) command_ = value;
    return 0;
  }
  void transferBytes(uint8_t *data, uint8_t *, size_t length) {
    fakeSpiData(command_, data, length);
  }
};
