# Bot 開發新手教學（含多語言除錯 Log 指南）

這份教學帶你從零寫出第一支可上場對戰的 Bot，並重點介紹如何在 **Python、JavaScript、C++、Rust** 四種語言中撰寫**安全、好讀、不爆容量**的除錯 Log，讓你能搭配回放快速調校策略。

更完整的規則與 API 細節請參考：

- 遊戲規則與通訊協定：[`rule.md`](./rule.md)
- 官方 SDK 完整 API 對照：[`sdk.md`](./sdk.md)
- Python 本機對戰工具：[`localmatch.md`](./localmatch.md)

---

## 1. 遊戲重點與上手流程

### 遊戲核心規則（30 秒速讀）

- **獲勝條件**：搶先讓己方任一單位走進對手出生點三格之一：`(12, 2)`、`(12, 3)`、`(12, 4)`。滿 **100 輪**仍未分勝負則平手。
- **棋盤與視角**：**7 列 × 13 行**（`x = 0..12`、`y = 0..6`），四角各挖空 2 格（`x = 0` 或 `12` 時只允許 `y = 2..4`）。無論藍方或紅方，你收到的棋盤**永遠是左往右進攻的己方視角**（紅方由裁判自動旋轉 180°）。
- **選角與行動**：每局從 6 種角色（`th`、`tw`、`la`、`pu`、`ta`、`ma`）選出 **3 個不重複**的角色：
  - `th`：每回合行動 2 次，**只能 `move`**（不能攻擊）。
  - `tw`：開局自動分裂為 `tw0` 與 `tw1`，讓你場上共有 4 個單位。
  - `la`：`attack` 為前方 4 格十字 AoE。
  - `pu`：額外擁有 `pull`（拉直線 2~3 格內第一個單位）。
  - `ta`：額外擁有 `push`（推面前 1 格單位最多 2 格）。
  - `ma`：額外擁有 `explosion`（延遲 2 回合引爆 3×3，詠唱期間被移動或死亡會中斷）。
- **限制與判負**：所有攻擊與技能**不分敵我**；初始化與每次行動的逾時皆為 **2 秒**；程式拋出未捕捉例外、逾時、或呼叫角色禁用動作都會直接判負。

### 網頁平台開發流程

1. **（選用）下載本機開發用 SDK**：在網頁 **DOWNLOAD** 頁面下載對應語言的 `abg.py`、`abg.js`、`abg.hpp` 或 `abg.rs`，方便在本機編輯器取得型別提示與測試。**上傳 Bot 時不需要附帶 SDK**，裁判執行時會自動放進沙盒的 `/workspace/`。
2. **建立並貼上 Bot**：到 **MY BOTS** 點選新增，填寫名稱（1–50 字元）、選擇語言（`PYTHON` / `JAVASCRIPT` / `C++` / `RUST`），貼上單一檔案原始碼（上限 **1 MiB**）。
3. **發起對戰與除錯**：到 **MATCHES** 建立對局（可跟自己或其他玩家對打）。對局結束後：
   - 點 **WATCH REPLAY** 觀看畫面回放。
   - 在對局詳情頁（`MATCH DETAIL`）下方的 **`GAMES`** 區塊，點開 **`PLAYER ONE STDERR`** 或 **`PLAYER TWO STDERR`** 即可看到你印出的除錯 Log。

---

## 2. 支援語言與 SDK 差異

