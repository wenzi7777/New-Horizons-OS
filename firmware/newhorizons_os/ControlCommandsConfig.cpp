// ControlServer command handlers: config_*, capabilities and the set_* setters.
//
// One member per command, registered in ControlCommandTable.cpp. A handler
// never checks maintenance mode itself: the table's kCmdNeedsMaintenance
// flag is enforced once, in processCommand(), before it runs.
#include "ControlServer.h"
#include "EspNowOtaReceiver.h"
#include <esp_timer.h>
#include <memory>
#include <new>
#include <utility>
#include <vector>
#include "BoardConfig.h"
#include "StrapGuard.h"
#include "Config.h"
#include "BatteryStatusJsonMerge.h"
#include "ActionButtonPolicy.h"
#include "EspNowPairing.h"  // kEspNowPairingFailFlagKey, so this stays in sync with EspNowPairing.cpp's own check
#include "EspNowTimeWire.h"
#include "JsonUtils.h"
#include "MagCalibration.h"
#include "MagCalibrationJson.h"
#include "MagnetometerManager.h"
#include "SensorRates.h"
#include "ReplyPacing.h"
#include "UpdateChannel.h"
#include "Watchdog.h"
#include "VersionCompare.h"

namespace nhos {

// config_schema
String ControlServer::cmdConfigSchema(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  return ok(cmd, "config_schema", ConfigRegistry::schemaJson());
}

// config_get
String ControlServer::cmdConfigGet(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!deviceConfig_) {
    return error(cmd, "config_unavailable");
  }
  const String path = extractString(request, "path");
  if (path.isEmpty()) {
    return ok(cmd, "config_get", ConfigRegistry::valuesJson(*deviceConfig_, governor_, storage_));
  }
  String value;
  if (!ConfigRegistry::readValue(path, *deviceConfig_, governor_, storage_, value)) {
    return error(cmd, "unknown_config_path");
  }
  String data = "{\"path\":\"";
  data += jsonEscape(path);
  data += "\",\"value\":\"";
  data += jsonEscape(value);
  data += "\"}";
  return ok(cmd, "config_get", data);
}

// config_set
String ControlServer::cmdConfigSet(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  const String path = extractString(request, "path");
  const String value = extractString(request, "value");
  if (path.isEmpty()) {
    return error(cmd, "path_required");
  }
  if (!deviceConfig_) {
    return error(cmd, "config_unavailable");
  }
  const ConfigEntry* entry = ConfigRegistry::find(path);
  if (entry == nullptr) {
    return error(cmd, "unknown_config_path");
  }
  if (value.isEmpty()) {
    return error(cmd, "value_required");
  }
  // Depth-1 by construction: every table entry points at a set_* handler,
  // never back here. Asserted rather than assumed because the recursion
  // costs a second String-heavy processCommand() stack frame, and this
  // task's stack has overflowed before under exactly that pressure (see
  // EspNowPairing.h's responseFrags_ comment).
  if (strncmp(entry->command, "config_", 7) == 0) {
    return error(cmd, "config_path_not_writable");
  }
  // Validate and render before dispatching. Without this a value the
  // handler's extractor cannot parse is silently replaced by that
  // argument's compile-time default and still reported as success --
  // observed on hardware with a quoted "30" for scan.target_fps.
  String encoded;
  String encodeError;
  if (!ConfigRegistry::encodeValue(*entry, value, encoded, encodeError)) {
    return error(cmd, String("value_rejected:") + encodeError);
  }
  // Synthesise the request the owning set_* handler already accepts and
  // dispatch to it, rather than reimplementing its validation here. That
  // handler stays the single owner of range-checking, persistence and the
  // apply step, so this generic path cannot drift away from the specific
  // one.
  //
  // EVERY argument that handler consumes is included, filled from the
  // current value and overridden only for the requested path. The set_*
  // handlers default an argument they did not receive to its compile-time
  // default rather than to its current value, so a single-field write that
  // omitted its siblings would silently reset them -- e.g. writing
  // scan.target_fps alone would also snap settle_us and
  // send_every_n_frames back to their defaults.
  String synthesized = "{\"command\":\"";
  synthesized += entry->command;
  synthesized += "\"";
  const ConfigEntry* all = ConfigRegistry::entries();
  for (size_t i = 0; i < ConfigRegistry::entryCount(); ++i) {
    const ConfigEntry& sibling = all[i];
    if (strcmp(sibling.command, entry->command) != 0) {
      continue;
    }
    String rendered;
    if (strcmp(sibling.path, entry->path) == 0) {
      rendered = encoded;
    } else {
      String current;
      String siblingError;
      if (!ConfigRegistry::readValue(String(sibling.path), *deviceConfig_, governor_, storage_,
                                     current) ||
          !ConfigRegistry::encodeValue(sibling, current, rendered, siblingError)) {
        continue;
      }
    }
    synthesized += ",\"";
    synthesized += sibling.argument;
    synthesized += "\":";
    synthesized += rendered;
  }
  synthesized += "}";
  return processCommand(synthesized);
}

// capabilities
String ControlServer::cmdCapabilities(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  // What a client needs to know before talking to this device: which
  // protocol, which config surface, and which board features exist. Lets
  // the Desktop generate its settings UI instead of hardcoding it.
  String data = "{\"protocol\":\"";
  data += kProtocolName;
  data += "\",\"firmware_version\":\"";
  data += kFirmwareVersion;
  data += "\",\"hardware_model\":\"";
  data += jsonEscape(kHardwareModel);
  data += "\",\"config_schema_hash\":";
  data += String(ConfigRegistry::schemaHash());
  data += ",\"config_entry_count\":";
  data += String(static_cast<unsigned>(ConfigRegistry::entryCount()));
  // A client caches the `commands` reply and refetches it only when this
  // hash changes (v1.15.0+).
  size_t commandCount = 0;
  commandTable(commandCount);
  data += ",\"command_schema_hash\":";
  data += String(commandSchemaHash());
  data += ",\"command_count\":";
  data += String(static_cast<unsigned>(commandCount));
  data += ",\"features\":{\"magnetometer\":";
  data += NHOS_BOARD_HAS_MAG ? "true" : "false";
  data += ",\"battery_gauge\":";
  data += NHOS_BOARD_HAS_MAX17048 ? "true" : "false";
  data += ",\"action_button\":";
  data += NHOS_BOARD_HAS_BUTTON ? "true" : "false";
  data += ",\"external_led\":";
  data += NHOS_BOARD_HAS_EXT_LED ? "true" : "false";
  data += ",\"oled\":";
  data += NHOS_BOARD_HAS_OLED ? "true" : "false";
  data += ",\"gpio_wake\":";
  data += NHOS_BOARD_SUPPORTS_GPIO_WAKE ? "true" : "false";
  data += ",\"dac_vref\":";
  data += NHOS_BOARD_HAS_DAC_VREF ? "true" : "false";
  data += ",\"calibration_switch\":";
  data += NHOS_BOARD_HAS_PCA9536 ? "true" : "false";
  data += ",\"range_modes\":";
  data += NHOS_BOARD_HAS_DAC_VREF ? "true" : "false";
  data += ",\"battery_id\":";
  data += NHOS_BOARD_HAS_BATID ? "true" : "false";
  data += ",\"ota_channels\":true";
  data += "},\"subsystems\":{\"scheduler\":";
  data += scheduler_ != nullptr ? "true" : "false";
  data += ",\"services\":";
  data += services_ != nullptr ? "true" : "false";
  data += ",\"faults\":";
  data += faults_ != nullptr ? "true" : "false";
  data += ",\"health\":";
  data += lifetime_ != nullptr ? "true" : "false";
  data += ",\"procfs\":";
  data += proc_ != nullptr ? "true" : "false";
  data += ",\"airtime_arbiter\":";
  data += arbiter_ != nullptr ? "true" : "false";
  data += ",\"apps\":";
  data += apps_ != nullptr ? "true" : "false";
  data += ",\"flow_engine\":";
  data += appRegistry_ != nullptr ? "true" : "false";
  data += ",\"app_registry\":";
  data += appRegistry_ != nullptr ? "true" : "false";
  data += ",\"app_view\":";
  data += apps_ != nullptr ? "true" : "false";
  data += "}}";
  return ok(cmd, "capabilities", data);
}

// set_power_profile
String ControlServer::cmdSetPowerProfile(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!governor_ || !storage_) {
    return error(cmd, "governor_unavailable");
  }
  const String name = extractString(request, "profile");
  if (name.isEmpty()) {
    return error(cmd, "profile_required");
  }
  const PowerProfile profile = PowerGovernor::profileFromName(name.c_str());
  // profileFromName() falls back to performance for anything it does not
  // recognise; reject rather than silently applying the wrong profile.
  if (strcmp(PowerGovernor::profileName(profile), name.c_str()) != 0) {
    return error(cmd, "profile_invalid");
  }
  governor_->setProfile(profile);
  storage_->putString("power_profile", name);
  return ok(cmd, "power_profile_updated", governor_->statusJson());
}

// set_time
String ControlServer::cmdSetTime(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!clock_) {
    return error(cmd, "clock_unavailable");
  }
  // Milliseconds since the Unix epoch. Sent as a string because a
  // millisecond epoch overflows the int the other extractors use.
  const String epochText = extractString(request, "epoch_ms");
  if (epochText.isEmpty()) {
    return error(cmd, "epoch_ms_required");
  }
  const uint64_t epochMs = strtoull(epochText.c_str(), nullptr, 10);
  // `force` marks an explicit user action ("use this computer's time");
  // without it a better source already in charge (SNTP/Hub) wins.
  const ClockSubmitResult result =
      clock_->setEpochMs(epochMs, TimeSource::Host, extractBool(request, "force", false));
  if (result == ClockSubmitResult::Rejected) {
    return error(cmd, "epoch_rejected");
  }
  if (result == ClockSubmitResult::Ignored) {
    return error(cmd, "better_source_active");
  }
  return ok(cmd, "time_set", clock_->statusJson());
}

