import unittest
from pathlib import Path

import sys as _sys
_sys.path.insert(0, str(__import__('pathlib').Path(__file__).resolve().parent))
from _control_source import command_names, control_source, flagged, handler_body  # noqa: E402
import sys as _fsys
_fsys.path.insert(0, str(__import__('pathlib').Path(__file__).resolve().parent))
from _firmware import CORE_ROOT, firmware_file, firmware_sources, read_firmware  # noqa: E402


REPO_ROOT = Path(__file__).resolve().parents[1]
FIRMWARE_ROOT = REPO_ROOT / "firmware" / "newhorizons_os"


def read(name: str) -> str:
    return read_firmware(name)


class AirtimeArbiterTests(unittest.TestCase):
    def test_arbiter_is_the_only_caller_of_esp_now_send(self):
        offenders = []
        for path in firmware_sources(".cpp"):
            if path.name == "AirtimeArbiter.cpp":
                continue
            for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                stripped = line.strip()
                if stripped.startswith("//"):
                    continue
                if "esp_now_send(" in stripped:
                    offenders.append("{}:{}".format(path.name, number))
        self.assertEqual(offenders, [], "esp_now_send() must go through AirtimeArbiter::send()")

    def test_there_is_no_api_to_send_a_burst_unpaced(self):
        header = read("AirtimeArbiter.h")

        # The whole point: a fragment array can only be handed over to be
        # paced, never blasted out immediately.
        self.assertIn("beginPacedBurst", header)
        self.assertNotIn("sendBurstNow", header)
        self.assertNotIn("sendAll", header)

    def test_ota_hub_request_no_longer_loops_over_send(self):
        impl = read("EspNowOtaReceiver.cpp")

        request = impl[impl.index("void EspNowOtaReceiver::sendHubRequest") : impl.index("void EspNowOtaReceiver::sendManifestRequest")]
        self.assertIn("beginPacedBurstFromBytes", request)
        self.assertNotIn("for (uint8_t i = 0; i < count; ++i)", request)

    def test_streaming_gate_uses_the_priority_table(self):
        sketch = read("newhorizons_os.ino")

        gate = sketch[sketch.index("bool streamingGateOk()") : sketch.index("void scanAndStreamIfDue()")]
        self.assertIn("airtime->canClaim(nhos::AirtimeClass::SensorStream)", gate)
        # The two hand-written exclusions it replaced must be gone.
        self.assertNotIn("espNowOtaReceiver->isRelaying()", gate)
        self.assertNotIn("espNowPairing->hasPendingCommandWork()", gate)

    def test_claimants_are_polled_so_a_claim_cannot_leak(self):
        impl = read("AirtimeArbiter.cpp")

        self.assertIn("claimant.fn(claimant.ctx)", impl)
        self.assertNotIn("tryClaim", impl)
        self.assertNotIn("release(", impl)


class ServiceManagerTests(unittest.TestCase):
    def test_backoff_is_bounded_and_gives_up(self):
        impl = read("ServiceManager.cpp")
        header = read("ServiceManager.h")

        self.assertIn("kMaxBackoffMs = 300000", header)
        self.assertIn("kMaxAttempts = 5", header)
        self.assertIn("service.state = ServiceState::Failed", impl)

    def test_non_restartable_services_are_never_retried(self):
        impl = read("ServiceManager.cpp")

        retry = impl[impl.index("void ServiceManager::scheduleRetry") : impl.index("void ServiceManager::attemptRestart")]
        self.assertIn("if (service.start == nullptr)", retry)

    def test_operator_restart_clears_the_failed_verdict(self):
        impl = read("ServiceManager.cpp")

        restart = impl[impl.index("bool ServiceManager::restart") : impl.index("const char* ServiceManager::stateName")]
        self.assertIn("service.attempts = 0", restart)

    def test_disabled_imu_is_healthy_not_broken(self):
        sketch = read("newhorizons_os.ino")

        probe = sketch[sketch.index("bool imuHealthy(void*)") : sketch.index("bool imuStart(void*)")]
        self.assertIn("!deviceConfig.data().imuEnabled || imu.initialized()", probe)


class LoggingTests(unittest.TestCase):
    def test_ring_is_filled_even_when_flash_logging_is_off(self):
        impl = read("Storage.cpp")

        tagged = impl[impl.index("void Storage::logTagged") : impl.index("const Storage::TagLevel* Storage::tagOverride")]
        self.assertLess(tagged.index("pushRing("), tagged.index("!logEnabled_"))

    def test_the_global_level_does_not_filter_the_ring(self):
        # The global level ("error" by default) spares the flash. Applying it
        # to the RAM ring too left dmesg with only the pre-config line.
        impl = read("Storage.cpp")
        header = read("Storage.h")
        tagged = impl[impl.index("void Storage::logTagged") : impl.index("const Storage::TagLevel* Storage::tagOverride")]
        self.assertIn("if (ringAllows(tag, level)) {", tagged)
        self.assertLess(tagged.index("pushRing("), tagged.index("tagAllows(tag, level)"))
        ring = impl[impl.index("bool Storage::ringAllows") :]
        ring = ring[: ring.index("\n}\n")]
        self.assertIn("kRingDefaultLevel", ring)
        self.assertNotIn("logLevel_", ring)
        self.assertIn("kRingDefaultLevel = LogLevel::Info", header)

    def test_the_reported_level_is_the_one_that_applies(self):
        impl = read("Storage.cpp")
        configure = impl[impl.index("void Storage::configureLog") : impl.index("String Storage::logStatusJson")]
        self.assertIn("logLevelName_ = logLevelName(logLevel_);", configure)

    def test_untagged_logging_still_works(self):
        impl = read("Storage.cpp")

        self.assertIn('logTagged("sys", line, level)', impl)

    def test_nothing_reaches_flash_before_the_configured_level_applies(self):
        # storage_ready used to be logged before configureLog(), at Storage's
        # own default of Info, so a device at "error" wrote that one line on
        # every boot and nothing else.
        sketch = read("newhorizons_os.ino")
        setup = sketch[sketch.index("void setup() {") :]
        self.assertLess(setup.index("storage.configureLog("), setup.index("logBoot("))
        self.assertIn("LogLevel logLevel_ = LogLevel::Error;", read("Storage.h"))

    def test_boot_failures_are_logged_at_error(self):
        # Every logBoot() was Info, so the default "error" flash log could
        # never hold a crash, a rollback or a failed OTA.
        sketch = read("newhorizons_os.ino")
        self.assertIn("void logBoot(const String& message, nhos::LogLevel level", sketch)
        self.assertIn("storage.logLine(String(millis()) + \" \" + message, level);", sketch)
        for marker in (
            '"previous_boot_crashed "',
            '"ota_rolled_back_from="',
            '"auto_ota_apply_failed status="',
            '"espnow_pairing_begin_failed"',
            '"ota_image_confirm_failed"',
        ):
            call = sketch[sketch.index(marker) :]
            call = call[: call.index(";")]
            self.assertIn("nhos::LogLevel::Error", call, marker)

    def test_espnow_ota_failures_reach_the_flash_log(self):
        receiver = read("EspNowOtaReceiver.cpp")
        for reason in ("update_begin_failed", "update_end_failed", "sha256_mismatch"):
            self.assertIn('logFailure("{}", LogLevel::Error);'.format(reason), receiver)
        abort = receiver[receiver.index("void EspNowOtaReceiver::abortRelay") :]
        abort = abort[: abort.index("\n}\n")]
        self.assertIn("logFailure(reason, LogLevel::Error);", abort)
        self.assertIn("espNowOtaReceiver->setStorage(&storage);", read("newhorizons_os.ino"))

    def test_file_list_paths_can_be_read_back(self):
        # SPIFFS is flat: File::name() reports "x.nha" for /files/apps/x.nha,
        # and a file_read_* for that bare name failed (the red LED on a
        # Download of an app package).
        impl = read("Storage.cpp")
        listing = impl[impl.index("String Storage::listFiles") : impl.index("String Storage::storageStatusJson")]
        self.assertIn("file.path()", listing)
        self.assertIn('const String prefix = dirPath + "/";', listing)
        self.assertNotIn("file.name()", listing)


