#pragma once

// The board is chosen at compile time and nothing else: hardware model,
// matrix size, LEDs and the OTA manifest base all come from here, so a
// build must name exactly one board. There is deliberately no default --
// a build that silently fell back to v1.0.F once got flashed onto a v2.1
// GCU LTS board. Use the per-board firmware/scripts/*.sh (or .ps1), which
// pass the right define.
//
// NHOS_BOARD_NAME is what the device reports. NHOS_BOARD_OTA_MODEL is the
// board's name from before the VD-CTL/R -> TIA-CTL rename, and it stays
// the `model` in every OTA manifest: firmware older than the rename accepts
// a manifest only when `model` equals its own name exactly, so a manifest
// saying TIA-CTL would strand it. OtaManager/EspNowOtaReceiver accept
// either name.
//
// NHOS_BOARD_OTA_MANIFEST_BASE has no file suffix: the update channel adds
// "-latest.json" (stable) or "-beta.json" (beta), see UpdateChannel.h.
#if (defined(NHOS_BOARD_V10F) + defined(NHOS_BOARD_V15F) + \
     defined(NHOS_BOARD_V20F) + defined(NHOS_BOARD_GCU_V21_LTS) + defined(NHOS_BOARD_GCU_V22C_LTS) + \
     defined(NHOS_BOARD_GCU_V23D_LTS)) > 1
#error "More than one NHOS_BOARD_* is defined; pass exactly one."
#endif

#if defined(NHOS_BOARD_V15F)

#define NHOS_BOARD_NAME         "TIA-CTL v1.5.F 2026.7"
#define NHOS_BOARD_OTA_MODEL    "VD-CTL/R v1.5.F 2026.7"
#define NHOS_BOARD_ROWS         14
#define NHOS_BOARD_COLS         14
#define NHOS_BOARD_I2C_HZ       400000
#define NHOS_BOARD_BQ25180_I2C_HZ 400000
#define NHOS_BOARD_HAS_MAG      1
#define NHOS_BOARD_MAG_MODEL    2
#define NHOS_BOARD_HAS_BQ25180  1
#define NHOS_BOARD_HAS_BUTTON   1
#define NHOS_BOARD_HAS_EXT_LED  1
// Not a panel on the board but an exposed I2C bus: an SSD1306 on 0x3C/0x3D
// is picked up once the operator turns the OLED on.
#define NHOS_BOARD_HAS_OLED     1
#define NHOS_BOARD_SUPPORTS_GPIO_WAKE 1
#define NHOS_BOARD_HAS_NATIVE_USB 1
#define NHOS_BOARD_HAS_MAX17048 1
#define NHOS_BOARD_HAS_BMM350   1
#define NHOS_BOARD_EXTERNAL_LED_COUNT 9
// Capabilities the sources test instead of naming a board: a second
// F-family board shares them, a GCU or v1.0.F board does not.
#define NHOS_BOARD_STATUS_LED_COUNT 2
#define NHOS_BOARD_HAS_BATTERY_LED 1
#define NHOS_BOARD_HAS_CONFIGURABLE_BUTTON 1
#define NHOS_BOARD_HAS_PHYSICAL_POWER_SWITCH 1
#define NHOS_BOARD_EXT_LED_RMT 1
// Apps may reach the exposed I2C bus (FPC2.16 SDA / FPC2.17 SCL, shared with
// the board's own chips, which apps are denied: AppContract.h kVmI2cDenied)
// and UART0 (FPC1.17 TX = GPIO43, FPC1.16 RX = GPIO44; free, the console
// is native USB).
#define NHOS_BOARD_HAS_APP_I2C  1
#define NHOS_BOARD_HAS_APP_UART 1
#define NHOS_BOARD_APP_UART_TX  43
#define NHOS_BOARD_APP_UART_RX  44
#define NHOS_BOARD_OTA_MANIFEST_BASE \
  "https://raw.githubusercontent.com/wenzi7777/New-Horizons-OS/main/releases/arduino-v15f"

#elif defined(NHOS_BOARD_V20F)