// set_clock_config
String ControlServer::cmdSetClockConfig(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!clock_ || !deviceConfig_) {
    return error(cmd, "clock_unavailable");
  }
  const ClockConfig& current = deviceConfig_->data().clock;
  String ntpServer = extractString(request, "ntp_server");
  if (ntpServer.isEmpty()) {
    ntpServer = current.ntpServer;
  }
  const int ntpIntervalS = extractInt(request, "ntp_interval_s", static_cast<int>(current.ntpIntervalS));
  const int syncIntervalS = extractInt(request, "sync_interval_s", current.syncIntervalS);
  if (ntpIntervalS <= 0 || syncIntervalS <= 0 ||
      !deviceConfig_->setClockConfig(ntpServer, static_cast<uint32_t>(ntpIntervalS),
                                     static_cast<uint32_t>(syncIntervalS))) {
    return error(cmd, "clock_config_invalid");
  }
  if (!deviceConfig_->save(*storage_)) {
    return error(cmd, "config_write_failed");
  }
  clock_->configure(*deviceConfig_);
  return ok(cmd, "clock_config_updated", clockStatusData());
}

// set_scan_timing
String ControlServer::cmdSetScanTiming(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  uint16_t fps = static_cast<uint16_t>(extractInt(request, "target_fps", kDefaultTargetFps));
  uint16_t settle = static_cast<uint16_t>(extractInt(request, "settle_us", kDefaultSettleUs));
  uint16_t sendEvery = static_cast<uint16_t>(extractInt(request, "send_every_n_frames", kDefaultSendEveryNFrames));
  if (!scanner_->setTiming(fps, settle, sendEvery)) {
    return error(cmd, "scan_timing_invalid");
  }
  applySensorRates(*scanner_, imu_, magnetometer_);
  if (deviceConfig_) {
    deviceConfig_->setScanTiming(fps, settle, sendEvery);
    if (!deviceConfig_->save(*storage_)) {
      return error(cmd, "config_write_failed");
    }
  }
  return ok(cmd, "scan_timing_updated", scanTimingStatusJson());
}

// set_transport
String ControlServer::cmdSetTransport(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  // New Horizons Direct device migration (plan section 5): lets a Hub
  // (over ESP-NOW) or the existing Gateway/Desktop path (over UDP)
  // switch this device between wifi_udp and espnow transport modes.
  // Takes effect on next boot -- deliberately does not attempt a live
  // in-place transport swap, which would need to tear down/reinit
  // WiFiUDP or ESP-NOW mid-loop.
  if (!deviceConfig_) {
    return error(cmd, "config_unavailable");
  }
  const String mode = extractString(request, "mode");
  const String hubMac = extractString(request, "hub_mac");
  if (!deviceConfig_->setTransport(mode, hubMac)) {
    return error(cmd, "transport_invalid");
  }
  // Clear any stale ESP-NOW pairing-timeout flag from an unrelated past
  // failure -- otherwise a device freshly (and correctly) reconfigured
  // here to a new, reachable Hub would bounce straight to the WiFi
  // portal on its very next boot because of leftover state. Mirrors
  // WifiManager.cpp's portal-driven "Direct/Hub" path, which does the
  // same for the same reason.
  if (storage_) {
    storage_->putUInt(kEspNowPairingFailFlagKey, 0);
  }
  if (!deviceConfig_->save(*storage_)) {
    return error(cmd, "config_write_failed");
  }
  return ok(cmd, "transport_updated_reboot_required", deviceConfig_->transportJson());
}

// set_stream_buffer
String ControlServer::cmdSetStreamBuffer(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!deviceConfig_) {
    return error(cmd, "config_unavailable");
  }
  const bool enabled = extractBool(request, "enabled", deviceConfig_->data().streamBuffer.enabled);
  String mode = extractString(request, "mode");
  if (mode.isEmpty()) {
    mode = deviceConfig_->data().streamBuffer.mode;
  }
  if (!deviceConfig_->setStreamBuffer(enabled, mode)) {
    return error(cmd, "stream_buffer_invalid");
  }
  if (!scanner_->setStreamBufferConfig(deviceConfig_->data().streamBuffer.enabled, deviceConfig_->data().streamBuffer.depthFrames)) {
    return error(cmd, "stream_buffer_invalid");
  }
  if (!deviceConfig_->save(*storage_)) {
    return error(cmd, "config_write_failed");
  }
  String data = "{";
  bool first = true;
  jsonRawField(data, "stream_buffer", deviceConfig_->streamBufferJson(), first);
  jsonRawField(data, "scan_health", scanner_->healthJson(), first);
  String runtime = "{";
  bool runtimeFirst = true;
  jsonRawField(runtime, "stream_buffer", deviceConfig_->streamBufferJson(), runtimeFirst);
  runtime += "}";
  jsonRawField(data, "runtime", runtime, first);
  data += "}";
  return ok(cmd, "stream_buffer_updated", data);
}

// set_matrix_layout
String ControlServer::cmdSetMatrixLayout(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  uint8_t rows[kRows];
  uint8_t cols[kCols];
  size_t rowCount = extractArray(request, "analog_pins", rows, kRows);
  size_t colCount = extractArray(request, "select_pins", cols, kCols);
#if NHOS_BOARD_HAS_DAC_VREF
  // D13 (GPIO45) about to be scanned: Vref comes down to the strap-safe
  // ceiling before the first frame drives it (StrapGuard).
  if (vref_ && vref_->available()) {
    for (size_t i = 0; i < colCount && i < kCols; ++i) {
      if (cols[i] == kStrapGpio) {
        StrapGuard::beforeColumnSelected(*vref_);
        if (range_) {
          range_->setVrefMv(static_cast<float>(vref_->vrefMv()));
        }
        break;
      }
    }
  }
#endif
  if (!scanner_->setLayout(rows, rowCount, cols, colCount)) {
    return error(cmd, "matrix_layout_invalid");
  }
  if (deviceConfig_) {
    deviceConfig_->setMatrixLayout(rows, rowCount, cols, colCount);
    if (!deviceConfig_->save(*storage_)) {
      return error(cmd, "config_write_failed");
    }
  }
  if (calibration_) {
    calibration_->setLayout(rows, rowCount, cols, colCount);
  }
  if (boot_->mode() == RunMode::Normal && scanner_->hasLayout() && !scanner_->active() &&
      !(services_ && services_->isOperatorStopped("scanner"))) {
    scanner_->start();
    Serial.println(F("scan_task_started_by_layout_update"));
  }
  return ok(cmd, "matrix_layout_updated", layoutStatusJson());
}

// set_wifi
String ControlServer::cmdSetWifi(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  String ssid = extractString(request, "ssid");
  String password = extractString(request, "password");
  if (!wifi_->applyCredentials(ssid, password)) {
    return error(cmd, "wifi_connect_failed");
  }
  if (wifi_->wired()) {
    // On the USB cable: saved and tested, the radio is off again; it joins
    // once unplugged (PROTOCOL.md 9).
    return ok(cmd, "wifi_verified", wifi_->lastTestJson());
  }
  return ok(cmd, "wifi_updated", wifi_->statusJson());
}

// wifi_scan
String ControlServer::cmdWifiScan(const CommandContext& ctx) {
  const bool refresh = extractBool(ctx.request, "refresh", false);
  return ok(ctx.cmd, "wifi_scan", wifi_->scanJson(refresh));
}

// set_charge_profile
String ControlServer::cmdSetChargeProfile(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!power_) {
    return error(cmd, "power_unavailable");
  }
  if (!power_->supportsChargeProfiles()) {
    String data = "{\"battery\":";
    data += power_->statusJson();
    data += "}";
    return ok(cmd, "charge_profile_unsupported", data);
  }
  const String profile = extractString(request, "profile");
  if (!power_->applyProfileByName(profile)) {
    String reason = power_->supportsChargeProfiles() ? "charge_profile_failed" : "charge_profile_unsupported";
    return error(cmd, reason);
  }
  storage_->putString("charge_profile", power_->profileName());
  String data = "{\"battery\":";
  data += power_->statusJson();
  data += "}";
  return ok(cmd, "charge_profile_updated", data);
}

// set_action_button
String ControlServer::cmdSetActionButton(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
#if !NHOS_BOARD_HAS_CONFIGURABLE_BUTTON
  return error(cmd, "action_button_unsupported");
#else
  if (!deviceConfig_) {
    return error(cmd, "config_unavailable");
  }
  const String shortPress = extractString(request, "short_press");
  const String longPress = extractString(request, "long_press");
  const ActionButtonConfig previous = deviceConfig_->data().actionButton;
  if (shortPress.isEmpty() || longPress.isEmpty() ||
      !deviceConfig_->setActionButtonActions(shortPress, longPress)) {
    return error(cmd, "action_button_invalid");
  }
  if (!deviceConfig_->save(*storage_)) {
    deviceConfig_->setActionButtonActions(previous.shortPress, previous.longPress);
    return error(cmd, "config_write_failed");
  }
  String data = "{\"action_button\":";
  data += actionButtonStatusJson();
  data += "}";
  return ok(cmd, "action_button_updated", data);
#endif
}

// set_filter
String ControlServer::cmdSetFilter(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!deviceConfig_ || !scanner_) {
    return error(cmd, "config_unavailable");
  }
  const bool enabled = extractBool(request, "enabled", deviceConfig_->data().filter.enabled);
  const uint8_t median = static_cast<uint8_t>(extractInt(request, "median", deviceConfig_->data().filter.median));
  const float alpha = extractFloat(request, "alpha", deviceConfig_->data().filter.alpha);
  if (!deviceConfig_->setFilter(enabled, median, alpha) || !scanner_->setFilterConfig(deviceConfig_->data().filter)) {
    return error(cmd, "filter_invalid");
  }
  if (!deviceConfig_->save(*storage_)) {
    return error(cmd, "config_write_failed");
  }
  String data = "{";
  bool first = true;
  jsonRawField(data, "filter", deviceConfig_->filterJson(), first);
  jsonRawField(data, "config", deviceConfig_->statusJson(), first);
  data += "}";
  return ok(cmd, "filter_updated", data);
}

// set_raw_adc
String ControlServer::cmdSetRawAdc(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!deviceConfig_ || !scanner_) {
    return error(cmd, "config_unavailable");
  }
  const bool enabled = extractBool(request, "enabled", deviceConfig_->data().streamRawAdc);
  deviceConfig_->setStreamRawAdc(enabled);
  scanner_->setStreamRawAdc(enabled);
  if (!deviceConfig_->save(*storage_)) {
    return error(cmd, "config_write_failed");
  }
  String data = "{";
  bool first = true;
  jsonBoolField(data, "stream_raw_adc", deviceConfig_->data().streamRawAdc, first);
  jsonRawField(data, "config", deviceConfig_->statusJson(), first);
  data += "}";
  return ok(cmd, "raw_adc_updated", data);
}

