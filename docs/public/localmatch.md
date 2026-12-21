# LocalMatch 操作說明

`localmatch.py` 用於在本機直接執行兩支 Python Bot 對戰，會自動載入官方 SDK（`abg.py`）並在對局結束後輸出 JSON 報告至同級的 `reports/` 資料夾。

## 1. 環境需求

- Python 3.10 以上（僅使用標準函式庫，不需額外安裝套件）
- Bot 腳本可直接寫 `from abg import ...`，不需手動複製 `abg.py`

## 2. 基本操作

在專案根目錄或 `docs/public` 目錄下執行，依序傳入兩支 Bot 的 `.py` 檔案路徑：

```bash
python docs/public/localmatch.py <藍方先手.py> <紅方後手.py>
```

### 指定先後手

先後手由**參數順序**決定：

- **第 1 個參數（`blue_bot`）**：先手（藍方 `b` / `player_one`）
- **第 2 個參數（`red_bot`）**：後手（紅方 `r` / `player_two`）

範例：

```bash
# bot_a 先手（藍方） vs bot_b 後手（紅方）
python docs/public/localmatch.py ./bots/bot_a.py ./bots/bot_b.py

# 交換先後手：bot_b 先手 vs bot_a 後手
python docs/public/localmatch.py ./bots/bot_b.py ./bots/bot_a.py

# 同一支 Bot 自我對戰
python docs/public/localmatch.py ./bots/my_bot.py ./bots/my_bot.py
```

> `localmatch.py` 不會自動掃描資料夾；若有多支腳本，請直接指定要對戰的兩個檔案路徑。

## 3. 指令參數一覽

```text
python docs/public/localmatch.py <blue_bot> <red_bot> [--sdk-dir DIR] [--timeout SEC] [--output PATH]
```

| 參數 | 必填 | 預設值 | 說明 |
|---|---|---|---|
| `blue_bot` | 是 | — | 先手（藍方）Python Bot 檔案路徑 |
| `red_bot` | 是 | — | 後手（紅方）Python Bot 檔案路徑 |
| `--sdk-dir` | 否 | 自動偵測 | 手動指定 `abg.py` 所在資料夾 |
| `--timeout` | 否 | `2.0` | 單次初始化或行動回應的逾時秒數 |
| `--output` | 否 | 自動命名 | 自訂輸出檔名（相對路徑會存於 `docs/public/reports/`）或完整路徑 |

範例：

```bash
# 放寬單步逾時至 5 秒，方便本機除錯
python docs/public/localmatch.py ./bots/a.py ./bots/b.py --timeout 5

# 指定輸出檔名（會寫入 docs/public/reports/test_run.json）
python docs/public/localmatch.py ./bots/a.py ./bots/b.py --output test_run.json

# 指定自訂的 abg.py 資料夾
python docs/public/localmatch.py ./bots/a.py ./bots/b.py --sdk-dir ./my_sdk
```

## 4. SDK 自動載入順序

若未指定 `--sdk-dir`，`localmatch.py` 會依序尋找 `abg.py` 並自動注入子程序的 `PYTHONPATH`：

1. `docs/public/`（與 `localmatch.py` 同目錄）
2. `backend/match-judge-service/sdk/python/`
3. `frontend/web-frontend/public/download/`

## 5. 執行結果與 Report 檔案

對局結束後，終端機會印出摘要：

```text
Match ID : local_20261221_225556_005_bot_a_vs_bot_b
Winner   : player_one (board side: b)
Reason   : normal
Ticks    : 49
Report   : ...\docs\public\reports\report_20261221_225556_005_bot_a_vs_bot_b.json
```

Report 預設儲存於與 `localmatch.py` 同級的 `reports/` 資料夾（若不存在會自動建立），檔名格式為：

```text
docs/public/reports/report_<時間戳記>_<藍方檔名>_vs_<紅方檔名>.json
```

JSON 報告主要欄位：

- `winner`：勝方（`player_one`、`player_two`、`draw`）
- `player_one` / `player_two`：雙方陣營與執行的 Bot 路徑
- `games[0].termination_reason`：結束原因（`normal`、`turn_limit`，或判負時的錯誤原因）
- `games[0].replay_frames[0]`：完整對局回放資料（`init`、`log`、`result`）
- `games[0].player_one_stderr` / `player_two_stderr`：雙方 Bot 透過 `self.log(...)` 或例外輸出的 `stderr` 內容（上限 64 KiB）

## 6. 常見排錯

- **找不到 `abg.py`**：確認 `abg.py` 在預設搜尋路徑之一，或透過 `--sdk-dir` 指定其所在資料夾。
- **Bot 報錯或逾時判負**：打開產生的 report JSON，查看 `games[0].termination_reason` 與對應的 `player_one_stderr` / `player_two_stderr` 即可看到完整的錯誤堆疊與除錯日誌。
- **除錯印出內容**：在 Bot 中請使用 `self.log(...)` 輸出除錯訊息（避免干擾 `stdout` 協議），這些訊息會自動被記錄到 report 的 `stderr` 欄位中。
