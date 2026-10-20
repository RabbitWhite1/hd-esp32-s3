// SPDX-License-Identifier: MIT
#pragma once
#include "FreeRTOS.h"
#include <chrono>
#include <condition_variable>
#include <mutex>
struct FakeSemaphore {
  std::mutex mutex;
  std::condition_variable changed;
  bool available = false;
};
using SemaphoreHandle_t = FakeSemaphore *;
inline SemaphoreHandle_t xSemaphoreCreateBinary() { return new FakeSemaphore; }
inline SemaphoreHandle_t xSemaphoreCreateMutex() {
  auto *sem = new FakeSemaphore;
  sem->available = true;
  return sem;
}
inline int xSemaphoreTake(SemaphoreHandle_t sem, TickType_t timeout) {
  std::unique_lock<std::mutex> lock(sem->mutex);
  if (timeout == portMAX_DELAY) sem->changed.wait(lock, [&] { return sem->available; });
  else if (!sem->changed.wait_for(lock, std::chrono::milliseconds(timeout), [&] { return sem->available; })) return pdFALSE;
  sem->available = false;
  return pdTRUE;
}
inline int xSemaphoreGive(SemaphoreHandle_t sem) {
  std::lock_guard<std::mutex> lock(sem->mutex);
  sem->available = true;
  sem->changed.notify_one();
  return pdTRUE;
}
inline void vSemaphoreDelete(SemaphoreHandle_t sem) { delete sem; }