// set_battery_profile
String ControlServer::cmdSetBatteryProfile(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!batteryProfileCommandSupported(NHOS_BOARD_HAS_MAX17048)) {
    // Old boards instantiate the manager for uniform status reporting, but
    // do not have a gauge-backed battery profile or a safe manual target.
    // Reject before touching NVS so no latent cross-board setting persists.
    return error(cmd, "battery_profile_unavailable");
  }
  if (!batteryGauge_ || !storage_) {
    return error(cmd, "battery_profile_unavailable");
  }
  const int capacityMah = extractInt(request, "capacity_mah", 0);
  const int maxChargeCurrentMa = extractInt(request, "max_charge_current_ma", 0);
  if (capacityMah <= 0 || capacityMah > 65535 || maxChargeCurrentMa <= 0 ||
      maxChargeCurrentMa > 65535 ||
      !validManualBatteryProfile(static_cast<uint16_t>(capacityMah),
                                 static_cast<uint16_t>(maxChargeCurrentMa))) {
    return error(cmd, "battery_profile_invalid");
  }
  const ManualBatteryProfile profile{
      static_cast<uint16_t>(capacityMah),
      static_cast<uint16_t>(maxChargeCurrentMa), true};
  // These dedicated NVS keys deliberately bypass DeviceConfig: a battery
  // identity is hardware safety data, not a transport/UI preference.
  // Keys within NVS's 15-character limit: the original
  // battery_profile_capacity_mah / _max_charge_current_ma were too long, so
  // the write always failed and the profile was gone after every reboot.
  // Nothing was ever stored under the old names, so there is no migration.
  storage_->putUInt("bat_cap_mah", profile.capacityMah);
  storage_->putUInt("bat_max_chg_ma", profile.maxChargeCurrentMa);
  batteryGauge_->setManualProfile(profile);
  String data = "{";
  bool first = true;
  jsonRawField(data, "battery", batteryStatusJson(), first);
  jsonRawField(data, "battery_gauge", batteryGauge_->statusJson(), first);
  data += "}";
  return ok(cmd, "battery_profile_updated", data);
}

// set_dev_mode
String ControlServer::cmdSetDevMode(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  bool enabled = false;
  if (!jsonExtractBool(ctx.request, "enabled", enabled)) {
    // No default on purpose: a malformed request must not change it.
    return error(cmd, "enabled_required");
  }
  if (deviceConfig_ == nullptr) {
    return error(cmd, "config_unavailable");
  }
  deviceConfig_->setDevMode(enabled);
  if (!deviceConfig_->save(*storage_)) {
    return error(cmd, "config_write_failed");
  }
  if (apps_ != nullptr) {
    apps_->setDevMode(enabled);
  }
  String data = "{";
  bool first = true;
  jsonBoolField(data, "dev_mode", enabled, first);
  data += "}";
  return ok(cmd, enabled ? "dev_mode_on" : "dev_mode_off", data);
}

// set_imu
String ControlServer::cmdSetImu(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  const bool enabled = extractBool(request, "enabled", true);
  if (deviceConfig_) {
    deviceConfig_->setImuEnabled(enabled);
    if (!deviceConfig_->save(*storage_)) {
      return error(cmd, "config_write_failed");
    }
  }
  if (services_ && services_->isOperatorStopped("imu")) {
    // Persisting "on" is an explicit start; persisting "off" leaves the
    // runtime stop as it is (the IMU is already down).
    if (enabled) {
      services_->start("imu");
    }
  } else if (imu_) {
    imu_->setEnabled(enabled);
  }
  // GCU: the IMU driver hosts the BMM150, so the magnetometer follows.
  syncMagnetometerFromConfig();
  String data = "{\"imu\":";
  data += imu_ ? imu_->statusJson() : "{}";
  data += ",\"config\":";
  data += deviceConfig_ ? deviceConfig_->statusJson() : "{}";
  data += "}";
  return ok(cmd, "config_stored", data);
}

void ControlServer::syncMagnetometerFromConfig() {
  if (!magnetometer_ || !deviceConfig_) return;
  syncMagnetometer(magnetometer_, deviceConfig_->data().magEnabled,
                   services_ && services_->isOperatorStopped("magnetometer"), imu_);
}

// set_mag
String ControlServer::cmdSetMag(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
#if !NHOS_BOARD_HAS_MAG
  (void)request;
  return error(cmd, "magnetometer_not_supported");
#else
  bool enabled = false;
  const bool hasEnabled = jsonExtractBool(request, "enabled", enabled);
  long days = 0;
  const bool hasDays = jsonExtractInt(request, "cal_interval_days", days);
  if (!hasEnabled && !hasDays) {
    return error(cmd, "set_mag_requires_enabled_or_cal_interval_days");
  }
  if (hasDays && (days < 0 || days > kMaxMagCalIntervalDays)) {
    return error(cmd, "mag_cal_interval_days_invalid");
  }
  if (deviceConfig_) {
    if (hasEnabled) deviceConfig_->setMagEnabled(enabled);
    if (hasDays) deviceConfig_->setMagCalIntervalDays(static_cast<uint16_t>(days));
    if (!deviceConfig_->save(*storage_)) {
      return error(cmd, "config_write_failed");
    }
  }
  if (magnetometer_ && hasDays) {
    magnetometer_->setCalibrationIntervalDays(static_cast<uint16_t>(days));
  }
  if (hasEnabled) {
    if (services_ && services_->isOperatorStopped("magnetometer")) {
      // Persisting "on" is an explicit start; "off" leaves the stop alone.
      if (enabled) services_->start("magnetometer");
    } else {
      syncMagnetometerFromConfig();
    }
  }
  String data = "{\"magnetometer\":";
  data += magnetometer_ ? magnetometer_->statusJson() : "{}";
  data += ",\"config\":";
  data += deviceConfig_ ? deviceConfig_->statusJson() : "{}";
  data += "}";
  return ok(cmd, "config_stored", data);
#endif
}

// set_mag_calibration
String ControlServer::cmdSetMagCalibration(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
#if !NHOS_BOARD_HAS_MAG
  (void)request;
  return error(cmd, "magnetometer_not_supported");
#else
  MagCalibrationData cal;
  bool clear = false;
  if (jsonExtractBool(request, "clear", clear) && clear) {
    cal = MagCalibrationData();
  } else {
    String parseError;
    if (!parseMagCalibrationJson(request, cal, parseError)) {
      return error(cmd, parseError);
    }
    if (cal.mode == MagCalibrationMode::None) {
      return error(cmd, "mag_calibration_mode_required");
    }
    const magcal::ValidateResult result = magcal::validate(cal);
    if (result != magcal::ValidateResult::Ok) {
      return error(cmd, magcal::validateResultName(result));
    }
  }
  if (deviceConfig_) {
    deviceConfig_->setMagCalibration(cal);
    if (!deviceConfig_->save(*storage_)) {
      return error(cmd, "config_write_failed");
    }
  }
  if (magnetometer_) magnetometer_->setCalibration(cal);
  String data = "{\"magnetometer\":";
  data += magnetometer_ ? magnetometer_->statusJson() : "{}";
  data += "}";
  return ok(cmd, clear ? "mag_calibration_cleared" : "mag_calibration_stored", data);
#endif
}

// set_log
String ControlServer::cmdSetLog(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!deviceConfig_) {
    return error(cmd, "config_unavailable");
  }
  // With a tag, this sets that subsystem's level only and leaves the
  // persisted global logging config alone -- per-tag levels are a runtime
  // debugging lever, not device configuration.
  const String tag = extractString(request, "tag");
  if (!tag.isEmpty()) {
    const String tagLevel = extractString(request, "level");
    if (tagLevel.isEmpty()) {
      return error(cmd, "level_required");
    }
    if (!storage_->setTagLevel(tag.c_str(), Storage::parseLogLevel(tagLevel))) {
      return error(cmd, "tag_level_rejected");
    }
    return ok(cmd, "log_tag_level_updated", storage_->tagLevelsJson());
  }
  const bool enabled = extractBool(request, "enabled", deviceConfig_->data().logging.enabled);
  String level = extractString(request, "level");
  if (level.isEmpty()) {
    level = deviceConfig_->data().logging.level;
  }
  String mode = extractString(request, "mode");
  if (mode.isEmpty()) {
    mode = deviceConfig_->data().logging.mode;
  }
  size_t maxBytes = static_cast<size_t>(extractInt(request, "max_bytes", mode == "extended" ? kExtendedLogMaxBytes : kDefaultLogMaxBytes));
  if (!deviceConfig_->setLogging(enabled, level, mode, maxBytes)) {
    return error(cmd, "log_config_invalid");
  }
  if (!deviceConfig_->save(*storage_)) {
    return error(cmd, "config_write_failed");
  }
  storage_->configureLog(
      deviceConfig_->data().logging.enabled,
      deviceConfig_->data().logging.maxBytes,
      deviceConfig_->data().logging.level);
  String data = "{\"logging\":";
  data += deviceConfig_->loggingJson();
  data += ",\"log_status\":";
  data += storage_->logStatusJson();
  data += ",\"config\":";
  data += deviceConfig_->statusJson();
  data += "}";
  return ok(cmd, "log_config_updated", data);
}

