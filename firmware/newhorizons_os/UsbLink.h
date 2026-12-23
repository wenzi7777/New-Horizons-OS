#pragma once

// The USB link (spec/PROTOCOL.md 9): NH Studio / NH Pocket on the device's
// USB serial port. Frames (UsbFrameCodec.h) share the port with the
// plain-text log. While a host holds the link open, every sensor packet,
// heartbeat and time request goes over the cable (LinkedStreamTransport);
// commands arrive as the UDP envelope and are answered ack-then-result.
//
// Everything here runs on the main loop, as do the log prints, so a frame
// is never split by a log line from the same task.

#include <Arduino.h>

#include <functional>

#include "StreamTransport.h"
#include "UsbFrameCodec.h"

namespace nhos {

class ClockService;
class ControlServer;
class PowerManager;

class UsbLink {
 public:
  // Before Serial.begin(): room for a command and a burst of stream frames.
  static void configureSerialBuffers();

  void begin(ControlServer& control, ClockService& clock, PowerManager& power, const char* bootTransport);
  void service(uint32_t nowMs);

  bool open() const { return open_; }
  // False from the moment the bus went away until the link closes (the
  // 300 ms unplug debounce): stream frames fail then, which is the cable
  // being pulled, not the stream misbehaving.
  bool plugged() const { return unpluggedSinceMs_ == 0; }
  // The first moments after the link opened (the status LED's "switching to
  // USB" blink).
  // Signed: a caller's nowMs may predate openedAtMs_ (taken earlier in its own
  // task), which counts as still linking rather than wrapping to "long ago".
  bool linking(uint32_t nowMs) const {
    return open_ && static_cast<int32_t>(nowMs - openedAtMs_) < static_cast<int32_t>(kLinkingMs);
  }
  // Called when the link opens (with the host's relay id, "" from an older
  // host) and when it closes: the device goes quiet on its radio while
  // wired and comes back on it once unplugged.
  void setHooks(std::function<void(const String& relayId)> onOpen, std::function<void()> onClose) {
    onOpen_ = std::move(onOpen);
    onClose_ = std::move(onClose);
  }
  const String& relayId() const { return relayId_; }
  // A whole frame or nothing; false when the port's buffer has no room
  // (sensor data is lossy by design: the next frame comes soon).
  bool sendStream(const uint8_t* data, size_t len);
  bool sendTime(const uint8_t* data, size_t len);
  // Waits (bounded) for room: replies and link messages are not dropped.
  bool sendControl(const String& json);

  String statusJson() const;

 private:
  void handleFrame(uint8_t type, const uint8_t* body, size_t len, uint32_t nowMs, int64_t rxMonoUs);
  void handleLink(const String& json, uint32_t nowMs);
  void openLink(bool pauseCharge, uint32_t nowMs);
  void closeLink(const char* reason);
  void sendHello();
  // waitMs 0: the whole frame now or nothing. Otherwise waits up to waitMs
  // for room (a frame torn by the deadline is ended with a delimiter). After
  // a control frame times out, no write waits until one goes through again.
  bool writeFrame(uint8_t type, const uint8_t* body, size_t len, uint32_t waitMs);
  void serviceUnplug(uint32_t nowMs);

  static constexpr uint32_t kLinkingMs = 1500;
  std::function<void(const String&)> onOpen_;
  std::function<void()> onClose_;
  String relayId_;
  uint32_t openedAtMs_ = 0;
  uint32_t unpluggedSinceMs_ = 0;

  ControlServer* control_ = nullptr;
  ClockService* clock_ = nullptr;
  PowerManager* power_ = nullptr;
  const char* bootTransport_ = "wifi_udp";

  static constexpr size_t kRxCapacity = 2048;  // commands are small (UDP takes 512 B)
  uint8_t rx_[kRxCapacity];
  UsbFrameReader reader_{rx_, kRxCapacity};

  bool open_ = false;
  bool chargeHeld_ = false;
  uint32_t lastPingMs_ = 0;
  uint32_t opens_ = 0;
  uint32_t streamFrames_ = 0;
  uint32_t streamDrops_ = 0;
  uint32_t junkFrames_ = 0;
  uint32_t tornWrites_ = 0;
  // Control frames (ack, result, pong, hello) not sent, and how often the
  // host was found not reading (writeFrame()).
  uint32_t controlDrops_ = 0;
  uint32_t txStalls_ = 0;
  bool txStalled_ = false;
};

// The stream sink the scanner and heartbeat use: the USB link while a host
// holds it, the boot transport (UDP to a Gateway / ESP-NOW to a Hub)
// otherwise. Time requests travel as `time` frames on USB.
class LinkedStreamTransport : public StreamTransport {
 public:
  void attach(StreamTransport* base, UsbLink* usb) {
    base_ = base;
    usb_ = usb;
  }
  bool ready() const override;
  bool busy() const override;
  bool sendFrame(const uint8_t* data, size_t len) override;

 private:
  StreamTransport* base_ = nullptr;
  UsbLink* usb_ = nullptr;
};

}  // namespace nhos
