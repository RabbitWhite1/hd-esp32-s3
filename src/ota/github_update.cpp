// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#include "../refresh/refresh.h"
#include "github_update.h"
#include "ota.h"
#include "../wifi_net/wifi_net.h"
#include "../config/config.h"
#include "../sdcard/sdcard.h"  // the release list is cached on the card across reboots
#include "../logging/logging.h"
#include "../diagnostics/diagnostics.h"
#include "../http_body/http_body.h"
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Update.h>
#include <mbedtls/sha256.h>

static const char *GH_REPO_KEY = "gh_repo";
static const char *GH_TOKEN_KEY = "gh_token";
static const char *GH_REPO_DEFAULT = "RabbitWhite1/hd-esp32-s3";
static const char *BIN_NAME = "hd-esp32-s3.ino.bin";

// Newest-first, so this is the most recent N. GitHub allows per_page up to
// 100; 64 keeps the dropdown and the filtered parse bounded while going far
// enough back that an older build is still reachable.
static const int MAX_RELEASES = 64;
static const int MAX_DOWNLOAD_ATTEMPTS = 8;
static const unsigned long DOWNLOAD_IDLE_MS = 8000;
struct Release {
  String tag;
  uint32_t binId = 0;   // asset ids, not URLs: the asset endpoint is the one path
  uint32_t shaId = 0;   // that works for public and private repos alike
  uint32_t binSize = 0;
};
static Release rels[MAX_RELEASES];
static int relCount = 0;
static time_t listedAt = 0;
static unsigned long listedMs = 0;  // millis(), so staleness works before NTP lands
static String lastError = "";

// The list is mirrored to the card so a reboot -- or a boot with no network --
// still renders a usable firmware picker instead of an empty dropdown, and so a
// page load does not have to spend a GitHub API call (capped at 60/hour
// unauthenticated) just to redraw what we already knew.
//
// Line 1 is "<repo>\t<listedAt>"; every later line is "tag\tbinId\tshaId\tbinSize".
// The repo is recorded because a cache listed from a different repo must not be
// shown for this one -- gh_repo is editable in the config.
static const char *CACHE_FILE = "releases.tsv";

static String repoName();  // defined below; the cache is keyed by it

static void saveCache() {
  String out = repoName() + "\t" + String((long)listedAt) + "\n";
  for (int i = 0; i < relCount; i++) {
    out += rels[i].tag;
    out += '\t';
    out += String(rels[i].binId);
    out += '\t';
    out += String(rels[i].shaId);
    out += '\t';
    out += String(rels[i].binSize);
    out += '\n';
  }
  if (!sdWriteText(CACHE_FILE, out)) logWarn("Release cache: write failed (SD card?)");
}

// Split off the next tab-delimited field, advancing `from`. Returns false at the
// end of the line, so a short/corrupt row is dropped rather than half-parsed.
static bool nextField(const String &s, int lineEnd, int &from, String &out) {
  if (from < 0 || from >= lineEnd) return false;
  int tab = s.indexOf('\t', from);
  int end = (tab < 0 || tab > lineEnd) ? lineEnd : tab;
  out = s.substring(from, end);
  from = (end == lineEnd) ? lineEnd : end + 1;
  return out.length() > 0;
}

void ghLoadCache() {
  RefreshScope refreshing(RefreshSource::Storage);
  if (relCount > 0) return;  // a live listing always wins over the card
  String data = sdReadText(CACHE_FILE);
  if (data.length() == 0) return;

  int nl = data.indexOf('\n');
  if (nl < 0) return;
  int p = 0;
  String repo, when;
  if (!nextField(data, nl, p, repo) || !nextField(data, nl, p, when)) return;
  if (repo != repoName()) {
    logInfo("Release cache is for %s, not %s -- ignoring", repo.c_str(), repoName().c_str());
    return;
  }
  listedAt = (time_t)when.toInt();

  int start = nl + 1;
  while (start < (int)data.length() && relCount < MAX_RELEASES) {
    int end = data.indexOf('\n', start);
    if (end < 0) end = data.length();
    int f = start;
    String tag, bin, sha, size;
    if (nextField(data, end, f, tag) && nextField(data, end, f, bin) &&
        nextField(data, end, f, sha) && nextField(data, end, f, size)) {
      Release r;
      r.tag = tag;
      r.binId = (uint32_t)bin.toInt();
      r.shaId = (uint32_t)sha.toInt();
      r.binSize = (uint32_t)size.toInt();
      if (r.binId) rels[relCount++] = r;
    }
    start = end + 1;
  }
  // listedMs is deliberately left at 0: millis() restarted at this boot, so the
  // cache counts as stale and the first page load re-lists. The point of the
  // cache is having something to draw meanwhile, not skipping the refresh.
  if (relCount) logInfo("Release cache: %d release(s) restored from SD", relCount);
}

