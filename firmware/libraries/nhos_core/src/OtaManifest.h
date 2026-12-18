#pragma once

#include <Arduino.h>

namespace nhos {

// The app image an OTA manifest offers: url, sha256 and size of the
// "firmware" object. A manifest without one (an old flat layout) is read as
// a whole, as firmware up to v2.11.x always did.
//
// The JsonUtils extractors take the FIRST key of a name anywhere in the
// document, nesting ignored. Since v2.11.1 the manifests also carry a
// "factory" block (bootloader / partitions / boot_app0 / app, each with its
// own url / sha256 / size), so reading the whole document could pick the
// factory bootloader instead of the app: devices then wrote the bootloader
// and failed with update_end_failed. Hence the "firmware" object first.
//
// Returns true when the fields came from a "firmware" object. size is 0 when
// missing or not a non-negative integer; url / sha256 are empty when missing.
bool otaManifestFirmware(const String& manifest, String& url, String& sha256, long& size);

}  // namespace nhos
