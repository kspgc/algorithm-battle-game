# Bot SDK 使用說明

本文件說明如何用官方 SDK 撰寫 Bot。SDK 只封裝 Bot 與裁判之間的 stdin/stdout 通訊、棋盤解析與動作輸出，**不包含策略或預測**。

遊戲規則、棋盤與角色能力見 [`rule.md`](./rule.md)。

## 1. 支援語言與自動注入

裁判會依 Bot 的語言，自動把對應 SDK 放進沙盒的 `/workspace/`，**不需要自己上傳 SDK**：

| 語言 | 你提交的檔案 | 沙盒自動提供 | 載入方式 |
|---|---|---|---|
| Python | `main.py` | `/workspace/abg.py` | `from abg import ...` |
| JavaScript | `main.js` | `/workspace/abg.js` | `const { ... } = require("./abg.js")` |
| C++ | `main.cpp` | `/workspace/abg.hpp` | `#include "abg.hpp"` |
| Rust | `main.rs` | `/workspace/abg.rs` | `mod abg;` / `use abg::*;` |

四種語言的 API 概念相同（實作 `Bot` trait／類別繼承、強型別的值物件與動作物件），差異如下：

- **Python / JavaScript / Rust**：提供棋盤查詢、基本幾何輔助與 BFS 路徑輔助（`find_path` / `shortestPathToGoal`、`attack_targets` 等）。Rust SDK 額外提供 std-only 的 base64 與模型權重解碼輔助（`decode_base64`、`decode_weights_f32`、`decode_weights_f64`）。
- **C++**：**精簡版**，只提供通訊、棋盤解析、基本查詢與動作驗證；路徑搜尋與進階幾何需自行實作。詳見文末「C++ SDK 差異」。

> 每場對局都在新沙盒中執行，請勿依賴跨局保存的檔案或記憶體狀態。

## 2. 快速開始

### 2.1 Python

```python
from abg import Action, Bot, Direction, GameState, Path, Unit, UnitCode


class MyBot(Bot):
    def choose_units(self) -> list[UnitCode]:
        return [UnitCode.TH, UnitCode.TW, UnitCode.LA]

    def on_action(self, state: GameState, unit: Unit) -> Action:
        path: Path | None = state.shortest_path_to_goal(unit)
        if path is not None and path.next_direction is not None:
            return Action.move(path.next_direction)
        return Action.attack(Direction.RIGHT)


if __name__ == "__main__":
    MyBot().run()
```

### 2.2 JavaScript

```javascript
const { Action, Bot, Direction, UnitCode } = require("./abg.js");

class MyBot extends Bot {
  chooseUnits() {
    return [UnitCode.TH, UnitCode.TW, UnitCode.LA];
  }

  onAction(state, unit) {
    const path = state.shortestPathToGoal(unit);
    if (path !== null && path.nextDirection !== null) {
      return Action.move(path.nextDirection);
    }
    return Action.attack(Direction.RIGHT);
  }
}

new MyBot().run();
```

`Bot.run()` 是 `async`，但 `chooseUnits` 與 `onAction` 必須是同步函式。

### 2.3 C++

```cpp
#include "abg.hpp"

class MyBot : public abg::Bot {
public:
    std::vector<abg::UnitCode> chooseUnits() override {
        return {abg::UnitCode::Th, abg::UnitCode::Tw, abg::UnitCode::La};
    }

    abg::Action onAction(const abg::GameState& state, const abg::Unit& unit) override {
        if (unit.x() < 12) {
            return abg::Action::move(abg::Direction::Right);
        }
        return abg::Action::attack(abg::Direction::Right);
    }
};

int main() {
    MyBot bot;
    return bot.run();
}
```

C++ 由裁判以 `g++ -std=c++20 -O2 -pipe -o main main.cpp` 編譯；編譯失敗或逾時（10 秒）即判負。

### 2.4 Rust

```rust
mod abg;

use abg::*;

struct MyBot;

impl Bot for MyBot {
    fn choose_units(&mut self) -> Vec<UnitCode> {
        vec![UnitCode::Th, UnitCode::Tw, UnitCode::La]
    }

    fn on_action(&mut self, state: &GameState, unit: &Unit) -> Action {
        if let Some(path) = state.shortest_path_to_goal(unit.position) {
            if let Some(direction) = path.next_direction() {
                return Action::move_(direction);
            }
        }
        Action::attack(Direction::Right)
    }
}

fn main() {
    let mut bot = MyBot;
    if let Err(error) = bot.run() {
        eprintln!("bot error: {error}");
        std::process::exit(1);
    }
}
```

Rust 由裁判以 `rustc --edition=2021 -O -C codegen-units=1 -o main main.rs` 編譯，只使用標準庫（沙盒無網路，不能 `cargo fetch`）；編譯失敗或逾時（20 秒）即判負。

