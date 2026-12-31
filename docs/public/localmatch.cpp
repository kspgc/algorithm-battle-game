// Local match runner for Algorithm Battle Game (C++ Bots).
//
// Faithfully mirrors the Go match-judge-service game engine and protocol so
// developers can compile and test C++ bots locally against the official
// abg.hpp SDK and generate a JSON report under ./reports/.
//
// Compile (requires POSIX / Linux / macOS / WSL):
//     g++ -std=c++20 -O2 localmatch.cpp -o localmatch
//
// Usage:
//     ./localmatch <blue_bot.cpp> <red_bot.cpp>
//     ./localmatch <blue_bot.cpp> <red_bot.cpp> --timeout 2.0 --output custom.json

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

// =============================================================================
// Constants (aligned with backend/match-judge-service/internal/match)
// =============================================================================

constexpr int BOARD_ROWS = 7;
constexpr int BOARD_COLS = 13;
constexpr int INITIAL_UNIT_HEALTH = 3;
constexpr int MAX_MATCH_TURNS = 100;
constexpr double DEFAULT_REQUEST_TIMEOUT_SEC = 2.0;
constexpr std::size_t MAX_STDERR_BYTES = 64 * 1024;

constexpr const char* WINNER_BLUE = "b";
constexpr const char* WINNER_RED = "r";
constexpr const char* WINNER_DRAW = "draw";

constexpr const char* PLAYER_ONE = "player_one";
constexpr const char* PLAYER_TWO = "player_two";
constexpr const char* PLAYER_DRAW = "draw";

constexpr const char* END_REASON_NORMAL = "normal";
constexpr const char* END_REASON_TURN_LIMIT = "turn_limit";

constexpr const char* ACTION_MOVE = "move";
constexpr const char* ACTION_ATTACK = "attack";
constexpr const char* ACTION_PASS = "pass";
constexpr const char* ACTION_PUSH = "push";
constexpr const char* ACTION_PULL = "pull";
constexpr const char* ACTION_EXPLOSION = "explosion";

constexpr const char* EVENT_HURT = "hurt";
constexpr const char* EVENT_DIE = "die";
constexpr const char* EVENT_EXPLODE = "explode";
constexpr const char* EVENT_CANCEL = "cancel";

const std::array<const char*, 7> ACTION_ORDER = {
    "th", "tw0", "tw1", "la", "pu", "ta", "ma"};

// =============================================================================
// Data Models
// =============================================================================

enum class Side { Blue, Red };

const char* side_str(Side side) {
    return side == Side::Blue ? "b" : "r";
}

Side opposite_side(Side side) {
    return side == Side::Blue ? Side::Red : Side::Blue;
}

const char* opposite_winner(Side side) {
    return side == Side::Blue ? WINNER_RED : WINNER_BLUE;
}

struct Position {
    int x = 0;
    int y = 0;

    bool operator==(const Position& other) const = default;
};

struct UnitID {
    Side side = Side::Blue;
    std::string name;

    bool operator<(const UnitID& other) const {
        if (side != other.side) {
            return side < other.side;
        }
        return name < other.name;
    }
};

struct UnitState {
    Position pos;
    int health = 0;
};

struct PendingSpell {
    Side caster_side = Side::Blue;
    std::string caster_unit;
    Position center;
    int remaining_turns = 0;
};

struct ActionLog {
    std::string unit;
    std::string action;
    std::optional<std::string> direct;
    std::optional<Position> pos;
};

struct Replay {
    std::vector<std::string> init_blue;
    std::vector<std::string> init_red;
    std::vector<std::vector<ActionLog>> log;
    std::string winner;
    std::string reason;
    std::string player_one_stderr;
    std::string player_two_stderr;
};

struct ActionError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct BotIOError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// =============================================================================
// Match State (aligned with internal/match/state.go)
// =============================================================================

bool is_valid_position(Position pos) {
    if (pos.x < 0 || pos.x >= BOARD_COLS || pos.y < 0 || pos.y >= BOARD_ROWS) {
        return false;
    }
    if (pos.x == 0 || pos.x == BOARD_COLS - 1) {
        return pos.y >= 2 && pos.y <= 4;
    }
    return true;
}

std::string format_replay_unit(Side side, const std::string& name) {
    return name + "_" + side_str(side);
}

class MatchState {
public:
    MatchState() {
        for (auto& row : board_) {
            for (auto& cell : row) {
                cell.reset();
            }
        }
    }

    std::map<std::string, UnitState>& player_units(Side side) {
        return side == Side::Blue ? blue_units_ : red_units_;
    }

    const std::map<std::string, UnitState>& player_units(Side side) const {
        return side == Side::Blue ? blue_units_ : red_units_;
    }

    void add_unit(Side side, const std::string& name, Position pos, int health) {
        if (!is_valid_position(pos)) {
            throw std::runtime_error("position out of bounds");
        }
        if (board_[pos.y][pos.x].has_value()) {
            throw std::runtime_error("position already occupied");
        }
        auto& units = player_units(side);
        if (units.find(name) != units.end()) {
            throw std::runtime_error("unit already exists");
        }
        units[name] = UnitState{pos, health};
        board_[pos.y][pos.x] = UnitID{side, name};
    }

    std::optional<const char*> find_goal_winner() const {
        for (int y = 2; y <= 4; y += 1) {
            const auto& right_cell = board_[y][BOARD_COLS - 1];
            if (right_cell.has_value() && right_cell->side == Side::Blue) {
                return WINNER_BLUE;
            }
            const auto& left_cell = board_[y][0];
            if (left_cell.has_value() && left_cell->side == Side::Red) {
                return WINNER_RED;
            }
        }
        return std::nullopt;
    }

    std::vector<std::string> spell_markers_at(Position pos) const {
        if (pending_spells_.empty()) {
            return {};
        }
        std::vector<std::string> markers;
        for (const auto& [unit_id, spell] : pending_spells_) {
            int dx = pos.x - spell.center.x;
            int dy = pos.y - spell.center.y;
            if (dx >= -1 && dx <= 1 && dy >= -1 && dy <= 1) {
                markers.push_back(std::string("e_") + side_str(spell.caster_side) + "_" +
                                  std::to_string(spell.remaining_turns));
            }
        }
        if (markers.size() > 1) {
            std::sort(markers.begin(), markers.end());
        }
        return markers;
    }

    std::string format_cell_at(Position pos) const {
        std::string base;
        const auto& cell = board_[pos.y][pos.x];
        if (!cell.has_value()) {
            base = "#";
        } else {
            const auto& unit = player_units(cell->side).at(cell->name);
            base = cell->name + "_" + side_str(cell->side) + "_" +
                   std::to_string(unit.health);
        }
        auto markers = spell_markers_at(pos);
        if (markers.empty()) {
            return base;
        }
        std::string formatted = base;
        for (const auto& marker : markers) {
            formatted += "|" + marker;
        }
        return formatted;
    }

    std::vector<std::vector<std::string>> format_board() const {
        std::vector<std::vector<std::string>> rows;
        rows.reserve(BOARD_ROWS);
        for (int y = 0; y < BOARD_ROWS; y += 1) {
            std::vector<std::string> row;
            row.reserve(BOARD_COLS);
            for (int x = 0; x < BOARD_COLS; x += 1) {
                row.push_back(format_cell_at(Position{x, y}));
            }
            rows.push_back(std::move(row));
        }
        return rows;
    }

