#include "EspNowStreamTransport.h"

#include <Arduino.h>
#include <cstring>
#include <esp_now.h>

#include "AirtimeArbiter.h"

namespace nhos {

namespace {
// Nominal window a paced fragment burst is spread across. Well inside the
// Hub's kHubPollTimeoutUs (30ms in EspNowHubManager.h) and a 60 FPS frame
// (16.7 ms), so the Hub can poll for the next frame before that one is due.
constexpr uint32_t kSendWindowUs = 6000;
// A send callback later than this is not coming.
constexpr int32_t kSendCallbackTimeoutUs = 50000;
}  // namespace

void EspNowStreamTransport::attach(EspNowPairing& pairing) { pairing_ = &pairing; }

bool EspNowStreamTransport::ready() const {
  return pairing_ != nullptr && pairing_->hasHub();
}

bool EspNowStreamTransport::sendFrame(const uint8_t* data, size_t len) {
  if (len > sizeof(frameBuffer_) || busy()) {
    return false;
  }
  memcpy(frameBuffer_, data, len);
  frameBufferLen_ = len;
  hasBufferedFrame_ = true;
  return true;
}

void EspNowStreamTransport::service() {
  if (pairing_ == nullptr || arbiter_ == nullptr) return;
  const uint32_t nowUs = micros();

  if (pendingSent_ >= pendingCount_) {
    // A frame already started is finished even when a command arrives: the Hub
    // needs all of its fragments. A new one waits for the reply.
    if (!hasBufferedFrame_ || !arbiter_->canClaim(AirtimeClass::SensorStream) ||
        !pairing_->consumePollPending()) {
      return;
    }
    hasBufferedFrame_ = false;
    pendingCount_ = EspNowFragmenter::fragment(frameBuffer_, frameBufferLen_, frameId_++,
                                                kEspNowFragTypeData, pendingFrags_,
                                                kEspNowDataFragCount);
    pendingSent_ = 0;
    if (pendingCount_ == 0) return;
    fragIntervalUs_ = kSendWindowUs / pendingCount_;
    nextFragDueUs_ = nowUs;
  }

  const int32_t overdueUs = static_cast<int32_t>(nowUs - nextFragDueUs_);
  if (overdueUs < 0) return;
  // One packet in the driver at a time.
  if (!arbiter_->quiet()) {
    if (overdueUs < kSendCallbackTimeoutUs) return;
    arbiter_->forgetInFlight();
  }
  // Own pacing state machine (hardware-tuned), so fragments go out one
  // at a time through the arbiter rather than as a burst.
  if (arbiter_->send(AirtimeClass::SensorStream, pairing_->hubMac(),
                     pendingFrags_[pendingSent_].bytes,
                     pendingFrags_[pendingSent_].len) != ESP_OK) {
    // The rest is no use to the Hub without this one.
    pendingSent_ = pendingCount_ = 0;
    ++lostFrames_;
    return;
  }
  ++pendingSent_;
  nextFragDueUs_ = nowUs + fragIntervalUs_;
}

}  // namespace nhos
