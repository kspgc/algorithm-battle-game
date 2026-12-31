# 遊戲規則與 SDK 使用說明書

## 1. 遊戲概要
這是一款雙人回合制戰術對戰遊戲。兩名玩家各撰寫一支 Bot 程式（支援 **Python**、**JavaScript**、**C++**、**Rust**），透過官方內建的 **`abg` SDK** 與裁判互動。目標是**搶先讓己方任意單位進入對手出生點的三格之一**。

每場對戰會進行 **2 局**（第 1 局玩家一先手藍方、第 2 局玩家二先手藍方），依兩局總得分判定勝負。

---

## 2. 地圖與座標系統
- 棋盤大小為 **7 列 × 13 行**：
  - `x`（行）：`0 ~ 12`（由左至右）
  - `y`（列）：`0 ~ 6`（由上至下）
- **四個角各挖空兩格**，以下 8 個座標為無效格（不可進入／不可放置）：
  - 左側：`(0, 0)`、`(0, 1)`、`(0, 5)`、`(0, 6)`
  - 右側：`(12, 0)`、`(12, 1)`、`(12, 5)`、`(12, 6)`
- **出生點與終點（以己方視角）**：
  - 己方出生點：`(0, 2)`、`(0, 3)`、`(0, 4)`
  - 對手出生點（目標終點）：`(12, 2)`、`(12, 3)`、`(12, 4)`

```text
x:    0  1  2  3  4  5  6  7  8  9 10 11 12
y=0:     .  .  .  .  .  .  .  .  .  .  .     (0,0) 與 (12,0) 為空
y=1:     .  .  .  .  .  .  .  .  .  .  .     (0,1) 與 (12,1) 為空
y=2: M0  .  .  .  .  .  .  .  .  .  .  . E2
y=3: M1  .  .  .  .  .  .  .  .  .  .  . E1
y=4: M2  .  .  .  .  .  .  .  .  .  .  . E0
y=5:     .  .  .  .  .  .  .  .  .  .  .     (0,5) 與 (12,5) 為空
y=6:     .  .  .  .  .  .  .  .  .  .  .     (0,6) 與 (12,6) 為空
```

### 紅方自動 180° 翻轉視角
- 無論本局擔任**藍方（`b`，先手）**或**紅方（`r`，後手）**，裁判皆會把棋盤轉成**己方在左側 `(0, 2~4)`、對手在右側 `(12, 2~4)`** 的視角。
- 紅方視角下的方向與座標都會由裁判自動換算回真實棋盤，撰寫 Bot 時只需一律以「往 `RIGHT`（`x` 增加）進攻」思考即可。

---

## 3. 勝負與結束條件
| 條件 | 結果 | 原因 |
| --- | --- | --- |
| 任一方單位進入對手出生點三格之一（每步結束後立即檢查） | 該方獲勝 | `normal` |
| 滿 **100 輪**仍未分勝負 | 平手 | `turn_limit` |
| 任一方編譯失敗、初始化或行動逾時（**2 秒**）、程式報錯、回傳格式錯誤或禁用操作 | 該方直接判負，對手獲勝 | 錯誤原因字串 |

- **全軍陣亡不會直接判負**：對局會繼續進行，直到對手走進出生點或滿 100 輪。
- **目標不合法不判負**：指令與格式皆合法，但目標無效（例如往牆壁／挖空角／已被佔用的格移動、攻擊空格、或施法座標越界），該操作會**直接不執行**。

---

## 4. 選角與初始站位
開局時從 **6 種角色中任選 3 個不可重複**的角色代碼：`th`、`tw`、`la`、`pu`、`ta`、`ma`。

- 所有單位初始血量皆為 **`3`**。
- 依選角順序 `i = 0, 1, 2` 放置於己方左側出生點 `(0, 2)`、`(0, 3)`、`(0, 4)`。
- **特殊規則：`tw` 分裂**
  - 選取 `tw` 時會自動分裂為 **`tw1`**（站於主格 `(0, i + 2)`）與 **`tw0`**（站於前格 `(1, i + 2)`），因此選 `tw` 的玩家場上共有 **4 個單位**。