static String repoName() {
  String r = configGet(GH_REPO_KEY);
  r.trim();
  return r.length() ? r : String(GH_REPO_DEFAULT);
}

const char *ghRepo() {
  static String r;
  r = repoName();
  return r.c_str();
}
int ghCount() {
  return relCount;
}
const char *ghTag(int i) {
  return (i >= 0 && i < relCount) ? rels[i].tag.c_str() : "";
}
uint32_t ghSize(int i) {
  return (i >= 0 && i < relCount) ? rels[i].binSize : 0;
}
time_t ghListedAt() {
  return listedAt;
}
const char *ghError() {
  return lastError.c_str();
}

// GitHub rejects requests without a User-Agent and wants the versioned Accept.
// The token is optional: a public repo serves both the listing and the assets
// anonymously, so it is attached only when one is configured.
static void addGhHeaders(HTTPClient &http, const char *accept) {
  http.addHeader("Accept", accept);
  http.addHeader("X-GitHub-Api-Version", "2022-11-28");
  http.setUserAgent("hd-esp32-s3");
  String tok = configGet(GH_TOKEN_KEY);
  tok.trim();
  if (tok.length()) http.addHeader("Authorization", String("Bearer ") + tok);
}

// HTTPClient exposes its raw socket through getStream(); its own chunk decoder
// is only used by writeToStream(). This pull-style adapter removes HTTP/1.1 chunk
// framing while ArduinoJson reads, retaining partial framing across short gaps in
// the TLS stream and never buffering the response body.
class HttpChunkDecodingStream : public Stream {
 public:
  explicit HttpChunkDecodingStream(Stream &source) : source(source) {}

  int available() override {
    if (finished || failed) return 0;
    if (!remaining) {
      if (source.available() <= 0 || !prepareChunk()) return 0;
    }
    int n = source.available();
    if (remaining && n > (int)remaining) n = (int)remaining;
    return n;
  }

  int read() override {
    if (!prepareChunk()) {
      if (!finished && !failed) delay(1);  // keep a slow TLS packet gap watchdog-safe
      return -1;
    }
    int c = source.read();
    if (c < 0) {
      delay(1);  // Stream::readBytes retries until this adapter's timeout
      return -1;
    }
    if (--remaining == 0) {
      needCrlf = true;
      crlfRead = 0;
    }
    return c;
  }

  int peek() override {
    return prepareChunk() ? source.peek() : -1;
  }

  void flush() override {
    source.flush();
  }

  size_t write(uint8_t) override {
    return 0;  // read-only adapter
  }

  bool decodeFailed() const {
    return failed;
  }

  bool decodeFinished() const {
    return finished;
  }

 private:
  bool prepareChunk() {
    if (finished || failed) return false;
    if (remaining) return true;

    // Consume the CRLF after the previous chunk. Keep crlfRead when the socket
    // briefly has no byte so the next read resumes rather than losing framing.
    if (needCrlf) {
      static const char expected[] = {'\r', '\n'};
      while (crlfRead < 2) {
        int c = source.read();
        if (c < 0) return false;
        if (c != expected[crlfRead++]) {
          failed = true;
          return false;
        }
      }
      needCrlf = false;
      headerLen = 0;
    }

    // Read one hexadecimal chunk-size line. Extensions are legal and ignored.
    while (true) {
      int c = source.read();
      if (c < 0) return false;
      if (c == '\n') break;
      if (headerLen + 1 >= sizeof(header)) {
        failed = true;
        return false;
      }
      if (c != '\r') header[headerLen++] = (char)c;
    }
    header[headerLen] = '\0';
    char *end = nullptr;
    unsigned long size = strtoul(header, &end, 16);
    if (end == header || (*end && *end != ';')) {
      failed = true;
      return false;
    }
    headerLen = 0;
    if (size == 0) {
      finished = true;  // trailers are irrelevant once the JSON body is complete
      return false;
    }
    remaining = (size_t)size;
    return true;
  }

