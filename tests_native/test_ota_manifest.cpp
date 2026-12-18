// otaManifestFirmware (nhos_core OtaManifest): the app image comes from the
// manifest's "firmware" object even when a "factory" block -- with its own
// url / sha256 / size -- comes first in the document. v2.11.1 devices
// otherwise downloaded the factory bootloader (update_end_failed).
#include <cstdio>
#include <cstdlib>

#include "OtaManifest.h"

using nhos::otaManifestFirmware;

static int failures = 0;

#define CHECK(cond)                                                \
  do {                                                             \
    if (!(cond)) {                                                 \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, \
                   __LINE__, #cond);                               \
      ++failures;                                                  \
    }                                                              \
  } while (0)

static const char* kAppSha = "883b5c9885350e781baa79335c310ddb570ff31472ee860769e29cd8a0649d23";
static const char* kBootSha = "883bb1e4765f12902e56b4bb901d0504df2ea2396bba8d79a7b29ae87d4b3658";

// The v2.11.1 layout as first published: keys sorted, so "factory" (with a
// string "size" in "flash" and the bootloader as its first part) comes
// before "firmware".
static const char* kFactoryFirst = R"({
  "changelog_url": "https://x/notes/v2.11.1.md",
  "factory": {
    "chip": "esp32s3",
    "flash": {"freq": "80m", "mode": "dio", "size": "8MB"},
    "parts": [
      {"offset": 0, "sha256": "883bb1e4765f12902e56b4bb901d0504df2ea2396bba8d79a7b29ae87d4b3658", "size": 19968,
       "url": "https://x/fw.bootloader.bin"},
      {"offset": 65536, "sha256": "883b5c9885350e781baa79335c310ddb570ff31472ee860769e29cd8a0649d23", "size": 1763408,
       "url": "https://x/fw.bin"}
    ]
  },
  "firmware": {
    "sha256": "883b5c9885350e781baa79335c310ddb570ff31472ee860769e29cd8a0649d23",
    "size": 1763408,
    "url": "https://x/fw.bin"
  },
  "latest": "v2.11.1",
  "model": "VD-CTL/R v2.0.F 2026.10",
  "product": "NHOS Arduino",
  "protocol": "NHO/Arduino/1"
})";

static void factory_first_still_reads_the_firmware_object() {
  String url, sha;
  long size = -1;
  CHECK(otaManifestFirmware(kFactoryFirst, url, sha, size));
  CHECK(url == "https://x/fw.bin");
  CHECK(sha == kAppSha);
  CHECK(!(sha == kBootSha));
  CHECK(size == 1763408);
}

static void firmware_first_reads_the_same() {
  const char* m = R"({"firmware":{"url":"https://x/a.bin","sha256":"883b5c9885350e781baa79335c310ddb570ff31472ee860769e29cd8a0649d23","size":42},)"
                  R"("factory":{"parts":[{"url":"https://x/boot.bin","sha256":"883bb1e4765f12902e56b4bb901d0504df2ea2396bba8d79a7b29ae87d4b3658","size":7}]}})";
  String url, sha;
  long size = 0;
  CHECK(otaManifestFirmware(m, url, sha, size));
  CHECK(url == "https://x/a.bin");
  CHECK(sha == kAppSha);
  CHECK(size == 42);
}

static void flat_legacy_manifest_falls_back_to_the_whole_document() {
  const char* m = R"({"latest":"v1.0.0","url":"https://x/old.bin","sha256":"883b5c9885350e781baa79335c310ddb570ff31472ee860769e29cd8a0649d23","size":1234})";
  String url, sha;
  long size = 0;
  CHECK(!otaManifestFirmware(m, url, sha, size));
  CHECK(url == "https://x/old.bin");
  CHECK(sha == kAppSha);
  CHECK(size == 1234);
}

static void missing_fields_come_back_empty() {
  String url = "stale", sha = "stale";
  long size = 99;
  CHECK(otaManifestFirmware(R"({"firmware":{"url":"https://x/a.bin"}})", url, sha, size));
  CHECK(url == "https://x/a.bin");
  CHECK(sha.isEmpty());
  CHECK(size == 0);

  CHECK(otaManifestFirmware(R"({"firmware":{"size":-5,"url":"u"}})", url, sha, size));
  CHECK(size == 0);  // negative is not a size
  CHECK(!otaManifestFirmware(R"({"firmware":{"size":5,"url":"u")", url, sha, size));  // truncated: no object
  CHECK(!otaManifestFirmware(R"({"firmware":"nope","size":-5})", url, sha, size));
  CHECK(size == 0);
}

int main() {
  factory_first_still_reads_the_firmware_object();
  firmware_first_reads_the_same();
  flat_legacy_manifest_falls_back_to_the_whole_document();
  missing_fields_come_back_empty();
  if (failures) {
    std::fprintf(stderr, "test_ota_manifest: %d failure(s)\n", failures);
    return EXIT_FAILURE;
  }
  std::printf("test_ota_manifest: ok\n");
  return EXIT_SUCCESS;
}
