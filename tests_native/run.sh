#!/usr/bin/env bash
# Builds and runs the host-native (non-Arduino) firmware unit tests.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FIRMWARE_DIR="$SCRIPT_DIR/../firmware/newhorizons_os"
# Shared with the Hub: firmware/libraries/nhos_core.
CORE_DIR="$SCRIPT_DIR/../firmware/libraries/nhos_core/src"
BUILD_DIR="$SCRIPT_DIR/.build"
mkdir -p "$BUILD_DIR"

CXX="${CXX:-c++}"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_esp_now_frame.cpp" \
  "$CORE_DIR/EspNowFrame.cpp" \
  -o "$BUILD_DIR/test_esp_now_frame"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_esp_now_result_pager.cpp" \
  "$FIRMWARE_DIR/EspNowResultPager.cpp" \
  -o "$BUILD_DIR/test_esp_now_result_pager"

"$BUILD_DIR/test_esp_now_result_pager"

"$BUILD_DIR/test_esp_now_frame"

"$CXX" -std=c++17 -Wall -Wextra -Werror \
  "$SCRIPT_DIR/test_stream_stall.cpp" \
  -o "$BUILD_DIR/test_stream_stall"

"$BUILD_DIR/test_stream_stall"

"$CXX" -std=c++17 -Wall -Wextra -Werror \
  "$SCRIPT_DIR/test_wifi_roam_policy.cpp" \
  -o "$BUILD_DIR/test_wifi_roam_policy"

"$BUILD_DIR/test_wifi_roam_policy"

"$CXX" -std=c++17 -Wall -Wextra -Werror \
  "$SCRIPT_DIR/test_wifi_ap_avoid.cpp" \
  -o "$BUILD_DIR/test_wifi_ap_avoid"

"$BUILD_DIR/test_wifi_ap_avoid"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_ota_chunk_codec.cpp" \
  "$FIRMWARE_DIR/OtaChunkCodec.cpp" \
  -o "$BUILD_DIR/test_ota_chunk_codec"

"$BUILD_DIR/test_ota_chunk_codec"

# OtaManifest reads JsonUtils (Arduino String): built against a host shim.
# JsonUtils compares length() with int and size_t alike, hence -Wno-sign-compare.
"$CXX" -std=c++17 -Wall -Wextra -Werror -Wno-sign-compare \
  -I"$SCRIPT_DIR/arduino_shim" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_ota_manifest.cpp" \
  "$CORE_DIR/OtaManifest.cpp" \
  "$CORE_DIR/JsonUtils.cpp" \
  -o "$BUILD_DIR/test_ota_manifest"

"$BUILD_DIR/test_ota_manifest"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_v15f_foundation.cpp" \
  "$FIRMWARE_DIR/BatteryManualProfile.cpp" \
  "$FIRMWARE_DIR/BatteryProfile.cpp" \
  -o "$BUILD_DIR/test_v15f_foundation"

"$BUILD_DIR/test_v15f_foundation"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_battery_gauge_sync_policy.cpp" \
  "$FIRMWARE_DIR/BatteryGaugeSyncPolicy.cpp" \
  -o "$BUILD_DIR/test_battery_gauge_sync_policy"

"$BUILD_DIR/test_battery_gauge_sync_policy"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_vref_policy.cpp" \
  "$FIRMWARE_DIR/VrefPolicy.cpp" \
  -o "$BUILD_DIR/test_vref_policy"

"$BUILD_DIR/test_vref_policy"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_range_math.cpp" \
  "$FIRMWARE_DIR/RangeMath.cpp" \
  -o "$BUILD_DIR/test_range_math"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" \
  "$SCRIPT_DIR/test_auto_range_policy.cpp" \
  "$FIRMWARE_DIR/AutoRangePolicy.cpp" \
  "$FIRMWARE_DIR/RangeMath.cpp" \
  -o "$BUILD_DIR/test_auto_range_policy"

"$BUILD_DIR/test_auto_range_policy"

