// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Zhanghan Wang

#include "../refresh/refresh.h"
#include "wifi_net.h"
#include "../config/config.h"
#include "../sdcard/sdcard.h"
#include "../logging/logging.h"
#include <WiFi.h>
#include <ESPmDNS.h>
#include <DNSServer.h>

// No Wi-Fi network is baked into the firmware; the device connects only to its
// saved networks (loaded from the SD card / added via the web UI). The mDNS name
// is configurable, but its default remains the familiar esp32.local.
static const char *HOSTNAME_KEY = "mdns_name";
static const char *HOSTNAME_DEFAULT = "esp32";
static String hostname = HOSTNAME_DEFAULT;

// ---------- saved networks (loaded from / saved to SD) ----------
struct WifiNet {
  String ssid;
  String pass;
};
static const int MAX_NETS = 16;
static WifiNet nets[MAX_NETS];
static int netCount = 0;
static String currentSsid = "";  // name of the network we are actually joined to

static String statusMsg = "";           // transient footer line during connection attempts
static void (*redrawHook)() = nullptr;  // frontend redraw, called when statusMsg changes
static void (*mdnsStartedHook)() = nullptr;  // lets OTA restore its service after an mDNS restart

void wifiSetRedrawHook(void (*fn)()) {
  redrawHook = fn;
}
void wifiSetMdnsStartedHook(void (*fn)()) {
  mdnsStartedHook = fn;
}
const char *wifiStatus() {
  return statusMsg.c_str();
}
static void setStatus(const String &s) {
  statusMsg = s;
  if (redrawHook) redrawHook();  // push the new status to the LCD footer now
}

// Re-advertise the web UI over mDNS. end() first so a reconnect restarts cleanly.
static void startMdns() {
  MDNS.end();
  if (MDNS.begin(hostname.c_str())) {
    MDNS.addService("http", "tcp", 80);
    if (mdnsStartedHook) mdnsStartedHook();
    logInfo("mDNS started: %s.local", hostname.c_str());
  } else {
    logWarn("mDNS start failed");
  }
}

// ---------- first-time setup hotspot (SoftAP) ----------
// Open AP brought up only when no saved network can be joined, so a phone can
// connect and configure Wi-Fi. WIFI_AP_STA keeps the station side alive while the
// AP is up, so we can still scan and test-connect candidate networks.
static const char *AP_SSID = "hd-esp32-setup";
static bool apMode = false;       // true while the setup AP is up
static uint32_t apStopAt = 0;     // when !=0, tear the AP down at this millis() (deferred so a reply can flush)
// Captive-portal DNS: while the AP is up this resolves EVERY hostname to our own
// IP, so the phone's connectivity probe lands on us and the OS auto-opens the
// "Sign in to network" sheet on the setup page.
static DNSServer dnsServer;
static IPAddress apIp;

bool wifiInSetupMode() {
  return apMode;
}
const char *wifiSetupApSsid() {
  return AP_SSID;
}
String wifiSetupApIp() {
  return apMode ? apIp.toString() : String("");
}

// The setup-AP footer line, kept in one place so the idempotent re-entry below
// can restore it after wifiBegin() clears statusMsg on each reconnect retry.
static void setSetupStatus() {
  setStatus(String("Setup: join '") + AP_SSID + "' -> " + apIp.toString());
}

void wifiStartSetupAP() {
  if (apMode) {
    setSetupStatus();  // already up; just refresh the footer (wifiBegin cleared it)
    return;
  }
  WiFi.mode(WIFI_AP_STA);
  bool ok = WiFi.softAP(AP_SSID);  // open network (no password) for easy first join
  apMode = true;
  apStopAt = 0;
  apIp = WiFi.softAPIP();
  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer.start(53, "*", apIp);  // catch-all: every lookup -> us (captive portal)
  if (ok)
    logInfo("WiFi setup AP up: join '%s', then open http://%s/", AP_SSID, apIp.toString().c_str());
  else
    logError("WiFi setup AP failed to start");
  setSetupStatus();  // surface it on the LCD footer (rendered via wifiStatus())
}

