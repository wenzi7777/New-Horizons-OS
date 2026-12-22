#include "WifiManager.h"

#include "Watchdog.h"

#include "Config.h"
#include "DeviceConfig.h"
#include "EspNowPairing.h"  // kEspNowPairingFailFlagKey, so this stays in sync with EspNowPairing.cpp's own check
#include "JsonUtils.h"

#include <esp_mac.h>
#include <ping/ping_sock.h>

namespace nhos {

namespace {
// Written on the Wi-Fi event task, read by statusJson().
volatile uint32_t gDisconnects = 0;
volatile uint32_t gLastDisconnectReason = 0;  // wifi_err_reason_t
volatile uint32_t gAssociatedMs = 0;           // joined an AP at this time; 0 = not joined
uint8_t gAssociatedBssid[6] = {0};             // that AP; written before gAssociatedMs

// A few pings to the router, to tell an AP that carries nothing from a relay
// that was closed. Runs in esp_ping's own task; the callbacks write these.
constexpr uint32_t kProbePings = 5;
constexpr uint32_t kProbeAlive = 3;  // this many answers: the AP works
enum class Probe : uint8_t { Idle, Running, Done };
volatile Probe gProbe = Probe::Idle;
volatile uint32_t gProbeReplies = 0;

bool startRouterProbe() {
  const IPAddress router = WiFi.gatewayIP();
  if (gProbe != Probe::Idle || router == IPAddress()) {
    return false;
  }
  esp_ping_config_t config = ESP_PING_DEFAULT_CONFIG();
  config.count = kProbePings;
  config.interval_ms = 300;
  config.timeout_ms = 1000;
  IP_ADDR4(&config.target_addr, router[0], router[1], router[2], router[3]);
  esp_ping_callbacks_t callbacks = {};
  callbacks.on_ping_success = [](esp_ping_handle_t, void*) { gProbeReplies = gProbeReplies + 1; };
  callbacks.on_ping_end = [](esp_ping_handle_t handle, void*) {
    esp_ping_delete_session(handle);
    gProbe = Probe::Done;
  };
  esp_ping_handle_t handle = nullptr;
  if (esp_ping_new_session(&config, &callbacks, &handle) != ESP_OK) {
    return false;
  }
  gProbeReplies = 0;
  gProbe = Probe::Running;
  if (esp_ping_start(handle) != ESP_OK) {
    esp_ping_delete_session(handle);
    gProbe = Probe::Idle;
    return false;
  }
  return true;
}
}  // namespace

void WifiManager::setUpStation() {
  static bool watching = false;
  if (watching) {
    return;
  }
  watching = true;
  WiFi.onEvent(
      [](arduino_event_id_t, arduino_event_info_t info) {
        gDisconnects = gDisconnects + 1;
        gAssociatedMs = 0;
        gLastDisconnectReason = info.wifi_sta_disconnected.reason;
        const uint8_t* b = info.wifi_sta_disconnected.bssid;
        Serial.printf("wifi_sta_disconnected reason=%u ap=%02X:%02X rssi=%d\n",
                      static_cast<unsigned>(info.wifi_sta_disconnected.reason), b[4], b[5],
                      static_cast<int>(info.wifi_sta_disconnected.rssi));
      },
      ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.onEvent(
      [](arduino_event_id_t, arduino_event_info_t info) {
        const auto& c = info.wifi_sta_connected;
        const uint32_t now = millis();
        memcpy(gAssociatedBssid, c.bssid, sizeof(gAssociatedBssid));
        gAssociatedMs = now != 0 ? now : 1;
        Serial.printf("wifi_sta_associated ap=%02X:%02X channel=%u\n", c.bssid[4], c.bssid[5],
                      static_cast<unsigned>(c.channel));
      },
      ARDUINO_EVENT_WIFI_STA_CONNECTED);
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t) { Serial.println(F("wifi_sta_got_ip")); },
               ARDUINO_EVENT_WIFI_STA_GOT_IP);
}

