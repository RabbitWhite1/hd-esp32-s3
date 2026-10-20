// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#pragma once

// Backend operation notifications. Hooks run synchronously on the Arduino task;
// they may publish display metadata but must not call application drawing/data
// callbacks or recursively service web requests while a backend is changing state.
enum class RefreshSource { Weather, Claude, Codex, Document, Todo, Sensors, Battery, Storage, Wifi, Time, Assets };
using RefreshHook = void (*)(RefreshSource source, bool active);
void refreshSetHook(RefreshHook hook);

class RefreshScope {
public:
  explicit RefreshScope(RefreshSource source);
  ~RefreshScope();
  RefreshScope(const RefreshScope &) = delete;
  RefreshScope &operator=(const RefreshScope &) = delete;
private:
  RefreshSource source_;
};