  Stream &source;
  size_t remaining = 0;
  char header[24];
  uint8_t headerLen = 0;
  uint8_t crlfRead = 0;
  bool needCrlf = false;
  bool finished = false;
  bool failed = false;
};

bool ghRefreshIfStale(unsigned long maxAgeSec) {
  bool fresh = listedMs && (millis() - listedMs < maxAgeSec * 1000UL);
  if (fresh && relCount > 0) return true;
  if (!wifiConnected()) return relCount > 0;  // offline: keep showing what we had
  ghRefresh();  // a failure leaves the previous list in place
  return relCount > 0;
}

bool ghRefresh() {
  RefreshScope refreshing(RefreshSource::Assets);
  DiagnosticPhase phase("GitHub listing");
  if (!wifiConnected()) {
    lastError = "Wi-Fi not connected";
    return false;
  }
  WiFiClientSecure client;
  client.setInsecure();  // the image is verified by SHA-256, not by the chain
  HTTPClient http;
  http.setTimeout(15000);
  String url = "https://api.github.com/repos/" + repoName() +
               "/releases?per_page=" + String(MAX_RELEASES);
  if (!http.begin(client, url)) {
    lastError = "connection failed";
    return false;
  }
  const char *responseHeaders[] = {"Transfer-Encoding"};
  http.collectHeaders(responseHeaders, 1);
  addGhHeaders(http, "application/vnd.github+json");
  int code = http.GET();
  if (code != 200) {
    lastError = "GitHub HTTP " + String(code) +
                (code == 404 ? " (private repo? set gh_token)" : "");
    logError("Release list failed: %s", lastError.c_str());
    http.end();
    return false;
  }

  // Release notes run to kilobytes each; a filter keeps only what is needed so
  // the listing parses in a few KB instead of the whole payload.
  JsonDocument filter;
  filter[0]["tag_name"] = true;
  filter[0]["assets"][0]["name"] = true;
  filter[0]["assets"][0]["id"] = true;
  filter[0]["assets"][0]["size"] = true;
  JsonDocument doc;
  bool chunked = http.header("Transfer-Encoding").equalsIgnoreCase("chunked");
  HttpChunkDecodingStream decoded(http.getStream());
  Stream &body = chunked ? static_cast<Stream &>(decoded)
                         : static_cast<Stream &>(http.getStream());
  body.setTimeout(15000);
  DeserializationError err = deserializeJson(doc, body, DeserializationOption::Filter(filter));
  http.end();
  if (err) {
    lastError = decoded.decodeFailed() ? "parse error: invalid HTTP chunks"
                                       : String("parse error: ") + err.c_str();
    return false;
  }

  listedMs = millis();  // stamp the attempt so a failing repo isn't retried per render
  relCount = 0;
  int published = doc.as<JsonArray>().size();
  String shaName = String(BIN_NAME) + ".sha256";
  for (JsonObject rel : doc.as<JsonArray>()) {
    if (relCount >= MAX_RELEASES) break;
    Release r;
    const char *t = rel["tag_name"];
    if (!t || !*t) continue;
    r.tag = t;
    for (JsonObject a : rel["assets"].as<JsonArray>()) {
      const char *n = a["name"];
      if (!n) continue;
      if (shaName == n) r.shaId = a["id"] | 0;
      else if (String(BIN_NAME) == n) {
        r.binId = a["id"] | 0;
        r.binSize = a["size"] | 0;
      }
    }
    if (r.binId) rels[relCount++] = r;  // a release with no image is not installable
  }
  listedAt = time(nullptr);
  listedMs = millis();
  if (relCount == 0) {
    // Distinguish "nothing published yet" from "published, but the CI asset is
    // missing" -- the fixes are entirely different (cut a tag vs. check the run).
    lastError = published ? (String("releases exist but none carries ") + BIN_NAME)
                          : String("no releases published yet (push a v* tag)");
    return false;
  }
  lastError = "";
  logInfo("Listed %d installable release(s) from %s", relCount, repoName().c_str());
  saveCache();  // survive a reboot, and a boot with no network
  return true;
}