| 語言 | 入口檔名 | 沙盒自動注入 | 載入方式 | SDK 特色與注意事項 |
| --- | --- | --- | --- | --- |
| **Python** | `main.py` | `/workspace/abg.py` | `from abg import ...` | 內建 BFS（`shortest_path_to_goal`、`find_path`）、`can_move`、`attack_targets` 等輔助；沙盒已預裝 `numpy`。 |
| **JavaScript** | `main.js` | `/workspace/abg.js` | `const { ... } = require("./abg.js")` | 與 Python 相同，提供完整路徑與攻擊輔助（camelCase 命名）；`chooseUnits` 與 `onAction` 必須為**同步函式**。 |
| **C++** | `main.cpp` | `/workspace/abg.hpp` | `#include "abg.hpp"` | **精簡版 SDK**，只含通訊、棋盤解析、基本查詢與動作驗證；尋路與攻擊範圍需自行實作。裁判以 `g++ -std=c++20 -O2 -pipe -o main main.cpp` 編譯（10 秒逾時）。 |
| **Rust** | `main.rs` | `/workspace/abg.rs` | `mod abg;` / `use abg::*;` | 完整 SDK（含 BFS、幾何輔助與 base64 模型權重解碼）；只使用標準庫，無 Cargo crate。裁判以 `rustc --edition=2021 -O -o main main.rs` 編譯（20 秒逾時）。 |

> 所有語言寫法架構一致：繼承 `Bot`，實作選角（`choose_units` / `chooseUnits`）與決策（`on_action` / `onAction`），最後呼叫 `run()`。

---

## 3. ★ 核心重點：如何在程式裡寫好用又安全的 Log

寫 Bot 最常見的痛點是「看回放發現角色走歪了，卻不知道當時程式為什麼這樣判斷」。只要加上結構化 Log，一場對局每一步的思考過程都能一目了然。

### 3.1 務必使用 SDK 的 `log()`，不要直接寫入 `stdout`

Bot 與裁判是透過 `stdin` / `stdout` 交換選角與操作指令的。Python／JavaScript／C++ SDK 在回呼期間會暫時把 `stdout` 重新導向到 `stderr`，但 Rust SDK 不會重導向 `println!`；只要不小心印到 `stdout`，就可能污染協定直接判負。請一律使用 `Bot` 內建的 `log()` 或語言對應的 stderr 輸出：

| 語言 | 呼叫方式 | 說明 |
| --- | --- | --- |
| Python | `self.log(msg)` | 支援多參數 `self.log(*values)`，底層寫入 `sys.stderr`。 |
| JavaScript | `this.log(msg)` | 支援多參數 `this.log(...values)`，底層寫入 `process.stderr`。 |
| C++ | `log(msg)` | 參數為 `const std::string&`，底層寫入 `std::cerr`。 |

### 3.2 加上 64 KiB 容量保護（`safeLog`）

裁判（與 `localmatch.py`）對每位玩家的 `stderr` 最多保留 **64 KiB（65,536 bytes）**。如果每步印太多，超過上限後的訊息會被截斷——最麻煩的是若程式在後半場拋出例外，連報錯堆疊（stack trace）都會看不到。

實戰建議：

- 在 Bot 裡包一層 **`safeLog()`**，把上限設為 **`58 * 1024` bytes（58 KiB）**，刻意預留約 6 KiB 給例外訊息或系統警告。
- 每次輸出前計算 **UTF-8 位元組長度 + 1（換行字元 `\n`）**，一旦會超過預算就直接跳過不印。
- 在 `chooseUnits()` / `choose_units()` 開頭重設 `loggedBytes = 0` 與 `stepCount = 0`。

### 3.3 推薦的單行結構化 Log 格式

把每一步決策濃縮成**一行固定格式**，不但省容量，還非常方便對照回放與搜尋關鍵字：

```text
init [v1.0]: th tw la
[#1] th@(0,2) hp=3 -> move right | bfs | E:th(12,2)3,tw0(11,3)3,tw1(12,3)3,ma(12,4)3
[#2] tw0@(1,3) hp=3 exp=2 -> move up | esc | E:th(10,2)3,tw0(11,3)3,ma(12,4)3
[#3] la@(3,4) hp=2 -> attack right | atk | E:th(5,4)2,tw0(9,3)3
```

每個欄位的意義：

