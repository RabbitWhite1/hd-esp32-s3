// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#include "refresh.h"

static RefreshHook refreshHook = nullptr;

void refreshSetHook(RefreshHook hook) { refreshHook = hook; }
RefreshScope::RefreshScope(RefreshSource source) : source_(source) {
  if (refreshHook) refreshHook(source_, true);
}
RefreshScope::~RefreshScope() {
  if (refreshHook) refreshHook(source_, false);
}
