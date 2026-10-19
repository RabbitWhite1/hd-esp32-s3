// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#include "http_body.h"
#include "../logging/logging.h"

class BoundedBody final : public Stream {
 public:
  BoundedBody(String &body, size_t limit) : body(body), limit(limit), started(millis()) {}

  size_t write(const uint8_t *data, size_t size) override {
    // HTTPClient retries short writes. Latch failure so its retry cannot turn a
    // rejected block into a successful truncated document.
    if (failed || millis() - started >= 15000 || size > limit - body.length() ||
        !body.concat(reinterpret_cast<const char *>(data), size)) {
      failed = true;
      setWriteError();
      return 0;
    }
    // Unlike HTTPClient's delay(0), this also gives the idle task CPU time.
    delay(1);
    return size;
  }
  size_t write(uint8_t b) override { return write(&b, 1); }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
  bool failed = false;

 private:
  String &body;
  size_t limit;
  unsigned long started;
};

bool httpReadBody(HTTPClient &http, String &body, size_t maxBytes) {
  body = "";
  int expected = http.getSize();
  if (expected > 0 && (size_t)expected > maxBytes) {
    logWarn("HTTP body exceeds limit (%d > %u)", expected, (unsigned)maxBytes);
    http.end();
    return false;
  }
  // Reserve once, including for chunked/unknown-length bodies. Avoid repeated
  // reallocations while TLS has already consumed much of the internal heap.
  size_t capacity = expected >= 0 ? (size_t)expected : maxBytes;
  if (!body.reserve(capacity)) {
    logWarn("HTTP body allocation failed (%u bytes)", (unsigned)capacity);
    http.end();
    return false;
  }
  BoundedBody sink(body, maxBytes);
  int received = http.writeToStream(&sink);
  bool ok = received >= 0 && !sink.failed &&
            (expected < 0 || received == expected) && (size_t)received == body.length();
  if (!ok) {
    logWarn("HTTP body incomplete or over limit (read %d, limit %u)",
            received, (unsigned)maxBytes);
    body = "";
  }
  http.end();  // release the TLS session before JSON parsing/another fetch
  return ok;
}