class ClockTests(unittest.TestCase):
    def test_a_garbage_push_cannot_destroy_a_good_clock(self):
        impl = read("ClockCore.cpp")

        submit = impl[impl.index("ClockSubmitResult ClockCore::submit") :]
        # Validity is checked before anything about the clock changes.
        self.assertLess(submit.index("kClockMinValidEpochUs"), submit.index("baseOffsetUs_ ="))
        self.assertIn("return ClockSubmitResult::Rejected", submit)

    def test_drift_is_measured_before_the_clock_is_adjusted(self):
        impl = read("ClockCore.cpp")

        submit = impl[impl.index("ClockSubmitResult ClockCore::submit") :]
        self.assertLess(submit.index("const int64_t delta"), submit.index("baseOffsetUs_ ="))
        self.assertIn("lastAdjustUs_ = synced_ ? delta : 0", submit)

    def test_packets_never_read_the_system_clock(self):
        sketch = read("newhorizons_os.ino")

        # Stamped from ClockService's slewed timeline at the scan instant;
        # gettimeofday() would both step and lag by the build time.
        self.assertIn("deviceClock.epochMsAt(frame.timestampUs)", sketch)
        self.assertNotIn("gettimeofday", sketch)
        self.assertNotIn("gettimeofday", read("ClockService.cpp"))

    def test_sntp_feeds_the_clock_instead_of_stepping_it(self):
        sources = read("ClockSources.cpp")

        hook = sources[sources.index('extern "C" void sntp_sync_time') :]
        hook = hook[: hook.index("\n}\n")]
        self.assertNotIn("settimeofday", hook)
        self.assertIn("sntp_set_sync_status(SNTP_SYNC_STATUS_COMPLETED)", hook)

    def test_set_time_still_works_on_every_transport(self):
        control = control_source()

        self.assertIn("set_time", command_names())
        self.assertIn("clock_sync", command_names())

    def test_espnow_time_uses_its_own_messages(self):
        wire = read("EspNowTimeWire.h")
        pairing = read("EspNowPairing.cpp")

        # A dedicated, measured exchange -- not a relayed command (whose
        # latency cannot be measured and which pauses the Hub's relay).
        self.assertIn('#include "TimeWireConstants.h"', wire)
        constants = read("TimeWireConstants.h")
        self.assertIn("kEspNowTimeReqMagic = 0xE8", constants)
        self.assertIn("kEspNowTimeRespMagic = 0xE9", constants)
        self.assertNotIn("kEspNowFragTypeTime", read("EspNowFrame.h"))
        # HELLO/PAIRED/POLL stay one byte: old devices match them on len == 1.
        self.assertIn("len == 1 && data[0] == kEspNowPairedMagic", pairing)
        self.assertIn("len == 1 && data[0] == kEspNowPollMagic", pairing)
        # t4 is stamped the moment the reply arrives.
        handler = pairing[pairing.index("data[0] == kEspNowTimeRespMagic") :]
        self.assertLess(handler.index("esp_timer_get_time()"), handler.index("timeHandler_("))

    def test_time_requests_go_through_the_arbiter(self):
        sources = read("ClockSources.cpp")

        self.assertIn("arbiter_->send(AirtimeClass::Pairing", sources)
        self.assertIn("arbiter_->canClaim(AirtimeClass::Pairing)", sources)

    def test_gateway_time_replies_are_taken_off_the_udp_socket(self):
        control = control_source()
        sketch = read("newhorizons_os.ino")

        handler = control[control.index("void ControlServer::serviceUdpCommand") :]
        handler = handler[: handler.index("buf[0] != '{'")]
        # t4 is stamped before the read, and the reply never reaches the
        # JSON command parser.
        self.assertLess(handler.index("esp_timer_get_time()"), handler.index("udp.read("))
        self.assertIn("kEspNowTimeRespMagic", handler)
        self.assertIn("onGatewayTimeResponse", handler)
        # Through linkedTransport: the USB link's host answers while it holds the device.
        self.assertIn("deviceClock.attachGateway(&linkedTransport)", sketch)

    def test_gateway_outranks_ntp(self):
        core = read("ClockCore.cpp")

        priority = core[core.index("uint8_t ClockCore::priority") :]
        priority = priority[: priority.index("\n}\n")]
        self.assertLess(priority.index("TimeSource::Gateway: return 4"), priority.index("TimeSource::Sntp"))

    def test_automatic_retries_keep_the_back_off(self):
        sketch = read("newhorizons_os.ino")

        start = sketch[sketch.index("bool clockStart(void*)") :]
        self.assertIn("requestSync(false)", start[:300])

    def test_clock_sync_returns_without_waiting(self):
        control = control_source()

        handler = handler_body("clock_sync")
        self.assertIn("requestSync()", handler)
        self.assertNotIn("delay(", handler)
        self.assertNotIn("while", handler)

    def test_clock_config_keys_map_to_set_clock_config(self):
        registry = read("ConfigRegistry.cpp")
        control = control_source()

        handler = handler_body("set_clock_config")
        for key, argument in (
            ("clock.ntp_server", "ntp_server"),
            ("clock.ntp_interval_s", "ntp_interval_s"),
            ("clock.sync_interval_s", "sync_interval_s"),
        ):
            self.assertIn(f'{{"{key}", ', registry)
            self.assertIn(f'"set_clock_config", "{argument}"', registry)
            self.assertIn(f'if (path == "{key}")', registry)
            self.assertIn(f'"{argument}"', handler[:2000])


class CalibrationFitReportingTests(unittest.TestCase):
    def test_one_broken_sensor_no_longer_blocks_the_profile(self):
        impl = read("Calibration.cpp")

        refresh = impl[impl.index("void Calibration::refreshSavedStateCache") :]
        self.assertIn("fits_.fitted > 0", refresh[:1200])
        commit = impl[impl.index("bool Calibration::sessionCommit") :]
        self.assertIn("draftFits.fitted == 0", commit[:1500])
        self.assertIn('"calibration_incomplete"', commit[:1500])

    def test_fit_and_status_share_one_point_selection(self):
        impl = read("Calibration.cpp")

        fit_all = impl[impl.index("void Calibration::fitAll") : impl.index("size_t Calibration::adcIndexForSensor")]
        summary = impl[impl.index("String Calibration::fitSummaryJson") : impl.index("String Calibration::fitSettingsJson")]
        self.assertIn("calibration_curve::classifyPoint", fit_all)
        self.assertIn("calibration_curve::classifyPoint", summary)

    def test_point_statuses_ride_the_draft_only(self):
        impl = read("Calibration.cpp")

        # Draft: what the workbench marks red from. Saved: counts only, to
        # keep every status reply small.
        self.assertIn("fitSummaryJson(draftFits, draftTare_, draftLevels_, draftUnit_, true)", impl)
        self.assertIn("fitSummaryJson(fits_, tare_, levels_, unit_, false)", impl)


class PowerGovernorTests(unittest.TestCase):
    def test_clock_is_never_lowered_while_scanning(self):
        impl = read("PowerGovernor.cpp")

        target = impl[impl.index("uint32_t PowerGovernor::targetMhz") : impl.index("void PowerGovernor::applyMhz")]
        self.assertIn("if (scannerActive) {", target)
        self.assertIn("return kFullMhz;", target)

    def test_default_profile_preserves_existing_behaviour(self):
        header = read("PowerGovernor.h")
        self.assertIn("PowerProfile profile_ = PowerProfile::Performance;", header)

    def test_governor_owns_every_frequency_change(self):
        sketch = read("newhorizons_os.ino")
        self.assertNotIn("setCpuFrequencyMhz(", sketch)


