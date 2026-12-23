#pragma once

// StreamTransport implementation over ESP-NOW. Unlike UdpStreamTransport,
// sendFrame() does NOT transmit immediately -- it only buffers one frame and
// refuses another until that one has started (busy()); the backlog waits in
// MatrixScanner's queue. Actual transmission only happens from service(), and only once
// EspNowPairing reports a POLL was received -- this device must stay
// purely reactive to the Hub's polling, never send on its own timer (see
// EspNowPairing.h / EspNowHubManager.h for why: real-hardware testing
// showed independently-timed sends collide even when each device
// individually "obeys" a pre-assigned time slot).
//
// A fragment must not be handed to the driver while the ADC is being read.
// Measured 2026-12-24 (v2.0.F, 14x13, 60 FPS) with esp_now_send() called from
// a timer or a task of its own during the scan: about 9 % of the fragments were
// not delivered instead of 0.2 %, and within seconds to a minute the radio
// stopped sending for good (ESP_ERR_ESPNOW_NO_MEM until a restart). Only the
// handover is sensitive: once the driver has the packet, reading on while it
// waits for the air does no harm. So service() runs on the main loop, between
// scans and in the scan's own gaps between two columns, where the scan pauses
// for the handover (newhorizons_os.ino espNowScanGap()). Without the gaps a
// frame's four fragments took several passes behind 13 ms auto-range scans,
// and 24 of 60 frames a second arrived.

#include "Config.h"
#include "EspNowFrame.h"
#include "EspNowPairing.h"
#include "StreamTransport.h"

namespace nhos {

class AirtimeArbiter;

class EspNowStreamTransport : public StreamTransport {
 public:
  void attach(EspNowPairing& pairing);
  void setArbiter(AirtimeArbiter* arbiter) { arbiter_ = arbiter; }

  bool ready() const override;
  bool busy() const override { return hasBufferedFrame_; }
  // False while busy(): the caller keeps the frame (or counts it as lost).
  bool sendFrame(const uint8_t* data, size_t len) override;

  // Sends at most one fragment: the next of the frame in flight, or the first
  // of the buffered frame once a POLL has been received.
  void service();

  // Frames given up part-way because the driver refused a fragment.
  uint32_t lostFrames() const { return lostFrames_; }

 private:
  EspNowPairing* pairing_ = nullptr;
  AirtimeArbiter* arbiter_ = nullptr;

  uint8_t frameBuffer_[kMaxPacketBytes];
  size_t frameBufferLen_ = 0;
  bool hasBufferedFrame_ = false;
  uint16_t frameId_ = 0;
  uint32_t lostFrames_ = 0;

  // Pacing state for the fragments of the frame currently being sent --
  // firing them all back-to-back saturates ESP-NOW's internal TX queue
  // (~60% ESP_ERR_ESPNOW_NO_MEM observed in spike testing without
  // pacing); see firmware/spikes/README.md.
  EspNowFragment pendingFrags_[kEspNowDataFragCount];
  uint8_t pendingCount_ = 0;
  uint8_t pendingSent_ = 0;
  uint32_t nextFragDueUs_ = 0;
  uint32_t fragIntervalUs_ = 0;
};

}  // namespace nhos