#define NHOS_BOARD_NAME         "TIA-CTL v2.0.F 2026.10"
#define NHOS_BOARD_OTA_MODEL    "VD-CTL/R v2.0.F 2026.10"
#define NHOS_BOARD_ROWS         14
#define NHOS_BOARD_COLS         14
#define NHOS_BOARD_I2C_HZ       400000
#define NHOS_BOARD_BQ25180_I2C_HZ 400000
#define NHOS_BOARD_HAS_MAG      1
#define NHOS_BOARD_MAG_MODEL    2
#define NHOS_BOARD_HAS_BQ25180  1
#define NHOS_BOARD_HAS_BUTTON   1
#define NHOS_BOARD_HAS_EXT_LED  1
// Not a panel on the board but an exposed I2C bus: an SSD1306 on 0x3C/0x3D
// is picked up once the operator turns the OLED on.
#define NHOS_BOARD_HAS_OLED     1
#define NHOS_BOARD_SUPPORTS_GPIO_WAKE 1
#define NHOS_BOARD_HAS_NATIVE_USB 1
#define NHOS_BOARD_HAS_MAX17048 1
#define NHOS_BOARD_HAS_BMM350   1
#define NHOS_BOARD_EXTERNAL_LED_COUNT 9
// Capabilities the sources test instead of naming a board: a second
// F-family board shares them, a GCU or v1.0.F board does not.
#define NHOS_BOARD_STATUS_LED_COUNT 2
#define NHOS_BOARD_HAS_BATTERY_LED 1
#define NHOS_BOARD_HAS_CONFIGURABLE_BUTTON 1
#define NHOS_BOARD_HAS_PHYSICAL_POWER_SWITCH 1
#define NHOS_BOARD_EXT_LED_RMT 1
// v2.0.F: Vref comes from an MCP4725 (0x60) and the calibration switch
// from a PCA9536 (0x41, IO0 high = on). The battery cell carries a BAT_ID
// resistor on GPIO15 (200k pull-up on the board).
#define NHOS_BOARD_HAS_DAC_VREF 1
#define NHOS_BOARD_HAS_PCA9536 1
#define NHOS_BOARD_HAS_BATID 1
// Column GPIOs at the strongest driver (GPIO_DRIVE_CAP_3): the open-drain
// on-resistance sits in series with every cell and the calibration network
// does not see it. Measured on A6DC with a 1k cell: ~62 ohm -> ~47 ohm, and
// GPIO18 (D1), ~37 ohm weaker than the others at the default, then matches.
#define NHOS_BOARD_COL_DRIVE_CAP 3
// What is left of that on-resistance (plus the FPC and contacts), taken off
// every conductance reading (set_range col_series_ohm, persisted). A6DC
// 2026-12-22, 270 ohm-10k at 100-200 mV: 23-31 ohm.
#define NHOS_BOARD_COL_SERIES_OHM 25
// Apps may reach the exposed I2C bus (FPC2.16 SDA / FPC2.17 SCL, shared with
// the board's own chips, which apps are denied: AppContract.h kVmI2cDenied)
// and UART0 (FPC1.17 TX = GPIO43, FPC1.16 RX = GPIO44; free, the console
// is native USB).
#define NHOS_BOARD_HAS_APP_I2C  1
#define NHOS_BOARD_HAS_APP_UART 1
#define NHOS_BOARD_APP_UART_TX  43
#define NHOS_BOARD_APP_UART_RX  44
#define NHOS_BOARD_OTA_MANIFEST_BASE \
  "https://raw.githubusercontent.com/wenzi7777/New-Horizons-OS/main/releases/arduino-v20f"

#elif defined(NHOS_BOARD_GCU_V21_LTS)

#define NHOS_BOARD_NAME         "TIA-CTL v2.1 GCU LTS"
#define NHOS_BOARD_OTA_MODEL    "VD-CTL/R v2.1 GCU LTS"
#define NHOS_BOARD_ROWS         10
#define NHOS_BOARD_COLS         12
#define NHOS_BOARD_I2C_HZ       1000000
#define NHOS_BOARD_BQ25180_I2C_HZ 400000
#define NHOS_BOARD_HAS_MAG      1
#define NHOS_BOARD_MAG_MODEL    1
#define NHOS_BOARD_HAS_BQ25180  0
#define NHOS_BOARD_HAS_BUTTON   0
#define NHOS_BOARD_HAS_EXT_LED  0
#define NHOS_BOARD_HAS_OLED     0
#define NHOS_BOARD_SUPPORTS_GPIO_WAKE 0
#define NHOS_BOARD_OTA_MANIFEST_BASE \
  "https://raw.githubusercontent.com/wenzi7777/New-Horizons-OS/main/releases/arduino-gcu-v21-lts"

#elif defined(NHOS_BOARD_GCU_V22C_LTS)

#define NHOS_BOARD_NAME         "TIA-CTL v2.2.C GCU LTS"
#define NHOS_BOARD_OTA_MODEL    "VD-CTL/R v2.2.C GCU LTS"
// IO11 and IO17 are wired to the connector but must not be used on this
// revision (board overview: "DO NOT USE PIN 11,17"), hence 10 x 12.
#define NHOS_BOARD_ROWS         10
#define NHOS_BOARD_COLS         12
#define NHOS_BOARD_I2C_HZ       1000000
#define NHOS_BOARD_BQ25180_I2C_HZ 400000
#define NHOS_BOARD_HAS_MAG      1
#define NHOS_BOARD_MAG_MODEL    1
#define NHOS_BOARD_HAS_BQ25180  0
#define NHOS_BOARD_HAS_BUTTON   0
#define NHOS_BOARD_HAS_EXT_LED  0
#define NHOS_BOARD_HAS_OLED     0
#define NHOS_BOARD_SUPPORTS_GPIO_WAKE 0
#define NHOS_BOARD_OTA_MANIFEST_BASE \
  "https://raw.githubusercontent.com/wenzi7777/New-Horizons-OS/main/releases/arduino-gcu-v22c-lts"

#elif defined(NHOS_BOARD_GCU_V23D_LTS)