1. **`init [版本號]: ...`**：開局印出目前 Bot 版本與選角，避免搞混平台上跑的是舊版還是新版程式碼。
2. **`[#步數]`**：第幾次進入 `onAction`，方便追蹤對局進度。
3. **`單位@(x,y) hp=血量`**：當前行動單位是誰、站在哪一格、剩幾滴血。
4. **`exp=倒數`**（選配，有標記才印）：腳下若在 `ma` 的 `explosion` 3×3 範圍內，顯示最短引爆倒數（`1` 代表下回合就炸）。
5. **`-> <指令>`**：呼叫 SDK 的 `action.to_command(unit.name)`（JS/C++ 為 `action.toCommand(unit.name)`），印出實際送給裁判的指令字串。
6. **`| <決策標籤>`**：用簡短代號記錄走進了哪個分支，例如 `win`（直接進終點）、`esc`（躲爆炸）、`kill`（收頭）、`atk`（攻擊）、`bfs`（尋路推進）、`fallback`（保底動作）。
7. **`| E:...`**：精簡列出所有敵方單位 `名稱(x,y)血量`（若場上無敵人則印 `none`），讓你不用切換視窗就能看懂當下的敵我站位。

### 3.4 多語言 Log 相關 API 速查表

| 需求 | Python | JavaScript | C++ |
| --- | --- | --- | --- |
| 取得單位名稱字串 | `unit.name.value` | `unit.name`（本身即字串） | `abg::toString(unit.name)` |
| 取得爆炸標記倒數 | `m.remaining_turns` | `m.remainingTurns` | `m.remainingTurns` |
| 取得動作指令字串 | `action.to_command(unit.name)` | `action.toCommand(unit.name)` | `action.toCommand(unit.name)` |
| 取得動作指令字串（Rust） | — | — | `action.to_command(unit.name)`（回傳 `Result<String, String>`） |
| 計算 UTF-8 byte 長度 | `len(msg.encode("utf-8")) + 1` | `Buffer.byteLength(msg, "utf8") + 1` | `msg.size() + 1` |
| 計算 UTF-8 byte 長度（Rust） | — | — | `msg.len() + 1` |
| 寫入 stderr | `self.log(msg)` | `this.log(msg)` | `log(msg)` |
| 寫入 stderr（Rust） | — | — | `self.log(msg)` 或 `eprintln!("{msg}")` |

---

## 4. 多語言完整新手範本（可直接上傳執行）

以下 Python／JavaScript／C++ 三份範例具備相同的新手基礎邏輯（Rust 可直接參考 `rule.md` §7.4 與 `sdk.md` §2.4）：

1. 鄰格就是對手出生點且為空格 → **直接衝線獲勝**（`win`）
2. 腳下有即將引爆的 `explosion`（`exp == 1`）→ **優先移向安全格**（`esc`）
3. 非 `th` 單位且能打到敵人 → **攻擊敵人**（`kill` / `atk`）
4. 否則朝對手出生點前進（`bfs` / `step`），並每步輸出結構化 `safeLog`。

### 4.1 Python (`main.py`)