// set_indicators
String ControlServer::cmdSetIndicators(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!deviceConfig_) {
    return error(cmd, "config_unavailable");
  }
  DeviceConfigData next = deviceConfig_->data();
  const String boardLed = extractObject(request, "board_led");
  if (!boardLed.isEmpty()) {
    next.boardLed.brightness = extractFloat(
        boardLed, "brightness", next.boardLed.brightness);
  }
  const String batteryLed = extractObject(request, "battery_led");
  if (!batteryLed.isEmpty()) {
#if NHOS_BOARD_HAS_BATTERY_LED
    const int threshold = extractInt(
        batteryLed, "low_battery_threshold_percent",
        next.batteryLed.lowBatteryThresholdPercent);
    if (threshold < 0 || threshold > 25) {
      return error(cmd, "battery_led_threshold_invalid");
    }
    next.batteryLed.lowBatteryThresholdPercent =
        static_cast<uint8_t>(threshold);
#else
    return error(cmd, "battery_led_unsupported");
#endif
  }
  const String external = extractObject(request, "external_led");
  const bool externalTouched = !external.isEmpty();
  if (!external.isEmpty()) {
    String mode = extractString(external, "mode");
    if (mode.isEmpty()) {
      mode = next.externalLed.mode;
    }
    if (!DeviceConfig::validExternalLedMode(mode)) {
      return error(cmd, "external_led_mode_invalid");
    }
    String preset = extractString(external, "preset");
    if (preset.isEmpty()) {
      preset = next.externalLed.preset;
    }
    String color = extractString(external, "color");
    if (color.isEmpty()) {
      color = next.externalLed.color;
    }
    next.externalLed.mode = mode;
    next.externalLed.preset = preset;
    next.externalLed.color = color;
    next.externalLed.brightness = extractFloat(external, "brightness", next.externalLed.brightness);
  }
  const String oled = extractObject(request, "oled");
  if (!oled.isEmpty()) {
    String mode = extractString(oled, "mode");
    if (mode.isEmpty()) {
      mode = next.oled.mode;
    }
    if (!DeviceConfig::validOledMode(mode)) {
      return error(cmd, "oled_mode_invalid");
    }
    next.oled.mode = mode;
    String page = extractString(oled, "page");
    if (!page.isEmpty()) {
      next.oled.page = page;
    }
    next.oled.updateHz = static_cast<uint8_t>(extractInt(oled, "update_hz", next.oled.updateHz));
    next.oled.contrast = static_cast<uint8_t>(extractInt(oled, "contrast", next.oled.contrast));
    uint8_t oledRotation = static_cast<uint8_t>(extractInt(oled, "rotation", next.oled.rotation));
    if (oledRotation > 3) oledRotation = 0;
    next.oled.rotation = oledRotation;
  }
  if (!deviceConfig_->setExternalLed(next.externalLed.mode, next.externalLed.preset, next.externalLed.brightness, next.externalLed.color)) {
    return error(cmd, "external_led_config_invalid");
  }
  if (!deviceConfig_->setBoardLedBrightness(next.boardLed.brightness)) {
    return error(cmd, "board_led_config_invalid");
  }
  if (!deviceConfig_->setBatteryLedLowBatteryThreshold(
          next.batteryLed.lowBatteryThresholdPercent)) {
    return error(cmd, "battery_led_threshold_invalid");
  }
  if (!deviceConfig_->setOled(next.oled.mode, next.oled.page, next.oled.updateHz, next.oled.contrast, next.oled.rotation)) {
    return error(cmd, "oled_config_invalid");
  }
  if (!deviceConfig_->save(*storage_)) {
    return error(cmd, "config_write_failed");
  }
  if (externalLeds_) {
    externalLeds_->apply(deviceConfig_->data().externalLed);
    if (externalTouched && deviceConfig_->data().externalLed.mode == "enabled") {
      externalLeds_->identify();
    }
  }
  if (leds_) {
    leds_->setBrightness(deviceConfig_->data().boardLed.brightness);
  }
  if (display_) {
    display_->apply(deviceConfig_->data().oled);
  }
  String data = "{\"indicators\":";
  data += indicatorsStatusJson();
  data += ",\"config\":";
  data += deviceConfig_->statusJson();
  data += "}";
  return ok(cmd, "config_stored", data);
}

// set_ota_config
String ControlServer::cmdSetOtaConfig(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!deviceConfig_) {
    return error(cmd, "config_unavailable");
  }
  const bool autoApplyOnBoot = extractBool(request, "auto_apply_on_boot", deviceConfig_->data().ota.autoApplyOnBoot);
  // Absent keeps the current value. A present-but-empty manifest_url
  // clears the custom URL so the device follows its channel again.
  String manifestUrl = deviceConfig_->data().ota.manifestUrl;
  jsonExtractString(request, "manifest_url", manifestUrl);
  String channel = deviceConfig_->data().ota.channel;
  jsonExtractString(request, "channel", channel);
  if (!isValidUpdateChannel(channel.c_str())) {
    return error(cmd, "invalid_update_channel");
  }
  if (!deviceConfig_->setOtaConfig(autoApplyOnBoot, manifestUrl, channel)) {
    return error(cmd, "ota_config_invalid");
  }
  if (!deviceConfig_->save(*storage_)) {
    return error(cmd, "config_write_failed");
  }
  String data = "{\"ota\":";
  data += deviceConfig_->otaJson();
  data += ",\"update_state\":";
  data += ota_->lastStatusJson();
  data += ",\"config\":";
  data += deviceConfig_->statusJson();
  data += "}";
  return ok(cmd, "ota_config_updated", data);
}

// commands
String ControlServer::cmdCommands(const CommandContext& ctx) {
  return ok(ctx.cmd, "commands", commandsJson());
}

// set_vref (v2.0.F): Vref goes to the DAC register only. The EEPROM -- what
// the chip powers up with -- is repaired at boot and never touched here, so a
// reboot, a reset or a power cycle always returns to 0.33 V.
String ControlServer::cmdSetVref(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
#if !NHOS_BOARD_HAS_DAC_VREF
  (void)request;
  return error(cmd, "vref_unsupported");
#else
  if (!vref_ || !vref_->available()) {
    return error(cmd, "vref_unavailable");
  }
  const int limitMv = extractInt(request, "limit_mv", -1);
  if (limitMv >= 0) {
    if (limitMv < kVrefSafeMv || limitMv > kVrefAbsoluteMaxMv) {
      return error(cmd, "vref_limit_invalid");
    }
    vref_->setLimitMv(static_cast<uint32_t>(limitMv));
  }
  const int mv = extractInt(request, "mv", -1);
  if (mv >= 0) {
    const char* failure = "vref_set_failed";
    if (!vref_->setVrefMv(static_cast<uint32_t>(mv), failure)) {
      return error(cmd, failure);
    }
  } else if (limitMv < 0) {
    return error(cmd, "vref_mv_required");
  }
  // The compensator must use the new Vref from the very next reading, not
  // from whenever its service() next runs (a lowered limit may move it too).
  if (range_) {
    range_->setVrefMv(static_cast<float>(vref_->vrefMv()));
  }
  String data = "{\"vref\":" + vref_->statusJson() + "}";
  return ok(cmd, "vref_updated", data);
#endif
}

String ControlServer::cmdCalibrationSwitch(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
#if !NHOS_BOARD_HAS_PCA9536
  (void)request;
  return error(cmd, "calibration_switch_unsupported");
#else
  if (!vref_ || !vref_->calibrationAvailable()) {
    return error(cmd, "calibration_switch_unavailable");
  }
  const bool on = extractBool(request, "on", false);
  const char* failure = "calibration_switch_failed";
  if (!vref_->setCalibration(on, failure)) {
    return error(cmd, failure);
  }
  String data = "{\"vref\":" + vref_->statusJson() + "}";
  return ok(cmd, on ? "calibration_on" : "calibration_off", data);
#endif
}