bool WifiManager::begin(Storage& storage, DeviceConfig& deviceConfig, bool forceSetupPortal) {
  storage_ = &storage;
  deviceConfig_ = &deviceConfig;
  suspended_ = false;
  setUpStation();
  if (forceSetupPortal) {
    Serial.println(F("wifi_setup_requested_by_action_button"));
    startSetupAp();
    return false;
  }
  if (!hasCredentials()) {
    Serial.println(F("wifi_sta_no_credentials"));
    startSetupAp();
    return false;
  }
  if (connectStored(2)) {
    setupActive_ = false;
    Serial.print(F("wifi_sta_connected ip="));
    Serial.println(WiFi.localIP());
    return true;
  }
  startSetupAp();
  setupAfterTimeout_ = true;
  return false;
}

void WifiManager::service() {
  if (suspended_) {
    return;
  }
  if (scanning_) {
    collectScan();
  }
  if (wired_) {
    serviceWired();
    return;
  }
  if (setupActive_) {
    serviceSetupPortal();
    return;
  }
  if (isConnected()) {
    if (disconnectedSinceMs_ != 0) {
      disconnectedSinceMs_ = 0;
      workingSinceMs_ = 0;
      roam_.linkChanged();
    }
    serviceRoam();
    return;
  }
  const uint32_t now = millis();
  if (disconnectedSinceMs_ == 0) {
    disconnectedSinceMs_ = now;  // first tick we've noticed we're disconnected
  } else if (now - disconnectedSinceMs_ >= kWifiReconnectFallbackMs) {
    // Ongoing reconnect has been failing for too long -- give up and
    // reopen the portal (credentials are NOT cleared, matching the
    // existing boot-time-failure behavior; the previously-saved SSID
    // stays pre-filled so the user can fix a wrong password or just
    // retry without losing anything).
    Serial.println(F("wifi_reconnect_timeout_falling_back_to_setup_portal"));
    logWarn("wifi_reconnect_timeout_falling_back_to_setup_portal");
    startSetupAp();
    setupAfterTimeout_ = true;
    lastReconnectMs_ = now;
    disconnectedSinceMs_ = 0;
    return;
  }
  if (now - lastReconnectMs_ < kWifiReconnectMs) {
    return;
  }
  // Joined the AP and waiting for an address: starting over would only restart
  // that wait. The 10 s retry left it 7.7 s, three times running (A6DC, 2026-12-22).
  constexpr uint32_t kWifiAddressMs = 20000;
  const uint32_t associated = gAssociatedMs;
  if (associated != 0 && now - associated < kWifiAddressMs) {
    return;
  }
  if (associated != 0) {
    apFailed(gAssociatedBssid, "no_address");
  }
  lastReconnectMs_ = now;
  connectStored();
}

void WifiManager::suspend() {
  stopSetupPortal();
  roamScan_ = false;
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
  suspended_ = true;
}

void WifiManager::resume() {
  if (!suspended_ || !storage_) {
    return;
  }
  suspended_ = false;
  if (!hasCredentials()) {
    startSetupAp();
    return;
  }
  if (!connectStored()) {
    startSetupAp();
  }
}

bool WifiManager::isConnected() const {
  return !wired_ && staUp();
}

bool WifiManager::staUp() const {
  return WiFi.status() == WL_CONNECTED;
}

void WifiManager::enterWired() {
  if (wired_ || suspended_) {
    return;
  }
  wired_ = true;
  rejoinChannel_ = 0;
  if (staUp()) {
    const uint8_t* bssid = WiFi.BSSID();
    if (bssid != nullptr) {
      memcpy(rejoinBssid_, bssid, sizeof(rejoinBssid_));
      rejoinChannel_ = WiFi.channel();
    }
  }
  stopSetupPortal();
  scanning_ = false;
  roamScan_ = false;
  WiFi.scanDelete();
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
  radioOnSinceMs_ = 0;
  disconnectedSinceMs_ = 0;
  Serial.println(F("wifi_off_wired"));
}