```python
from abg import (
    Action,
    Bot,
    Direction,
    GOAL_POSITIONS,
    GameState,
    Unit,
    UnitCode,
    UnitName,
)

BOT_VERSION = "v1.0"
MAX_LOG_BYTES = 58 * 1024  # 預留約 6 KiB 給例外堆疊（裁判上限 64 KiB）
DIRS = (Direction.RIGHT, Direction.UP, Direction.DOWN, Direction.LEFT)


def min_explosion_at(state: GameState, pos) -> int:
    markers = state.explosion_markers_at(pos)
    cds = [m.remaining_turns for m in markers if m.remaining_turns > 0]
    return min(cds) if cds else 0


class MyBot(Bot):
    def __init__(self) -> None:
        self.logged_bytes = 0
        self.step_count = 0

    def safe_log(self, msg: str) -> None:
        size = len(msg.encode("utf-8")) + 1  # +1 計算換行符號
        if self.logged_bytes + size > MAX_LOG_BYTES:
            return
        self.logged_bytes += size
        self.log(msg)

    def choose_units(self) -> list[UnitCode]:
        self.logged_bytes = 0
        self.step_count = 0
        self.safe_log(f"init [{BOT_VERSION}]: th tw la")
        return [UnitCode.TH, UnitCode.TW, UnitCode.LA]

    def decide(self, state: GameState, unit: Unit) -> tuple[Action, str]:
        # 1. 鄰格即對手出生點且無人佔據 -> 直接獲勝
        for d in DIRS:
            nxt = unit.position.moved(d)
            if nxt in GOAL_POSITIONS and state.can_move(unit, d):
                return Action.move(d), "win"

        # 2. 腳下下回合引爆 (exp == 1) -> 優先逃往安全格
        if min_explosion_at(state, unit.position) == 1:
            for d in DIRS:
                nxt = unit.position.moved(d)
                if state.can_move(unit, d) and min_explosion_at(state, nxt) == 0:
                    return Action.move(d), "esc"

        # 3. 非 th 單位：攻擊範圍內有敵人就打（優先收割殘血，並避免誤傷隊友）
        if unit.name is not UnitName.TH:
            best_dir: Direction | None = None
            best_score = -1
            for d in DIRS:
                targets = state.attack_targets(unit, d)
                enemies = [t for t in targets if t.is_enemy]
                allies = [t for t in targets if t.is_mine]
                if not enemies or allies:
                    continue
                score = sum(100 if e.hp == 1 else 10 for e in enemies)
                if score > best_score:
                    best_score = score
                    best_dir = d
            if best_dir is not None:
                reason = "kill" if best_score >= 100 else "atk"
                return Action.attack(best_dir), reason

        # 4. 使用 SDK 內建 BFS 往對手出生點前進
        path = state.shortest_path_to_goal(unit)
        if path is not None and path.next_direction is not None:
            nxt = unit.position.moved(path.next_direction)
            if min_explosion_at(state, nxt) != 1:
                return Action.move(path.next_direction), "bfs"

        # 5. 保底移動：找任一可走且不會立刻被炸的方向
        for d in DIRS:
            nxt = unit.position.moved(d)
            if state.can_move(unit, d) and min_explosion_at(state, nxt) != 1:
                return Action.move(d), "step"

        return Action.move(Direction.RIGHT), "stuck"

    def on_action(self, state: GameState, unit: Unit) -> Action:
        self.step_count += 1
        action, reason = self.decide(state, unit)

        # 組合單行結構化除錯 Log
        exp_cd = min_explosion_at(state, unit.position)
        exp_part = f" exp={exp_cd}" if exp_cd > 0 else ""
        enemies = ",".join(
            f"{e.name.value}({e.x},{e.y}){e.hp}" for e in state.enemy_units()
        )
        cmd = action.to_command(unit.name)
        self.safe_log(
            f"[#{self.step_count}] {unit.name.value}@({unit.x},{unit.y}) "
            f"hp={unit.hp}{exp_part} -> {cmd} | {reason} | E:{enemies or 'none'}"
        )
        return action


if __name__ == "__main__":
    MyBot().run()
```

---

### 4.2 JavaScript (`main.js`)