---

## 5. 回合流程與行動順序
- 每輪由**藍方先動、紅方後動**，上限 **100 輪**。
- 輪到一方時，會跳過未選取或已死亡（`hp <= 0`）的單位，依固定順序呼叫 `on_action` / `onAction`：
  ```text
  th → tw0 → tw1 → la → pu → ta → ma
  ```
- **`th` 每回合會分開呼叫 2 次**：第 1 次執行完會重新傳入更新後的 `GameState`，再要求第 2 次操作。
- **`ma` 詠唱 `explosion` 期間不會呼叫 Bot**（也不能手動取消）：
  - 第 1 輪：施放 `explosion`（倒數設為 `2`）
  - 第 2 輪：自動倒數 `2 → 1`
  - 第 3 輪：自動倒數 `1 → 0` 並引爆 3×3（當回合仍不可重新施法）
  - 第 4 輪：才能再次施放（極限每 **3 輪**引爆一次）

---

## 6. 角色與技能總覽
**共通原則：所有攻擊、AoE、推人、拉人皆不分敵我**（會誤傷／誤推隊友）。所有角色皆支援 **`pass`**（原地不動，不消耗或產生額外動作）。

| 代碼 | 場上名稱 | 每回合行動次數 | 可用操作 | 特色說明 |
| --- | --- | :---: | --- | --- |
| **`th`** | `th` | `2` | `move`、`pass` | 每回合分開呼叫 2 次，不能攻擊或使用技能。 |
| **`tw`** | `tw0`、`tw1` | 各 `1` | `move`、`attack`、`pass` | 開局分裂成兩隻，能力與一般角色相同。 |
| **`la`** | `la` | `1` | `move`、`attack`（覆寫）、`pass` | `attack` 改為攻擊**前方四格十字區域**（見下圖），各扣 1 血。 |
| **`pu`** | `pu` | `1` | `move`、`attack`、`pull`、`pass` | `pull` 將指定方向直線 **2~3 格內第一個單位**拉到自己面前 1 格處。 |
| **`ta`** | `ta` | `1` | `move`、`attack`、`push`、`pass` | `push` 將指定方向面前 1 格的單位**往同方向推 2 格**（撞牆或單位就停）。 |
| **`ma`** | `ma` | `1` | `move`、`attack`、`explosion`、`pass` | `explosion` 指定中心座標，延遲 **2 回合**引爆 **3×3 範圍**（扣 1 血）；詠唱期間不能行動，**被移動或死亡會強制中斷**。 |

### `la` 的前方十字攻擊範圍（以朝上為例）
```text
0 1 0
1 1 1
0 2 0
```
- `2`：`la` 自身位置；`1`：攻擊範圍（共 4 格，不分敵我各扣 1 血）。

---

## 7. 使用 SDK 撰寫 Bot

裁判會自動把對應語言的 SDK 放進執行目錄（`/workspace`），**不需要自行處理 `stdin` / `stdout` 或手動解析棋盤字串**，只要匯入 SDK、繼承 `Bot` 並實作兩個方法即可：
1. **選角方法**：回傳 3 個不重複的角色代碼（`UnitCode`）。
2. **行動方法**：每次輪到某個己方單位行動時被呼叫，依當前 `GameState` 與 `Unit` 回傳一個 `Action`。

> **除錯輸出提醒**：`stdout` 由 SDK 保留給裁判通訊使用。在回呼內直接 `print` / `console.log` / `std::cout` 會自動導向 `stderr`（或使用 `log(...)`），裁判會收集最多 **64 KiB** 的 `stderr` 供賽後除錯。

---

### 7.1 Python SDK（`abg.py`，Python 3.13，含 `numpy`）