void WifiManager::leaveWired() {
  if (!wired_) {
    return;
  }
  wired_ = false;
  scanning_ = false;
  radioOnSinceMs_ = 0;
  disconnectedSinceMs_ = 0;
  lastReconnectMs_ = 0;
  Serial.println(F("wifi_on_unwired"));
  if (suspended_) {
    return;
  }
  if (!hasCredentials()) {
    startSetupAp();
    return;
  }
  // Not connectStored(): that blocks up to 8 s, and the device is streaming
  // nowhere meanwhile anyway, but the loop must keep scanning and blinking.
  // service() retries every kWifiReconnectMs like after any lost AP.
  const String ssid = storage_->getString("wifi_ssid", "");
  const String password = storage_->getString("wifi_pass", "");
  WiFi.mode(WIFI_STA);
  if (rejoinChannel_ > 0) {
    // Straight back to the AP it left. If that AP is gone, service() retries
    // with a full scan (connectStored()) kWifiReconnectMs later.
    WiFi.begin(ssid.c_str(), password.c_str(), rejoinChannel_, rejoinBssid_);
    rejoinChannel_ = 0;
  } else {
    WiFi.begin(ssid.c_str(), password.c_str());
  }
  lastReconnectMs_ = millis();
}

void WifiManager::serviceWired() {
  radioOffIfIdle(false);
}

void WifiManager::radioOffIfIdle(bool force) {
  if (radioOnSinceMs_ == 0 || scanning_) {
    return;
  }
  // Long enough for the app to read a finished scan and ask once more.
  constexpr uint32_t kWiredRadioIdleMs = 30000;
  if (!force && millis() - radioOnSinceMs_ < kWiredRadioIdleMs) {
    return;
  }
  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
  radioOnSinceMs_ = 0;
}

bool WifiManager::setupActive() const {
  return setupActive_;
}

bool WifiManager::hasCredentials() const {
  return storage_ && !storage_->getString("wifi_ssid", "").isEmpty();
}

bool WifiManager::applyCredentials(const String& ssid, const String& password) {
  if (!storage_ || ssid.isEmpty()) {
    return false;
  }
  storage_->putString("wifi_ssid", ssid);
  storage_->putString("wifi_pass", password);
  rejoinChannel_ = 0;  // possibly another network now
  avoid_.clear();
  if (wired_) {
    // Test the network now (the radio comes on for it), then off again:
    // the device joins it for real once unplugged.
    scanning_ = false;
    WiFi.scanDelete();
    const bool ok = connectStored();
    lastTestJson_ = "{\"connected\":";
    lastTestJson_ += ok ? "true" : "false";
    lastTestJson_ += ",\"verified\":";
    lastTestJson_ += ok ? "true" : "false";
    lastTestJson_ += ",\"wired\":true,\"setup_active\":false,\"suspended\":false,\"rssi\":";
    lastTestJson_ += ok ? WiFi.RSSI() : 0;
    lastTestJson_ += ",\"ip\":\"";
    lastTestJson_ += ok ? WiFi.localIP().toString() : String();
    lastTestJson_ += "\",\"ssid\":";
    lastTestJson_ += "\"";
    lastTestJson_ += jsonEscape(ssid);
    lastTestJson_ += "\"}";
    Serial.print(F("wifi_wired_test ok="));
    Serial.println(ok ? 1 : 0);
    radioOnSinceMs_ = millis();
    radioOffIfIdle(true);
    return ok;
  }
  stopSetupPortal();
  WiFi.mode(WIFI_STA);
  bool connected = connectStored();
  if (!connected) {
    Serial.println(F("wifi_sta_connect_failed restarting_setup_ap"));
    logWarn("wifi_sta_connect_failed restarting_setup_ap");
    startSetupAp();
  } else {
    Serial.print(F("wifi_sta_connected ip="));
    Serial.println(WiFi.localIP());
  }
  return connected;
}

void WifiManager::clearCredentials() {
  if (!storage_) {
    return;
  }
  storage_->putString("wifi_ssid", "");
  storage_->putString("wifi_pass", "");
  startSetupAp();
}