```javascript
"use strict";

const {
  Action,
  Bot,
  Direction,
  GOAL_POSITIONS,
  UnitCode,
  UnitName,
} = require("./abg.js");

const BOT_VERSION = "v1.0";
const MAX_LOG_BYTES = 58 * 1024; // 預留約 6 KiB 給例外堆疊（裁判上限 64 KiB）
const DIRS = [Direction.RIGHT, Direction.UP, Direction.DOWN, Direction.LEFT];

function isGoal(pos) {
  return GOAL_POSITIONS.some((g) => g.equals(pos));
}

function minExplosionAt(state, pos) {
  let best = 0;
  for (const m of state.explosionMarkersAt(pos)) {
    if (m.remainingTurns > 0 && (best === 0 || m.remainingTurns < best)) {
      best = m.remainingTurns;
    }
  }
  return best;
}

class MyBot extends Bot {
  constructor() {
    super();
    this.loggedBytes = 0;
    this.stepCount = 0;
  }

  safeLog(msg) {
    const size = Buffer.byteLength(msg, "utf8") + 1; // +1 計算換行符號
    if (this.loggedBytes + size > MAX_LOG_BYTES) {
      return;
    }
    this.loggedBytes += size;
    this.log(msg);
  }

  chooseUnits() {
    this.loggedBytes = 0;
    this.stepCount = 0;
    this.safeLog(`init [${BOT_VERSION}]: th tw la`);
    return [UnitCode.TH, UnitCode.TW, UnitCode.LA];
  }

  decide(state, unit) {
    // 1. 鄰格即對手出生點且無人佔據 -> 直接獲勝
    for (const d of DIRS) {
      const nxt = unit.position.moved(d);
      if (isGoal(nxt) && state.canMove(unit, d)) {
        return { action: Action.move(d), reason: "win" };
      }
    }

    // 2. 腳下下回合引爆 (exp == 1) -> 優先逃往安全格
    if (minExplosionAt(state, unit.position) === 1) {
      for (const d of DIRS) {
        const nxt = unit.position.moved(d);
        if (state.canMove(unit, d) && minExplosionAt(state, nxt) === 0) {
          return { action: Action.move(d), reason: "esc" };
        }
      }
    }

    // 3. 非 th 單位：攻擊範圍內有敵人就打（優先收割殘血，並避免誤傷隊友）
    if (unit.name !== UnitName.TH) {
      let bestDir = null;
      let bestScore = -1;
      for (const d of DIRS) {
        const targets = state.attackTargets(unit, d);
        const enemies = targets.filter((t) => t.isEnemy);
        const allies = targets.filter((t) => t.isMine);
        if (enemies.length === 0 || allies.length > 0) {
          continue;
        }
        const score = enemies.reduce((acc, e) => acc + (e.hp === 1 ? 100 : 10), 0);
        if (score > bestScore) {
          bestScore = score;
          bestDir = d;
        }
      }
      if (bestDir !== null) {
        const reason = bestScore >= 100 ? "kill" : "atk";
        return { action: Action.attack(bestDir), reason };
      }
    }

    // 4. 使用 SDK 內建 BFS 往對手出生點前進
    const path = state.shortestPathToGoal(unit);
    if (path !== null && path.nextDirection !== null) {
      const nxt = unit.position.moved(path.nextDirection);
      if (minExplosionAt(state, nxt) !== 1) {
        return { action: Action.move(path.nextDirection), reason: "bfs" };
      }
    }

    // 5. 保底移動：找任一可走且不會立刻被炸的方向
    for (const d of DIRS) {
      const nxt = unit.position.moved(d);
      if (state.canMove(unit, d) && minExplosionAt(state, nxt) !== 1) {
        return { action: Action.move(d), reason: "step" };
      }
    }

    return { action: Action.move(Direction.RIGHT), reason: "stuck" };
  }

  onAction(state, unit) {
    this.stepCount += 1;
    const { action, reason } = this.decide(state, unit);

    // 組合單行結構化除錯 Log
    const expCd = minExplosionAt(state, unit.position);
    const expPart = expCd > 0 ? ` exp=${expCd}` : "";
    const enemies = state
      .enemyUnits()
      .map((e) => `${e.name}(${e.x},${e.y})${e.hp}`)
      .join(",");
    const cmd = action.toCommand(unit.name);
    this.safeLog(
      `[#${this.stepCount}] ${unit.name}@(${unit.x},${unit.y}) ` +
        `hp=${unit.hp}${expPart} -> ${cmd} | ${reason} | E:${enemies || "none"}`
    );
    return action;
  }
}

new MyBot().run();
```

---

### 4.3 C++ (`main.cpp`)

> C++ SDK（`abg.hpp`）為精簡版，不提供 `canMove` 或 `shortestPathToGoal`，下方範本直接示範如何寫出輕量輔助函式，搭配與 Python / JS 完全一致的 `safeLog` 結構化日誌。

```cpp
#include "abg.hpp"

#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr const char* BOT_VERSION = "v1.0";

constexpr std::array<abg::Direction, 4> DIRS = {
    abg::Direction::Right,
    abg::Direction::Up,
    abg::Direction::Down,
    abg::Direction::Left,
};