#### 最小範例
```python
from abg import Action, Bot, Direction, GameState, Position, Unit, UnitCode, UnitName


class MyBot(Bot):
    def choose_units(self) -> list[UnitCode]:
        return [UnitCode.TH, UnitCode.LA, UnitCode.MA]

    def on_action(self, state: GameState, unit: Unit) -> Action:
        # 範例：ma 瞄準敵方家門口施放爆裂魔法
        if unit.name is UnitName.MA:
            return Action.explosion(Position(11, 3))

        # 範例：若往右攻擊有敵人就先攻擊
        if unit.name is not UnitName.TH:
            targets = state.attack_targets(unit, Direction.RIGHT)
            if any(target.is_enemy for target in targets):
                return Action.attack(Direction.RIGHT)

        # 範例：使用內建 BFS 尋路往對手出生點前進，無路可走則原地不動
        path = state.shortest_path_to_goal(unit)
        if path is not None and path.next_direction is not None:
            return Action.move(path.next_direction)

        return Action.pass_()


if __name__ == "__main__":
    MyBot().run()
```

#### Python SDK 常用 API 一覽
- **列舉與常數**：
  - `Side`：`BLUE`（`"b"`）、`RED`（`"r"`）
  - `UnitCode`：`TH`、`TW`、`LA`、`PU`、`TA`、`MA`
  - `UnitName`：`TH`、`TW0`、`TW1`、`LA`、`PU`、`TA`、`MA`
  - `Direction`：`UP`、`DOWN`、`LEFT`、`RIGHT`（屬性 `delta_x`、`delta_y`；方法 `opposite()`、`apply(pos)`）
  - `Position(x, y)`：方法 `moved(dir)`、`is_valid()`、`direction_to(other)`
  - `SPAWN_POSITIONS`（己方出生點）、`GOAL_POSITIONS`（對手出生點）、`BOARD_COLS`（`13`）、`BOARD_ROWS`（`7`）、`is_valid_position(pos)`
- **建立動作（`Action`）**：
  - `Action.move(direction)`
  - `Action.attack(direction)`
  - `Action.pull(direction)`（限 `pu`）
  - `Action.push(direction)`（限 `ta`）
  - `Action.explosion(position)`（限 `ma`）
  - `Action.pass_()`（原地不動，所有角色皆允許；因 `pass` 為 Python 保留字，方法名結尾需加底線 `_`）
- **單位屬性（`Unit`）**：
  - `unit.name`、`unit.side`、`unit.hp`、`unit.position`、`unit.x`、`unit.y`、`unit.is_mine`、`unit.is_enemy`
- **盤面查詢與輔助方法（`GameState`）**：
  - `state.my_side`、`state.width`、`state.height`
  - `state.units()`、`state.my_units()`、`state.enemy_units()`
  - `state.unit_at(pos)`、`state.my_unit(name)`、`state.enemy_unit(name)`
  - `state.explosion_markers_at(pos)`：回傳 `tuple[ExplosionMarker, ...]`，每個標記含 `marker.side` 與 `marker.remaining_turns`
  - `state.can_move(unit, direction)`：檢查往該方向移動 1 格是否合法且為空格
  - `state.first_unit_in_direction(origin, direction, min_distance=1, max_distance=1)`：沿直線尋找第一個單位（例如 `pu` 可查 `min_distance=2, max_distance=3`）
  - `state.attack_targets(unit, direction)`：回傳往該方向攻擊會命中的所有單位（已自動套用 `la` 的四格十字）
  - `state.explosion_cells(center)` / `state.explosion_targets(center)`：查詢 3×3 爆炸範圍內的合法格或單位
  - `state.find_path(start, goals)` / `state.shortest_path_to_goal(start)`：BFS 尋路，回傳 `Path`（含 `next_step`、`next_direction`、`destination`、`length`）或 `None`
- **除錯**：`self.log(...)`

---

### 7.2 JavaScript SDK（`abg.js`，Node.js 22）

