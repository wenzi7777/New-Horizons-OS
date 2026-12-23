# 自動量程 v2:檔位、表預測、提前降檔、同幀重讀(HDR)

狀態：已實作(2026-12-15,韌體 v2.11.0 預定),使用者選定範圍「核心 A–D、F、G + HDR(E)」。程式:`AutoRangePolicy.h/.cpp`(決策)、`RangeCompensator`(v2 狀態、重讀、TLV)、`MatrixScanner::scanIntoPacketPayload`(讀 → 重讀 → 濾波/校正)、`VrefManager::writeTransientMv/restoreDac`;測試 `tests_native/test_auto_range_policy.cpp`;模擬 `tools/autorange_sim/`。
適用:TIA-CTL v2.0.F(`NHOS_BOARD_HAS_DAC_VREF`),電導模式下的 auto。其他板子不受影響。

## 0. 現行(v2.10.1)與問題

現行規則(`autoRangeNextVrefMv`):一幀內所有有 Rfb 的列取最高原始 mV 當峰值;≥ 3000 mV 視為飽和 → 下一幀降到 150(仍飽和到 100),再一步跳到峰值 1600;5 s 無飽和且窗口滿 5 s 才升，每步 ×1.25,目標峰值 2000。

問題:
1. 回升慢:150 → 2000 約 12 步 × 5 s ≈ 1 分鐘(pilot 上限 700 時 16–20 s)。
2. 預測假設 Vout ∝ Vref,忽略基線 B 的非比例部分(論文機制 ①)。
3. Vref 連續，讀數都在表格點之間內插;E1 驗證不到 auto 實際用的點。
4. 只在碰 rail 後反應，且一律先降到 150。
5. 不同 Rfb 的列直接比 mV。
6. 飽和格仍輸出(偏低的)電導，沒有逐格旗標。
7. 共用激勵：一個重壓點把整個矩陣拖到低 Vref,所有輕觸點都在誤差最大的區域讀。

## 1. 檔位(A)

- 檔位 = 該板校正表的 Vref 點(v2.9 起 12 點:100、125、150、200、250、330、450、550、700、1000、1400、2000),只取 ≤ auto 上限(strap 上限與表頂的較小者)的點。
- auto 只用檔位，不用中間值 → 讀數直接用表格點，沒有內插;E1 量的網格包含所有檔位。
- 相鄰比 1.2–1.43。

## 2. 表預測(B)

對每一格，主讀數未截斷時，用韌體已算出的電導 G(µS)預測它在檔位 g' 的輸出:

    Vout_pred(r, g') = B_r(g') + G · (C_r(g') − B_r(g')) / 100 µS

B、C 取該列原始(未線性化)表值;C 外推點照用。每幀只需每列的最大 G(未截斷格)與截斷旗標，加上每格上一幀的 G(重讀預測用，§5)。
「列峰值預測」P(g') = max_r Vout_pred(r, g')。這取代「峰值 × 目標/峰值」的比例律。

## 3. 主檔位的規則(B、C、D)

常數(皆可用 `set_range` 的 `auto_policy` 調整，§7):
- T = 2400 mV(目標峰值;模擬顯示 2000 永遠用不到 2000 檔，因為 2000 檔的基線 B 本身就約 1984 mV)、T_settle = 1600 mV(截斷後回跳的目標)
- P_hi = 2700 mV(提前降檔 / 需要重讀的門檻)
- 截斷 = 3000 mV(`kSaturationMv`,不變)
- T_hold = 1000 ms、每次最多升 2 檔

每幀(讀過一幀新檔位後)依序:
1. **截斷**(主掃描有格 ≥ 3000 mV,而且這些格沒被同幀重讀救回 —— HDR 關或超出預算):同現行，降到 150 檔，仍截斷降到 100 檔;下一幀用表預測跳到 P ≤ T_settle 的最高檔。
2. **提前降檔**(沒截斷但某格 > P_hi,或 P(目前檔) > P_hi):下一幀直接到 P ≤ T 的最高檔。
3. **升檔**:T_hold 內沒有 1、2 發生，且這段時間的峰值窗口預測 P(g+1) ≤ T:升到 P ≤ T 的最高檔，最多 +2 檔;之後再等 T_hold。
4. 其他:不動(檔位間距本身就是遲滯)。

