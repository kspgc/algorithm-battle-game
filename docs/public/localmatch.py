#!/usr/bin/env python3
"""Local match runner for Algorithm Battle Game (Python Bots).

Faithfully mirrors the Go match-judge-service game engine and protocol so
developers can test Python bots locally against the official ``abg`` SDK and
generate a JSON report under ``./reports/`` (sibling to this script).

Usage:
    python localmatch.py <blue_bot.py> <red_bot.py>
    python localmatch.py <blue_bot.py> <red_bot.py> --timeout 2.0 --output custom.json
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass, field
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import queue
import re
import subprocess
import sys
import threading
from typing import Any, Callable

# =============================================================================
# Constants (aligned with backend/match-judge-service/internal/match)
# =============================================================================

BOARD_ROWS = 7
BOARD_COLS = 13
INITIAL_UNIT_HEALTH = 3
MAX_MATCH_TURNS = 100
DEFAULT_REQUEST_TIMEOUT_SEC = 2.0
MAX_STDERR_BYTES = 64 * 1024

SIDE_BLUE = "b"
SIDE_RED = "r"

WINNER_BLUE = "b"
WINNER_RED = "r"
WINNER_DRAW = "draw"

PLAYER_ONE = "player_one"
PLAYER_TWO = "player_two"
PLAYER_DRAW = "draw"

END_REASON_NORMAL = "normal"
END_REASON_TURN_LIMIT = "turn_limit"

DIRECTION_UP = "up"
DIRECTION_LEFT = "left"
DIRECTION_DOWN = "down"
DIRECTION_RIGHT = "right"
VALID_DIRECTIONS = frozenset(
    {DIRECTION_UP, DIRECTION_LEFT, DIRECTION_DOWN, DIRECTION_RIGHT}
)

ACTION_MOVE = "move"
ACTION_ATTACK = "attack"
ACTION_PASS = "pass"
ACTION_PUSH = "push"
ACTION_PULL = "pull"
ACTION_EXPLOSION = "explosion"

EVENT_HURT = "hurt"
EVENT_DIE = "die"
EVENT_EXPLODE = "explode"
EVENT_CANCEL = "cancel"

VALID_UNIT_CODES = frozenset({"th", "tw", "la", "pu", "ta", "ma"})
ACTION_ORDER = ("th", "tw0", "tw1", "la", "pu", "ta", "ma")

_INT_RE = re.compile(r"^[+-]?\d+$")


# =============================================================================
# Data Models
# =============================================================================


@dataclass(frozen=True)
class Position:
    x: int
    y: int

    def to_replay_dict(self) -> dict[str, int]:
        return {"X": self.x, "Y": self.y}


@dataclass(frozen=True)
class UnitID:
    side: str
    name: str


@dataclass
class UnitState:
    pos: Position
    health: int


@dataclass
class PendingSpell:
    caster_side: str
    caster_unit: str
    center: Position
    remaining_turns: int


@dataclass
class ActionLog:
    unit: str
    action: str
    direct: str | None = None
    pos: Position | None = None

    def to_dict(self) -> dict[str, Any]:
        payload: dict[str, Any] = {
            "unit": self.unit,
            "action": self.action,
            "direct": self.direct,
        }
        if self.pos is not None:
            payload["pos"] = self.pos.to_replay_dict()
        return payload


@dataclass
class Replay:
    init_units: dict[str, list[str]] = field(default_factory=dict)
    log: list[list[ActionLog]] = field(default_factory=list)
    winner: str = ""
    reason: str = ""
    player_one_stderr: str = ""
    player_two_stderr: str = ""

    def to_dict(self) -> dict[str, Any]:
        return {
            "init": {
                "unit": self.init_units,
            },
            "log": [[event.to_dict() for event in tick] for tick in self.log],
            "result": {
                "winner": self.winner,
                "reason": self.reason,
            },
        }


# =============================================================================
# Match State (aligned with internal/match/state.go)
# =============================================================================


def is_valid_position(pos: Position) -> bool:
    if pos.x < 0 or pos.x >= BOARD_COLS or pos.y < 0 or pos.y >= BOARD_ROWS:
        return False
    if pos.x == 0 or pos.x == BOARD_COLS - 1:
        return 2 <= pos.y <= 4
    return True


def format_replay_unit(side: str, name: str) -> str:
    return f"{name}_{side}"


class MatchState:
    def __init__(self) -> None:
        self.units_by_side: dict[str, dict[str, UnitState]] = {
            SIDE_BLUE: {},
            SIDE_RED: {},
        }
        self.board: list[list[UnitID | None]] = [
            [None for _ in range(BOARD_COLS)] for _ in range(BOARD_ROWS)
        ]
        self.pending_spells: dict[UnitID, PendingSpell] = {}

    def player_units(self, side: str) -> dict[str, UnitState]:
        if side == SIDE_RED:
            return self.units_by_side[SIDE_RED]
        return self.units_by_side[SIDE_BLUE]

    def add_unit(self, side: str, name: str, pos: Position, health: int) -> None:
        if not is_valid_position(pos):
            raise ValueError("position out of bounds")
        if self.board[pos.y][pos.x] is not None:
            raise ValueError("position already occupied")
        if side not in (SIDE_BLUE, SIDE_RED):
            raise ValueError("invalid player side")

        units = self.units_by_side[side]
        if name in units:
            raise ValueError("unit already exists")

        units[name] = UnitState(pos=pos, health=health)
        self.board[pos.y][pos.x] = UnitID(side=side, name=name)

    def find_goal_winner(self) -> tuple[str, bool]:
        for y in range(2, 5):
            right_cell = self.board[y][BOARD_COLS - 1]
            if right_cell is not None and right_cell.side == SIDE_BLUE:
                return WINNER_BLUE, True
            left_cell = self.board[y][0]
            if left_cell is not None and left_cell.side == SIDE_RED:
                return WINNER_RED, True
        return "", False

    def spell_markers_at(self, pos: Position) -> list[str]:
        if not self.pending_spells:
            return []
        markers: list[str] = []
        for spell in self.pending_spells.values():
            dx = pos.x - spell.center.x
            dy = pos.y - spell.center.y
            if -1 <= dx <= 1 and -1 <= dy <= 1:
                markers.append(f"e_{spell.caster_side}_{spell.remaining_turns}")
        if len(markers) > 1:
            markers.sort()
        return markers

    def format_cell_at(self, pos: Position) -> str:
        cell = self.board[pos.y][pos.x]
        if cell is None:
            base = "#"
        else:
            unit = self.units_by_side[cell.side][cell.name]
            base = f"{cell.name}_{cell.side}_{unit.health}"

        markers = self.spell_markers_at(pos)
        if not markers:
            return base
        return base + "|" + "|".join(markers)

    def format_board(self) -> list[list[str]]:
        return [
            [self.format_cell_at(Position(x, y)) for x in range(BOARD_COLS)]
            for y in range(BOARD_ROWS)
        ]

    def format_rotated_board(self) -> list[list[str]]:
        return [
            [
                self.format_cell_at(Position(BOARD_COLS - 1 - x, BOARD_ROWS - 1 - y))
                for x in range(BOARD_COLS)
            ]
            for y in range(BOARD_ROWS)
        ]


# =============================================================================
# Actions & Rules (aligned with internal/match/action.go)
# =============================================================================


class ActionError(Exception):
    """Player-caused action parsing/validation error (results in forfeit)."""


@dataclass
class ActionContext:
    state: MatchState
    side: str
    unit: str
    args: list[str]
    events: list[ActionLog]
    extra_ticks: list[list[ActionLog]]

    def append_event(self, event: ActionLog) -> None:
        self.events.append(event)

    def append_extra_tick(self, events: list[ActionLog]) -> None:
        if events:
            self.extra_ticks.append(events)


def parse_action_response(response: str) -> tuple[str, list[str]]:
    parts = response.split()
    if not parts:
        raise ActionError("empty action response")
    return parts[0], parts[1:]


def parse_direction(raw: str) -> str:
    if raw in VALID_DIRECTIONS:
        return raw
    raise ActionError(f'invalid direction: "{raw}"')


def opposite_direction(direction: str) -> str:
    if direction == DIRECTION_UP:
        return DIRECTION_DOWN
    if direction == DIRECTION_DOWN:
        return DIRECTION_UP
    if direction == DIRECTION_LEFT:
        return DIRECTION_RIGHT
    if direction == DIRECTION_RIGHT:
        return DIRECTION_LEFT
    return direction


def normalize_direction_for_side(side: str, direction: str) -> str:
    if side != SIDE_RED:
        return direction
    return opposite_direction(direction)


def normalize_position_for_side(side: str, pos: Position) -> Position:
    if side != SIDE_RED:
        return pos
    return Position(BOARD_COLS - 1 - pos.x, BOARD_ROWS - 1 - pos.y)


def parse_direction_arg(side: str, args: list[str]) -> str:
    if len(args) != 1:
        raise ActionError(f"expected 1 direction arg, got {len(args)}")
    raw_dir = parse_direction(args[0])
    return normalize_direction_for_side(side, raw_dir)


def _parse_go_int(raw: str, axis: str) -> int:
    if not _INT_RE.match(raw):
        raise ActionError(f'invalid {axis} coordinate "{raw}"')
    return int(raw)


def parse_position_arg(side: str, args: list[str]) -> Position:
    if len(args) != 2:
        raise ActionError(f"expected 2 position args (<x> <y>), got {len(args)}")
    x = _parse_go_int(args[0], "x")
    y = _parse_go_int(args[1], "y")
    return normalize_position_for_side(side, Position(x, y))


def direction_offset(direction: str) -> Position:
    if direction == DIRECTION_UP:
        return Position(0, -1)
    if direction == DIRECTION_DOWN:
        return Position(0, 1)
    if direction == DIRECTION_LEFT:
        return Position(-1, 0)
    if direction == DIRECTION_RIGHT:
        return Position(1, 0)
    return Position(0, 0)


def cancel_pending_spell(
    state: MatchState, unit_id: UnitID, events: list[ActionLog] | None
) -> None:
    if unit_id not in state.pending_spells:
        return
    del state.pending_spells[unit_id]
    if events is not None:
        events.append(
            ActionLog(
                unit=format_replay_unit(unit_id.side, unit_id.name),
                action=EVENT_CANCEL,
                direct=None,
            )
        )


def move_unit(
    state: MatchState,
    side: str,
    unit_name: str,
    direction: str,
    events: list[ActionLog] | None,
) -> bool:
    units = state.player_units(side)
    unit = units.get(unit_name)
    if unit is None or unit.health <= 0:
        return False

    offset = direction_offset(direction)
    target = Position(unit.pos.x + offset.x, unit.pos.y + offset.y)
    if not is_valid_position(target):
        return False
    if state.board[target.y][target.x] is not None:
        return False

    unit_id = UnitID(side=side, name=unit_name)
    state.board[unit.pos.y][unit.pos.x] = None
    unit.pos = target
    state.board[target.y][target.x] = unit_id

    if events is not None:
        events.append(
            ActionLog(
                unit=format_replay_unit(side, unit_name),
                action=ACTION_MOVE,
                direct=direction,
            )
        )

    cancel_pending_spell(state, unit_id, events)
    return True


def damage_unit_at(
    state: MatchState, pos: Position, events: list[ActionLog] | None
) -> bool:
    if not is_valid_position(pos):
        return False

    target_id = state.board[pos.y][pos.x]
    if target_id is None:
        return False

    target_unit = state.player_units(target_id.side).get(target_id.name)
    if target_unit is None or target_unit.health <= 0:
        return False

    target_unit.health -= 1
    if target_unit.health <= 0:
        state.board[pos.y][pos.x] = None
        if events is not None:
            events.append(
                ActionLog(
                    unit=format_replay_unit(target_id.side, target_id.name),
                    action=EVENT_DIE,
                    direct=None,
                )
            )
        cancel_pending_spell(state, target_id, events)
        return True

    if events is not None:
        events.append(
            ActionLog(
                unit=format_replay_unit(target_id.side, target_id.name),
                action=EVENT_HURT,
                direct=None,
            )
        )
    return True


def advance_pending_spell(
    state: MatchState, unit_id: UnitID, replay: Replay
) -> bool:
    spell = state.pending_spells.get(unit_id)
    if spell is None:
        return False

    spell.remaining_turns -= 1
    if spell.remaining_turns > 0:
        return True

    del state.pending_spells[unit_id]
    events: list[ActionLog] = [
        ActionLog(
            unit=format_replay_unit(spell.caster_side, spell.caster_unit),
            action=EVENT_EXPLODE,
            direct=None,
            pos=spell.center,
        )
    ]

    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            target = Position(spell.center.x + dx, spell.center.y + dy)
            damage_unit_at(state, target, events)

    replay.log.append(events)
    return True


def default_pass(ctx: ActionContext) -> None:
    if len(ctx.args) != 0:
        raise ActionError(f"expected 0 args for pass, got {len(ctx.args)}")


def default_move(ctx: ActionContext) -> None:
    direction = parse_direction_arg(ctx.side, ctx.args)
    move_unit(ctx.state, ctx.side, ctx.unit, direction, ctx.events)


def default_attack(ctx: ActionContext) -> None:
    direction = parse_direction_arg(ctx.side, ctx.args)
    unit = ctx.state.player_units(ctx.side).get(ctx.unit)
    if unit is None or unit.health <= 0:
        return

    offset = direction_offset(direction)
    target = Position(unit.pos.x + offset.x, unit.pos.y + offset.y)
    hit_events: list[ActionLog] = []
    if not damage_unit_at(ctx.state, target, hit_events):
        return

    ctx.append_event(
        ActionLog(
            unit=format_replay_unit(ctx.side, ctx.unit),
            action=ACTION_ATTACK,
            direct=direction,
        )
    )
    for event in hit_events:
        ctx.append_event(event)


def la_attack(ctx: ActionContext) -> None:
    direction = parse_direction_arg(ctx.side, ctx.args)
    unit = ctx.state.player_units(ctx.side).get(ctx.unit)
    if unit is None or unit.health <= 0:
        return

    fwd = direction_offset(direction)
    perp = Position(fwd.y, -fwd.x)
    center = Position(unit.pos.x + fwd.x, unit.pos.y + fwd.y)
    targets = (
        center,
        Position(unit.pos.x + 2 * fwd.x, unit.pos.y + 2 * fwd.y),
        Position(center.x + perp.x, center.y + perp.y),
        Position(center.x - perp.x, center.y - perp.y),
    )

    hit_events: list[ActionLog] = []
    for target in targets:
        damage_unit_at(ctx.state, target, hit_events)
    if not hit_events:
        return

    ctx.append_event(
        ActionLog(
            unit=format_replay_unit(ctx.side, ctx.unit),
            action=ACTION_ATTACK,
            direct=direction,
        )
    )
    for event in hit_events:
        ctx.append_event(event)


def pu_pull(ctx: ActionContext) -> None:
    direction = parse_direction_arg(ctx.side, ctx.args)
    unit = ctx.state.player_units(ctx.side).get(ctx.unit)
    if unit is None or unit.health <= 0:
        return

    offset = direction_offset(direction)
    target_id: UnitID | None = None
    target_dist = 0
    for dist in (2, 3):
        pos = Position(unit.pos.x + dist * offset.x, unit.pos.y + dist * offset.y)
        if not is_valid_position(pos):
            break
        cell = ctx.state.board[pos.y][pos.x]
        if cell is not None:
            target_id = cell
            target_dist = dist
            break

    if target_id is None or target_dist == 0:
        return

    pull_dir = opposite_direction(direction)
    steps = target_dist - 1

    first_move_events: list[ActionLog] = []
    if not move_unit(
        ctx.state, target_id.side, target_id.name, pull_dir, first_move_events
    ):
        return

    ctx.append_event(
        ActionLog(
            unit=format_replay_unit(ctx.side, ctx.unit),
            action=ACTION_PULL,
            direct=direction,
        )
    )
    for event in first_move_events:
        ctx.append_event(event)

    if steps == 2:
        second_move_events: list[ActionLog] = []
        if move_unit(
            ctx.state, target_id.side, target_id.name, pull_dir, second_move_events
        ):
            ctx.append_extra_tick(second_move_events)


def ta_push(ctx: ActionContext) -> None:
    direction = parse_direction_arg(ctx.side, ctx.args)
    unit = ctx.state.player_units(ctx.side).get(ctx.unit)
    if unit is None or unit.health <= 0:
        return

    offset = direction_offset(direction)
    target_pos = Position(unit.pos.x + offset.x, unit.pos.y + offset.y)
    if not is_valid_position(target_pos):
        return

    target_id = ctx.state.board[target_pos.y][target_pos.x]
    if target_id is None:
        return

    first_move_events: list[ActionLog] = []
    if not move_unit(
        ctx.state, target_id.side, target_id.name, direction, first_move_events
    ):
        return

    ctx.append_event(
        ActionLog(
            unit=format_replay_unit(ctx.side, ctx.unit),
            action=ACTION_PUSH,
            direct=direction,
        )
    )
    for event in first_move_events:
        ctx.append_event(event)

    second_move_events: list[ActionLog] = []
    if move_unit(
        ctx.state, target_id.side, target_id.name, direction, second_move_events
    ):
        ctx.append_extra_tick(second_move_events)


def ma_explosion(ctx: ActionContext) -> None:
    center = parse_position_arg(ctx.side, ctx.args)
    if not is_valid_position(center):
        return

    caster_id = UnitID(side=ctx.side, name=ctx.unit)
    ctx.state.pending_spells[caster_id] = PendingSpell(
        caster_side=ctx.side,
        caster_unit=ctx.unit,
        center=center,
        remaining_turns=2,
    )
    ctx.append_event(
        ActionLog(
            unit=format_replay_unit(ctx.side, ctx.unit),
            action=ACTION_EXPLOSION,
            direct=None,
            pos=center,
        )
    )


ActionFunc = Callable[[ActionContext], None]


@dataclass(frozen=True)
class UnitSpec:
    max_actions: int = 1
    actions: dict[str, ActionFunc] = field(default_factory=dict)
    disabled_actions: frozenset[str] = frozenset()
    only_actions: frozenset[str] = frozenset()


DEFAULT_ACTIONS: dict[str, ActionFunc] = {
    ACTION_MOVE: default_move,
    ACTION_ATTACK: default_attack,
    ACTION_PASS: default_pass,
}

UNIT_SPECS: dict[str, UnitSpec] = {
    "th": UnitSpec(
        max_actions=2,
        only_actions=frozenset({ACTION_MOVE, ACTION_PASS}),
    ),
    "tw0": UnitSpec(max_actions=1),
    "tw1": UnitSpec(max_actions=1),
    "la": UnitSpec(max_actions=1, actions={ACTION_ATTACK: la_attack}),
    "pu": UnitSpec(max_actions=1, actions={ACTION_PULL: pu_pull}),
    "ta": UnitSpec(max_actions=1, actions={ACTION_PUSH: ta_push}),
    "ma": UnitSpec(max_actions=1, actions={ACTION_EXPLOSION: ma_explosion}),
}


def get_unit_max_actions(unit: str) -> int:
    spec = UNIT_SPECS.get(unit)
    if spec is None or spec.max_actions <= 0:
        return 1
    return spec.max_actions


def resolve_action(unit: str, action_name: str) -> ActionFunc:
    spec = UNIT_SPECS.get(unit)
    if spec is not None:
        if spec.only_actions and action_name not in spec.only_actions:
            raise ActionError(f'unit "{unit}" cannot perform action "{action_name}"')
        if action_name in spec.disabled_actions:
            raise ActionError(f'unit "{unit}" has disabled action "{action_name}"')
        if action_name in spec.actions:
            return spec.actions[action_name]

    if action_name in DEFAULT_ACTIONS:
        return DEFAULT_ACTIONS[action_name]

    raise ActionError(f'unknown action "{action_name}" for unit "{unit}"')


# =============================================================================
# Local Bot Process & Client (aligned with internal/bot/client.go)
# =============================================================================


class BotIOError(Exception):
    """Communication or timeout failure with a bot subprocess."""


_BOT_BOOTSTRAP = (
    "import os, runpy, sys; "
    "sdk_dir, bot_path, bot_dir = sys.argv[1], sys.argv[2], sys.argv[3]; "
    "sys.argv = [bot_path]; "
    "excluded = {os.path.normcase(os.path.abspath(p)) for p in (sdk_dir, bot_dir)}; "
    "rest = [p for p in sys.path if p != '' and os.path.normcase(os.path.abspath(p)) not in excluded]; "
    "sys.path[:] = [sdk_dir, bot_dir, *rest]; "
    "runpy.run_path(bot_path, run_name='__main__')"
)


class LocalPythonBotProcess:
    def __init__(self, bot_path: Path, sdk_dir: Path | None) -> None:
        env = os.environ.copy()
        env["PYTHONUNBUFFERED"] = "1"
        env["PYTHONIOENCODING"] = "utf-8"

        python_paths: list[str] = []
        if sdk_dir is not None:
            python_paths.append(str(sdk_dir))
        existing_pythonpath = env.get("PYTHONPATH", "")
        if existing_pythonpath:
            python_paths.append(existing_pythonpath)
        if python_paths:
            env["PYTHONPATH"] = os.pathsep.join(python_paths)

        if sdk_dir is not None:
            cmd = [
                sys.executable,
                "-u",
                "-c",
                _BOT_BOOTSTRAP,
                str(sdk_dir),
                str(bot_path),
                str(bot_path.parent),
            ]
        else:
            cmd = [sys.executable, "-u", str(bot_path)]

        self._proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=str(bot_path.parent),
            env=env,
        )
        self._stdout_queue: queue.Queue[str | None] = queue.Queue()
        self._stderr_lock = threading.Lock()
        self._stderr_chunks: list[bytes] = []
        self._stderr_bytes = 0
        self._closed = False

        self._stdout_thread = threading.Thread(
            target=self._pump_stdout, daemon=True
        )
        self._stderr_thread = threading.Thread(
            target=self._pump_stderr, daemon=True
        )
        self._stdout_thread.start()
        self._stderr_thread.start()

    def _pump_stdout(self) -> None:
        stream = self._proc.stdout
        if stream is None:
            self._stdout_queue.put(None)
            return
        try:
            while True:
                raw_line = stream.readline()
                if not raw_line:
                    break
                line = raw_line.decode("utf-8", errors="replace").rstrip("\r\n")
                self._stdout_queue.put(line)
        except (OSError, ValueError):
            pass
        finally:
            self._stdout_queue.put(None)
            try:
                stream.close()
            except (OSError, ValueError, BufferError):
                pass

    def _pump_stderr(self) -> None:
        stream = self._proc.stderr
        if stream is None:
            return
        read_chunk = getattr(stream, "read1", stream.read)
        try:
            while True:
                chunk = read_chunk(4096)
                if not chunk:
                    break
                with self._stderr_lock:
                    remaining = MAX_STDERR_BYTES - self._stderr_bytes
                    if remaining > 0:
                        clipped = chunk[:remaining]
                        self._stderr_chunks.append(clipped)
                        self._stderr_bytes += len(clipped)
        except (OSError, ValueError):
            pass
        finally:
            try:
                stream.close()
            except (OSError, ValueError, BufferError):
                pass

    def send_line(self, payload: str) -> None:
        stream = self._proc.stdin
        if stream is None:
            raise BotIOError("bot stdin is closed")
        try:
            stream.write((payload + "\n").encode("utf-8"))
            stream.flush()
        except (BrokenPipeError, OSError) as exc:
            raise BotIOError(f"send request: {exc}") from exc

    def read_line(self, timeout: float) -> str:
        try:
            line = self._stdout_queue.get(timeout=timeout)
        except queue.Empty as exc:
            raise BotIOError(f"read response: timeout after {timeout:g}s") from exc

        if line is None:
            exit_code = self._proc.poll()
            if exit_code is None:
                try:
                    exit_code = self._proc.wait(timeout=0.2)
                except subprocess.TimeoutExpired:
                    exit_code = None
            if exit_code is not None:
                raise BotIOError(
                    f"read response: EOF (process exited with code {exit_code})"
                )
            raise BotIOError("read response: EOF")
        return line

    def stderr(self) -> str:
        with self._stderr_lock:
            return b"".join(self._stderr_chunks).decode("utf-8", errors="replace")

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True

        if self._proc.stdin is not None:
            try:
                self._proc.stdin.close()
            except (OSError, ValueError, BufferError):
                pass

        if self._proc.poll() is None:
            try:
                self._proc.wait(timeout=0.2)
            except subprocess.TimeoutExpired:
                try:
                    self._proc.terminate()
                except OSError:
                    pass
                try:
                    self._proc.wait(timeout=0.5)
                except subprocess.TimeoutExpired:
                    try:
                        self._proc.kill()
                    except OSError:
                        pass
                    try:
                        self._proc.wait(timeout=0.5)
                    except subprocess.TimeoutExpired:
                        pass

        self._stderr_thread.join(timeout=0.5)
        self._stdout_thread.join(timeout=0.2)

        if not self._stdout_thread.is_alive() and self._proc.stdout is not None:
            try:
                self._proc.stdout.close()
            except (OSError, ValueError, BufferError):
                pass
        if not self._stderr_thread.is_alive() and self._proc.stderr is not None:
            try:
                self._proc.stderr.close()
            except (OSError, ValueError, BufferError):
                pass


class BotClient:
    def __init__(self, process: LocalPythonBotProcess) -> None:
        self._process = process

    def init_request(self, side: str, timeout: float) -> str:
        self._process.send_line(f"init {side}")
        return self._process.read_line(timeout)

    def action_request(
        self, unit_name: str, board: list[list[str]], timeout: float
    ) -> str:
        board_text = "\n".join(" ".join(row) for row in board)
        self._process.send_line(f"{unit_name}\n{board_text}")
        return self._process.read_line(timeout)

    def stderr(self) -> str:
        return self._process.stderr()

    def close(self) -> None:
        self._process.close()


# =============================================================================
# Match Runner (aligned with internal/match/runner.go)
# =============================================================================


def opposite_winner(side: str) -> str:
    return WINNER_RED if side == SIDE_BLUE else WINNER_BLUE


def set_forfeit_result(replay: Replay, losing_side: str, reason: str) -> None:
    replay.winner = opposite_winner(losing_side)
    replay.reason = reason


def parse_init_units(response: str) -> list[str]:
    units = response.split()
    if len(units) != 3:
        raise ActionError(f"expected 3 units, got {len(units)}")
    seen: set[str] = set()
    for unit in units:
        if unit not in VALID_UNIT_CODES:
            raise ActionError(f'invalid unit: "{unit}"')
        if unit in seen:
            raise ActionError(f'duplicate unit: "{unit}"')
        seen.add(unit)
    return units


def add_initial_units(state: MatchState, side: str, units: list[str]) -> None:
    for i, unit in enumerate(units):
        if side == SIDE_BLUE:
            base_x, twin_x, y = 0, 1, i + 2
        elif side == SIDE_RED:
            base_x, twin_x, y = 12, 11, 4 - i
        else:
            raise ValueError(f'invalid player side: "{side}"')

        if unit == "tw":
            state.add_unit(side, "tw1", Position(base_x, y), INITIAL_UNIT_HEALTH)
            state.add_unit(side, "tw0", Position(twin_x, y), INITIAL_UNIT_HEALTH)
        else:
            state.add_unit(side, unit, Position(base_x, y), INITIAL_UNIT_HEALTH)


def request_and_execute_action(
    side: str,
    client: BotClient,
    unit_name: str,
    state: MatchState,
    replay: Replay,
    timeout: float,
) -> None:
    board = state.format_rotated_board() if side == SIDE_RED else state.format_board()
    response = client.action_request(unit_name, board, timeout)
    action_name, args = parse_action_response(response)
    action_fn = resolve_action(unit_name, action_name)

    events: list[ActionLog] = []
    extra_ticks: list[list[ActionLog]] = []
    action_fn(
        ActionContext(
            state=state,
            side=side,
            unit=unit_name,
            args=args,
            events=events,
            extra_ticks=extra_ticks,
        )
    )

    if events:
        replay.log.append(events)
    for tick in extra_ticks:
        replay.log.append(tick)


def play_side_turn(
    side: str,
    client: BotClient,
    state: MatchState,
    replay: Replay,
    timeout: float,
) -> bool:
    units = state.player_units(side)
    for unit_name in ACTION_ORDER:
        unit_state = units.get(unit_name)
        if unit_state is None or unit_state.health <= 0:
            continue

        if advance_pending_spell(state, UnitID(side=side, name=unit_name), replay):
            winner, won = state.find_goal_winner()
            if won:
                replay.winner = winner
                replay.reason = END_REASON_NORMAL
                return True
            continue

        max_actions = get_unit_max_actions(unit_name)
        for step in range(max_actions):
            try:
                request_and_execute_action(
                    side, client, unit_name, state, replay, timeout
                )
            except (ActionError, BotIOError) as exc:
                set_forfeit_result(
                    replay, side, f"unit {unit_name} step {step + 1}: {exc}"
                )
                return True

            winner, won = state.find_goal_winner()
            if won:
                replay.winner = winner
                replay.reason = END_REASON_NORMAL
                return True

    return False


def run_single_game(
    blue_bot: Path,
    red_bot: Path,
    sdk_dir: Path | None,
    timeout: float = DEFAULT_REQUEST_TIMEOUT_SEC,
) -> Replay:
    state = MatchState()
    replay = Replay()

    blue_client: BotClient | None = None
    red_client: BotClient | None = None

    try:
        blue_client = BotClient(LocalPythonBotProcess(blue_bot, sdk_dir))
        red_client = BotClient(LocalPythonBotProcess(red_bot, sdk_dir))

        try:
            blue_init_raw = blue_client.init_request(SIDE_BLUE, timeout)
            blue_units = parse_init_units(blue_init_raw)
        except (ActionError, BotIOError) as exc:
            set_forfeit_result(replay, SIDE_BLUE, f"player one init failed: {exc}")
            return replay

        try:
            red_init_raw = red_client.init_request(SIDE_RED, timeout)
            red_units = parse_init_units(red_init_raw)
        except (ActionError, BotIOError) as exc:
            set_forfeit_result(replay, SIDE_RED, f"player two init failed: {exc}")
            return replay

        add_initial_units(state, SIDE_BLUE, blue_units)
        add_initial_units(state, SIDE_RED, red_units)
        replay.init_units = {
            SIDE_BLUE: blue_units,
            SIDE_RED: red_units,
        }

        for _ in range(MAX_MATCH_TURNS):
            if play_side_turn(SIDE_BLUE, blue_client, state, replay, timeout):
                return replay
            if play_side_turn(SIDE_RED, red_client, state, replay, timeout):
                return replay

        replay.winner = WINNER_DRAW
        replay.reason = END_REASON_TURN_LIMIT
        return replay
    finally:
        if blue_client is not None:
            blue_client.close()
            replay.player_one_stderr = blue_client.stderr()
        if red_client is not None:
            red_client.close()
            replay.player_two_stderr = red_client.stderr()


# =============================================================================
# Report Builder (aligned with cmd/worker/report.go & worker/result_message.go)
# =============================================================================


def translate_winner(board_winner: str) -> str:
    if board_winner == WINNER_BLUE:
        return PLAYER_ONE
    if board_winner == WINNER_RED:
        return PLAYER_TWO
    return PLAYER_DRAW


def score_for_winner(player_winner: str) -> tuple[int, int]:
    if player_winner == PLAYER_ONE:
        return 1, 0
    if player_winner == PLAYER_TWO:
        return 0, 1
    return 0, 0


def build_report(
    match_id: str,
    blue_bot: Path,
    red_bot: Path,
    replay: Replay,
) -> dict[str, Any]:
    player_winner = translate_winner(replay.winner)
    p1_score, p2_score = score_for_winner(player_winner)

    game_outcome: dict[str, Any] = {
        "game_number": 1,
        "first_mover": PLAYER_ONE,
        "winner": player_winner,
        "player_one_score": p1_score,
        "player_two_score": p2_score,
        "termination_reason": replay.reason,
        "replay_frames": [replay.to_dict()],
    }
    if replay.player_one_stderr:
        game_outcome["player_one_stderr"] = replay.player_one_stderr
    if replay.player_two_stderr:
        game_outcome["player_two_stderr"] = replay.player_two_stderr

    return {
        "match_id": match_id,
        "seed": 0,
        "created_at": datetime.now(timezone.utc).astimezone().isoformat(),
        "player_one": {
            "side": SIDE_BLUE,
            "bot_path": str(blue_bot),
        },
        "player_two": {
            "side": SIDE_RED,
            "bot_path": str(red_bot),
        },
        "winner": player_winner,
        "player_one_total_score": p1_score,
        "player_two_total_score": p2_score,
        "games": [game_outcome],
    }


# =============================================================================
# SDK Discovery & CLI
# =============================================================================


def find_sdk_dir(explicit_sdk_dir: Path | None) -> Path | None:
    if explicit_sdk_dir is not None:
        resolved = explicit_sdk_dir.resolve()
        if not (resolved / "abg.py").is_file():
            raise FileNotFoundError(f"abg.py not found in --sdk-dir: {resolved}")
        return resolved

    script_dir = Path(__file__).resolve().parent
    candidates = [
        script_dir,
        script_dir.parent.parent / "backend" / "match-judge-service" / "sdk" / "python",
        script_dir.parent.parent.parent
        / "algorithm-battle-game-backend"
        / "match-judge-service"
        / "sdk"
        / "python",
        script_dir.parent.parent / "frontend" / "web-frontend" / "public" / "download",
    ]
    for candidate in candidates:
        if (candidate / "abg.py").is_file():
            return candidate.resolve()
    return None


def sanitize_name(name: str) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9_-]+", "_", name).strip("_")
    return cleaned or "bot"


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=(
            "Run a local single-game Algorithm Battle Game match between two "
            "Python bots and save a JSON report under ./reports/."
        )
    )
    parser.add_argument(
        "blue_bot",
        type=Path,
        help="Path to Player 1 (Blue, first mover) Python bot file.",
    )
    parser.add_argument(
        "red_bot",
        type=Path,
        help="Path to Player 2 (Red, second mover) Python bot file.",
    )
    parser.add_argument(
        "--sdk-dir",
        type=Path,
        default=None,
        help="Directory containing abg.py (auto-detected if omitted).",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=DEFAULT_REQUEST_TIMEOUT_SEC,
        help=f"Per-request timeout in seconds (default: {DEFAULT_REQUEST_TIMEOUT_SEC}).",
    )
    parser.add_argument(
        "--output",
        type=Path,
        default=None,
        help="Optional custom report filename or path (default: ./reports/report_<timestamp>_<blue>_vs_<red>.json).",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)

    blue_bot = args.blue_bot.resolve()
    red_bot = args.red_bot.resolve()
    if not blue_bot.is_file():
        print(f"Error: blue bot file not found: {blue_bot}", file=sys.stderr)
        return 2
    if not red_bot.is_file():
        print(f"Error: red bot file not found: {red_bot}", file=sys.stderr)
        return 2
    if args.timeout <= 0:
        print("Error: --timeout must be positive", file=sys.stderr)
        return 2

    try:
        sdk_dir = find_sdk_dir(args.sdk_dir)
    except FileNotFoundError as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 2

    if sdk_dir is None:
        print(
            "Warning: abg.py was not auto-detected; bots must be able to import abg from their own environment.",
            file=sys.stderr,
        )

    now = datetime.now()
    timestamp = now.strftime("%Y%m%d_%H%M%S_%f")[:-3]
    blue_label = sanitize_name(blue_bot.stem)
    red_label = sanitize_name(red_bot.stem)
    match_id = f"local_{timestamp}_{blue_label}_vs_{red_label}"

    replay = run_single_game(
        blue_bot=blue_bot,
        red_bot=red_bot,
        sdk_dir=sdk_dir,
        timeout=args.timeout,
    )
    report = build_report(
        match_id=match_id,
        blue_bot=blue_bot,
        red_bot=red_bot,
        replay=replay,
    )

    reports_dir = Path(__file__).resolve().parent / "reports"
    reports_dir.mkdir(parents=True, exist_ok=True)
    if args.output is not None:
        output_path = (
            args.output
            if args.output.is_absolute()
            else reports_dir / args.output
        )
        output_path.parent.mkdir(parents=True, exist_ok=True)
    else:
        output_path = reports_dir / f"report_{timestamp}_{blue_label}_vs_{red_label}.json"

    output_path.write_text(
        json.dumps(report, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )

    print(f"Match ID : {match_id}")
    print(f"Winner   : {report['winner']} (board side: {replay.winner})")
    print(f"Reason   : {replay.reason}")
    print(f"Ticks    : {len(replay.log)}")
    print(f"Report   : {output_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