#### 最小範例
```javascript
const {
  Action,
  Bot,
  Direction,
  Position,
  UnitCode,
  UnitName,
} = require("./abg");

class MyBot extends Bot {
  chooseUnits() {
    return [UnitCode.TH, UnitCode.TA, UnitCode.PU];
  }

  onAction(state, unit) {
    if (unit.name === UnitName.PU) {
      const target = state.firstUnitInDirection(unit, Direction.RIGHT, 2, 3);
      if (target && target.isEnemy) {
        return Action.pull(Direction.RIGHT);
      }
    }

    const path = state.shortestPathToGoal(unit);
    if (path && path.nextDirection) {
      return Action.move(path.nextDirection);
    }
    return Action.pass();
  }
}

new MyBot().run();
```

#### JavaScript SDK 常用 API 一覽
- 命名為 camelCase，功能與 Python SDK 一致：
  - `Action.move(dir)`、`Action.attack(dir)`、`Action.pull(dir)`、`Action.push(dir)`、`Action.explosion(new Position(x, y))`、`Action.pass()`
  - `state.mySide`、`state.units()`、`state.myUnits()`、`state.enemyUnits()`、`state.unitAt(pos)`、`state.myUnit(name)`、`state.enemyUnit(name)`
  - `state.explosionMarkersAt(pos)`（`marker.side`、`marker.remainingTurns`）
  - `state.canMove(unit, dir)`、`state.firstUnitInDirection(origin, dir, minDist, maxDist)`、`state.attackTargets(unit, dir)`
  - `state.explosionCells(center)`、`state.explosionTargets(center)`、`state.findPath(start, goals)`、`state.shortestPathToGoal(start)`
  - 除錯：`this.log(...)`

---

### 7.3 C++ SDK（`abg.hpp`，`g++ -std=c++20 -O2`）

#### 最小範例
```cpp
#include "abg.hpp"

class MyBot : public abg::Bot {
public:
    std::vector<abg::UnitCode> chooseUnits() override {
        return {abg::UnitCode::Th, abg::UnitCode::Tw, abg::UnitCode::La};
    }

    abg::Action onAction(const abg::GameState& state, const abg::Unit& unit) override {
        if (unit.name == abg::UnitName::Ma) {
            return abg::Action::explosion(abg::Position{11, 3});
        }
        return abg::Action::move(abg::Direction::Right);
    }
};

int main() {
    MyBot bot;
    return bot.run();
}
```

#### C++ SDK 常用 API 一覽
- **命名空間**：`abg`
- **列舉與結構**：
  - `abg::Side`（`Blue`, `Red`）、`abg::UnitCode`（`Th`, `Tw`, `La`, `Pu`, `Ta`, `Ma`）、`abg::UnitName`（`Th`, `Tw0`, `Tw1`, `La`, `Pu`, `Ta`, `Ma`）、`abg::Direction`（`Up`, `Down`, `Left`, `Right`）
  - `abg::Position{x, y}`（`isValid()`、`moved(dir)`）
  - `abg::Unit`（`name`、`side`、`hp`、`position`、`x()`、`y()`、`isMine`、`isEnemy()`）
  - `abg::ExplosionMarker`（`side`、`remainingTurns`）
- **建立動作（`abg::Action`）**：
  - `abg::Action::move(dir)`、`abg::Action::attack(dir)`、`abg::Action::pull(dir)`、`abg::Action::push(dir)`、`abg::Action::explosion(pos)`、`abg::Action::pass()`
- **盤面查詢（`abg::GameState`）**：
  - `state.mySide()`、`state.width()`、`state.height()`
  - `state.units()`、`state.myUnits()`、`state.enemyUnits()`
  - `state.unitAt(pos)`、`state.myUnit(name)`、`state.enemyUnit(name)`（回傳 `const abg::Unit*`，找不到為 `nullptr`）
  - `state.explosionMarkersAt(pos)`
