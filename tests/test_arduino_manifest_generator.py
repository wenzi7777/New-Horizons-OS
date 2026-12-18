import importlib.util
import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[1]
SCRIPT_PATH = REPO_ROOT / "firmware" / "scripts" / "generate_arduino_manifest.py"


def load_manifest_module():
    spec = importlib.util.spec_from_file_location("arduino_manifest_test_module", SCRIPT_PATH)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ArduinoManifestGeneratorTests(unittest.TestCase):
    def test_build_manifest_records_model_version_size_and_sha256(self):
        module = load_manifest_module()
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            firmware = tmp / "newhorizons-os-v1.2.3.bin"
            firmware.write_bytes(b"arduino-firmware")

            manifest = module.build_manifest(
                firmware_path=firmware,
                model="VD-CTL/R v1.0.F 2026.4",
                version="v1.2.3",
                base_url="https://example.com/releases/v1.2.3",
                changelog_url="https://example.com/notes/v1.2.3.md",
            )

            self.assertEqual(manifest["product"], "NHOS Arduino")
            self.assertEqual(manifest["protocol"], "NHO/Arduino/1")
            self.assertEqual(manifest["model"], "VD-CTL/R v1.0.F 2026.4")
            self.assertEqual(manifest["latest"], "v1.2.3")
            self.assertEqual(manifest["changelog_url"], "https://example.com/notes/v1.2.3.md")
            self.assertEqual(manifest["firmware"]["size"], len(b"arduino-firmware"))
            self.assertEqual(
                manifest["firmware"]["url"],
                "https://example.com/releases/v1.2.3/newhorizons-os-v1.2.3.bin",
            )
            self.assertRegex(manifest["firmware"]["sha256"], r"^[0-9a-f]{64}$")

    def test_write_manifest_outputs_stable_json(self):
        module = load_manifest_module()
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            firmware = tmp / "firmware.bin"
            output = tmp / "arduino-latest.json"
            firmware.write_bytes(b"firmware")

            module.write_manifest(
                output_path=output,
                firmware_path=firmware,
                model="VD-CTL/R v1.0.F 2026.4",
                version="v9.9.9",
                base_url="https://example.com",
                changelog_url="https://example.com/notes/v9.9.9.md",
            )

            raw = output.read_text(encoding="utf-8")
            self.assertTrue(raw.endswith("\n"))
            decoded = json.loads(raw)
            self.assertEqual(decoded["latest"], "v9.9.9")
            self.assertEqual(decoded["changelog_url"], "https://example.com/notes/v9.9.9.md")
            self.assertEqual(decoded["firmware"]["size"], 8)

    def test_manifest_without_factory_is_unchanged(self):
        module = load_manifest_module()
        with tempfile.TemporaryDirectory() as tmpdir:
            firmware = Path(tmpdir) / "fw.bin"
            firmware.write_bytes(b"fw")
            manifest = module.build_manifest(firmware_path=firmware, model="m", version="v1.0.0", base_url="https://x")
            self.assertEqual(set(manifest), {"product", "protocol", "model", "latest", "firmware"})

    def test_factory_parts_refuse_a_stale_build_path(self):
        module = load_manifest_module()
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            build = tmp / "build"
            build.mkdir()
            (build / "a.ino.bin").write_bytes(b"old")
            (build / "a.ino.bootloader.bin").write_bytes(b"boot")
            (build / "flash_args").write_text(
                "--flash-mode dio --flash-freq 80m --flash-size 8MB\n0x0 a.ino.bootloader.bin\n0x10000 a.ino.bin\n",
                encoding="utf-8",
            )
            firmware = tmp / "fw-v1.0.0.bin"
            firmware.write_bytes(b"new")
            with self.assertRaises(ValueError):
                module.stage_factory_parts(flash_args_path=build / "flash_args", firmware_path=firmware)
            firmware.write_bytes(b"old")
            flash, parts = module.stage_factory_parts(flash_args_path=build / "flash_args", firmware_path=firmware)
            self.assertEqual(flash["size"], "8MB")
            self.assertEqual(parts, [(0, tmp / "fw-v1.0.0.bootloader.bin"), (0x10000, firmware)])

    def test_first_url_sha256_and_size_in_the_file_are_the_firmware_ones(self):
        # Device firmware up to v2.11.x takes the FIRST "url" / "sha256" /
        # "size" key anywhere in the manifest text (nesting ignored). With
        # "factory" ahead of "firmware" it downloaded the bootloader and the
        # update failed with update_end_failed, so "factory" must come last.
        import re

        module = load_manifest_module()
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            firmware = tmp / "fw-v1.0.0.bin"
            firmware.write_bytes(b"app-image")
            bootloader = tmp / "fw-v1.0.0.bootloader.bin"
            bootloader.write_bytes(b"boot")
            output = tmp / "arduino-x-latest.json"
            manifest = module.write_manifest(
                output_path=output,
                firmware_path=firmware,
                model="m",
                version="v1.0.0",
                base_url="https://x",
                changelog_url="https://x/notes.md",
                factory_parts=[(0, bootloader), (0x10000, firmware)],
                flash={"mode": "dio", "freq": "80m", "size": "8MB"},
            )
            raw = output.read_text(encoding="utf-8")
            self.assertEqual(json.loads(raw), manifest)
            self.assertEqual(list(json.loads(raw))[-1], "factory")

            def first(key):
                match = re.search(r'"%s"\s*:\s*("([^"]*)"|\d+)' % key, raw)
                return match.group(2) if match.group(2) is not None else int(match.group(1))

            self.assertEqual(first("url"), "https://x/fw-v1.0.0.bin")
            self.assertEqual(first("sha256"), manifest["firmware"]["sha256"])
            self.assertEqual(first("size"), len(b"app-image"))

    def test_v15f_release_track_emits_its_own_artifact_and_manifest(self):
        script = REPO_ROOT / "firmware" / "scripts" / "build_arduino_release_v15f.sh"
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            fake_bin = tmp / "bin"
            fake_bin.mkdir()
            fake_cli = fake_bin / "arduino-cli"
            fake_cli.write_text(
                "#!/bin/sh\n"
                "out=\"\"\n"
                "bp=\"\"\n"
                "while [ $# -gt 0 ]; do\n"
                "  if [ \"$1\" = \"--output-dir\" ]; then out=$2; shift 2; continue; fi\n"
                "  if [ \"$1\" = \"--build-path\" ]; then bp=$2; shift 2; continue; fi\n"
                "  shift\n"
                "done\n"
                "mkdir -p \"$out\" \"$bp\"\n"
                "printf firmware > \"$out/newhorizons_os.ino.bin\"\n"
                "printf firmware > \"$bp/newhorizons_os.ino.bin\"\n"
                "printf boot > \"$bp/newhorizons_os.ino.bootloader.bin\"\n"
                "printf parts > \"$bp/newhorizons_os.ino.partitions.bin\"\n"
                "printf otadata > \"$bp/boot_app0.bin\"\n"
                "printf '%s\\n' '--flash-mode dio --flash-freq 80m --flash-size 8MB' "
                "'0x0 newhorizons_os.ino.bootloader.bin' '0x8000 newhorizons_os.ino.partitions.bin' "
                "'0xe000 boot_app0.bin' '0x10000 newhorizons_os.ino.bin' > \"$bp/flash_args\"\n",
                encoding="utf-8",
            )
            fake_cli.chmod(0o755)
            release_dir = tmp / "releases"
            build_dir = tmp / "build"
            result = subprocess.run(
                [str(script)],
                check=True,
                text=True,
                capture_output=True,
                env={
                    **os.environ,
                    "PATH": f"{fake_bin}{os.pathsep}{os.environ['PATH']}",
                    "VERSION": "v9.8.7",
                    "RELEASE_DIR": str(release_dir),
                    "OUT_DIR": str(build_dir),
                },
            )
            artifact = release_dir / "newhorizons-os-v15f-v9.8.7.bin"
            latest = release_dir.parent / "arduino-v15f-latest.json"
            versioned = release_dir.parent / "arduino-v15f-v9.8.7.json"
            self.assertEqual(Path(result.stdout.strip()), artifact)
            self.assertEqual(artifact.read_bytes(), b"firmware")
            self.assertEqual(json.loads(latest.read_text(encoding="utf-8"))["latest"], "v9.8.7")
            self.assertEqual(json.loads(versioned.read_text(encoding="utf-8"))["model"], "VD-CTL/R v1.5.F 2026.7")
            factory = json.loads(latest.read_text(encoding="utf-8"))["factory"]
            self.assertEqual(factory["chip"], "esp32s3")
            self.assertEqual(factory["flash"], {"mode": "dio", "freq": "80m", "size": "8MB"})
            self.assertEqual([p["offset"] for p in factory["parts"]], [0x0, 0x8000, 0xE000, 0x10000])
            self.assertEqual(
                [p["url"].rsplit("/", 1)[1] for p in factory["parts"]],
                [
                    "newhorizons-os-v15f-v9.8.7.bootloader.bin",
                    "newhorizons-os-v15f-v9.8.7.partitions.bin",
                    "newhorizons-os-v15f-v9.8.7.boot_app0.bin",
                    "newhorizons-os-v15f-v9.8.7.bin",
                ],
            )
            self.assertEqual((release_dir / "newhorizons-os-v15f-v9.8.7.bootloader.bin").read_bytes(), b"boot")
            self.assertEqual((release_dir / "newhorizons-os-v15f-v9.8.7.boot_app0.bin").read_bytes(), b"otadata")

    def test_every_release_track_emits_its_own_manifests(self):
        tracks = {
            "build_arduino_release.sh": "arduino-v10f",
            "build_arduino_release_v15f.sh": "arduino-v15f",
            "build_arduino_release_v20f.sh": "arduino-v20f",
            "build_arduino_release_gcu_lts.sh": "arduino-gcu-v23d-lts",
            "build_arduino_release_gcu_v22c_lts.sh": "arduino-gcu-v22c-lts",
            "build_arduino_release_gcu_v21_lts.sh": "arduino-gcu-v21-lts",
        }

        for script_name, manifest_name in tracks.items():
            script = (REPO_ROOT / "firmware" / "scripts" / script_name).read_text(encoding="utf-8")
            self.assertIn("generate_arduino_manifest.py", script, script_name)
            self.assertIn(f"--track {manifest_name} ", script, script_name)
            self.assertIn('--channel "${CHANNEL}"', script, script_name)
            self.assertIn('CHANNEL="${CHANNEL:-stable}"', script, script_name)
            self.assertIn('--flash-args "${BUILD_PATH}/flash_args"', script, script_name)

    def test_v10f_keeps_the_legacy_alias_on_stable(self):
        script = (REPO_ROOT / "firmware" / "scripts" / "build_arduino_release.sh").read_text(encoding="utf-8")
        self.assertIn("--stable-alias arduino-latest.json", script)