class ConfigRegistryTests(unittest.TestCase):
    def test_writes_reuse_the_existing_validated_handlers(self):
        control = control_source()

        setter = handler_body("config_set")
        self.assertIn("entry->command", setter)
        self.assertIn("return processCommand(synthesized);", setter)
        # Recursion must be provably depth-1.
        self.assertIn('strncmp(entry->command, "config_", 7)', setter)

    def test_every_entry_names_a_real_command(self):
        registry = read("ConfigRegistry.cpp")
        control = control_source()

        import re

        commands = set(re.findall(r'ConfigType::\w+, "(\w+)"', registry))
        self.assertGreater(len(commands), 5)
        for command in commands:
            self.assertIn(command, command_names(), command)

    def test_schema_hash_tracks_shape_not_values(self):
        registry = read("ConfigRegistry.cpp")

        hasher = registry[registry.index("uint32_t ConfigRegistry::schemaHash") :]
        self.assertIn("kEntries[i].path", hasher)
        self.assertIn("kEntries[i].argument", hasher)


class SchedulerMetricTests(unittest.TestCase):
    def test_no_second_deadline_alarm_competing_with_scan_health(self):
        """Regression: found on hardware.

        The tick budget was the scan interval, so a tick that performed a scan
        legitimately consumed most of it -- 4083 of 4085 ticks were counted as
        "overruns" while ScanHealth::overrunFrames, the real deadline
        authority, read 0. Load is now reported as busy_permille and
        attributed per task; the alarm is gone.
        """
        header = read("Scheduler.h")
        impl = read("Scheduler.cpp")
        sketch = read("newhorizons_os.ino")

        for banned in ("tickOverruns", "tickBudgetUs", "setTickBudgetUs"):
            self.assertNotIn(banned, header, banned)
            self.assertNotIn(banned, impl, banned)
        self.assertNotIn("setTickBudgetUs", sketch)
        self.assertIn("busyPermille", header)
        self.assertIn("busy_permille", impl)


class ConfigSetHardwareRegressionTests(unittest.TestCase):
    def test_numbers_and_bools_are_not_sent_quoted(self):
        """Regression: found on hardware.

        Every value used to be emitted as a JSON string. The handlers'
        extractors take the raw text up to the next delimiter and strtol() it,
        so a quoted "30" failed to parse, silently fell back to the argument's
        compile-time default, and config_set still reported success.
        """
        registry = read("ConfigRegistry.cpp")

        encode = registry[registry.index("bool ConfigRegistry::encodeValue") : registry.index("uint32_t ConfigRegistry::schemaHash")]
        self.assertIn('out = "true"', encode)
        self.assertIn('out = "false"', encode)
        self.assertIn("out = String(parsed);", encode)
        # Only text and enum get quoted.
        self.assertIn("case ConfigType::Enum:", encode)
        self.assertIn("expected_int", encode)
        self.assertIn("out_of_range:", encode)

    def test_a_single_field_write_preserves_its_siblings(self):
        """Regression: found on hardware.

        set_* handlers default an argument they did not receive to its
        compile-time default, not to its current value. Writing
        scan.target_fps alone would therefore also snap settle_us and
        send_every_n_frames back to defaults.
        """
        control = control_source()

        setter = handler_body("config_set")
        self.assertIn("ConfigRegistry::entries()", setter)
        self.assertIn("strcmp(sibling.command, entry->command)", setter)
        self.assertIn("ConfigRegistry::readValue(String(sibling.path)", setter)

    def test_an_unparseable_value_is_rejected_not_defaulted(self):
        control = control_source()

        setter = handler_body("config_set")
        self.assertIn("ConfigRegistry::encodeValue(*entry, value, encoded, encodeError)", setter)
        self.assertIn("value_rejected:", setter)
        self.assertLess(setter.index("encodeValue"), setter.index("processCommand(synthesized)"))


class AppOutputArbitrationTests(unittest.TestCase):
    """v1.7.0: the status LED is composed like the OLED and the strip."""

    def test_the_led_op_no_longer_writes_the_pixel(self):
        # Until v1.7.0 it went straight to LedController::setStatus and the LED
        # task painted the system pattern back within 10ms.
        flow = read("AppVm.cpp") + read("VmCore.cpp")
        sketch = read("newhorizons_os.ino")
        self.assertNotIn("host->setLed", flow)
        self.assertNotIn("applyAppLed", sketch)
        self.assertNotIn("setLedSink", sketch)
        self.assertNotIn("setLed(", read("App.h"))

    def test_the_first_running_app_holds_the_led(self):
        impl = read("AppManager.cpp")
        body = impl[impl.index("bool AppManager::statusLed") : impl.index("bool AppManager::displayLine")]
        self.assertIn("!active(app)", body)
        self.assertIn("kAppCapDriveLed) == 0", body)
        self.assertIn("if (winner == nullptr) {", body)

    def test_apps_only_replace_a_healthy_online_pattern(self):
        impl = read("LedController.cpp")
        rule = impl[impl.index("bool LedController::appMayOverride") : impl.index("const char* LedController::signalName")]
        allowed = {"Online", "ChargingOrMissing", "ChargeDone", "UsbOnline"}
        import re
        self.assertEqual(set(re.findall(r"case LedSignal::(\w+):", rule)), allowed)
        service = impl[impl.index("void LedController::service") : impl.index("void LedController::setSignal")]
        # Boot hold and every event (command acks, OTA result) always show.
        self.assertEqual(service.count("baseShown = false;"), 3)
        self.assertIn("appShown_ = appHeld_ && baseShown && appMayOverride(active);", service)

    def test_the_overlay_is_restated_every_led_pass(self):
        sketch = read("newhorizons_os.ino")
        led = sketch[sketch.index("void updateLedState()") : sketch.index("void taskDisplay()")]
        self.assertIn("leds.setAppOverlay(held,", led)
        self.assertLess(led.index("leds.setAppOverlay"), led.index("leds.service(nowMs)"))

    def test_polled_reads_do_not_flash_the_led(self):
        # A ~660ms received+success flash per poll kept the LED flashing, and
        # a flash outranks an app's colour, so the preview hid what it showed.
        control = control_source()
        rule = control[control.index("bool acknowledgesOnLed") : control.index("}  // namespace")]
        self.assertIn("if (quiet) {\n    return false;", rule)
        # Quiet regardless, for callers from before the flag: the table's
        # kCmdQuietLed, set on exactly the polled reads.
        self.assertIn("(spec->flags & kCmdQuietLed) == 0", rule)
        self.assertEqual(flagged("kCmdQuietLed"), {"app_view", "app_events", "thread_list", "sysmon", "wifi_scan"})
        # All four transports (TCP, UDP, ESP-NOW, USB) read the flag from the
        # command itself, and gate both flashes on it.
        self.assertEqual(control.count('extractBool(request, "quiet", false)'), 2)
        self.assertEqual(control.count('extractBool(payloadStr, "quiet", false)'), 2)
        self.assertEqual(control.count("if (leds_ && ackLed) {"), 8)
        self.assertEqual(control.count("if (leds_) {\n    leds_->showEvent(LedSignal::CommandReceived);"), 0)

    def test_app_view_is_read_only_and_advertised(self):
        control = control_source()
        handler = handler_body("app_view")
        self.assertNotIn("maintenance", handler)
        self.assertIn('\\"app_view\\":', control)
        view = control[control.index("String ControlServer::appViewJson") : control.index("String ControlServer::indicatorsStatusJson")]
        # Rows are formatted by the same functions the panel uses.
        self.assertIn("formatOledTextLine(", view)
        self.assertIn("oledBarGeometry(", view)
        self.assertIn("appendDisplayContenders(", view)
        # v2.1.0: apps by package id, with their load, in the same poll.
        self.assertIn('{\\"app\\":\\"', view)
        self.assertIn("apps_->loadJson()", view)
        self.assertIn("appOverlayShown()", view)


