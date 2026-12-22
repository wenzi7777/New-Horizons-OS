#pragma once

#include <stdint.h>

// What happens when the network refuses a frame, and when that is worth the
// yellow light. Plain C++ (no Arduino) so tests_native exercises it.
//
// Wi-Fi stalls now and then for up to seconds: its few TX buffers fill and
// every sendto() fails until the air clears. The packet waits in the ring and
// is tried again, but each try used to count as a failure (one 2.3 s stall
// read as 1208 failures for 139 lost frames, A6DC 2026-12-22), and the light
// flashed for a refusal the next try made good.

namespace nhos {

// The retries of the ring's oldest packet.
class SendStall {
 public:
  static constexpr uint32_t kRetryGapUs = 2000;

  bool mayTry(uint32_t nowUs) const {
    return !stalled_ || static_cast<int32_t>(nowUs - lastTryUs_) >= static_cast<int32_t>(kRetryGapUs);
  }
  void refused(uint32_t nowUs, int err) {
    if (!stalled_) {
      stalled_ = true;
      startUs_ = nowUs;
      ++stalls_;
    }
    ++refusals_;
    lastTryUs_ = nowUs;
    lastErrno_ = err;
    noteLength(nowUs);
  }
  void sent(uint32_t nowUs) {
    if (stalled_) {
      noteLength(nowUs);
      stalled_ = false;
    }
  }
  uint32_t stalls() const { return stalls_; }
  uint32_t refusals() const { return refusals_; }
  uint32_t longestUs() const { return longestUs_; }
  int lastErrno() const { return lastErrno_; }

 private:
  void noteLength(uint32_t nowUs) {
    const uint32_t us = nowUs - startUs_;
    longestUs_ = us > longestUs_ ? us : longestUs_;
  }
  bool stalled_ = false;
  uint32_t startUs_ = 0;
  uint32_t lastTryUs_ = 0;
  uint32_t stalls_ = 0;
  uint32_t refusals_ = 0;
  uint32_t longestUs_ = 0;
  int lastErrno_ = 0;
};

// The yellow light: a frame that never left the device, or scans that keep
// running past their interval. One long scan loses nothing and stays quiet.
class StreamWarning {
 public:
  static constexpr uint32_t kOverrunWindowMs = 5000;
  static constexpr uint32_t kOverrunsToWarn = 3;

  // True when this pass should show the warning. attached: a receiver exists;
  // settling: it was only just found (its first frames may fail).
  bool update(uint32_t lostFrames, uint32_t overruns, bool attached, bool settling, uint32_t nowMs) {
    const bool lost = lostFrames != lost_;
    lost_ = lostFrames;
    if (!attached) {
      windowOverruns_ = overruns;
      windowMs_ = nowMs;
      return false;
    }
    if (nowMs - windowMs_ >= kOverrunWindowMs) {
      windowOverruns_ = overruns;
      windowMs_ = nowMs;
    }
    const bool late = overruns - windowOverruns_ >= kOverrunsToWarn;
    if (late) {
      windowOverruns_ = overruns;
      windowMs_ = nowMs;
    }
    const bool warn = late || (lost && !settling);
    count_ += warn ? 1 : 0;
    return warn;
  }
  uint32_t count() const { return count_; }

 private:
  uint32_t lost_ = 0;
  uint32_t windowOverruns_ = 0;
  uint32_t windowMs_ = 0;
  uint32_t count_ = 0;
};

}  // namespace nhos