    std::vector<std::vector<std::string>> format_rotated_board() const {
        std::vector<std::vector<std::string>> rows;
        rows.reserve(BOARD_ROWS);
        for (int y = 0; y < BOARD_ROWS; y += 1) {
            std::vector<std::string> row;
            row.reserve(BOARD_COLS);
            for (int x = 0; x < BOARD_COLS; x += 1) {
                row.push_back(format_cell_at(
                    Position{BOARD_COLS - 1 - x, BOARD_ROWS - 1 - y}));
            }
            rows.push_back(std::move(row));
        }
        return rows;
    }

    std::array<std::array<std::optional<UnitID>, BOARD_COLS>, BOARD_ROWS> board_;
    std::map<UnitID, PendingSpell> pending_spells_;

private:
    std::map<std::string, UnitState> blue_units_;
    std::map<std::string, UnitState> red_units_;
};

// =============================================================================
// Actions & Rules (aligned with internal/match/action.go)
// =============================================================================

struct ActionContext {
    MatchState& state;
    Side side;
    const std::string& unit;
    const std::vector<std::string>& args;
    std::vector<ActionLog> events;
    std::vector<std::vector<ActionLog>> extra_ticks;

    void append_event(ActionLog event) {
        events.push_back(std::move(event));
    }

    void append_extra_tick(std::vector<ActionLog> tick_events) {
        if (!tick_events.empty()) {
            extra_ticks.push_back(std::move(tick_events));
        }
    }
};

const std::set<std::string> VALID_DIRECTIONS = {"up", "left", "down", "right"};

std::pair<std::string, std::vector<std::string>> parse_action_response(
    const std::string& response) {
    std::istringstream stream(response);
    std::vector<std::string> parts;
    std::string part;
    while (stream >> part) {
        parts.push_back(part);
    }
    if (parts.empty()) {
        throw ActionError("empty action response");
    }
    std::string action_name = parts.front();
    parts.erase(parts.begin());
    return {action_name, parts};
}

std::string parse_direction(const std::string& raw) {
    if (VALID_DIRECTIONS.find(raw) == VALID_DIRECTIONS.end()) {
        throw ActionError("invalid direction: \"" + raw + "\"");
    }
    return raw;
}

std::string opposite_direction(const std::string& direction) {
    if (direction == "up") {
        return "down";
    }
    if (direction == "down") {
        return "up";
    }
    if (direction == "left") {
        return "right";
    }
    if (direction == "right") {
        return "left";
    }
    return direction;
}

std::string normalize_direction_for_side(Side side, const std::string& direction) {
    if (side != Side::Red) {
        return direction;
    }
    return opposite_direction(direction);
}

Position normalize_position_for_side(Side side, Position pos) {
    if (side != Side::Red) {
        return pos;
    }
    return Position{BOARD_COLS - 1 - pos.x, BOARD_ROWS - 1 - pos.y};
}

std::string parse_direction_arg(Side side, const std::vector<std::string>& args) {
    if (args.size() != 1) {
        throw ActionError("expected 1 direction arg, got " +
                          std::to_string(args.size()));
    }
    return normalize_direction_for_side(side, parse_direction(args[0]));
}

int parse_go_int(const std::string& raw, const std::string& axis) {
    if (raw.empty()) {
        throw ActionError("invalid " + axis + " coordinate \"" + raw + "\"");
    }
    std::size_t index = 0;
    if (raw[0] == '+' || raw[0] == '-') {
        index = 1;
    }
    if (index >= raw.size()) {
        throw ActionError("invalid " + axis + " coordinate \"" + raw + "\"");
    }
    for (std::size_t i = index; i < raw.size(); i += 1) {
        if (raw[i] < '0' || raw[i] > '9') {
            throw ActionError("invalid " + axis + " coordinate \"" + raw + "\"");
        }
    }
    errno = 0;
    char* end = nullptr;
    long value = std::strtol(raw.c_str(), &end, 10);
    if (errno != 0 || end == nullptr || *end != '\0' ||
        value < INT32_MIN || value > INT32_MAX) {
        throw ActionError("invalid " + axis + " coordinate \"" + raw + "\"");
    }
    return static_cast<int>(value);
}

Position parse_position_arg(Side side, const std::vector<std::string>& args) {
    if (args.size() != 2) {
        throw ActionError("expected 2 position args (<x> <y>), got " +
                          std::to_string(args.size()));
    }
    int x = parse_go_int(args[0], "x");
    int y = parse_go_int(args[1], "y");
    return normalize_position_for_side(side, Position{x, y});
}

Position direction_offset(const std::string& direction) {
    if (direction == "up") {
        return Position{0, -1};
    }
    if (direction == "down") {
        return Position{0, 1};
    }
    if (direction == "left") {
        return Position{-1, 0};
    }
    if (direction == "right") {
        return Position{1, 0};
    }
    return Position{0, 0};
}

void cancel_pending_spell(MatchState& state, const UnitID& unit_id,
                          std::optional<std::vector<ActionLog>*> events) {
    auto found = state.pending_spells_.find(unit_id);
    if (found == state.pending_spells_.end()) {
        return;
    }
    state.pending_spells_.erase(found);
    if (events.has_value()) {
        (*events)->push_back(ActionLog{
            format_replay_unit(unit_id.side, unit_id.name), EVENT_CANCEL,
            std::nullopt, std::nullopt});
    }
}

bool move_unit(MatchState& state, Side side, const std::string& unit_name,
               const std::string& direction,
               std::optional<std::vector<ActionLog>*> events) {
    auto& units = state.player_units(side);
    auto unit_it = units.find(unit_name);
    if (unit_it == units.end() || unit_it->second.health <= 0) {
        return false;
    }

    Position offset = direction_offset(direction);
    Position target{unit_it->second.pos.x + offset.x,
                    unit_it->second.pos.y + offset.y};
    if (!is_valid_position(target)) {
        return false;
    }
    if (state.board_[target.y][target.x].has_value()) {
        return false;
    }

    UnitID unit_id{side, unit_name};
    Position old_pos = unit_it->second.pos;
    state.board_[old_pos.y][old_pos.x].reset();
    unit_it->second.pos = target;
    state.board_[target.y][target.x] = unit_id;

    if (events.has_value()) {
        (*events)->push_back(ActionLog{format_replay_unit(side, unit_name),
                                       ACTION_MOVE, direction, std::nullopt});
    }
    cancel_pending_spell(state, unit_id, events);
    return true;
}

bool damage_unit_at(MatchState& state, Position pos,
                    std::optional<std::vector<ActionLog>*> events) {
    if (!is_valid_position(pos)) {
        return false;
    }
    const auto& cell = state.board_[pos.y][pos.x];
    if (!cell.has_value()) {
        return false;
    }
    UnitID target_id = *cell;
    auto& units = state.player_units(target_id.side);
    auto unit_it = units.find(target_id.name);
    if (unit_it == units.end() || unit_it->second.health <= 0) {
        return false;
    }

    unit_it->second.health -= 1;
    if (unit_it->second.health <= 0) {
        state.board_[pos.y][pos.x].reset();
        if (events.has_value()) {
            (*events)->push_back(ActionLog{
                format_replay_unit(target_id.side, target_id.name), EVENT_DIE,
                std::nullopt, std::nullopt});
        }
        cancel_pending_spell(state, target_id, events);
        return true;
    }
    if (events.has_value()) {
        (*events)->push_back(ActionLog{
            format_replay_unit(target_id.side, target_id.name), EVENT_HURT,
            std::nullopt, std::nullopt});
    }
    return true;
}