- **除錯**：`log("...")`

---

### 7.4 Rust SDK（`abg.rs`，`rustc --edition=2021 -O -C codegen-units=1`）

#### 最小範例
```rust
mod abg;

use abg::*;

struct MyBot;

impl Bot for MyBot {
    fn choose_units(&mut self) -> Vec<UnitCode> {
        vec![UnitCode::Th, UnitCode::La, UnitCode::Ma]
    }

    fn on_action(&mut self, state: &GameState, unit: &Unit) -> Action {
        if unit.name == UnitName::Ma {
            return Action::explosion(Position::new(11, 3));
        }
        if let Some(path) = state.shortest_path_to_goal(unit.position) {
            if let Some(direction) = path.next_direction() {
                return Action::move_(direction);
            }
        }
        Action::pass()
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

#### Rust SDK 常用 API 一覽
- **列舉**：`Side`（`Blue`, `Red`）、`UnitCode`（`Th`, `Tw`, `La`, `Pu`, `Ta`, `Ma`）、`UnitName`（`Th`, `Tw0`, `Tw1`, `La`, `Pu`, `Ta`, `Ma`）、`Direction`（`Up`, `Down`, `Left`, `Right`）
- **值物件**：`Position::new(x, y)`（`moved`、`is_valid`、`direction_to`）、`Unit`（`name`、`side`、`hp`、`position`、`is_mine`、`is_enemy()`、`x()`、`y()`）、`ExplosionMarker`（`side`、`remaining_turns`）
- **建立動作（`Action`）**：`Action::move_(dir)`（因 `move` 為 Rust 關鍵字）、`Action::attack(dir)`、`Action::pull(dir)`、`Action::push(dir)`、`Action::explosion(pos)`、`Action::pass()`
- **盤面查詢（`GameState`）**：
  - `state.my_side`、`state.width()`、`state.height()`
  - `state.units()`、`state.my_units()`、`state.enemy_units()`
  - `state.unit_at(pos)`、`state.my_unit(name)`、`state.enemy_unit(name)`（回傳 `Option<&Unit>`）
  - `state.explosion_markers_at(pos)`
  - `state.can_move(unit, dir)`、`state.first_unit_in_direction(origin, dir, min_dist, max_dist)`、`state.attack_targets(unit, dir)`
  - `state.explosion_cells(center)`、`state.explosion_targets(center)`、`state.find_path(start, goals)`、`state.shortest_path_to_goal(start)`
- **模型權重內嵌輔助（std-only）**：`decode_base64`、`decode_weights_f32`、`decode_weights_f64`，可將寫在 `main.rs` 內的 base64 權重直接解碼成 `Vec<f32>` / `Vec<f64>`。
- **除錯**：`self.log("...")` 或 `eprintln!`（Rust SDK 不重新導向 `println!`，請勿在 Bot 內使用 `println!`）。

> Rust 沙盒沒有網路，不接受 `Cargo.toml` / 外部 crate；請以 `rustc` + 標準庫撰寫，執行檔由裁判編譯後執行。

---

## 8. 執行環境與資源限制
| 語言 | 執行環境 | 記憶體上限 | CPU 上限 | 編譯逾時 | 單次操作逾時 | 網路 |
| --- | --- | :---: | :---: | :---: | :---: | :---: |
| Python | `python3 main.py`（Python 3.13，預裝 `numpy`） | 128 MB | 1.0 Core | — | 2 秒 | 停用 |
| JavaScript | `node main.js`（Node.js 22） | 256 MB | 1.0 Core | — | 2 秒 | 停用 |
| C++ | `g++ -std=c++20 -O2`（GCC 14） | 512 MB | 1.0 Core | 10 秒 | 2 秒 | 停用 |
| Rust | `rustc --edition=2021 -O -C codegen-units=1`（Rust 1.x） | 1024 MB | 1.0 Core | 20 秒 | 2 秒 | 停用 |