static void stopSetupAP() {
  if (!apMode) return;
  dnsServer.stop();
  WiFi.softAPdisconnect(false);  // disable only the AP; preserve the established STA link
  WiFi.mode(WIFI_STA);
  apMode = false;
  apStopAt = 0;
  statusMsg = "";  // remove the stale setup instructions from the LCD footer
  logInfo("WiFi setup AP stopped (joined a network)");
}

void wifiRequestStopAP(uint32_t delayMs) {
  if (apMode) apStopAt = millis() + delayMs;
}

void wifiLoop() {
  if (apMode) dnsServer.processNextRequest();  // answer captive-portal lookups
  // A station join can complete after wifiBegin() has timed out and brought up
  // the fallback AP: the ESP Wi-Fi driver keeps the STA attempt alive in
  // WIFI_AP_STA mode. In that path nobody explicitly schedules the AP teardown,
  // and wifiEnsureConnected() simply returns once it sees WL_CONNECTED. Enforce
  // the invariant here that setup mode ends after any successful station join.
  // Keep the usual grace period so a portal submission can flush its response.
  if (apMode && !apStopAt && WiFi.status() == WL_CONNECTED) {
    currentSsid = WiFi.SSID();
    wifiRequestStopAP(3000);
    logInfo("WiFi joined %s while setup AP was active; stopping AP shortly", currentSsid.c_str());
  }
  // Deferred AP teardown: once we've joined a real network we keep the AP up for
  // a short grace period so the setup page's "Connected" reply can reach the phone.
  if (apStopAt && (int32_t)(millis() - apStopAt) >= 0) {
    if (WiFi.status() == WL_CONNECTED) {
      stopSetupAP();
      startMdns();  // re-advertise on the freshly joined network
    } else {
      // The candidate link died during the grace period. Keep the only usable
      // configuration path alive rather than stranding the user with no AP.
      apStopAt = 0;
      currentSsid = "";
      setSetupStatus();
      logWarn("WiFi setup AP kept up: station disconnected before teardown");
    }
    if (redrawHook) redrawHook();
  }
}

int wifiScan() {
  int n = WiFi.scanNetworks();  // synchronous; negative on failure
  return n < 0 ? 0 : n;
}
String wifiScanSSID(int i) {
  return WiFi.SSID(i);
}

// Attempt to join one network, giving up after timeoutMs instead of blocking forever.
static bool tryConnect(const char *s, const char *p, uint32_t timeoutMs) {
  logInfo("WiFi try %s", s);
  WiFi.disconnect();
  WiFi.begin(s, p);
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) delay(200);
  if (WiFi.status() == WL_CONNECTED) {
    currentSsid = s;
    return true;
  }
  return false;
}

void wifiBegin() {
  RefreshScope refreshing(RefreshSource::Wifi);
  WiFi.mode(apMode ? WIFI_AP_STA : WIFI_STA);  // keep the setup AP alive while retrying
  bool connected = false;
  for (int i = 0; i < netCount && !connected; i++) {
    setStatus(String("Trying ") + nets[i].ssid);  // shown on the LCD footer
    connected = tryConnect(nets[i].ssid.c_str(), nets[i].pass.c_str(), 8000);
  }
  statusMsg = "";  // attempt phase over; footer reverts to joined/disconnected
  if (connected) {
    logInfo("WiFi connected to %s, IP: %s", currentSsid.c_str(), WiFi.localIP().toString().c_str());
    startMdns();
    if (apMode) wifiRequestStopAP(3000);  // got onto a real network; drop the setup AP shortly
  } else {
    // Only NOW — after every saved SSID/password has failed — do we expose the AP.
    logError("WiFi: no known network joined");
    wifiStartSetupAP();
  }
  if (redrawHook) redrawHook();  // reflect the final state immediately
}