bool advance_pending_spell(MatchState& state, const UnitID& unit_id,
                           Replay& replay) {
    auto spell_it = state.pending_spells_.find(unit_id);
    if (spell_it == state.pending_spells_.end()) {
        return false;
    }
    spell_it->second.remaining_turns -= 1;
    if (spell_it->second.remaining_turns > 0) {
        return true;
    }

    PendingSpell spell = spell_it->second;
    state.pending_spells_.erase(spell_it);

    std::vector<ActionLog> events;
    events.push_back(ActionLog{
        format_replay_unit(spell.caster_side, spell.caster_unit), EVENT_EXPLODE,
        std::nullopt, spell.center});
    for (int dy = -1; dy <= 1; dy += 1) {
        for (int dx = -1; dx <= 1; dx += 1) {
            Position target{spell.center.x + dx, spell.center.y + dy};
            damage_unit_at(state, target, &events);
        }
    }
    replay.log.push_back(std::move(events));
    return true;
}

void default_pass(ActionContext& ctx) {
    if (!ctx.args.empty()) {
        throw ActionError("expected 0 args for pass, got " +
                          std::to_string(ctx.args.size()));
    }
}

void default_move(ActionContext& ctx) {
    std::string direction = parse_direction_arg(ctx.side, ctx.args);
    move_unit(ctx.state, ctx.side, ctx.unit, direction, &ctx.events);
}

void default_attack(ActionContext& ctx) {
    std::string direction = parse_direction_arg(ctx.side, ctx.args);
    auto& units = ctx.state.player_units(ctx.side);
    auto unit_it = units.find(ctx.unit);
    if (unit_it == units.end() || unit_it->second.health <= 0) {
        return;
    }
    Position offset = direction_offset(direction);
    Position target{unit_it->second.pos.x + offset.x,
                    unit_it->second.pos.y + offset.y};
    std::vector<ActionLog> hit_events;
    if (!damage_unit_at(ctx.state, target, &hit_events)) {
        return;
    }
    ctx.append_event(ActionLog{format_replay_unit(ctx.side, ctx.unit),
                               ACTION_ATTACK, direction, std::nullopt});
    for (auto& event : hit_events) {
        ctx.append_event(std::move(event));
    }
}

void la_attack(ActionContext& ctx) {
    std::string direction = parse_direction_arg(ctx.side, ctx.args);
    auto& units = ctx.state.player_units(ctx.side);
    auto unit_it = units.find(ctx.unit);
    if (unit_it == units.end() || unit_it->second.health <= 0) {
        return;
    }
    Position unit_pos = unit_it->second.pos;
    Position fwd = direction_offset(direction);
    Position perp{fwd.y, -fwd.x};
    Position center{unit_pos.x + fwd.x, unit_pos.y + fwd.y};
    std::array<Position, 4> targets = {
        center,
        Position{unit_pos.x + 2 * fwd.x, unit_pos.y + 2 * fwd.y},
        Position{center.x + perp.x, center.y + perp.y},
        Position{center.x - perp.x, center.y - perp.y},
    };
    std::vector<ActionLog> hit_events;
    for (const auto& target : targets) {
        damage_unit_at(ctx.state, target, &hit_events);
    }
    if (hit_events.empty()) {
        return;
    }
    ctx.append_event(ActionLog{format_replay_unit(ctx.side, ctx.unit),
                               ACTION_ATTACK, direction, std::nullopt});
    for (auto& event : hit_events) {
        ctx.append_event(std::move(event));
    }
}

void pu_pull(ActionContext& ctx) {
    std::string direction = parse_direction_arg(ctx.side, ctx.args);
    auto& units = ctx.state.player_units(ctx.side);
    auto unit_it = units.find(ctx.unit);
    if (unit_it == units.end() || unit_it->second.health <= 0) {
        return;
    }
    Position unit_pos = unit_it->second.pos;
    Position offset = direction_offset(direction);
    std::optional<UnitID> target_id;
    int target_dist = 0;
    for (int dist : {2, 3}) {
        Position pos{unit_pos.x + dist * offset.x,
                     unit_pos.y + dist * offset.y};
        if (!is_valid_position(pos)) {
            break;
        }
        const auto& cell = ctx.state.board_[pos.y][pos.x];
        if (cell.has_value()) {
            target_id = *cell;
            target_dist = dist;
            break;
        }
    }
    if (!target_id.has_value() || target_dist == 0) {
        return;
    }

    std::string pull_dir = opposite_direction(direction);
    int steps = target_dist - 1;
    std::vector<ActionLog> first_move_events;
    if (!move_unit(ctx.state, target_id->side, target_id->name, pull_dir,
                   &first_move_events)) {
        return;
    }
    ctx.append_event(ActionLog{format_replay_unit(ctx.side, ctx.unit),
                               ACTION_PULL, direction, std::nullopt});
    for (auto& event : first_move_events) {
        ctx.append_event(std::move(event));
    }

    if (steps == 2) {
        std::vector<ActionLog> second_move_events;
        if (move_unit(ctx.state, target_id->side, target_id->name, pull_dir,
                      &second_move_events)) {
            ctx.append_extra_tick(std::move(second_move_events));
        }
    }
}

void ta_push(ActionContext& ctx) {
    std::string direction = parse_direction_arg(ctx.side, ctx.args);
    auto& units = ctx.state.player_units(ctx.side);
    auto unit_it = units.find(ctx.unit);
    if (unit_it == units.end() || unit_it->second.health <= 0) {
        return;
    }
    Position unit_pos = unit_it->second.pos;
    Position offset = direction_offset(direction);
    Position target_pos{unit_pos.x + offset.x, unit_pos.y + offset.y};
    if (!is_valid_position(target_pos)) {
        return;
    }
    const auto& cell = ctx.state.board_[target_pos.y][target_pos.x];
    if (!cell.has_value()) {
        return;
    }
    UnitID target_id = *cell;
    std::vector<ActionLog> first_move_events;
    if (!move_unit(ctx.state, target_id.side, target_id.name, direction,
                   &first_move_events)) {
        return;
    }
    ctx.append_event(ActionLog{format_replay_unit(ctx.side, ctx.unit),
                               ACTION_PUSH, direction, std::nullopt});
    for (auto& event : first_move_events) {
        ctx.append_event(std::move(event));
    }

    std::vector<ActionLog> second_move_events;
    if (move_unit(ctx.state, target_id.side, target_id.name, direction,
                  &second_move_events)) {
        ctx.append_extra_tick(std::move(second_move_events));
    }
}

void ma_explosion(ActionContext& ctx) {
    Position center = parse_position_arg(ctx.side, ctx.args);
    if (!is_valid_position(center)) {
        return;
    }
    UnitID caster_id{ctx.side, ctx.unit};
    ctx.state.pending_spells_[caster_id] =
        PendingSpell{ctx.side, ctx.unit, center, 2};
    ctx.append_event(ActionLog{format_replay_unit(ctx.side, ctx.unit),
                               ACTION_EXPLOSION, std::nullopt, center});
}

using ActionFunc = std::function<void(ActionContext&)>;