"$BUILD_DIR/test_range_math"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_battery_id_policy.cpp" \
  "$FIRMWARE_DIR/BatteryIdPolicy.cpp" \
  -o "$BUILD_DIR/test_battery_id_policy"

"$BUILD_DIR/test_battery_id_policy"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_battery_soc_scaler.cpp" \
  "$FIRMWARE_DIR/BatterySocScaler.cpp" \
  -o "$BUILD_DIR/test_battery_soc_scaler"

"$BUILD_DIR/test_battery_soc_scaler"

for board in v15f v20f; do
  define="NHOS_BOARD_$(echo "$board" | tr a-z A-Z)"
  "$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
    -D"$define" \
    -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
    "$SCRIPT_DIR/test_${board}_board_capabilities.cpp" \
    -o "$BUILD_DIR/test_${board}_board_capabilities"

  "$BUILD_DIR/test_${board}_board_capabilities"
done

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_action_button_policy.cpp" \
  "$FIRMWARE_DIR/ActionButtonPolicy.cpp" \
  -o "$BUILD_DIR/test_action_button_policy"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$FIRMWARE_DIR" \
  "$SCRIPT_DIR/test_findme_offer_policy.cpp" \
  "$FIRMWARE_DIR/FindMeOfferPolicy.cpp" \
  -o "$BUILD_DIR/test_findme_offer_policy"

"$BUILD_DIR/test_findme_offer_policy"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$FIRMWARE_DIR" \
  "$SCRIPT_DIR/test_findme_offer_select.cpp" \
  "$FIRMWARE_DIR/FindMeOfferSelect.cpp" \
  -o "$BUILD_DIR/test_findme_offer_select"

"$BUILD_DIR/test_findme_offer_select"

"$BUILD_DIR/test_action_button_policy"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_ws2812_rmt_encoder.cpp" \
  -o "$BUILD_DIR/test_ws2812_rmt_encoder"

"$BUILD_DIR/test_ws2812_rmt_encoder"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_v15f_regressions.cpp" \
  "$FIRMWARE_DIR/Bmm350BridgePolicy.cpp" \
  "$FIRMWARE_DIR/Bmm350I2cTransport.cpp" \
  "$FIRMWARE_DIR/BatteryChargeSafety.cpp" \
  "$FIRMWARE_DIR/MagnetometerSampleCache.cpp" \
  "$FIRMWARE_DIR/MagnetometerSamplePolicy.cpp" \
  "$FIRMWARE_DIR/PacketSensorBlocks.cpp" \
  "$CORE_DIR/PowerStatusJson.cpp" \
  -o "$BUILD_DIR/test_v15f_regressions"

"$BUILD_DIR/test_v15f_regressions"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_v5_runtime.cpp" \
  "$CORE_DIR/PacketV5Codec.cpp" \
  "$FIRMWARE_DIR/BatteryManualProfile.cpp" \
  "$FIRMWARE_DIR/BatteryLedPolicy.cpp" \
  "$FIRMWARE_DIR/BatteryStatusJsonMerge.cpp" \
  -o "$BUILD_DIR/test_v5_runtime"

"$BUILD_DIR/test_v5_runtime"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_calibration_curve.cpp" \
  "$FIRMWARE_DIR/CalibrationCurve.cpp" \
  -o "$BUILD_DIR/test_calibration_curve"

"$BUILD_DIR/test_calibration_curve"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_adc_curve_fit.cpp" \
  "$FIRMWARE_DIR/AdcCurveFit.cpp" \
  -o "$BUILD_DIR/test_adc_curve_fit"

"$BUILD_DIR/test_adc_curve_fit"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_lifetime_policy.cpp" \
  "$FIRMWARE_DIR/LifetimePolicy.cpp" \
  -o "$BUILD_DIR/test_lifetime_policy"

"$BUILD_DIR/test_lifetime_policy"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_clock_core.cpp" \
  "$CORE_DIR/ClockCore.cpp" \
  -o "$BUILD_DIR/test_clock_core"