// set_range (v2.0.F): what a row reading is sent as.
//   raw          ADC mV as read: the old boards' way, the calibration curves apply
//   conductance  the cell's conductance in µS, G = (Vout - Vref - offset) / (Vref * Rfb);
//                Vref and Rfb cancel out, so no reference board is involved
//   auto         conductance, with auto range choosing Vref (both ways)
// conductance and auto need the measured Rfb (rfb_measure); a row without one
// reads 0. The mV calibration curves and tare are not applied to conductance.
// "virtual" (mV re-expressed at 330 mV / 20k, before v2.2) is gone.
String ControlServer::cmdSetRange(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
#if !NHOS_BOARD_HAS_DAC_VREF
  (void)request;
  return error(cmd, "range_unsupported");
#else
  if (!range_ || !range_->enabled() || !vref_) {
    return error(cmd, "range_unavailable");
  }
  // Auto may have left Vref anywhere in its range; leaving it (by mode or by
  // clear_rfb) hands Vref back at the safe value at once, before any later
  // check can return, and a failure to do so is reported.
  const char* restoreFailure = "";
  auto restoreSafeVref = [&]() {
    const char* failure = "";
    if (!vref_->setVrefMv(kVrefSafeMv, failure)) {
      restoreFailure = failure[0] ? failure : "vref_set_failed";
    }
    range_->setVrefMv(static_cast<float>(vref_->vrefMv()));
  };
  // Auto range carries adaptive readout with it (v2.12.0-beta.7): auto moves
  // Vref all the time, and the table's B alone read -100..+780 % off on a
  // 4.7M (16D4, 2026-12-22). Asked for together with adaptive off: refused
  // before anything changes.
  const String requestedMode = extractString(request, "mode");
  const bool endsInAuto = requestedMode == "auto" || (requestedMode.isEmpty() && range_->mode() == RangeMode::Auto);
  if (endsInAuto && request.indexOf("\"adaptive\"") >= 0 && !extractBool(request, "adaptive", true)) {
    return error(cmd, "range_auto_requires_adaptive");
  }
  // The output unit cannot change under an open calibration session: its
  // draft is being captured in the current one.
  if (calibration_ && calibration_->sessionActive() &&
      (extractBool(request, "clear_rfb", false) || !extractString(request, "mode").isEmpty())) {
    return error(cmd, "calibration_session_active");
  }
  if (extractBool(request, "clear_rfb", false)) {
    const bool wasAuto = range_->mode() == RangeMode::Auto;
    range_->clearRfb();
    range_->setMode(RangeMode::Raw);
    if (wasAuto) {
      restoreSafeVref();
    }
  }
  if (request.indexOf("\"col_series_ohm\"") >= 0) {
    const float ohm = extractFloat(request, "col_series_ohm", -1.0f);
    if (!range_->setColSeriesOhm(ohm)) {
      return error(cmd, "col_series_ohm_invalid");
    }
  }
  if (request.indexOf("\"leak_comp\"") >= 0) {
    range_->setLeakCompensation(extractBool(request, "leak_comp", range_->leakCompensation()));
  }
  // ADC linearisation of conductance (on by default; off only to compare).
  if (request.indexOf("\"adc_lin\"") >= 0) {
    range_->setAdcLinearization(extractBool(request, "adc_lin", range_->adcLinearization()));
  }
  // The low-end correction and the smoothed table (on at boot; off only to compare).
  if (request.indexOf("\"adc_low\"") >= 0) {
    range_->setAdcLowEnabled(extractBool(request, "adc_low", range_->adcLowEnabled()));
  }
  // Live B (v2.12): read each row's B every frame and correct the table's drift; off by default.
  if (request.indexOf("\"live_b\"") >= 0) {
    range_->setLiveB(extractBool(request, "live_b", range_->liveB()));
  }
  // Auto range's policy (docs/auto-range-v2-hdr.md): set_range {"auto_policy":
  // {"rule":"v2"|"legacy", "predict":"table"|"proportional", "target_mv",
  // "settle_target_mv", "early_drop_mv" (0 = off), "hold_ms", "max_raise_gears",
  // "hdr", "hdr_max_cols"}}. Keys left out keep their value; persisted.
  const int policyAt = request.indexOf("\"auto_policy\"");
  if (policyAt >= 0) {
    const int open = request.indexOf('{', policyAt);
    const int close = open >= 0 ? request.indexOf('}', open) : -1;
    if (open < 0 || close < 0) {
      return error(cmd, "auto_policy_invalid");
    }
    const String p = request.substring(open, close + 1);
    AutoPolicyConfig cfg = range_->autoPolicy();
    const String rule = extractString(p, "rule");
    if (rule == "legacy") {
      cfg.legacy = true;
    } else if (rule == "v2") {
      cfg.legacy = false;
    } else if (!rule.isEmpty()) {
      return error(cmd, "auto_policy_rule_invalid");
    }
    const String predict = extractString(p, "predict");
    if (predict == "table") {
      cfg.tablePredict = true;
    } else if (predict == "proportional") {
      cfg.tablePredict = false;
    } else if (!predict.isEmpty()) {
      return error(cmd, "auto_policy_predict_invalid");
    }
    cfg.targetMv = extractFloat(p, "target_mv", cfg.targetMv);
    cfg.settleTargetMv = extractFloat(p, "settle_target_mv", cfg.settleTargetMv);
    cfg.earlyDropMv = extractFloat(p, "early_drop_mv", cfg.earlyDropMv);
    cfg.holdMs = static_cast<uint32_t>(extractInt(p, "hold_ms", static_cast<int>(cfg.holdMs)));
    cfg.maxRaiseGears = static_cast<uint8_t>(extractInt(p, "max_raise_gears", cfg.maxRaiseGears));
    cfg.hdr = extractBool(p, "hdr", cfg.hdr);
    cfg.hdrMaxCols = static_cast<uint8_t>(extractInt(p, "hdr_max_cols", cfg.hdrMaxCols));
    range_->setAutoPolicy(cfg);
  }
  // Adaptive readout (v2.12; set_readout is this command under its new name):
  // {"adaptive", "dither", "local_slope", "fine_adc", "max_age_ms",
  // "fps_floor", "under_mv", "diag_col"}. Keys left out keep their value;
  // persisted; all off (adaptive false) reads as v2.11.2 did.
  {
    static const char* const kReadoutKeys[] = {"\"adaptive\"", "\"dither\"", "\"local_slope\"", "\"fine_adc\"",
                                               "\"max_age_ms\"", "\"fps_floor\"", "\"under_mv\"", "\"diag_col\""};
    bool any = false;
    for (const char* key : kReadoutKeys) {
      any = any || request.indexOf(key) >= 0;
    }
    const bool forceAdaptive = endsInAuto && range_->calibrated();
    if (any || (forceAdaptive && !range_->readout().adaptive)) {
      ReadoutConfig rc = range_->readout();
      rc.adaptive = forceAdaptive || extractBool(request, "adaptive", rc.adaptive);
      rc.dither = extractBool(request, "dither", rc.dither);
      rc.localSlope = extractBool(request, "local_slope", rc.localSlope);
      rc.fineAdc = extractBool(request, "fine_adc", rc.fineAdc);
      rc.maxAgeMs = static_cast<uint32_t>(extractInt(request, "max_age_ms", static_cast<int>(rc.maxAgeMs)));
      rc.fpsFloor = static_cast<uint8_t>(extractInt(request, "fps_floor", rc.fpsFloor));
      rc.underMv = extractFloat(request, "under_mv", rc.underMv);
      rc.diagCol = static_cast<int8_t>(extractInt(request, "diag_col", rc.diagCol));
      if (!range_->setReadout(rc)) {
        return error(cmd, "readout_no_memory");
      }
    }
  }
  const String& mode = requestedMode;
  if (!mode.isEmpty()) {
    RangeMode next;
    if (mode == "raw") {
      next = RangeMode::Raw;
    } else if (mode == "conductance") {
      next = RangeMode::Conductance;
    } else if (mode == "auto") {
      next = RangeMode::Auto;
    } else if (mode == "virtual") {
      return error(cmd, "range_mode_removed");
    } else {
      return error(cmd, "range_mode_invalid");
    }
    if (next != RangeMode::Raw && !range_->calibrated()) {
      // No calibration table (never measured, or only by firmware before v2.6):
      // conductance would be tens of percent off at low Vref. Run rfb_measure.
      return error(cmd, "calibration_required");
    }
    const bool leavingAuto = range_->mode() == RangeMode::Auto && next != RangeMode::Auto;
    const bool unitChanges = (range_->mode() == RangeMode::Raw) != (next == RangeMode::Raw);
    range_->setMode(next);
    if (leavingAuto) {
      restoreSafeVref();
    }
    if (unitChanges && scanner_) {
      // The filter's history is in the old unit: start it again.
      scanner_->restartFilter();
    }
  }
  range_->setVrefMv(static_cast<float>(vref_->vrefMv()));
  String data = "{\"range\":" + range_->statusJson() + ",\"vref\":" + vref_->statusJson();
  if (restoreFailure[0]) {
    data += ",\"warnings\":[\"vref_restore_failed\"],\"vref_restore_error\":\"" + String(restoreFailure) + "\"";
  }
  // {"detail":true}: the tracker's whole table (every gear and row).
  if (extractBool(request, "detail", false)) {
    data += ",\"readout_detail\":" + range_->readoutDetailJson();
  }
  data += "}";
  return ok(cmd, "range_updated", data);
#endif
}

// rfb_measure (v2.0.F): with every column released a row's op-amp sees only
// Rfb and, once the calibration network is on, a known 10k:
//   Vout = Vref * (1 + Rfb / 10k).
// One Vref is not accurate enough: the ESP32 ADC is several mV off at this end
// (ADC1 and ADC2 differently), which is 2-3 % of the 330 mV baseline. So the
// first pass at the current Vref only finds out how big each Rfb is; the answer
// comes from a grid of Vref points (rfb_measure below) from 100 mV up to where the largest Rfb stays off
// the rail (about 2.6 V out); the slopes of the readings against Vref cancel the
// offset and the gain, and the fit averages out the ADC's scatter. The span must
// start low: the ADC's error is not constant over its range, and a fit over the
// top of it alone came out 1.5 % high and disagreed between ADC1 and ADC2. Every
// point's off / on readings are also kept as the row's calibration table, which
// conductance output is computed from (RangeMath conductanceFromTableUs). Sensors may stay
// connected: a released column draws nothing, apart from column 13's 100k.
namespace {
struct RfbPass {
  float off[kRows] = {0};
  float on[kRows] = {0};
  bool offOk[kRows] = {false};
  bool onOk[kRows] = {false};
  bool rowOk(size_t r) const { return offOk[r] && onOk[r]; }
};

// Restoring Vref / the calibration switch after a measurement: a failure is
// reported (warnings) instead of being swallowed behind an "ok".
[[maybe_unused]] void restoreVrefState(VrefManager& vref, bool calibrationOn, uint16_t vrefMv, String& warnings) {
  const char* failure = "";
  if (vref.calibrationAvailable() && !vref.setCalibration(calibrationOn, failure)) {
    warnings += String(warnings.isEmpty() ? "" : ",") + "\"calibration_switch_restore_failed\"";
  }
  failure = "";
  if (!vref.setVrefMv(vrefMv, failure)) {
    warnings += String(warnings.isEmpty() ? "" : ",") + "\"vref_restore_failed\"";
  }
}
}  // namespace

static bool measureRfbPass(VrefManager& vref, MatrixScanner& scanner, size_t rows, uint8_t samples,
                           int vrefMv, RfbPass& pass, const char*& failure) {
  // Bound by the strap ceiling only: the table also serves auto range, which
  // the operator's limit does not cap (v2.9).
  if (!vref.setVrefMv(static_cast<uint32_t>(vrefMv), failure, true)) {
    return false;
  }
  for (int waited = 0; waited < 60; waited += 20) {
    delay(20);  // the op-amps follow the new Vref
    watchdogFeed();
  }
  if (!vref.setCalibration(false, failure)) {
    return false;
  }
  delay(30);
  if (!scanner.readScannedRows(pass.off, pass.offOk, rows, samples)) {
    failure = "rfb_measure_failed";
    return false;
  }
  if (!vref.setCalibration(true, failure)) {
    return false;
  }
  delay(40);
  const bool read = scanner.readScannedRows(pass.on, pass.onOk, rows, samples);
  const char* switchFailure = "";
  const bool switchedOff = vref.setCalibration(false, switchFailure);
  if (!read) {
    failure = "rfb_measure_failed";
    return false;
  }
  if (!switchedOff) {
    // The network would stay on and load every row: stop here.
    failure = switchFailure[0] ? switchFailure : "calibration_switch_failed";
    return false;
  }
  return true;
}