ActionFunc resolve_action(const std::string& unit,
                          const std::string& action_name) {
    if (unit == "th" && action_name != ACTION_MOVE && action_name != ACTION_PASS) {
        throw ActionError("unit \"" + unit + "\" cannot perform action \"" +
                          action_name + "\"");
    }
    if (unit == "la" && action_name == ACTION_ATTACK) {
        return la_attack;
    }
    if (unit == "pu" && action_name == ACTION_PULL) {
        return pu_pull;
    }
    if (unit == "ta" && action_name == ACTION_PUSH) {
        return ta_push;
    }
    if (unit == "ma" && action_name == ACTION_EXPLOSION) {
        return ma_explosion;
    }
    if (action_name == ACTION_MOVE) {
        return default_move;
    }
    if (action_name == ACTION_ATTACK) {
        return default_attack;
    }
    if (action_name == ACTION_PASS) {
        return default_pass;
    }
    throw ActionError("unknown action \"" + action_name + "\" for unit \"" +
                      unit + "\"");
}

int get_unit_max_actions(const std::string& unit) {
    return unit == "th" ? 2 : 1;
}

// =============================================================================
// Local Bot Process & Client (aligned with internal/bot/client.go)
// =============================================================================

std::string format_timeout(double timeout) {
    std::ostringstream stream;
    if (timeout == static_cast<long long>(timeout)) {
        stream << static_cast<long long>(timeout);
    } else {
        stream << timeout;
    }
    return stream.str();
}

std::string format_exit_status(int status) {
    if (WIFEXITED(status)) {
        return "process exited with code " +
               std::to_string(WEXITSTATUS(status));
    }
    if (WIFSIGNALED(status)) {
        return "process exited with signal " +
               std::to_string(WTERMSIG(status));
    }
    return "process exited";
}

void close_fd(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

void write_all_fd(int fd, const char* data, std::size_t length) {
    std::size_t written = 0;
    while (written < length) {
        ssize_t result =
            ::write(fd, data + written, length - written);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw BotIOError(std::string("send request: ") + std::strerror(errno));
        }
        written += static_cast<std::size_t>(result);
    }
}

class BotProcess {
public:
    BotProcess(const fs::path& binary, const fs::path& working_dir) {
        // Prepare strings before fork; the child must not allocate.
        std::string binary_text = binary.string();
        std::string working_dir_text = working_dir.string();

        int stdin_pipe[2];
        int stdout_pipe[2];
        int stderr_pipe[2];
        if (::pipe(stdin_pipe) != 0 || ::pipe(stdout_pipe) != 0 ||
            ::pipe(stderr_pipe) != 0) {
            throw BotIOError(std::string("create pipes: ") + std::strerror(errno));
        }

        pid_t child = ::fork();
        if (child < 0) {
            throw BotIOError(std::string("fork: ") + std::strerror(errno));
        }
        if (child == 0) {
            ::dup2(stdin_pipe[0], STDIN_FILENO);
            ::dup2(stdout_pipe[1], STDOUT_FILENO);
            ::dup2(stderr_pipe[1], STDERR_FILENO);
            ::close(stdin_pipe[0]);
            ::close(stdin_pipe[1]);
            ::close(stdout_pipe[0]);
            ::close(stdout_pipe[1]);
            ::close(stderr_pipe[0]);
            ::close(stderr_pipe[1]);
            if (::chdir(working_dir_text.c_str()) != 0) {
                ::_exit(127);
            }
            ::execl(binary_text.c_str(), binary_text.c_str(),
                    static_cast<char*>(nullptr));
            ::_exit(127);
        }

        ::close(stdin_pipe[0]);
        ::close(stdout_pipe[1]);
        ::close(stderr_pipe[1]);
        pid_ = child;
        stdin_fd_ = stdin_pipe[1];
        stdout_fd_ = stdout_pipe[0];
        stderr_fd_ = stderr_pipe[0];

        stdout_thread_ = std::thread([this]() { pump_stdout(); });
        stderr_thread_ = std::thread([this]() { pump_stderr(); });
    }

    ~BotProcess() {
        close();
    }

    BotProcess(const BotProcess&) = delete;
    BotProcess& operator=(const BotProcess&) = delete;

    void send_line(const std::string& payload) {
        if (stdin_fd_ < 0) {
            throw BotIOError("send request: bot stdin is closed");
        }
        std::string line = payload + "\n";
        write_all_fd(stdin_fd_, line.data(), line.size());
    }

    std::string read_line(double timeout) {
        auto duration =
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(std::max(0.0, timeout)));
        auto deadline = std::chrono::steady_clock::now() + duration;
        std::optional<std::optional<std::string>> item;
        {
            std::unique_lock lock(queue_mutex_);
            while (queue_.empty()) {
                if (queue_cv_.wait_until(lock, deadline) ==
                    std::cv_status::timeout) {
                    if (queue_.empty()) {
                        throw BotIOError("read response: timeout after " +
                                         format_timeout(timeout) + "s");
                    }
                }
            }
            item = queue_.front();
            queue_.pop_front();
        }
        if (item->has_value()) {
            return **item;
        }

        std::optional<std::string> exit_message = poll_exit_message(0);
        if (!exit_message.has_value()) {
            bool exited = false;
            auto deadline_wait =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
            while (std::chrono::steady_clock::now() < deadline_wait) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                exit_message = poll_exit_message(0);
                if (exit_message.has_value()) {
                    exited = true;
                    break;
                }
            }
            (void)exited;
        }
        if (exit_message.has_value()) {
            throw BotIOError("read response: EOF (" + *exit_message + ")");
        }
        throw BotIOError("read response: EOF");
    }

    std::string stderr_text() {
        std::lock_guard lock(stderr_mutex_);
        return stderr_buf_;
    }

    void close() {
        if (closed_) {
            return;
        }
        closed_ = true;
        close_fd(stdin_fd_);

        if (poll_exit_message(WNOHANG).has_value()) {
            // Already reaped.
        } else {
            bool reaped = false;
            auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
            while (std::chrono::steady_clock::now() < deadline) {
                int status = 0;
                pid_t result = ::waitpid(pid_, &status, WNOHANG);
                if (result == pid_) {
                    reaped = true;
                    break;
                }
                if (result < 0) {
                    reaped = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            if (!reaped) {
                ::kill(pid_, SIGKILL);
                int status = 0;
                while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
                }
            }
        }

        if (stderr_thread_.joinable()) {
            stderr_thread_.join();
        }
        if (stdout_thread_.joinable()) {
            stdout_thread_.join();
        }
        close_fd(stdout_fd_);
        close_fd(stderr_fd_);
    }

private:
    void push_queue(std::optional<std::string> item) {
        {
            std::lock_guard lock(queue_mutex_);
            queue_.push_back(std::move(item));
        }
        queue_cv_.notify_all();
    }

    void pump_stdout() {
        std::string pending;
        char buffer[4096];
        auto emit_line = [&](std::string line) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
                line.pop_back();
            }
            push_queue(std::move(line));
        };
        while (stdout_fd_ >= 0) {
            ssize_t read_count = ::read(stdout_fd_, buffer, sizeof(buffer));
            if (read_count < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (read_count == 0) {
                break;
            }
            pending.append(buffer, static_cast<std::size_t>(read_count));
            std::size_t newline_pos = pending.find('\n');
            while (newline_pos != std::string::npos) {
                std::string line = pending.substr(0, newline_pos);
                pending.erase(0, newline_pos + 1);
                emit_line(std::move(line));
                newline_pos = pending.find('\n');
            }
        }
        if (!pending.empty()) {
            emit_line(std::move(pending));
        }
        push_queue(std::nullopt);
    }

    void pump_stderr() {
        char buffer[4096];
        while (stderr_fd_ >= 0) {
            ssize_t read_count = ::read(stderr_fd_, buffer, sizeof(buffer));
            if (read_count < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (read_count == 0) {
                break;
            }
            std::lock_guard lock(stderr_mutex_);
            std::size_t remaining = MAX_STDERR_BYTES - std::min(MAX_STDERR_BYTES, stderr_buf_.size());
            if (remaining > 0) {
                std::size_t take = std::min<std::size_t>(remaining, static_cast<std::size_t>(read_count));
                stderr_buf_.append(buffer, take);
            }
        }
    }

    std::optional<std::string> poll_exit_message(int options) {
        if (exit_status_known_) {
            return exit_message_;
        }
        int status = 0;
        pid_t result = ::waitpid(pid_, &status, options | WNOHANG);
        if (result == pid_) {
            exit_status_known_ = true;
            exit_message_ = format_exit_status(status);
            reaped_ = true;
            return exit_message_;
        }
        return std::nullopt;
    }

    pid_t pid_ = -1;
    int stdin_fd_ = -1;
    int stdout_fd_ = -1;
    int stderr_fd_ = -1;
    std::thread stdout_thread_;
    std::thread stderr_thread_;
    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<std::optional<std::string>> queue_;
    std::mutex stderr_mutex_;
    std::string stderr_buf_;
    bool closed_ = false;
    bool exit_status_known_ = false;
    bool reaped_ = false;
    std::optional<std::string> exit_message_;
};