估計:150 → 2000(9 檔)約 4–5 s;漸進加壓在碰 rail 前就降檔。

## 4. 同幀重讀 HDR(E)

目的：讓主檔位服務多數輕觸格，重壓格在同一幀改用較低檔位重讀，所以不掉資料，也不把整個矩陣拖到低 Vref。

**選主檔位(HDR 開)**:§3 的 P 改為「排除重讀格後」的峰值。重讀格 = 在主檔位預測或實測 > P_hi 的格。主檔位取最高的檔 g,使得需要重讀的 column 數 ≤ K_cols(預設 4,`hdr_max_cols`);超過就降主檔位(退化為 §3)。

**一幀的流程**:
1. 主掃描(不變):每格讀一次;記下截斷或 > P_hi 的格。
2. 重讀第 1 層 L1:檔位 = 讓這些格(用上一幀 G 預測;沒有上一幀資訊的用 150 檔)預測都 ≤ T 的最高檔。DAC 設到 L1,等 1 ms(`kVrefSettleUs`),逐個有重讀格的 column:拉低 column、等 `settleUs_`、只讀那些列(同樣的取樣數)、放開。
   **有格截斷的 column 整條重讀**(v2.12.1):截斷那一列的放大器不再把輸入維持在 Vref,會經每列 10 kΩ 校正電阻的共同節點(校正關閉時浮接)拉偏同一 column 的其他列;只重讀重格時，旁邊的空格留下假讀數(16D4:10 kΩ 在 2000 mV 時 2 µS,470 Ω 在 200 mV 時 4 µS)。重讀檔位仍只由重格決定;> P_hi 但沒截斷的 column 不受影響，只重讀該格。上一幀已知會截斷(表預測 > 3150 mV)的 column,這一幀不在主檔位讀，整條只在重讀檔位讀一次(`clippedColumns`/`skipColumn`),所以穩定後不多花時間;只有剛開始截斷的那一幀讀兩次(每條約 +1 ms)。讀兩次時背景基線追蹤排不進 fps 下限(45),進入自動量程的穩定時間由 1.2 s 變成 1.7 s。D13 例外，一律先在主檔位讀(漏電補償要用)。
3. 重讀第 2 層 L2(只在 L1 仍有格截斷時):100 檔，同樣流程。
4. 下一幀開始前 DAC 回主檔位(現有的 `waitVrefSettled` 處理)。
5. L2 仍截斷的格標為「超出量程」(code 3)。

**每格最後的值**:主掃描值或重讀值(取最後一次未截斷的),之後才做濾波、校正曲線、寫進 payload;raw_adc 區塊放同一次讀數的原始 mV。重讀格不做 GPIO45 漏電補償(v2.0.F 預設關)。

**代價**:每層約 1 ms(Vref 建立)+ 每個 column(settle + 重讀列數 × 取樣)。K_cols = 4 時每幀最多約 +4–6 ms;E10 報實測。

**預算超出時**:主檔位降(§3),不丟任何格。

## 5. 每格的記憶

`float lastG_[kMaxSensors]`(約 800 B):每格最近一次未截斷的 G,重讀層選檔用。主檔位變動或 HDR 關時仍保留。

## 6. 線上格式(F)

**range TLV(0x02,不變長度)**:`flags` 新增
- `0x02 hdr`:HDR 開
- `0x0C` 兩位元，這一幀之後的檔位決策：0 保持、1 截斷降檔、2 提前降檔、3 升檔
- `saturated_rows` 改為「有超出量程格(code 3)的列」;HDR 關時同現行(截斷列)

**新 TLV `range_cells`(0x03)**,只在某格不是 code 0 時才送:
- `levels` u8(1–2),`vref_mv` u16 × levels(L1、L2)
- 每格 2 位元(列優先，格數 = 封包的 rows × cols,不足 1 byte 補 0):0 主檔位、1 L1、2 L2、3 超出量程(值是下限)
- v2.0.F 14 × 14:2 + 1 + 4 + 49 = 56 B;range TLV 10 B;extension 預算 128 B,app 事件用剩下的(不夠就等下一幀，現行規則)