"$BUILD_DIR/test_clock_core"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_espnow_time_wire.cpp" \
  "$CORE_DIR/EspNowTimeWire.cpp" \
  "$CORE_DIR/EspNowFrame.cpp" \
  -o "$BUILD_DIR/test_espnow_time_wire"

"$BUILD_DIR/test_espnow_time_wire"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_version_compare.cpp" \
  "$CORE_DIR/VersionCompare.cpp" \
  -o "$BUILD_DIR/test_version_compare"

"$BUILD_DIR/test_version_compare" "$SCRIPT_DIR/../spec/fixtures/versions.json"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_usb_frame_codec.cpp" \
  "$CORE_DIR/UsbFrameCodec.cpp" \
  -o "$BUILD_DIR/test_usb_frame_codec"

"$BUILD_DIR/test_usb_frame_codec" "$SCRIPT_DIR/../spec/fixtures/usb_frames.json"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_update_channel.cpp" \
  -o "$BUILD_DIR/test_update_channel"

"$BUILD_DIR/test_update_channel"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_scan_lateness.cpp" \
  -o "$BUILD_DIR/test_scan_lateness"

"$BUILD_DIR/test_scan_lateness"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_app_event_wire.cpp" \
  "$CORE_DIR/AppEventWire.cpp" \
  "$CORE_DIR/PacketV5Codec.cpp" \
  -o "$BUILD_DIR/test_app_event_wire"

"$BUILD_DIR/test_app_event_wire"

# Wire-format fixtures the Desktop and Gateway parse in their own tests: the
# committed file must be exactly what the firmware encoder produces today.
"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/gen_packet_fixtures.cpp" \
  "$CORE_DIR/PacketV5Codec.cpp" \
  "$CORE_DIR/AppEventWire.cpp" \
  "$FIRMWARE_DIR/RangeMath.cpp" \
  -o "$BUILD_DIR/gen_packet_fixtures"

"$BUILD_DIR/gen_packet_fixtures" > "$BUILD_DIR/packets.json"
if ! cmp -s "$BUILD_DIR/packets.json" "$SCRIPT_DIR/../spec/fixtures/packets.json"; then
  echo "spec/fixtures/packets.json is out of date with PacketV5Codec.cpp; regenerate with:" >&2
  echo "  tests_native/.build/gen_packet_fixtures > spec/fixtures/packets.json" >&2
  exit 1
fi
echo "packet fixtures: up to date"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_reply_pacing.cpp" \
  -o "$BUILD_DIR/test_reply_pacing"

"$BUILD_DIR/test_reply_pacing"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  -I"$FIRMWARE_DIR" -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_heavy_pacing.cpp" \
  -o "$BUILD_DIR/test_heavy_pacing"

"$BUILD_DIR/test_heavy_pacing"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$CORE_DIR" \
  "$SCRIPT_DIR/test_setup_portal_logic.cpp" \
  "$CORE_DIR/WifiScanList.cpp" \
  "$CORE_DIR/StaConnectReason.cpp" \
  -o "$BUILD_DIR/test_setup_portal_logic"

"$BUILD_DIR/test_setup_portal_logic"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$FIRMWARE_DIR" \
  "$SCRIPT_DIR/test_app_resources.cpp" \
  "$FIRMWARE_DIR/AppPool.cpp" \
  "$FIRMWARE_DIR/AppLoad.cpp" \
  "$FIRMWARE_DIR/AppShare.cpp" \
  -o "$BUILD_DIR/test_app_resources"

"$BUILD_DIR/test_app_resources"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$FIRMWARE_DIR" \
  "$SCRIPT_DIR/test_sensor_rate_policy.cpp" \
  -o "$BUILD_DIR/test_sensor_rate_policy"

"$BUILD_DIR/test_sensor_rate_policy"

"$CXX" -std=c++17 -Wall -Wextra -Werror -I"$FIRMWARE_DIR" \
  "$SCRIPT_DIR/test_mag_calibration.cpp" \
  -o "$BUILD_DIR/test_mag_calibration"

"$BUILD_DIR/test_mag_calibration"