String ControlServer::cmdRfbMeasure(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
#if !NHOS_BOARD_HAS_DAC_VREF
  (void)request;
  return error(cmd, "rfb_measure_unsupported");
#else
  if (!scanner_ || !range_ || !range_->enabled() || !vref_ || !vref_->available() ||
      !vref_->calibrationAvailable()) {
    return error(cmd, "rfb_measure_unavailable");
  }
  const ScanHealth health = scanner_->health();
  const size_t rows = health.rows;
  if (rows == 0 || rows > kRows) {
    return error(cmd, "rfb_measure_no_layout");
  }
  int samples = extractInt(request, "samples", 24);
  samples = samples < 4 ? 4 : (samples > 64 ? 64 : samples);
  const int firstVref = extractInt(request, "vref_mv", kVrefSafeMv);
  const uint16_t previousVref = vref_->vrefMv();
  const bool previousCal = vref_->calibrationOn();
  const char* failure = "rfb_measure_failed";
  // The low-end sweep and the readings around the table's upper points: about
  // 13 KB, on the heap for the length of this command only. Every 5 mV, not 10:
  // the ADC's fixed +-1 mV wiggle repeats exactly at the same voltage (reading a
  // point again does not average it) and is unrelated 4 mV further on.
  constexpr int kLowStartMv = 50, kLowStepMv = 5;
  constexpr size_t kLowPoints = 51;  // up to 300 mV
  constexpr int kLowEndMv = kLowStartMv + kLowStepMv * static_cast<int>(kLowPoints - 1);
  constexpr size_t kNearPoints = 2 * kCalSmoothSpanMv / kCalSmoothStepMv;  // without the point itself
  static_assert(kLowPoints + kCalTableMaxPoints <= kAdcLowMaxReadings, "room for the sweep and the table");
  std::unique_ptr<RfbPass[]> lowPass(new (std::nothrow) RfbPass[kLowPoints]);
  std::unique_ptr<RfbPass[]> nearPass(new (std::nothrow) RfbPass[kCalTableMaxPoints * kNearPoints]);
  if (!lowPass || !nearPass) {
    return error(cmd, "rfb_measure_no_memory");
  }

  const bool pauseScan = !maintenanceMode() && scanner_->active();
  if (pauseScan) scanner_->stop();
  range_->setBypass(true);

  // Pass 1: how big is each Rfb?
  RfbPass first;
  bool good = measureRfbPass(*vref_, *scanner_, rows, static_cast<uint8_t>(samples), firstVref, first, failure);
  // A large Rfb puts C on the rail there (100k from about 270 mV): those rows are
  // read again at kCoarseLowMv, good for Rfb up to about 290k.
  constexpr int kCoarseLowMv = 100;
  int firstMv[kRows];
  bool anySaturated = false;
  for (size_t r = 0; r < rows; ++r) {
    firstMv[r] = firstVref;
    anySaturated = anySaturated || (first.rowOk(r) && isSaturatedMv(first.on[r]) && !isSaturatedMv(first.off[r]));
  }
  if (good && anySaturated && firstVref > kCoarseLowMv) {
    RfbPass low;
    good = measureRfbPass(*vref_, *scanner_, rows, static_cast<uint8_t>(samples), kCoarseLowMv, low, failure);
    for (size_t r = 0; good && r < rows; ++r) {
      if (first.rowOk(r) && isSaturatedMv(first.on[r]) && !isSaturatedMv(first.off[r]) && low.rowOk(r)) {
        first.off[r] = low.off[r];
        first.on[r] = low.on[r];
        firstMv[r] = kCoarseLowMv;
      }
    }
  }
  float coarse[kRows] = {0};
  float biggest = 0.0f;
  bool allKnown = good;  // every row's Rfb, or that it has none
  if (good) {
    for (size_t r = 0; r < rows; ++r) {
      if (!first.rowOk(r)) {
        allKnown = false;
        continue;  // every ADC read of this row failed: no value, reported below
      }
      const float at = static_cast<float>(firstMv[r]);
      const float reference = fabsf(first.off[r] - at) <= at * 0.05f ? first.off[r] : at;
      coarse[r] = rfbFromCalibration(first.on[r], reference);
      biggest = coarse[r] > biggest ? coarse[r] : biggest;
      allKnown = allKnown && (coarse[r] > 0.0f || isSaturatedMv(first.off[r]) || !isSaturatedMv(first.on[r]));
    }
  }
  // The strap guard needs every row's Rfb to judge D13, so on a board never
  // calibrated it holds 700 mV, and the table would end there until a second
  // calibration. Rfb is known now: judge D13 before choosing the table's top.
  // The guard takes over again once the command is done.
  if (allKnown && biggest > 0.0f && vref_->strapCeilingMv() <= kVrefStrapSafeMv &&
      !scanner_->usesColumnPin(kStrapGpio)) {
    good = vref_->setVrefMv(static_cast<uint32_t>(firstVref), failure, true);
    if (good) {
      delay(60);
      StrapGuard::probe(*scanner_, coarse, rows, *vref_);  // unreadable: 700 mV stays
    }
  }

  // The fit and the calibration table: a fixed grid of Vref points, denser at
  // the low end where the ADC's and the DAC's errors change fastest, up to the
  // GPIO45 strap ceiling (that top itself is the last point when it falls
  // between the grid's). The same off / on readings give the Rfb fit and, kept
  // per point, the table conductance is computed from. C past the rail higher
  // up is extrapolated per row. 50 mV took 125's place in v2.12.0-beta.7 (the
  // Vref floor, kVrefMinMv): the table keeps its 12 points and its format.
  static const int kGridMv[] = {50, 100, 150, 200, 250, 330, 450, 550, 700, 1000, 1400};
  constexpr size_t kGridPoints = sizeof(kGridMv) / sizeof(kGridMv[0]);
  static_assert(kGridPoints < kCalTableMaxPoints, "room for the top point");
  float rfb[kRows] = {0};
  float offset[kRows] = {0};
  RfbRowStatus rowStatus[kRows] = {};
  static RfbPass pass[kCalTableMaxPoints];
  float pointMv[kCalTableMaxPoints] = {0};
  size_t fitPoints = 0;
  bool fitted_points = false;
  // Table points the low-end sweep reads anyway.
  const auto inSweep = [&](float mv) {
    const int v = static_cast<int>(mv);
    return v >= kLowStartMv && v <= kLowEndMv && (v - kLowStartMv) % kLowStepMv == 0;
  };
  float nearMv[kCalTableMaxPoints][kNearPoints] = {};  // 0 = not measured
  if (good && biggest > 0.0f) {
    // As high as the GPIO45 strap ceiling allows, whatever limit the operator set.
    const float top = calTableTopMv(static_cast<float>(vref_->strapCeilingMv()));
    const int highMv = static_cast<int>(top);
    if (highMv - static_cast<int>(kVrefMinMv) >= 100) {
      for (size_t i = 0; i < kGridPoints && kGridMv[i] <= highMv; ++i) {
        pointMv[fitPoints++] = static_cast<float>(kGridMv[i]);
      }
      if (highMv - static_cast<int>(pointMv[fitPoints - 1]) >= 25) {
        pointMv[fitPoints++] = static_cast<float>(highMv);
      }
      fitted_points = true;
      for (size_t i = 0; i < fitPoints && good; ++i) {
        pass[i] = RfbPass();
        if (inSweep(pointMv[i])) {
          continue;  // copied from the sweep below
        }
        good = measureRfbPass(*vref_, *scanner_, rows, static_cast<uint8_t>(samples),
                              static_cast<int>(pointMv[i]), pass[i], failure);
      }
    }
  }
  // The fine low-end sweep for the ADC correction under 560 mV (RangeMath
  // adcLowFit): Vref 50-300 mV every 5 mV, the same off / on pass as above.
  size_t lowDone = 0;
  if (good && fitted_points) {
    const int highMv = static_cast<int>(calTableTopMv(static_cast<float>(vref_->strapCeilingMv())));
    for (size_t i = 0; i < kLowPoints && good; ++i) {
      const int mv = kLowStartMv + kLowStepMv * static_cast<int>(i);
      if (mv > highMv) {
        break;
      }
      lowPass[i] = RfbPass();
      good = measureRfbPass(*vref_, *scanner_, rows, static_cast<uint8_t>(samples), mv, lowPass[i], failure);
      lowDone += good ? 1 : 0;
    }
    for (size_t i = 0; i < fitPoints && good; ++i) {
      if (inSweep(pointMv[i])) {
        pass[i] = lowPass[(static_cast<int>(pointMv[i]) - kLowStartMv) / kLowStepMv];
        continue;
      }
      // The points above the sweep: a few readings around each (lineAtZero).
      size_t k = 0;
      for (int d = -kCalSmoothSpanMv; d <= kCalSmoothSpanMv && good; d += kCalSmoothStepMv) {
        const int mv = static_cast<int>(pointMv[i]) + d;
        if (d == 0 || mv < static_cast<int>(kVrefMinMv) || mv > highMv) {
          continue;
        }
        good = measureRfbPass(*vref_, *scanner_, rows, static_cast<uint8_t>(samples), mv,
                              nearPass[i * kNearPoints + k], failure);
        nearMv[i][k++] = static_cast<float>(mv);
      }
    }
  }
  String warnings;
  restoreVrefState(*vref_, previousCal, previousVref, warnings);
  range_->setVrefMv(static_cast<float>(vref_->vrefMv()));
  range_->setBypass(false);
  if (pauseScan) scanner_->start();
  if (!good) {
    if (!warnings.isEmpty()) {
      return error(cmd, failure, "{\"warnings\":[" + warnings + "]}");
    }
    return error(cmd, failure);
  }
  // USB power (the charger's VIN good) shifts the idle and 10k readings by
  // 1-5 mV against running on the battery (A6DC, 2026-12-05): a table measured
  // so reads small signals off by several percent once unplugged. Measured
  // anyway; the warning tells the user to unplug and measure again.
  const bool onUsbPower = power_ != nullptr && power_->chargerDetected();
  if (onUsbPower) {
    warnings += String(warnings.isEmpty() ? "" : ",") + "\"usb_power_connected\"";
  }

  String rowsJson = "[";
  size_t failedRows = 0;
  size_t fitted = 0;
  const float* tableOff[kCalTableMaxPoints] = {};  // point-major: tableOff[point][row]
  const float* tableOn[kCalTableMaxPoints] = {};
  for (size_t i = 0; i < fitPoints; ++i) {
    tableOff[i] = pass[i].off;
    tableOn[i] = pass[i].on;
  }
  bool tableRow[kRows] = {false};
  uint16_t onExtrap[kRows] = {0};
  for (size_t r = 0; r < rows; ++r) {
    float result = 0.0f;
    float rowOffset = 0.0f;
    bool fitReadsOk = fitted_points;
    for (size_t i = 0; fitted_points && i < fitPoints; ++i) {
      fitReadsOk = fitReadsOk && pass[i].rowOk(r);
    }
    if (fitReadsOk && coarse[r] > 0.0f) {
      float offs[kCalTableMaxPoints], ons[kCalTableMaxPoints];
      for (size_t i = 0; i < fitPoints; ++i) {
        offs[i] = pass[i].off[r];
        ons[i] = pass[i].on[r];
      }
      // C past the rail at the top points: filled in along C's straight line.
      // The fit uses only the points C was really read at.
      uint16_t mask = 0;
      const bool extrapolated = extrapolateCalOn(pointMv, ons, fitPoints, mask);
      size_t readPoints = fitPoints;
      while (readPoints > 0 && (mask & (1u << (readPoints - 1))) != 0) {
        --readPoints;
      }
      result = extrapolated ? rfbFromPoints(pointMv, offs, ons, readPoints, &rowOffset) : 0.0f;
      // The table is kept for a fitted row whose C stays off the rail at enough points.
      tableRow[r] = result > 0.0f;
      if (tableRow[r]) {
        onExtrap[r] = mask;
        for (size_t i = 0; i < fitPoints; ++i) {
          pass[i].on[r] = ons[i];  // the table keeps the filled-in C
        }
      }
    }
    // A row the two points cannot resolve keeps the single-point value rather
    // than none; the method field says which it is.
    const bool resolved = result > 0.0f;
    if (!resolved) {
      result = coarse[r];
      rowOffset = 0.0f;
    }
    // A row whose first pass had no good ADC read stores nothing (0 = unknown).
    const bool adcFailed = !first.rowOk(r);
    if (adcFailed) {
      result = 0.0f;
      rowOffset = 0.0f;
      ++failedRows;
    }
    rfb[r] = result;
    offset[r] = rowOffset;
    const char* status = adcFailed
        ? "adc_read_failed"
        : (result > 0.0f
               ? "ok"
               : (isSaturatedMv(first.off[r]) ? "no_feedback" : (isSaturatedMv(first.on[r]) ? "saturated" : "open")));
    fitted += result > 0.0f ? 1 : 0;
    rowStatus[r] = adcFailed ? RfbRowStatus::AdcFailed
                             : (result > 0.0f ? RfbRowStatus::Ok
                                              : (isSaturatedMv(first.off[r]) ? RfbRowStatus::NoFeedback
                                                                             : (isSaturatedMv(first.on[r]) ? RfbRowStatus::Saturated
                                                                                                           : RfbRowStatus::Open)));
    if (r) rowsJson += ",";
    rowsJson += "{\"row\":" + String(static_cast<unsigned>(r));
    rowsJson += ",\"off_mv\":" + String(first.off[r], 1);
    rowsJson += ",\"on_mv\":" + String(first.on[r], 1);
    if (firstMv[r] != firstVref) {
      rowsJson += ",\"read_at_mv\":" + String(firstMv[r]);
    }
    rowsJson += ",\"rfb_ohm\":" + String(static_cast<unsigned long>(result + 0.5f));
    rowsJson += ",\"offset_mv\":" + String(rowOffset, 1);
    rowsJson += ",\"method\":\"" + String(adcFailed ? "none" : (resolved ? "fit" : "single")) + "\"";
    if (tableRow[r] && onExtrap[r] != 0) {
      // C was read up to the point before this one and extrapolated from here.
      const unsigned firstExtrap = static_cast<unsigned>(__builtin_ctz(onExtrap[r]));
      rowsJson += ",\"c_extrapolated_from_mv\":" + String(static_cast<unsigned>(pointMv[firstExtrap] + 0.5f));
    }
    rowsJson += ",\"status\":\"" + String(status) + "\"}";
  }
  rowsJson += "]";
  range_->setRfbTable(rfb, offset, rowStatus, rows);
  range_->setCalTable(pointMv, fitted_points ? fitPoints : 0, tableOff, tableOn, tableRow, rows, onExtrap);
  // The low-end correction per row, from the sweep and the table's real (not extrapolated) points.
  static float lowH[kRows][kAdcLowParams];
  float lowRatio[kRows] = {0};
  float lowRms[kRows] = {0};
  float lowOffset[kRows] = {0};
  uint32_t lowMask = 0;
  memset(lowH, 0, sizeof(lowH));
  for (size_t r = 0; r < rows; ++r) {
    if (!tableRow[r] || !range_->adcLinRow(r)) {
      continue;
    }
    float bs[kAdcLowMaxReadings], cs[kAdcLowMaxReadings];
    size_t n = 0;
    for (size_t i = 0; i < lowDone; ++i) {
      if (lowPass[i].rowOk(r)) {
        bs[n] = lowPass[i].off[r];
        cs[n++] = lowPass[i].on[r];
      }
    }
    for (size_t i = 0; i < fitPoints; ++i) {
      if (!inSweep(pointMv[i]) && (onExtrap[r] & (1u << i)) == 0 && pass[i].rowOk(r)) {
        bs[n] = pass[i].off[r];
        cs[n++] = pass[i].on[r];
      }
    }
    if (adcLowFit(bs, cs, n, range_->adcLinParams(r), lowH[r], &lowRatio[r], &lowRms[r], &lowOffset[r])) {
      lowMask |= (1UL << r);
    }
  }
  range_->setAdcLow(lowH, nullptr, nullptr, lowMask);
  // With g settled: each point's B and C from the readings within
  // kCalSmoothSpanMv of it. C only where every reading is off the rail.
  static float offFix[kRows][kCalTableMaxPoints];
  static float onFix[kRows][kCalTableMaxPoints];
  memset(offFix, 0, sizeof(offFix));
  memset(onFix, 0, sizeof(onFix));
  range_->setAdcLowEnabled(true);
  for (size_t r = 0; r < rows; ++r) {
    for (size_t i = 0; (lowMask & (1UL << r)) != 0 && i < fitPoints; ++i) {
      float dx[kLowPoints], b[kLowPoints], c[kLowPoints];
      size_t n = 0;
      bool cOk = (onExtrap[r] & (1u << i)) == 0;
      const auto add = [&](float mv, const RfbPass& p) {
        if (n < kLowPoints && p.rowOk(r) && fabsf(mv - pointMv[i]) <= kCalSmoothSpanMv + 0.5f) {
          dx[n] = mv - pointMv[i];
          b[n] = range_->linearizedMv(r, p.off[r]);
          c[n++] = range_->linearizedMv(r, p.on[r]);
          cOk = cOk && p.on[r] < kCalOnLinearMaxMv;
        }
      };
      if (inSweep(pointMv[i])) {
        for (size_t k = 0; k < lowDone; ++k) {
          add(static_cast<float>(kLowStartMv + kLowStepMv * static_cast<int>(k)), lowPass[k]);
        }
      } else {
        add(pointMv[i], pass[i]);
        for (size_t k = 0; k < kNearPoints && nearMv[i][k] > 0.0f; ++k) {
          add(nearMv[i][k], nearPass[i * kNearPoints + k]);
        }
      }
      float at = 0.0f;
      if (lineAtZero(dx, b, n, at)) {
        offFix[r][i] = at - range_->linearizedMv(r, pass[i].off[r]);
      }
      if (cOk && lineAtZero(dx, c, n, at)) {
        onFix[r][i] = at - range_->linearizedMv(r, pass[i].on[r]);
      }
    }
  }
  range_->setAdcLow(lowH, offFix, onFix, lowMask);
  if (range_->mode() != RangeMode::Raw && !range_->calibrated()) {
    // Nothing calibrated any more: conductance has nothing to stand on.
    const bool wasAuto = range_->mode() == RangeMode::Auto;
    range_->setMode(RangeMode::Raw);
    if (wasAuto) {
      const char* failure = "";
      if (!vref_->setVrefMv(kVrefSafeMv, failure)) {
        warnings += String(warnings.isEmpty() ? "" : ",") + "\"vref_restore_failed\"";
      }
    }
    scanner_->restartFilter();
  }
  range_->setVrefMv(static_cast<float>(vref_->vrefMv()));
  // The readings are used up; the reply needs the room (low_detail reports lowPass).
  const bool wantTable = extractBool(request, "table", false) && fitted_points;
  const bool wantLow = wantTable && extractBool(request, "low_detail", false);
  nearPass.reset();
  if (!wantLow) {
    lowPass.reset();
  }
  String data;
  reserveIfFree(data, wantLow ? 20480 : (wantTable ? 12288 : 5120));
  data += "{\"vref_mv\":" + String(firstVref) + ",\"fitted_rows\":" + String(static_cast<unsigned>(fitted));
  data += ",\"points_mv\":[";
  for (size_t i = 0; fitted_points && i < fitPoints; ++i) {
    data += (i ? "," : "") + String(static_cast<int>(pointMv[i]));
  }
  data += "]";
  data += ",\"table_points\":" + String(static_cast<unsigned>(range_->calTablePoints()));
  data += ",\"table_rows\":" + String(static_cast<unsigned>(range_->calTableRows()));
  data += ",\"failed_rows\":" + String(static_cast<unsigned>(failedRows));
  data += ",\"usb_power\":" + String(onUsbPower ? "true" : "false");
  if (failedRows > 0) {
    warnings += String(warnings.isEmpty() ? "" : ",") + "\"adc_read_failed_rows\"";
  }
  if (!warnings.isEmpty()) {
    data += ",\"warnings\":[" + warnings + "]";
  }
  // "table": true also returns every point's off / on reading per row (the
  // calibration table as stored; rows x points x 2, about 2.5 KB at 14 x 9).
  if (wantTable) {
    String off = "[", on = "[";
    for (size_t r = 0; r < rows; ++r) {
      off += r ? ",[" : "[";
      on += r ? ",[" : "[";
      for (size_t i = 0; i < fitPoints; ++i) {
        off += (i ? "," : "") + String(pass[i].off[r], 2);
        on += (i ? "," : "") + String(pass[i].on[r], 2);
      }
      off += "]";
      on += "]";
    }
    data += ",\"table\":{\"off_mv\":" + off + "],\"on_mv\":" + on + "]";
    // The ADC correction each row's readings gave (mV at the interior knots;
    // all 0 for a row without one).
    String knots = "[", lin = "[";
    for (size_t j = 1; j + 1 < kAdcLinKnots; ++j) {
      knots += (j > 1 ? "," : "") + String(static_cast<int>(kAdcLinKnotsMv[j]));
    }
    for (size_t r = 0; r < rows; ++r) {
      const float* p = range_->adcLinParams(r);
      lin += r ? ",[" : "[";
      for (size_t j = 0; j < kAdcLinParams; ++j) {
        lin += (j ? "," : "") + String(p != nullptr ? p[j] : 0.0f, 2);
      }
      lin += "]";
    }
    data += ",\"adc_lin_knots_mv\":" + knots + "],\"adc_lin_mv\":" + lin + "]";
    // The low-end correction (0 for a row without one), the ratio a and the ADC
    // offset e it found, and the fit's rms residual; with "low_detail": the sweep's readings as well.
    String lknots = "[", low = "[", ratio = "[", rms = "[", offs = "[";
    for (size_t j = 1; j + 1 < kAdcLowKnots; ++j) {
      lknots += (j > 1 ? "," : "") + String(static_cast<int>(kAdcLowKnotsMv[j]));
    }
    for (size_t r = 0; r < rows; ++r) {
      low += r ? ",[" : "[";
      for (size_t j = 0; j < kAdcLowParams; ++j) {
        low += (j ? "," : "") + String(lowH[r][j], 2);
      }
      low += "]";
      ratio += (r ? "," : "") + String(lowRatio[r], 4);
      rms += (r ? "," : "") + String(lowRms[r], 2);
      offs += (r ? "," : "") + String(lowOffset[r], 1);
    }
    data += ",\"adc_low_knots_mv\":" + lknots + "],\"adc_low_mv\":" + low + "],\"adc_low_ratio\":" + ratio +
            "],\"adc_low_rms_mv\":" + rms + "],\"adc_low_offset_mv\":" + offs + "]";
    // What the readings around each point added to g(B) / g(C) (lineAtZero).
    String bfix = "[", cfix = "[";
    for (size_t r = 0; r < rows; ++r) {
      bfix += r ? ",[" : "[";
      cfix += r ? ",[" : "[";
      for (size_t i = 0; i < fitPoints; ++i) {
        bfix += (i ? "," : "") + String(offFix[r][i], 2);
        cfix += (i ? "," : "") + String(onFix[r][i], 2);
      }
      bfix += "]";
      cfix += "]";
    }
    data += ",\"off_fix_mv\":" + bfix + "],\"on_fix_mv\":" + cfix + "]";
    if (wantLow) {
      // Straight into the reply: about 5 KB each, too much to build beside it.
      const auto sweepRows = [&](bool on) {
        for (size_t r = 0; r < rows; ++r) {
          data += r ? ",[" : "[";
          for (size_t i = 0; i < lowDone; ++i) {
            if (i) data += ",";
            data += String(on ? lowPass[i].on[r] : lowPass[i].off[r], 2);
          }
          data += "]";
        }
      };
      data += ",\"low\":{\"start_mv\":" + String(kLowStartMv) + ",\"step_mv\":" + String(kLowStepMv) +
              ",\"off_mv\":[";
      sweepRows(false);
      data += "],\"on_mv\":[";
      sweepRows(true);
      data += "]}";
    }
    data += "}";
  }
  data += ",\"rows\":";
  data += rowsJson;
  data += ",\"range\":";
  data += range_->statusJson();
  data += "}";
  return ok(cmd, "rfb_measured", std::move(data));
#endif
}

