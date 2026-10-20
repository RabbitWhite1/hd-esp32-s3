// SPDX-License-Identifier: MIT
#pragma once
#include "FreeRTOS.h"
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>
struct FakeTask {
  std::thread thread;
  std::mutex mutex;
  std::condition_variable changed;
  uint32_t notifications = 0;
};
using TaskHandle_t = FakeTask *;
inline thread_local FakeTask *fakeCurrentTask = nullptr;
inline std::vector<FakeTask *> fakeTasks;
inline int xTaskCreatePinnedToCore(void (*fn)(void *), const char *, uint32_t,
                                   void *arg, int, TaskHandle_t *out, int) {
  auto *task = new FakeTask;
  fakeTasks.push_back(task);
  *out = task;
  task->thread = std::thread([=] { fakeCurrentTask = task; fn(arg); });
  return pdPASS;
}
inline void xTaskNotifyGive(TaskHandle_t task) {
  std::lock_guard<std::mutex> lock(task->mutex);
  ++task->notifications;
  task->changed.notify_one();
}
inline uint32_t ulTaskNotifyTake(int clear, TickType_t timeout) {
  auto *task = fakeCurrentTask;
  std::unique_lock<std::mutex> lock(task->mutex);
  if (timeout == portMAX_DELAY) task->changed.wait(lock, [&] { return task->notifications; });
  else task->changed.wait_for(lock, std::chrono::milliseconds(timeout), [&] { return task->notifications; });
  uint32_t result = task->notifications;
  if (clear) task->notifications = 0;
  else if (result) --task->notifications;
  return result;
}
inline void vTaskDelete(TaskHandle_t) {}
inline void fakeJoinTasks() {
  for (auto *task : fakeTasks) { task->thread.join(); delete task; }
  fakeTasks.clear();
}