// Where an asset's bytes actually live. The asset endpoint answers with a 302 to
// a signed storage URL, and that host rejects the request if the Authorization
// header follows it -- so the redirect is walked by hand and the second hop is
// made clean.
struct AssetSource {
  String url;
  bool needAuth = false;  // true only if GitHub served the bytes inline (no redirect)
};

// Resolve the asset to a URL, tearing this connection down before returning.
// Two live TLS sessions is enough to exhaust the heap on this part -- that shows
// up as a bare "connection refused" (-1) on the second one -- so the resolve step
// keeps its client in this scope and the download opens its own afterwards.
static bool resolveAsset(uint32_t id, AssetSource &src) {
  String api = "https://api.github.com/repos/" + repoName() + "/releases/assets/" + String(id);
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  if (!http.begin(client, api)) {
    lastError = "connection failed";
    return false;
  }
  addGhHeaders(http, "application/octet-stream");
  http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
  const char *loc[] = {"Location"};
  http.collectHeaders(loc, 1);
  int code = http.GET();
  bool ok = false;
  if (code == 200) {
    src.url = api;  // served inline; re-request it with the same headers
    src.needAuth = true;
    ok = true;
  } else if (code == 302 || code == 307) {
    src.url = http.header("Location");
    src.needAuth = false;
    ok = src.url.length() > 0;
    if (!ok) lastError = "redirect carried no Location";
  } else {
    lastError = "asset HTTP " + String(code);
  }
  http.end();
  return ok;
}

// Open the resolved URL for reading. The caller owns the client/http pair, so
// only one TLS session is ever live at a time.
static bool openAsset(const AssetSource &src, WiFiClientSecure &client, HTTPClient &http,
                      uint32_t offset = 0) {
  client.setInsecure();
  if (!http.begin(client, src.url)) {
    lastError = "connection failed";
    return false;
  }
  http.setTimeout(DOWNLOAD_IDLE_MS);
  const char *responseHeaders[] = {"Content-Range", "Transfer-Encoding"};
  http.collectHeaders(responseHeaders, 2);
  if (src.needAuth) addGhHeaders(http, "application/octet-stream");
  else http.setUserAgent("hd-esp32-s3");  // the signed URL carries its own auth
  http.addHeader("Accept-Encoding", "identity");
  if (offset) http.addHeader("Range", "bytes=" + String(offset) + "-");
  int code = http.GET();
  int wantedCode = offset ? 206 : 200;
  if (code != wantedCode) {
    lastError = "asset HTTP " + String(code) + " (heap " + String((unsigned)ESP.getFreeHeap()) + ")";
    http.end();
    return false;
  }
  if (offset) {
    String prefix = "bytes " + String(offset) + "-";
    if (!http.header("Content-Range").startsWith(prefix)) {
      lastError = "asset resumed at the wrong byte";
      http.end();
      return false;
    }
  }
  return true;
}

// The .sha256 asset holds "<64 hex>  <filename>"; keep the digest.
static bool fetchExpectedSha(uint32_t id, String &sha) {
  AssetSource src;
  if (!resolveAsset(id, src)) return false;
  WiFiClientSecure client;
  HTTPClient http;
  if (!openAsset(src, client, http)) return false;
  String body;
  if (!httpReadBody(http, body, 512)) {
    lastError = "invalid or oversized checksum response";
    return false;
  }
  body.trim();
  int sp = body.indexOf(' ');
  sha = (sp > 0) ? body.substring(0, sp) : body;
  sha.toLowerCase();
  return sha.length() == 64;
}

