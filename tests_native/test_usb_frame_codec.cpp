// Checks UsbFrameCodec against spec/fixtures/usb_frames.json, which the
// TypeScript codec (ts/packages/core/test/wired.test.ts) reads too.
#include <cstdio>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include "UsbFrameCodec.h"

namespace {

int failures = 0;

void expect(bool condition, const std::string& what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
  }
}

std::vector<uint8_t> unhex(const std::string& hex) {
  std::vector<uint8_t> out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    out.push_back(static_cast<uint8_t>(std::stoi(hex.substr(i, 2), nullptr, 16)));
  }
  return out;
}

struct Seen {
  std::vector<std::vector<uint8_t>> bodies;
  std::vector<uint8_t> types;
  int junk = 0;
};

Seen readAll(const std::vector<uint8_t>& bytes, size_t cap = 4096) {
  std::vector<uint8_t> buffer(cap);
  nhos::UsbFrameReader reader(buffer.data(), buffer.size());
  Seen seen;
  for (uint8_t b : bytes) {
    const auto r = reader.push(b);
    if (r == nhos::UsbFrameReader::Result::Frame) {
      seen.types.push_back(reader.type());
      seen.bodies.emplace_back(reader.body(), reader.body() + reader.bodyLen());
    } else if (r == nhos::UsbFrameReader::Result::Junk) {
      ++seen.junk;
    }
  }
  return seen;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s path/to/usb_frames.json\n", argv[0]);
    return 2;
  }
  std::ifstream file(argv[1]);
  if (!file) {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 2;
  }
  std::stringstream buffer;
  buffer << file.rdbuf();
  const std::string json = buffer.str();

  const std::regex frameRe(
      R"re(\{\s*"name":\s*"([^"]+)",\s*"type":\s*(\d+),\s*"body_hex":\s*"([0-9a-f]*)",\s*"frame_hex":\s*"([0-9a-f]*)")re");
  int frames = 0;
  for (auto it = std::sregex_iterator(json.begin(), json.end(), frameRe); it != std::sregex_iterator(); ++it) {
    ++frames;
    const std::string name = (*it)[1];
    const uint8_t type = static_cast<uint8_t>(std::stoi((*it)[2]));
    const auto body = unhex((*it)[3]);
    const auto want = unhex((*it)[4]);

    std::vector<uint8_t> out(nhos::usbEncodedMaxLen(body.size()));
    const size_t n = nhos::usbEncodeFrame(type, body.data(), body.size(), out.data(), out.size());
    out.resize(n);
    expect(out == want, "encode " + name);
    expect(nhos::usbEncodedMaxLen(body.size()) >= want.size(), "max len " + name);
    std::vector<uint8_t> tooSmall(nhos::usbEncodedMaxLen(body.size()) - 1);
    expect(nhos::usbEncodeFrame(type, body.data(), body.size(), tooSmall.data(), tooSmall.size()) == 0,
           "refuses a short buffer " + name);

    const Seen seen = readAll(want);
    expect(seen.bodies.size() == 1 && seen.junk == 0, "decode count " + name);
    if (seen.bodies.size() == 1) {
      expect(seen.types[0] == type, "decode type " + name);
      expect(seen.bodies[0] == body, "decode body " + name);
    }
  }
  expect(frames >= 8, "fixture frames found");

  const std::regex junkRe(R"re(\{\s*"name":\s*"([^"]+)",\s*"hex":\s*"([0-9a-f]*)"\s*\})re");
  int junks = 0;
  for (auto it = std::sregex_iterator(json.begin(), json.end(), junkRe); it != std::sregex_iterator(); ++it) {
    ++junks;
    const Seen seen = readAll(unhex((*it)[2]));
    expect(seen.bodies.empty() && seen.junk == 1, std::string("junk ") + std::string((*it)[1]));
  }
  expect(junks == 3, "fixture junk found");

  const std::regex streamRe(R"re("stream":\s*\{[^}]*"hex":\s*"([0-9a-f]*)")re");
  std::smatch m;
  expect(std::regex_search(json, m, streamRe), "fixture stream found");
  if (!m.empty()) {
    const Seen seen = readAll(unhex(m[1]));
    expect(seen.bodies.size() == 2, "interleaved: two frames");
    // The log text before the first frame has no opening delimiter: it is
    // glued to that frame's leading 0x00 and comes out as one junk run.
    expect(seen.junk == 2, "interleaved: log runs are junk");
  }

  // A frame longer than the reader's buffer is dropped, and the next one is read.
  {
    std::vector<uint8_t> big(300, 0x41);
    std::vector<uint8_t> enc(nhos::usbEncodedMaxLen(big.size()));
    enc.resize(nhos::usbEncodeFrame(nhos::kUsbTypeStream, big.data(), big.size(), enc.data(), enc.size()));
    const uint8_t small[] = {'{', '}'};
    std::vector<uint8_t> enc2(nhos::usbEncodedMaxLen(2));
    enc2.resize(nhos::usbEncodeFrame(nhos::kUsbTypeCommand, small, 2, enc2.data(), enc2.size()));
    enc.insert(enc.end(), enc2.begin(), enc2.end());
    const Seen seen = readAll(enc, 64);
    expect(seen.bodies.size() == 1 && seen.junk == 1, "overflow recovers");
  }

  if (failures) {
    std::fprintf(stderr, "test_usb_frame_codec: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("test_usb_frame_codec: %d frames, %d junk ok\n", frames, junks);
  return 0;
}