## 3. 通訊與生命週期

SDK 會自動處理裁判協定，你只需要覆寫兩個方法：

1. **`chooseUnits()` / `choose_units()`**：在收到 `init` 時回傳**恰好 3 個不重複**的角色代碼。
2. **`onAction(state, unit)` / `on_action(state, unit)`**：每次裁判要求某個單位行動時，回傳一個 `Action`。

裁判會以 `init b`（藍方）或 `init r`（紅方）開場，SDK 會自動記錄你的陣營，因此 `GameState` 的 `my_side` / `mySide` 永遠正確。

注意事項：

- **stdout 由 SDK 獨占**。請勿用 `print` / `console.log` / `std::cout` / `println!` 輸出偵錯訊息；Python/JS/C++ SDK 會把回呼期間的 stdout 轉向 stderr，Rust 請直接使用 `eprintln!` 或 `self.log(...)`。各語言 `Bot` 都有 `log`（Python/JS 支援多參數、C++ 為 `log(std::string)`、Rust 為 `log(&str)`）。
- stderr 會被裁判保留（每玩家上限 64 KiB），可作為除錯輸出。
- 初始化與每次行動的逾時都是 **2 秒**。
- 若回傳不合法動作（例如 `th` 回傳 `attack`），SDK 會直接丟出例外（Python `ValueError`、JS `Error`、C++ `std::invalid_argument`）；在沙盒中例外會讓 Bot 結束並判負。請確保回傳的動作符合角色限制。
- 目標不合法（撞牆、打空、拉不到等）由裁判直接忽略，不會判負，SDK 不會替你檢查棋盤可達性。

## 4. 座標、視角與棋盤格

- 棋盤為 7 列 × 13 行，`Position(x, y)`：`x` 為 `0..12`、`y` 為 `0..6`。
- 你收到的棋盤**永遠是自己的視角**：己方出生點在左側 `(0, 2)~(0, 4)`，對手出生點在右側 `(12, 2)~(12, 4)`。紅方視角已由裁判旋轉 180°，你不需要自己轉換方向或座標。
- 有效格：四角各挖空兩格（`x = 0` 或 `12` 時只允許 `y = 2..4`）。
- 棋盤格可能有三種形式：
  - `#`：空格
  - `th_b_3`：單位（角色名、陣營 `b`/`r`、剩餘血量）
  - `#|e_b_2`、`th_b_3|e_r_1|e_b_2`：格子位於倒數中的 `explosion` 3×3 範圍內，以 `|` 附加 `e_<施放方陣營>_<剩餘回合>`（多個依字典序串接）。SDK 會解析成 Python 的 `explosion_markers_at(position)`，以及 JavaScript／C++ 的 `explosionMarkersAt(position)`。

陣營字母 `b`/`r` 是**真實陣營**，即使紅方視角也不會改變。`Unit.is_mine`（Python）/`unit.isMine`（JS）/`unit.isMine`（C++）已由 SDK 依你的陣營標好。

## 5. 動作與角色限制

`Action` 一律用工廠方法建立（見各語言 API）：

| 動作 | 參數 | 可用角色 |
|---|---|---|
| `move(direction)`（Rust 為 `move_(direction)`） | `Direction.Up/Down/Left/Right` | 全部 |
| `attack(direction)` | 同上 | 除 `th` 外全部；`la` 為前方十字 AoE |
| `push(direction)` | 同上 | 僅 `ta` |
| `pull(direction)` | 同上 | 僅 `pu` |
| `explosion(position)` | `Position`（3×3 中心） | 僅 `ma` |
| `pass`（Python 為 `pass_()`） | 無參數 | 全部 |

- `Direction` 合法值：`up`、`down`、`left`、`right`（相對自己的視角）。
- `th` 只能 `move` 或 `pass`（且每回合會被請求 2 次）。
- 原地不動可使用 `Action.pass_()`（Python，因 `pass` 為保留字故結尾加底線）、`Action.pass()`（JavaScript）、`abg::Action::pass()`（C++）、`Action::pass()`（Rust），不寫入空回合至回放。Rust 因 `move` 是關鍵字，移動動作為 `Action::move_(direction)`。
- 建立 `Action` 時會驗證參數與角色限制；`toCommand` / `to_command` 會再檢查角色是否允許該動作。

## 6. API 對照

### 6.1 Bot 生命週期

