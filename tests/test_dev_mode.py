"""Developer option (v2.7.0): what NH IDE needs to debug apps on a device.

Pins the decisions behind it:
- it is off unless set_dev_mode turned it on (persisted), and a malformed
  request cannot change it;
- it opens nothing: no port, no new transport -- NH IDE debugs over the
  device's normal connection;
- app log() becomes a (rate-limited) `log` event only while it is on;
- faults carry their pc whether it is on or not.
"""
from __future__ import annotations

import json
import unittest

from _control_source import command_rows, handler_body
from _firmware import REPO, firmware_sources, read_firmware


class DevOptionConfigTests(unittest.TestCase):
    def test_off_by_default_and_persisted(self):
        config = read_firmware("DeviceConfig.cpp")
        self.assertIn("data_.devMode = false;", config)
        self.assertIn('objectForKey(json, "dev")', config)
        self.assertIn('out += ",\\"dev\\":{\\"enabled\\":";', config)

    def test_set_dev_mode_needs_an_explicit_enabled(self):
        body = handler_body("set_dev_mode")
        self.assertIn('jsonExtractBool(ctx.request, "enabled", enabled)', body)
        self.assertIn('"enabled_required"', body)
        self.assertIn("deviceConfig_->save(*storage_)", body)
        self.assertIn("apps_->setDevMode(enabled)", body)

    def test_applied_at_boot(self):
        self.assertIn("apps.setDevMode(deviceConfig.data().devMode);", read_firmware("newhorizons_os.ino"))

    def test_not_a_maintenance_command_and_in_the_config_registry(self):
        row = next(r for r in command_rows() if r["name"] == "set_dev_mode")
        self.assertEqual(row["flags"], [])
        registry = read_firmware("ConfigRegistry.cpp")
        self.assertIn('{"debug.dev_mode", ConfigType::Bool, "set_dev_mode", "enabled"', registry)

    def test_status_reports_it(self):
        self.assertIn('jsonBoolField(data, "dev_mode"', handler_body("status"))


class NoExtraSurfaceTests(unittest.TestCase):
    def test_no_debug_port(self):
        spec = json.loads((REPO / "spec" / "wire.json").read_text(encoding="utf-8"))
        self.assertEqual(set(spec["ports"]), {"stream", "control", "discovery"})
        for path in firmware_sources():
            text = path.read_text(encoding="utf-8")
            self.assertNotIn("DebugServer", text, path.name)
            self.assertNotIn("kDebugPort", text, path.name)
            self.assertNotIn("dev_port", text, path.name)

    def test_control_paths_do_not_consult_it(self):
        control = read_firmware("ControlServer.cpp")
        for start in ("void ControlServer::service()", "void ControlServer::serviceUdpCommand("):
            body = control[control.index(start):]
            body = body[: body.index("\n}\n")]
            self.assertNotIn("devMode", body)


class AppDebugEventTests(unittest.TestCase):
    def test_log_event_only_with_the_option_on_and_rate_limited(self):
        vm = read_firmware("AppVm.cpp")
        self.assertIn("host_->logValue(manifest_.name, text, value);", vm)
        manager = read_firmware("AppManager.cpp")
        body = manager[manager.index("void AppManager::logValue"):]
        body = body[: body.index("\n}\n")]
        # The device log line first, whatever the option says...
        log_line = body.index("logLine(app,")
        gate = body.index("if (!devMode_) {\n    return;")
        self.assertLess(log_line, gate)
        # ...then the event, rate-limited, only past the gate.
        self.assertLess(gate, body.index('recordEvent(app, "log", String(text), true, value);'))
        self.assertIn("kMaxLogEventsPerSecond", body)
        self.assertIn("++eventsDropped_;", body)
        self.assertIn("bool devMode_ = false;", read_firmware("AppManager.h"))

    def test_fault_carries_its_pc_whatever_the_capabilities(self):
        vm = read_firmware("AppVm.cpp")
        fault = vm[vm.index("void AppVm::raiseFault"):]
        fault = fault[: fault.index("\n}\n")]
        self.assertIn("faultPc_ = machine_.pc();", fault)
        self.assertIn('runtimeEvent(manifest_.name, "fault"', fault)
        self.assertIn('"fault_pc"', vm.replace('\\"', '"'))
        manager = read_firmware("AppManager.cpp")
        runtime = manager[manager.index("void AppManager::runtimeEvent"):]
        runtime = runtime[: runtime.index("\n}\n")]
        self.assertNotIn("kAppCapEmitEvent", runtime)
        self.assertNotIn("devMode_", runtime)


if __name__ == "__main__":
    unittest.main()
