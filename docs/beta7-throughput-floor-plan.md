# v2.12.0-beta.7 計劃：串流送出、IMU、Vref 下限 50 mV、自動量程單一開關

2026-12-22 草案。追蹤器改版（節奏控制、只追蹤正在用的檔位、時段拆小）與 FreeRTOS 分核心**不在本版**。

## 背景（A6DC 與 16D4 實測，beta.6）

**張數**：A6DC 14×13、auto range、目標 60 fps：

| | 自適應關 | 自適應開 |
|---|---|---|
| 掃描 fps | 57.0 | 57.3 |
| 實際送出 | 55.1 | **39.7–40.9** |
| loop 忙碌率 | 99.7% | 99.5% |

自適應開時，排程每秒轉 40.7 輪，送出佇列也是每秒 40.7 次。掃描是急件，每秒插隊 55 次，所以每秒丟 14.4 幀。ring buffer 設成 3 或 5 結果相同。10×10 以下、或目標 ≤ 55 fps 時不丟幀。

CPU 占比（自適應關）：

| 工作 | 占比 |
|---|---|
| scan_stream | 68.6% |
| **imu** | **14.2%** |
| magnetometer | 4.1% |
| stream_queue | 3.7% |
| led | 2.5% |
| range_tracker（自適應開時） | 8.2% |

IMU 每讀一次要 2.48 ms。原因是 BMI270 的 APS（advanced power save）開著，`bmi2_get_regs` 每次存取暫存器後都固定等 450 µs（`bmi2.c`）。

**下限**：
- 16D4 的 Rfb 約 19.8 kΩ，Vref 最低 100 mV，算出 R_min ≈ 100 mV × 19.8 kΩ / 2.9 V ≈ 680 Ω。
- beta.6 的抖動是 ±32 碼（±25.8 mV），`writeOffsetCodes` 在下限時會把整段三角波推到 100–151.6 mV。飽和邊緣看的是最高點，所以實際下限約 1 kΩ。使用者量到的約 820 Ω。

## 改動

### F1 串流送出跟著掃描走（保留 ring buffer）

- 每次掃描後（包括插隊的那次），立刻讓送出佇列跑一次。
- 每次呼叫時，只要 transport 可用、送出成功，就繼續送，直到佇列清空。設一個保險上限：一次最多送佇列深度那麼多幀。
- ring buffer 的角色不變：WiFi 未連線、`endPacket` 失敗、或空中時間讓給 OTA／控制回應時，幀留在緩衝裡，之後再送。滿了才丟最舊的。
- ESP-NOW 與 USB 走同一條路徑。ESP-NOW 已有 AirtimeArbiter 的閘門，不變。
- 檔案：`newhorizons_os.ino`（`scanAndStreamIfDue`、`sendQueuedPacketIfAny`、Scheduler 的急件路徑）、`MatrixScanner::sendQueuedPacket`（改成 drain，回傳送出幾幀）。
- 狀態：`scan_health` 加 `queue_drained_max`（單次送出的最多幀數）。

### F2 IMU 關掉 APS

- `ImuDriver::configure_sensor(bmi2_dev*)` 在 library 設定之後呼叫 `bmi2_set_adv_power_save(BMI2_DISABLE, dev)`。
- 預期每讀一次從 2.48 ms 降到約 0.3 ms，IMU 的 CPU 從 14% 降到約 2%。
- 耗電：BMI270 從 APS 改成 normal mode，增加量在數百 µA 以內，跟整塊板子比可以忽略。
- 適用所有使用 BMI270 的板子（v1.5.F／v2.0.F 等）。GCU 的 BMI270＋BMM150 也是同一個驅動，一起受益。
- 驗證：`imu.last_read_duration_us`、`measured_rate_hz` 不變，靜止讀數不變。

### F3 Vref 下限 50 mV

1. `VrefPolicy.h`：`kVrefMinMv` 從 100 改成 50。`set_vref`、`vref_sweep` 的下限跟著改。
2. **校正表格點**（`ControlCommandsConfig.cpp` 的 `kGridMv`）：現在 11 點加上頂點，剛好是 `kCalTableMaxPoints` = 12。
   - 把 125 換成 50，改成 `{50, 100, 150, 200, 250, 330, 450, 550, 700, 1000, 1400}` 加上頂點。
   - 存檔格式不變。
   - 舊的表（從 100 開始）繼續有效。
3. **auto range 的下限取校正表的第一點**：`autoRangeCeilingMv(...)` 與 `in.floorMv` 改成 `max(kVrefMinMv, calPointsMv_[0])`。沒重新校正的板子停在 100 mV，不會外推到表格以外。
4. **下限附近縮小抖動，不再往上推**：
   - `writeOffsetCodes` 碰到下限時，不再整段往上推，改成把幅度縮到 `min(32, (base − floor) / 碼)`。所以在 50 mV 時是 0，Vref 剛好就是 50 mV。
   - 上限（2000 mV）維持 beta.5 的做法，整段往下推，因為那裡訊號小，需要抖動。
   - 理由：會用到下限的，都是快要飽和的大訊號。1–2 mV 的 ADC 週期殘差，在數百 mV 的訊號上只占 < 0.5%。
   - 抖動幅度較小時，`kSlopeBlendHiMv` 也要跟著當下的幅度變小（現在是常數 25.8 mV）。