| 功能 | Python | JavaScript | C++ | Rust |
|---|---|---|---|---|
| 選角（回傳 3 個代碼） | `choose_units()` | `chooseUnits()` | `chooseUnits()` | `choose_units()` |
| 決策 | `on_action(state, unit)` | `onAction(state, unit)` | `onAction(state, unit)` | `on_action(state, unit)` |
| 日誌輸出到 stderr | `log(*values)` | `log(...values)` | `log(message)` | `log(&str)` / `eprintln!` |
| 啟動 | `run()` | `await run()`（回傳 Promise） | `run()`（回傳 int） | `run()`（回傳 `Result<(), String>`） |

### 6.2 `GameState` 查詢（四語言皆有）

以下以 Python 名稱表示；JavaScript 改為 camelCase（`myUnits()`、`unitAt()`、`explosionMarkersAt()`），C++ 同名但為 camelCase（`myUnits()`、`unitAt()`、`explosionMarkersAt()`）；Rust 使用 snake_case（`my_units()`、`unit_at()`、`explosion_markers_at()`）並回傳 `&[Unit]` 或 `Option<&Unit>`。

| 查詢 | 說明 |
|---|---|
| `my_side` | 自己的陣營（`Side.BLUE` / `Side.RED`） |
| `units()` / `my_units()` / `enemy_units()` | 全部／己方／敵方單位 |
| `unit_at(position)` | 該格單位，沒有則 `None` / `null` / `nullptr` |
| `my_unit(name)` / `enemy_unit(name)` | 依 `UnitName` 找單位 |
| `explosion_markers_at(position)` | 該格的法術倒數標記列表 |
| `is_valid_position(position)` | 是否為合法格（C++ 為 `isValidPosition(Position)`） |

單位物件（`Unit`）欄位：`name`（`UnitName`）、`side`（`Side`）、`hp`、`position`（`Position`）、`is_mine`（JS/C++ 為 `isMine`）、`is_enemy`（JS/C++ 為 `isEnemy` / `isEnemy()`；Rust 為 `is_enemy()`）。Python 另有 `x`、`y` 屬性；JS 為 `x`、`y` getter；C++／Rust 為 `x()`、`y()`。

### 6.3 基本幾何與路徑輔助（Python / JavaScript / Rust）

| 功能 | Python | JavaScript | Rust |
|---|---|---|---|
| 是否能往某方向移動 | `can_move(unit, direction)` | `canMove(unit, direction)` | `can_move(unit, direction)` |
| 沿方向找第一個單位（pull/push） | `first_unit_in_direction(origin, direction, min_distance=1, max_distance=1)` | `firstUnitInDirection(origin, direction, minDistance=1, maxDistance=1)` | `first_unit_in_direction(origin_position, direction, min_distance, max_distance)` |
| 攻擊會命中的單位（含 `la` 十字） | `attack_targets(unit, direction)` | `attackTargets(unit, direction)` | `attack_targets(unit, direction)` |
| `explosion` 的 3×3 合法格 | `explosion_cells(center)` | `explosionCells(center)` | `explosion_cells(center)` |
| `explosion` 會命中的單位 | `explosion_targets(center)` | `explosionTargets(center)` | `explosion_targets(center)` |
| BFS 最短路徑 | `find_path(start, goals)` | `findPath(start, goals)` | `find_path(start_position, goals)` |
| 到對手出生點的最短路徑 | `shortest_path_to_goal(start)` | `shortestPathToGoal(start)` | `shortest_path_to_goal(start_position)` |

`find_path` / `findPath` 回傳 `Path`（找不到回傳 `None` / `null`）：

- `Path.origin`：起點
- `Path.steps`：不含起點、含終點的路徑位置列表
- `Path.next_step` / `Path.nextStep`：下一個位置
- `Path.next_direction` / `Path.nextDirection`：往下一格的方向
- `Path.destination`：終點
- `Path.length`：步數
- `Path` 可迭代，迭代的是 `steps`

起點或終點可以是 `Unit` 或 `Position`；有單位的格子（起點除外）會被視為障礙。`GOAL_POSITIONS` 為對手出生點三個位置。

### 6.4 值物件與枚舉