// vref_sweep (v2.0.F): holds the pressure, steps Vref, and for every step
// records the raw matrix (median over duration_ms). If a material is a pure
// resistance, Rs computed from each step -- Rs = Rfb * Vref / (Vout - Vref) --
// stays the same; how it moves with Vref is what the experiment is for. Rs is
// computed from the stored two-point Rfb and offsets (rfb_measure), never from a
// per-step Rfb: that one is only good to a few percent at low Vref, which would
// show up as a change in Rs. Compensation is bypassed meanwhile.
String ControlServer::cmdVrefSweep(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
#if !NHOS_BOARD_HAS_DAC_VREF
  (void)request;
  return error(cmd, "vref_sweep_unsupported");
#else
  if (!scanner_ || !range_ || !range_->enabled() || !vref_ || !vref_->available()) {
    return error(cmd, "vref_sweep_unavailable");
  }
  const ScanHealth health = scanner_->health();
  const size_t rows = health.rows;
  const size_t cols = health.cols;
  const size_t points = health.pointCount;
  if (rows == 0 || cols == 0 || rows > kRows || points == 0 || points > kMaxSensors) {
    return error(cmd, "vref_sweep_no_layout");
  }
  const int startMv = extractInt(request, "start_mv", kVrefMinMv);
  const int stopMv = extractInt(request, "stop_mv", vref_->limitMv());
  const int stepMv = extractInt(request, "step_mv", 100);
  int settleMs = extractInt(request, "settle_ms", 150);
  int durationMs = extractInt(request, "duration_ms", 300);
  settleMs = settleMs < 20 ? 20 : (settleMs > 1000 ? 1000 : settleMs);
  durationMs = durationMs < 100 ? 100 : (durationMs > 1000 ? 1000 : durationMs);
  if (startMv < kVrefMinMv || stopMv < startMv || stepMv < 10 || stopMv > vref_->limitMv()) {
    return error(cmd, "vref_sweep_range_invalid");
  }
  const int steps = (stopMv - startMv) / stepMv + 1;
  if (steps > 24) {
    return error(cmd, "vref_sweep_too_many_steps");
  }

  const uint16_t previousVref = vref_->vrefMv();
  const bool previousCal = vref_->calibrationOn();
  const bool pauseScan = !maintenanceMode() && scanner_->active();
  if (pauseScan) scanner_->stop();
  range_->setBypass(true);
  if (vref_->calibrationAvailable()) {
    // With the network left on every row would read the 10k as well.
    const char* switchFailure = "";
    if (!vref_->setCalibration(false, switchFailure)) {
      range_->setBypass(false);
      if (pauseScan) scanner_->start();
      return error(cmd, switchFailure[0] ? switchFailure : "calibration_switch_failed");
    }
  }

  String data;
  data.reserve(512 + static_cast<size_t>(steps) * (points * 5 + 60));
  data = "{\"rows\":" + String(static_cast<unsigned>(rows)) + ",\"cols\":" + String(static_cast<unsigned>(cols));
  data += ",\"rfb_ohm\":[";
  for (size_t r = 0; r < rows; ++r) {
    if (r) data += ",";
    data += String(static_cast<unsigned long>(range_->rfbOhm(r) + 0.5f));
  }
  data += "],\"offset_mv\":[";
  for (size_t r = 0; r < rows; ++r) {
    if (r) data += ",";
    data += String(range_->offsetMv(r), 1);
  }
  data += "],\"steps\":[";
  std::unique_ptr<float[]> matrix(new (std::nothrow) float[points]);
  const char* failure = "";
  bool good = matrix != nullptr;
  int done = 0;
  for (int s = 0; s < steps && good; ++s) {
    const int mv = startMv + s * stepMv;
    good = vref_->setVrefMv(static_cast<uint32_t>(mv), failure);
    if (!good) break;
    for (int waited = 0; waited < settleMs; waited += 20) {
      delay(20);
      watchdogFeed();
    }
    good = scanner_->captureAllBlockMedians(matrix.get(), points, static_cast<uint32_t>(durationMs));
    if (!good) {
      failure = "vref_sweep_capture_failed";
      break;
    }
    if (done) data += ",";
    data += "{\"vref_mv\":" + String(static_cast<float>(vref_->vrefMv()), 1);
    // captureAllBlockMedians is column-major (index = col * rows + row); the
    // reply is row-major like every other matrix on the wire.
    data += ",\"matrix_mv\":[";
    for (size_t r = 0; r < rows; ++r) {
      for (size_t c = 0; c < cols; ++c) {
        if (r || c) data += ",";
        data += String(static_cast<long>(matrix[c * rows + r] + 0.5f));
      }
    }
    data += "]}";
    ++done;
  }
  data += "]";

  String warnings;
  restoreVrefState(*vref_, previousCal, previousVref, warnings);
  range_->setVrefMv(static_cast<float>(vref_->vrefMv()));
  range_->setBypass(false);
  if (pauseScan) scanner_->start();
  if (!good) {
    const char* message = failure[0] ? failure : "vref_sweep_failed";
    if (!warnings.isEmpty()) {
      return error(cmd, message, "{\"warnings\":[" + warnings + "]}");
    }
    return error(cmd, message);
  }
  if (!warnings.isEmpty()) {
    data += ",\"warnings\":[" + warnings + "]";
  }
  data += "}";
  return ok(cmd, "vref_sweep", std::move(data));
#endif
}