class ManifestChannelTests(unittest.TestCase):
    """publish_track(): which manifests a release lands in, per channel."""

    def setUp(self):
        self.module = load_manifest_module()
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.firmware = self.dir / "fw.bin"
        self.firmware.write_bytes(b"fw")

    def tearDown(self):
        self.tmp.cleanup()

    def publish(self, version, channel, **extra):
        return self.module.publish_track(
            manifest_dir=self.dir,
            track="arduino-v15f",
            firmware_path=self.firmware,
            model="VD-CTL/R v1.5.F 2026.7",
            version=version,
            base_url="https://example.com",
            channel=channel,
            **extra,
        )

    def latest(self, name):
        path = self.dir / f"arduino-v15f-{name}.json"
        return json.loads(path.read_text(encoding="utf-8"))["latest"] if path.exists() else None

    def test_stable_release_feeds_both_channels(self):
        self.publish("v1.14.0", "stable")
        self.assertEqual(self.latest("latest"), "v1.14.0")
        self.assertEqual(self.latest("beta"), "v1.14.0")
        self.assertEqual(self.latest("v1.14.0"), "v1.14.0")

    def test_beta_release_never_touches_latest(self):
        self.publish("v1.14.0", "stable")
        self.publish("v1.15.0-beta.1", "beta")
        self.assertEqual(self.latest("latest"), "v1.14.0")
        self.assertEqual(self.latest("beta"), "v1.15.0-beta.1")
        self.assertEqual(self.latest("v1.15.0-beta.1"), "v1.15.0-beta.1")

    def test_stable_does_not_pull_beta_back_below_a_newer_prerelease(self):
        self.publish("v1.14.0", "stable")
        self.publish("v1.15.0-beta.1", "beta")
        self.publish("v1.14.1", "stable")  # a hotfix while 1.15 is in beta
        self.assertEqual(self.latest("latest"), "v1.14.1")
        self.assertEqual(self.latest("beta"), "v1.15.0-beta.1")

    def test_stable_overtaking_the_beta_takes_over_the_beta_channel(self):
        self.publish("v1.14.0", "stable")
        self.publish("v1.15.0-beta.2", "beta")
        self.publish("v1.15.0", "stable")
        self.assertEqual(self.latest("beta"), "v1.15.0")

    def test_prerelease_is_refused_on_stable(self):
        with self.assertRaises(ValueError):
            self.publish("v1.15.0-beta.1", "stable")
        self.assertIsNone(self.latest("latest"))

    def test_beta_needs_a_prerelease_newer_than_stable(self):
        with self.assertRaises(ValueError):
            self.publish("v1.15.0", "beta")
        self.publish("v1.14.0", "stable")
        with self.assertRaises(ValueError):
            self.publish("v1.14.0-beta.3", "beta")

    def test_stable_aliases_follow_latest_only(self):
        self.publish("v1.14.0", "stable", stable_aliases=("arduino-latest.json",))
        self.publish("v1.15.0-beta.1", "beta", stable_aliases=("arduino-latest.json",))
        alias = json.loads((self.dir / "arduino-latest.json").read_text(encoding="utf-8"))
        self.assertEqual(alias["latest"], "v1.14.0")

    def test_single_output_mode_refuses_prerelease_into_latest(self):
        output = self.dir / "arduino-v15f-latest.json"
        result = subprocess.run(
            ["python3", str(SCRIPT_PATH), "--firmware", str(self.firmware), "--output", str(output),
             "--version", "v1.15.0-beta.1", "--base-url", "https://example.com"],
            capture_output=True, text=True,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(output.exists())

    def test_compare_versions_matches_the_shared_fixture(self):
        fixture = json.loads((REPO_ROOT / "spec" / "fixtures" / "versions.json").read_text(encoding="utf-8"))
        for case in fixture["compare"]:
            result = self.module.compare_versions(case["a"], case["b"])
            self.assertEqual((result > 0) - (result < 0), case["order"], case)
        for case in fixture["prerelease"]:
            self.assertEqual(self.module.is_prerelease(case["version"]), case["prerelease"], case)


if __name__ == "__main__":
    unittest.main()