| 型別 | Python | JavaScript | C++ | Rust |
|---|---|---|---|---|
| 陣營 | `Side.BLUE` / `Side.RED` | `Side.BLUE` / `Side.RED` | `Side::Blue` / `Side::Red` | `Side::Blue` / `Side::Red` |
| 可選角色 | `UnitCode.TH` / `TW` / `LA` / `PU` / `TA` / `MA` | `UnitCode.TH` / `TW` / ... | `UnitCode::Th` / `Tw` / ... | `UnitCode::Th` / `Tw` / ... |
| 棋盤單位名 | `UnitName.TH` / `TW0` / `TW1` / `LA` / `PU` / `TA` / `MA` | `UnitName.TH` / `TW0` / ... | `UnitName::Th` / `Tw0` / ... | `UnitName::Th` / `Tw0` / ... |
| 方向 | `Direction.UP` / `DOWN` / `LEFT` / `RIGHT` | `Direction.UP` / `DOWN` / ... | `Direction::Up` / `Down` / ... | `Direction::Up` / `Down` / ... |
| 位置 | `Position(x, y)`（`.moved`、`.is_valid`、`.direction_to`） | `new Position(x, y)`（`.moved`、`.isValid`、`.directionTo`、`.equals`） | `Position{x, y}`（`.moved`、`.isValid`） | `Position::new(x, y)`（`.moved`、`.is_valid`、`.direction_to`） |
| 動作 | `Action.move(dir)`、`Action.attack(dir)`、`Action.push(dir)`、`Action.pull(dir)`、`Action.explosion(position)`、`Action.pass_()` | `Action.move(dir)`、`Action.attack(dir)`、`Action.push(dir)`、`Action.pull(dir)`、`Action.explosion(position)`、`Action.pass()` | `Action::move(dir)`、`Action::attack(dir)`、`Action::push(dir)`、`Action::pull(dir)`、`Action::explosion(position)`、`Action::pass()` | `Action::move_(dir)`、`Action::attack(dir)`、`Action::push(dir)`、`Action::pull(dir)`、`Action::explosion(position)`、`Action::pass()` |

方向工具：

- Python：`Direction.UP.delta_x`、`Direction.UP.delta_y`、`Direction.UP.opposite()`、`Direction.UP.apply(position)`、`Direction.parse(text)`。
- JavaScript：`Direction.deltaX(dir)`、`Direction.deltaY(dir)`、`Direction.opposite(dir)`、`Direction.apply(dir, position)`、`Direction.parse(text)`。
- C++：`abg::deltaX(dir)`、`abg::deltaY(dir)`、`abg::opposite(dir)`、`position.moved(dir)`、`abg::parseDirection(text)`。
- Rust：`dir.delta_x()`、`dir.delta_y()`、`dir.opposite()`、`dir.apply(position)`、`Direction::parse(text)`、`dir.as_str()`。

### 6.5 C++ SDK 差異（精簡版）

C++ SDK 保留：

- `Bot::run()` 與協議處理
- 棋盤解析、`GameState` 基本查詢
- `Position`、`Unit`、`Action`、`ExplosionMarker` 與枚舉
- 動作驗證與序列化（`Action::toCommand(UnitName)`）
- 自由函式 `abg::isValidPosition(Position)`、方向與解析工具

**刻意不提供**（需自行實作）：

- `Path`、BFS 最短路徑（`findPath` / `shortestPathToGoal`）
- `canMove` / `can_move`
- `firstUnitInDirection`
- `attackTargets`
- `explosionCells` / `explosionTargets`
- `GOAL_POSITIONS` / `SPAWN_POSITIONS`

C++ 的 `Unit` 欄位為 public：`name`、`side`、`hp`、`position`、`isMine`；方法為 `x()`、`y()`、`isEnemy()`。

## 7. 常見問題

**Q：可以自己在沙盒裡放其他檔案嗎？**
不行，平台目前只提交單一入口檔（`main.py` / `main.js` / `main.cpp` / `main.rs`），SDK 由裁判自動注入。請把 Bot 邏輯與模型權重寫在入口檔內。

**Q：模型權重可以直接寫進 Bot 檔案嗎？**
可以，單檔上限 1 MiB（UTF-8 bytes）。建議把權重編碼成 base64 字串常量再內嵌，避免用十進位浮點陣列造成原始碼膨脹；Python 可用 `base64` + `numpy.frombuffer`，Rust SDK 內建 `abg::decode_base64`、`abg::decode_weights_f32`、`abg::decode_weights_f64` 可直接解碼成 `Vec<f32>` / `Vec<f64>`。

**Q：可以依賴網路或安裝套件嗎？**
不行，沙盒沒有網路。Python 沙盒已預裝 `numpy`，可直接 `import numpy`；Rust 沙盒使用 `rustc` 編譯且只提供標準庫（不可用 cargo fetch 下載 crate）；其餘僅使用各語言標準函式庫。

**Q：`init` 選角可以每局不同嗎？**
可以，`chooseUnits` / `choose_units` 每局都會被呼叫一次；但同一局內每個單位都是從 3 個角色開始。

**Q：Bot 程式中間出錯怎麼辦？**
例外會傳播到 stderr，Bot 程序結束後裁判會判定該玩家該局失敗。請用 `log` 輸出除錯資訊，並確保所有請求都能在 2 秒內回應。

**Q：我要如何確認方向是正確的？**
所有座標與方向都以你收到的棋盤視角為準：你的單位在左側、對手在右側，往右移動就是 `right`。紅方視角已由裁判旋轉，不需要再自行換算。
