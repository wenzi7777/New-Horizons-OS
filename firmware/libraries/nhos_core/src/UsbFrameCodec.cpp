#include "UsbFrameCodec.h"

namespace nhos {

uint16_t usbCrc16(const uint8_t* data, size_t len, uint16_t crc) {
  for (size_t i = 0; i < len; ++i) {
    crc ^= static_cast<uint16_t>(data[i]) << 8;
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x8000) ? static_cast<uint16_t>((crc << 1) ^ kUsbCrcPoly) : static_cast<uint16_t>(crc << 1);
    }
  }
  return crc;
}

namespace {

// COBS-encodes one logical byte stream fed piecewise. `code_` is the index of
// the current block's length byte in `out_`.
class CobsWriter {
 public:
  CobsWriter(uint8_t* out, size_t cap) : out_(out), cap_(cap) {}

  bool begin() {
    if (!room(1)) return false;
    code_ = pos_++;
    run_ = 1;
    return true;
  }
  bool put(uint8_t byte) {
    if (byte == 0) {
      return close() && begin();
    }
    if (!room(1)) return false;
    out_[pos_++] = byte;
    if (++run_ == 0xFF) {
      return close() && begin();
    }
    return true;
  }
  bool close() {
    out_[code_] = run_;
    return true;
  }
  size_t pos() const { return pos_; }
  bool room(size_t n) const { return pos_ + n <= cap_; }
  void raw(uint8_t byte) { out_[pos_++] = byte; }

 private:
  uint8_t* out_;
  size_t cap_;
  size_t pos_ = 0;
  size_t code_ = 0;
  uint8_t run_ = 1;
};

}  // namespace

size_t usbEncodeFrame(uint8_t type, const uint8_t* body, size_t bodyLen, uint8_t* out, size_t cap) {
  if (bodyLen > kUsbMaxBody || cap < usbEncodedMaxLen(bodyLen) || (bodyLen > 0 && body == nullptr)) {
    return 0;
  }
  uint16_t crc = usbCrc16(&type, 1);
  crc = usbCrc16(body, bodyLen, crc);
  CobsWriter w(out, cap - 1);  // the closing delimiter is written last
  w.raw(kUsbFrameDelimiter);
  if (!w.begin() || !w.put(type)) return 0;
  for (size_t i = 0; i < bodyLen; ++i) {
    if (!w.put(body[i])) return 0;
  }
  if (!w.put(static_cast<uint8_t>(crc >> 8)) || !w.put(static_cast<uint8_t>(crc & 0xFF))) return 0;
  w.close();
  out[w.pos()] = kUsbFrameDelimiter;
  return w.pos() + 1;
}

bool usbDecodeFrame(uint8_t* buf, size_t len, uint8_t& type, const uint8_t*& body, size_t& bodyLen) {
  if (len < 2) return false;
  size_t in = 0;
  size_t out = 0;
  while (in < len) {
    const uint8_t code = buf[in++];
    if (code == 0) return false;
    const size_t run = static_cast<size_t>(code) - 1;
    if (in + run > len) return false;
    for (size_t i = 0; i < run; ++i) {
      buf[out++] = buf[in++];
    }
    // A block shorter than 254 data bytes ends in an (implicit) zero, except
    // the last block of the frame.
    if (code != 0xFF && in < len) {
      buf[out++] = 0;
    }
  }
  if (out < 3) return false;
  const uint16_t want = static_cast<uint16_t>((buf[out - 2] << 8) | buf[out - 1]);
  if (usbCrc16(buf, out - 2) != want) return false;
  type = buf[0];
  body = buf + 1;
  bodyLen = out - 3;
  return bodyLen <= kUsbMaxBody;
}

UsbFrameReader::Result UsbFrameReader::push(uint8_t byte) {
  if (byte != kUsbFrameDelimiter) {
    if (len_ < cap_) {
      buf_[len_++] = byte;
    } else if (!overflowed_) {
      overflowed_ = true;
      ++overflows_;
    }
    return Result::None;
  }
  const size_t len = len_;
  const bool overflowed = overflowed_;
  len_ = 0;
  overflowed_ = false;
  if (len == 0) return Result::None;  // back-to-back delimiters
  if (overflowed) return Result::Junk;
  if (usbDecodeFrame(buf_, len, type_, body_, bodyLen_)) return Result::Frame;
  return Result::Junk;
}

}  // namespace nhos
