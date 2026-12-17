#pragma once

#include <Arduino.h>
#include <WiFiUdp.h>

#include "Config.h"
#include "FindMeOfferPolicy.h"
#include "FindMeOfferSelect.h"
#include "Storage.h"
#include "WifiManager.h"

namespace nhos {

class FindMeClient {
 public:
  void begin(Storage& storage, WifiManager& wifi, const uint8_t uid[6]);
  void service();
  void setModeName(const String& mode);
  void discoverNow();
  // fromIp: where the command came from (the relay asking for the device).
  // While the transfer runs, discovers also go there unicast, so it works on
  // networks that drop broadcast.
  void switchGateway(const String& preferredGatewayId, const String& claimId, uint32_t ttlMs,
                     const IPAddress& fromIp = IPAddress());

  // Attached in this boot: the stream has a host. Stays true after the relay
  // is lost (the stream keeps going to the old host until a new offer is
  // taken); relayLost() tells that case apart.
  bool hasGateway() const;
  // Attached, but the relay stopped renewing the lease: searching again.
  bool relayLost() const;
  // Bumped every time the stream moves to a different Gateway (never for the
  // same one re-offering), so a caller can tell a fresh attachment -- whose
  // first sends may fail while the new host's address resolves -- from a
  // stream that has been up for a while.
  uint32_t attachGeneration() const { return attachGeneration_; }
  const String& streamHost() const;
  uint16_t streamPort() const;
  String statusJson() const;
  void recordHeartbeat(uint32_t sentMs, const String& error);
  // Plugged into a relay's USB cable (UsbLink, PROTOCOL.md 9), just before
  // the radio goes off: if attached to a different relay, tell it once
  // (unicast + broadcast) that the device is now with `relayId` at the owner
  // priority over USB, so it yields at once instead of waiting out the lease.
  void announceWired(const String& relayId);
  // Just before the radio goes off (wired, soft-off): close the discovery
  // socket while the Wi-Fi netif still exists -- a packet left queued on it
  // would later be freed through the destroyed netif (esp_pbuf_free panic).
  // service() opens it again once Wi-Fi is back.
  void closeUdp();
  // The cable was unplugged: the relay held before it is not proof of
  // anything until it offers again (it may be the cable's host, on another
  // address, or gone). Search now instead of streaming at the old address
  // while Wi-Fi is still joining -- those sends failed, and every failure
  // flashed the orange ScanWarning until the lease ran out.
  void detach();

 private:
  struct Offer {
    bool valid = false;
    bool accept = false;
    String gatewayId;
    String gatewayName;
    String claimId;
    String reason;
    uint16_t udpPort = kUdpStreamPort;
    int priority = 0;
    uint32_t ttlMs = 0;
    int32_t version = 0;
    bool upstreamOnline = false;
    uint32_t servedDevices = 0;
    // How long the relay held this answer back on purpose (not network delay).
    uint32_t heldMs = 0;
  };

  bool ensureUdp();
  void sendDiscover();
  // Schedules a round now without dropping the attachment (discoverNow()
  // drops it).
  void searchNow();
  bool namesCurrentGateway() const;
  bool sendDiscoverTo(const IPAddress& host, const String& payload);
  IPAddress directedBroadcast() const;
  void readOffers();
  void acceptOffer(const Offer& offer, const IPAddress& host);
  bool transferActive() const;
  uint32_t transferRemainingMs(uint32_t now) const;
  Offer decodeOffer(const uint8_t* data, size_t len) const;
  String deviceUidString() const;
  String jsonEscape(const String& value) const;
  String encodeDiscoverJson(bool withCurrentGateway) const;
  // A discover naming `gatewayId` at `priority` (announceWired()).
  String encodeDiscoverJsonNaming(const String& gatewayId, int priority, const char* link) const;
  void finishChoosing();
  String extractJsonString(const String& json, const char* key) const;
  int32_t extractJsonInt(const String& json, const char* key, int32_t fallback) const;
  bool extractJsonBool(const String& json, const char* key, bool fallback) const;

  void respondToProbe(const IPAddress& host);

  Storage* storage_ = nullptr;
  WifiManager* wifi_ = nullptr;
  WiFiUDP udp_;
  bool udpStarted_ = false;
  bool wasWifiConnected_ = false;
  bool attachedThisBoot_ = false;
  uint8_t uid_[6] = {0};
  String mode_ = "normal";
  String state_ = "idle";
  String gatewayId_;
  String gatewayName_;
  String streamHost_;
  String claimId_;
  String preferredGatewayId_;
  uint32_t transferDeadlineMs_ = 0;
  // Source of the findme_switch_gateway command (0 = none).
  IPAddress transferSourceIp_;
  String lastError_;
  uint16_t streamPort_ = kUdpStreamPort;
  int priority_ = 0;
  uint16_t seq_ = 1;
  uint32_t nextDiscoverMs_ = 0;
  uint32_t lastDiscoverMs_ = 0;
  // The best offer of the current round while choosing a relay
  // (FindMeOfferSelect.h); taken once the read window closes.
  bool hasCandidate_ = false;
  Offer candidate_;
  IPAddress candidateHost_;
  FindMeOfferRank candidateRank_;
  // The lease and which offers an attached device takes (FindMeOfferPolicy.h).
  FindMeOfferPolicy offerPolicy_{kFindMeSearchIntervalMs, kFindMeLeaseIntervalMs,
                                 kFindMeBeaconEveryN};
  uint32_t attachGeneration_ = 0;
  uint32_t lastSuccessMs_ = 0;
  uint32_t lastHeartbeatMs_ = 0;
  uint32_t cooldownUntilMs_ = 0;
  // findme_probe answers, throttled per source address (5 s each).
  struct ProbeSlot {
    uint32_t ip = 0;
    uint32_t lastMs = 0;
  };
  static constexpr uint8_t kProbeSlots = 4;
  ProbeSlot probeSlots_[kProbeSlots];
  String heartbeatLastError_;
};

}  // namespace nhos
