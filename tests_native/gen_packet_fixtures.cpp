// Generates spec/fixtures/packets.json: NHO/Arduino/1 v5 stream packets built
// by the firmware's own encoder (PacketV5Codec.cpp), each with the values it
// was built from. The Desktop backend and the Gateway parse these bytes in
// their tests, so all three agree on the wire format without anyone
// re-deriving it by hand.
//
// run.sh rebuilds this and fails if the output differs from the committed
// file. After an intended wire change, regenerate with:
//   tests_native/.build/gen_packet_fixtures > spec/fixtures/packets.json
#include <cstdio>
#include <string>
#include <vector>

#include "AppEventWire.h"
#include "PacketV5Codec.h"
#include "PacketWire.h"
#include "RangeMath.h"

namespace {

const uint8_t kUid[6] = {0x3C, 0xDC, 0x75, 0x45, 0xCC, 0xD0};

struct Case {
  const char* name;
  uint32_t sequence;
  uint64_t epochMs;
  bool epochValid;
  std::vector<float> matrix;
  std::vector<float> raw;  // empty = no raw block
  std::vector<float> imu;  // empty = no IMU block (else 7 floats)
  std::vector<float> mag;  // empty = no MAG block (else 3 floats)
  bool hasBattery;
  nhos::PacketBatteryBlock battery;
  std::vector<nhos::AppEventFields> events;  // app_event extension TLVs
  // The range TLV (TIA-CTL v2.0.F), first among the extensions when present.
  struct Range {
    bool present = false;
    bool conductance = false;
    bool autoRange = false;
    uint16_t vrefMv = 0;
    uint32_t saturatedRows = 0;
    bool hdr = false;         // auto range v2 (v2.11)
    uint8_t decision = 0;     // 0 hold, 1 clip drop, 2 early drop, 3 raise
    std::vector<uint16_t> levelsMv;  // the range_cells TLV, when codes is not empty
    std::vector<uint8_t> codes;      // one per cell, row-major
    std::vector<uint8_t> status;     // the cell_status TLV (v2.12), when not empty: one per cell
    bool frameInvalid = false;
  } range = {};
};

std::string jsonString(const char* text) {
  std::string out = "\"";
  for (const char* c = text; *c; ++c) {
    if (*c == '"' || *c == '\\') out += '\\';
    out += *c;
  }
  return out + "\"";
}

std::string floats(const std::vector<float>& values) {
  std::string out = "[";
  for (size_t i = 0; i < values.size(); ++i) {
    char buf[32];
    // Every fixture value is exactly representable, so %.9g round-trips.
    std::snprintf(buf, sizeof(buf), "%s%.9g", i ? ", " : "", static_cast<double>(values[i]));
    out += buf;
  }
  return out + "]";
}

std::string orNull(const std::vector<float>& values) { return values.empty() ? "null" : floats(values); }

}  // namespace