String WifiManager::scanJson(bool refresh) {
  if (setupActive_ && portalStarted_) {
    return portal_.scanJson(refresh);
  }
  if (scanning_) {
    collectScan();  // service() does not run in ESP-NOW mode
  }
  // A failed scan may be retried at once (a busy radio fails it; that was
  // the "nothing found" seen while connected).
  if (refresh && !scanning_ &&
      (lastScanMs_ == 0 || scanFailed_ || millis() - lastScanMs_ >= kWifiRescanMinIntervalMs)) {
    lastScanMs_ = millis();
    if (WiFi.getMode() == WIFI_MODE_NULL) {
      WiFi.mode(WIFI_STA);
    }
    if (wired_ && radioOnSinceMs_ == 0) {
      WiFi.mode(WIFI_STA);
      WiFi.disconnect(false, false);
    }
    if (wired_) {
      radioOnSinceMs_ = millis();
    }
    const int16_t started = WiFi.scanNetworks(true, false, false, kWifiScanMsPerChannel);
    scanning_ = started == WIFI_SCAN_RUNNING;
    scanFailed_ = !scanning_ && started < 0;
  }
  String json(wifiScanJson(networks_, scanning_).c_str());
  if (scanFailed_ && !scanning_) {
    // {"scanning":false,"networks":[...],"error":"scan_failed"}
    json.remove(json.length() - 1);
    json += ",\"error\":\"scan_failed\"}";
  }
  return json;
}

void WifiManager::collectScan() {
  const int16_t count = WiFi.scanComplete();
  if (count == WIFI_SCAN_RUNNING) {
    return;
  }
  scanning_ = false;
  const bool roamScan = roamScan_;
  const bool leaving = leaveScan_;
  roamScan_ = false;
  leaveScan_ = false;
  if (wired_) {
    radioOnSinceMs_ = millis();  // the idle timer starts when the scan ends
  }
  if (count < 0) {
    scanFailed_ = true;
    return;  // failed: keep the previous list, report the failure
  }
  scanFailed_ = false;
  std::vector<WifiScanEntry> raw;
  raw.reserve(count);
  // The strongest other AP of the network in use, for serviceRoam(); not one
  // that failed lately.
  const uint32_t now = millis();
  const bool roaming = roamScan && isConnected();
  const String ownSsid = roaming ? WiFi.SSID() : String();
  uint8_t ownBssid[6] = {0};
  if (roaming && WiFi.BSSID() != nullptr) {
    memcpy(ownBssid, WiFi.BSSID(), sizeof(ownBssid));
  }
  uint8_t bestBssid[6] = {0};
  int bestRssi = 0;
  int32_t bestChannel = 0;
  for (int16_t i = 0; i < count; ++i) {
    WifiScanEntry entry;
    entry.ssid = WiFi.SSID(i).c_str();
    entry.rssi = WiFi.RSSI(i);
    entry.open = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
    raw.push_back(entry);
    const uint8_t* bssid = WiFi.BSSID(i);
    if (roaming && bssid != nullptr && WiFi.SSID(i) == ownSsid) {
      Serial.printf("wifi_ap ap=%02X:%02X channel=%d rssi=%d%s\n", bssid[4], bssid[5],
                    static_cast<int>(WiFi.channel(i)), static_cast<int>(entry.rssi),
                    memcmp(bssid, ownBssid, sizeof(ownBssid)) == 0 ? " current" : "");
    }
    if (roaming && bssid != nullptr && WiFi.SSID(i) == ownSsid && memcmp(bssid, ownBssid, sizeof(ownBssid)) != 0 &&
        !avoid_.avoided(bssid, now) && (bestRssi == 0 || entry.rssi > bestRssi)) {
      memcpy(bestBssid, bssid, sizeof(bestBssid));
      bestRssi = entry.rssi;
      bestChannel = WiFi.channel(i);
    }
  }
  WiFi.scanDelete();
  networks_ = tidyWifiScan(raw, kWifiMaxListedNetworks);
  if (roaming && leaving) {
    // Still silent now that the scan is done, and there is somewhere to go.
    if (relayLost_ && bestRssi != 0 && bestRssi >= WifiApAvoid::kUsableDbm) {
      apFailed(ownBssid, "router_silent");
      roamTo(bestBssid, bestChannel);
    }
  } else if (roaming && roam_.shouldMove(bestRssi)) {
    roamTo(bestBssid, bestChannel);
  }
}