bool isEnemySpawn(abg::Position pos) {
    return pos.x == 12 && pos.y >= 2 && pos.y <= 4;
}

bool isEmpty(const abg::GameState& state, abg::Position pos) {
    return pos.isValid() && state.unitAt(pos) == nullptr;
}

int minExplosionAt(const abg::GameState& state, abg::Position pos) {
    if (!pos.isValid()) return 0;
    int best = 0;
    for (const auto& m : state.explosionMarkersAt(pos)) {
        if (m.remainingTurns > 0 && (best == 0 || m.remainingTurns < best)) {
            best = m.remainingTurns;
        }
    }
    return best;
}

int distToGoal(abg::Position pos) {
    int dy = 0;
    if (pos.y < 2) dy = 2 - pos.y;
    else if (pos.y > 4) dy = pos.y - 4;
    return (12 - pos.x) + dy;
}

}  // namespace

class MyBot : public abg::Bot {
public:
    std::vector<abg::UnitCode> chooseUnits() override {
        loggedBytes_ = 0;
        stepCount_ = 0;
        safeLog(std::string("init [") + BOT_VERSION + "]: th tw ta");
        return {abg::UnitCode::Th, abg::UnitCode::Tw, abg::UnitCode::Ta};
    }

    abg::Action onAction(const abg::GameState& state, const abg::Unit& unit) override {
        ++stepCount_;
        std::string reason;
        abg::Action act = decide(state, unit, reason);

        // 組合單行結構化除錯 Log
        const int expCd = minExplosionAt(state, unit.position);
        std::string msg = "[#" + std::to_string(stepCount_) + "] " +
                          abg::toString(unit.name) +
                          "@(" + std::to_string(unit.x()) + "," + std::to_string(unit.y()) + ")" +
                          " hp=" + std::to_string(unit.hp);
        if (expCd > 0) {
            msg += " exp=" + std::to_string(expCd);
        }
        msg += " -> " + act.toCommand(unit.name) + " | " + reason;

        std::string enemies;
        for (const auto& e : state.enemyUnits()) {
            if (!enemies.empty()) enemies += ',';
            enemies += abg::toString(e.name) +
                       "(" + std::to_string(e.x()) + "," + std::to_string(e.y()) + ")" +
                       std::to_string(e.hp);
        }
        msg += " | E:" + (enemies.empty() ? "none" : enemies);
        safeLog(msg);

        return act;
    }

private:
    static constexpr std::size_t MAX_LOG_BYTES = 58 * 1024;  // 預留約 6 KiB 給例外訊息
    std::size_t loggedBytes_ = 0;
    int stepCount_ = 0;

    void safeLog(const std::string& msg) {
        if (loggedBytes_ + msg.size() + 1 > MAX_LOG_BYTES) return;
        loggedBytes_ += msg.size() + 1;
        log(msg);
    }

