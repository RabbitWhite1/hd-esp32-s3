// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#include "../refresh/refresh.h"
#include "sensors.h"
#include "../bsp/i2c_equipment.h"  // Shtc3Port
#include "../logging/logging.h"

static Shtc3Port *shtc3 = nullptr;
static bool present = false;

void sensorsBegin(I2cMasterBus &bus) {
  RefreshScope refreshing(RefreshSource::Sensors);
  shtc3 = new Shtc3Port(bus);
  present = (shtc3->Shtc3_GetShtc3Id() != 0x00);
  if (present) logInfo("SHTC3 found.");
  else logError("SHTC3 not found.");
}

bool sensorsPresent() {
  return present;
}

bool sensorsRead(float *temp, float *hum) {
  RefreshScope refreshing(RefreshSource::Sensors);
  if (!present || !shtc3) return false;
  if (shtc3->Shtc3_ReadTempHumi(temp, hum) == NO_ERROR) return true;
  logError("SHTC3 read failed");  // error reporting kept at the source
  return false;
}
