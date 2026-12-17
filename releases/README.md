# Releases

Arduino OTA releases publish whole firmware images and JSON manifests.

Generated binaries should come from:

```bash
VERSION=vX.Y.Z firmware/scripts/build_arduino_release.sh
VERSION=vX.Y.Z firmware/scripts/build_arduino_release_gcu_lts.sh
VERSION=vX.Y.Z firmware/scripts/build_arduino_release_gcu_v22c_lts.sh
VERSION=vX.Y.Z firmware/scripts/build_arduino_release_gcu_v21_lts.sh
VERSION=vX.Y.Z firmware/scripts/build_arduino_release_v15f.sh
VERSION=vX.Y.Z firmware/scripts/build_arduino_release_v20f.sh
```

Generated binaries are copied to `releases/artifacts/` so tagged raw GitHub URLs can serve OTA payloads.

Publish two manifest tracks:

- `releases/arduino-v10f-latest.json` and `releases/arduino-v10f-vX.Y.Z.json` for `TIA-CTL v1.0.F 2026.4`
- `releases/arduino-v15f-latest.json` and `releases/arduino-v15f-vX.Y.Z.json` for `TIA-CTL v1.5.F 2026.7`
- `releases/arduino-v20f-latest.json` and `releases/arduino-v20f-vX.Y.Z.json` for `TIA-CTL v2.0.F 2026.10`
- `releases/arduino-gcu-v23d-lts-latest.json` and `releases/arduino-gcu-v23d-lts-vX.Y.Z.json` for `TIA-CTL v2.3.D GCU LTS`
- `releases/arduino-gcu-v22c-lts-latest.json` and `releases/arduino-gcu-v22c-lts-vX.Y.Z.json` for `TIA-CTL v2.2.C GCU LTS`
- `releases/arduino-gcu-v21-lts-latest.json` and `releases/arduino-gcu-v21-lts-vX.Y.Z.json` for `TIA-CTL v2.1 GCU LTS`

Each manifest's `model` is the board's pre-rename name (`VD-CTL/R ...`, `NHOS_BOARD_OTA_MODEL`
in `BoardConfig.h`), not the `TIA-CTL ...` the device now reports: firmware older than the
rename accepts a manifest only when `model` matches its own name exactly. Firmware since the
rename accepts either name.

## Factory image (`factory`)

Every manifest the build scripts write also carries a `factory` block: the
whole image esptool would write to a blank board, so NH Studio (Tools →
Install NHOS) and NH Pocket (Settings → Install NHOS) can flash one over USB
without arduino-cli. Old firmware reads only `firmware` and ignores it.

```json
"factory": {
  "chip": "esp32s3",
  "flash": { "mode": "dio", "freq": "80m", "size": "8MB" },
  "parts": [
    { "offset": 0,     "url": ".../newhorizons-os-v20f-vX.Y.Z.bootloader.bin", "sha256": "...", "size": 19968 },
    { "offset": 32768, "url": ".../newhorizons-os-v20f-vX.Y.Z.partitions.bin", "sha256": "...", "size": 3072 },
    { "offset": 57344, "url": ".../newhorizons-os-v20f-vX.Y.Z.boot_app0.bin",  "sha256": "...", "size": 8192 },
    { "offset": 65536, "url": ".../newhorizons-os-v20f-vX.Y.Z.bin",           "sha256": "...", "size": 1762368 }
  ]
}
```

The parts and offsets come from arduino-cli's own `<build-path>/flash_args`
(`--flash-args` of `generate_arduino_manifest.py`, which copies the
bootloader, partition table and `boot_app0` next to the release binary). The
app part is the same file as `firmware`; the generator refuses a
`flash_args` whose app differs from it (a stale build path). The images are
written as built (`--flash-mode keep`, like `arduino-cli upload`).

The New Horizons Hub firmware (formerly `firmware/newhorizons_hub/` in this
repo) now lives in its own repo, `New-Horizons-Hub`, with its own release
line (`releases/hub-gcu-v23d-lts-*.json` there) -- not published from here
anymore.

Do not publish the old MicroPython TLV per-file manifests from this repository anymore.
