#include <Arduino.h>
#include <new>
#include <Wire.h>
#include <esp_now.h>

#include "BoardPins.h"
#include "ActionButtonPolicy.h"
#include "AirtimeArbiter.h"
#include "AppManager.h"
#include "BootModeManager.h"
#include "Calibration.h"
#include "Config.h"
#include "ControlServer.h"
#include "DeviceConfig.h"
#include "DisplayManager.h"
#include "EspNowOtaReceiver.h"
#include "EspNowPairing.h"
#include "EspNowStreamTransport.h"
#include "ExternalLedController.h"
#include "FaultRecorder.h"
#include "FindMeClient.h"
#include "ImuManager.h"
#include "MagnetometerManager.h"
#include "SensorRates.h"
#include "BatteryGaugeManager.h"
#include "LedController.h"
#include "LifetimeStats.h"
#include "MatrixScanner.h"
#include "OtaManager.h"
#include "PacketBuilder.h"
#include "PowerAnimation.h"
#include "PowerGovernor.h"
#include "RangeCompensator.h"
#include "VrefManager.h"
#include "StrapGuard.h"
#include "BatteryIdReader.h"
#include "AppGovernor.h"
#include "HeapWatermark.h"
#include "AppRegistry.h"
#include "AppVm.h"
#include "AppDeviceControl.h"
#include "PowerManager.h"
#include "PowerStateManager.h"
#include "ProcFs.h"
#include "Scheduler.h"
#include "ServiceManager.h"
#include "StreamTransport.h"
#include "Storage.h"
#include "ClockService.h"
#include "UdpStreamTransport.h"
#include "UsbLink.h"
#include "Watchdog.h"
#include "WifiManager.h"

// Takes the OTA rollback decision away from the Arduino core. The core's
// initArduino() would otherwise call esp_ota_mark_app_valid_cancel_rollback()
// before setup() even runs (cores/esp32/esp32-hal-misc.c), which confirms a
// freshly-OTA'd image before a single line of NHOS has executed -- so a
// firmware that panics during boot would be kept, not reverted. Returning
// true defers the decision to BootModeManager::confirmFirmwareValid(), called
// at the end of a boot that actually reached runtime_ready.
//
// Consequence to keep in mind when editing setup(): anything that resets the
// device before that call now costs the update, not just the boot.
extern "C" bool verifyRollbackLater() {
  return true;
}