void WifiManager::serviceRoam() {
  const uint32_t now = millis();
  if (scanning_ || !roam_.takeSample(now)) {
    return;
  }
  if (!relayAttached_ || relayLost_) {
    workingSinceMs_ = 0;
  } else if (workingSinceMs_ == 0) {
    workingSinceMs_ = now != 0 ? now : 1;
  } else if (now - workingSinceMs_ >= 60000 && WiFi.BSSID() != nullptr) {
    avoid_.worked(WiFi.BSSID());
    workingSinceMs_ = now != 0 ? now : 1;
  }
  leaveScan_ = false;
  if (gProbe == Probe::Done) {
    const uint32_t replies = gProbeReplies;
    gProbe = Probe::Idle;
    Serial.printf("wifi_router_probe replies=%u/%u\n", static_cast<unsigned>(replies), static_cast<unsigned>(kProbePings));
    leaveScan_ = relayLost_ && replies < kProbeAlive;
  } else if (roam_.shouldLeave(relayAttached_ && relayLost_, now)) {
    startRouterProbe();
  }
  if (!leaveScan_ && !roam_.shouldScan(WiFi.RSSI(), now)) {
    return;
  }
  roamScan_ = WiFi.scanNetworks(true, false, false, kWifiScanMsPerChannel) == WIFI_SCAN_RUNNING;
  scanning_ = roamScan_;
  lastScanMs_ = now;
}

void WifiManager::roamTo(const uint8_t* bssid, int32_t channel) {
  Serial.print(F("wifi_roam rssi="));
  Serial.print(WiFi.RSSI());
  Serial.print(F(" to_channel="));
  Serial.println(channel);
  const String ssid = storage_->getString("wifi_ssid", "");
  const String password = storage_->getString("wifi_pass", "");
  WiFi.begin(ssid.c_str(), password.c_str(), channel, bssid);
  // If that AP refuses, service() goes back to the whole network
  // (connectStored()) kWifiReconnectMs from now.
  lastReconnectMs_ = millis();
  disconnectedSinceMs_ = lastReconnectMs_;
  ++roams_;
}

String WifiManager::statusJson() const {
  String out = "{";
  out += "\"connected\":";
  out += isConnected() ? "true" : "false";
  out += ",\"setup_active\":";
  out += setupActive_ ? "true" : "false";
  out += ",\"suspended\":";
  out += suspended_ ? "true" : "false";
  out += ",\"wired\":";
  out += wired_ ? "true" : "false";
  out += ",\"channel\":";
  out += isConnected() ? WiFi.channel() : 0;
  out += ",\"ap\":\"";
  if (isConnected() && WiFi.BSSID() != nullptr) {
    char ap[6];
    snprintf(ap, sizeof(ap), "%02X:%02X", WiFi.BSSID()[4], WiFi.BSSID()[5]);
    out += ap;  // enough to tell a mesh's nodes apart
  }
  out += "\",\"roams\":";
  out += roams_;
  out += ",\"disconnects\":";
  out += gDisconnects;
  out += ",\"last_disconnect_reason\":";
  out += gLastDisconnectReason;
  out += ",\"rssi\":";
  out += isConnected() ? WiFi.RSSI() : 0;
  out += ",\"ip\":\"";
  out += isConnected() ? WiFi.localIP().toString() : WiFi.softAPIP().toString();
  out += "\"}";
  return out;
}

void WifiManager::macBytes(uint8_t out[6]) const {
  // An eFuse read, ~0.4 ms, and every status / result / findme asks for it.
  // The MAC never changes, so read it once.
  static uint8_t mac[6] = {0};
  static bool cached = false;
  if (!cached) {
    cached = esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK;
  }
  memcpy(out, mac, sizeof(mac));
}