class GatewayAttachTests(unittest.TestCase):
    """v1.7.5: several Gateways on one LAN, and the first frames to a new one."""

    def test_one_gateway_per_discovery_round(self):
        # Every offer in the read window used to be taken, so a device moved
        # from the first Gateway to answer to the second 80ms later.
        findme = read("FindMeClient.cpp")
        read_offers = findme[findme.index("void FindMeClient::readOffers") : findme.index("void FindMeClient::acceptOffer")]
        # v1.20.0: priority no longer steals an ATTACHED device: only a
        # transfer or the current relay refreshing is taken at once
        # (FindMeOfferPolicy, tests_native/test_findme_offer_policy.cpp).
        self.assertIn("if (transferring || sameGateway) {", read_offers)
        self.assertIn("offerPolicy_.shouldAccept(attached, false, false, true)", read_offers)
        self.assertIn("offerPolicy_.onAccepted();", read_offers)
        # Relay ownership: while choosing, the round's offers are collected and
        # the best one (priority, upstream, RTT, load) is taken when the read
        # window closes (FindMeOfferSelect, test_findme_offer_select.cpp);
        # offers below version 2 (the retired Python Gateway) are ignored.
        self.assertIn("findMeOfferBetter(rank, candidateRank_)", read_offers)
        self.assertIn("offer.version < kFindMeMinOfferVersion", read_offers)
        self.assertIn("(millis() - lastDiscoverMs_) <= kOfferReadWindowMs", read_offers)
        # Each round (search or lease renewal) starts the policy's round and
        # drops the previous round's candidate.
        send = findme[findme.index("void FindMeClient::sendDiscover") : findme.index("bool FindMeClient::sendDiscoverTo")]
        self.assertIn("offerPolicy_.startRound(attached, transferring);", send)
        self.assertIn("hasCandidate_ = false;", send)

    def test_discover_names_the_current_relay_and_its_priority(self):
        findme = read("FindMeClient.cpp")
        send = findme[findme.index("void FindMeClient::sendDiscover") : findme.index("bool FindMeClient::sendDiscoverTo")]
        # Lease renewals and beacons name it; searching (relay lost, transfer,
        # not attached) does not: others must offer then
        # (FindMeOfferPolicy::startRound, test_findme_offer_policy.cpp).
        self.assertIn("encodeDiscoverJson(!searching)", send)
        # A renewal is unicast only; search rounds and beacons also broadcast.
        self.assertIn("if (plan.kind != FindMeRoundKind::Renew) {", send)
        # While attached the state stays "attached" (relays read it).
        self.assertIn("if (searching) {", send)

    def test_attachment_is_a_lease(self):
        # Before, acceptOffer cleared the schedule: an attached device never
        # sent another discover and never noticed its relay was gone.
        findme = read("FindMeClient.cpp")
        accept = findme[findme.index("void FindMeClient::acceptOffer") : findme.index("bool FindMeClient::transferActive")]
        self.assertIn("nextDiscoverMs_ = lastSuccessMs_ + offerPolicy_.leaseIntervalMs();", accept)
        self.assertNotIn("nextDiscoverMs_ = 0;", accept)
        config = read("Config.h")
        self.assertIn("kFindMeLeaseIntervalMs = 5000", config)
        self.assertIn("kFindMeBeaconEveryN = 3", config)
        # The switch command's sender gets the transfer discovers unicast.
        system = read("ControlCommandsSystem.cpp")
        self.assertIn("ctx.sender);", system)
        # Probe answers are throttled per asking address.
        self.assertIn("ProbeSlot probeSlots_[kProbeSlots];", read("FindMeClient.h"))
        encode = findme[findme.index("String FindMeClient::encodeDiscoverJson") :]
        self.assertIn('\\"current_priority\\":', encode)

    def test_a_new_attachment_is_counted(self):
        findme = read("FindMeClient.cpp")
        accept = findme[findme.index("void FindMeClient::acceptOffer") : findme.index("bool FindMeClient::transferActive")]
        self.assertLess(accept.index("if (!isSameGateway) {"), accept.index("++attachGeneration_;"))
        service = findme[findme.index("void FindMeClient::service") : findme.index("void FindMeClient::service") + 400]
        self.assertIn("++attachGeneration_;", service)

    def test_udp_failures_right_after_attaching_are_not_a_scan_warning(self):
        sketch = read("newhorizons_os.ino")
        led = sketch[sketch.index("void updateLedState()") : sketch.index("void taskDisplay()")]
        self.assertIn("findme.attachGeneration()", led)
        # The rule itself (grace for lost frames, none for overruns) is
        # StreamStall.h, tested in tests_native/test_stream_stall.cpp.
        self.assertIn(
            "streamWarning.update(health.lostFrames, health.overrunFrames, transportAttached, attachSettling, nowMs)", led)
        self.assertIn("kAttachSettleMs = 2000", sketch)


class AppFrameworkTests(unittest.TestCase):
    def test_apps_are_opt_in(self):
        # Nothing runs until a package is activated: the run list is filled by
        # the registry and nothing else.
        sketch = read("newhorizons_os.ino")
        self.assertNotIn("apps.add(", sketch)
        registry = read("AppRegistry.cpp")
        bind = registry[registry.index("bool AppRegistry::bind(") : registry.index("void AppRegistry::unbind(")]
        self.assertIn("apps_->add(app, order);", bind)

    def test_budget_overruns_stop_the_app(self):
        impl = read("AppManager.cpp")
        header = read("AppManager.h")

        self.assertIn("kMaxConsecutiveOverruns = 5", header)
        # Killed when it blew an allocation nobody moved; Suspended when the
        # governor had just cut it. See HardwareRegressionTests for why that
        # distinction is not cosmetic.
        self.assertIn("run.consecutiveOverruns >= kMaxConsecutiveOverruns", impl)
        self.assertIn("AppState::Killed", impl)

    def test_a_killed_app_is_not_silently_re_enabled(self):
        impl = read("AppManager.cpp")
        # Only app_revive clears a kill; app_start takes a Stopped app only.
        start = impl[impl.index("AppManager::OpResult AppManager::start") : impl.index("const char* AppManager::opResultCode")]
        self.assertIn("if (app->run.state != AppState::Stopped) {", start)
        self.assertIn("return OpResult::NotStopped;", start)

    def test_capabilities_are_enforced_by_the_host_not_the_app(self):
        impl = read("AppManager.cpp")

        dispatch = impl[impl.index("void AppManager::dispatch") : impl.index("void AppManager::recordEvent")]
        # An app that never declared a capability is not handed the data, even
        # if some other bit subscribed it to the event.
        self.assertIn("kAppCapReadMatrix) == 0", dispatch)
        self.assertIn("delivered.frame = nullptr;", dispatch)
        self.assertIn("kAppCapReadImu) == 0", dispatch)
        self.assertIn("delivered.imuSample = nullptr;", dispatch)

    def test_subscription_and_permission_are_the_same_bit(self):
        impl = read("AppManager.cpp")

        # Two separate lists could disagree; one bit cannot. An app that may
        # not read the matrix is simply never woken for a frame.
        table = impl[impl.index("uint32_t subscriptionBit") : impl.index("}  // namespace")]
        self.assertIn("case AppEventKind::Frame: return kAppCapReadMatrix;", table)
        self.assertIn("case AppEventKind::Imu: return kAppCapReadImu;", table)

    def test_flow_graph_cost_is_checked_before_it_ever_runs(self):
        impl = read("AppVm.cpp")
        load = impl[impl.index("bool AppVm::loadFromJson") : impl.index("void AppVm::unload")]
        # A rejected image must not disturb the one already running: it is
        # verified and costed on a transient copy, BEFORE anything reaches the
        # pool or the machine.
        self.assertLess(load.index("decodeAndVerify("), load.index("pool().allocateMovable"))
        self.assertLess(load.index("withinBudget("), load.index("pool().allocateMovable"))
        self.assertLess(load.index("pool().allocateMovable"), load.index("machine_.bind("))
        self.assertIn("over_budget:", impl)

    def test_images_are_verified_before_they_run(self):
        # The VM may loop (a time slice bounds it), but nothing reaches the
        # interpreter without passing the verifier: jumps, stack depth, arena
        # indices, capabilities.
        core = read("VmCore.cpp")
        verify = core[core.index("bool vmVerify(") : core.index("// --- machine")]
        for reason in ("bad_jump", "stack_unbalanced_at_end", "arena_out_of_range", "capability_not_declared", "recursion"):
            self.assertIn(reason, verify)
        impl = read("AppVm.cpp")
        self.assertIn("vmVerify(image.get()", impl)

    def test_threshold_has_hysteresis_so_events_do_not_chatter(self):
        impl = read("VmCore.cpp")
        self.assertIn("releaseAt", impl)
        self.assertIn("(latched ? a > releaseAt : a >= K(0))", impl)

    def test_gate_is_costed_at_its_worst_case(self):
        core = read("VmCore.cpp")
        verify = core[core.index("bool vmVerify(") : core.index("// --- machine")]
        # Every instruction is charged as if it runs: a skipped branch costs
        # the same as a taken one, so the bound holds on every frame.
        self.assertIn("estimatedNs += kVmInsnNs;", verify)
        self.assertIn("out.estimatedNs = loopFree ?", verify)

