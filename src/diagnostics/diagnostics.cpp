// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#include "diagnostics.h"
#include "../logging/logging.h"
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

struct Breadcrumb {
  uint32_t magic;
  uint32_t bootCount;
  char phase[40];
  uint32_t startedMs;
};
static RTC_NOINIT_ATTR Breadcrumb retained;
static Breadcrumb previousBoot;
static bool previousValid = false;
static const uint32_t MAGIC = 0x48444431;
static const char *currentPhase = "boot";
static const uint32_t INTERNAL = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;

const char *diagnosticsResetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_EXT: return "external reset";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "SDIO reset";
    default: return "other/unknown";
  }
}

const char *diagnosticsSetPhase(const char *phase) {
  const char *old = currentPhase;
  currentPhase = phase;
  // No credentials/URLs are passed here, only fixed operation names.
  snprintf(retained.phase, sizeof(retained.phase), "%s", phase);
  retained.startedMs = millis();
  return old;
}

void diagnosticsBegin() {
  esp_reset_reason_t reason = esp_reset_reason();
  // Only trust retention after warm resets. A brownout may corrupt RTC memory.
  previousValid = reason != ESP_RST_POWERON && reason != ESP_RST_BROWNOUT &&
                  retained.magic == MAGIC &&
                  memchr(retained.phase, '\0', sizeof(retained.phase));
  if (previousValid) previousBoot = retained;
  retained = {};
  retained.magic = MAGIC;
  retained.bootCount = previousValid ? previousBoot.bootCount + 1 : 1;
  diagnosticsSetPhase("setup");
  logInfo("PSRAM: %u bytes, %u free", (unsigned)ESP.getPsramSize(),
          (unsigned)ESP.getFreePsram());
  if (ESP.getPsramSize() == 0)
    logError("PSRAM missing: this N16R8 board requires PSRAM=opi (OPI), not QSPI");
  logInfo("Reset: %s (%d); boot %u", diagnosticsResetReason(), (int)reason,
          (unsigned)retained.bootCount);
  if (previousValid)
    logWarn("Previous boot last operation: %s (started at %u ms)",
            previousBoot.phase, (unsigned)previousBoot.startedMs);
}

String diagnosticsJson() {
  String j;
  j.reserve(384);
  j += ",\"refresh_mode\":\"sequential\",\"boot_count\":";
  j += String(retained.bootCount);
  j += ",\"previous_operation\":";
  if (previousValid) {
    // Only literal phase names enter the breadcrumb (no JSON special chars).
    j += '"';
    j += previousBoot.phase;
    j += '"';
  } else j += "null";
  j += ",\"previous_operation_started_ms\":";
  j += previousValid ? String(previousBoot.startedMs) : String("null");
  j += ",\"internal_heap_free\":";
  j += String(heap_caps_get_free_size(INTERNAL));
  j += ",\"internal_heap_min_free\":";
  j += String(heap_caps_get_minimum_free_size(INTERNAL));
  j += ",\"internal_heap_largest_block\":";
  j += String(heap_caps_get_largest_free_block(INTERNAL));
  j += ",\"loop_stack_min_free\":";
  j += String((unsigned)uxTaskGetStackHighWaterMark(nullptr));
  j += ",\"psram_size\":";
  j += String(ESP.getPsramSize());
  j += ",\"psram_free\":";
  j += String(ESP.getFreePsram());
  return j;
}