    abg::Action decide(const abg::GameState& state,
                       const abg::Unit& unit,
                       std::string& reason) const {
        // 1. 鄰格即對手出生點且無人佔據 -> 直接獲勝
        for (auto d : DIRS) {
            abg::Position nxt = unit.position.moved(d);
            if (isEnemySpawn(nxt) && isEmpty(state, nxt)) {
                reason = "win";
                return abg::Action::move(d);
            }
        }

        // 2. 腳下下回合引爆 (exp == 1) -> 優先逃往安全格
        if (minExplosionAt(state, unit.position) == 1) {
            for (auto d : DIRS) {
                abg::Position nxt = unit.position.moved(d);
                if (isEmpty(state, nxt) && minExplosionAt(state, nxt) == 0) {
                    reason = "esc";
                    return abg::Action::move(d);
                }
            }
        }

        // 3. 非 th 單位：鄰格有敵人就打（優先收頭）
        if (unit.name != abg::UnitName::Th) {
            int bestScore = -1;
            abg::Direction bestDir = abg::Direction::Right;
            for (auto d : DIRS) {
                abg::Position nxt = unit.position.moved(d);
                if (!nxt.isValid()) continue;
                const abg::Unit* target = state.unitAt(nxt);
                if (target != nullptr && target->isEnemy()) {
                    int score = (target->hp == 1) ? 100 : 10;
                    if (score > bestScore) {
                        bestScore = score;
                        bestDir = d;
                    }
                }
            }
            if (bestScore >= 0) {
                reason = (bestScore >= 100) ? "kill" : "atk";
                return abg::Action::attack(bestDir);
            }
        }

        // 4. 往距離對手出生點最近且不會立刻被炸的空格移動
        int bestDist = std::numeric_limits<int>::max();
        abg::Direction bestDir = abg::Direction::Right;
        bool found = false;
        for (auto d : DIRS) {
            abg::Position nxt = unit.position.moved(d);
            if (!isEmpty(state, nxt)) continue;
            if (minExplosionAt(state, nxt) == 1) continue;
            int dist = distToGoal(nxt);
            if (!found || dist < bestDist) {
                bestDist = dist;
                bestDir = d;
                found = true;
            }
        }
        if (found) {
            reason = "step";
            return abg::Action::move(bestDir);
        }

        reason = "stuck";
        return abg::Action::move(abg::Direction::Right);
    }
};

int main() {
    MyBot bot;
    return bot.run();
}
```

本機測試編譯指令（需將 `abg.hpp` 放在同一個資料夾）：

```bash
g++ -std=c++20 -O2 -pipe -o main main.cpp
```

---

## 5. 本機快速測試與新手常見踩坑

### 本機對戰（Python / Rust / C++）

把 Bot 存檔後，可以直接用對應語言的 LocalMatch runner 測試（都支援同一支 Bot 自我對戰）：

```bash
# Python
python docs/public/localmatch.py ./my_bot.py ./my_bot.py

# Rust（先編譯 runner）
rustc --edition=2021 -O docs/public/localmatch.rs -o localmatch_rs
./localmatch_rs ./my_bot.rs ./my_bot.rs

# C++（先編譯 runner）
g++ -std=c++20 -O2 docs/public/localmatch.cpp -o localmatch_cpp
./localmatch_cpp ./my_bot.cpp ./my_bot.cpp
```

對局結束後會產生 `reports/report_<時間戳記>_*.json`（與 runner 同目錄），打開其中的 `games[0].player_one_stderr` 與 `games[0].player_two_stderr`，就能直接檢視你寫的除錯輸出。詳細參數見 [`localmatch.md`](./localmatch.md)。

### 新手最容易直接判負的 5 個坑

1. **讓 `th` 攻擊**：`th` 只能執行 `move`。只要回傳 `Action.attack(...)`（或 `push`/`pull`/`explosion`），SDK 的 `toCommand` 會立刻拋出例外導致判負。
2. **用錯角色專屬技能**：`push` 限 `ta`、`pull` 限 `pu`、`explosion` 限 `ma`。
3. **選角不合規定**：`chooseUnits()` 必須回傳**剛好 3 個不重複**的 `UnitCode`。
4. **忘記逾時限制**：初始化與每步行動上限 **2 秒**，C++ 編譯上限 **10 秒**；寫 BFS／搜尋演算法時避免重複展開或死迴圈。
5. **Log 印太多超過 64 KiB**：沒做容量控管會導致後段 Log 與崩潰堆疊被截斷，建議一律套用上面的 `safeLog`（上限 58 KiB）。

---

## 下一步進階方向

跑通第一支 Bot 並能看懂自己的 Log 後，你可以逐步加入：

- **雙回合爆裂逃生判斷**：遇到 `exp == 2` 時先算到最近安全格的步數，避免走進 3×3 正中央下回合逃不出來。
- **角色搭配與技能連段**：例如用 `ta` 把隊友推進對手出生點直接獲勝，或把敵人推進即將引爆的區域；用 `pu` 拉斷敵方 `ma` 詠唱。
- **防守攔截**：偵測敵方高機動 `th` 逼近己方左半場時派單位回防卡位。