void WifiManager::bestAps(const String& ssid, ApChoice out[2]) {
  WiFi.disconnect(false, false);  // a pending association makes the scan fail
  scanning_ = false;
  roamScan_ = false;
  leaveScan_ = false;
  if (WiFi.scanNetworks(true, false, false, kWifiScanMsPerChannel) != WIFI_SCAN_RUNNING) {
    return;
  }
  const uint32_t start = millis();
  int16_t count = WiFi.scanComplete();
  while (count == WIFI_SCAN_RUNNING && millis() - start < 4000) {
    watchdogFeed();
    delay(20);
    count = WiFi.scanComplete();
  }
  const uint32_t now = millis();
  int rank[2] = {0, 0};
  for (int16_t i = 0; i < count; ++i) {
    const uint8_t* ap = WiFi.BSSID(i);
    if (ap == nullptr || WiFi.SSID(i) != ssid) {
      continue;
    }
    ApChoice c;
    memcpy(c.bssid, ap, sizeof(c.bssid));
    c.channel = WiFi.channel(i);
    c.rssi = WiFi.RSSI(i);
    const int r = avoid_.rank(ap, c.rssi, now);
    Serial.printf("wifi_ap ap=%02X:%02X channel=%d rssi=%d%s\n", ap[4], ap[5], static_cast<int>(c.channel), c.rssi,
                  avoid_.avoided(ap, now) ? " avoided" : "");
    if (out[0].channel == 0 || r > rank[0]) {
      out[1] = out[0];
      rank[1] = rank[0];
      out[0] = c;
      rank[0] = r;
    } else if (out[1].channel == 0 || r > rank[1]) {
      out[1] = c;
      rank[1] = r;
    }
  }
  WiFi.scanDelete();
}

void WifiManager::apFailed(const uint8_t bssid[6], const char* why) {
  char line[64];
  snprintf(line, sizeof(line), "wifi_ap_failed ap=%02X:%02X %s", bssid[4], bssid[5], why);
  Serial.println(line);
  if (!avoid_.avoided(bssid, millis())) {
    logWarn(line);
  }
  avoid_.failed(bssid, millis());
}

bool WifiManager::connectStored(int tries) {
  if (!storage_) {
    return false;
  }
  if (!hasCredentials()) {
    Serial.println(F("wifi_sta_no_credentials"));
    return false;
  }
  const String ssid = storage_->getString("wifi_ssid", "");
  const String password = storage_->getString("wifi_pass", "");
  WiFi.mode(WIFI_STA);
  Serial.print(F("wifi_sta_connect_start ssid="));
  Serial.println(ssid);
  // The strongest AP with this name. Left to itself the core joins the first
  // one it hears, on a mesh often not the nearest; its all-channel mode took
  // past the 8 s below (2026-12-22).
  ApChoice aps[2];
  bestAps(ssid, aps);
  for (int i = 0; i < tries && i < 2; ++i) {
    const ApChoice& ap = aps[i];
    if (i > 0 && (ap.channel == 0 || ap.rssi < WifiApAvoid::kUsableDbm)) {
      break;
    }
    if (ap.channel > 0) {
      WiFi.begin(ssid.c_str(), password.c_str(), ap.channel, ap.bssid);
    } else {
      WiFi.begin(ssid.c_str(), password.c_str());  // hidden, or not heard this time
    }
    const uint32_t start = millis();
    while (millis() - start < 8000) {
      if (staUp()) {
        return true;
      }
      // Reached from the setup portal's form handler inside wifi.service(),
      // i.e. from loop() with the 5s task WDT armed -- an 8s association
      // attempt would otherwise reboot the device mid-provisioning.
      watchdogFeed();
      delay(50);
    }
    // Only an AP that let the device in: no answer at all, or a wrong
    // password, says nothing about which AP to use.
    if (ap.channel > 0 && gAssociatedMs != 0) {
      apFailed(ap.bssid, "no_address");
    }
  }
  return false;
}

void WifiManager::logWarn(const char* line) {
  if (storage_ != nullptr) {
    storage_->logTagged("wifi", String(millis()) + " " + line, LogLevel::Warn);
  }
}

void WifiManager::startSetupAp() {
  stopSetupPortal();
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char ssid[48];
  snprintf(
      ssid,
      sizeof(ssid),
      "%s-%02X%02X%02X%02X%02X%02X",
      kDefaultApSsidPrefix,
      mac[0],
      mac[1],
      mac[2],
      mac[3],
      mac[4],
      mac[5]);
  Serial.println(F("wifi_setup_ap_starting"));
  SetupPortalIdentity identity;
  identity.product = "device";
  identity.variant = "full";
  identity.board = kHardwareModel;
  identity.version = kFirmwareVersion;
  portal_.begin(ssid, kSetupPortalDomain, identity, portalHooks());
  portalStarted_ = true;
  setupActive_ = true;
  Serial.print(F("wifi_setup_ap_started ssid="));
  Serial.print(ssid);
  Serial.print(F(" ip="));
  Serial.print(WiFi.softAPIP());
  Serial.print(F(" portal=http://"));
  Serial.println(kSetupPortalDomain);
}