class AppEventModelTests(unittest.TestCase):
    """Apps are their own scheduler entry, not passengers on the scan."""

    def test_apps_have_their_own_task(self):
        sketch = read("newhorizons_os.ino")
        self.assertIn('scheduler.registerTask("apps", &taskApps, false)', sketch)

    def test_the_apps_task_runs_after_the_scan_that_feeds_it(self):
        sketch = read("newhorizons_os.ino")
        # Registration order IS dispatch order, so the wrong order would hand
        # apps the PREVIOUS frame -- with no error, just data one frame stale.
        self.assertLess(sketch.index('registerTask("scan_stream"'),
                        sketch.index('registerTask("apps"'))

    def test_the_frame_is_handed_over_not_dispatched_inline(self):
        sketch = read("newhorizons_os.ino")
        scan = sketch[sketch.index("void scanAndStreamIfDue()") : sketch.index("void sendQueuedPacketIfAny()")]
        self.assertIn("lastFrameReady = true;", scan)
        self.assertNotIn("apps.dispatch(", scan)

    def test_dispatched_frames_carry_their_sequence(self):
        sketch = read("newhorizons_os.ino")
        task = sketch[sketch.index("void taskApps()") : sketch.index("void scanAndStreamIfDue()")]
        # frameSeq is what lets an app's output be lined up against recorded
        # samples afterwards.
        self.assertIn("event.frameSeq = lastFrame.seq;", task)

    def test_a_tick_only_app_does_not_depend_on_scanning(self):
        sketch = read("newhorizons_os.ino")
        task = sketch[sketch.index("void taskApps()") : sketch.index("void scanAndStreamIfDue()")]
        # The tick is emitted outside the lastFrameReady branch.
        self.assertGreater(task.index("AppEventKind::Tick"), task.index("lastFrameReady = false;"))

    def test_apps_are_named_by_package_id(self):
        # v2.1.0: no slots to name. The package id is the app's name, so
        # app_list, app_view and the events all say which app it was.
        vm = read("AppVm.cpp")
        self.assertIn("manifest_.name = packageId_;", vm)
        self.assertNotIn("setIdentity", read("newhorizons_os.ino"))
        self.assertNotIn("kSlotNames", read("newhorizons_os.ino"))

    def test_the_flow_engine_has_per_instance_identity(self):
        header = read("AppVm.h")
        impl = read("AppVm.cpp")
        # A file-static manifest cannot name four coexisting instances, and
        # AppManager::install() rejects the second one by name.
        self.assertNotIn("const AppManifest kManifest", impl)
        self.assertIn("AppManifest manifest_;", header)
        self.assertIn("AppVm(const AppVm&) = delete;", header)

    def test_events_are_attributed_to_the_emitting_slot(self):
        impl = read("AppVm.cpp")
        emit = impl[impl.index("void AppVm::vmEmitEvent") : impl.index("void AppVm::vmEmitValue")]
        # Four slots share this class, so a file-static name would credit every
        # slot's events to the first one.
        self.assertIn("emitEvent(manifest_.name", emit)

class AppBudgetTests(unittest.TestCase):
    """Scanning wins. Apps are what gives way."""

    def test_the_governor_reads_scan_health_not_scheduler_load(self):
        impl = read("AppGovernor.cpp")
        header = read("AppGovernor.h")
        # A tick that performs a scan legitimately consumes most of a frame, so
        # busyPermille would fire constantly; overrunFrames is the authority on
        # missed sampling deadlines.
        self.assertIn("health.overrunFrames", impl)
        self.assertNotIn("busyPermille", impl)
        self.assertIn("NOT Scheduler::busyPermille()", header)

    def test_giving_ground_is_faster_than_taking_it_back(self):
        impl = read("AppGovernor.cpp")
        header = read("AppGovernor.h")
        self.assertIn("allowanceUs_ >> kDecreaseShift", impl)
        self.assertIn("ceilingUs_ / kIncreaseSteps", impl)
        # Multiplicative decrease, additive increase: the asymmetry is what
        # stops the loop oscillating.
        self.assertIn("kIncreaseSteps = 5", header)

    def test_the_floor_is_zero_apps_not_a_degraded_scan(self):
        impl = read("AppGovernor.cpp")
        self.assertIn("apply(reduced > 100 ? reduced : 0, nowMs)", impl)

    def test_suspension_is_not_a_kill(self):
        header = read("AppManager.h")
        impl = read("AppManager.cpp")
        # A suspension that needed an operator to clear it would mean one busy
        # moment takes an app away permanently.
        self.assertIn("Suspended = 4", read("App.h"))
        budget = impl[impl.index("void AppManager::setTotalBudgetUs") : impl.index("void AppManager::reallocate")]
        self.assertIn("AppState::Suspended", budget)
        self.assertIn('recordEvent(app->manifest().name, "resumed"', budget)

    def test_a_resumption_does_not_flap(self):
        impl = read("AppGovernor.cpp")
        header = read("AppGovernor.h")
        self.assertIn("kMinSuspendMs", impl)
        self.assertIn("kMinSuspendMs = 5000", header)

    def test_allocation_is_divided_among_what_is_actually_running(self):
        impl = read("AppManager.cpp")
        realloc = impl[impl.index("void AppManager::reallocate") : impl.index("void AppManager::settle")]
        self.assertIn("AppShare::base(totalBudgetUs_, running)", realloc)
        self.assertIn("return running == 0 ? 0 : totalUs / running;", read("AppShare.h"))

    def test_the_app_is_warned_before_it_is_stopped(self):
        impl = read("AppManager.cpp")
        warn = impl[impl.index("void AppManager::warnOverBudget") : impl.index("void AppManager::dispatch")]
        # Both audiences: the operator has levers the app does not, and the app
        # may shed work if it asked to be told.
        self.assertIn('recordEvent(manifest.name, "over_budget"', warn)
        self.assertIn("kAppCapBudget", warn)
        self.assertIn("AppEventKind::Budget", warn)

    def test_budget_events_are_not_charged_against_the_budget(self):
        impl = read("AppManager.cpp")
        dispatch = impl[impl.index("void AppManager::dispatch") : impl.index("void AppManager::recordEvent")]
        # Charging the runtime's own warning against the allocation it is
        # warning about would be circular.
        self.assertIn("if (event.kind == AppEventKind::Budget) {", dispatch)


