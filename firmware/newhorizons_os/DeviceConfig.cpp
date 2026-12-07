#include "DeviceConfig.h"

#include "ActionButtonPolicy.h"
#include "BoardPins.h"
#include "MagCalibrationJson.h"

namespace nhos {
namespace {
constexpr char kDeviceConfigPath[] = "/config/device.json";

String jsonEscape(const String& value) {
  String out;
  out.reserve(value.length());
  for (size_t i = 0; i < value.length(); ++i) {
    const char c = value.charAt(i);
    if (c == '"' || c == '\\') {
      out += '\\';
    }
    out += c;
  }
  return out;
}

String objectForKey(const String& json, const char* key) {
  const String pattern = "\"" + String(key) + "\"";
  const int keyIndex = json.indexOf(pattern);
  if (keyIndex < 0) {
    return "";
  }
  const int start = json.indexOf('{', keyIndex + pattern.length());
  if (start < 0) {
    return "";
  }
  int depth = 0;
  for (int i = start; i < json.length(); ++i) {
    const char c = json.charAt(i);
    if (c == '{') {
      ++depth;
    } else if (c == '}') {
      --depth;
      if (depth == 0) {
        return json.substring(start, i + 1);
      }
    }
  }
  return "";
}

String extractString(const String& json, const char* key, const String& fallback) {
  const String pattern = "\"" + String(key) + "\"";
  const int keyIndex = json.indexOf(pattern);
  if (keyIndex < 0) {
    return fallback;
  }
  const int colon = json.indexOf(':', keyIndex + pattern.length());
  const int start = json.indexOf('"', colon + 1);
  const int end = json.indexOf('"', start + 1);
  if (colon < 0 || start < 0 || end < 0) {
    return fallback;
  }
  return json.substring(start + 1, end);
}

int extractInt(const String& json, const char* key, int fallback) {
  const String pattern = "\"" + String(key) + "\"";
  const int keyIndex = json.indexOf(pattern);
  if (keyIndex < 0) {
    return fallback;
  }
  const int colon = json.indexOf(':', keyIndex + pattern.length());
  int end = json.indexOf(',', colon + 1);
  if (end < 0) {
    end = json.indexOf('}', colon + 1);
  }
  if (colon < 0 || end < 0) {
    return fallback;
  }
  return json.substring(colon + 1, end).toInt();
}

float extractFloat(const String& json, const char* key, float fallback) {
  const String pattern = "\"" + String(key) + "\"";
  const int keyIndex = json.indexOf(pattern);
  if (keyIndex < 0) {
    return fallback;
  }
  const int colon = json.indexOf(':', keyIndex + pattern.length());
  int end = json.indexOf(',', colon + 1);
  if (end < 0) {
    end = json.indexOf('}', colon + 1);
  }
  if (colon < 0 || end < 0) {
    return fallback;
  }
  return json.substring(colon + 1, end).toFloat();
}

bool extractBool(const String& json, const char* key, bool fallback) {
  const String pattern = "\"" + String(key) + "\"";
  const int keyIndex = json.indexOf(pattern);
  if (keyIndex < 0) {
    return fallback;
  }
  const int colon = json.indexOf(':', keyIndex + pattern.length());
  int end = json.indexOf(',', colon + 1);
  if (end < 0) {
    end = json.indexOf('}', colon + 1);
  }
  if (colon < 0 || end < 0) {
    return fallback;
  }
  String value = json.substring(colon + 1, end);
  value.trim();
  if (value == "true") {
    return true;
  }
  if (value == "false") {
    return false;
  }
  return fallback;
}

size_t extractArray(const String& json, const char* key, uint8_t* out, size_t maxCount) {
  const String pattern = "\"" + String(key) + "\"";
  const int keyIndex = json.indexOf(pattern);
  if (keyIndex < 0) {
    return 0;
  }
  const int start = json.indexOf('[', keyIndex);
  const int end = json.indexOf(']', start + 1);
  if (start < 0 || end < 0) {
    return 0;
  }
  size_t count = 0;
  int cursor = start + 1;
  while (cursor < end && count < maxCount) {
    int sep = json.indexOf(',', cursor);
    if (sep < 0 || sep > end) {
      sep = end;
    }
    String token = json.substring(cursor, sep);
    token.trim();
    if (token.length()) {
      out[count++] = static_cast<uint8_t>(token.toInt());
    }
    cursor = sep + 1;
  }
  return count;
}

void appendArray(String& out, const uint8_t* pins, size_t count) {
  out += "[";
  for (size_t i = 0; i < count; ++i) {
    if (i) {
      out += ",";
    }
    out += static_cast<unsigned int>(pins[i]);
  }
  out += "]";
}

float clampBrightness(float value) {
  if (value < 0.0f) {
    return 0.0f;
  }
  if (value > 1.0f) {
    return 1.0f;
  }
  return value;
}

uint8_t clampByte(int value, uint8_t minValue, uint8_t maxValue) {
  if (value < minValue) {
    return minValue;
  }
  if (value > maxValue) {
    return maxValue;
  }
  return static_cast<uint8_t>(value);
}

uint8_t streamBufferDepthForMode(const String& mode) {
  if (mode == "extended") {
    return kExtendedScanRingFrames;
  }
  return kStandardScanRingFrames;
}

bool validFilterMedian(uint8_t median) {
  return median == 1 || median == 3 || median == 5;
}

void defaultMatrixLayout(MatrixLayoutConfig& layout) {
  memset(layout.analogPins, 0, sizeof(layout.analogPins));
  memset(layout.selectPins, 0, sizeof(layout.selectPins));
  memcpy(layout.analogPins, kRowAdcPins, kRowAdcPinCount);
  memcpy(layout.selectPins, kColPins, kColPinCount);
  layout.analogCount = kRowAdcPinCount;
  layout.selectCount = kColPinCount;
}
}  // namespace

bool DeviceConfig::load(Storage& storage) {
  setDefaults();
  String json;
  if (!storage.readTextFile(kDeviceConfigPath, json)) {
    loaded_ = false;
    lastError_ = "config_missing";
    return false;
  }
  if (!applyJson(json)) {
    loaded_ = false;
    if (lastError_.isEmpty()) {
      lastError_ = "config_invalid";
    }
    setDefaults();
    return false;
  }
  loaded_ = true;
  lastError_ = "";
  return true;
}

bool DeviceConfig::save(Storage& storage) {
  if (!storage.writeTextFileAtomic(kDeviceConfigPath, toJson())) {
    lastError_ = "config_write_failed";
    return false;
  }
  loaded_ = true;
  lastError_ = "";
  return true;
}

const DeviceConfigData& DeviceConfig::data() const {
  return data_;
}

DeviceConfigData& DeviceConfig::mutableData() {
  return data_;
}

bool DeviceConfig::setMatrixLayout(const uint8_t* analogPins, size_t analogCount, const uint8_t* selectPins, size_t selectCount) {
  if (analogCount == 0 || selectCount == 0) {
    if (analogCount != 0 || selectCount != 0) {
      return false;
    }
    data_.matrixLayout.analogCount = 0;
    data_.matrixLayout.selectCount = 0;
    memset(data_.matrixLayout.analogPins, 0, sizeof(data_.matrixLayout.analogPins));
    memset(data_.matrixLayout.selectPins, 0, sizeof(data_.matrixLayout.selectPins));
    return true;
  }
  if (!analogPins || !selectPins || analogCount > kRows || selectCount > kCols) {
    return false;
  }
  for (size_t i = 0; i < analogCount; ++i) {
    if (!isAllowedRowPin(analogPins[i])) {
      return false;
    }
  }
  for (size_t i = 0; i < selectCount; ++i) {
    if (!isAllowedColPin(selectPins[i])) {
      return false;
    }
  }
  memcpy(data_.matrixLayout.analogPins, analogPins, analogCount);
  memcpy(data_.matrixLayout.selectPins, selectPins, selectCount);
  data_.matrixLayout.analogCount = analogCount;
  data_.matrixLayout.selectCount = selectCount;
  return true;
}

bool DeviceConfig::setScanTiming(uint16_t targetFps, uint16_t settleUs, uint16_t sendEveryNFrames) {
  if (targetFps == 0 || targetFps > kMaxTargetFps || settleUs > 500 || sendEveryNFrames == 0 || sendEveryNFrames > 120) {
    return false;
  }
  data_.scanTiming.targetFps = targetFps;
  data_.scanTiming.settleUs = settleUs;
  data_.scanTiming.sendEveryNFrames = sendEveryNFrames;
  return true;
}

bool DeviceConfig::setStreamBuffer(bool enabled, const String& mode) {
  if (!validStreamBufferMode(mode)) {
    return false;
  }
  data_.streamBuffer.enabled = enabled;
  data_.streamBuffer.mode = mode;
  data_.streamBuffer.depthFrames = enabled ? streamBufferDepthForMode(mode) : 0;
  return true;
}

bool DeviceConfig::setFilter(bool enabled, uint8_t median, float alpha) {
  if (!validFilterMedian(median) || alpha < kFilterAlphaMin || alpha > kFilterAlphaMax) {
    return false;
  }
  data_.filter.enabled = enabled;
  data_.filter.median = median;
  data_.filter.alpha = alpha;
  return true;
}

bool DeviceConfig::setImuEnabled(bool enabled) {
  data_.imuEnabled = enabled;
  return true;
}

bool DeviceConfig::setMagEnabled(bool enabled) {
  data_.magEnabled = enabled;
  return true;
}

bool DeviceConfig::setMagCalIntervalDays(uint16_t days) {
  if (days > kMaxMagCalIntervalDays) {
    return false;
  }
  data_.magCalIntervalDays = days;
  return true;
}

void DeviceConfig::setMagCalibration(const MagCalibrationData& cal) {
  data_.magCal = cal;
}

bool DeviceConfig::setStreamRawAdc(bool enabled) {
  data_.streamRawAdc = enabled;
  return true;
}

bool DeviceConfig::setLogging(bool enabled, const String& level, const String& mode, size_t maxBytes) {
  if (!validLogLevel(level) || !validLogMode(mode)) {
    return false;
  }
  data_.logging.enabled = enabled;
  data_.logging.level = level;
  data_.logging.mode = mode;
  if (mode == "extended") {
    data_.logging.maxBytes = maxBytes > 0 ? min(maxBytes, kExtendedLogMaxBytes) : kExtendedLogMaxBytes;
  } else {
    data_.logging.maxBytes = maxBytes > 0 ? min(maxBytes, kDefaultLogMaxBytes) : kDefaultLogMaxBytes;
  }
  return true;
}

bool DeviceConfig::setOtaConfig(bool autoApplyOnBoot, const String& manifestUrl, const String& channel) {
  if (!isValidUpdateChannel(channel.c_str())) {
    return false;
  }
  data_.ota.autoApplyOnBoot = autoApplyOnBoot;
  data_.ota.channel = channel;
  data_.ota.manifestUrl = manifestUrl == kDefaultUpdateManifestUrl ? String() : manifestUrl;
  return true;
}

String DeviceConfig::resolvedManifestUrl() const {
  if (!data_.ota.manifestUrl.isEmpty()) {
    return data_.ota.manifestUrl;
  }
  return String(kUpdateManifestBase) + updateChannelManifestSuffix(data_.ota.channel.c_str());
}

bool DeviceConfig::setBoardLedBrightness(float brightness) {
  data_.boardLed.brightness = clampBrightness(brightness);
  return true;
}

bool DeviceConfig::setBatteryLedLowBatteryThreshold(
    uint8_t lowBatteryThresholdPercent) {
  if (lowBatteryThresholdPercent > 25) {
    return false;
  }
  data_.batteryLed.lowBatteryThresholdPercent = lowBatteryThresholdPercent;
  return true;
}

bool DeviceConfig::setActionButtonActions(const String& shortPress, const String& longPress) {
  const ActionButtonAction shortAction = actionButtonActionFromName(shortPress.c_str());
  const ActionButtonAction longAction = actionButtonActionFromName(longPress.c_str());
  if (!actionButtonActionAllowedForGesture(shortAction, ActionButtonGesture::ShortPress) ||
      !actionButtonActionAllowedForGesture(longAction, ActionButtonGesture::LongPress)) {
    return false;
  }
  data_.actionButton.shortPress = actionButtonActionName(shortAction);
  data_.actionButton.longPress = actionButtonActionName(longAction);
  return true;
}

bool DeviceConfig::setExternalLed(const String& mode, const String& preset, float brightness, const String& color) {
  if (!validExternalLedMode(mode)) {
    return false;
  }
  data_.externalLed.mode = mode;
  if (!preset.isEmpty()) {
    data_.externalLed.preset = canonicalExternalLedPreset(preset);
  }
  data_.externalLed.brightness = clampBrightness(brightness);
  if (!color.isEmpty()) {
    data_.externalLed.color = color;
  }
  return true;
}

String DeviceConfig::canonicalExternalLedPreset(const String& preset) {
  if (preset == "off" || preset == "system_status" || preset == "connectivity" ||
      preset == "pressure_meter" || preset == "stream_heartbeat" ||
      preset == "calibration_auto" || preset == "solid_marker" || preset == "identify") {
    return preset;
  }
  // Legacy aliases from firmware <= v0.10.2 so existing device configs keep working.
  if (preset == "stream_health" || preset == "stream_health_idle") {
    return "system_status";
  }
  if (preset == "pressure_activity") {
    return "pressure_meter";
  }
  if (preset == "calibration_focus") {
    return "calibration_auto";
  }
  if (preset == "recording_focus") {
    return "solid_marker";
  }
  return "system_status";
}

bool DeviceConfig::setTransport(const String& mode, const String& hubMac) {
  if (!validTransportMode(mode)) {
    return false;
  }
  if (mode == "espnow" && !hubMac.isEmpty() && !validHubMac(hubMac)) {
    return false;
  }
  data_.transport.mode = mode;
  if (!hubMac.isEmpty()) {
    data_.transport.hubMac = hubMac;
  }
  return true;
}

bool DeviceConfig::setClockConfig(const String& ntpServer, uint32_t ntpIntervalS,
                                  uint32_t syncIntervalS) {
  if (ntpServer.length() > kMaxNtpServerLen) {
    return false;
  }
  if (ntpIntervalS < kMinNtpIntervalS || ntpIntervalS > kMaxNtpIntervalS) {
    return false;
  }
  if (syncIntervalS < kMinSyncIntervalS || syncIntervalS > kMaxSyncIntervalS) {
    return false;
  }
  data_.clock.ntpServer = ntpServer.isEmpty() ? String(kDefaultNtpServer) : ntpServer;
  data_.clock.ntpIntervalS = ntpIntervalS;
  data_.clock.syncIntervalS = static_cast<uint16_t>(syncIntervalS);
  return true;
}

void DeviceConfig::setTransportLastKnownChannel(uint8_t channel) {
  data_.transport.lastKnownChannel = channel;
}

bool DeviceConfig::validTransportMode(const String& mode) {
  return mode == "wifi_udp" || mode == "espnow";
}

bool DeviceConfig::validHubMac(const String& mac) {
  if (mac.length() != 17) {
    return false;
  }
  for (int i = 0; i < 17; ++i) {
    const char c = mac.charAt(i);
    if ((i % 3) == 2) {
      if (c != ':') return false;
    } else if (!isHexadecimalDigit(c)) {
      return false;
    }
  }
  return true;
}

bool DeviceConfig::setOled(const String& mode, const String& page, uint8_t updateHz, uint8_t contrast, uint8_t rotation) {
  if (!validOledMode(mode)) {
    return false;
  }
  data_.oled.mode = mode;
  if (!page.isEmpty()) {
    data_.oled.page = page;
  }
  data_.oled.updateHz = clampByte(updateHz, 1, 5);
  data_.oled.contrast = contrast;
  data_.oled.rotation = clampByte(rotation, 0, 3);
  return true;
}

String DeviceConfig::statusJson() const {
  String out = "{\"schema_version\":";
  out += String(static_cast<unsigned int>(data_.schemaVersion));
  out += ",\"loaded\":";
  out += loaded_ ? "true" : "false";
  out += ",\"last_error\":\"";
  out += jsonEscape(lastError_);
  out += "\"}";
  return out;
}

String DeviceConfig::filterJson() const {
  String out = "{\"enabled\":";
  out += data_.filter.enabled ? "true" : "false";
  out += ",\"median\":";
  out += String(static_cast<unsigned int>(data_.filter.median));
  out += ",\"alpha\":";
  out += String(data_.filter.alpha, 3);
  out += "}";
  return out;
}

String DeviceConfig::loggingJson() const {
  String out = "{\"enabled\":";
  out += data_.logging.enabled ? "true" : "false";
  out += ",\"level\":\"";
  out += jsonEscape(data_.logging.level);
  out += "\",\"mode\":\"";
  out += jsonEscape(data_.logging.mode);
  out += "\",\"max_bytes\":";
  out += String(static_cast<unsigned int>(data_.logging.maxBytes));
  out += ",\"effective_total_bytes\":";
  out += String(static_cast<unsigned int>(data_.logging.maxBytes * 2));
  out += "}";
  return out;
}

String DeviceConfig::otaJson() const {
  String out = "{\"auto_apply_on_boot\":";
  out += data_.ota.autoApplyOnBoot ? "true" : "false";
  out += ",\"channel\":\"";
  out += jsonEscape(data_.ota.channel);
  out += "\",\"manifest_url\":\"";
  out += jsonEscape(data_.ota.manifestUrl);
  out += "\",\"resolved_manifest_url\":\"";
  out += jsonEscape(resolvedManifestUrl());
  out += "\"}";
  return out;
}

String DeviceConfig::streamBufferJson() const {
  String out = "{\"enabled\":";
  out += data_.streamBuffer.enabled ? "true" : "false";
  out += ",\"mode\":\"";
  out += jsonEscape(data_.streamBuffer.mode);
  out += "\",\"depth_frames\":";
  out += String(static_cast<unsigned int>(data_.streamBuffer.depthFrames));
  out += "}";
  return out;
}

String DeviceConfig::transportJson() const {
  String out = "{\"mode\":\"";
  out += jsonEscape(data_.transport.mode);
  out += "\",\"hub_mac\":\"";
  out += jsonEscape(data_.transport.hubMac);
  out += "\",\"last_known_channel\":";
  out += String(static_cast<unsigned int>(data_.transport.lastKnownChannel));
  out += "}";
  return out;
}

String DeviceConfig::clockJson() const {
  String out = "{\"ntp_server\":\"";
  out += jsonEscape(data_.clock.ntpServer);
  out += "\",\"ntp_interval_s\":";
  out += String(static_cast<unsigned long>(data_.clock.ntpIntervalS));
  out += ",\"sync_interval_s\":";
  out += String(static_cast<unsigned int>(data_.clock.syncIntervalS));
  out += "}";
  return out;
}

String DeviceConfig::actionButtonJson() const {
  String out = "{\"short_press\":\"";
  out += jsonEscape(data_.actionButton.shortPress);
  out += "\",\"long_press\":\"";
  out += jsonEscape(data_.actionButton.longPress);
  out += "\"}";
  return out;
}

String DeviceConfig::configJson() const {
  return toJson();
}

bool DeviceConfig::validLogLevel(const String& level) {
  return level == "error" || level == "warn" || level == "info" || level == "debug";
}

bool DeviceConfig::validLogMode(const String& mode) {
  return mode == "standard" || mode == "extended";
}

bool DeviceConfig::validStreamBufferMode(const String& mode) {
  return mode == "standard" || mode == "extended";
}

bool DeviceConfig::validExternalLedMode(const String& mode) {
  return mode == "off" || mode == "enabled";
}

bool DeviceConfig::validOledMode(const String& mode) {
  return mode == "off" || mode == "auto" || mode == "enabled";
}

void DeviceConfig::setDefaults() {
  data_.schemaVersion = 6;
  defaultMatrixLayout(data_.matrixLayout);
  data_.scanTiming.targetFps = kDefaultTargetFps;
  data_.scanTiming.settleUs = kDefaultSettleUs;
  data_.scanTiming.sendEveryNFrames = kDefaultSendEveryNFrames;
  data_.streamBuffer.enabled = true;
  data_.streamBuffer.mode = "standard";
  data_.streamBuffer.depthFrames = 3;
  data_.filter.enabled = false;
  data_.filter.median = kFilterDefaultMedian;
  data_.filter.alpha = kFilterDefaultAlpha;
  data_.imuEnabled = true;
  data_.devMode = false;
  data_.magEnabled = false;
  data_.magCalIntervalDays = kDefaultMagCalIntervalDays;
  data_.magCal = MagCalibrationData();
  data_.streamRawAdc = false;
  data_.logging.enabled = true;
  data_.logging.maxBytes = kDefaultLogMaxBytes;
  data_.logging.level = "error";
  data_.logging.mode = "standard";
  data_.ota.autoApplyOnBoot = true;
  data_.ota.channel = kUpdateChannelStable;
  data_.ota.manifestUrl = "";
  data_.boardLed.brightness = 0.30f;
  data_.batteryLed.lowBatteryThresholdPercent = 10;
  data_.actionButton.shortPress = "none";
  data_.actionButton.longPress = "soft_off";
  data_.externalLed.mode = "off";
  data_.externalLed.preset = "system_status";
  data_.externalLed.brightness = 0.35f;
  data_.externalLed.color = "teal";
  data_.oled.mode = "off";
  data_.oled.page = "live_status";
  data_.oled.updateHz = 1;
  data_.oled.contrast = 128;
  data_.oled.rotation = 0;
  data_.transport.mode = "wifi_udp";
  data_.transport.hubMac = "";
  data_.transport.lastKnownChannel = 0;
  data_.clock.ntpServer = kDefaultNtpServer;
  data_.clock.ntpIntervalS = kDefaultNtpIntervalS;
  data_.clock.syncIntervalS = kDefaultSyncIntervalS;
}

bool DeviceConfig::applyJson(const String& json) {
  if (!json.startsWith("{")) {
    lastError_ = "config_invalid_json";
    return false;
  }
  const uint8_t storedSchemaVersion = static_cast<uint8_t>(extractInt(json, "schema_version", 1));
  data_.schemaVersion = 6;

  const String matrix = objectForKey(json, "matrix_layout");
  if (!matrix.isEmpty()) {
    uint8_t analog[kRows] = {0};
    uint8_t select[kCols] = {0};
    const size_t analogCount = extractArray(matrix, "analog_pins", analog, kRows);
    const size_t selectCount = extractArray(matrix, "select_pins", select, kCols);
    const bool configured = extractBool(matrix, "configured", false) || (storedSchemaVersion < 2 && analogCount && selectCount);
    if (configured && analogCount && selectCount) {
      if (!setMatrixLayout(analog, analogCount, select, selectCount)) {
        defaultMatrixLayout(data_.matrixLayout);
        lastError_ = "matrix_layout_invalid_fallback_default";
      }
    } else {
      defaultMatrixLayout(data_.matrixLayout);
    }
  }

  const String timing = objectForKey(json, "scan_timing");
  if (!timing.isEmpty()) {
    setScanTiming(
        static_cast<uint16_t>(extractInt(timing, "target_fps", data_.scanTiming.targetFps)),
        static_cast<uint16_t>(extractInt(timing, "settle_us", data_.scanTiming.settleUs)),
        static_cast<uint16_t>(extractInt(timing, "send_every_n_frames", data_.scanTiming.sendEveryNFrames)));
  }

  const String streamBuffer = objectForKey(json, "stream_buffer");
  if (!streamBuffer.isEmpty()) {
    const bool enabled = extractBool(streamBuffer, "enabled", data_.streamBuffer.enabled);
    String mode = extractString(streamBuffer, "mode", data_.streamBuffer.mode);
    if (validStreamBufferMode(mode)) {
      setStreamBuffer(enabled, mode);
    }
  } else if (storedSchemaVersion < 3) {
    setStreamBuffer(true, "standard");
  }

  const String filter = objectForKey(json, "filter");
  if (!filter.isEmpty()) {
    const bool enabled = extractBool(filter, "enabled", data_.filter.enabled);
    const uint8_t median = static_cast<uint8_t>(extractInt(filter, "median", data_.filter.median));
    const float alpha = extractFloat(filter, "alpha", data_.filter.alpha);
    if (!setFilter(enabled, median, alpha)) {
      setFilter(false, kFilterDefaultMedian, kFilterDefaultAlpha);
      lastError_ = "filter_invalid_fallback_default";
    }
  }

  const String imu = objectForKey(json, "imu");
  if (!imu.isEmpty()) {
    data_.imuEnabled = extractBool(imu, "enabled", data_.imuEnabled);
  }

  const String dev = objectForKey(json, "dev");
  if (!dev.isEmpty()) {
    data_.devMode = extractBool(dev, "enabled", data_.devMode);
  }

  const String mag = objectForKey(json, "mag");
  if (!mag.isEmpty()) {
    data_.magEnabled = extractBool(mag, "enabled", data_.magEnabled);
    const int days = extractInt(mag, "cal_interval_days", data_.magCalIntervalDays);
    if (days >= 0 && days <= kMaxMagCalIntervalDays) {
      data_.magCalIntervalDays = static_cast<uint16_t>(days);
    }
    const String calJson = objectForKey(mag, "calibration");
    if (!calJson.isEmpty()) {
      MagCalibrationData cal;
      String calError;
      if (parseMagCalibrationJson(calJson, cal, calError) &&
          magcal::validate(cal) == magcal::ValidateResult::Ok) {
        data_.magCal = cal;
      } else {
        data_.magCal = MagCalibrationData();
        lastError_ = "mag_calibration_invalid_dropped";
      }
    }
  }

  data_.streamRawAdc = extractBool(json, "stream_raw_adc", data_.streamRawAdc);

  const String logging = objectForKey(json, "logging");
  if (!logging.isEmpty()) {
    const String level = extractString(logging, "level", data_.logging.level);
    const String mode = extractString(logging, "mode", data_.logging.mode);
    if (validLogLevel(level) && validLogMode(mode)) {
      setLogging(
          extractBool(logging, "enabled", data_.logging.enabled),
          level,
          mode,
          static_cast<size_t>(extractInt(logging, "max_bytes", data_.logging.maxBytes)));
    }
  }

  const String ota = objectForKey(json, "ota");
  if (!ota.isEmpty()) {
    // A config saved before update channels has no "channel" (stable) and
    // the board's stable manifest as manifest_url, which setOtaConfig turns
    // back into "follow the channel". An unknown channel keeps the current
    // one rather than failing the whole load.
    String channel = extractString(ota, "channel", data_.ota.channel);
    if (!isValidUpdateChannel(channel.c_str())) {
      channel = data_.ota.channel;
    }
    setOtaConfig(
        extractBool(ota, "auto_apply_on_boot", data_.ota.autoApplyOnBoot),
        extractString(ota, "manifest_url", data_.ota.manifestUrl),
        channel);
  }

  const String indicators = objectForKey(json, "indicators");
  const String boardLed = objectForKey(indicators, "board_led");
  if (!boardLed.isEmpty()) {
    setBoardLedBrightness(extractFloat(
        boardLed, "brightness", data_.boardLed.brightness));
  }
  const String batteryLed = objectForKey(indicators, "battery_led");
  if (!batteryLed.isEmpty()) {
    const int threshold = extractInt(
        batteryLed, "low_battery_threshold_percent",
        data_.batteryLed.lowBatteryThresholdPercent);
    if (threshold >= 0 && threshold <= 25) {
      setBatteryLedLowBatteryThreshold(static_cast<uint8_t>(threshold));
    }
  }
  const String actionButton = objectForKey(json, "action_button");
  if (!actionButton.isEmpty()) {
    setActionButtonActions(
        extractString(actionButton, "short_press", data_.actionButton.shortPress),
        extractString(actionButton, "long_press", data_.actionButton.longPress));
  }
  const String external = objectForKey(indicators, "external_led");
  if (!external.isEmpty()) {
    const String mode = extractString(external, "mode", data_.externalLed.mode);
    const String preset = extractString(external, "preset", data_.externalLed.preset);
    const String color = extractString(external, "color", data_.externalLed.color);
    if (validExternalLedMode(mode)) {
      setExternalLed(mode, preset, extractFloat(external, "brightness", data_.externalLed.brightness), color);
    }
  }
  const String oled = objectForKey(indicators, "oled");
  if (!oled.isEmpty()) {
    const String mode = extractString(oled, "mode", data_.oled.mode);
    if (validOledMode(mode)) {
      setOled(
          mode,
          extractString(oled, "page", data_.oled.page),
          static_cast<uint8_t>(extractInt(oled, "update_hz", data_.oled.updateHz)),
          static_cast<uint8_t>(extractInt(oled, "contrast", data_.oled.contrast)),
          static_cast<uint8_t>(extractInt(oled, "rotation", data_.oled.rotation)));
    }
  }

  const String transport = objectForKey(json, "transport");
  if (!transport.isEmpty()) {
    const String mode = extractString(transport, "mode", data_.transport.mode);
    const String hubMac = extractString(transport, "hub_mac", data_.transport.hubMac);
    if (validTransportMode(mode)) {
      setTransport(mode, hubMac);
    }
    data_.transport.lastKnownChannel = static_cast<uint8_t>(
        extractInt(transport, "last_known_channel", data_.transport.lastKnownChannel));
  }

  const String clock = objectForKey(json, "clock");
  if (!clock.isEmpty()) {
    // All-or-nothing, like set_clock_config: an out-of-range stored value
    // keeps the defaults rather than half-applying.
    setClockConfig(
        extractString(clock, "ntp_server", data_.clock.ntpServer),
        static_cast<uint32_t>(extractInt(clock, "ntp_interval_s", data_.clock.ntpIntervalS)),
        static_cast<uint32_t>(extractInt(clock, "sync_interval_s", data_.clock.syncIntervalS)));
  }

  return true;
}

String DeviceConfig::toJson() const {
  String out = "{";
  out += "\"schema_version\":";
  out += String(static_cast<unsigned int>(data_.schemaVersion));
  out += ",\"matrix_layout\":{\"configured\":";
  out += data_.matrixLayout.analogCount > 0 && data_.matrixLayout.selectCount > 0 ? "true" : "false";
  out += ",\"analog_pins\":";
  appendArray(out, data_.matrixLayout.analogPins, data_.matrixLayout.analogCount);
  out += ",\"select_pins\":";
  appendArray(out, data_.matrixLayout.selectPins, data_.matrixLayout.selectCount);
  out += "},\"scan_timing\":{\"target_fps\":";
  out += data_.scanTiming.targetFps;
  out += ",\"settle_us\":";
  out += data_.scanTiming.settleUs;
  out += ",\"send_every_n_frames\":";
  out += data_.scanTiming.sendEveryNFrames;
  out += "},\"stream_buffer\":{\"enabled\":";
  out += data_.streamBuffer.enabled ? "true" : "false";
  out += ",\"mode\":\"";
  out += jsonEscape(data_.streamBuffer.mode);
  out += "\",\"depth_frames\":";
  out += String(static_cast<unsigned int>(data_.streamBuffer.depthFrames));
  out += "},\"filter\":";
  out += filterJson();
  out += ",\"imu\":{\"enabled\":";
  out += data_.imuEnabled ? "true" : "false";
  out += "},\"mag\":{\"enabled\":";
  out += data_.magEnabled ? "true" : "false";
  out += ",\"cal_interval_days\":";
  out += String(static_cast<unsigned int>(data_.magCalIntervalDays));
  out += ",\"calibration\":";
  appendMagCalibrationJson(out, data_.magCal);
  out += "},\"stream_raw_adc\":";
  out += data_.streamRawAdc ? "true" : "false";
  out += ",\"logging\":";
  out += loggingJson();
  out += ",\"ota\":";
  out += otaJson();
  out += ",\"indicators\":{\"board_led\":{\"brightness\":";
  out += String(data_.boardLed.brightness, 2);
  out += "},\"battery_led\":{\"low_battery_threshold_percent\":";
  out += String(static_cast<unsigned int>(data_.batteryLed.lowBatteryThresholdPercent));
  out += "},\"external_led\":{\"mode\":\"";
  out += jsonEscape(data_.externalLed.mode);
  out += "\",\"preset\":\"";
  out += jsonEscape(data_.externalLed.preset);
  out += "\",\"color\":\"";
  out += jsonEscape(data_.externalLed.color);
  out += "\",\"brightness\":";
  out += String(data_.externalLed.brightness, 2);
  out += "},\"oled\":{\"mode\":\"";
  out += jsonEscape(data_.oled.mode);
  out += "\",\"page\":\"";
  out += jsonEscape(data_.oled.page);
  out += "\",\"update_hz\":";
  out += String(static_cast<unsigned int>(data_.oled.updateHz));
  out += ",\"contrast\":";
  out += String(static_cast<unsigned int>(data_.oled.contrast));
  out += ",\"rotation\":";
  out += String(static_cast<unsigned int>(data_.oled.rotation));
  out += "}},\"action_button\":";
  out += actionButtonJson();
  out += ",\"transport\":";
  out += transportJson();
  out += ",\"clock\":";
  out += clockJson();
  out += ",\"dev\":{\"enabled\":";
  out += data_.devMode ? "true" : "false";
  out += "}}";
  return out;
}

String DeviceConfig::lastErrorJson() const {
  String out = "\"";
  out += jsonEscape(lastError_);
  out += "\"";
  return out;
}

}  // namespace nhos
