# LocalMatch 操作說明

LocalMatch 提供三種語言版本，用於在本機直接執行兩支 Bot 對戰，會自動載入官方 SDK 並在對局結束後輸出 JSON 報告至 `reports/` 資料夾（與 runner 相同目錄）。

| Runner | 對應 Bot | SDK |
|---|---|---|
| `localmatch.py` | Python Bot（`.py`） | `abg.py` |
| `localmatch.rs` | Rust Bot（`.rs`） | `abg.rs` |
| `localmatch.cpp` | C++ Bot（`.cpp`） | `abg.hpp` |

三個 runner 的遊戲引擎、通訊協定、逾時、stderr 擷取與 JSON report 格式完全一致。

## 1. 環境需求

### Python（`localmatch.py`）
- Python 3.10 以上（僅使用標準函式庫，不需額外安裝套件）
- Bot 腳本可直接寫 `from abg import ...`，不需手動複製 `abg.py`

### Rust（`localmatch.rs`）
- 已安裝 `rustc`（支援 `--edition=2021`）
- 先編譯 runner：

```bash
rustc --edition=2021 -O docs/public/localmatch.rs -o localmatch_rs
```

### C++（`localmatch.cpp`）
- 已安裝 `g++`（支援 C++20）
- 需要 POSIX 環境（Linux / macOS / WSL）
- 先編譯 runner：

```bash
g++ -std=c++20 -O2 docs/public/localmatch.cpp -o localmatch_cpp
```

## 2. 基本操作

依序傳入兩支 Bot 的原始碼檔案路徑：

```bash
# Python
python docs/public/localmatch.py <藍方先手.py> <紅方後手.py>

# Rust
./localmatch_rs <藍方先手.rs> <紅方後手.rs>

# C++
./localmatch_cpp <藍方先手.cpp> <紅方後手.cpp>
```

Rust / C++ runner 會先把雙方 Bot 連同對應 SDK 複製到暫存資料夾，以與裁判相同的編譯參數編譯，再執行對戰：

- Rust：`rustc --edition=2021 -O main.rs -o bot`
- C++：`g++ -std=c++20 -O2 main.cpp -o bot`

編譯失敗會直接印出編譯器錯誤並結束（不會產生 report）。

### 指定先後手

先後手由**參數順序**決定：

- **第 1 個參數（`blue_bot`）**：先手（藍方 `b` / `player_one`）
- **第 2 個參數（`red_bot`）**：後手（紅方 `r` / `player_two`）

範例：

```bash
# bot_a 先手（藍方） vs bot_b 後手（紅方）
python docs/public/localmatch.py ./bots/bot_a.py ./bots/bot_b.py
./localmatch_rs ./bots/bot_a.rs ./bots/bot_b.rs
./localmatch_cpp ./bots/bot_a.cpp ./bots/bot_b.cpp

# 交換先後手
./localmatch_rs ./bots/bot_b.rs ./bots/bot_a.rs

# 同一支 Bot 自我對戰
./localmatch_rs ./bots/my_bot.rs ./bots/my_bot.rs
```

> Runner 不會自動掃描資料夾；若有多支腳本，請直接指定要對戰的兩個檔案路徑。

## 3. 指令參數一覽

```text
localmatch <blue_bot> <red_bot> [--sdk-dir DIR] [--timeout SEC] [--output PATH]
```

| 參數 | 必填 | 預設值 | 說明 |
|---|---|---|---|
| `blue_bot` | 是 | — | 先手（藍方）Bot 原始碼路徑 |
| `red_bot` | 是 | — | 後手（紅方）Bot 原始碼路徑 |
| `--sdk-dir` | 否 | 自動偵測 | 手動指定 SDK（`abg.py`／`abg.rs`／`abg.hpp`）所在資料夾 |
| `--timeout` | 否 | `2.0` | 單次初始化或行動回應的逾時秒數 |
| `--output` | 否 | 自動命名 | 自訂輸出檔名（相對路徑會存於 `reports/`）或完整路徑 |

範例：

```bash
./localmatch_rs ./bots/a.rs ./bots/b.rs --timeout 5
./localmatch_cpp ./bots/a.cpp ./bots/b.cpp --output test_run.json
./localmatch_rs ./bots/a.rs ./bots/b.rs --sdk-dir ./my_sdk
```

## 4. SDK 自動載入順序

若未指定 `--sdk-dir`，runner 會依序尋找對應 SDK 檔案：

1. runner 執行檔／腳本所在資料夾
2. `frontend/web-frontend/public/download/`（於專案目錄樹內）
3. `backend/match-judge-service/sdk/<python|rust|cpp>/`（於專案目錄樹內）
4. `docs/public/`（於專案目錄樹內）

- Python runner 會把 SDK 資料夾注入子程序的 `PYTHONPATH`（以及 `PYTHONPATH` 既有內容）。
- Rust runner 會把 `--sdk-dir` 中的 `abg.rs` 與 Bot 一起複製到暫存建置目錄。
- C++ runner 會把 `--sdk-dir` 中的 `abg.hpp` 與 Bot 一起複製到暫存建置目錄。

## 5. 執行結果與 Report 檔案

對局結束後，終端機會印出摘要：

```text
Match ID : local_20261221_225556_005_bot_a_vs_bot_b
Winner   : player_one (board side: b)
Reason   : normal
Ticks    : 49
Report   : .../reports/report_20261221_225556_005_bot_a_vs_bot_b.json
```

Report 預設儲存於 runner 同級的 `reports/` 資料夾（若不存在會自動建立），檔名格式為：

```text
reports/report_<時間戳記>_<藍方檔名>_vs_<紅方檔名>.json
```

JSON 報告主要欄位：

- `winner`：勝方（`player_one`、`player_two`、`draw`）
- `player_one` / `player_two`：雙方陣營與執行的 Bot 路徑
- `games[0].termination_reason`：結束原因（`normal`、`turn_limit`，或判負時的錯誤原因）
- `games[0].replay_frames[0]`：完整對局回放資料（`init`、`log`、`result`）
- `games[0].player_one_stderr` / `player_two_stderr`：雙方 Bot 的 `stderr` 內容（上限 64 KiB）

> Rust / C++ 沙盒沒有網路，也不接受 `Cargo.toml` 或外部 C++ 函式庫；請使用 SDK 與標準庫。

## 6. 常見排錯

- **找不到 SDK**：確認 SDK 檔在預設搜尋路徑之一，或透過 `--sdk-dir` 指定其所在資料夾。
- **Rust / C++ 編譯失敗**：runner 會把編譯器完整錯誤印到終端機；請對照錯誤行號修正 Bot。
- **Bot 報錯或逾時判負**：打開產生的 report JSON，查看 `games[0].termination_reason` 與對應的 `player_one_stderr` / `player_two_stderr` 即可看到完整錯誤與除錯日誌。
- **除錯印出內容**：請使用 SDK 的 `log()`／`eprintln!`／`std::cerr`，避免干擾 `stdout` 協議；這些訊息會自動被記錄到 report 的 `stderr` 欄位中。
- **Rust `Action::move_`**：因 `move` 是 Rust 關鍵字，移動動作需使用 `Action::move_(direction)`。
- **C++ / Rust 編譯較慢**：每場 LocalMatch 都會重新編譯雙方 Bot（與裁判每局重新編譯一致），需要一點等待時間。
