// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#pragma once
#include <Arduino.h>

// Loop-task only. Retains a credential-free operation name across warm resets;
// power loss/brownout may erase RTC RAM. No SD writes or flash wear.
void diagnosticsBegin();
const char *diagnosticsResetReason();
const char *diagnosticsSetPhase(const char *phase);
String diagnosticsJson();  // extra JSON members, including their leading comma

class DiagnosticPhase {
 public:
  explicit DiagnosticPhase(const char *phase) : previous(diagnosticsSetPhase(phase)) {}
  ~DiagnosticPhase() { diagnosticsSetPhase(previous); }
  DiagnosticPhase(const DiagnosticPhase &) = delete;
  DiagnosticPhase &operator=(const DiagnosticPhase &) = delete;

 private:
  const char *previous;  // phase names must be string literals
};
