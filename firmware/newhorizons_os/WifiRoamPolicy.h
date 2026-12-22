#pragma once

#include <stdint.h>

// When to look for a better access point of the same network (a mesh, or
// several APs with one SSID), and when to change to it.
//
// The ESP32 never leaves an AP by itself while its beacons still arrive. A
// device carried across the lab kept a node at -88 dBm with another one in
// front of it: 26-37 of 60 frames a second got out (A6DC, 2026-12-22).
//
// A scan leaves the channel for a moment and a change drops the link for
// about a second, so both need a link that has been weak for a while, and a
// search that found nothing better waits longer each time.
//
// Plain C++ (no Arduino) so tests_native exercises it.

namespace nhos {

class WifiRoamPolicy {
 public:
  static constexpr int kWeakDbm = -75;
  static constexpr int kBetterDb = 8;
  static constexpr uint32_t kSampleMs = 1000;
  static constexpr uint32_t kWeakForMs = 8000;
  static constexpr uint32_t kLostForMs = 10000;
  static constexpr uint32_t kFirstRetryMs = 60000;
  static constexpr uint32_t kMaxRetryMs = 600000;

  // Once per loop pass while connected; true: scan now. rssi 0 = unknown.
  // takeSample(): reading the RSSI is a driver call, so once a second only.
  bool takeSample(uint32_t nowMs) {
    if (sampled_ && nowMs - sampleMs_ < kSampleMs) {
      return false;
    }
    sampled_ = true;
    sampleMs_ = nowMs;
    return true;
  }
  bool shouldScan(int rssi, uint32_t nowMs) {
    if (rssi == 0) {
      return false;
    }
    smooth_ = smooth_ == 0.0f ? rssi : smooth_ + 0.3f * (rssi - smooth_);
    if (smooth_ > kWeakDbm) {
      weak_ = false;
      if (smooth_ > kWeakDbm + kBetterDb) {
        retryMs_ = 0;  // a good link again: the next weak spell starts fresh
      }
      return false;
    }
    if (!weak_) {
      weak_ = true;
      weakSinceMs_ = nowMs;
    }
    if (nowMs - weakSinceMs_ < kWeakForMs || (retryMs_ != 0 && nowMs - scanMs_ < retryMs_)) {
      return false;
    }
    scanMs_ = nowMs;
    retryMs_ = retryMs_ == 0 ? kFirstRetryMs : (retryMs_ * 2 > kMaxRetryMs ? kMaxRetryMs : retryMs_ * 2);
    return true;
  }
  // bestRssi: the strongest other AP of this network (0 = none).
  bool shouldMove(int bestRssi) const { return bestRssi != 0 && bestRssi >= smooth_ + kBetterDb; }
  // The relay stopped answering while Wi-Fi still says connected: the AP may
  // carry nothing (WifiApAvoid.h). True: ask the router, and leave if it is
  // silent too -- the relay may just have been closed. Backs off like the
  // search above.
  bool shouldLeave(bool relayLost, uint32_t nowMs) {
    if (!relayLost) {
      if (lost_) {
        lost_ = false;
        foundMs_ = nowMs;
      }
      if (leaveRetryMs_ != 0 && nowMs - foundMs_ >= kFirstRetryMs) {
        leaveRetryMs_ = 0;
      }
      return false;
    }
    if (!lost_) {
      lost_ = true;
      lostSinceMs_ = nowMs;
    }
    if (nowMs - lostSinceMs_ < kLostForMs || (leaveRetryMs_ != 0 && nowMs - leaveMs_ < leaveRetryMs_)) {
      return false;
    }
    leaveMs_ = nowMs;
    leaveRetryMs_ = leaveRetryMs_ == 0 ? kFirstRetryMs : (leaveRetryMs_ * 2 > kMaxRetryMs ? kMaxRetryMs : leaveRetryMs_ * 2);
    return true;
  }
  // The link changed (moved, or lost and found): its RSSI starts over. The
  // retry wait stays, so two APs of similar strength cannot trade the device.
  void linkChanged() {
    smooth_ = 0.0f;
    weak_ = false;
  }

 private:
  bool sampled_ = false;
  uint32_t sampleMs_ = 0;
  float smooth_ = 0.0f;
  bool weak_ = false;
  uint32_t weakSinceMs_ = 0;
  uint32_t scanMs_ = 0;
  uint32_t retryMs_ = 0;
  bool lost_ = false;
  uint32_t lostSinceMs_ = 0;
  uint32_t foundMs_ = 0;
  uint32_t leaveMs_ = 0;
  uint32_t leaveRetryMs_ = 0;
};

}  // namespace nhos