class BotClient {
public:
    explicit BotClient(std::unique_ptr<BotProcess> process)
        : process_(std::move(process)) {}

    std::string init_request(Side side, double timeout) {
        process_->send_line(std::string("init ") + side_str(side));
        return process_->read_line(timeout);
    }

    std::string action_request(
        const std::string& unit_name,
        const std::vector<std::vector<std::string>>& board, double timeout) {
        std::ostringstream payload;
        payload << unit_name;
        for (const auto& row : board) {
            payload << "\n";
            for (std::size_t index = 0; index < row.size(); index += 1) {
                if (index > 0) {
                    payload << " ";
                }
                payload << row[index];
            }
        }
        process_->send_line(payload.str());
        return process_->read_line(timeout);
    }

    std::string stderr_text() {
        return process_->stderr_text();
    }

    void close() {
        process_->close();
    }

private:
    std::unique_ptr<BotProcess> process_;
};

// =============================================================================
// Match Runner (aligned with internal/match/runner.go)
// =============================================================================

void set_forfeit_result(Replay& replay, Side losing_side,
                        const std::string& reason) {
    replay.winner = opposite_winner(losing_side);
    replay.reason = reason;
}

std::vector<std::string> parse_init_units(const std::string& response) {
    std::istringstream stream(response);
    std::vector<std::string> units;
    std::string unit;
    while (stream >> unit) {
        units.push_back(unit);
    }
    if (units.size() != 3) {
        throw ActionError("expected 3 units, got " +
                          std::to_string(units.size()));
    }
    std::set<std::string> seen;
    for (const auto& value : units) {
        if (value != "th" && value != "tw" && value != "la" &&
            value != "pu" && value != "ta" && value != "ma") {
            throw ActionError("invalid unit: \"" + value + "\"");
        }
        if (seen.find(value) != seen.end()) {
            throw ActionError("duplicate unit: \"" + value + "\"");
        }
        seen.insert(value);
    }
    return units;
}

void add_initial_units(MatchState& state, Side side,
                       const std::vector<std::string>& units) {
    for (std::size_t index = 0; index < units.size(); index += 1) {
        int i = static_cast<int>(index);
        int base_x;
        int twin_x;
        int y;
        if (side == Side::Blue) {
            base_x = 0;
            twin_x = 1;
            y = i + 2;
        } else {
            base_x = 12;
            twin_x = 11;
            y = 4 - i;
        }
        const std::string& unit = units[index];
        if (unit == "tw") {
            state.add_unit(side, "tw1", Position{base_x, y}, INITIAL_UNIT_HEALTH);
            state.add_unit(side, "tw0", Position{twin_x, y}, INITIAL_UNIT_HEALTH);
        } else {
            state.add_unit(side, unit, Position{base_x, y}, INITIAL_UNIT_HEALTH);
        }
    }
}

void request_and_execute_action(Side side, BotClient& client,
                                const std::string& unit_name,
                                MatchState& state, Replay& replay,
                                double timeout) {
    auto board = side == Side::Red ? state.format_rotated_board()
                                   : state.format_board();
    std::string response = client.action_request(unit_name, board, timeout);
    auto [action_name, args] = parse_action_response(response);
    ActionFunc action_fn = resolve_action(unit_name, action_name);

    ActionContext ctx{state, side, unit_name, args, {}, {}};
    action_fn(ctx);

    if (!ctx.events.empty()) {
        replay.log.push_back(std::move(ctx.events));
    }
    for (auto& tick : ctx.extra_ticks) {
        replay.log.push_back(std::move(tick));
    }
}

bool play_side_turn(Side side, BotClient& client, MatchState& state,
                    Replay& replay, double timeout) {
    for (const char* unit_name_ptr : ACTION_ORDER) {
        std::string unit_name = unit_name_ptr;
        auto& units = state.player_units(side);
        auto unit_it = units.find(unit_name);
        if (unit_it == units.end() || unit_it->second.health <= 0) {
            continue;
        }

        UnitID unit_id{side, unit_name};
        if (advance_pending_spell(state, unit_id, replay)) {
            auto winner = state.find_goal_winner();
            if (winner.has_value()) {
                replay.winner = *winner;
                replay.reason = END_REASON_NORMAL;
                return true;
            }
            continue;
        }

        int max_actions = get_unit_max_actions(unit_name);
        for (int step = 0; step < max_actions; step += 1) {
            try {
                request_and_execute_action(side, client, unit_name, state,
                                           replay, timeout);
            } catch (const std::exception& exception) {
                set_forfeit_result(replay, side,
                                   "unit " + unit_name + " step " +
                                       std::to_string(step + 1) + ": " +
                                       exception.what());
                return true;
            }
            auto winner = state.find_goal_winner();
            if (winner.has_value()) {
                replay.winner = *winner;
                replay.reason = END_REASON_NORMAL;
                return true;
            }
        }
    }
    return false;
}

