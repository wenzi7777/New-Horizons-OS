#pragma once

#include <stdint.h>
#include <string.h>

// Access points that let the device join and then carry nothing.
//
// One node of a mesh gave a TIA-CTL v2.0.F no address and answered 0 of 10
// pings at -57 dBm, while the next node, 16 dB weaker, answered all of them;
// another board worked on the first node at the same time (A6DC, 2026-12-23).
// Picking the strongest AP brought the device back to it at every start.
//
// An AP that failed ranks below every other one for a while, longer each time
// it fails again. It stays usable: with nothing else in reach it is still
// chosen. Kept in RAM only.
//
// Plain C++ (no Arduino) so tests_native exercises it.

namespace nhos {

class WifiApAvoid {
 public:
  static constexpr uint32_t kFirstMs = 10UL * 60UL * 1000UL;
  static constexpr uint32_t kMaxMs = 6UL * 60UL * 60UL * 1000UL;
  // Weaker than this is not worth leaving another AP for.
  static constexpr int kUsableDbm = -85;

  // The AP failed. No effect while it is being avoided already: one episode
  // can be noticed in more than one place.
  void failed(const uint8_t bssid[6], uint32_t nowMs) {
    Entry* e = find(bssid);
    if (e == nullptr) {
      e = &entries_[next_];
      next_ = (next_ + 1) % kEntries;
      *e = Entry{};
      memcpy(e->bssid, bssid, sizeof(e->bssid));
    } else if (active(*e, nowMs)) {
      return;
    }
    e->forMs = e->forMs == 0 ? kFirstMs : (e->forMs >= kMaxMs / 2 ? kMaxMs : e->forMs * 2);
    e->sinceMs = nowMs;
    e->expired = false;
    e->used = true;
  }
  // It carried data for a while: forget what happened before.
  void worked(const uint8_t bssid[6]) {
    Entry* e = find(bssid);
    if (e != nullptr) {
      *e = Entry{};
    }
  }
  bool avoided(const uint8_t bssid[6], uint32_t nowMs) {
    Entry* e = find(bssid);
    return e != nullptr && active(*e, nowMs);
  }
  // Higher is better; any AP in good standing beats any avoided one.
  int rank(const uint8_t bssid[6], int rssi, uint32_t nowMs) {
    return avoided(bssid, nowMs) ? rssi - 1000 : rssi;
  }
  void clear() {
    for (Entry& e : entries_) {
      e = Entry{};
    }
    next_ = 0;
  }

 private:
  static constexpr int kEntries = 4;
  struct Entry {
    uint8_t bssid[6] = {0};
    bool used = false;
    bool expired = false;  // stays expired across the millis() wrap
    uint32_t sinceMs = 0;
    uint32_t forMs = 0;
  };
  Entry* find(const uint8_t bssid[6]) {
    for (Entry& e : entries_) {
      if (e.used && memcmp(e.bssid, bssid, sizeof(e.bssid)) == 0) {
        return &e;
      }
    }
    return nullptr;
  }
  static bool active(Entry& e, uint32_t nowMs) {
    if (!e.expired && nowMs - e.sinceMs >= e.forMs) {
      e.expired = true;
    }
    return !e.expired;
  }
  Entry entries_[kEntries];
  int next_ = 0;
};

}  // namespace nhos