class HardwareRegressionTests(unittest.TestCase):
    """Bugs that only showed up on a real device.

    Each of these passed every desk check and then failed on hardware, so each
    one gets an assertion rather than a memory.
    """

    def test_the_image_is_read_without_copying_the_package(self):
        impl = read("AppVm.cpp")
        # The image is most of the package: located in place and decoded into
        # one transient buffer, not extracted into a second String first.
        find = impl[impl.index("bool findImage(") : impl.index("bool decodeAndVerify(")]
        self.assertIn('strstr(body, "\\"vm\\"")', find)
        self.assertNotIn("jsonExtractString", find)

    def test_reindex_uses_paths_it_can_reopen(self):
        registry = read("AppRegistry.cpp")
        storage_h = read("Storage.h")
        # SPIFFS is flat, so the directory is part of the filename and
        # File::name() drops it: listFiles() reports "x.nha" for a file that
        # can only be opened as "apps/x.nha".
        self.assertIn("listFilePaths", registry)
        self.assertNotIn('listFiles("user")', registry)
        self.assertIn("std::vector<String> listFilePaths", storage_h)

    def test_listed_paths_are_relative_to_the_scope_root(self):
        impl = read("Storage.cpp")
        listing = impl[impl.index("std::vector<String> Storage::listFilePaths"):
                       impl.index("String Storage::listFiles")]
        # scopedPath(scope, "") has no trailing separator, so a strip of just
        # its length leaves a leading '/' that scopedPath cannot rebuild.
        self.assertIn('const String prefix = root + "/";', listing)

    def test_a_fruitless_rebuild_does_not_cement_an_empty_index(self):
        registry = read("AppRegistry.cpp")
        restore = registry[registry.index("void AppRegistry::restore"):
                           registry.index("String AppRegistry::statusJson")]
        # An empty index written by a failed rebuild loads cleanly forever,
        # so the device never tries to rebuild again.
        self.assertIn("persistWhenEmpty=*/false", restore)
        self.assertIn("if (recovered == 0 && !persistWhenEmpty)", registry)

    def test_a_cut_allocation_suspends_rather_than_kills(self):
        impl = read("AppManager.cpp")
        dispatch = impl[impl.index("void AppManager::dispatch"):
                        impl.index("void AppManager::recordEvent")]
        # Observed on hardware: the governor cut the allocation and two apps
        # were Killed for overrunning the new, smaller one. Killed needs an
        # operator, so a transient scan overload disabled them permanently.
        self.assertIn("throttled_ ? AppState::Suspended : AppState::Killed", dispatch)

    def test_moving_the_yardstick_clears_the_tally(self):
        impl = read("AppManager.cpp")
        setter = impl[impl.index("void AppManager::setTotalBudgetUs"):
                      impl.index("void AppManager::reallocate")]
        self.assertIn("app->run.consecutiveOverruns = 0;", setter)

    def test_an_unreachable_target_does_not_cost_the_apps_anything(self):
        impl = read("AppGovernor.cpp")
        update = impl[impl.index("void AppGovernor::update"):]
        # If one scan already takes longer than the whole frame period, no
        # amount of app-shedding can make the target reachable. Verified on
        # hardware: the scan rate was identical with apps running and with
        # every one of them suspended.
        self.assertIn("health.lastScanDurationUs >= periodUs", update)
        self.assertIn("kMinAppSharePermille", update)


class ReadoutPackageTests(unittest.TestCase):
    """A readout is stored by the device but never runs on it."""

    def test_the_kind_is_a_discriminator_not_an_assumption(self):
        impl = read("AppPackage.cpp")
        # An older firmware must refuse a kind it does not understand rather
        # than misread it as a flow graph.
        self.assertIn('kind != "flow" && !isReadout', impl)
        self.assertIn("unsupported_kind:", impl)

    def test_a_readout_is_granted_nothing(self):
        impl = read("AppPackage.cpp")
        # It runs nowhere on the device, so it needs no capability at all.
        self.assertIn("isReadout ? kAppCapNone :", impl)

    def test_a_readout_has_no_graph_to_dry_run(self):
        impl = read("AppRegistry.cpp")
        install = impl[impl.index("bool AppRegistry::install"):impl.index("bool AppRegistry::uninstall")]
        # Panels (v1.19.0) are views too: neither has a graph.
        self.assertIn("if (!appPackageIsView(manifest.kind))", install)

    def test_a_readout_cannot_be_bound_to_a_slot(self):
        impl = read("AppRegistry.cpp")
        activate = impl[impl.index("bool AppRegistry::activate"):impl.index("bool AppRegistry::deactivate")]
        # Binding it would leave a slot that looks occupied but dispatches
        # nothing, which misleads anyone reading the roster.
        self.assertIn("appPackageIsView(entry.manifest.kind)", activate)
        self.assertIn('"not_activatable:") + appPackageKindName', activate)

    def test_restore_never_binds_a_readout(self):
        impl = read("AppRegistry.cpp")
        restore = impl[impl.index("void AppRegistry::restore"):impl.index("String AppRegistry::statusJson")]
        self.assertIn("appPackageIsView(entry.manifest.kind)", restore)

    def test_the_index_persists_the_kind(self):
        impl = read("AppRegistry.cpp")
        # Without this a readout comes back as a flow after a reboot, and the
        # device would then try to run it.
        save = impl[impl.index("bool AppRegistry::saveIndex"):impl.index("bool AppRegistry::loadIndex")]
        load = impl[impl.index("bool AppRegistry::loadIndex"):impl.index("void AppRegistry::restore")]
        self.assertIn('\\"kind\\":', save)
        self.assertIn('jsonExtractString(object, "kind", "flow")', load)


class IdleSlotTests(unittest.TestCase):
    """An enabled slot with no package is idle, not running.

    Seen after uninstalling every package: all four slots still said Running
    and each took a quarter of the budget, so one real app beside three empty
    slots would have been held to 25% of the ceiling.
    """

    def test_flow_slots_are_idle_without_a_graph(self):
        self.assertIn("virtual bool idle() const { return false; }", read("App.h"))
        self.assertIn("bool idle() const override { return !loaded() || fault_ != 0; }", read("AppVm.h"))

    def test_idle_apps_take_no_share(self):
        impl = read("AppManager.cpp")
        active = impl[impl.index("bool AppManager::active(") : impl.index("bool AppManager::add(")]
        self.assertIn("app->run.state == AppState::Running && !app->idle()", active)
        count = impl[impl.index("uint16_t AppManager::runningCount") : impl.index("bool AppManager::revive")]
        self.assertIn("if (active(app)) ++running;", count)
        realloc = impl[impl.index("void AppManager::reallocate"):impl.index("void AppManager::settle")]
        self.assertIn("app->run.baseUs = on ? base : 0;", realloc)

    def test_idle_apps_are_not_dispatched(self):
        impl = read("AppManager.cpp")
        dispatch = impl[impl.index("void AppManager::dispatch"):]
        self.assertIn("if (!active(app)) {", dispatch)

    def test_binding_or_removing_a_package_redivides_the_budget(self):
        impl = read("AppManager.cpp")
        dispatch = impl[impl.index("void AppManager::dispatch"):]
        head = dispatch[:dispatch.index("for (App* app = head_; app != nullptr; app = app->run.next)")]
        self.assertIn("if (runningCount() != activeCount_)", head)
        self.assertIn("reallocate();", head)
        # And adding or removing one re-divides at once.
        for name in ("bool AppManager::add(", "void AppManager::remove("):
            body = impl[impl.index(name):]
            body = body[:body.index("\n}\n")]
            self.assertIn("reallocate();", body)

    def test_idle_is_reported(self):
        impl = read("AppManager.cpp")
        self.assertIn('json += "\\",\\"idle\\":";', impl)
        self.assertIn('"faulted"', impl[impl.index('String out = "NAME'):])


class FullStatusOnEveryTransportTests(unittest.TestCase):
    """Direct mode sends the same full status as UDP.

    v1.2.2 trimmed the Direct-mode status to fit one ESP-NOW reply (7680 B).
    Replies bigger than a frame are now paged (EspNowResultPager), so the
    trim and its "omitted" list are gone: every transport gets one shape.
    """

    SECTIONS = ["device_uid", "battery_gauge", "config", "ota_rollback", "faults",
                "scheduler", "airtime", "services", "power_governor", "apps",
                "magnetometer", "calibration", "findme"]

    def handler(self):
        impl = control_source()
        return impl, handler_body("status")

    def test_no_transport_specific_trim(self):
        impl, body = self.handler()
        self.assertNotIn("compact", body)
        self.assertNotIn("kCompactStatusOmitted", impl)
        self.assertNotIn('"omitted"', body)

    def test_every_section_is_sent_unconditionally(self):
        _, body = self.handler()
        for key in self.SECTIONS:
            line = next(l for l in body.splitlines() if f'(data, "{key}"' in l)
            self.assertTrue(line.strip().startswith("json"), key)