namespace {

nhos::Storage storage;
nhos::DeviceConfig deviceConfig;
nhos::BootModeManager bootMode;
nhos::FaultRecorder faults;
nhos::LifetimeStats lifetime;
nhos::Scheduler scheduler;
nhos::ProcFs procFs;
nhos::ServiceManager services;
nhos::AppManager apps;
nhos::AppGovernor appGovernor;
nhos::AppRegistry appRegistry;
// The apps themselves live in the app pool (AppVm::kPoolBytes), created by
// the registry as packages are activated: no slots, v2.1.0.
// The last scanned frame, kept at file scope so the apps task can read it
// after scan_stream has returned. Single-threaded, so this is a handover, not
// sharing -- and it is the same buffer the scanner filled, not a copy.
nhos::MatrixFrame lastFrame;
bool lastFrameReady = false;
float lastImuSample[nhos::kImuSampleFloats] = {0};
// The magnetometer sample taken with the same frame, for apps (read_mag).
float lastMagSample[nhos::kPacketMagFloatCount] = {0};
bool lastMagValid = false;
bool lastImuValid = false;
nhos::LedController leds;
nhos::ExternalLedController externalLeds;
nhos::DisplayManager displayManager;
nhos::WifiManager wifi;
nhos::MatrixScanner scanner;
nhos::Calibration calibration;
nhos::PacketBuilder packetBuilder;
nhos::PowerManager power;
nhos::PowerStateManager powerState;
nhos::PowerGovernor powerGovernor;
nhos::VrefManager vref;
nhos::StrapGuard strapGuard;
nhos::RangeCompensator range;
nhos::ImuManager imu;
nhos::BatteryGaugeManager batteryGauge;
nhos::MagnetometerManager magnetometer;
nhos::FindMeClient findme;
nhos::ControlServer control;
nhos::OtaManager ota;
nhos::ClockService deviceClock;
// Single WiFiUDP for the whole wifi_udp path lives inside udpTransport.
// Do not add a second WiFiUDP bound to kUdpStreamPort: dual-bind steals
// inbound command packets from serviceUdpCommand() while outbound stream
// still appears healthy (Gateway last_seen updates, commands time out).
nhos::UdpStreamTransport udpTransport;
// ESP-NOW ("New Horizons Direct") state, ~44 KB in all (EspNowPairing's
// reassembly / reply buffers alone are ~34 KB). Only a device that boots in
// ESP-NOW mode uses any of it, and the transport is fixed for a whole boot
// (set_transport takes effect on the next one), so these are created in that
// boot branch (allocateEspNowRuntime()) instead of being static: a WiFi/UDP
// device keeps the memory as heap. Null whenever espNowMode is false; every
// use below is either behind espNowMode or reached only from a callback /
// task that is registered after they exist.
nhos::EspNowStreamTransport* espNowTransport = nullptr;
nhos::EspNowPairing* espNowPairing = nullptr;
nhos::EspNowOtaReceiver* espNowOtaReceiver = nullptr;
nhos::AirtimeArbiter* airtime = nullptr;
nhos::StreamTransport* activeTransport = nullptr;
// USB link (spec/PROTOCOL.md 9): while a host holds it, activeTransport
// (linkedTransport) sends over the cable instead of the boot transport.
nhos::UsbLink usbLink;
nhos::LinkedStreamTransport linkedTransport;
bool espNowMode = false;

// Creates the ESP-NOW objects above, once, at boot. On failure nothing is
// kept and the caller boots the device in WiFi mode instead, so a device that
// cannot get the memory still comes up reachable.
bool allocateEspNowRuntime() {
  espNowPairing = new (std::nothrow) nhos::EspNowPairing();
  espNowTransport = new (std::nothrow) nhos::EspNowStreamTransport();
  espNowOtaReceiver = new (std::nothrow) nhos::EspNowOtaReceiver();
  airtime = new (std::nothrow) nhos::AirtimeArbiter();
  if (espNowPairing && espNowTransport && espNowOtaReceiver && airtime) {
    return true;
  }
  delete espNowPairing;
  delete espNowTransport;
  delete espNowOtaReceiver;
  delete airtime;
  espNowPairing = nullptr;
  espNowTransport = nullptr;
  espNowOtaReceiver = nullptr;
  airtime = nullptr;
  return false;
}

void onEspNowRecv(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
  espNowPairing->handleEspNowRecv(info->src_addr, data, static_cast<size_t>(len));
}

// Called from inside onEspNowRecv(), so t4 is stamped on arrival.
void onEspNowTimeResponse(const uint8_t* data, size_t len, int64_t t4MonoUs, void*) {
  deviceClock.onHubTimeResponse(data, len, t4MonoUs);
}

// Diagnostic only (temporary): esp_now_send()'s own synchronous return
// value only confirms a packet was accepted into the driver's TX queue,
// NOT that it was actually transmitted/acked over the air -- this project
// never previously registered a send-status callback anywhere, so a
// send that's silently dropped at the RF/driver layer after being queued
// successfully was invisible. Logs failures only, to isolate whether
// control-response fragment loss (see EspNowPairing.cpp's serviceCommand())
// is happening here vs. somewhere else.
void onEspNowSent(const esp_now_send_info_t* /*info*/, esp_now_send_status_t status) {
  airtime->noteSent();
  espNowPairing->handleSendStatus(status == ESP_NOW_SEND_SUCCESS);
}

// Airtime claimant predicates. Both read state the owning module already
// derives, so the arbiter can poll instead of relying on paired
// acquire/release calls that could leak a claim on an error path.
bool otaRelayNeedsAirtime(void*) { return espNowOtaReceiver->isRelaying(); }
bool commandResponseNeedsAirtime(void*) { return espNowPairing->hasPendingCommandWork(); }

uint8_t packetBuffer[
    nhos::kMaxPacketBytes
];

uint32_t heartbeatSeq = 1;
uint32_t lastHeartbeatAttemptMs = 0;
bool criticalError = false;
nhos::StreamWarning streamWarning;
// How long UDP send failures after attaching to a Gateway are not a ScanWarning.
constexpr uint32_t kAttachSettleMs = 2000;
bool runtimeServicesSuspended = false;
bool softOffOutputsSleeping = false;

// Info by default: at the default logging level ("error") only lines a
// caller marks as a failure reach flash. Before the level existed here every
// line was Info, so a device at the default kept no failure history at all.
void logBoot(const String& message, nhos::LogLevel level = nhos::LogLevel::Info) {
  Serial.println(message);
  storage.logLine(String(millis()) + " " + message, level);
}

void logPowerEvent(const String& message) {
  Serial.println(message);
}

// Long enough for one more join attempt of the open setup portal (30 s apart).
constexpr uint32_t kRequestedOtaWifiWaitMs = 40000;

void serviceAutoOta(bool wifiConnected) {
  // apply_update restarts into here (ControlServer::servicePendingApplyUpdate).
  const bool requested = bootMode.updateRequested();
  if (requested && !wifiConnected && !bootMode.wifiSetupRequested()) {
    // The network is often seconds late after a restart (the setup portal is
    // open by then, and closes itself). An automatic update can wait for the
    // next boot; one somebody asked for is worth waiting for.
    logBoot("requested_ota_waiting_for_wifi");
    const uint32_t startedMs = millis();
    while (!wifiConnected && millis() - startedMs < kRequestedOtaWifiWaitMs) {
      wifi.service();
      leds.service(millis());
      delay(10);
      wifiConnected = wifi.isConnected() && !wifi.setupActive();
    }
  }
  if (!wifiConnected || (!requested && !deviceConfig.data().ota.autoApplyOnBoot)) {
    if (requested) {
      ota.noteApplyFailed("wifi_not_connected");
      logBoot("requested_ota_skipped wifi_not_connected", nhos::LogLevel::Error);
    }
    return;
  }
  // Never chain an update off an image that is still on probation: this
  // runs before confirmFirmwareValid(), so the ESP.restart() below would
  // race the bootloader's revert-on-reset for the running slot. Deferring
  // to the next boot costs nothing -- by then the image is confirmed.
  if (bootMode.otaPendingVerify()) {
    logBoot("auto_ota_deferred ota_pending_verify=true", nhos::LogLevel::Warn);
    if (requested) {
      ota.noteApplyFailed("firmware_not_confirmed_yet");
    }
    return;
  }
  // This boot is healthy: it is a confirmed image that got as far as Wi-Fi
  // and the OTA check. Say so before the download rather than at the end of
  // setup(): otherwise the deliberate restart after an update, and any reset
  // an operator makes during the ~20s download (the LED sits on OtaActive and
  // it looks hung), each counted as a failed boot. Three of those put the
  // NEW image's first boot into SafeMaintenance, where it is deliberately
  // left unconfirmed, so the next reset reverted it and the old image fetched
  // it again -- a loop an AC14 hit on v1.7.2.
  bootMode.markBootOk();
  logBoot("auto_ota_enabled");
  leds.setSignal(nhos::LedSignal::OtaActive);
  leds.service(millis());
  const bool applied = ota.autoApplyIfNewer(requested ? bootMode.requestedUpdateManifestUrl()
                                                      : deviceConfig.resolvedManifestUrl());
  if (!applied) {
    if (ota.lastPhase() == "current") {
      return;
    }
    logBoot(String("auto_ota_apply_failed status=") + ota.lastStatusJson(), nhos::LogLevel::Error);
    // Keep OTA failure in serial/status, but do not overwrite the base
    // Gateway/Hub discovery indication with a red burst during every boot.
    // Explicit OTA commands still report their result through ControlServer.
    return;
  }
  leds.showEvent(nhos::LedSignal::OtaSuccess);
  leds.service(millis());
  delay(100);
  ESP.restart();
}

String chargeStateName() {
  switch (power.chargeState()) {
    case nhos::ChargeState::ChargingOrMissing:
      return "charging";
    case nhos::ChargeState::ChargeDone:
      return "done";
    case nhos::ChargeState::NotCharging:
    default:
      return "idle";
  }
}

// The magnetometer's on/off rule (set_mag's switch, no operator stop, and on
// GCU boards an IMU that is up), applied after anything that changes it.
void syncMagnetometerNow() {
  nhos::syncMagnetometer(&magnetometer, deviceConfig.data().magEnabled,
                         services.isOperatorStopped("magnetometer"), &imu);
}

// Every Wi-Fi socket, closed before the radio goes off (wired, soft-off).
// WiFi.mode(WIFI_OFF) deinits the driver and destroys its netif; a packet
// still queued on a socket was later freed through it, and the loop jumped
// to address 0 in esp_pbuf_free (TIA-CTL 7960, v2.11.0, on plugging in the
// USB cable while a relay on the LAN was talking to it).
bool networkSocketsClosed = false;

void closeNetworkSockets() {
  if (networkSocketsClosed) {
    return;
  }
  control.suspendNetwork();
  findme.closeUdp();
  udpTransport.stop();
  networkSocketsClosed = true;
}

void reopenNetworkSockets() {
  if (!networkSocketsClosed) {
    return;
  }
  networkSocketsClosed = false;
  if (!espNowMode) {
    udpTransport.reopen();  // FindMe opens its own again in service()
  }
  control.resumeNetwork();
}

void suspendRuntimeServicesForSoftOff() {
  if (!runtimeServicesSuspended) {
    scanner.stop();
    closeNetworkSockets();
    wifi.suspend();
    imu.setEnabled(false);
    magnetometer.applyState(false, false);
    // Frequency is the governor's call now; it drops to the floor as soon as
    // runtimeActive goes false on the next tick.
    // Soft-off light-sleeps for kSoftOffBatterySleepUs == 5s, exactly the
    // task WDT timeout -- feeding around the sleep would be a coin flip.
    // Disarming is also the honest semantics: the watchdog exists to catch a
    // wedged runtime loop, and in soft-off there is deliberately no runtime.
    nhos::watchdogDisarm();
    runtimeServicesSuspended = true;
    logPowerEvent("runtime_services_suspended");
  }
}

void applySoftOffIndicators() {
  if (powerState.state() == nhos::PowerState::SoftOffCharging && power.chargeState() == nhos::ChargeState::NotCharging) {
    leds.setSignal(nhos::LedSignal::Off);
    leds.showEvent(nhos::LedSignal::SoftOffChargeIdle);
  }
  leds.service(millis());
}

void applyNormalRuntimeState() {
  if (softOffOutputsSleeping) {
    externalLeds.wake();
    displayManager.wake();
    softOffOutputsSleeping = false;
  }
  if (!runtimeServicesSuspended) {
    return;
  }
  // Governor restores the clock; going through it keeps currentMhz_ honest.
  powerGovernor.service(scanner.active(), true);
  nhos::watchdogArm();
  wifi.resume();
  if (!usbLink.open()) {  // wired, they stay closed until the cable is pulled
    reopenNetworkSockets();
  }
  // An operator stop (service_stop) outlives soft-off; only a reboot or an
  // explicit start clears it.
  imu.setEnabled(deviceConfig.data().imuEnabled && !services.isOperatorStopped("imu"));
  syncMagnetometerNow();
  if (bootMode.mode() == nhos::RunMode::Normal && scanner.hasLayout() && !scanner.active() &&
      !services.isOperatorStopped("scanner")) {
    scanner.start();
  }
  runtimeServicesSuspended = false;
  logPowerEvent("runtime_services_resumed");
}

void servicePowerTransition() {
  switch (powerState.transitionPhase()) {
    case nhos::PowerTransitionPhase::ShutdownAnimationPending:
      suspendRuntimeServicesForSoftOff();
      externalLeds.sleep();
      displayManager.sleep();
      softOffOutputsSleeping = true;
      powerState.finishPowerTransition();
      logPowerEvent("shutdown_done");
      break;
    case nhos::PowerTransitionPhase::ShutdownAnimationRunning:
    case nhos::PowerTransitionPhase::WakeAnimationRunning:
      powerState.finishPowerTransition();
      break;
    case nhos::PowerTransitionPhase::None:
    default:
      break;
  }
}

void servicePowerState() {
  const nhos::ActionButtonGesture gesture = powerState.service(
      millis(), power.chargerDetected(), power.chargeState());
#if NHOS_BOARD_HAS_BUTTON
  if (gesture != nhos::ActionButtonGesture::None) {
    lifetime.noteButtonPress();
  }
  // Apps see short presses on every board with a button, beside whatever the
  // press is configured to do. A long press never reaches them: it is the
  // soft-off gesture, and an app must not be able to make it mean anything
  // else.
  if (gesture == nhos::ActionButtonGesture::ShortPress) {
    nhos::AppEvent press;
    press.kind = nhos::AppEventKind::Button;
    press.nowMs = millis();
    press.frameSeq = lastFrame.seq;
    apps.dispatch(press);
  }
#endif
#if NHOS_BOARD_HAS_CONFIGURABLE_BUTTON
  if (gesture != nhos::ActionButtonGesture::None) {
    const String actionName = gesture == nhos::ActionButtonGesture::ShortPress
        ? deviceConfig.data().actionButton.shortPress
        : deviceConfig.data().actionButton.longPress;
    const nhos::ActionButtonAction action = nhos::actionButtonActionFromName(actionName.c_str());
    bool succeeded = false;
    switch (action) {
      case nhos::ActionButtonAction::None:
        succeeded = true;
        break;
      case nhos::ActionButtonAction::SoftOff:
        powerState.requestState(
            power.chargerDetected() ? nhos::PowerState::SoftOffCharging : nhos::PowerState::SoftOffBattery,
            "action_button_configured_soft_off");
        succeeded = true;
        break;
      case nhos::ActionButtonAction::Identify:
        leds.showEvent(nhos::LedSignal::ActionButtonIdentify);
        externalLeds.identify();
        succeeded = true;
        break;
      case nhos::ActionButtonAction::ToggleExternalLed: {
        const nhos::ExternalLedConfig previous = deviceConfig.data().externalLed;
        const String nextMode = previous.mode == "enabled" ? "off" : "enabled";
        if (deviceConfig.setExternalLed(nextMode, previous.preset, previous.brightness, previous.color) &&
            deviceConfig.save(storage)) {
          externalLeds.apply(deviceConfig.data().externalLed);
          leds.showEvent(nhos::LedSignal::CommandSuccess);
          succeeded = true;
        } else {
          deviceConfig.setExternalLed(previous.mode, previous.preset, previous.brightness, previous.color);
          leds.showEvent(nhos::LedSignal::CommandFailed);
        }
        break;
      }
      case nhos::ActionButtonAction::Invalid:
      default:
        leds.showEvent(nhos::LedSignal::CommandFailed);
        break;
    }
    powerState.setLastAction(action, succeeded);
  }
#elif NHOS_BOARD_HAS_BUTTON
  if (gesture == nhos::ActionButtonGesture::LongPress) {
    powerState.requestState(
        power.chargerDetected() ? nhos::PowerState::SoftOffCharging : nhos::PowerState::SoftOffBattery,
        "action_button_long_press");
  }
#endif
  if (!powerState.consumeTransition()) {
    return;
  }
  if (powerState.shouldRunServices()) {
    if (softOffOutputsSleeping) {
      externalLeds.wake();
      displayManager.wake();
      softOffOutputsSleeping = false;
    }
    applyNormalRuntimeState();
  } else {
    suspendRuntimeServicesForSoftOff();
  }
}

// WiFi/UDP mode gates streaming on wifi.isConnected(); ESP-NOW mode has no
// AP association to wait for at all (readiness -- i.e. "paired with a
// Hub" -- is checked per-send by StreamTransport::ready(), not here).
bool streamingGateOk() {
  if (control.maintenanceMode()) {
    return false;
  }
  // The cable has no radio to share and needs no WiFi.
  if (usbLink.open()) {
    return true;
  }
  // Sensor streaming yields to anything higher priority on the radio: an
  // OTA relay transferring chunks, or a control response being paced out.
  // Both used to be separate hardcoded checks here, each discovered the
  // hard way on real hardware (starved command responses, stalled relays);
  // they are now the bottom of AirtimeArbiter's priority table.
  //
  // MatrixScanner's ring buffer just drops the oldest queued frames while
  // paused (sensor data is lossy by design already) and resumes normally --
  // no special draining/resume logic needed here.
  if (espNowMode && !airtime->canClaim(nhos::AirtimeClass::SensorStream)) {
    return false;
  }
  return espNowMode || wifi.isConnected();
}

// Scheduler's urgent check, run after every other task: the scan jumps the
// task order as soon as it is due (Scheduler.h). scanDue() first, it is the
// cheaper of the two.
bool scanUrgent() {
  return scanner.scanDue() && streamingGateOk();
}

bool appDisplayLine(uint8_t row, nhos::AppDisplayLine& out) {
  return apps.displayLine(row, out);
}

// What every app event carries besides its own payload: the battery and the
// link. AppManager strips each one from an app that did not declare it.
void fillAppContext(nhos::AppEvent& event) {
  nhos::BatteryGaugeSample gauge;
  event.batteryPercent = batteryGauge.copyLatestSample(gauge)
                             ? static_cast<float>(gauge.socCentiPercent) / 100.0f
                             : -1.0f;
  event.linked = activeTransport != nullptr && activeTransport->ready();
}

// Runs after scan_stream in the same tick, so the frame it dispatches is the
// one just scanned and is still the scanner's own data.
void taskApps() {
  const uint32_t nowMs = millis();
  appGovernor.update(scanner.health(), nowMs);

  if (lastFrameReady) {
    lastFrameReady = false;
    nhos::AppEvent event;
    event.kind = nhos::AppEventKind::Frame;
    event.nowMs = nowMs;
    event.frameSeq = lastFrame.seq;
    event.frame = &lastFrame;
    // The samples streamed with this frame, so an app sees what a recording
    // of it holds.
    event.imuSample = lastImuValid ? lastImuSample : nullptr;
    event.magSample = lastMagValid ? lastMagSample : nullptr;
    fillAppContext(event);
    apps.dispatch(event);
  }

  static uint32_t lastTickMs = 0;
  if (nowMs - lastTickMs >= 100) {
    lastTickMs = nowMs;
    nhos::AppEvent tick;
    tick.kind = nhos::AppEventKind::Tick;
    tick.nowMs = nowMs;
    tick.frameSeq = lastFrame.seq;
    // No frame to take them from, so the latest readings: a background app
    // (kAppCapTick) keeps seeing the sensors while the scanner is stopped.
    static float tickImu[nhos::kImuSampleFloats] = {0};
    static float tickMag[nhos::kPacketMagFloatCount] = {0};
    tick.imuSample = imu.copyLatestSample(tickImu) ? tickImu : nullptr;
    tick.magSample = magnetometer.copyLatestSample(tickMag) ? tickMag : nullptr;
    fillAppContext(tick);
    apps.dispatch(tick);
  }

  // Untimed housekeeping, such as writing a persisted counter to NVS.
  apps.service(nowMs);
}

void sendQueuedPacketIfAny(void);  // below: scanAndStreamIfDue drains the ring right after each scan

void scanAndStreamIfDue() {
  if (!streamingGateOk()) {
    return;
  }
  if (!scanner.scanDue()) {
    return;
  }

  nhos::MatrixFrame frame;
  const size_t matrixPayloadLen = scanner.scanIntoPacketPayload(
      packetBuffer + nhos::kPacketHeaderLen,
      sizeof(packetBuffer) - nhos::kPacketHeaderLen,
      frame);
  if (!matrixPayloadLen || !scanner.shouldSendFrame(frame)) {
    return;
  }

  float imuSample[nhos::kImuSampleFloats] = {0};
  const bool imuSampleValid = imu.copyLatestSample(imuSample);
  float magSample[nhos::kPacketMagFloatCount] = {0};
  const bool magSampleValid = magnetometer.copyLatestSample(magSample);
  nhos::BatteryGaugeSample gaugeSample;
  nhos::BatterySample batterySample;
  const bool batterySampleValid = batteryGauge.copyLatestSample(gaugeSample);
  if (batterySampleValid) {
    batterySample.status = gaugeSample.status;
    batterySample.fault = gaugeSample.fault;
    batterySample.vbatMv = gaugeSample.vbatMv;
    batterySample.socCentiPercent = gaugeSample.socCentiPercent;
  }
  // Handed to the apps task rather than dispatched here. Apps are no longer
  // passengers on the scan: they have their own scheduler entry, so an app
  // that only wants a periodic tick keeps running when scanning stops, and
  // the scan's cost stays attributable to the scan.
  lastFrame = frame;
  lastImuValid = imuSampleValid;
  if (imuSampleValid) {
    memcpy(lastImuSample, imuSample, sizeof(lastImuSample));
  }
  lastMagValid = magSampleValid;
  if (magSampleValid) {
    memcpy(lastMagSample, magSample, sizeof(lastMagSample));
  }
  lastFrameReady = true;
  // An app paused streaming (device.stream(false)): scanning and the apps go
  // on, nothing is sent. Its events wait in the app_events ring.
  if (nhos::AppDeviceControl::streamPaused()) {
    return;
  }

  // App events ride the stream (spec/PROTOCOL.md 3.1). They were raised on an
  // earlier frame -- apps run after that frame's packet went out -- and carry
  // its frame_seq, which the receiver maps to that frame's time.
  // The range TLV (v2.0.F) goes first, so every packet says its unit and Vref;
  // the app events share what is left of the budget.
  static uint8_t eventExtensions[nhos::kPacketExtensionBudget];
  const size_t rangeBytes = range.encodeFrameTlv(eventExtensions, sizeof(eventExtensions));
  const size_t eventBytes =
      rangeBytes + apps.takeStreamEvents(eventExtensions + rangeBytes, sizeof(eventExtensions) - rangeBytes);

  // Stamped with when the frame was scanned, not when this packet is built.
  const bool epochValid = deviceClock.hasSynced();
  const uint64_t epochMs = epochValid ? deviceClock.epochMsAt(frame.timestampUs) : 0;
  size_t len = packetBuilder.buildMatrixPacketHeader(
      frame, epochMs, epochValid, packetBuffer, sizeof(packetBuffer),
      matrixPayloadLen, imuSampleValid ? imuSample : nullptr,
      magSampleValid ? magSample : nullptr,
      batterySampleValid ? &batterySample : nullptr,
      eventBytes ? eventExtensions : nullptr, eventBytes);
  if (!len) {
    scanner.recordUdpSend(false, 0);
    return;
  }
  if (scanner.streamBufferEnabled()) {
    if (!scanner.enqueuePacket(packetBuffer, len, frame.seq, frame.timestampMs, packetBuffer[3])) {
      scanner.recordUdpSend(false, 0);
    }
    // Out with the scan, not a loop pass later: the scan runs as the urgent
    // task, the stream_queue entry only once a pass, and a slow pass held two
    // frames for one send. The ring still holds what a stalled network refuses.
    sendQueuedPacketIfAny();
    return;
  }
  // Matches the original UDP-only code's behavior of not touching
  // recordUdpSend() at all when there's nowhere to send yet (no
  // discovered/configured host in wifi_udp mode; not yet paired in
  // espnow mode) -- see StreamTransport::ready()'s doc comment.
  if (!activeTransport->ready()) {
    return;
  }
  const uint32_t udpStartUs = micros();
  const bool sent = activeTransport->sendFrame(packetBuffer, len);
  scanner.recordUdpSend(sent, micros() - udpStartUs);
}

void sendQueuedPacketIfAny() {
  if (!streamingGateOk() || !scanner.streamBufferEnabled()) {
    return;
  }
  scanner.drainQueuedPackets(*activeTransport);
}

// Also runs in ESP-NOW mode, but only while the scanner is stopped
// (maintenance mode, no layout): the Hub learns a device's UID solely from
// the NHO header of a data frame (HELLO carries none), so without this a
// device that rebooted into maintenance -- or one whose Hub restarted --
// never shows up in the Backend's routing table and can't be reached to
// leave maintenance. While scanning, the data frames already carry the UID,
// and EspNowStreamTransport's single-frame buffer would let a heartbeat
// displace a sensor frame.
void sendHeartbeatIfDue() {
  if (usbLink.open()) {
    // The host learns the device (and keeps it) from heartbeats, as a Gateway does.
  } else if (espNowMode) {
    if (!espNowTransport->ready() || scanner.active()) {
      return;
    }
  } else if (!wifi.isConnected() || !findme.hasGateway()) {
    return;
  }
  uint32_t now = millis();
  if (lastHeartbeatAttemptMs && now - lastHeartbeatAttemptMs < nhos::kHeartbeatIntervalMs) {
    return;
  }
  lastHeartbeatAttemptMs = now;
  const bool epochValid = deviceClock.hasSynced();
  const uint64_t epochMs = epochValid ? deviceClock.nowEpochMs() : 0;
  size_t len = packetBuilder.buildHeartbeat(heartbeatSeq++, epochMs, epochValid, packetBuffer, sizeof(packetBuffer));
  if (!len) {
    findme.recordHeartbeat(now, "heartbeat_encode_failed");
    return;
  }
  // Share the single bound UDP socket with stream + command RX (udpTransport).
  if (!activeTransport || !activeTransport->ready()) {
    findme.recordHeartbeat(now, "heartbeat_not_ready");
    return;
  }
  if (activeTransport->sendFrame(packetBuffer, len)) {
    findme.recordHeartbeat(now, "");
  } else {
    findme.recordHeartbeat(now, "heartbeat_send_failed");
  }
}

// ---------------------------------------------------------------------------
// Task-table entry points.
//
// Each wraps exactly one step of the pre-scheduler loop(). They exist because
// the table stores plain void(*)() and several of the underlying service()
// calls take a timestamp argument. Nothing here changes what runs or when --
// see registerRuntimeTasks() for how the original ordering is preserved.
// ---------------------------------------------------------------------------
void taskPower() { power.service(millis()); }
void taskBatteryGauge() { batteryGauge.service(millis()); }
#if NHOS_BOARD_HAS_DAC_VREF
void taskRange() {
  strapGuard.service(millis(), scanner, range, vref);
  range.service(millis(), vref);
}
void taskRangeTracker() { scanner.serviceTracker(); }
#endif
void taskImu() { imu.service(micros()); }
void taskMagnetometer() { magnetometer.service(micros()); }

void taskEspNow() {
  // On the USB cable the device is quiet on ESP-NOW (PROTOCOL.md 9): the Hub
  // stops hearing it and lists it offline until it is unplugged.
  if (usbLink.open()) {
    return;
  }
  espNowPairing->service();
  espNowOtaReceiver->service();
  airtime->service();
  espNowTransport->service();
  scanner.setTransportLostFrames(espNowTransport->lostFrames());
}

// A scan gap (MatrixScanner::setScanGapHook()): one fragment may go, and the
// scan pauses while the driver takes it over -- see EspNowStreamTransport.h.
void espNowScanGap() {
  constexpr uint32_t kHandoverUs = 200;
  if (usbLink.open()) {
    return;
  }
  const bool quietBefore = airtime->quiet();
  espNowTransport->service();
  if (quietBefore) {
    airtime->waitQuiet(kHandoverUs);  // returns at once when nothing was sent
  }
}

void taskWifi() {
  wifi.noteRelay(findme.hasGateway(), findme.relayLost());
  wifi.service();
}

void taskFindMe() {
  findme.setModeName(bootMode.modeName());
  findme.service();
}

void taskControl() { control.service(); }
void taskUsbLink() { usbLink.service(millis()); }
void taskControlUdp() {
  // Closed while the radio is off: a reply queued for the socket would open
  // a new one (NetworkUDP::beginPacket()).
  if (networkSocketsClosed) {
    return;
  }
  control.serviceUdpCommand(udpTransport.udp());
}

void taskTimeAndHeartbeat() {
  if (wifi.isConnected()) {
    deviceClock.beginSntp();  // no-op after first successful call; covers WiFi connecting after boot
  }
  sendHeartbeatIfDue();
}

void taskClock() { deviceClock.service(millis()); }

void updateLedState() {
  const uint32_t nowMs = millis();
  nhos::BatteryGaugeSample batterySample;
  const bool batterySampleValid = batteryGauge.copyLatestSample(batterySample);
  leds.setBatteryStatus(
      batterySampleValid, batterySample.socCentiPercent,
      power.chargeState() == nhos::ChargeState::ChargingOrMissing,
      deviceConfig.data().batteryLed.lowBatteryThresholdPercent);
  const nhos::ScanHealth health = scanner.health();
  nhos::ExternalLedInputs extIn;
  extIn.wifiConnected = wifi.isConnected();
  extIn.wifiBusy = wifi.setupActive();
  extIn.hasGateway = findme.hasGateway();
  extIn.pressure01 = scanner.lastPeak01();
  extIn.calibrating = calibration.sessionActive();
  apps.extLedFrame(extIn.app);
  {
    // Re-stated every pass, so an app that stops lets go on the next one.
    uint8_t rgb[3] = {0, 0, 0};
    const bool held = apps.statusLed(rgb);
    leds.setAppOverlay(held, nhos::LedColor{rgb[0], rgb[1], rgb[2]});
  }
  const bool transportAttached =
      usbLink.open() ? usbLink.plugged() : (espNowMode ? espNowPairing->hasHub() : findme.hasGateway());
  // A fresh attachment gets a short grace period for UDP failures: the first
  // frames to a new host can fail while its address resolves (4 frames at
  // 60fps was seen), which is not the stream misbehaving. Overruns are the
  // scanner's own and still count (StreamStall.h).
  static uint32_t lastAttachGeneration = 0;
  static uint32_t attachSettleUntilMs = 0;
  const uint32_t attachGeneration = espNowMode ? 0 : findme.attachGeneration();
  if (attachGeneration != lastAttachGeneration) {
    lastAttachGeneration = attachGeneration;
    attachSettleUntilMs = nowMs + kAttachSettleMs;
  }
  // Over ESP-NOW the Hub sets the pace and every command reply takes the radio,
  // so a lost frame is ordinary: counted in scan_health, no light.
  const bool attachSettling = (espNowMode && !usbLink.open()) ||
                              static_cast<int32_t>(attachSettleUntilMs - nowMs) > 0;
  // Frames lost while finding a Gateway/Hub are startup history, not an
  // operator-facing warning: the search breathe stays until one is attached.
  if (streamWarning.update(health.lostFrames, health.overrunFrames, transportAttached, attachSettling, nowMs)) {
    leds.showEvent(nhos::LedSignal::ScanWarning);
  }
  extIn.streamWarnings = streamWarning.count();

  if (powerState.state() == nhos::PowerState::SoftOffBattery) {
    leds.setSignal(nhos::LedSignal::Off);
    leds.service(nowMs);
    extIn.systemSignal = nhos::LedSignal::Off;
    externalLeds.service(nowMs, health, extIn);
    return;
  }
  if (powerState.state() == nhos::PowerState::SoftOffCharging) {
#if NHOS_BOARD_HAS_BATTERY_LED
    // v1.5.F has a dedicated battery WS2812B. Keep the system pixel reserved
    // for connectivity even when the legacy soft-off path is exercised.
    leds.setSignal(nhos::LedSignal::Off);
#else
    if (power.chargeState() == nhos::ChargeState::ChargingOrMissing) {
      leds.setSignal(nhos::LedSignal::SoftOffCharging);
    } else if (power.chargeState() == nhos::ChargeState::ChargeDone) {
      leds.setSignal(nhos::LedSignal::SoftOffChargeDone);
    } else {
      leds.setSignal(nhos::LedSignal::Off);
    }
#endif
    leds.service(nowMs);
    extIn.systemSignal = nhos::LedSignal::Off;
    externalLeds.service(nowMs, health, extIn);
    return;
  }
  nhos::LedSignal activeSignal = nhos::LedSignal::Online;
  if (criticalError) {
    activeSignal = nhos::LedSignal::Error;
  } else if (ESP.getFreeHeap() < 30000 || ESP.getMaxAllocHeap() < 12000) {
    activeSignal = nhos::LedSignal::RamDanger;
  } else if (usbLink.open()) {
    // On a relay's USB cable: white fast blink while switching over, then
    // green with a white double flash. Ahead of the charge colours (the cable
    // charges it anyway); safe / maintenance mode still show.
    if (usbLink.linking(nowMs)) {
      activeSignal = nhos::LedSignal::UsbLinking;
    } else if (bootMode.mode() == nhos::RunMode::SafeMaintenance) {
      activeSignal = nhos::LedSignal::SafeMode;
    } else if (control.maintenanceMode()) {
      activeSignal = nhos::LedSignal::Maintenance;
    } else {
      activeSignal = nhos::LedSignal::UsbOnline;
    }
  } else if (espNowMode) {
    // Mirrors streamingGateOk()'s own espNowMode-first special-casing --
    // wifi.isConnected()/setupActive()/findme.hasGateway() are all
    // permanently false in this mode (WiFi is never brought up), so
    // without this branch every ESP-NOW device would fall through to
    // WifiConnecting and stay there even once genuinely paired. Flat
    // paired-vs-not check, deliberately not nested with the charge-state
    // branches below -- a paired ESP-NOW device shows solid Online
    // regardless of charge state; see EspNowConnecting's own comment in
    // LedController.h for why this is a distinct signal from
    // WifiConnecting rather than reusing it.
    activeSignal = espNowPairing->hasHub() ? nhos::LedSignal::Online : nhos::LedSignal::EspNowConnecting;
  } else if (wifi.setupActive()) {
    activeSignal = nhos::LedSignal::WifiSetup;
  } else if (!wifi.isConnected()) {
    activeSignal = nhos::LedSignal::WifiConnecting;
  } else if (!findme.hasGateway() || findme.relayLost()) {
    // Lost relay: still streaming to the old host, but searching again.
    activeSignal = nhos::LedSignal::FindMePending;
  } else if (bootMode.mode() == nhos::RunMode::SafeMaintenance) {
    activeSignal = nhos::LedSignal::SafeMode;
  } else if (control.maintenanceMode()) {
    activeSignal = nhos::LedSignal::Maintenance;
#if !NHOS_BOARD_HAS_BATTERY_LED
  } else if (power.chargeState() == nhos::ChargeState::ChargeDone) {
    activeSignal = nhos::LedSignal::ChargeDone;
  } else if (power.chargeState() == nhos::ChargeState::ChargingOrMissing) {
    activeSignal = nhos::LedSignal::ChargingOrMissing;
#endif
  } else {
    activeSignal = nhos::LedSignal::Online;
  }
  leds.setSignal(activeSignal);
  leds.service(nowMs);
  extIn.systemSignal = activeSignal;
  externalLeds.service(nowMs, health, extIn);
}

void taskDisplay() {
  const uint32_t nowMs = millis();
  if (!displayManager.refreshDue(nowMs)) {
    return;
  }
  displayManager.service(
      nowMs,
      wifi.isConnected() ? WiFi.localIP().toString() : WiFi.softAPIP().toString(),
      findme.hasGateway() ? findme.streamHost() : String("-"),
      scanner.health(),
      ESP.getFreeHeap(),
      ESP.getHeapSize());
}

// The old loop()'s `else` branch. Registered as an alwaysRun task placed
// after every gated one, so it still only executes when the runtime is
// parked and still runs last -- same position, same condition.
void taskSoftOff() {
  if (powerState.shouldRunServices()) {
    return;
  }
  if (powerState.transitionPhase() != nhos::PowerTransitionPhase::None) {
    servicePowerTransition();
    return;
  }
  applySoftOffIndicators();
  updateLedState();
  // powerState.lightSleep() emits:
  // soft_off_sleep_enter state=
  // soft_off_wake cause=
#if NHOS_BOARD_HAS_DAC_VREF
  // Soft-off is where the board is most likely to be unplugged or reset next.
  vref.restoreSafeState();
#endif
  powerState.lightSleep();
}

bool runtimeGate() {
  return powerState.shouldRunServices();
}

void taskServices() { services.service(millis()); }

void taskLifetime() {
  nhos::HeapWatermark::sample();
  const bool awake = powerState.shouldRunServices();
  // Only a drop while awake counts: soft-off suspends WiFi on purpose.
  static bool wifiWasConnected = false;
  const bool wifiConnected = awake && !espNowMode && wifi.isConnected();
  if (wifiWasConnected && !wifiConnected && awake) {
    lifetime.noteWifiDisconnect();
  }
  wifiWasConnected = wifiConnected;
  lifetime.service(millis(), awake, awake && scanner.active());
}

void taskPowerGovernor() {
  powerGovernor.service(scanner.active(), powerState.shouldRunServices());
}

// ---------------------------------------------------------------------------
// Service supervision hooks.
//
// Each restartable module gets a start function that re-runs its begin() and
// reports whether the hardware actually came back, plus a health probe that
// the supervisor polls once a second. A sensor whose I2C bus wedges now
// recovers on its own instead of staying disabled for the rest of the boot.
// ---------------------------------------------------------------------------
bool imuHealthy(void*) {
  // A deliberately disabled IMU is healthy, not broken.
  return !deviceConfig.data().imuEnabled || imu.initialized();
}

bool imuStart(void*) {
  imu.begin(deviceConfig.data().imuEnabled);
  nhos::applySensorRates(scanner, &imu, &magnetometer);
  // GCU: the IMU driver hosts the BMM150, so the magnetometer follows.
  syncMagnetometerNow();
  return imuHealthy(nullptr);
}

// service_stop: powers the IMU down for this boot only. set_imu is the
// persisted switch; this never touches deviceConfig.
void imuStop(void*) {
  imu.setEnabled(false);
  syncMagnetometerNow();
}

#if NHOS_BOARD_HAS_MAG
// A deliberately disabled magnetometer (the default) is healthy, not broken.
bool magnetometerHealthy(void*) {
  return !deviceConfig.data().magEnabled || magnetometer.initialized();
}

bool magnetometerStart(void*) {
  // An explicit start: the operator stop is already cleared. Follows the
  // IMU's actual init result on GCU (the IMU driver hosts the BMM150).
  magnetometer.applyState(deviceConfig.data().magEnabled, imu.initialized());
  return magnetometerHealthy(nullptr);
}

// service_stop: this boot only; set_mag is the persisted switch.
void magnetometerStop(void*) { magnetometer.applyState(false, false); }
#endif

#if NHOS_BOARD_HAS_MAX17048
bool batteryGaugeHealthy(void*) {
  nhos::BatteryGaugeSample sample;
  return batteryGauge.copyLatestSample(sample);
}

bool batteryGaugeStart(void*) {
  batteryGauge.begin();
  batteryGauge.service(millis());
  return batteryGaugeHealthy(nullptr);
}
#endif

bool scannerHealthy(void*) {
  // No layout configured is a configuration state, not a fault; and the
  // scanner is deliberately stopped in maintenance mode.
  if (!scanner.hasLayout() || bootMode.mode() != nhos::RunMode::Normal) {
    return true;
  }
  return scanner.active();
}

bool scannerStart(void*) {
  if (!scanner.hasLayout() || bootMode.mode() != nhos::RunMode::Normal) {
    return true;
  }
  return scanner.start();
}

// service_stop: no more frames until service_start (or a reboot). The
// layout and calibration stay loaded.
void scannerStop(void*) { scanner.stop(); }

bool clockHealthy(void*) { return deviceClock.healthy(); }

bool clockStart(void*) {
  // Automatic retry: must not undo a source's "server too old" back-off.
  deviceClock.requestSync(false);
  return true;
}

void registerServices() {
  // Foundational services: reported, never auto-restarted. Re-running their
  // begin() mid-flight would be more dangerous than the fault it is meant to
  // recover from.
  services.registerService("storage", true);
  services.registerService("config", true);
  services.registerService("leds", true);
  services.registerService("power", true);
  services.registerService("control", true);
#if NHOS_BOARD_HAS_DAC_VREF
  services.registerService("vref", vref.available());
#endif

  // The only two an operator may stop (service_stop): everything else is
  // either foundational or something other modules lean on (the magnetometer
  // rides the IMU's driver, the battery gauge feeds charge control, the
  // clock stamps every packet).
  services.registerService("scanner", scanner.hasLayout(), &scannerStart, &scannerHealthy, nullptr,
                           &scannerStop);
  services.registerService("imu", imuHealthy(nullptr), &imuStart, &imuHealthy, nullptr, &imuStop);
#if NHOS_BOARD_HAS_MAG
  services.registerService("magnetometer", magnetometerHealthy(nullptr), &magnetometerStart,
                           &magnetometerHealthy, nullptr, &magnetometerStop);
#endif
#if NHOS_BOARD_HAS_MAX17048
  services.registerService("battery_gauge", batteryGaugeHealthy(nullptr), &batteryGaugeStart,
                           &batteryGaugeHealthy);
#endif
  services.registerService("transport", true);
  // A restart re-syncs from this mode's source (SNTP or the Hub).
  services.registerService("clock", true, &clockStart, &clockHealthy);
  services.registerService("apps", true);
}

// Registration order IS the dispatch order, and it reproduces the call
// sequence the hand-written loop() used. The espNowMode branch is resolved
// once here rather than re-tested every iteration: transport mode is fixed
// at boot (set_transport only takes effect on the next one), so the two
// modes simply register different tables.
void registerRuntimeTasks() {
  scheduler.setRuntimeGate(&runtimeGate);
  scheduler.registerTask("power", &taskPower, true);
  scheduler.registerTask("battery_gauge", &taskBatteryGauge, true);
  scheduler.registerTask("power_state", &servicePowerState, true);
  scheduler.registerTask("services", &taskServices, true);
  // alwaysRun and placed after power_state so it sees this tick's decision,
  // including the soft-off transition.
  scheduler.registerTask("governor", &taskPowerGovernor, true);

  scheduler.registerTask("imu", &taskImu, false);
  scheduler.registerTask("magnetometer", &taskMagnetometer, false);
#if NHOS_BOARD_HAS_DAC_VREF
  // 2 ms: a clip is answered before the next frame (auto range acts at most
  // once per frame scanned at the current Vref, see autoRangeNextVrefMv).
  scheduler.registerTask("range", &taskRange, false, 2000);
#endif
  scheduler.registerTask("scan_stream", &scanAndStreamIfDue, false);
  scheduler.registerTask("stream_queue", &sendQueuedPacketIfAny, false);
  // MUST follow scan_stream: taskApps reads the frame it just produced.
  scheduler.registerTask("apps", &taskApps, false);
#if NHOS_BOARD_HAS_DAC_VREF
  // Adaptive readout's tracker: after the frame went out and the apps saw it.
  scheduler.registerTask("range_tracker", &taskRangeTracker, false);
#endif
  if (espNowMode) {
    scheduler.registerTask("espnow", &taskEspNow, false);
    // See sendHeartbeatIfDue(): keeps a non-scanning device known to the Hub.
    scheduler.registerTask("heartbeat", &sendHeartbeatIfDue, false);
  } else {
    scheduler.registerTask("wifi", &taskWifi, false);
    scheduler.registerTask("findme", &taskFindMe, false);
  }
  scheduler.registerTask("control", &taskControl, false);
  scheduler.registerTask("usb_link", &taskUsbLink, false);
  // After control so a set_time/clock_sync is acted on in the same pass.
  scheduler.registerTask("clock", &taskClock, false);
  if (!espNowMode) {
    scheduler.registerTask("control_udp", &taskControlUdp, false);
    scheduler.registerTask("time_heartbeat", &taskTimeAndHeartbeat, false);
  }
  // 100Hz, not every loop pass. The loop spins tens of thousands of times a
  // second, and each pass here reads the heap's largest free block (a walk
  // under a lock) and re-renders every pattern; no LED animation changes
  // faster than 10ms, so the rest of those passes produced nothing.
  scheduler.registerTask("led", &updateLedState, false, 10000);
  scheduler.registerTask("power_transition", &servicePowerTransition, false);
  scheduler.registerTask("display", &taskDisplay, false);

  // 1Hz and alwaysRun: soft-off time counts as power-on time too. Before
  // soft_off, whose light sleep would otherwise delay the tick that flushes
  // on entering it.
  scheduler.registerTask("lifetime", &taskLifetime, true, 1000000);
  scheduler.registerTask("soft_off", &taskSoftOff, true);

  // The scan runs as soon as it is due, not after whatever is registered
  // between the task that overran and it (Scheduler.h). apps still sees each
  // frame: it takes a handed-over frame at its own place, before the next
  // scan can be due.
  scheduler.setUrgentTask("scan_stream", &scanUrgent);

  // Operator control (task_stop / task_set_period). Every alwaysRun task is
  // protected implicitly; these are the rest whose absence would leave the
  // device unreachable, its stream wedged or a power transition half done.
  // Names that this transport mode did not register are simply not found.
  static const char* const kProtectedTasks[] = {
      "control", "control_udp", "usb_link", "wifi", "espnow", "heartbeat", "findme",
      "time_heartbeat", "stream_queue", "power_transition",
  };
  for (const char* name : kProtectedTasks) {
    scheduler.setProtected(name);
  }
  // Paced by set_scan_timing, not by the table.
  scheduler.setFixedPeriod("scan_stream");
}

}  // namespace

