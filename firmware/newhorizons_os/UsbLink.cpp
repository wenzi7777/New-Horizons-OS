#include "UsbLink.h"

#include <esp_timer.h>

#include "BoardConfig.h"
#include "ClockService.h"
#include "Config.h"
#include "ControlServer.h"
#include "JsonUtils.h"
#include "PowerManager.h"
#include "TimeWireConstants.h"

namespace nhos {

namespace {

// Bytes read per service() pass, so a flood cannot hold the loop.
constexpr size_t kMaxReadPerPass = 2048;
// One pass stops handling frames after this long (and after any command):
// the rest stays in the port's RX buffer for the next pass. v2.11.0 handled
// every frame in 2 KB in one pass; with a host that had stopped reading,
// each reply and log line waited on the full TX buffer and one pass ran past
// the 5 s task watchdog (TIA-CTL 7960, 2026-12-17).
constexpr uint32_t kPassBudgetMs = 20;
// A reply that cannot be written within this long is abandoned (torn): the
// host has stopped reading. The host retries its command.
constexpr uint32_t kControlWriteDeadlineMs = 250;
// A sensor frame waits this long for room in the port's buffer before it is
// dropped. beta.1 dropped it whenever the buffer was momentarily short
// (availableForWrite() also reads 0 while the USB driver holds its lock), and
// most frames never left (Studio showed "not streaming").
constexpr uint32_t kStreamWriteDeadlineMs = 4;
// Native USB: the cable counts as pulled once the bus is gone this long.
constexpr uint32_t kUnplugDebounceMs = 300;
// Frames up to this size are encoded on the stack; bigger ones (status,
// file chunks) on the heap.
constexpr size_t kStackFrame = 1536;
// Port buffers: a large reply drains at USB speed while the loop waits on
// it; the stream needs a few frames of slack.
constexpr size_t kTxBuffer = 4096;
constexpr size_t kRxBuffer = 1024;

#if NHOS_BOARD_HAS_NATIVE_USB
constexpr uint32_t kMaxRateBps = 8000000;  // full-speed USB CDC, nominal
#else
constexpr uint32_t kMaxRateBps = kUsbUartBaud;
#endif

}  // namespace

void UsbLink::configureSerialBuffers() {
  Serial.setRxBufferSize(kRxBuffer);
  Serial.setTxBufferSize(kTxBuffer);
}

void UsbLink::begin(ControlServer& control, ClockService& clock, PowerManager& power, const char* bootTransport) {
  control_ = &control;
  clock_ = &clock;
  power_ = &power;
  bootTransport_ = bootTransport;
}

void UsbLink::service(uint32_t nowMs) {
  size_t budget = kMaxReadPerPass;
  // Elapsed time only (micros(): nowMs stays the one time the pass's frames
  // are stamped with, see below).
  const uint32_t passStartedUs = micros();
  while (budget-- > 0 && Serial.available() > 0) {
    const int c = Serial.read();
    if (c < 0) {
      break;
    }
    const auto result = reader_.push(static_cast<uint8_t>(c));
    if (result == UsbFrameReader::Result::Frame) {
      const bool command = reader_.type() == kUsbTypeCommand;
      handleFrame(reader_.type(), reader_.body(), reader_.bodyLen(), nowMs, esp_timer_get_time());
      // A command (ack, run, result) is a pass's worth; so is any time spent
      // waiting on the port. The reader keeps a half-read frame across passes.
      if (command || micros() - passStartedUs >= kPassBudgetMs * 1000UL) {
        break;
      }
    } else if (result == UsbFrameReader::Result::Junk) {
      ++junkFrames_;
    }
  }
  // Every time in a pass is this pass's nowMs (frames are stamped with it
  // too): v2.10.0 stamped pings with a fresh millis(), later than nowMs, and
  // the unsigned difference wrapped to ~4e9 -- every link closed ~0.1 s after
  // it opened (seen on v1.0.F, whose frames trickle in at 115200).
  if (open_ && nowMs - lastPingMs_ > kUsbLinkTimeoutMs) {
    closeLink("ping_timeout");
  }
  serviceUnplug(nowMs);
}

void UsbLink::serviceUnplug(uint32_t nowMs) {
#if NHOS_BOARD_HAS_NATIVE_USB && ARDUINO_USB_MODE
  // The ping timeout (3 s) also covers this; the bus state is sooner.
  if (!open_ || HWCDC::isPlugged()) {
    unpluggedSinceMs_ = 0;
    return;
  }
  if (unpluggedSinceMs_ == 0) {
    unpluggedSinceMs_ = nowMs == 0 ? 1 : nowMs;
  } else if (nowMs - unpluggedSinceMs_ >= kUnplugDebounceMs) {
    unpluggedSinceMs_ = 0;
    closeLink("unplugged");
  }
#else
  (void)nowMs;
#endif
}

void UsbLink::handleFrame(uint8_t type, const uint8_t* body, size_t len, uint32_t nowMs, int64_t rxMonoUs) {
  switch (type) {
    case kUsbTypeLink:
      handleLink(String(reinterpret_cast<const char*>(body), len), nowMs);
      break;
    case kUsbTypeCommand:
      if (control_) {
        control_->serviceUsbCommand(body, len, *this);
      }
      break;
    case kUsbTypeTime:
      if (open_ && clock_ && len == kEspNowTimeRespLen && body[0] == kEspNowTimeRespMagic) {
        clock_->onGatewayTimeResponse(body, len, rxMonoUs);
      }
      break;
    default:
      ++junkFrames_;  // not ours to receive
      break;
  }
}

void UsbLink::handleLink(const String& json, uint32_t nowMs) {
  const String op = jsonExtractString(json, "op");
  if (op == "open") {
    bool pauseCharge = false;
    jsonExtractBool(json, "pause_charge", pauseCharge);
    const String relayId = jsonExtractString(json, "relay_id");
    if (!relayId.isEmpty()) {
      relayId_ = relayId;
    }
    openLink(pauseCharge, nowMs);
    sendHello();
  } else if (op == "ping") {
    lastPingMs_ = nowMs;
    if (!open_) {
      // The device rebooted under an open port: tell the host to open again.
      // A link frame (beta.1 sent it as control, which the host never acted on).
      static const char kClosed[] = "{\"op\":\"closed\"}";
      writeFrame(kUsbTypeLink, reinterpret_cast<const uint8_t*>(kClosed), sizeof(kClosed) - 1, kControlWriteDeadlineMs);
      return;
    }
    String pong = F("{\"op\":\"pong\",\"charge_paused\":");
    pong += chargeHeld_ ? "true" : "false";
    pong += '}';
    writeFrame(kUsbTypeLink, reinterpret_cast<const uint8_t*>(pong.c_str()), pong.length(), kControlWriteDeadlineMs);
  } else if (op == "close") {
    closeLink("host_closed");
  }
}

void UsbLink::openLink(bool pauseCharge, uint32_t nowMs) {
  lastPingMs_ = nowMs;
  if (!open_) {
    open_ = true;
    ++opens_;
    openedAtMs_ = nowMs;
    unpluggedSinceMs_ = 0;
    // The port's TX timeout stays 0 (setup()): writeFrame() waits for room
    // itself, bounded, and a log line must never wait. v2.11.0 set 4 ms here,
    // and HWCDC retries a full buffer 20 times per write(), so every log print
    // could hold the loop 80 ms while the host was not reading.
    txStalled_ = false;
    Serial.print(F("usb_link_open relay="));
    Serial.println(relayId_);
    if (onOpen_) {
      onOpen_(relayId_);
    }
  }
  if (pauseCharge != chargeHeld_ && power_) {
    power_->setUsbChargeHold(pauseCharge);
    chargeHeld_ = pauseCharge;
  }
  if (clock_) {
    clock_->requestSync(true);  // the time server is now the host
  }
}

void UsbLink::closeLink(const char* reason) {
  if (!open_) {
    return;
  }
  open_ = false;
  if (chargeHeld_ && power_) {
    power_->setUsbChargeHold(false);
  }
  chargeHeld_ = false;
  Serial.print(F("usb_link_closed reason="));
  Serial.println(reason);
#if NHOS_BOARD_HAS_NATIVE_USB && ARDUINO_USB_MODE
  Serial.setTxTimeoutMs(0);
#endif
  if (onClose_) {
    onClose_();
  }
  if (clock_) {
    clock_->requestSync(true);  // back to the boot transport's server
  }
}

void UsbLink::sendHello() {
  if (!control_) {
    return;
  }
  const String uid = control_->deviceUidString();
  String hello;
  hello.reserve(384);
  bool first = true;
  hello += '{';
  jsonStringField(hello, "device_uid", uid, first);
  jsonStringField(hello, "device_name", String("NHOS-") + uid, first);
  jsonStringField(hello, "hardware_model", kHardwareModel, first);
  jsonStringField(hello, "firmware_version", kFirmwareVersion, first);
  jsonStringField(hello, "transport", bootTransport_, first);
  jsonBoolField(hello, "native_usb", NHOS_BOARD_HAS_NATIVE_USB != 0, first);
  jsonUnsignedField(hello, "max_rate_bps", kMaxRateBps, first);
  jsonBoolField(hello, "charge_paused", chargeHeld_, first);
  // The radio is off while wired (PROTOCOL.md 9).
  jsonBoolField(hello, "radio_off", true, first);
  // usb_clean: readings are not disturbed by USB power. No board yet
  // (spec/PROTOCOL.md 9); the host warns while it is false.
  jsonRawField(hello, "link_caps", F("{\"stream\":true,\"usb_clean\":false}"), first);
  hello += '}';
  writeFrame(kUsbTypeHello, reinterpret_cast<const uint8_t*>(hello.c_str()), hello.length(), kControlWriteDeadlineMs);
}

bool UsbLink::sendStream(const uint8_t* data, size_t len) {
  if (!open_) {
    return false;
  }
  const bool sent = writeFrame(kUsbTypeStream, data, len, kStreamWriteDeadlineMs);
  if (sent) {
    ++streamFrames_;
  } else {
    ++streamDrops_;
  }
  return sent;
}

bool UsbLink::sendTime(const uint8_t* data, size_t len) {
  return open_ && writeFrame(kUsbTypeTime, data, len, kStreamWriteDeadlineMs);
}

bool UsbLink::sendControl(const String& json) {
  return writeFrame(kUsbTypeControl, reinterpret_cast<const uint8_t*>(json.c_str()), json.length(), kControlWriteDeadlineMs);
}

bool UsbLink::writeFrame(uint8_t type, const uint8_t* body, size_t len, uint32_t waitMs) {
  // The host stopped reading (a wait already ran out): until a frame goes
  // through again, nothing waits. Each wait is bounded, but a pass may write
  // many frames, and their waits must not add up to the task watchdog.
  if (txStalled_) {
    waitMs = 0;
  }
  const size_t cap = usbEncodedMaxLen(len);
  uint8_t stackBuf[kStackFrame];
  uint8_t* buf = cap <= sizeof(stackBuf) ? stackBuf : static_cast<uint8_t*>(malloc(cap));
  if (buf == nullptr) {
    return false;
  }
  const size_t n = usbEncodeFrame(type, body, len, buf, cap);
  bool ok = n > 0;
  if (ok && waitMs == 0) {
    // All or nothing: a partial write would tear the frame.
    ok = static_cast<size_t>(Serial.availableForWrite()) >= n && Serial.write(buf, n) == n;
    if (!ok && type != kUsbTypeStream) {
      ++controlDrops_;
    }
  } else if (ok) {
    size_t done = 0;
    const uint32_t started = millis();
    while (done < n) {
      const int room = Serial.availableForWrite();
      if (room > 0) {
        const size_t chunk = min(static_cast<size_t>(room), n - done);
        const size_t wrote = Serial.write(buf + done, chunk);
        done += wrote;
        if (wrote > 0) {
          continue;
        }
      }
      // No room, or the driver took nothing (its lock is busy): wait, bounded.
      if (millis() - started > waitMs) {
        break;
      }
      if (waitMs > kStreamWriteDeadlineMs) {
        delay(1);
      } else {
        delayMicroseconds(100);
      }
    }
    ok = done == n;
    if (!ok) {
      if (done > 0) {
        ++tornWrites_;
        // End the torn frame now, so the next one starts clean.
        Serial.write(kUsbFrameDelimiter);
      }
      if (type != kUsbTypeStream) {
        ++controlDrops_;
        // A control frame waited its full deadline: the host is not reading.
        // (A stream frame's 4 ms is too short to tell.)
        txStalled_ = true;
        ++txStalls_;
      }
    }
  }
  if (ok) {
    txStalled_ = false;
  }
  if (buf != stackBuf) {
    free(buf);
  }
  return ok;
}

String UsbLink::statusJson() const {
  String out;
  out.reserve(200);
  bool first = true;
  out += '{';
  jsonBoolField(out, "open", open_, first);
  jsonBoolField(out, "charge_paused", chargeHeld_, first);
  jsonUnsignedField(out, "opens", opens_, first);
  jsonUnsignedField(out, "stream_frames", streamFrames_, first);
  jsonUnsignedField(out, "stream_drops", streamDrops_, first);
  jsonUnsignedField(out, "junk_frames", junkFrames_, first);
  jsonUnsignedField(out, "control_drops", controlDrops_, first);
  jsonUnsignedField(out, "tx_stalls", txStalls_, first);
  jsonBoolField(out, "tx_stalled", txStalled_, first);
  jsonUnsignedField(out, "rx_overflows", reader_.overflows(), first);
  jsonUnsignedField(out, "torn_writes", tornWrites_, first);
  jsonStringField(out, "relay_id", relayId_, first);
  out += '}';
  return out;
}

bool LinkedStreamTransport::ready() const {
  if (usb_ && usb_->open()) {
    return true;
  }
  return base_ != nullptr && base_->ready();
}

bool LinkedStreamTransport::busy() const {
  // The cable takes a frame at once.
  return !(usb_ && usb_->open()) && base_ != nullptr && base_->busy();
}

bool LinkedStreamTransport::sendFrame(const uint8_t* data, size_t len) {
  if (usb_ && usb_->open()) {
    if (len == kEspNowTimeReqLen && data[0] == kEspNowTimeReqMagic) {
      return usb_->sendTime(data, len);
    }
    return usb_->sendStream(data, len);
  }
  return base_ != nullptr && base_->sendFrame(data, len);
}

}  // namespace nhos