5. **HDR**：HDR 的重讀層會用到更低的檔位，這一層也會用到 50 mV。需確認 HDR 的層數與預算沒有被寫死成 100 mV。
6. **追蹤器**：多一個檔位（50 mV），可用的檔位少一個 125 mV，總數不變，追蹤負擔不變。
7. 預期下限（Rfb 19.8 kΩ）：R_min ≈ 50 mV × 19.8 kΩ / 2.9 V ≈ **340 Ω**。

### F4 自動量程單一開關

- **韌體**：
  - `set_readout`／`set_range` 設 `mode: "auto"` 時，自動把 `adaptive` 設成 true。
  - auto 模式下送 `adaptive: false`，回錯誤 `range_auto_requires_adaptive`，比照 `range_conductance_required`。
  - 固定 Vref 的電導模式維持現在的獨立開關，論文實驗的 `ar_step.py` 不受影響。
- **UI**（三端同步，開關只改草稿，按「套用」才生效）：
  - 一個「自動量程」開關，說明文字寫明「含即時基線追蹤」。
  - 單獨的自適應讀出開關移到「開發人員選項」，只在固定 Vref 時才顯示。
  - Desktop `VisualizationPage.tsx`／`VrefPanel.tsx`、Studio `VrefCards.tsx`、Pocket `DeviceScreen.tsx`。
- **UI 的 Vref 最小值**：`MIN_VREF_MV` 改成 50（Desktop `VrefPanel.tsx`、Studio `VrefCards.tsx`、Pocket 若有就一起改）。滑桿的安全區段（`share`）跟著重算。
- 文件：`spec/commands.md`、`spec/config.md` 用 `gen_spec_docs.py` 重新產生；`docs/adaptive-readout.md` 補上 F1–F4 的說明。

## 不做（這一版）

- 追蹤器節奏控制：目標 30 fps 時，追蹤時段仍然全部是強制的。
- 只追蹤正在用的檔位、時段拆小。
- FreeRTOS 分核心。
- magnetometer（4%）、led（2.5%）的耗時。

## 測試

### 原生／單元
- `tests_native`：
  - 抖動幅度在下限附近縮小（base = floor 時幅度為 0）。
  - 上限附近仍然整段往下推（beta.5 的測試保留）。
  - `kSlopeBlendHiMv` 隨幅度變化。
  - auto 的下限取 `max(50, 表格第一點)`。
- 送出 drain 的邏輯，若可抽成純函式就加測試。
- Python `tests/`，以及 Desktop、Studio、Pocket 各自的 build 和既有測試。

### 實機（A6DC，充電中可以）
1. **張數**：`fps_sweep.py sizes 4x4,8x8,10x10,14x13 60,55,50,45`，跟 beta.6 的結果（`90DA725CA6DC/20261222_025949_fps_sweep_sizes`）比較。
   - 目標：14×13、自適應開、目標 60 時，**送出 ≥ 55 fps、丟幀 0**。
   - 每秒最低 fps、無效格比例不能變差。
2. **IMU**：`last_read_duration_us` < 0.5 ms；`measured_rate_hz` 跟 beta.6 一樣；靜止讀數不變。
3. **排程**：`ticks/s` ≥ fps；`stream_queue` 的 `queue_drained_max` 偶爾 > 1，表示 drain 有發揮作用。

### 實機（下限，需要電池、不接 USB）
1. 選一塊板子重新校正（`rfb_measure`）。校正前先用 `calibration_dump` 備份舊的表。
   - 16D4 的論文數據都是用舊的表量的。建議用 **A6DC 或 7960**，16D4 留著不動。
2. 準備小電阻：
   - 750 Ω、1 kΩ（板上已有）。
   - 470 Ω、220 Ω：新焊，或用並聯湊出，例如 1 kΩ ∥ 1 kΩ = 500 Ω、750 Ω ∥ 750 Ω = 375 Ω。
3. 每顆照 `ar_step.py` 的方式量：DMM 量前、板子、DMM 量後。auto range 開著，同時看：
   - 準確度：|誤差| 中位數，參考 1M 的 ≤ 5%。
   - 飽和的邊界：在 50 mV 下仍不飽和的最小電阻。
4. 再用筆帽壓感測器點位，看 auto range 會不會降到 50 mV、讀值的狀態是不是正確（超出量程時應該標成 2）。

## 發布

- 韌體 `v2.12.0-beta.7`（beta 通道，五塊板子），三語 notes。
- Desktop／Studio／Pocket 在 UI 改動（F4）完成後一起發布 beta。
- 論文：beta.6 的電阻測試結果不受影響（固定 Vref、`ar_step.py`）。下限的結果如果要放進論文，要另外寫成新版的探索性結果。