// matrix_sample: one median matrix, to see what a range setting does to real
// readings. `raw` true bypasses the range compensator for the capture.
String ControlServer::cmdMatrixSample(const CommandContext& ctx) {
  const String& cmd = ctx.cmd;
  const String& request = ctx.request;
  if (!scanner_) {
    return error(cmd, "matrix_sample_unavailable");
  }
  const ScanHealth health = scanner_->health();
  const size_t rows = health.rows;
  const size_t cols = health.cols;
  const size_t points = health.pointCount;
  if (rows == 0 || cols == 0 || points == 0 || points > kMaxSensors) {
    return error(cmd, "matrix_sample_no_layout");
  }
  int durationMs = extractInt(request, "duration_ms", 300);
  durationMs = durationMs < 100 ? 100 : (durationMs > 2000 ? 2000 : durationMs);
  const bool raw = extractBool(request, "raw", false);
  std::unique_ptr<float[]> matrix(new (std::nothrow) float[points]);
  if (!matrix) {
    return error(cmd, "matrix_sample_no_memory");
  }
  const bool pauseScan = !maintenanceMode() && scanner_->active();
  if (pauseScan) scanner_->stop();
#if NHOS_BOARD_HAS_DAC_VREF
  if (raw && range_) range_->setBypass(true);
#endif
  const bool captured = scanner_->captureAllBlockMedians(matrix.get(), points, static_cast<uint32_t>(durationMs));
#if NHOS_BOARD_HAS_DAC_VREF
  if (range_) range_->setBypass(false);
#endif
  if (pauseScan) scanner_->start();
  if (!captured) {
    return error(cmd, "matrix_sample_failed");
  }
  String data;
  data.reserve(64 + points * 7);
  data = "{\"rows\":" + String(static_cast<unsigned>(rows)) + ",\"cols\":" + String(static_cast<unsigned>(cols));
  data += ",\"raw\":" + String(raw ? "true" : "false");
  // Frames averaged (the capture's sample rate: duration_ms / frames), and
  // whether live B corrected them (v2.12).
  data += ",\"frames\":" + String(static_cast<unsigned long>(scanner_->lastCaptureFrames()));
  const bool conductance = !raw && range_ != nullptr && range_->conductance();
  data += ",\"live_b\":" + String(conductance && range_->wantsLiveB() ? "true" : "false");
  // Adaptive readout: per cell (row-major) the worst status a captured frame
  // gave it: 0 ok, 1 under, 2 over, 3 invalid (an invalid cell's value is no
  // measurement). Without it every cell was ok as far as the device knows.
  const bool status = conductance && scanner_->lastCaptureHasStatus();
  data += ",\"adaptive\":" + String(status ? "true" : "false");
  if (status) {
    const uint8_t* st = scanner_->lastCaptureStatus();
    data += ",\"status\":[";
    for (size_t r = 0; r < rows; ++r) {
      for (size_t c = 0; c < cols; ++c) {
        if (r || c) data += ",";
        data += String(static_cast<unsigned>(st[c * rows + r] & 3));
      }
    }
    data += "]";
  }
  data += String(",\"unit\":\"") + (conductance ? "uS" : "mV") + "\",\"matrix\":[";
  // captureAllBlockMedians is column-major; the reply is row-major.
  for (size_t r = 0; r < rows; ++r) {
    for (size_t c = 0; c < cols; ++c) {
      if (r || c) data += ",";
      data += String(matrix[c * rows + r], conductance ? 3 : 1);
    }
  }
  data += "]}";
  return ok(cmd, "matrix_sample", std::move(data));
}

}  // namespace nhos