Replay run_single_game(const fs::path& blue_binary,
                       const fs::path& red_binary,
                       const fs::path& blue_workdir,
                       const fs::path& red_workdir, double timeout) {
    MatchState state;
    Replay replay;

    std::unique_ptr<BotClient> blue_client;
    std::unique_ptr<BotClient> red_client;

    try {
        blue_client = std::make_unique<BotClient>(
            std::make_unique<BotProcess>(blue_binary, blue_workdir));
    } catch (const std::exception& exception) {
        set_forfeit_result(replay, Side::Blue,
                           std::string("player one init failed: ") +
                               exception.what());
        return replay;
    }
    try {
        red_client = std::make_unique<BotClient>(
            std::make_unique<BotProcess>(red_binary, red_workdir));
    } catch (const std::exception& exception) {
        blue_client->close();
        replay.player_one_stderr = blue_client->stderr_text();
        set_forfeit_result(replay, Side::Red,
                           std::string("player two init failed: ") +
                               exception.what());
        return replay;
    }

    std::vector<std::string> blue_units;
    std::vector<std::string> red_units;

    try {
        std::string blue_init = blue_client->init_request(Side::Blue, timeout);
        blue_units = parse_init_units(blue_init);
    } catch (const std::exception& exception) {
        set_forfeit_result(replay, Side::Blue,
                           std::string("player one init failed: ") +
                               exception.what());
        blue_client->close();
        red_client->close();
        replay.player_one_stderr = blue_client->stderr_text();
        replay.player_two_stderr = red_client->stderr_text();
        return replay;
    }
    try {
        std::string red_init = red_client->init_request(Side::Red, timeout);
        red_units = parse_init_units(red_init);
    } catch (const std::exception& exception) {
        set_forfeit_result(replay, Side::Red,
                           std::string("player two init failed: ") +
                               exception.what());
        blue_client->close();
        red_client->close();
        replay.player_one_stderr = blue_client->stderr_text();
        replay.player_two_stderr = red_client->stderr_text();
        return replay;
    }

    try {
        add_initial_units(state, Side::Blue, blue_units);
        add_initial_units(state, Side::Red, red_units);
    } catch (const std::exception& exception) {
        set_forfeit_result(replay, Side::Blue,
                           std::string("setup failed: ") + exception.what());
        blue_client->close();
        red_client->close();
        replay.player_one_stderr = blue_client->stderr_text();
        replay.player_two_stderr = red_client->stderr_text();
        return replay;
    }
    replay.init_blue = blue_units;
    replay.init_red = red_units;

    bool finished = false;
    for (int turn = 0; turn < MAX_MATCH_TURNS; turn += 1) {
        if (play_side_turn(Side::Blue, *blue_client, state, replay, timeout)) {
            finished = true;
            break;
        }
        if (play_side_turn(Side::Red, *red_client, state, replay, timeout)) {
            finished = true;
            break;
        }
    }
    if (!finished) {
        replay.winner = WINNER_DRAW;
        replay.reason = END_REASON_TURN_LIMIT;
    }

    blue_client->close();
    red_client->close();
    replay.player_one_stderr = blue_client->stderr_text();
    replay.player_two_stderr = red_client->stderr_text();
    return replay;
}

// =============================================================================
// Report Builder & JSON
// =============================================================================

const char* translate_winner(const std::string& board_winner) {
    if (board_winner == WINNER_BLUE) {
        return PLAYER_ONE;
    }
    if (board_winner == WINNER_RED) {
        return PLAYER_TWO;
    }
    return PLAYER_DRAW;
}

std::pair<long long, long long> score_for_winner(const std::string& player_winner) {
    if (player_winner == PLAYER_ONE) {
        return {1, 0};
    }
    if (player_winner == PLAYER_TWO) {
        return {0, 1};
    }
    return {0, 0};
}

struct Json {
    enum class Type { Null, Int, Str, Array, Object };

    Type type = Type::Null;
    long long int_value = 0;
    std::string string_value;
    std::vector<Json> array_value;
    std::vector<std::pair<std::string, Json>> object_value;

    static Json null() {
        return Json{};
    }

    static Json integer(long long value) {
        Json json;
        json.type = Type::Int;
        json.int_value = value;
        return json;
    }

    static Json str(std::string value) {
        Json json;
        json.type = Type::Str;
        json.string_value = std::move(value);
        return json;
    }

    static Json array(std::vector<Json> items) {
        Json json;
        json.type = Type::Array;
        json.array_value = std::move(items);
        return json;
    }

    static Json object(std::vector<std::pair<std::string, Json>> entries) {
        Json json;
        json.type = Type::Object;
        json.object_value = std::move(entries);
        return json;
    }

    static void write_string(std::string& output, const std::string& value) {
        output.push_back('"');
        for (unsigned char byte : value) {
            switch (byte) {
                case '"':
                    output += "\\\"";
                    break;
                case '\\':
                    output += "\\\\";
                    break;
                case '\n':
                    output += "\\n";
                    break;
                case '\r':
                    output += "\\r";
                    break;
                case '\t':
                    output += "\\t";
                    break;
                case '\b':
                    output += "\\b";
                    break;
                case '\f':
                    output += "\\f";
                    break;
                default:
                    if (byte < 0x20) {
                        char buffer[8];
                        std::snprintf(buffer, sizeof(buffer), "\\u%04x", byte);
                        output += buffer;
                    } else {
                        output.push_back(static_cast<char>(byte));
                    }
                    break;
            }
        }
        output.push_back('"');
    }

    void write_to(std::string& output, int indent) const {
        switch (type) {
            case Type::Null:
                output += "null";
                break;
            case Type::Int:
                output += std::to_string(int_value);
                break;
            case Type::Str:
                write_string(output, string_value);
                break;
            case Type::Array:
                if (array_value.empty()) {
                    output += "[]";
                    break;
                }
                output += "[\n";
                for (std::size_t index = 0; index < array_value.size();
                     index += 1) {
                    output.append(static_cast<std::size_t>(indent + 2), ' ');
                    array_value[index].write_to(output, indent + 2);
                    if (index + 1 < array_value.size()) {
                        output.push_back(',');
                    }
                    output.push_back('\n');
                }
                output.append(static_cast<std::size_t>(indent), ' ');
                output.push_back(']');
                break;
            case Type::Object:
                if (object_value.empty()) {
                    output += "{}";
                    break;
                }
                output += "{\n";
                for (std::size_t index = 0; index < object_value.size();
                     index += 1) {
                    output.append(static_cast<std::size_t>(indent + 2), ' ');
                    write_string(output, object_value[index].first);
                    output += ": ";
                    object_value[index].second.write_to(output, indent + 2);
                    if (index + 1 < object_value.size()) {
                        output.push_back(',');
                    }
                    output.push_back('\n');
                }
                output.append(static_cast<std::size_t>(indent), ' ');
                output.push_back('}');
                break;
        }
    }

    std::string render() const {
        std::string output;
        write_to(output, 0);
        return output;
    }
};

Json action_log_to_json(const ActionLog& event) {
    std::vector<std::pair<std::string, Json>> entries;
    entries.emplace_back("unit", Json::str(event.unit));
    entries.emplace_back("action", Json::str(event.action));
    entries.emplace_back("direct", event.direct.has_value()
                                     ? Json::str(*event.direct)
                                     : Json::null());
    if (event.pos.has_value()) {
        entries.emplace_back(
            "pos", Json::object({
                       {"X", Json::integer(event.pos->x)},
                       {"Y", Json::integer(event.pos->y)},
                   }));
    }
    return Json::object(std::move(entries));
}

Json replay_to_json(const Replay& replay) {
    std::vector<Json> log_entries;
    log_entries.reserve(replay.log.size());
    for (const auto& tick : replay.log) {
        std::vector<Json> events;
        events.reserve(tick.size());
        for (const auto& event : tick) {
            events.push_back(action_log_to_json(event));
        }
        log_entries.push_back(Json::array(std::move(events)));
    }
    std::vector<Json> blue_units;
    for (const auto& unit : replay.init_blue) {
        blue_units.push_back(Json::str(unit));
    }
    std::vector<Json> red_units;
    for (const auto& unit : replay.init_red) {
        red_units.push_back(Json::str(unit));
    }
    return Json::object({
        {"init",
         Json::object({{"unit",
                        Json::object({{"b", Json::array(std::move(blue_units))},
                                      {"r", Json::array(std::move(red_units))}})}})},
        {"log", Json::array(std::move(log_entries))},
        {"result",
         Json::object({{"winner", Json::str(replay.winner)},
                       {"reason", Json::str(replay.reason)}})},
    });
}

bool file_exists(const fs::path& path) {
    std::error_code error;
    return fs::is_regular_file(path, error);
}