**相容性**:現行 Desktop 的 parser 在不知道 sensor 數時，用「所有 TLV 都認得」推斷格數，遇到新類型會失敗;知道 sensor 數時跳過未知類型。所以 Desktop、TS engine(Studio/Pocket/headless)要同時更新;舊版只在 HDR 實際發生的幀可能失敗。韌體 notes 寫明搭配版本。

**錄製 CSV**:新增 `hdr_levels`(例如 `330;100`)與 `cell_codes`(每格 2 位元的十六進位字串，全 0 時空白);`.nhraw` 照原樣存封包。

## 7. 參數與消融(G)

`set_range {auto_policy:{...}}`,存 NVS,`status.range.auto_policy` 回報:
- `gears`: `table`(預設)| `continuous`(現行)
- `predict`: `table`(預設)| `proportional`(現行)
- `target_mv` 2000、`settle_target_mv` 1600、`predrop_mv` 2600(0 = 關)、`hold_ms` 1000、`max_raise_gears` 2
- `hdr`: true(預設)、`hdr_max_cols` 4
- `legacy: true` = 完整 v2.10.1 行為(連續、比例、5 s × 1.25、無 HDR),論文對照用

`status.range` 新增計數：各決策次數、HDR 幀數、重讀格數、超出量程格數、最近一幀的重讀時間(µs)。

## 8. 模擬器(實作前先做)

決策邏輯放在純 C++(`AutoRangePolicy.h/.cpp`,不依賴 Arduino),韌體與原生模擬器共用同一份程式:
- `tests_native/autorange_sim.cpp`:讀「每幀每格真實 G」的 CSV + 該板的校正表 JSON,模擬讀出(Vout = B + G·(C − B)/100,加 ADC 雜訊、3100 mV rail),逐幀跑策略，輸出每幀的檔位、各格讀到的 G、code、決策。
- 軌跡來源:12/2 錄製(`20261202_autorange_v250/stream.csv` 的 p 欄，只取未截斷幀)+ 合成軌跡(慢加壓、快重壓、單點重壓 + 其他輕觸、卸載)。
- 指標：資料遺失格幀比例、輕觸格(G < 某值)在 < 330 mV 讀的時間比例、卸載後回到上限的時間、每格讀值相對真值的誤差(含表誤差模型)、平均額外掃描時間。
- 比較 `legacy`、v2(無 HDR)、v2 + HDR;結果定預設參數，也作論文的策略比較圖。

## 8.1 模擬結果(2026-12-15)

`tactile-shear-experiment/recordings/paper_autorange/analysis/autorange_sim_20261215/README.md`:

| 情境 | legacy | v2 | v2 + HDR |
|---|---|---|---|
| 從 330 回升 | 25 s 仍只到 1008 | 3.0 s 到 2000 | 同 v2 |
| 單點重壓時輕觸格在 < 330 mV 讀的比例 | 87 % | 39 % | 0 % |

- 比例預測與表預測在 16D4 上沒有可量測的差別：消融時報告為 null result。
- HDR:有重讀的幀多 1.5–1.7 ms,最多約 2.9 ms(模擬，耗時常數取自 16D4 實測)。實測(2026-12-15,v2.11.0-beta.0):一層重讀 2 格 1.66 ms、4 格 1.80 ms、9 格 2.14 ms;組成為每層 1 ms RC 穩定 + 190 µs I2C 寫 DAC,加一次寫回 190 µs,每格 70 µs;最長掃描 13.2 ms/16.67 ms,0 次超時。狀態欄位 `hdr_sum_ms`、`hdr_sum_dac_ms`、`hdr_levels`、`hdr_max_us`。

## 9. 測試

- 原生：檔位選擇、表預測、三條規則、HDR 層選擇、預算退化、code 編碼、TLV 編碼長度、legacy 與現行一致(拿 v2.10.1 的 `autoRangeNextVrefMv` 測試案例)。
- parser:Desktop `packet_parser.py`、TS `packetParser.ts`、`spec/fixtures/packets.json` 新增含 `range_cells` 的封包;錄製的 Python/TS 差分測試。
- 實機(使用者):輕觸 + 單點重壓同時存在時，輕觸格的檔位與讀值;回升時間;掃描時間。
