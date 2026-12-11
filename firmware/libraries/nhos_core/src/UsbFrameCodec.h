#pragma once

// USB link framing (spec/PROTOCOL.md 9), shared by the firmware and the
// host-native tests; the TypeScript twin is ts/packages/core/src/wired/codec.ts
// and spec/fixtures/usb_frames.json pins the two together.
//
//   0x00 | COBS( type u8 | body | CRC-16/CCITT-FALSE u16 big-endian ) | 0x00
//
// The CRC covers type + body. COBS removes every 0x00 from the frame, so
// the delimiter can never appear inside one, and the plain-text log that
// shares the port (which never contains 0x00) stays readable: a reader
// treats whatever does not decode as log text.
//
// Pure C++: no Arduino types, so tests_native builds it on the host.

#include <stddef.h>
#include <stdint.h>

#include "UsbLinkWireConstants.h"

namespace nhos {

uint16_t usbCrc16(const uint8_t* data, size_t len, uint16_t crc = kUsbCrcInit);

// Upper bound of usbEncodeFrame()'s output for a body of `bodyLen` bytes.
constexpr size_t usbEncodedMaxLen(size_t bodyLen) {
  // type + body + crc, one COBS overhead byte per 254, one leading, two delimiters.
  return (bodyLen + 3) + (bodyLen + 3) / 254 + 1 + 2;
}

// Writes the whole frame, both delimiters included. Returns its length, or
// 0 when `cap` is too small or the body is over kUsbMaxBody.
size_t usbEncodeFrame(uint8_t type, const uint8_t* body, size_t bodyLen, uint8_t* out, size_t cap);

// Decodes the COBS bytes found between two delimiters (delimiters not
// included) in place. On success returns true and sets type/body/bodyLen
// (body points into `buf`). False: not a frame (log text, a torn frame, a
// CRC mismatch).
bool usbDecodeFrame(uint8_t* buf, size_t len, uint8_t& type, const uint8_t*& body, size_t& bodyLen);

// Byte-at-a-time receiver over a caller-owned buffer.
class UsbFrameReader {
 public:
  UsbFrameReader(uint8_t* buffer, size_t capacity) : buf_(buffer), cap_(capacity) {}

  enum class Result : uint8_t { None, Frame, Junk };

  // Result::Frame: type()/body()/bodyLen() are valid until the next push().
  // Result::Junk: bytes between delimiters that were not a frame (on the
  // device: a torn frame or noise; counted, otherwise ignored).
  Result push(uint8_t byte);

  uint8_t type() const { return type_; }
  const uint8_t* body() const { return body_; }
  size_t bodyLen() const { return bodyLen_; }
  uint32_t overflows() const { return overflows_; }

 private:
  uint8_t* buf_;
  size_t cap_;
  size_t len_ = 0;
  bool overflowed_ = false;
  uint32_t overflows_ = 0;
  uint8_t type_ = 0;
  const uint8_t* body_ = nullptr;
  size_t bodyLen_ = 0;
};

}  // namespace nhos