void WifiManager::stopSetupPortal() {
  const bool apWasActive = portalStarted_ || setupActive_;
  setupAfterTimeout_ = false;
  if (portalStarted_) {
    portal_.stop();
    portalStarted_ = false;
  }
  setupActive_ = false;
  if (apWasActive) {
    WiFi.softAPdisconnect(true);
  }
}

void WifiManager::serviceSetupPortal() {
  if (!portalStarted_) {
    return;
  }
  portal_.service();
  // Opened because the network was slow to answer, and it did answer: back to
  // normal unless somebody is on the setup page. Opened by the button, or for
  // want of credentials, it stays.
  if (setupAfterTimeout_ && WiFi.status() == WL_CONNECTED && WiFi.softAPgetStationNum() == 0) {
    Serial.println(F("wifi_sta_connected_late closing_setup_portal"));
    stopSetupPortal();
    WiFi.mode(WIFI_STA);
    return;
  }
  // Keep trying the saved network while nobody is on the setup page: without
  // this a network that was away for two minutes needed a power cycle
  // (2026-12-22). Rarely, since an attempt moves the AP's channel.
  constexpr uint32_t kPortalRetryMs = 30000;
  if (setupAfterTimeout_ && WiFi.status() != WL_CONNECTED && WiFi.softAPgetStationNum() == 0 &&
      millis() - lastReconnectMs_ >= kPortalRetryMs) {
    lastReconnectMs_ = millis();
    const String ssid = storage_->getString("wifi_ssid", "");
    const String password = storage_->getString("wifi_pass", "");
    WiFi.begin(ssid.c_str(), password.c_str());
  }
}

SetupPortalHooks WifiManager::portalHooks() {
  SetupPortalHooks hooks;
  hooks.info = [this](String& out) {
    bool first = false;
    const bool espnow = deviceConfig_ && deviceConfig_->data().transport.mode == "espnow";
    jsonStringField(out, "mode", espnow ? "espnow" : "wifi", first);
    jsonStringField(out, "saved_ssid", storage_ ? storage_->getString("wifi_ssid", "") : String(), first);
  };
  hooks.save = [this](WebServer& server, String& errors, String& ssid, String& password) {
    if (server.arg("mode") == "espnow") {
      // hub_mac is deliberately left blank -- EspNowPairing's broadcast
      // discovery fills it in on the next boot.
      if (!deviceConfig_ || !deviceConfig_->setTransport("espnow", "")) {
        errors = "\"form\":\"other_fail\"";
        return SetupPortalSave::Invalid;
      }
      // Clear any stale pairing-timeout flag so a deliberate retry from
      // this portal gets a full fresh pairing window, not an immediate
      // bounce back here -- see newhorizons_os.ino's boot-time check.
      if (storage_) {
        storage_->putUInt(kEspNowPairingFailFlagKey, 0);
        deviceConfig_->save(*storage_);
      }
      return SetupPortalSave::Restart;
    }
    ssid = server.arg("ssid");
    ssid.trim();
    password = server.arg("password");
    if (ssid.isEmpty()) {
      errors = "\"ssid\":\"required\"";
      return SetupPortalSave::Invalid;
    }
    // Same network, password left blank: keep the saved one.
    if (password.isEmpty() && storage_ && ssid == storage_->getString("wifi_ssid", "")) {
      password = storage_->getString("wifi_pass", "");
    }
    return SetupPortalSave::TestWifi;
  };
  hooks.onConnected = [this](const String& ssid, const String& password) {
    if (!storage_) {
      return;
    }
    storage_->putString("wifi_ssid", ssid);
    storage_->putString("wifi_pass", password);
    // Choosing Wi-Fi here is a deliberate "use Gateway/WiFi mode": without
    // this a device that was ever paired with a Hub goes straight back to
    // ESP-NOW on the reboot that follows.
    if (deviceConfig_ && deviceConfig_->setTransport("wifi_udp", "")) {
      deviceConfig_->save(*storage_);
    }
  };
  return hooks;
}

}  // namespace nhos