bool ghInstall(const String &tag) {
  DiagnosticPhase phase("firmware install");
  lastError = "";
  if (!wifiConnected()) {
    lastError = "Wi-Fi not connected";
    return false;
  }
  int idx = -1;
  for (int i = 0; i < relCount; i++)
    if (rels[i].tag == tag) idx = i;
  if (idx < 0) {
    lastError = "unknown release (refresh the list)";
    return false;
  }

  // With no checksum there is nothing to verify the image against, and an
  // unverified flash is the failure mode most worth avoiding here.
  String expected;
  if (!rels[idx].shaId || !fetchExpectedSha(rels[idx].shaId, expected)) {
    if (!lastError.length()) lastError = "release has no usable .sha256";
    return false;
  }

  AssetSource src;
  if (!resolveAsset(rels[idx].binId, src)) return false;
  int total = (int)rels[idx].binSize;
  if (total <= 0) {
    lastError = "unknown image size";
    return false;
  }
  if (!Update.begin(total)) {
    lastError = "no room in the idle slot";
    return false;
  }

  logInfo("Downloading image (free heap %u)", (unsigned)ESP.getFreeHeap());
  logInfo("Installing %s (%d bytes) from %s", tag.c_str(), total, repoName().c_str());
  String status = String("Installing ") + tag;
  otaReport(true, 0, status.c_str());

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);  // 0 = SHA-256, not SHA-224

  uint8_t buf[1024];
  int written = 0, lastPct = -1;
  for (int attempt = 0; attempt < MAX_DOWNLOAD_ATTEMPTS && written < total; attempt++) {
    if (attempt) {
      logWarn("Image download interrupted at %d/%d; resume attempt %d/%d", written, total,
              attempt + 1, MAX_DOWNLOAD_ATTEMPTS);
      String resumeStatus = String("Resuming ") + tag;
      otaReport(true, (int)((int64_t)written * 100 / total), resumeStatus.c_str());
      wifiEnsureConnected();
      delay(250);
    }

    WiFiClientSecure client;
    HTTPClient http;
    if (!wifiConnected() || !openAsset(src, client, http, (uint32_t)written)) {
      if (attempt + 1 < MAX_DOWNLOAD_ATTEMPTS) {
        lastError = "";  // a later range request may recover a transient failure
        continue;
      }
      break;
    }

    int responseSize = http.getSize();
    int remaining = total - written;
    if (responseSize > 0 && responseSize != remaining) {
      lastError = "asset size changed (" + String(responseSize) + "/" + String(remaining) + ")";
      http.end();
      break;
    }

    WiFiClient *connection = http.getStreamPtr();
    if (!connection) {
      lastError = "asset stream unavailable";
      http.end();
      break;
    }
    bool chunked = http.header("Transfer-Encoding").equalsIgnoreCase("chunked");
    HttpChunkDecodingStream decoded(*connection);
    Stream &stream = chunked ? static_cast<Stream &>(decoded)
                             : static_cast<Stream &>(*connection);
    stream.setTimeout(DOWNLOAD_IDLE_MS);
    unsigned long lastData = millis();
    while (written < total) {
      int avail = stream.available();
      if (avail <= 0) {
        if ((chunked && (decoded.decodeFinished() || decoded.decodeFailed())) ||
            !connection->connected() || millis() - lastData > DOWNLOAD_IDLE_MS)
          break;
        delay(1);
        continue;
      }
      int want = avail > (int)sizeof(buf) ? (int)sizeof(buf) : avail;
      if (want > total - written) want = total - written;
      int n = stream.readBytes(buf, want);
      if (n <= 0) continue;
      lastData = millis();
      if ((int)Update.write(buf, n) != n) {
        lastError = "flash write failed";
        break;
      }
      mbedtls_sha256_update(&sha, buf, n);
      written += n;
      int pct = (int)((int64_t)written * 100 / total);
      if (pct >= lastPct + 5) {
        lastPct = pct;
        otaReport(true, pct, status.c_str());
      }
    }
    if (chunked && decoded.decodeFailed()) lastError = "invalid HTTP chunks in image";
    http.end();
    if (lastError.length()) break;
  }

  uint8_t digest[32];
  mbedtls_sha256_finish(&sha, digest);
  mbedtls_sha256_free(&sha);
  char hex[65];
  for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);

  if (written != total && !lastError.length())
    lastError = "download truncated (" + String(written) + "/" + String(total) + ")";
  else if (written == total && expected != hex)
    lastError = "checksum mismatch -- image rejected";

  if (lastError.length()) {
    Update.abort();  // nothing committed, so the running slot stays untouched
    logError("Install failed: %s", lastError.c_str());
    otaReport(false, 0, lastError.c_str());
    return false;
  }
  if (!Update.end(true)) {
    lastError = "finalize failed";
    otaReport(false, 0, lastError.c_str());
    return false;
  }

  logInfo("Installed %s -> rebooting", tag.c_str());
  otaReport(true, 100, "Rebooting");
  delay(400);  // let the final redraw land before the reset
  ESP.restart();
  return true;
}