int main() {
  const std::vector<Case> cases = {
      {"matrix_only", 1, 1700000000123ULL, true, {0.0f, 0.5f, 1.25f, 1000.0f}, {}, {}, {}, false, {}, {}},
      {"epoch_not_valid", 2, 1700000000123ULL, false, {2.5f, 3.75f}, {}, {}, {}, false, {}, {}},
      {"imu", 3, 1700000000456ULL, true, {1.0f, 2.0f, 3.0f},
       {}, {0.5f, -0.25f, 9.75f, 0.125f, -0.0625f, 1.5f, 36.5f}, {}, false, {}, {}},
      {"imu_mag_battery", 4, 1700000000789ULL, true, {10.5f, 20.25f},
       {}, {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 25.0f}, {7.0f, 8.0f, -9.5f},
       true, {1, 2, 4175, 7350}, {}},
      {"raw_adc", 5, 1700000001000ULL, true, {0.5f, 1.5f, 2.5f}, {512.0f, 1024.0f, 2047.5f}, {}, {}, false, {}, {}},
      {"everything", 4294967295u, 1700000009999ULL, true, {1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f},
       {100.0f, 200.0f, 300.0f, 400.0f, 500.0f, 600.0f},
       {0.25f, 0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 30.0f}, {-1.5f, 2.25f, 40.0f},
       true, {0, 0, 3700, 10000}, {}},
      // Events ride the packet after their frame's, so their frame_seq is
      // older than the packet's sequence.
      {"app_events", 2690, 1792056866178ULL, true, {1.0f, 2.0f},
       {}, {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 25.0f}, {}, true, {0, 0, 3900, 8000},
       {{3, 2689, 54802, false, 0.0f, "flow1", "slouch", "rise"},
        {4, 2689, 54803, true, 0.75f, "balance", "lean", "0.75"}}},
      // v2.0.F in auto range: conductance in µS, the raw block holds ADC mV,
      // and the range TLV precedes an app event.
      {"range_conductance", 812, 1792056870000ULL, true, {0.0f, 12.5f, 100.0f},
       {402.0f, 1210.5f, 3105.0f}, {}, {}, false, {},
       {{9, 811, 61000, false, 0.0f, "flow1", "press", ""}},
       {true, true, true, 412, 0x00000004u, false, 0, {}, {}, {}, false}},
      {"range_mv", 813, 1792056870040ULL, true, {402.0f, 1210.5f},
       {}, {}, {}, false, {}, {}, {true, false, false, 330, 0, false, 0, {}, {}, {}, false}},
      // Auto range v2 with same-frame re-reads (v2.11): 2 x 3 cells, cell 1
      // re-read at 330 mV, cell 4 at 100 mV, cell 5 out of range (row 1).
      {"range_hdr", 814, 1792056870080ULL, true, {1.5f, 260.0f, 2.0f, 1.0f, 900.0f, 1300.0f},
       {1990.0f, 2410.0f, 2010.0f, 1985.0f, 2050.0f, 3105.0f}, {}, {}, false, {}, {},
       {true, true, true, 2000, 0x00000002u, true, 3, {330, 100}, {0, 1, 0, 0, 2, 3}, {}, false}},
      // Adaptive readout (v2.12): a re-read cell, one under, one over, one invalid.
      {"range_adaptive", 815, 1792056870090ULL, true, {0.0f, 12.5f, 0.25f, 0.0f, 900.0f, 0.0f},
       {}, {}, {}, false, {}, {},
       {true, true, true, 1000, 0x00000020u, true, 0, {330}, {0, 1, 0, 0, 0, 3}, {0, 0, 1, 3, 0, 2}, false}},
  };

  std::printf("{\n  \"description\": \"NHO/Arduino/1 v5 stream packets from the firmware encoder "
              "(tests_native/gen_packet_fixtures.cpp). Regenerate, never hand-edit.\",\n");
  std::printf("  \"packet_version\": %u,\n  \"header_len\": %zu,\n  \"packets\": [\n",
              static_cast<unsigned>(nhos::kPacketVersion), nhos::kPacketHeaderLen);
  for (size_t c = 0; c < cases.size(); ++c) {
    const Case& k = cases[c];
    nhos::PacketV5BuildInput input;
    input.deviceUid = kUid;
    input.sequence = k.sequence;
    input.epochMs = k.epochMs;
    input.epochValid = k.epochValid;
    input.matrixValues = k.matrix.data();
    input.pointCount = static_cast<uint16_t>(k.matrix.size());
    input.hasRaw = !k.raw.empty();
    input.rawValues = k.raw.empty() ? nullptr : k.raw.data();
    input.imuData = k.imu.empty() ? nullptr : k.imu.data();
    input.magData = k.mag.empty() ? nullptr : k.mag.data();
    input.battery = k.hasBattery ? &k.battery : nullptr;
    uint8_t extensions[nhos::kPacketExtensionBudget];
    size_t extensionBytes = 0;
    if (k.range.present) {
      const uint8_t extra = static_cast<uint8_t>((k.range.hdr ? nhos::kRangeFlagHdr : 0) |
                                                 (k.range.decision << nhos::kRangeDecisionShift));
      extensionBytes = nhos::encodeRangeTlv(k.range.conductance, k.range.autoRange, k.range.vrefMv,
                                            k.range.saturatedRows, extensions, sizeof(extensions), extra);
      if (extensionBytes == 0) {
        std::fprintf(stderr, "encodeRangeTlv failed for %s\n", k.name);
        return 1;
      }
      if (!k.range.codes.empty()) {
        std::vector<uint8_t> packed((k.range.codes.size() + 3) / 4, 0);
        for (size_t i = 0; i < k.range.codes.size(); ++i) {
          packed[i / 4] = static_cast<uint8_t>(packed[i / 4] | (k.range.codes[i] << (2 * (i % 4))));
        }
        const size_t cells = nhos::encodeRangeCellsTlv(k.range.levelsMv.data(), k.range.levelsMv.size(),
                                                       packed.data(), k.range.codes.size(),
                                                       extensions + extensionBytes,
                                                       sizeof(extensions) - extensionBytes);
        if (cells == 0) {
          std::fprintf(stderr, "encodeRangeCellsTlv failed for %s\n", k.name);
          return 1;
        }
        extensionBytes += cells;
      }
      if (!k.range.status.empty()) {
        std::vector<uint8_t> packed((k.range.status.size() + 3) / 4, 0);
        for (size_t i = 0; i < k.range.status.size(); ++i) {
          packed[i / 4] = static_cast<uint8_t>(packed[i / 4] | (k.range.status[i] << (2 * (i % 4))));
        }
        const size_t st = nhos::encodeCellStatusTlv(k.range.frameInvalid ? nhos::kCellStatusFlagFrameInvalid : 0,
                                                    packed.data(), k.range.status.size(),
                                                    extensions + extensionBytes, sizeof(extensions) - extensionBytes);
        if (st == 0) {
          std::fprintf(stderr, "encodeCellStatusTlv failed for %s\n", k.name);
          return 1;
        }
        extensionBytes += st;
      }
    }
    for (const nhos::AppEventFields& event : k.events) {
      const size_t written = nhos::encodeAppEventTlv(event, extensions + extensionBytes,
                                                     sizeof(extensions) - extensionBytes);
      if (written == 0) {
        std::fprintf(stderr, "encodeAppEventTlv overflowed for %s\n", k.name);
        return 1;
      }
      extensionBytes += written;
    }
    input.extensions = extensionBytes ? extensions : nullptr;
    input.extensionBytes = extensionBytes;

    uint8_t buffer[1024];
    const size_t length = nhos::buildPacketV5(input, buffer, sizeof(buffer));
    if (length == 0) {
      std::fprintf(stderr, "buildPacketV5 failed for %s\n", k.name);
      return 1;
    }
    std::string hex;
    for (size_t i = 0; i < length; ++i) {
      char byte[3];
      std::snprintf(byte, sizeof(byte), "%02x", buffer[i]);
      hex += byte;
    }
    std::printf("    {\n      \"name\": \"%s\",\n      \"hex\": \"%s\",\n", k.name, hex.c_str());
    std::printf("      \"expect\": {\n");
    std::printf("        \"flags\": %u,\n", static_cast<unsigned>(buffer[3]));
    std::printf("        \"device_uid\": \"3CDC7545CCD0\",\n");
    std::printf("        \"sequence\": %u,\n", static_cast<unsigned>(k.sequence));
    std::printf("        \"epoch_valid\": %s,\n", k.epochValid ? "true" : "false");
    std::printf("        \"epoch_ms\": %llu,\n",
                static_cast<unsigned long long>(k.epochValid ? k.epochMs : 0));
    std::printf("        \"point_count\": %zu,\n", k.matrix.size());
    std::printf("        \"matrix\": %s,\n", floats(k.matrix).c_str());
    std::printf("        \"raw\": %s,\n", orNull(k.raw).c_str());
    std::printf("        \"imu\": %s,\n", orNull(k.imu).c_str());
    std::printf("        \"mag\": %s,\n", orNull(k.mag).c_str());
    std::printf("        \"app_events\": [");
    for (size_t e = 0; e < k.events.size(); ++e) {
      const nhos::AppEventFields& event = k.events[e];
      char value[32];
      std::snprintf(value, sizeof(value), "%.9g", static_cast<double>(event.value));
      std::printf("%s{\"seq\": %u, \"frame_seq\": %u, \"ms\": %u, \"app\": %s, \"event\": %s, "
                  "\"detail\": %s, \"value\": %s}",
                  e ? ", " : "", static_cast<unsigned>(event.seq), static_cast<unsigned>(event.frameSeq),
                  static_cast<unsigned>(event.uptimeMs), jsonString(event.app).c_str(),
                  jsonString(event.event).c_str(), jsonString(event.detail).c_str(),
                  event.hasValue ? value : "null");
    }
    std::printf("],\n");
    if (k.range.present) {
      std::printf("        \"range\": {\"unit\": \"%s\", \"auto\": %s, \"vref_mv\": %u, "
                  "\"saturated_rows\": %u, \"hdr\": %s, \"decision\": %u},\n",
                  k.range.conductance ? "uS" : "mV", k.range.autoRange ? "true" : "false",
                  static_cast<unsigned>(k.range.vrefMv), static_cast<unsigned>(k.range.saturatedRows),
                  k.range.hdr ? "true" : "false", static_cast<unsigned>(k.range.decision));
    } else {
      std::printf("        \"range\": null,\n");
    }
    if (!k.range.codes.empty()) {
      std::printf("        \"range_cells\": {\"levels_mv\": [");
      for (size_t i = 0; i < k.range.levelsMv.size(); ++i) {
        std::printf("%s%u", i ? ", " : "", static_cast<unsigned>(k.range.levelsMv[i]));
      }
      std::printf("], \"codes\": [");
      for (size_t i = 0; i < k.range.codes.size(); ++i) {
        std::printf("%s%u", i ? ", " : "", static_cast<unsigned>(k.range.codes[i]));
      }
      std::printf("]},\n");
    } else {
      std::printf("        \"range_cells\": null,\n");
    }
    if (!k.range.status.empty()) {
      std::printf("        \"cell_status\": {\"frame_invalid\": %s, \"codes\": [", k.range.frameInvalid ? "true" : "false");
      for (size_t i = 0; i < k.range.status.size(); ++i) {
        std::printf("%s%u", i ? ", " : "", static_cast<unsigned>(k.range.status[i]));
      }
      std::printf("]},\n");
    } else {
      std::printf("        \"cell_status\": null,\n");
    }
    if (k.hasBattery) {
      std::printf("        \"battery\": {\"status\": %u, \"fault\": %u, \"vbat_mv\": %u, "
                  "\"soc_centi_percent\": %u}\n",
                  static_cast<unsigned>(k.battery.status), static_cast<unsigned>(k.battery.fault),
                  static_cast<unsigned>(k.battery.vbatMv),
                  static_cast<unsigned>(k.battery.socCentiPercent));
    } else {
      std::printf("        \"battery\": null\n");
    }
    std::printf("      }\n    }%s\n", c + 1 < cases.size() ? "," : "");
  }
  std::printf("  ]\n}\n");
  return 0;
}