void wifiEnsureConnected() {
  if (WiFi.status() == WL_CONNECTED) return;
  // Once fallback setup mode is active, keep it stable until the user explicitly
  // tests a network through the portal. wifiBegin() is synchronous and can spend
  // 8 s on every saved network; repeating it here starves both captive DNS and the
  // web server, making the setup AP look as though it keeps disappearing.
  if (apMode) return;
  // Retry at most once every 30 s (this also rate-limits the "no known network
  // joined" log) instead of hammering wifiBegin() on every loop iteration.
  static uint32_t lastAttempt = 0;
  uint32_t now = millis();
  if (lastAttempt != 0 && now - lastAttempt < 30000) return;
  lastAttempt = now;
  wifiBegin();
}

bool wifiConnected() {
  return WiFi.status() == WL_CONNECTED;
}

const char *wifiSSID() {
  return currentSsid.length() ? currentSsid.c_str() : "";  // "" until a network is joined
}

const char *wifiHostname() {
  return hostname.c_str();
}

// Normalize and validate one DNS host label. Deliberately reject dots: the web
// UI owns the fixed ".local" suffix, and only this label is user-configurable.
static bool normalizeHostname(const String &input, String &out) {
  out = input;
  out.trim();
  out.toLowerCase();
  int len = out.length();
  if (len < 1 || len > 63 || out[0] == '-' || out[len - 1] == '-') return false;
  for (int i = 0; i < len; i++) {
    char c = out[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
  }
  return true;
}

bool wifiHostnameValid(const String &name) {
  String normalized;
  return normalizeHostname(name, normalized);
}

void wifiLoadHostname() {
  String loaded;
  bool needsSave = configDoc()[HOSTNAME_KEY].isNull();
  String saved = configGet(HOSTNAME_KEY, HOSTNAME_DEFAULT);
  if (!normalizeHostname(saved, loaded)) {
    logWarn("Invalid saved mDNS name; using %s.local", HOSTNAME_DEFAULT);
    loaded = HOSTNAME_DEFAULT;
    needsSave = true;
  }
  if (loaded != saved) needsSave = true;  // persist lowercase normalization too
  bool changed = loaded != hostname;
  hostname = loaded;
  if (needsSave) {
    configSet(HOSTNAME_KEY, hostname);
    if (!configSave()) logWarn("mDNS name: could not seed config (SD card?)");
  }
  if (changed && wifiConnected()) startMdns();
}

bool wifiSetHostname(const String &name) {
  String normalized;
  if (!normalizeHostname(name, normalized)) return false;
  String previous = configGet(HOSTNAME_KEY, HOSTNAME_DEFAULT);
  configSet(HOSTNAME_KEY, normalized);
  if (!configSave()) {
    configSet(HOSTNAME_KEY, previous);  // don't let a later unrelated save persist a failed change
    return false;
  }
  bool changed = normalized != hostname;
  hostname = normalized;
  if (changed && wifiConnected()) startMdns();
  return true;
}

String wifiIP() {
  if (WiFi.status() != WL_CONNECTED) return String("");
  return WiFi.localIP().toString();
}

// ---------- saved-network persistence ----------
// File format: one "ssid\tpassword" line per network.
// True once the priority order has been changed in RAM but not yet persisted to
// SD; cleared whenever the list is saved or (re)loaded.
static bool orderDirty = false;
bool wifiOrderDirty() {
  return orderDirty;
}

void wifiLoadNetworks() {
  RefreshScope refreshing(RefreshSource::Wifi);
  netCount = 0;
  String data = sdReadText("wifi.txt");
  int start = 0;
  while (start < (int)data.length() && netCount < MAX_NETS) {
    int nl = data.indexOf('\n', start);
    String line = (nl < 0) ? data.substring(start) : data.substring(start, nl);
    line.replace("\r", "");
    int tab = line.indexOf('\t');
    if (tab > 0) {
      nets[netCount].ssid = line.substring(0, tab);
      nets[netCount].pass = line.substring(tab + 1);
      netCount++;
    }
    if (nl < 0) break;
    start = nl + 1;
  }
  orderDirty = false;
  logInfo("WiFi: loaded %d saved network(s)", netCount);
}

bool wifiSaveNetworks() {
  String out;
  for (int i = 0; i < netCount; i++) {
    out += nets[i].ssid;
    out += '\t';
    out += nets[i].pass;
    out += '\n';
  }
  bool ok = sdWriteText("wifi.txt", out);
  if (ok) {
    logInfo("WiFi: saved %d network(s)", netCount);
    orderDirty = false;  // only clear the dirty flag once it's actually on the card
  } else {
    logError("WiFi: save failed (SD card?)");
  }
  return ok;
}

// Insert or update one network by SSID and persist the list. Dedups: an existing
// SSID's password is overwritten in place; the oldest entry is dropped when full.
static bool upsertNetwork(const String &s, const String &p) {
  int idx = -1;
  for (int i = 0; i < netCount; i++)
    if (nets[i].ssid == s) { idx = i; break; }
  if (idx < 0) idx = (netCount < MAX_NETS) ? netCount++ : MAX_NETS - 1;
  nets[idx].ssid = s;
  nets[idx].pass = p;
  return wifiSaveNetworks();
}

bool wifiStoreNetwork(const String &s, const String &p) {
  if (s.length() == 0) return false;
  bool ok = upsertNetwork(s, p);  // dedup by SSID; no connectivity test
  logInfo("WiFi network stored (unverified): %s -> %s", s.c_str(), ok ? "saved" : "save failed");
  return ok;
}

bool wifiAddNetwork(const String &s, const String &p) {
  RefreshScope refreshing(RefreshSource::Wifi);
  if (s.length() == 0) return false;
  // Verify it actually connects before trusting it. This leaves the current AP,
  // so the requesting browser may briefly lose the device until it rejoins.
  if (!tryConnect(s.c_str(), p.c_str(), 12000)) {
    logWarn("WiFi add rejected (can't connect): %s", s.c_str());
    if (apMode) {
      // The setup AP remains available in WIFI_AP_STA mode. Do not run all saved
      // networks here: that would block the failure response and captive portal.
      currentSsid = "";
      setSetupStatus();
    } else {
      wifiBegin();  // restore a known-good network now (bypassing the 30 s throttle)
    }
    return false;
  }
  bool ok = upsertNetwork(s, p);  // connected; now persist (may fail if no SD)
  startMdns();  // re-advertise on the new connection
  if (apMode) wifiRequestStopAP(3000);  // configured via the setup AP; tear it down once the reply flushes
  logInfo("WiFi network connected + %s: %s", ok ? "saved" : "SAVE FAILED", s.c_str());
  return ok;
}

bool wifiRemoveNetwork(const String &s) {
  for (int i = 0; i < netCount; i++) {
    if (nets[i].ssid == s) {
      for (int j = i; j < netCount - 1; j++) nets[j] = nets[j + 1];
      netCount--;
      bool ok = wifiSaveNetworks();
      logInfo("WiFi network removed: %s -> %s", s.c_str(), ok ? "saved" : "save failed");
      return ok;
    }
  }
  return false;
}

bool wifiMoveNetwork(int idx, int dir) {
  int j = idx + dir;
  if (idx < 0 || idx >= netCount || j < 0 || j >= netCount) return false;
  WifiNet tmp = nets[idx];
  nets[idx] = nets[j];
  nets[j] = tmp;
  orderDirty = true;
  return true;  // RAM only; caller persists via wifiSaveNetworks()
}

bool wifiApplyOrder(const int *order, int count) {
  // order[] must be a permutation of 0..netCount-1 (the new position -> old index).
  if (count != netCount) return false;
  bool seen[MAX_NETS] = {false};
  for (int i = 0; i < count; i++) {
    int o = order[i];
    if (o < 0 || o >= netCount || seen[o]) return false;  // out of range or duplicate
    seen[o] = true;
  }
  WifiNet reordered[MAX_NETS];
  for (int i = 0; i < count; i++) reordered[i] = nets[order[i]];
  for (int i = 0; i < count; i++) nets[i] = reordered[i];
  orderDirty = true;
  return true;  // RAM only; caller persists via wifiSaveNetworks()
}

int wifiNetCount() {
  return netCount;
}

const char *wifiNetSSID(int i) {
  if (i < 0 || i >= netCount) return "";
  return nets[i].ssid.c_str();
}
