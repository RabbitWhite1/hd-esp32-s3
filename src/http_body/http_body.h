// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#pragma once
#include <Arduino.h>
#include <HTTPClient.h>

// HTTPClient decodes chunked transfer framing before writing to the bounded
// sink. Returns false for oversize, incomplete, timed-out or allocation-failed
// responses, and clears body so callers never parse a partial document.
bool httpReadBody(HTTPClient &http, String &body, size_t maxBytes);