class EspNowPagedReplyTests(unittest.TestCase):
    """A reply bigger than one ESP-NOW frame is paged, not refused."""

    def pairing(self):
        impl = read("EspNowPairing.cpp")
        return impl[impl.index("void EspNowPairing::serviceCommand()"):]

    def test_small_replies_go_out_as_one_frame(self):
        body = self.pairing()
        self.assertIn("if (response.length() <= kEspNowMaxFrameBytes) {", body)

    def test_big_replies_are_cached_and_paged(self):
        body = self.pairing()
        self.assertIn("EspNowResultPager::paginate(", body)
        self.assertIn("sendPage(0);", body)

    def test_page_requests_are_answered_from_the_cache(self):
        body = self.pairing()
        intercept = body.index('== "result_page"')
        self.assertLess(intercept, body.index("control_->serviceEspNowCommand("))
        self.assertIn("rid != static_cast<long>(pagedResponseId_)", body)
        self.assertIn("result_page_expired", body)

    def test_any_other_command_releases_the_cache(self):
        body = self.pairing()
        self.assertLess(body.index("releasePagedResponse();\n\n  // Cleared after processCommand()"),
                        body.index("control_->serviceEspNowCommand("))


class RequestLengthClampTests(unittest.TestCase):
    """Caller-chosen sizes are clamped before anything is allocated."""

    def test_file_read_chunk_length_is_clamped(self):
        impl = control_source()
        body = handler_body("file_read_chunk")
        self.assertIn("kMaxFileReadChunkBytes", body)
        self.assertIn("length < 1 ? 1", body)
        self.assertIn("offset > 0 ? offset : 0", body)

    def test_log_tail_rejects_non_positive_counts(self):
        impl = control_source()
        body = handler_body("log_tail")
        self.assertIn("maxLines > 0 ? static_cast<size_t>(maxLines) : 50", body)


class ImuReadPathTests(unittest.TestCase):
    """One bus transaction per sample, with the Bosch compensation intact.

    Measured on v1.5.F in one session, 200 interleaved samples: the old
    per-sensor pair took 4568us, the single read 2272us, and the values agreed
    to a tenth of one gyro LSB -- including gyro X, which carries the chip's
    factory cross-axis correction.
    """

    def test_service_reads_once(self):
        impl = read("ImuManager.cpp")
        service = impl[impl.index("void ImuManager::service"):]
        # The library's per-sensor readers each fetch BOTH sensors and discard
        # half, so calling the pair read the device twice per sample.
        self.assertIn("imuDriver.readAccelGyro(acc, gyr)", service)
        self.assertNotIn("readGyroscope(", service)
        self.assertNotIn("readAcceleration(", service)

    def test_the_read_goes_through_the_bosch_api(self):
        driver = read("ImuDriver.cpp")
        # bmi2_get_sensor_data applies the factory cross-axis correction to
        # gyro X and the axis remap. A raw register read would silently drop
        # both; this asserts nobody "optimises" it into one.
        self.assertIn("bmi2_get_sensor_data(&data, dev_)", driver)
        self.assertNotIn("Wire.beginTransmission", driver)
        self.assertNotIn("requestFrom", driver)

    def test_the_scale_factors_match_the_library(self):
        driver = read("ImuDriver.cpp")
        self.assertIn("kInt16ToG = 8192.0f", driver)
        self.assertIn("kInt16ToDps = 16.384f", driver)

    def test_one_driver_instance_serves_both_managers(self):
        # On BMM150 boards the magnetometer is hosted by the same driver, so it
        # must be the instance that was begun.
        self.assertIn("imuDriver.readMagneticField(", read("MagnetometerManager.cpp"))
        self.assertIn("imuDriver.begin(", read("ImuManager.cpp"))
        for name in ("ImuManager.cpp", "MagnetometerManager.cpp"):
            with self.subTest(file=name):
                self.assertNotIn("IMU.", read(name))

    def test_the_unused_fifo_mode_is_gone(self):
        # It was enabled but never drained, so it bought nothing.
        self.assertNotIn("setContinuousMode()", read("ImuManager.cpp").replace(
            "No continuous (FIFO) mode", ""))


class CostModelTests(unittest.TestCase):
    def test_the_constants_are_the_measured_ones(self):
        # The originals were guesses and under-estimated the real cost by 1.4x
        # to 9x, which made the install-time estimate optimistic exactly where
        # an author relies on it. Per op since v1.15.0, in the generated table.
        contract = read("AppContract.h")
        self.assertIn('{"total", 0, true, 300, 600,', contract)
        self.assertIn('{"features", 0, true, 500, 600,', contract)
        self.assertIn('{"add", 2, false, 300, 600,', contract)

class AppRegistryTests(unittest.TestCase):
    def test_package_ids_fit_the_spiffs_path_cap(self):
        header = read("AppPackage.h")
        impl = read("AppPackage.cpp")
        # "/files/" + "apps/" + id + ".nha" must stay within 31 characters.
        self.assertIn("kIdLen = 16", header)
        self.assertIn("31-character path limit", impl)

    def test_a_package_is_validated_before_it_is_indexed(self):
        impl = read("AppRegistry.cpp")
        install = impl[impl.index("bool AppRegistry::install") : impl.index("bool AppRegistry::uninstall")]
        self.assertLess(install.index("parseManifest"), install.index("saveIndex()"))
        # Dry-run, so a broken package is refused at install rather than
        # discovered at activation.
        self.assertIn("graph_invalid:", install)
        self.assertLess(install.index("AppVm::dryRun"), install.index("saveIndex()"))

    def test_the_manifest_id_must_match_the_filename(self):
        impl = read("AppRegistry.cpp")
        install = impl[impl.index("bool AppRegistry::install") : impl.index("bool AppRegistry::uninstall")]
        # Otherwise uninstall and reindex key on a name nothing can remove.
        self.assertIn("id_path_mismatch:", install)

    def test_index_writes_are_not_assumed_atomic(self):
        impl = read("AppRegistry.cpp")
        load = impl[impl.index("bool AppRegistry::loadIndex") : impl.index("void AppRegistry::restore")]
        # writeTextFileAtomic removes the target before renaming, so the tmp
        # file is the only evidence a torn write leaves behind.
        self.assertIn("kIndexTmpPath", load)

    def test_a_lost_index_is_rebuilt_from_the_packages(self):
        impl = read("AppRegistry.cpp")
        restore = impl[impl.index("void AppRegistry::restore") : impl.index("String AppRegistry::statusJson")]
        self.assertIn("reindex(", restore)

    def test_uninstall_writes_the_index_before_deleting_the_file(self):
        impl = read("AppRegistry.cpp")
        uninstall = impl[impl.index("bool AppRegistry::uninstall") : impl.index("bool AppRegistry::bind")]
        # An orphan file is recoverable; an index entry pointing at a deleted
        # file is not.
        self.assertLess(uninstall.index("saveIndex()"), uninstall.index("deleteFile"))

    def test_a_bad_graph_does_not_stop_the_device_booting(self):
        impl = read("AppRegistry.cpp")
        restore = impl[impl.index("void AppRegistry::restore") : impl.index("String AppRegistry::statusJson")]
        self.assertIn("entry.loadFailed = true;", restore)
        self.assertIn("app_restore_failed", restore)

    def test_a_package_cannot_widen_its_own_permissions(self):
        impl = read("AppVm.cpp")
        apply = impl[impl.index("bool AppVm::applyPackageManifest") : impl.index("bool AppVm::dryRun")]
        self.assertIn("capabilities & kSlotAllowedCaps", apply)
        # ... and an image needing a capability its manifest does not declare
        # is refused by the verifier.
        self.assertIn("declaredCaps & kSlotAllowedCaps", impl)