void setup() {
  nhos::UsbLink::configureSerialBuffers();
  Serial.begin(nhos::kUsbUartBaud);
#if NHOS_BOARD_HAS_NATIVE_USB && ARDUINO_USB_MODE
  // Native USB must never stall the real-time loop when the host has no
  // serial reader. Logs remain best-effort and resume when a reader opens.
  Serial.setTxTimeoutMs(0);
#endif
  delay(100);
  Serial.println();
  Serial.println("New Horizons OS Arduino boot");

  storage.begin();
  deviceConfig.load(storage);
  storage.configureLog(
      deviceConfig.data().logging.enabled,
      deviceConfig.data().logging.maxBytes,
      deviceConfig.data().logging.level);
  // Only once the configured level applies: logged before it, this line
  // reached flash on every boot even at the default "error", until
  // /logs/device.log held nothing else.
  logBoot("boot_stage=storage_ready");
  logBoot(String("boot_stage=config_ready ") + deviceConfig.statusJson());
  leds.begin();
  leds.setBrightness(deviceConfig.data().boardLed.brightness);
  externalLeds.begin(deviceConfig.data().externalLed);
  logBoot("boot_stage=leds_ready");
  faults.begin();
  logBoot(String("boot_stage=fault_recorder_ready ") + faults.statusJson());
  if (faults.lastBootCrashed()) {
    logBoot(String("previous_boot_crashed ") + faults.historyJson(), nhos::LogLevel::Error);
  }
  bootMode.begin();
  logBoot(String("boot_stage=boot_mode_ready mode=") + bootMode.modeName() +
          " ota_rollback=" + bootMode.otaRollbackStatusJson());
  if (bootMode.rolledBackFrom().length() > 0) {
    logBoot(String("ota_rolled_back_from=") + bootMode.rolledBackFrom(), nhos::LogLevel::Error);
  }
  lifetime.begin(faults, bootMode);
  deviceClock.configure(deviceConfig);
  lifetime.setClock(&deviceClock);
  logBoot("boot_stage=lifetime_ready");
  powerState.begin();
  logBoot(String("boot_stage=power_state_ready ") + powerState.statusJson());
  Wire.begin(nhos::kI2cSda, nhos::kI2cScl, NHOS_BOARD_I2C_HZ);
  logBoot(String("boot_stage=i2c_ready sda=") + String(nhos::kI2cSda) + " scl=" + String(nhos::kI2cScl));
#if NHOS_BOARD_HAS_DAC_VREF
  // Before anything can start the radio or the scanner: Vref back at 0.33 V,
  // its EEPROM repaired if needed, the calibration switch open.
  vref.begin(storage);
  logBoot(String("boot_stage=vref_ready ") + vref.statusJson());
  range.begin(storage);
  range.attachVref(&vref);
  range.setVrefMv(static_cast<float>(vref.vrefMv()));
  logBoot(String("boot_stage=range_ready ") + range.statusJson());
#endif
#if NHOS_BOARD_HAS_BATID
  // BAT_ID is on ADC2, which Wi-Fi takes over once it starts: read it now.
  {
    uint16_t batteryIdMv = 0;
    const bool batteryIdOk = nhos::readBatteryIdMv(nhos::kBatteryIdPin, batteryIdMv);
    const nhos::BatteryIdResult batteryId =
        batteryIdOk ? nhos::classifyBatteryId(batteryIdMv) : nhos::BatteryIdResult();
    batteryGauge.setBatteryId(batteryId, batteryIdOk);
    logBoot(String("boot_stage=battery_id_ready ok=") + (batteryIdOk ? "1" : "0") +
            " kind=" + nhos::batteryIdKindName(batteryId.kind) + " mv=" + String(batteryIdMv) +
            " ohm=" + String(static_cast<unsigned long>(batteryId.resistanceOhm)));
  }
#endif
  displayManager.setAppLineSource(&appDisplayLine);
  displayManager.begin(deviceConfig.data().oled);
  logBoot(String("boot_stage=display_ready ") + displayManager.statusJson());
  powerGovernor.begin(nhos::PowerGovernor::profileFromName(
      storage.getString("power_profile", "performance").c_str()));
  logBoot(String("boot_stage=power_governor_ready ") + powerGovernor.statusJson());
  power.begin(storage.getString("charge_profile", "slow"));
  logBoot(String("boot_stage=power_ready ") + power.statusJson());
#if NHOS_BOARD_HAS_MAX17048
  batteryGauge.setPowerManager(power);
#endif
  batteryGauge.begin();
  const uint32_t storedBatteryCapacityMah =
      storage.getUInt("bat_cap_mah", 0);
  const uint32_t storedBatteryMaxCurrentMa =
      storage.getUInt("bat_max_chg_ma", 0);
  if (storedBatteryCapacityMah <= 65535 && storedBatteryMaxCurrentMa <= 65535) {
    const nhos::ManualBatteryProfile storedManualProfile{
        static_cast<uint16_t>(storedBatteryCapacityMah),
        static_cast<uint16_t>(storedBatteryMaxCurrentMa), true};
    if (nhos::manualBatteryProfileIsUsable(storedManualProfile)) {
      batteryGauge.setManualProfile(storedManualProfile);
    }
  }
  batteryGauge.service(millis());
  logBoot(String("boot_stage=battery_gauge_ready ") + batteryGauge.statusJson());
  imu.begin(deviceConfig.data().imuEnabled);
  logBoot(String("boot_stage=imu_ready ") + imu.statusJson());
  magnetometer.setCalibration(deviceConfig.data().magCal);
  magnetometer.setCalibrationIntervalDays(deviceConfig.data().magCalIntervalDays);
  magnetometer.begin(deviceConfig.data().magEnabled, imu.initialized());
  logBoot(String("boot_stage=magnetometer_ready ") + magnetometer.statusJson());

  if (!nhos::validatePinMap()) {
    logBoot("pin_map_invalid");
    criticalError = true;
    leds.setSignal(nhos::LedSignal::Error);
    leds.service(millis());
  }

  scanner.begin();
  if (!scanner.setLayout(
      deviceConfig.data().matrixLayout.analogPins,
      deviceConfig.data().matrixLayout.analogCount,
      deviceConfig.data().matrixLayout.selectPins,
      deviceConfig.data().matrixLayout.selectCount)) {
    logBoot("matrix_layout_invalid config_ignored=true");
  }
  scanner.setTiming(
      deviceConfig.data().scanTiming.targetFps,
      deviceConfig.data().scanTiming.settleUs,
      deviceConfig.data().scanTiming.sendEveryNFrames);
  nhos::applySensorRates(scanner, &imu, &magnetometer);
  scanner.setStreamBufferConfig(
      deviceConfig.data().streamBuffer.enabled,
      deviceConfig.data().streamBuffer.depthFrames);
  scanner.setFilterConfig(deviceConfig.data().filter);
  scanner.setStreamRawAdc(deviceConfig.data().streamRawAdc);
  calibration.setLayout(
      deviceConfig.data().matrixLayout.analogPins,
      deviceConfig.data().matrixLayout.analogCount,
      deviceConfig.data().matrixLayout.selectPins,
      deviceConfig.data().matrixLayout.selectCount);
  calibration.begin(storage);
  scanner.setCalibration(&calibration);
#if NHOS_BOARD_HAS_DAC_VREF
  scanner.setRangeCompensator(&range);
  // Which unit the device outputs, so a profile applies only in its own.
  calibration.setRangeCompensator(&range);
#endif
  logBoot(String("boot_stage=scanner_ready shape=") + scanner.matrixShapeJson());
  if (bootMode.mode() == nhos::RunMode::Normal && scanner.hasLayout()) {
    scanner.start();
    logBoot("scan_task_started");
  } else if (!scanner.hasLayout()) {
    logBoot("scan_task_deferred matrix_layout_empty");
  } else {
    logBoot("scan_task_deferred maintenance_mode=true");
  }

  // esp_read_mac() reads straight from eFuse, unlike WiFi.macAddress()
  // (observed unreliable pre-esp_wifi_start() during New Horizons Direct
  // spike testing) -- safe to call before any WiFi/ESP-NOW init below.
  uint8_t uid[6] = {0};
  wifi.macBytes(uid);
  packetBuilder.setDeviceUid(uid);

  bool wifiConnected = false;
  espNowMode = deviceConfig.data().transport.mode == "espnow";
  // If a previous boot's ESP-NOW pairing attempt (EspNowPairing --
  // whether it was broadcast-discovering with an empty hub_mac, or
  // retrying a known-but-unreachable hub_mac) timed out without ever
  // pairing, don't retry a doomed attempt forever -- fall back to the
  // WiFi SoftAP portal so the device stays reachable for reconfiguration.
  // Deliberately checked once here at boot, not as a live mid-loop
  // transition -- see EspNowPairing.cpp's failPairingAndRestart() comment
  // for why (mirrors set_transport's own "next boot, not in-place" rule).
  // Checked on the flag alone, NOT also gated on hubMac.isEmpty() --
  // that used to only recognize the discovery case; now that a known
  // (but unreachable) hub_mac can also set this same flag, keeping that
  // condition would make this check never trip for that case, and the
  // device would restart every ~2 minutes forever instead of ever
  // reaching the portal.
  const bool espnowPairingPreviouslyFailed =
      espNowMode && storage.getUInt(nhos::kEspNowPairingFailFlagKey, 0) != 0;
  if (espnowPairingPreviouslyFailed) {
    espNowMode = false;
    logBoot("espnow_pairing_previous_timeout falling_back_to_wifi_portal");
  } else if (espNowMode && bootMode.wifiSetupRequested()) {
    // Holding the boot action button must win over the device's
    // persisted ESP-NOW/Hub transport mode, or there is no way back to
    // the WiFi setup portal (and so no way to switch back to
    // Gateway/WiFi mode) once a device has ever been paired with a Hub --
    // bootMode.wifiSetupRequested() used to only be consulted inside the
    // WiFi-mode branch below, which this device never reaches while
    // transport.mode == "espnow".
    espNowMode = false;
    logBoot("boot_action_button_setup_requested_from_espnow falling_back_to_wifi_portal");
  }
  // Before WiFi.mode(): the heap is still in one piece, and EspNowPairing
  // needs ~34 KB of it contiguous.
  // On failure the device boots in WiFi mode: saved WiFi if it has one, the
  // setup portal otherwise -- reachable either way.
  if (espNowMode && !allocateEspNowRuntime()) {
    espNowMode = false;
    logBoot("espnow_alloc_failed falling_back_to_wifi", nhos::LogLevel::Error);
  }
  if (espNowMode) {
    // ESP-NOW doesn't join a WiFi AP at all -- just needs the radio
    // driver initialized (see EspNowPairing.h for why the channel itself
    // isn't fixed here). FindMe/UDP streaming/heartbeat are meaningless
    // in this mode and are skipped entirely, not adapted.
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    logBoot("boot_stage=wifi_skipped transport=espnow");
    if (!espNowPairing->begin(storage, deviceConfig, control, uid)) {
      logBoot("espnow_pairing_begin_failed", nhos::LogLevel::Error);
    }
    espNowPairing->setArbiter(airtime);
    espNowPairing->setOtaReceiver(espNowOtaReceiver);
    espNowPairing->setTimeResponseHandler(&onEspNowTimeResponse, nullptr);
    espNowPairing->setLifetimeStats(&lifetime);
    deviceClock.setEspNowMode(true);
    deviceClock.attachHub(espNowPairing, airtime);
    espNowOtaReceiver->setArbiter(airtime);
    espNowOtaReceiver->setStorage(&storage);
    espNowTransport->setArbiter(airtime);
    airtime->registerClaimant(nhos::AirtimeClass::OtaRelay, &otaRelayNeedsAirtime, nullptr);
    airtime->registerClaimant(nhos::AirtimeClass::CommandResponse, &commandResponseNeedsAirtime, nullptr);
    esp_now_register_recv_cb(onEspNowRecv);
    esp_now_register_send_cb(onEspNowSent);
    espNowTransport->attach(*espNowPairing);
    scanner.setScanGapHook(&espNowScanGap);
    activeTransport = espNowTransport;
    logBoot("boot_stage=espnow_pairing_ready");
  } else {
    wifiConnected = wifi.begin(storage, deviceConfig,
                                espnowPairingPreviouslyFailed || bootMode.wifiSetupRequested());
    if (wifiConnected) {
      bootMode.markWifiConnected();
    }
    logBoot(String("boot_stage=wifi_ready connected=") + (wifiConnected ? "true" : "false") +
            " setup_active=" + (wifi.setupActive() ? "true" : "false"));
    if (wifiConnected) {
      deviceClock.beginSntp();
    }
    findme.begin(storage, wifi, uid);
    logBoot("findme_started");
    // One bind only — see comment on udpTransport above.
    udpTransport.begin();
    udpTransport.attach(findme);
    activeTransport = &udpTransport;
    // Time from the Gateway first (shared by every device behind it), NTP
    // as the fallback -- see ClockCore::submit()'s priority note.
    deviceClock.attachGateway(&linkedTransport);
    logBoot(String("udp_stream_started port=") + String(nhos::kUdpStreamPort));
  }
  // Every sender goes through linkedTransport from here on.
  linkedTransport.attach(activeTransport, &usbLink);
  activeTransport = &linkedTransport;
  ota.begin(storage);
  logBoot("boot_stage=ota_ready");
  serviceAutoOta(wifiConnected);
  control.begin(wifi, scanner, storage, bootMode, ota, findme, power, batteryGauge,
                powerState, imu, magnetometer, leds, deviceConfig, calibration,
                displayManager, externalLeds);
  control.setFaultRecorder(&faults);
  control.setLifetimeStats(&lifetime);
  control.setScheduler(&scheduler);
  procFs.attach(scheduler, faults, scanner, bootMode, powerState, wifi, findme, deviceConfig);
  control.setProcFs(&procFs);
  // Null on a WiFi/UDP device: the airtime arbiter only schedules ESP-NOW.
  control.setArbiter(airtime);
  // Heavy UDP commands wait for the gap after a scan only while scans will
  // actually happen (HeavyCommandPacing, ReplyPacing.h).
  control.setScanGate(&streamingGateOk);
  usbLink.begin(control, deviceClock, power, espNowMode ? "espnow" : "wifi_udp");
  // Wired, the radio is off (PROTOCOL.md 9): tell the relay it was attached
  // to that the cable's host has it now, close the sockets, then drop Wi-Fi.
  // Unplugged: back on Wi-Fi, sockets open again, and FindMe searches at once
  // rather than streaming to the relay it had before the cable (the LED shows
  // the blue search breathe, not orange send failures, until a relay offers).
  // ESP-NOW boots just go quiet (taskEspNow).
  usbLink.setHooks(
      [](const String& relayId) {
        if (espNowMode) {
          return;
        }
        findme.announceWired(relayId);
        closeNetworkSockets();
        wifi.enterWired();
      },
      []() {
        if (espNowMode) {
          return;
        }
        wifi.leaveWired();
        if (!runtimeServicesSuspended) {
          reopenNetworkSockets();
        }
        findme.detach();
      });
  control.setUsbLink(&usbLink);
  procFs.setArbiter(airtime);
  control.setServiceManager(&services);
  procFs.setServiceManager(&services);
  procFs.setStorage(&storage);
  control.setClock(&deviceClock);
  control.setPowerGovernor(&powerGovernor);
  control.setVrefManager(&vref);
  control.setRangeCompensator(&range);
  procFs.setPowerGovernor(&powerGovernor);
  control.setAppManager(&apps, &appRegistry, &appGovernor);
  procFs.setAppManager(&apps);
  procFs.setAppRegistry(&appRegistry);
  procFs.setClock(&deviceClock);
  procFs.setLifetimeStats(&lifetime);
  if (espNowMode) {
    // Route check_update/apply_update through the Hub-relayed OTA path --
    // a Direct-mode device has no WiFi, so OtaManager's HTTP fetch can
    // only fail. See ControlServer::setEspNowOtaReceiver().
    control.setEspNowOtaReceiver(espNowOtaReceiver);
  }
  // Developer option: app log() lines become events while it is on.
  apps.setDevMode(deviceConfig.data().devMode);
  logBoot(String("boot_stage=control_ready port=") + String(nhos::kControlPort));

  logBoot(String("runtime_ready protocol=") + nhos::kProtocolName + " firmware=" + nhos::kFirmwareVersion +
          " mode=" + bootMode.modeName());
  // Only now: setup() deliberately blocks for seconds at a time
  // (sampleWifiSetupButtonWindow's 3s window, serviceAutoOta's HTTP
  // download), and the 5s task WDT would fire straight through those.
  // Until this call the loopTask is watched by nothing at all -- it runs on
  // CPU1 and the Arduino core only subscribes CPU0's idle task, so any hang
  // inside loop() used to wedge the device silently and forever.
  nhos::watchdogArm();
  logBoot(String("boot_stage=loop_wdt_armed timeout_s=") + String(CONFIG_ESP_TASK_WDT_TIMEOUT_S));
  bootMode.markBootOk();
  logBoot("boot_ok_marked");
  // SafeMaintenance means earlier boots already failed repeatedly, so this
  // one is not evidence the image is good -- leave it on probation and let
  // the bootloader revert on the next reset. criticalError likewise (an
  // invalid pin map means the device never really came up).
  if (bootMode.otaPendingVerify()) {
    if (bootMode.mode() != nhos::RunMode::SafeMaintenance && !criticalError) {
      if (bootMode.confirmFirmwareValid()) {
        lifetime.noteOtaConfirmed();
        logBoot("ota_image_confirmed");
      } else {
        logBoot("ota_image_confirm_failed", nhos::LogLevel::Error);
      }
    } else {
      logBoot(String("ota_image_left_pending mode=") + bootMode.modeName() +
              " critical_error=" + (criticalError ? "true" : "false"));
    }
  }
  apps.begin(&storage);
  appGovernor.begin(&apps);
  nhos::AppDeviceControl::begin(&deviceConfig, &scanner, &imu, &magnetometer,
                                &syncMagnetometerNow);
  {
    const uint16_t cellCount =
        scanner.health().pointCount != 0 ? scanner.health().pointCount : nhos::kMaxSensors;
    appRegistry.begin(storage, apps, cellCount, &appGovernor);
    appRegistry.restore();
    logBoot(String("boot_stage=packages_ready ") + appRegistry.statusJson());
  }
  logBoot(String("boot_stage=apps_ready ") + apps.statusJson());
  registerServices();
  logBoot(String("boot_stage=services_ready ") + services.statusJson());
  registerRuntimeTasks();
  logBoot(String("boot_stage=scheduler_ready ") + scheduler.statusJson());
  // What setup() left for everything that allocates later -- WiFi's large
  // buffers in particular -- on a board with no PSRAM. The same figures as
  // memory_status, but readable over USB without a network.
  logBoot(String("boot_heap free=") + ESP.getFreeHeap() + " largest=" + ESP.getMaxAllocHeap() +
          " min=" + ESP.getMinFreeHeap());
  updateLedState();
}

void loop() {
  scheduler.tick();

  if (bootMode.rebootRequested()) {
    delay(100);
    ESP.restart();
  }
  // Unchanged idle heuristic: hand the CPU to the WiFi stack and background
  // tasks whenever the next scan is not imminent.
  if (!scanner.active() || !scanner.hasLayout() ||
      static_cast<int32_t>(scanner.nextScanDueUs() - micros()) > 2000) {
    yield();
  }
}
