#pragma once

#include <Arduino.h>

#include "Config.h"
#include "MagCalibration.h"
#include "Storage.h"
#include "UpdateChannel.h"

namespace nhos {

struct MatrixLayoutConfig {
  uint8_t analogPins[kRows] = {0};
  uint8_t selectPins[kCols] = {0};
  size_t analogCount = 0;
  size_t selectCount = 0;
};

struct ScanTimingConfig {
  uint16_t targetFps = kDefaultTargetFps;
  uint16_t settleUs = kDefaultSettleUs;
  uint16_t sendEveryNFrames = kDefaultSendEveryNFrames;
};

struct StreamBufferConfig {
  bool enabled = true;
  String mode = "standard";
  uint8_t depthFrames = 3;
};

constexpr uint8_t kFilterMedianMax = 5;
constexpr uint8_t kFilterDefaultMedian = 3;
constexpr float kFilterDefaultAlpha = 0.25f;
constexpr float kFilterAlphaMin = 0.05f;
constexpr float kFilterAlphaMax = 0.6f;

struct FilterConfig {
  bool enabled = false;
  uint8_t median = kFilterDefaultMedian;
  float alpha = kFilterDefaultAlpha;
};

struct ExternalLedConfig {
  String mode = "off";
  String preset = "system_status";
  float brightness = 0.35f;
  String color = "teal";
};

// The system and battery pixels are a separate onboard WS2812B chain from
// the optional FPC LED strip. Keep its intensity in device config so every
// v1.5.F boots at a comfortable level without muting external indicators.
struct BoardLedConfig {
  float brightness = 0.30f;
};

struct BatteryLedConfig {
  uint8_t lowBatteryThresholdPercent = 10;
};

struct ActionButtonConfig {
  String shortPress = "none";
  String longPress = "soft_off";
};

struct OledConfig {
  String mode = "off";
  String page = "live_status";
  uint8_t updateHz = 1;
  uint8_t contrast = 128;
  uint8_t rotation = 0;
};

struct LogConfig {
  bool enabled = true;
  String level = "info";
  String mode = "standard";
  size_t maxBytes = kDefaultLogMaxBytes;
};

struct OtaConfig {
  bool autoApplyOnBoot = true;
  // "stable" or "beta" (UpdateChannel.h). Every board starts on stable.
  String channel = kUpdateChannelStable;
  // An operator's custom manifest, which overrides the channel. Empty means
  // "follow the channel" -- the normal case; see resolvedManifestUrl().
  String manifestUrl;
};

// New Horizons Direct: which transport StreamTransport should use.
// Defaults to "wifi_udp" so existing lab devices are unaffected unless
// explicitly switched (via the `set_transport` command or local config
// edit). `hubMac` is only meaningful in "espnow" mode ("AA:BB:CC:DD:EE:FF"
// format). `lastKnownChannel` is a fast-reconnect hint for EspNowPairing's
// channel scan (0 = unknown, scan from scratch) -- the Hub's own WiFi-STA
// channel can change between boots, so this is a hint, not a guarantee.
struct TransportConfig {
  String mode = "wifi_udp";
  String hubMac = "";
  uint8_t lastKnownChannel = 0;
};

// Clock service tuning (see ClockService.h). syncIntervalS paces the time
// exchange with the Gateway (WiFi) or Hub (ESP-NOW); ntpServer/ntpIntervalS
// are the WiFi-mode fallback when no Gateway answers.
struct ClockConfig {
  String ntpServer = kDefaultNtpServer;
  uint32_t ntpIntervalS = kDefaultNtpIntervalS;
  uint16_t syncIntervalS = kDefaultSyncIntervalS;
};

struct DeviceConfigData {
  uint8_t schemaVersion = 1;
  MatrixLayoutConfig matrixLayout;
  ScanTimingConfig scanTiming;
  StreamBufferConfig streamBuffer;
  FilterConfig filter;
  bool imuEnabled = true;
  // Magnetometer: off unless turned on (a device updated from a firmware
  // without this key comes up off too). Turning it on from the Desktop /
  // Studio / Pocket runs the calibration wizard first.
  bool magEnabled = false;
  // Days after a calibration before the apps remind to redo it; 0 = never.
  uint16_t magCalIntervalDays = kDefaultMagCalIntervalDays;
  MagCalibrationData magCal;
  bool streamRawAdc = false;
  LogConfig logging;
  OtaConfig ota;
  BoardLedConfig boardLed;
  BatteryLedConfig batteryLed;
  ActionButtonConfig actionButton;
  ExternalLedConfig externalLed;
  OledConfig oled;
  TransportConfig transport;
  ClockConfig clock;
  // Developer option: NH IDE (Studio / Desktop) debugs apps only on a device
  // that has it on, and app log() lines become app events only while it is on
  // (AppManager::setDevMode). Switched through set_dev_mode; persists.
  bool devMode = false;
};

class DeviceConfig {
 public:
  bool load(Storage& storage);
  bool save(Storage& storage);