class TwentyFourNodeTests(unittest.TestCase):
    """v1.3.0 raised the node limit from 12 to 24.

    The limit guards RAM and reply size, not time -- the per-frame budget does
    that -- so raising it had to come with keeping graph parsing off the stack
    and per-node outputs out of every app_list reply.
    """

    def test_a_package_without_an_image_needs_an_update(self):
        # Every package built before v2.0.0: refused as needs_update, which the
        # registry reports as a state of its own.
        impl = read("AppVm.cpp")
        self.assertIn('error = "needs_update";', impl)
        registry = read("AppRegistry.cpp")
        self.assertIn('entry.needsUpdate ? "needs_update"', registry)

    def test_apps_live_in_one_static_pool(self):
        impl = read("AppVm.cpp")
        header = read("AppVm.h")
        # Never the heap while running: one static pool holds every app whole
        # (v2.1.0) -- its control block, its store, its image.
        self.assertIn("alignas(4) uint8_t g_pool[AppVm::kPoolBytes];", impl)
        self.assertIn("static constexpr uint32_t kPoolBytes = 8192;", header)
        self.assertIn("new (block) AppVm();", impl)
        self.assertIn("pool().allocateFixed(controlBytes())", impl)
        self.assertIn("new (block) AppStore();", impl)
        self.assertIn('error = "app_pool_exhausted";', impl)
        # The install-time dry run needs no pool space.
        install = read("AppRegistry.cpp")
        self.assertIn("AppVm::dryRun(", install)

    def test_the_dry_run_checks_everything_loading_would(self):
        impl = read("AppVm.cpp")
        dry = impl[impl.index("bool AppVm::dryRun") : impl.index("bool AppVm::loadFromJson")]
        load = impl[impl.index("bool AppVm::loadFromJson") : impl.index("void AppVm::unload")]
        for body in (dry, load):
            self.assertIn("decodeAndVerify(", body)
            self.assertIn("withinBudget(", body)

    def test_app_list_carries_outputs_only_for_the_slot_asked_for(self):
        # Four slots of 24 outputs each would not fit an ESP-NOW reply (7680 B).
        manager = read("AppManager.cpp")
        self.assertIn("statusJson(outputsFor.length() > 0 && outputsFor == manifest.name)", manager)
        flow = read("AppVm.cpp")
        body = flow[flow.index("String AppVm::statusJson(bool withOutputs)"):]
        self.assertLess(body.index("if (!withOutputs)"), body.index('\\"outputs\\":['))
        control = control_source()
        self.assertIn('appListJson(extractString(request, "outputs"))', control)


if __name__ == "__main__":
    unittest.main()


class FlowV16Tests(unittest.TestCase):
    """v1.6.0: the other sensors, background running and persisted counters."""

    def test_every_new_sample_is_stripped_unless_declared(self):
        dispatch = read("AppManager.cpp")
        dispatch = dispatch[dispatch.index("void AppManager::dispatch") : dispatch.index("void AppManager::recordEvent")]
        for cap, field in (("kAppCapReadMag", "magSample"), ("kAppCapPower", "batteryPercent"),
                           ("kAppCapLink", "linked")):
            self.assertIn("(manifest.capabilities & {}) == 0".format(cap), dispatch)
            self.assertIn("delivered.{} =".format(field), dispatch)

    def test_a_flow_slot_may_hold_the_new_capabilities(self):
        impl = read("AppVm.cpp")
        allowed = impl[impl.index("constexpr uint32_t kSlotAllowedCaps") :]
        allowed = allowed[: allowed.index(";")]
        for cap in ("kAppCapReadMag", "kAppCapPower", "kAppCapLink", "kAppCapPersist",
                    "kAppCapStorage", "kAppCapAppIpc", "kAppCapDeviceConfig",
                    "kAppCapDeviceStream", "kAppCapIoI2c", "kAppCapIoUart"):
            self.assertIn(cap, allowed)

    def test_tick_evaluation_only_fills_in_for_missing_frames(self):
        impl = read("AppVm.cpp")
        on_event = impl[impl.index("void AppVm::onEvent") : impl.index("void AppVm::deliver")]
        tick = on_event[on_event.index("case AppEventKind::Tick:") : on_event.index("case AppEventKind::Frame:")]
        # Only an image that asked for it, and never while frames are arriving.
        self.assertIn("kAppCapTick", tick)
        self.assertIn("kTickFallbackMs", tick)
        self.assertIn("VmEvent::IdleTick", tick)

    def test_matrix_reads_hold_on_a_tick(self):
        impl = read("VmCore.cpp")
        native = impl[impl.index("void VmMachine::native") :]
        self.assertIn("if (ctx.values == nullptr && isSweep(op)) return;", native)

    def test_ticks_carry_the_latest_sensor_readings(self):
        sketch = read("newhorizons_os.ino")
        task = sketch[sketch.index("void taskApps()") : sketch.index("void scanAndStreamIfDue()")]
        tick = task[task.index("AppEventKind::Tick") :]
        self.assertIn("imu.copyLatestSample(tickImu)", tick)
        self.assertIn("magnetometer.copyLatestSample(tickMag)", tick)
        self.assertIn("fillAppContext(tick);", tick)

    def test_persisting_never_happens_inside_the_timed_dispatch(self):
        impl = read("AppVm.cpp")
        on_event = impl[impl.index("void AppVm::onEvent") : impl.index("void AppVm::raiseFault")]
        # A flash write is milliseconds: a run only marks the count dirty.
        self.assertNotIn("savePersisted()", on_event)
        self.assertNotIn("putBytes", on_event)
        self.assertIn("persistDirty_ = true;", read("VmCore.cpp"))
        service = impl[impl.index("void AppVm::service") :]
        self.assertIn("kPersistIntervalMs", service)
        # The sketch calls it after dispatching, untimed.
        sketch = read("newhorizons_os.ino")
        task = sketch[sketch.index("void taskApps()") : sketch.index("void scanAndStreamIfDue()")]
        self.assertGreater(task.index("apps.service(nowMs);"), task.rindex("apps.dispatch("))
        # stop() (v2.1.0) runs on("stop") and gives resources back; the count
        # is still written by service() or unload(), never by a handler.
        stop = impl[impl.index("void AppVm::stop()") : impl.index("void AppVm::releaseResources()")]
        self.assertNotIn("savePersisted()", stop)

    def test_uninstall_clears_a_persisted_count_and_deactivate_keeps_it(self):
        registry = read("AppRegistry.cpp")
        uninstall = registry[registry.index("bool AppRegistry::uninstall") : registry.index("bool AppRegistry::load(")]
        self.assertIn("AppVm::clearPersisted(", uninstall)
        deactivate = registry[registry.index("bool AppRegistry::deactivate") : registry.index("bool AppRegistry::verify")]
        self.assertNotIn("clearPersisted", deactivate)
        impl = read("AppVm.cpp")
        unload = impl[impl.index("void AppVm::unload") : impl.index("void AppVm::relocate(uint8_t")]
        self.assertLess(unload.index("savePersisted();"), unload.index("machine_.unbind();"))

    def test_a_restore_needs_the_same_package_and_version(self):
        impl = read("AppVm.cpp")
        restore = impl[impl.index("void AppVm::restorePersisted") : impl.index("void AppVm::savePersisted")]
        self.assertIn("strcmp(id, packageId_) != 0 || strcmp(version, versionBuf_) != 0", restore)

    def test_sensor_sample_is_a_read_only_command(self):
        control = control_source()
        block = handler_body("sensor_sample")
        for key in ('"imu"', '"mag"', '"battery"', '"valid"'):
            self.assertIn(key.replace('"', '\\"'), block)
        self.assertNotIn("put", block)
