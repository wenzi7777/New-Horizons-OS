#pragma once

#include <Arduino.h>
#include <WiFi.h>

#include "Config.h"
#include "SetupPortal.h"
#include "Storage.h"
#include "WifiApAvoid.h"
#include "WifiRoamPolicy.h"

namespace nhos {

class DeviceConfig;

class WifiManager {
 public:
  bool begin(Storage& storage, DeviceConfig& deviceConfig, bool forceSetupPortal = false);
  void service();
  // Whether a relay is attached, and whether it stopped answering (FindMe).
  // Told on every pass: the only sign that a joined AP carries nothing.
  void noteRelay(bool attached, bool lost) {
    relayAttached_ = attached;
    relayLost_ = lost;
  }
  void suspend();
  void resume();
  bool isConnected() const;
  bool setupActive() const;
  bool hasCredentials() const;
  bool applyCredentials(const String& ssid, const String& password);
  void clearCredentials();
  String statusJson() const;
  // wifi_scan: {"scanning":bool,"networks":[...]} (WifiScanList.h). Starts
  // an asynchronous scan when `refresh`; the setup portal's own list while
  // the portal is open (one scanner of the radio at a time).
  String scanJson(bool refresh);
  void macBytes(uint8_t out[6]) const;

  // On the USB cable (UsbLink, PROTOCOL.md 9) the radio is off: no
  // association, no reconnects, no setup AP; isConnected() is false, so
  // FindMe and the UDP stream stay quiet. wifi_scan and set_wifi turn the
  // STA on for as long as they need it. leaveWired() reconnects (or opens
  // the setup AP without credentials). Not used on ESP-NOW boots (suspended).
  void enterWired();
  void leaveWired();
  bool wired() const { return wired_; }
  // set_wifi while wired: the result of the test connection, as statusJson()
  // would have shown it while it was up ({"connected","ip","rssi",...}).
  const String& lastTestJson() const { return lastTestJson_; }
  // The last scan failed (wifi_scan reports it instead of an empty list).
  bool scanFailed() const { return scanFailed_; }

 private:
  // Joins the saved network, up to 8 s for each AP tried. With tries > 1 an
  // AP that gives no address is followed by the next best one.
  bool connectStored(int tries = 1);
  void setUpStation();
  struct ApChoice {
    uint8_t bssid[6] = {0};
    int32_t channel = 0;  // 0 = none
    int rssi = 0;
  };
  // Scans (about 2 s) for the two best APs named ssid: the strongest ones,
  // those that failed lately last.
  void bestAps(const String& ssid, ApChoice out[2]);
  void apFailed(const uint8_t bssid[6], const char* why);
  // The STA's own state, also while wired (isConnected() is false then).
  bool staUp() const;
  void serviceWired();
  void radioOffIfIdle(bool force);
  void startSetupAp();
  void stopSetupPortal();
  void serviceSetupPortal();
  SetupPortalHooks portalHooks();
  // Warn, not Error: a lost AP is routine for a wearable, but the default
  // "error" flash log keeps neither unless a tag override asks for warn.
  void logWarn(const char* line);

  Storage* storage_ = nullptr;
  DeviceConfig* deviceConfig_ = nullptr;
  bool setupActive_ = false;
  bool setupAfterTimeout_ = false;
  bool suspended_ = false;
  bool portalStarted_ = false;
  uint32_t lastReconnectMs_ = 0;
  // 0 means "currently connected" (or not yet noticed a disconnect) --
  // stamped the first service() tick isConnected() is false, reset back
  // to 0 once reconnected. See service()'s kWifiReconnectFallbackMs check.
  uint32_t disconnectedSinceMs_ = 0;
  SetupPortal portal_;
  std::vector<WifiScanEntry> networks_;
  bool scanning_ = false;
  uint32_t lastScanMs_ = 0;
  bool scanFailed_ = false;
  bool wired_ = false;
  // While wired: the STA is on for a scan or a test (0 = radio off).
  uint32_t radioOnSinceMs_ = 0;
  // The AP joined just before the cable went in, so unplugging rejoins it
  // directly (channel + BSSID) instead of scanning every channel first.
  // Cleared by set_wifi (another network) and after one use.
  uint8_t rejoinBssid_[6] = {0};
  int32_t rejoinChannel_ = 0;
  String lastTestJson_;
  void collectScan();
  // Looks for a stronger AP of the same network while the link is weak
  // (WifiRoamPolicy.h). The scan is the ordinary one, so wifi_scan sees it too.
  void serviceRoam();
  void roamTo(const uint8_t* bssid, int32_t channel);
  WifiRoamPolicy roam_;
  bool roamScan_ = false;
  bool leaveScan_ = false;  // this roam scan is to leave an AP that carries nothing
  uint32_t roams_ = 0;
  WifiApAvoid avoid_;
  bool relayAttached_ = false;
  bool relayLost_ = false;
  uint32_t workingSinceMs_ = 0;  // relay answering on this AP since; 0 = not
};

}  // namespace nhos