std::string read_file_to_string(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("open " + path.string());
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

void copy_file_checked(const fs::path& source, const fs::path& destination) {
    std::error_code error;
    fs::copy_file(source, destination,
                  fs::copy_options::overwrite_existing, error);
    if (error) {
        throw std::runtime_error("copy " + source.string() + " to " +
                                 destination.string() + ": " + error.message());
    }
}

struct CommandResult {
    int exit_code = -1;
    std::string output;
};

CommandResult run_capture(const std::vector<std::string>& args,
                          const fs::path& cwd) {
    int pipe_fds[2];
    if (::pipe(pipe_fds) != 0) {
        throw std::runtime_error(std::string("pipe: ") + std::strerror(errno));
    }
    pid_t child = ::fork();
    if (child < 0) {
        throw std::runtime_error(std::string("fork: ") + std::strerror(errno));
    }
    if (child == 0) {
        if (::chdir(cwd.c_str()) != 0) {
            std::fprintf(stderr, "chdir failed: %s\n", std::strerror(errno));
            ::_exit(127);
        }
        ::dup2(pipe_fds[1], STDOUT_FILENO);
        ::dup2(pipe_fds[1], STDERR_FILENO);
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& arg : args) {
            argv.push_back(const_cast<char*>(arg.c_str()));
        }
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        std::fprintf(stderr, "exec failed: %s\n", std::strerror(errno));
        ::_exit(127);
    }

    ::close(pipe_fds[1]);
    std::string output;
    char buffer[4096];
    while (true) {
        ssize_t read_count = ::read(pipe_fds[0], buffer, sizeof(buffer));
        if (read_count < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (read_count == 0) {
            break;
        }
        output.append(buffer, static_cast<std::size_t>(read_count));
    }
    ::close(pipe_fds[0]);

    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    CommandResult result;
    result.output = output;
    if (WIFEXITED(status)) {
        result.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.exit_code = 128 + WTERMSIG(status);
    }
    return result;
}

struct TempDir {
    fs::path path;

    explicit TempDir(const std::string& prefix) {
        auto now = std::chrono::system_clock::now().time_since_epoch();
        auto nanos =
            std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
        std::ostringstream name;
        name << prefix << "_" << ::getpid() << "_" << nanos;
        path = fs::temp_directory_path() / name.str();
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

fs::path compile_cpp_bot(const fs::path& source,
                         const fs::path& sdk_file,
                         const fs::path& build_dir) {
    fs::create_directories(build_dir);
    copy_file_checked(source, build_dir / "main.cpp");
    copy_file_checked(sdk_file, build_dir / "abg.hpp");
    fs::path binary = build_dir / "bot";
    CommandResult result = run_capture(
        {"g++", "-std=c++20", "-O2", "-o", binary.string(), "main.cpp"},
        build_dir);
    if (result.exit_code != 0) {
        std::string output = result.output;
        while (!output.empty() &&
               (output.back() == '\n' || output.back() == '\r')) {
            output.pop_back();
        }
        throw std::runtime_error("failed to compile " + source.string() +
                                 ":\n" + output);
    }
    return binary;
}

std::optional<fs::path> find_sdk_file(const std::optional<fs::path>& explicit_sdk_dir,
                                      const std::string& filename,
                                      const fs::path& exe_dir) {
    if (explicit_sdk_dir.has_value()) {
        fs::path candidate = *explicit_sdk_dir / filename;
        if (!file_exists(candidate)) {
            throw std::runtime_error(filename + " not found in --sdk-dir: " +
                                     explicit_sdk_dir->string());
        }
        return candidate;
    }

    std::vector<fs::path> directories;
    directories.push_back(exe_dir);
    if (exe_dir.has_parent_path()) {
        fs::path parent = exe_dir.parent_path();
        directories.push_back(parent / "download");
        if (parent.has_parent_path()) {
            fs::path root = parent.parent_path();
            directories.push_back(root / "backend/match-judge-service/sdk/cpp");
            directories.push_back(root / "frontend/web-frontend/public/download");
            directories.push_back(root / "docs/public");
            directories.push_back(
                root / "algorithm-battle-game-backend/match-judge-service/sdk/cpp");
        }
    }
    std::error_code error;
    fs::path cwd = fs::current_path(error);
    if (!error) {
        directories.push_back(cwd / "backend/match-judge-service/sdk/cpp");
        directories.push_back(cwd / "frontend/web-frontend/public/download");
        directories.push_back(cwd / "docs/public");
    }
    for (const auto& directory : directories) {
        fs::path candidate = directory / filename;
        if (file_exists(candidate)) {
            return candidate;
        }
    }
    return std::nullopt;
}

struct NowInfo {
    std::string file_stamp;
    std::string iso;
};

NowInfo now_info() {
    auto now = std::chrono::system_clock::now();
    auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                      now.time_since_epoch())
                      .count() %
                  1000;
    std::time_t seconds =
        std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    gmtime_r(&seconds, &tm);
    char stamp_buffer[64];
    std::snprintf(stamp_buffer, sizeof(stamp_buffer),
                  "%04d%02d%02d_%02d%02d%02d_%03lld", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                  static_cast<long long>(millis));
    char iso_buffer[64];
    std::snprintf(iso_buffer, sizeof(iso_buffer),
                  "%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ", tm.tm_year + 1900,
                  tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                  static_cast<long long>(millis));
    return NowInfo{stamp_buffer, iso_buffer};
}

std::string sanitize_name(const std::string& name) {
    std::string cleaned;
    bool previous_separator = false;
    for (unsigned char character : name) {
        bool allowed = (character >= 'A' && character <= 'Z') ||
                       (character >= 'a' && character <= 'z') ||
                       (character >= '0' && character <= '9') ||
                       character == '_' || character == '-';
        if (allowed) {
            cleaned.push_back(static_cast<char>(character));
            previous_separator = false;
        } else if (!previous_separator) {
            cleaned.push_back('_');
            previous_separator = true;
        }
    }
    std::size_t start = cleaned.find_first_not_of('_');
    if (start == std::string::npos) {
        return "bot";
    }
    std::size_t end = cleaned.find_last_not_of('_');
    return cleaned.substr(start, end - start + 1);
}

Json build_report_json(const std::string& match_id,
                       const fs::path& blue_bot,
                       const fs::path& red_bot,
                       const Replay& replay,
                       const std::string& created_at) {
    const char* player_winner = translate_winner(replay.winner);
    auto [p1_score, p2_score] = score_for_winner(player_winner);

    std::vector<std::pair<std::string, Json>> game_entries;
    game_entries.emplace_back("game_number", Json::integer(1));
    game_entries.emplace_back("first_mover", Json::str(PLAYER_ONE));
    game_entries.emplace_back("winner", Json::str(player_winner));
    game_entries.emplace_back("player_one_score", Json::integer(p1_score));
    game_entries.emplace_back("player_two_score", Json::integer(p2_score));
    game_entries.emplace_back("termination_reason", Json::str(replay.reason));
    game_entries.emplace_back(
        "replay_frames", Json::array({replay_to_json(replay)}));
    if (!replay.player_one_stderr.empty()) {
        game_entries.emplace_back("player_one_stderr",
                                  Json::str(replay.player_one_stderr));
    }
    if (!replay.player_two_stderr.empty()) {
        game_entries.emplace_back("player_two_stderr",
                                  Json::str(replay.player_two_stderr));
    }

    return Json::object({
        {"match_id", Json::str(match_id)},
        {"seed", Json::integer(0)},
        {"created_at", Json::str(created_at)},
        {"player_one",
         Json::object({{"side", Json::str("b")},
                       {"bot_path", Json::str(blue_bot.string())}})},
        {"player_two",
         Json::object({{"side", Json::str("r")},
                       {"bot_path", Json::str(red_bot.string())}})},
        {"winner", Json::str(player_winner)},
        {"player_one_total_score", Json::integer(p1_score)},
        {"player_two_total_score", Json::integer(p2_score)},
        {"games", Json::array({Json::object(std::move(game_entries))})},
    });
}

// =============================================================================
// CLI
// =============================================================================

struct CliOptions {
    fs::path blue_bot;
    fs::path red_bot;
    std::optional<fs::path> sdk_dir;
    double timeout = DEFAULT_REQUEST_TIMEOUT_SEC;
    std::optional<fs::path> output;
};

CliOptions parse_cli(int argc, char** argv) {
    std::vector<std::string> positionals;
    CliOptions options;
    for (int index = 1; index < argc; index += 1) {
        std::string argument = argv[index];
        std::string flag = argument;
        std::optional<std::string> inline_value;
        std::size_t equals_pos = argument.find('=');
        if (equals_pos != std::string::npos && argument.rfind("--", 0) == 0) {
            flag = argument.substr(0, equals_pos);
            inline_value = argument.substr(equals_pos + 1);
        }
        auto take_value = [&](const std::string& name) -> std::string {
            if (inline_value.has_value()) {
                return *inline_value;
            }
            index += 1;
            if (index >= argc) {
                throw std::runtime_error(name + " requires a value");
            }
            return argv[index];
        };
        if (flag == "--sdk-dir") {
            options.sdk_dir = fs::path(take_value("--sdk-dir"));
        } else if (flag == "--timeout") {
            std::string value = take_value("--timeout");
            try {
                std::size_t consumed = 0;
                options.timeout = std::stod(value, &consumed);
                if (consumed != value.size()) {
                    throw std::invalid_argument("trailing");
                }
            } catch (const std::exception&) {
                throw std::runtime_error("invalid --timeout value: " + value);
            }
        } else if (flag == "--output") {
            options.output = fs::path(take_value("--output"));
        } else if (flag == "-h" || flag == "--help") {
            throw std::runtime_error(
                "usage: localmatch <blue_bot.cpp> <red_bot.cpp> [--sdk-dir DIR] "
                "[--timeout SEC] [--output PATH]");
        } else if (!argument.empty() && argument[0] == '-') {
            throw std::runtime_error("unknown option: " + argument);
        } else {
            positionals.push_back(argument);
        }
    }
    if (positionals.size() != 2) {
        throw std::runtime_error(
            "expected two bot source files: <blue_bot.cpp> <red_bot.cpp>");
    }
    options.blue_bot = positionals[0];
    options.red_bot = positionals[1];
    return options;
}

int run(int argc, char** argv) {
    CliOptions options;
    try {
        options = parse_cli(argc, argv);
    } catch (const std::exception& exception) {
        std::cerr << "Error: " << exception.what() << "\n";
        return 2;
    }

    std::error_code error;
    fs::path blue_bot = fs::canonical(options.blue_bot, error);
    if (error || !file_exists(blue_bot)) {
        std::cerr << "Error: blue bot file not found: "
                  << options.blue_bot.string() << "\n";
        return 2;
    }
    error.clear();
    fs::path red_bot = fs::canonical(options.red_bot, error);
    if (error || !file_exists(red_bot)) {
        std::cerr << "Error: red bot file not found: "
                  << options.red_bot.string() << "\n";
        return 2;
    }
    if (options.timeout <= 0.0) {
        std::cerr << "Error: --timeout must be positive\n";
        return 2;
    }

    fs::path exe_dir = fs::current_path(error);
    if (fs::exists("/proc/self/exe")) {
        std::error_code exe_error;
        fs::path exe_path = fs::canonical("/proc/self/exe", exe_error);
        if (!exe_error && exe_path.has_parent_path()) {
            exe_dir = exe_path.parent_path();
        }
    } else if (argc > 0 && argv[0] != nullptr) {
        std::error_code arg_error;
        fs::path exe_path = fs::absolute(argv[0], arg_error);
        if (!arg_error && exe_path.has_parent_path()) {
            exe_dir = exe_path.parent_path();
        }
    }

    std::optional<fs::path> sdk_file;
    try {
        sdk_file = find_sdk_file(options.sdk_dir, "abg.hpp", exe_dir);
    } catch (const std::exception& exception) {
        std::cerr << "Error: " << exception.what() << "\n";
        return 2;
    }
    if (!sdk_file.has_value()) {
        std::cerr << "Error: abg.hpp was not auto-detected; pass --sdk-dir or "
                     "keep abg.hpp next to localmatch\n";
        return 2;
    }

    TempDir temp("abg_localmatch_cpp");
    fs::path blue_dir = temp.path / "blue";
    fs::path red_dir = temp.path / "red";
    fs::path blue_binary;
    fs::path red_binary;
    try {
        blue_binary = compile_cpp_bot(blue_bot, *sdk_file, blue_dir);
    } catch (const std::exception& exception) {
        std::cerr << "Error: player one compile failed: " << exception.what()
                  << "\n";
        return 1;
    }
    try {
        red_binary = compile_cpp_bot(red_bot, *sdk_file, red_dir);
    } catch (const std::exception& exception) {
        std::cerr << "Error: player two compile failed: " << exception.what()
                  << "\n";
        return 1;
    }

    NowInfo now = now_info();
    std::string timestamp = now.file_stamp;
    std::string blue_label =
        sanitize_name(blue_bot.stem().string());
    std::string red_label = sanitize_name(red_bot.stem().string());
    std::string match_id =
        "local_" + timestamp + "_" + blue_label + "_vs_" + red_label;

    Replay replay = run_single_game(blue_binary, red_binary, blue_dir, red_dir,
                                    options.timeout);
    Json report = build_report_json(match_id, blue_bot, red_bot, replay,
                                    now.iso);

    fs::path reports_dir = exe_dir / "reports";
    fs::create_directories(reports_dir, error);
    if (error) {
        std::cerr << "Error: create reports dir " << reports_dir.string()
                  << ": " << error.message() << "\n";
        return 1;
    }

    fs::path output_path;
    if (options.output.has_value()) {
        output_path = options.output->is_absolute()
                          ? *options.output
                          : reports_dir / *options.output;
        if (output_path.has_parent_path()) {
            fs::create_directories(output_path.parent_path(), error);
            if (error) {
                std::cerr << "Error: create output dir "
                          << output_path.parent_path().string() << ": "
                          << error.message() << "\n";
                return 1;
            }
        }
    } else {
        output_path = reports_dir /
                      ("report_" + timestamp + "_" + blue_label + "_vs_" +
                       red_label + ".json");
    }

    std::ofstream output(output_path, std::ios::binary);
    if (!output) {
        std::cerr << "Error: write report " << output_path.string() << "\n";
        return 1;
    }
    output << report.render() << "\n";
    output.close();

    std::cout << "Match ID : " << match_id << "\n";
    std::cout << "Winner   : " << translate_winner(replay.winner)
              << " (board side: " << replay.winner << ")\n";
    std::cout << "Reason   : " << replay.reason << "\n";
    std::cout << "Ticks    : " << replay.log.size() << "\n";
    std::cout << "Report   : " << output_path.string() << "\n";
    return 0;
}

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    return run(argc, argv);
}