#define NHOS_BOARD_NAME         "TIA-CTL v2.3.D GCU LTS"
#define NHOS_BOARD_OTA_MODEL    "VD-CTL/R v2.3.D GCU LTS"
#define NHOS_BOARD_ROWS         15
#define NHOS_BOARD_COLS         15
#define NHOS_BOARD_I2C_HZ       1000000
#define NHOS_BOARD_BQ25180_I2C_HZ 400000
#define NHOS_BOARD_HAS_MAG      1
#define NHOS_BOARD_MAG_MODEL    1
#define NHOS_BOARD_HAS_BQ25180  1
#define NHOS_BOARD_HAS_BUTTON   0
#define NHOS_BOARD_HAS_EXT_LED  0
#define NHOS_BOARD_HAS_OLED     0
#define NHOS_BOARD_SUPPORTS_GPIO_WAKE 0
#define NHOS_BOARD_OTA_MANIFEST_BASE \
  "https://raw.githubusercontent.com/wenzi7777/New-Horizons-OS/main/releases/arduino-gcu-v23d-lts"

#elif defined(NHOS_BOARD_V10F)

#define NHOS_BOARD_NAME         "TIA-CTL v1.0.F 2026.4"
#define NHOS_BOARD_OTA_MODEL    "VD-CTL/R v1.0.F 2026.4"
#define NHOS_BOARD_ROWS         10
#define NHOS_BOARD_COLS         21
#define NHOS_BOARD_I2C_HZ       400000
#define NHOS_BOARD_BQ25180_I2C_HZ 400000
#define NHOS_BOARD_HAS_MAG      0
#define NHOS_BOARD_MAG_MODEL    0
#define NHOS_BOARD_HAS_BQ25180  1
#define NHOS_BOARD_HAS_BUTTON   1
#define NHOS_BOARD_HAS_EXT_LED  1
#define NHOS_BOARD_HAS_OLED     1
#define NHOS_BOARD_SUPPORTS_GPIO_WAKE 1
#define NHOS_BOARD_EXTERNAL_LED_COUNT 3
#define NHOS_BOARD_OTA_MANIFEST_BASE \
  "https://raw.githubusercontent.com/wenzi7777/New-Horizons-OS/main/releases/arduino-v10f"

#else

#error "No board selected: pass one of -DNHOS_BOARD_V10F, -DNHOS_BOARD_V15F, -DNHOS_BOARD_V20F, -DNHOS_BOARD_GCU_V21_LTS, -DNHOS_BOARD_GCU_V22C_LTS, -DNHOS_BOARD_GCU_V23D_LTS (the firmware/scripts/ flash and build scripts do this for you)."

#endif

#ifndef NHOS_BOARD_STATUS_LED_COUNT
#define NHOS_BOARD_STATUS_LED_COUNT 1
#endif
#ifndef NHOS_BOARD_HAS_BATTERY_LED
#define NHOS_BOARD_HAS_BATTERY_LED 0
#endif
#ifndef NHOS_BOARD_HAS_CONFIGURABLE_BUTTON
#define NHOS_BOARD_HAS_CONFIGURABLE_BUTTON 0
#endif
#ifndef NHOS_BOARD_HAS_PHYSICAL_POWER_SWITCH
#define NHOS_BOARD_HAS_PHYSICAL_POWER_SWITCH 0
#endif
#ifndef NHOS_BOARD_EXT_LED_RMT
#define NHOS_BOARD_EXT_LED_RMT 0
#endif
#ifndef NHOS_BOARD_COL_DRIVE_CAP
#define NHOS_BOARD_COL_DRIVE_CAP -1  // leave the core's default
#endif
#ifndef NHOS_BOARD_COL_SERIES_OHM
#define NHOS_BOARD_COL_SERIES_OHM 0
#endif
#ifndef NHOS_BOARD_HAS_DAC_VREF
#define NHOS_BOARD_HAS_DAC_VREF 0
#endif
#ifndef NHOS_BOARD_HAS_PCA9536
#define NHOS_BOARD_HAS_PCA9536 0
#endif
#ifndef NHOS_BOARD_HAS_BATID
#define NHOS_BOARD_HAS_BATID 0
#endif
#ifndef NHOS_BOARD_HAS_NATIVE_USB
#define NHOS_BOARD_HAS_NATIVE_USB 0
#endif
#ifndef NHOS_BOARD_HAS_MAX17048
#define NHOS_BOARD_HAS_MAX17048 0
#endif
#ifndef NHOS_BOARD_HAS_APP_I2C
#define NHOS_BOARD_HAS_APP_I2C 0
#endif
#ifndef NHOS_BOARD_HAS_APP_UART
#define NHOS_BOARD_HAS_APP_UART 0
#endif
#ifndef NHOS_BOARD_HAS_BMM350
#define NHOS_BOARD_HAS_BMM350 0
#endif
#ifndef NHOS_BOARD_EXTERNAL_LED_COUNT
#define NHOS_BOARD_EXTERNAL_LED_COUNT 0
#endif
#ifndef NHOS_ENABLE_SERIAL_PERF_DIAGNOSTICS
#define NHOS_ENABLE_SERIAL_PERF_DIAGNOSTICS 0
#endif
