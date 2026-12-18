#include "OtaManifest.h"

#include "JsonUtils.h"

namespace nhos {

bool otaManifestFirmware(const String& manifest, String& url, String& sha256, long& size) {
  String firmware;
  const bool fromObject = jsonExtractObject(manifest, "firmware", firmware);
  const String& source = fromObject ? firmware : manifest;
  url = jsonExtractString(source, "url", "");
  sha256 = jsonExtractString(source, "sha256", "");
  long value = 0;
  size = jsonExtractInt(source, "size", value) && value >= 0 ? value : 0;
  return fromObject;
}

}  // namespace nhos