  const DeviceConfigData& data() const;
  DeviceConfigData& mutableData();

  bool setMatrixLayout(const uint8_t* analogPins, size_t analogCount, const uint8_t* selectPins, size_t selectCount);
  bool setScanTiming(uint16_t targetFps, uint16_t settleUs, uint16_t sendEveryNFrames);
  bool setStreamBuffer(bool enabled, const String& mode);
  bool setFilter(bool enabled, uint8_t median, float alpha);
  bool setImuEnabled(bool enabled);
  bool setMagEnabled(bool enabled);
  bool setMagCalIntervalDays(uint16_t days);
  // Validated by the caller (magcal::validate).
  void setMagCalibration(const MagCalibrationData& cal);
  bool setStreamRawAdc(bool enabled);
  bool setLogging(bool enabled, const String& level, const String& mode, size_t maxBytes);
  // `channel` must be a valid update channel. A `manifestUrl` equal to the
  // board's stable manifest is stored as empty (follow the channel): that is
  // what every device had saved before channels existed, and keeping it
  // literally would pin those devices to stable even after a switch to beta.
  bool setOtaConfig(bool autoApplyOnBoot, const String& manifestUrl, const String& channel);
  // The manifest the device actually checks: the custom URL when one is
  // set, otherwise the board's manifest for its channel.
  String resolvedManifestUrl() const;
  bool setBoardLedBrightness(float brightness);
  bool setBatteryLedLowBatteryThreshold(uint8_t lowBatteryThresholdPercent);
  bool setActionButtonActions(const String& shortPress, const String& longPress);
  bool setExternalLed(const String& mode, const String& preset, float brightness, const String& color);
  bool setOled(const String& mode, const String& page, uint8_t updateHz, uint8_t contrast, uint8_t rotation);
  bool setTransport(const String& mode, const String& hubMac);
  void setTransportLastKnownChannel(uint8_t channel);
  bool setClockConfig(const String& ntpServer, uint32_t ntpIntervalS, uint32_t syncIntervalS);
  void setDevMode(bool enabled) { data_.devMode = enabled; }

  String statusJson() const;
  String filterJson() const;
  String loggingJson() const;
  String otaJson() const;
  String streamBufferJson() const;
  String transportJson() const;
  String clockJson() const;
  String actionButtonJson() const;
  String configJson() const;

  static bool validLogLevel(const String& level);
  static bool validLogMode(const String& mode);
  static bool validStreamBufferMode(const String& mode);
  static bool validExternalLedMode(const String& mode);
  static String canonicalExternalLedPreset(const String& preset);
  static bool validOledMode(const String& mode);
  static bool validTransportMode(const String& mode);
  static bool validHubMac(const String& mac);

 private:
  void setDefaults();
  bool applyJson(const String& json);
  String toJson() const;
  String lastErrorJson() const;

  DeviceConfigData data_;
  bool loaded_ = false;
  String lastError_;
};

}  // namespace nhos
