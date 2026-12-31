#!/usr/bin/env rustc
#![allow(dead_code)]
//! Local match runner for Algorithm Battle Game (Rust Bots).
//!
//! Faithfully mirrors the Go match-judge-service game engine and protocol so
//! developers can compile and test Rust bots locally against the official
//! ``abg.rs`` SDK and generate a JSON report under ``./reports/``.
//!
//! Compile:
//!     rustc --edition=2021 -O localmatch.rs -o localmatch
//!
//! Usage:
//!     ./localmatch <blue_bot.rs> <red_bot.rs>
//!     ./localmatch <blue_bot.rs> <red_bot.rs> --timeout 2.0 --output custom.json

use std::collections::HashMap;
use std::env;
use std::fs;
use std::io::{BufRead, BufReader, Read, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::{mpsc, Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

// =============================================================================
// Constants (aligned with backend/match-judge-service/internal/match)
// =============================================================================

const BOARD_ROWS: i32 = 7;
const BOARD_COLS: i32 = 13;
const INITIAL_UNIT_HEALTH: i32 = 3;
const MAX_MATCH_TURNS: usize = 100;
const DEFAULT_REQUEST_TIMEOUT_SEC: f64 = 2.0;
const MAX_STDERR_BYTES: usize = 64 * 1024;

const WINNER_BLUE: &str = "b";
const WINNER_RED: &str = "r";
const WINNER_DRAW: &str = "draw";

const PLAYER_ONE: &str = "player_one";
const PLAYER_TWO: &str = "player_two";
const PLAYER_DRAW: &str = "draw";

const END_REASON_NORMAL: &str = "normal";
const END_REASON_TURN_LIMIT: &str = "turn_limit";

const DIRECTION_UP: &str = "up";
const DIRECTION_LEFT: &str = "left";
const DIRECTION_DOWN: &str = "down";
const DIRECTION_RIGHT: &str = "right";

const ACTION_MOVE: &str = "move";
const ACTION_ATTACK: &str = "attack";
const ACTION_PASS: &str = "pass";
const ACTION_PUSH: &str = "push";
const ACTION_PULL: &str = "pull";
const ACTION_EXPLOSION: &str = "explosion";

const EVENT_HURT: &str = "hurt";
const EVENT_DIE: &str = "die";
const EVENT_EXPLODE: &str = "explode";
const EVENT_CANCEL: &str = "cancel";

const ACTION_ORDER: [&str; 7] = ["th", "tw0", "tw1", "la", "pu", "ta", "ma"];

// =============================================================================
// Data Models
// =============================================================================

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
enum Side {
    Blue,
    Red,
}

impl Side {
    fn as_str(self) -> &'static str {
        match self {
            Side::Blue => "b",
            Side::Red => "r",
        }
    }

    fn parse(value: &str) -> Option<Side> {
        match value {
            "b" => Some(Side::Blue),
            "r" => Some(Side::Red),
            _ => None,
        }
    }

    fn opposite(self) -> Side {
        match self {
            Side::Blue => Side::Red,
            Side::Red => Side::Blue,
        }
    }

    fn opposite_winner(self) -> &'static str {
        match self {
            Side::Blue => WINNER_RED,
            Side::Red => WINNER_BLUE,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
struct Position {
    x: i32,
    y: i32,
}

#[derive(Debug, Clone, PartialEq, Eq, Hash)]
struct UnitID {
    side: Side,
    name: String,
}

#[derive(Debug, Clone)]
struct UnitState {
    pos: Position,
    health: i32,
}

#[derive(Debug, Clone)]
struct PendingSpell {
    caster_side: Side,
    caster_unit: String,
    center: Position,
    remaining_turns: i32,
}

#[derive(Debug, Clone)]
struct ActionLog {
    unit: String,
    action: String,
    direct: Option<String>,
    pos: Option<Position>,
}

#[derive(Debug, Clone, Default)]
struct Replay {
    init_blue: Vec<String>,
    init_red: Vec<String>,
    log: Vec<Vec<ActionLog>>,
    winner: String,
    reason: String,
    player_one_stderr: String,
    player_two_stderr: String,
}

// =============================================================================
// Match State (aligned with internal/match/state.go)
// =============================================================================

fn is_valid_position(pos: Position) -> bool {
    if pos.x < 0 || pos.x >= BOARD_COLS || pos.y < 0 || pos.y >= BOARD_ROWS {
        return false;
    }
    if pos.x == 0 || pos.x == BOARD_COLS - 1 {
        return (2..=4).contains(&pos.y);
    }
    true
}

fn format_replay_unit(side: Side, name: &str) -> String {
    format!("{name}_{}", side.as_str())
}

struct MatchState {
    units_by_side: HashMap<Side, HashMap<String, UnitState>>,
    board: Vec<Vec<Option<UnitID>>>,
    pending_spells: HashMap<UnitID, PendingSpell>,
}

impl MatchState {
    fn new() -> MatchState {
        let mut units_by_side = HashMap::new();
        units_by_side.insert(Side::Blue, HashMap::new());
        units_by_side.insert(Side::Red, HashMap::new());
        MatchState {
            units_by_side,
            board: vec![vec![None; BOARD_COLS as usize]; BOARD_ROWS as usize],
            pending_spells: HashMap::new(),
        }
    }

    fn player_units(&self, side: Side) -> &HashMap<String, UnitState> {
        self.units_by_side.get(&side).expect("side units")
    }

    fn player_units_mut(&mut self, side: Side) -> &mut HashMap<String, UnitState> {
        self.units_by_side.get_mut(&side).expect("side units")
    }

    fn add_unit(
        &mut self,
        side: Side,
        name: &str,
        pos: Position,
        health: i32,
    ) -> Result<(), String> {
        if !is_valid_position(pos) {
            return Err("position out of bounds".to_string());
        }
        if self.board[pos.y as usize][pos.x as usize].is_some() {
            return Err("position already occupied".to_string());
        }
        if self.player_units(side).contains_key(name) {
            return Err("unit already exists".to_string());
        }
        self.player_units_mut(side).insert(
            name.to_string(),
            UnitState {
                pos,
                health,
            },
        );
        self.board[pos.y as usize][pos.x as usize] = Some(UnitID {
            side,
            name: name.to_string(),
        });
        Ok(())
    }

    fn find_goal_winner(&self) -> Option<&'static str> {
        for y in 2..=4 {
            let right_cell = &self.board[y as usize][(BOARD_COLS - 1) as usize];
            if let Some(cell) = right_cell {
                if cell.side == Side::Blue {
                    return Some(WINNER_BLUE);
                }
            }
            let left_cell = &self.board[y as usize][0];
            if let Some(cell) = left_cell {
                if cell.side == Side::Red {
                    return Some(WINNER_RED);
                }
            }
        }
        None
    }

    fn spell_markers_at(&self, pos: Position) -> Vec<String> {
        if self.pending_spells.is_empty() {
            return Vec::new();
        }
        let mut markers = Vec::new();
        for spell in self.pending_spells.values() {
            let dx = pos.x - spell.center.x;
            let dy = pos.y - spell.center.y;
            if (-1..=1).contains(&dx) && (-1..=1).contains(&dy) {
                markers.push(format!(
                    "e_{}_{}",
                    spell.caster_side.as_str(),
                    spell.remaining_turns
                ));
            }
        }
        if markers.len() > 1 {
            markers.sort();
        }
        markers
    }

    fn format_cell_at(&self, pos: Position) -> String {
        let base = match &self.board[pos.y as usize][pos.x as usize] {
            None => "#".to_string(),
            Some(cell) => {
                let unit = self
                    .player_units(cell.side)
                    .get(&cell.name)
                    .expect("board unit exists");
                format!("{}_{}_{}", cell.name, cell.side.as_str(), unit.health)
            }
        };
        let markers = self.spell_markers_at(pos);
        if markers.is_empty() {
            base
        } else {
            format!("{}|{}", base, markers.join("|"))
        }
    }

    fn format_board(&self) -> Vec<Vec<String>> {
        let mut rows = Vec::with_capacity(BOARD_ROWS as usize);
        for y in 0..BOARD_ROWS {
            let mut row = Vec::with_capacity(BOARD_COLS as usize);
            for x in 0..BOARD_COLS {
                row.push(self.format_cell_at(Position { x, y }));
            }
            rows.push(row);
        }
        rows
    }

    fn format_rotated_board(&self) -> Vec<Vec<String>> {
        let mut rows = Vec::with_capacity(BOARD_ROWS as usize);
        for y in 0..BOARD_ROWS {
            let mut row = Vec::with_capacity(BOARD_COLS as usize);
            for x in 0..BOARD_COLS {
                row.push(self.format_cell_at(Position {
                    x: BOARD_COLS - 1 - x,
                    y: BOARD_ROWS - 1 - y,
                }));
            }
            rows.push(row);
        }
        rows
    }
}

// =============================================================================
// Actions & Rules (aligned with internal/match/action.go)
// =============================================================================

struct ActionContext {
    state: MatchState,
    side: Side,
    unit: String,
    args: Vec<String>,
    events: Vec<ActionLog>,
    extra_ticks: Vec<Vec<ActionLog>>,
}

impl ActionContext {
    fn append_event(&mut self, event: ActionLog) {
        self.events.push(event);
    }

    fn append_extra_tick(&mut self, events: Vec<ActionLog>) {
        if !events.is_empty() {
            self.extra_ticks.push(events);
        }
    }
}

fn parse_action_response(response: &str) -> Result<(String, Vec<String>), String> {
    let mut parts = response.split_whitespace();
    let action_name = match parts.next() {
        Some(name) => name.to_string(),
        None => return Err("empty action response".to_string()),
    };
    let args: Vec<String> = parts.map(str::to_string).collect();
    Ok((action_name, args))
}

fn parse_direction(raw: &str) -> Result<String, String> {
    match raw {
        DIRECTION_UP | DIRECTION_LEFT | DIRECTION_DOWN | DIRECTION_RIGHT => Ok(raw.to_string()),
        _ => Err(format!("invalid direction: \"{raw}\"")),
    }
}

fn opposite_direction(direction: &str) -> &str {
    match direction {
        DIRECTION_UP => DIRECTION_DOWN,
        DIRECTION_DOWN => DIRECTION_UP,
        DIRECTION_LEFT => DIRECTION_RIGHT,
        DIRECTION_RIGHT => DIRECTION_LEFT,
        other => other,
    }
}

fn normalize_direction_for_side(side: Side, direction: &str) -> String {
    if side != Side::Red {
        return direction.to_string();
    }
    opposite_direction(direction).to_string()
}

fn normalize_position_for_side(side: Side, pos: Position) -> Position {
    if side != Side::Red {
        return pos;
    }
    Position {
        x: BOARD_COLS - 1 - pos.x,
        y: BOARD_ROWS - 1 - pos.y,
    }
}

fn parse_direction_arg(side: Side, args: &[String]) -> Result<String, String> {
    if args.len() != 1 {
        return Err(format!(
            "expected 1 direction arg, got {}",
            args.len()
        ));
    }
    let raw_dir = parse_direction(&args[0])?;
    Ok(normalize_direction_for_side(side, &raw_dir))
}

fn parse_go_int(raw: &str, axis: &str) -> Result<i32, String> {
    let bytes = raw.as_bytes();
    let mut index = 0usize;
    if index < bytes.len() && (bytes[index] == b'+' || bytes[index] == b'-') {
        index += 1;
    }
    if index >= bytes.len() || !bytes[index..].iter().all(|byte| byte.is_ascii_digit()) {
        return Err(format!("invalid {axis} coordinate \"{raw}\""));
    }
    match raw.parse::<i64>() {
        Ok(value) if value >= i32::MIN as i64 && value <= i32::MAX as i64 => Ok(value as i32),
        _ => Err(format!("invalid {axis} coordinate \"{raw}\"")),
    }
}

fn parse_position_arg(side: Side, args: &[String]) -> Result<Position, String> {
    if args.len() != 2 {
        return Err(format!(
            "expected 2 position args (<x> <y>), got {}",
            args.len()
        ));
    }
    let x = parse_go_int(&args[0], "x")?;
    let y = parse_go_int(&args[1], "y")?;
    Ok(normalize_position_for_side(side, Position { x, y }))
}

fn direction_offset(direction: &str) -> Position {
    match direction {
        DIRECTION_UP => Position { x: 0, y: -1 },
        DIRECTION_DOWN => Position { x: 0, y: 1 },
        DIRECTION_LEFT => Position { x: -1, y: 0 },
        DIRECTION_RIGHT => Position { x: 1, y: 0 },
        _ => Position { x: 0, y: 0 },
    }
}

fn cancel_pending_spell(
    state: &mut MatchState,
    unit_id: &UnitID,
    events: Option<&mut Vec<ActionLog>>,
) {
    if state.pending_spells.remove(unit_id).is_some() {
        if let Some(events_ref) = events {
            events_ref.push(ActionLog {
                unit: format_replay_unit(unit_id.side, &unit_id.name),
                action: EVENT_CANCEL.to_string(),
                direct: None,
                pos: None,
            });
        }
    }
}

fn move_unit(
    state: &mut MatchState,
    side: Side,
    unit_name: &str,
    direction: &str,
    mut events: Option<&mut Vec<ActionLog>>,
) -> bool {
    let unit_pos = match state.player_units(side).get(unit_name) {
        Some(unit) if unit.health > 0 => unit.pos,
        _ => return false,
    };

    let offset = direction_offset(direction);
    let target = Position {
        x: unit_pos.x + offset.x,
        y: unit_pos.y + offset.y,
    };
    if !is_valid_position(target) {
        return false;
    }
    if state.board[target.y as usize][target.x as usize].is_some() {
        return false;
    }

    let unit_id = UnitID {
        side,
        name: unit_name.to_string(),
    };
    state.board[unit_pos.y as usize][unit_pos.x as usize] = None;
    state
        .player_units_mut(side)
        .get_mut(unit_name)
        .expect("moving unit exists")
        .pos = target;
    state.board[target.y as usize][target.x as usize] = Some(unit_id.clone());

    if let Some(events_ref) = events.as_deref_mut() {
        events_ref.push(ActionLog {
            unit: format_replay_unit(side, unit_name),
            action: ACTION_MOVE.to_string(),
            direct: Some(direction.to_string()),
            pos: None,
        });
    }

    cancel_pending_spell(state, &unit_id, events);
    true
}

fn damage_unit_at(
    state: &mut MatchState,
    pos: Position,
    mut events: Option<&mut Vec<ActionLog>>,
) -> bool {
    if !is_valid_position(pos) {
        return false;
    }

    let target_id = match state.board[pos.y as usize][pos.x as usize].clone() {
        Some(unit_id) => unit_id,
        None => return false,
    };

    let alive = state
        .player_units(target_id.side)
        .get(&target_id.name)
        .map(|unit| unit.health > 0)
        .unwrap_or(false);
    if !alive {
        return false;
    }

    let new_health = {
        let target_unit = state
            .player_units_mut(target_id.side)
            .get_mut(&target_id.name)
            .expect("damaged unit exists");
        target_unit.health -= 1;
        target_unit.health
    };

    if new_health <= 0 {
        state.board[pos.y as usize][pos.x as usize] = None;
        if let Some(events_ref) = events.as_deref_mut() {
            events_ref.push(ActionLog {
                unit: format_replay_unit(target_id.side, &target_id.name),
                action: EVENT_DIE.to_string(),
                direct: None,
                pos: None,
            });
        }
        cancel_pending_spell(state, &target_id, events);
        return true;
    }

    if let Some(events_ref) = events.as_deref_mut() {
        events_ref.push(ActionLog {
            unit: format_replay_unit(target_id.side, &target_id.name),
            action: EVENT_HURT.to_string(),
            direct: None,
            pos: None,
        });
    }
    true
}

fn advance_pending_spell(state: &mut MatchState, unit_id: &UnitID, replay: &mut Replay) -> bool {
    if !state.pending_spells.contains_key(unit_id) {
        return false;
    }

    let remaining_turns = {
        let spell = state
            .pending_spells
            .get_mut(unit_id)
            .expect("pending spell exists");
        spell.remaining_turns -= 1;
        spell.remaining_turns
    };
    if remaining_turns > 0 {
        return true;
    }

    let spell = state
        .pending_spells
        .remove(unit_id)
        .expect("pending spell exists");
    let mut events = vec![ActionLog {
        unit: format_replay_unit(spell.caster_side, &spell.caster_unit),
        action: EVENT_EXPLODE.to_string(),
        direct: None,
        pos: Some(spell.center),
    }];

    for dy in -1..=1 {
        for dx in -1..=1 {
            let target = Position {
                x: spell.center.x + dx,
                y: spell.center.y + dy,
            };
            damage_unit_at(state, target, Some(&mut events));
        }
    }

    replay.log.push(events);
    true
}

fn default_pass(ctx: &mut ActionContext) -> Result<(), String> {
    if !ctx.args.is_empty() {
        return Err(format!(
            "expected 0 args for pass, got {}",
            ctx.args.len()
        ));
    }
    Ok(())
}

fn default_move(ctx: &mut ActionContext) -> Result<(), String> {
    let direction = parse_direction_arg(ctx.side, &ctx.args)?;
    let side = ctx.side;
    let unit = ctx.unit.clone();
    move_unit(
        &mut ctx.state,
        side,
        &unit,
        &direction,
        Some(&mut ctx.events),
    );
    Ok(())
}

fn default_attack(ctx: &mut ActionContext) -> Result<(), String> {
    let direction = parse_direction_arg(ctx.side, &ctx.args)?;
    let side = ctx.side;
    let unit_name = ctx.unit.clone();
    let unit_pos = match ctx.state.player_units(side).get(&unit_name) {
        Some(unit) if unit.health > 0 => unit.pos,
        _ => return Ok(()),
    };

    let offset = direction_offset(&direction);
    let target = Position {
        x: unit_pos.x + offset.x,
        y: unit_pos.y + offset.y,
    };
    let mut hit_events = Vec::new();
    if !damage_unit_at(&mut ctx.state, target, Some(&mut hit_events)) {
        return Ok(());
    }

    ctx.append_event(ActionLog {
        unit: format_replay_unit(side, &unit_name),
        action: ACTION_ATTACK.to_string(),
        direct: Some(direction),
        pos: None,
    });
    for event in hit_events {
        ctx.append_event(event);
    }
    Ok(())
}

fn la_attack(ctx: &mut ActionContext) -> Result<(), String> {
    let direction = parse_direction_arg(ctx.side, &ctx.args)?;
    let side = ctx.side;
    let unit_name = ctx.unit.clone();
    let unit_pos = match ctx.state.player_units(side).get(&unit_name) {
        Some(unit) if unit.health > 0 => unit.pos,
        _ => return Ok(()),
    };

    let fwd = direction_offset(&direction);
    let perp = Position {
        x: fwd.y,
        y: -fwd.x,
    };
    let center = Position {
        x: unit_pos.x + fwd.x,
        y: unit_pos.y + fwd.y,
    };
    let targets = [
        center,
        Position {
            x: unit_pos.x + 2 * fwd.x,
            y: unit_pos.y + 2 * fwd.y,
        },
        Position {
            x: center.x + perp.x,
            y: center.y + perp.y,
        },
        Position {
            x: center.x - perp.x,
            y: center.y - perp.y,
        },
    ];

    let mut hit_events = Vec::new();
    for target in targets {
        damage_unit_at(&mut ctx.state, target, Some(&mut hit_events));
    }
    if hit_events.is_empty() {
        return Ok(());
    }

    ctx.append_event(ActionLog {
        unit: format_replay_unit(side, &unit_name),
        action: ACTION_ATTACK.to_string(),
        direct: Some(direction),
        pos: None,
    });
    for event in hit_events {
        ctx.append_event(event);
    }
    Ok(())
}

fn pu_pull(ctx: &mut ActionContext) -> Result<(), String> {
    let direction = parse_direction_arg(ctx.side, &ctx.args)?;
    let side = ctx.side;
    let unit_name = ctx.unit.clone();
    let unit_pos = match ctx.state.player_units(side).get(&unit_name) {
        Some(unit) if unit.health > 0 => unit.pos,
        _ => return Ok(()),
    };

    let offset = direction_offset(&direction);
    let mut target_id: Option<UnitID> = None;
    let mut target_dist = 0i32;
    for dist in [2, 3] {
        let pos = Position {
            x: unit_pos.x + dist * offset.x,
            y: unit_pos.y + dist * offset.y,
        };
        if !is_valid_position(pos) {
            break;
        }
        if let Some(cell) = ctx.state.board[pos.y as usize][pos.x as usize].clone() {
            target_id = Some(cell);
            target_dist = dist;
            break;
        }
    }

    let target_id = match target_id {
        Some(id) if target_dist != 0 => id,
        _ => return Ok(()),
    };

    let pull_dir = opposite_direction(&direction).to_string();
    let steps = target_dist - 1;

    let mut first_move_events = Vec::new();
    if !move_unit(
        &mut ctx.state,
        target_id.side,
        &target_id.name,
        &pull_dir,
        Some(&mut first_move_events),
    ) {
        return Ok(());
    }

    ctx.append_event(ActionLog {
        unit: format_replay_unit(side, &unit_name),
        action: ACTION_PULL.to_string(),
        direct: Some(direction),
        pos: None,
    });
    for event in first_move_events {
        ctx.append_event(event);
    }

    if steps == 2 {
        let mut second_move_events = Vec::new();
        if move_unit(
            &mut ctx.state,
            target_id.side,
            &target_id.name,
            &pull_dir,
            Some(&mut second_move_events),
        ) {
            ctx.append_extra_tick(second_move_events);
        }
    }
    Ok(())
}

fn ta_push(ctx: &mut ActionContext) -> Result<(), String> {
    let direction = parse_direction_arg(ctx.side, &ctx.args)?;
    let side = ctx.side;
    let unit_name = ctx.unit.clone();
    let unit_pos = match ctx.state.player_units(side).get(&unit_name) {
        Some(unit) if unit.health > 0 => unit.pos,
        _ => return Ok(()),
    };

    let offset = direction_offset(&direction);
    let target_pos = Position {
        x: unit_pos.x + offset.x,
        y: unit_pos.y + offset.y,
    };
    if !is_valid_position(target_pos) {
        return Ok(());
    }
    let target_id = match ctx.state.board[target_pos.y as usize][target_pos.x as usize].clone() {
        Some(id) => id,
        None => return Ok(()),
    };

    let mut first_move_events = Vec::new();
    if !move_unit(
        &mut ctx.state,
        target_id.side,
        &target_id.name,
        &direction,
        Some(&mut first_move_events),
    ) {
        return Ok(());
    }

    ctx.append_event(ActionLog {
        unit: format_replay_unit(side, &unit_name),
        action: ACTION_PUSH.to_string(),
        direct: Some(direction.clone()),
        pos: None,
    });
    for event in first_move_events {
        ctx.append_event(event);
    }

    let mut second_move_events = Vec::new();
    if move_unit(
        &mut ctx.state,
        target_id.side,
        &target_id.name,
        &direction,
        Some(&mut second_move_events),
    ) {
        ctx.append_extra_tick(second_move_events);
    }
    Ok(())
}

fn ma_explosion(ctx: &mut ActionContext) -> Result<(), String> {
    let center = parse_position_arg(ctx.side, &ctx.args)?;
    if !is_valid_position(center) {
        return Ok(());
    }

    let caster_id = UnitID {
        side: ctx.side,
        name: ctx.unit.clone(),
    };
    ctx.state.pending_spells.insert(
        caster_id,
        PendingSpell {
            caster_side: ctx.side,
            caster_unit: ctx.unit.clone(),
            center,
            remaining_turns: 2,
        },
    );
    ctx.append_event(ActionLog {
        unit: format_replay_unit(ctx.side, &ctx.unit),
        action: ACTION_EXPLOSION.to_string(),
        direct: None,
        pos: Some(center),
    });
    Ok(())
}

fn resolve_action(
    unit: &str,
    action_name: &str,
) -> Result<fn(&mut ActionContext) -> Result<(), String>, String> {
    if unit == "th" && action_name != ACTION_MOVE && action_name != ACTION_PASS {
        return Err(format!(
            "unit \"{unit}\" cannot perform action \"{action_name}\""
        ));
    }
    match (unit, action_name) {
        ("la", ACTION_ATTACK) => Ok(la_attack),
        ("pu", ACTION_PULL) => Ok(pu_pull),
        ("ta", ACTION_PUSH) => Ok(ta_push),
        ("ma", ACTION_EXPLOSION) => Ok(ma_explosion),
        (_, ACTION_MOVE) => Ok(default_move),
        (_, ACTION_ATTACK) => Ok(default_attack),
        (_, ACTION_PASS) => Ok(default_pass),
        _ => Err(format!(
            "unknown action \"{action_name}\" for unit \"{unit}\""
        )),
    }
}

fn get_unit_max_actions(unit: &str) -> usize {
    if unit == "th" {
        2
    } else {
        1
    }
}

// =============================================================================
// Local Bot Process & Client (aligned with internal/bot/client.go)
// =============================================================================

struct BotProcess {
    child: Child,
    stdin: Option<ChildStdin>,
    stdout_rx: mpsc::Receiver<Option<String>>,
    stdout_thread: Option<JoinHandle<()>>,
    stderr_thread: Option<JoinHandle<()>>,
    stderr: Arc<Mutex<Vec<u8>>>,
    closed: bool,
}

impl BotProcess {
    fn spawn(binary: &Path, working_dir: &Path) -> Result<BotProcess, String> {
        let mut child = Command::new(binary)
            .current_dir(working_dir)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .map_err(|error| format!("spawn bot {}: {error}", binary.display()))?;

        let stdin = child.stdin.take();
        let stdout = child.stdout.take().ok_or("bot stdout unavailable")?;
        let stderr_pipe = child.stderr.take().ok_or("bot stderr unavailable")?;
        let stderr = Arc::new(Mutex::new(Vec::new()));
        let stderr_clone = Arc::clone(&stderr);

        let (stdout_tx, stdout_rx) = mpsc::channel();

        let stdout_thread = thread::spawn(move || {
            let mut reader = BufReader::new(stdout);
            loop {
                let mut raw_line = Vec::new();
                match reader.read_until(b'\n', &mut raw_line) {
                    Ok(0) => break,
                    Ok(_) => {
                        let mut line =
                            String::from_utf8_lossy(&raw_line).into_owned();
                        while line.ends_with('\n') || line.ends_with('\r') {
                            line.pop();
                        }
                        if stdout_tx.send(Some(line)).is_err() {
                            break;
                        }
                    }
                    Err(_) => break,
                }
            }
            let _ = stdout_tx.send(None);
        });

        let stderr_thread = thread::spawn(move || {
            let mut pipe = stderr_pipe;
            let mut buffer = [0u8; 4096];
            loop {
                match pipe.read(&mut buffer) {
                    Ok(0) | Err(_) => break,
                    Ok(read_count) => {
                        let mut stored = stderr_clone.lock().expect("stderr lock");
                        let remaining = MAX_STDERR_BYTES.saturating_sub(stored.len());
                        if remaining > 0 {
                            let take = remaining.min(read_count);
                            stored.extend_from_slice(&buffer[..take]);
                        }
                    }
                }
            }
        });

        Ok(BotProcess {
            child,
            stdin,
            stdout_rx,
            stdout_thread: Some(stdout_thread),
            stderr_thread: Some(stderr_thread),
            stderr,
            closed: false,
        })
    }

    fn send_line(&mut self, payload: &str) -> Result<(), String> {
        let stdin = match self.stdin.as_mut() {
            Some(stdin) => stdin,
            None => return Err("send request: bot stdin is closed".to_string()),
        };
        stdin
            .write_all(format!("{payload}\n").as_bytes())
            .map_err(|error| format!("send request: {error}"))?;
        stdin
            .flush()
            .map_err(|error| format!("send request: {error}"))?;
        Ok(())
    }

    fn poll_exit_code(&mut self) -> Option<String> {
        match self.child.try_wait() {
            Ok(Some(status)) => Some(exit_status_message(&status)),
            Ok(None) => None,
            Err(_) => None,
        }
    }

    fn read_line(&mut self, timeout: f64) -> Result<String, String> {
        let duration = Duration::from_secs_f64(timeout.max(0.0));
        match self.stdout_rx.recv_timeout(duration) {
            Ok(Some(line)) => Ok(line),
            Ok(None) => {
                let mut message = None;
                if let Some(exit_message) = self.poll_exit_code() {
                    message = Some(exit_message);
                } else {
                    let deadline = Instant::now() + Duration::from_millis(200);
                    while Instant::now() < deadline {
                        thread::sleep(Duration::from_millis(10));
                        if let Some(exit_message) = self.poll_exit_code() {
                            message = Some(exit_message);
                            break;
                        }
                    }
                }
                match message {
                    Some(exit_message) => {
                        Err(format!("read response: EOF ({exit_message})"))
                    }
                    None => Err("read response: EOF".to_string()),
                }
            }
            Err(mpsc::RecvTimeoutError::Timeout) => Err(format!(
                "read response: timeout after {}s",
                format_timeout(timeout)
            )),
            Err(mpsc::RecvTimeoutError::Disconnected) => {
                Err("read response: EOF".to_string())
            }
        }
    }

    fn stderr(&self) -> String {
        let stored = self.stderr.lock().expect("stderr lock");
        String::from_utf8_lossy(&stored).into_owned()
    }

    fn close(&mut self) {
        if self.closed {
            return;
        }
        self.closed = true;
        self.stdin.take();

        if self.poll_exit_code().is_none() {
            let deadline = Instant::now() + Duration::from_millis(200);
            let mut exited = false;
            while Instant::now() < deadline {
                if self.poll_exit_code().is_some() {
                    exited = true;
                    break;
                }
                thread::sleep(Duration::from_millis(10));
            }
            if !exited {
                let _ = self.child.kill();
                let _ = self.child.wait();
            }
        }

        if let Some(handle) = self.stderr_thread.take() {
            let _ = handle.join();
        }
        if let Some(handle) = self.stdout_thread.take() {
            let _ = handle.join();
        }
    }
}

fn exit_status_message(status: &std::process::ExitStatus) -> String {
    if let Some(code) = status.code() {
        return format!("process exited with code {code}");
    }
    #[cfg(unix)]
    {
        use std::os::unix::process::ExitStatusExt;
        if let Some(signal) = status.signal() {
            return format!("process exited with signal {signal}");
        }
    }
    "process exited".to_string()
}

fn format_timeout(timeout: f64) -> String {
    if timeout.fract() == 0.0 {
        format!("{}", timeout as i64)
    } else {
        format!("{timeout}")
    }
}

struct BotClient {
    process: BotProcess,
}

impl BotClient {
    fn new(process: BotProcess) -> BotClient {
        BotClient { process }
    }

    fn init_request(&mut self, side: Side, timeout: f64) -> Result<String, String> {
        self.process.send_line(&format!("init {}", side.as_str()))?;
        self.process.read_line(timeout)
    }

    fn action_request(
        &mut self,
        unit_name: &str,
        board: &[Vec<String>],
        timeout: f64,
    ) -> Result<String, String> {
        let board_text = board
            .iter()
            .map(|row| row.join(" "))
            .collect::<Vec<_>>()
            .join("\n");
        self.process.send_line(&format!("{unit_name}\n{board_text}"))?;
        self.process.read_line(timeout)
    }

    fn stderr(&self) -> String {
        self.process.stderr()
    }

    fn close(&mut self) {
        self.process.close();
    }
}

// =============================================================================
// Match Runner (aligned with internal/match/runner.go)
// =============================================================================

fn set_forfeit_result(replay: &mut Replay, losing_side: Side, reason: String) {
    replay.winner = losing_side.opposite_winner().to_string();
    replay.reason = reason;
}

fn parse_init_units(response: &str) -> Result<Vec<String>, String> {
    let units: Vec<String> = response.split_whitespace().map(str::to_string).collect();
    if units.len() != 3 {
        return Err(format!("expected 3 units, got {}", units.len()));
    }
    let mut seen: Vec<String> = Vec::new();
    for unit in &units {
        if !matches!(unit.as_str(), "th" | "tw" | "la" | "pu" | "ta" | "ma") {
            return Err(format!("invalid unit: \"{unit}\""));
        }
        if seen.contains(unit) {
            return Err(format!("duplicate unit: \"{unit}\""));
        }
        seen.push(unit.clone());
    }
    Ok(units)
}

fn add_initial_units(
    state: &mut MatchState,
    side: Side,
    units: &[String],
) -> Result<(), String> {
    for (index, unit) in units.iter().enumerate() {
        let i = index as i32;
        let (base_x, twin_x, y) = match side {
            Side::Blue => (0, 1, i + 2),
            Side::Red => (12, 11, 4 - i),
        };
        if unit == "tw" {
            state.add_unit(side, "tw1", Position { x: base_x, y }, INITIAL_UNIT_HEALTH)?;
            state.add_unit(side, "tw0", Position { x: twin_x, y }, INITIAL_UNIT_HEALTH)?;
        } else {
            state.add_unit(side, unit, Position { x: base_x, y }, INITIAL_UNIT_HEALTH)?;
        }
    }
    Ok(())
}

fn request_and_execute_action(
    side: Side,
    client: &mut BotClient,
    unit_name: &str,
    state: &mut MatchState,
    replay: &mut Replay,
    timeout: f64,
) -> Result<(), String> {
    let board = if side == Side::Red {
        state.format_rotated_board()
    } else {
        state.format_board()
    };
    let response = client.action_request(unit_name, &board, timeout)?;
    let (action_name, args) = parse_action_response(&response)?;
    let action_fn = resolve_action(unit_name, &action_name)?;

    let mut ctx = ActionContext {
        state: std::mem::replace(state, MatchState::new()),
        side,
        unit: unit_name.to_string(),
        args,
        events: Vec::new(),
        extra_ticks: Vec::new(),
    };
    let action_result = action_fn(&mut ctx);
    *state = ctx.state;
    action_result?;

    if !ctx.events.is_empty() {
        replay.log.push(ctx.events);
    }
    for tick in ctx.extra_ticks {
        replay.log.push(tick);
    }
    Ok(())
}

fn play_side_turn(
    side: Side,
    client: &mut BotClient,
    state: &mut MatchState,
    replay: &mut Replay,
    timeout: f64,
) -> bool {
    for unit_name in ACTION_ORDER {
        let alive = state
            .player_units(side)
            .get(unit_name)
            .map(|unit| unit.health > 0)
            .unwrap_or(false);
        if !alive {
            continue;
        }

        let unit_id = UnitID {
            side,
            name: unit_name.to_string(),
        };
        if advance_pending_spell(state, &unit_id, replay) {
            if let Some(winner) = state.find_goal_winner() {
                replay.winner = winner.to_string();
                replay.reason = END_REASON_NORMAL.to_string();
                return true;
            }
            continue;
        }

        let max_actions = get_unit_max_actions(unit_name);
        for step in 0..max_actions {
            if let Err(error) =
                request_and_execute_action(side, client, unit_name, state, replay, timeout)
            {
                set_forfeit_result(
                    replay,
                    side,
                    format!("unit {unit_name} step {}: {error}", step + 1),
                );
                return true;
            }

            if let Some(winner) = state.find_goal_winner() {
                replay.winner = winner.to_string();
                replay.reason = END_REASON_NORMAL.to_string();
                return true;
            }
        }
    }
    false
}

fn run_single_game(
    blue_binary: &Path,
    red_binary: &Path,
    blue_workdir: &Path,
    red_workdir: &Path,
    timeout: f64,
) -> Replay {
    let mut state = MatchState::new();
    let mut replay = Replay::default();

    let blue_process = match BotProcess::spawn(blue_binary, blue_workdir) {
        Ok(process) => BotClient::new(process),
        Err(error) => {
            set_forfeit_result(
                &mut replay,
                Side::Blue,
                format!("player one init failed: {error}"),
            );
            return replay;
        }
    };
    let red_process = match BotProcess::spawn(red_binary, red_workdir) {
        Ok(process) => BotClient::new(process),
        Err(error) => {
            let mut blue_client = blue_process;
            blue_client.close();
            replay.player_one_stderr = blue_client.stderr();
            set_forfeit_result(
                &mut replay,
                Side::Red,
                format!("player two init failed: {error}"),
            );
            return replay;
        }
    };

    let mut blue_client = blue_process;
    let mut red_client = red_process;

    let blue_init_result = blue_client.init_request(Side::Blue, timeout);
    let blue_units = match blue_init_result.and_then(|raw| parse_init_units(&raw)) {
        Ok(units) => units,
        Err(error) => {
            set_forfeit_result(
                &mut replay,
                Side::Blue,
                format!("player one init failed: {error}"),
            );
            blue_client.close();
            red_client.close();
            replay.player_one_stderr = blue_client.stderr();
            replay.player_two_stderr = red_client.stderr();
            return replay;
        }
    };

    let red_init_result = red_client.init_request(Side::Red, timeout);
    let red_units = match red_init_result.and_then(|raw| parse_init_units(&raw)) {
        Ok(units) => units,
        Err(error) => {
            set_forfeit_result(
                &mut replay,
                Side::Red,
                format!("player two init failed: {error}"),
            );
            blue_client.close();
            red_client.close();
            replay.player_one_stderr = blue_client.stderr();
            replay.player_two_stderr = red_client.stderr();
            return replay;
        }
    };

    if let Err(error) = add_initial_units(&mut state, Side::Blue, &blue_units)
        .and_then(|_| add_initial_units(&mut state, Side::Red, &red_units))
    {
        set_forfeit_result(&mut replay, Side::Blue, format!("setup failed: {error}"));
        blue_client.close();
        red_client.close();
        replay.player_one_stderr = blue_client.stderr();
        replay.player_two_stderr = red_client.stderr();
        return replay;
    }
    replay.init_blue = blue_units;
    replay.init_red = red_units;

    let mut finished = false;
    for _ in 0..MAX_MATCH_TURNS {
        if play_side_turn(Side::Blue, &mut blue_client, &mut state, &mut replay, timeout) {
            finished = true;
            break;
        }
        if play_side_turn(Side::Red, &mut red_client, &mut state, &mut replay, timeout) {
            finished = true;
            break;
        }
    }
    if !finished {
        replay.winner = WINNER_DRAW.to_string();
        replay.reason = END_REASON_TURN_LIMIT.to_string();
    }

    blue_client.close();
    red_client.close();
    replay.player_one_stderr = blue_client.stderr();
    replay.player_two_stderr = red_client.stderr();
    replay
}

// =============================================================================
// Report Builder & JSON
// =============================================================================

fn translate_winner(board_winner: &str) -> &'static str {
    match board_winner {
        WINNER_BLUE => PLAYER_ONE,
        WINNER_RED => PLAYER_TWO,
        _ => PLAYER_DRAW,
    }
}

fn score_for_winner(player_winner: &str) -> (i64, i64) {
    match player_winner {
        PLAYER_ONE => (1, 0),
        PLAYER_TWO => (0, 1),
        _ => (0, 0),
    }
}

enum Json {
    Null,
    Int(i64),
    Str(String),
    Array(Vec<Json>),
    Object(Vec<(String, Json)>),
}

impl Json {
    fn render(&self) -> String {
        let mut output = String::new();
        self.write_to(&mut output, 0);
        output
    }

    fn write_to(&self, output: &mut String, indent: usize) {
        match self {
            Json::Null => output.push_str("null"),
            Json::Int(value) => output.push_str(&value.to_string()),
            Json::Str(value) => write_json_string(output, value),
            Json::Array(items) => {
                if items.is_empty() {
                    output.push_str("[]");
                    return;
                }
                output.push_str("[\n");
                for (index, item) in items.iter().enumerate() {
                    output.push_str(&" ".repeat(indent + 2));
                    item.write_to(output, indent + 2);
                    if index + 1 < items.len() {
                        output.push(',');
                    }
                    output.push('\n');
                }
                output.push_str(&" ".repeat(indent));
                output.push(']');
            }
            Json::Object(entries) => {
                if entries.is_empty() {
                    output.push_str("{}");
                    return;
                }
                output.push_str("{\n");
                for (index, (key, value)) in entries.iter().enumerate() {
                    output.push_str(&" ".repeat(indent + 2));
                    write_json_string(output, key);
                    output.push_str(": ");
                    value.write_to(output, indent + 2);
                    if index + 1 < entries.len() {
                        output.push(',');
                    }
                    output.push('\n');
                }
                output.push_str(&" ".repeat(indent));
                output.push('}');
            }
        }
    }
}

fn write_json_string(output: &mut String, value: &str) {
    output.push('"');
    for character in value.chars() {
        match character {
            '"' => output.push_str("\\\""),
            '\\' => output.push_str("\\\\"),
            '\n' => output.push_str("\\n"),
            '\r' => output.push_str("\\r"),
            '\t' => output.push_str("\\t"),
            '\u{08}' => output.push_str("\\b"),
            '\u{0c}' => output.push_str("\\f"),
            c if (c as u32) < 0x20 => {
                output.push_str(&format!("\\u{:04x}", c as u32));
            }
            c => output.push(c),
        }
    }
    output.push('"');
}

fn action_log_to_json(event: &ActionLog) -> Json {
    let mut entries = vec![
        ("unit".to_string(), Json::Str(event.unit.clone())),
        ("action".to_string(), Json::Str(event.action.clone())),
        (
            "direct".to_string(),
            match &event.direct {
                Some(direct) => Json::Str(direct.clone()),
                None => Json::Null,
            },
        ),
    ];
    if let Some(pos) = event.pos {
        entries.push((
            "pos".to_string(),
            Json::Object(vec![
                ("X".to_string(), Json::Int(pos.x as i64)),
                ("Y".to_string(), Json::Int(pos.y as i64)),
            ]),
        ));
    }
    Json::Object(entries)
}

fn replay_to_json(replay: &Replay) -> Json {
    let log = replay
        .log
        .iter()
        .map(|tick| Json::Array(tick.iter().map(action_log_to_json).collect()))
        .collect();
    Json::Object(vec![
        (
            "init".to_string(),
            Json::Object(vec![(
                "unit".to_string(),
                Json::Object(vec![
                    (
                        "b".to_string(),
                        Json::Array(replay.init_blue.iter().cloned().map(Json::Str).collect()),
                    ),
                    (
                        "r".to_string(),
                        Json::Array(replay.init_red.iter().cloned().map(Json::Str).collect()),
                    ),
                ]),
            )]),
        ),
        ("log".to_string(), Json::Array(log)),
        (
            "result".to_string(),
            Json::Object(vec![
                ("winner".to_string(), Json::Str(replay.winner.clone())),
                ("reason".to_string(), Json::Str(replay.reason.clone())),
            ]),
        ),
    ])
}

fn build_report_json(
    match_id: &str,
    blue_bot: &Path,
    red_bot: &Path,
    replay: &Replay,
    created_at: &str,
) -> Json {
    let player_winner = translate_winner(&replay.winner);
    let (p1_score, p2_score) = score_for_winner(player_winner);

    let mut game_entries = vec![
        ("game_number".to_string(), Json::Int(1)),
        ("first_mover".to_string(), Json::Str(PLAYER_ONE.to_string())),
        ("winner".to_string(), Json::Str(player_winner.to_string())),
        ("player_one_score".to_string(), Json::Int(p1_score)),
        ("player_two_score".to_string(), Json::Int(p2_score)),
        (
            "termination_reason".to_string(),
            Json::Str(replay.reason.clone()),
        ),
        (
            "replay_frames".to_string(),
            Json::Array(vec![replay_to_json(replay)]),
        ),
    ];
    if !replay.player_one_stderr.is_empty() {
        game_entries.push((
            "player_one_stderr".to_string(),
            Json::Str(replay.player_one_stderr.clone()),
        ));
    }
    if !replay.player_two_stderr.is_empty() {
        game_entries.push((
            "player_two_stderr".to_string(),
            Json::Str(replay.player_two_stderr.clone()),
        ));
    }

    Json::Object(vec![
        ("match_id".to_string(), Json::Str(match_id.to_string())),
        ("seed".to_string(), Json::Int(0)),
        ("created_at".to_string(), Json::Str(created_at.to_string())),
        (
            "player_one".to_string(),
            Json::Object(vec![
                ("side".to_string(), Json::Str("b".to_string())),
                (
                    "bot_path".to_string(),
                    Json::Str(blue_bot.to_string_lossy().into_owned()),
                ),
            ]),
        ),
        (
            "player_two".to_string(),
            Json::Object(vec![
                ("side".to_string(), Json::Str("r".to_string())),
                (
                    "bot_path".to_string(),
                    Json::Str(red_bot.to_string_lossy().into_owned()),
                ),
            ]),
        ),
        (
            "winner".to_string(),
            Json::Str(player_winner.to_string()),
        ),
        (
            "player_one_total_score".to_string(),
            Json::Int(p1_score),
        ),
        (
            "player_two_total_score".to_string(),
            Json::Int(p2_score),
        ),
        (
            "games".to_string(),
            Json::Array(vec![Json::Object(game_entries)]),
        ),
    ])
}

// =============================================================================
// Compilation, SDK Discovery, Time & CLI
// =============================================================================

struct TempDir {
    path: PathBuf,
}

impl TempDir {
    fn new(prefix: &str) -> Result<TempDir, String> {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|duration| duration.as_nanos())
            .unwrap_or(0);
        let path = env::temp_dir().join(format!("{prefix}_{}_{}", std::process::id(), nanos));
        fs::create_dir_all(&path)
            .map_err(|error| format!("create temp dir {}: {error}", path.display()))?;
        Ok(TempDir { path })
    }
}

impl Drop for TempDir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.path);
    }
}

fn compile_rust_bot(
    source: &Path,
    sdk_file: Option<&Path>,
    build_dir: &Path,
) -> Result<PathBuf, String> {
    fs::create_dir_all(build_dir)
        .map_err(|error| format!("create build dir {}: {error}", build_dir.display()))?;
    fs::copy(source, build_dir.join("main.rs"))
        .map_err(|error| format!("copy bot source {}: {error}", source.display()))?;
    if let Some(sdk_file) = sdk_file {
        fs::copy(sdk_file, build_dir.join("abg.rs"))
            .map_err(|error| format!("copy SDK {}: {error}", sdk_file.display()))?;
    }

    let output = Command::new("rustc")
        .args(["--edition=2021", "-O", "main.rs", "-o", "bot"])
        .current_dir(build_dir)
        .output()
        .map_err(|error| format!("run rustc for {}: {error}", source.display()))?;
    if !output.status.success() {
        let stderr = String::from_utf8_lossy(&output.stderr);
        let stdout = String::from_utf8_lossy(&output.stdout);
        let details = if stderr.trim().is_empty() {
            stdout.trim().to_string()
        } else {
            stderr.trim().to_string()
        };
        return Err(format!(
            "failed to compile {}:\n{details}",
            source.display()
        ));
    }
    Ok(build_dir.join("bot"))
}

fn find_sdk_file(explicit_sdk_dir: Option<&Path>, filename: &str) -> Result<Option<PathBuf>, String> {
    if let Some(directory) = explicit_sdk_dir {
        let resolved = directory.to_path_buf();
        let candidate = resolved.join(filename);
        if candidate.is_file() {
            return Ok(Some(candidate));
        }
        return Err(format!(
            "{filename} not found in --sdk-dir: {}",
            resolved.display()
        ));
    }

    let mut candidate_dirs: Vec<PathBuf> = Vec::new();
    if let Ok(exe) = env::current_exe() {
        if let Some(exe_dir) = exe.parent() {
            candidate_dirs.push(exe_dir.to_path_buf());
            if let Some(parent) = exe_dir.parent() {
                if let Some(root) = parent.parent() {
                    candidate_dirs.push(root.join("backend/match-judge-service/sdk/rust"));
                    candidate_dirs.push(root.join("frontend/web-frontend/public/download"));
                    candidate_dirs.push(root.join("docs/public"));
                    candidate_dirs.push(
                        root.join("algorithm-battle-game-backend/match-judge-service/sdk/rust"),
                    );
                }
            }
        }
    }
    if let Ok(cwd) = env::current_dir() {
        candidate_dirs.push(cwd.join("backend/match-judge-service/sdk/rust"));
        candidate_dirs.push(cwd.join("frontend/web-frontend/public/download"));
        candidate_dirs.push(cwd.join("docs/public"));
    }

    for directory in candidate_dirs {
        let candidate = directory.join(filename);
        if candidate.is_file() {
            return Ok(Some(candidate));
        }
    }
    Ok(None)
}

fn civil_from_days(days_since_epoch: i64) -> (i64, u32, u32) {
    let z = days_since_epoch + 719468;
    let era = if z >= 0 { z } else { z - 146096 } / 146097;
    let doe = z - era * 146097;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = (doy - (153 * mp + 2) / 5 + 1) as u32;
    let m = if mp < 10 { mp + 3 } else { mp - 9 } as u32;
    let year = if m <= 2 { y + 1 } else { y };
    (year, m, d)
}

struct UtcNow {
    year: i64,
    month: u32,
    day: u32,
    hour: u32,
    minute: u32,
    second: u32,
    millis: u32,
}

impl UtcNow {
    fn now() -> UtcNow {
        let duration = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default();
        let total_seconds = duration.as_secs() as i64;
        let millis = duration.subsec_millis();
        let days = total_seconds.div_euclid(86400);
        let seconds_of_day = total_seconds.rem_euclid(86400);
        let (year, month, day) = civil_from_days(days);
        UtcNow {
            year,
            month,
            day,
            hour: (seconds_of_day / 3600) as u32,
            minute: ((seconds_of_day % 3600) / 60) as u32,
            second: (seconds_of_day % 60) as u32,
            millis,
        }
    }

    fn file_stamp(&self) -> String {
        format!(
            "{:04}{:02}{:02}_{:02}{:02}{:02}_{:03}",
            self.year, self.month, self.day, self.hour, self.minute, self.second, self.millis
        )
    }

    fn iso(&self) -> String {
        format!(
            "{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z",
            self.year, self.month, self.day, self.hour, self.minute, self.second, self.millis
        )
    }
}

fn sanitize_name(name: &str) -> String {
    let mut cleaned = String::new();
    let mut previous_separator = false;
    for character in name.chars() {
        if character.is_ascii_alphanumeric() || character == '_' || character == '-' {
            cleaned.push(character);
            previous_separator = false;
        } else if !previous_separator {
            cleaned.push('_');
            previous_separator = true;
        }
    }
    let trimmed = cleaned.trim_matches('_');
    if trimmed.is_empty() {
        "bot".to_string()
    } else {
        trimmed.to_string()
    }
}

struct CliOptions {
    blue_bot: PathBuf,
    red_bot: PathBuf,
    sdk_dir: Option<PathBuf>,
    timeout: f64,
    output: Option<PathBuf>,
}

fn parse_cli() -> Result<CliOptions, String> {
    let args: Vec<String> = env::args().skip(1).collect();
    let mut positionals: Vec<String> = Vec::new();
    let mut sdk_dir: Option<PathBuf> = None;
    let mut timeout = DEFAULT_REQUEST_TIMEOUT_SEC;
    let mut output: Option<PathBuf> = None;
    let mut index = 0usize;
    while index < args.len() {
        let argument = &args[index];
        let (flag, inline_value) = match argument.split_once('=') {
            Some((flag, value)) => (flag, Some(value.to_string())),
            None => (argument.as_str(), None),
        };
        let mut take_value = |name: &str| -> Result<String, String> {
            if let Some(value) = inline_value.clone() {
                return Ok(value);
            }
            index += 1;
            if index >= args.len() {
                return Err(format!("{name} requires a value"));
            }
            Ok(args[index].clone())
        };
        match flag {
            "--sdk-dir" => {
                let value = take_value("--sdk-dir")?;
                sdk_dir = Some(PathBuf::from(value));
            }
            "--timeout" => {
                let value = take_value("--timeout")?;
                timeout = value
                    .parse::<f64>()
                    .map_err(|_| format!("invalid --timeout value: {value}"))?;
            }
            "--output" => {
                let value = take_value("--output")?;
                output = Some(PathBuf::from(value));
            }
            "-h" | "--help" => {
                return Err("usage: localmatch <blue_bot.rs> <red_bot.rs> [--sdk-dir DIR] [--timeout SEC] [--output PATH]".to_string());
            }
            _ if argument.starts_with('-') => {
                return Err(format!("unknown option: {argument}"));
            }
            _ => positionals.push(argument.clone()),
        }
        index += 1;
    }
    if positionals.len() != 2 {
        return Err("expected two bot source files: <blue_bot.rs> <red_bot.rs>".to_string());
    }
    Ok(CliOptions {
        blue_bot: positionals[0].clone().into(),
        red_bot: positionals[1].clone().into(),
        sdk_dir,
        timeout,
        output,
    })
}

fn run() -> Result<(), (i32, String)> {
    let options = parse_cli().map_err(|error| (2, error))?;

    let blue_bot = fs::canonicalize(&options.blue_bot).map_err(|_| {
        (
            2,
            format!(
                "blue bot file not found: {}",
                options.blue_bot.display()
            ),
        )
    })?;
    let red_bot = fs::canonicalize(&options.red_bot).map_err(|_| {
        (
            2,
            format!("red bot file not found: {}", options.red_bot.display()),
        )
    })?;
    if !blue_bot.is_file() {
        return Err((2, format!("blue bot file not found: {}", blue_bot.display())));
    }
    if !red_bot.is_file() {
        return Err((2, format!("red bot file not found: {}", red_bot.display())));
    }
    if options.timeout <= 0.0 {
        return Err((2, "--timeout must be positive".to_string()));
    }

    let sdk_file = find_sdk_file(options.sdk_dir.as_deref(), "abg.rs")
        .map_err(|error| (2, error))?;
    if sdk_file.is_none() {
        return Err((
            2,
            "abg.rs was not auto-detected; pass --sdk-dir or keep abg.rs next to localmatch".to_string(),
        ));
    }

    let temp = TempDir::new("abg_localmatch_rust").map_err(|error| (1, error))?;
    let blue_dir = temp.path.join("blue");
    let red_dir = temp.path.join("red");
    let blue_binary = compile_rust_bot(&blue_bot, sdk_file.as_deref(), &blue_dir)
        .map_err(|error| (1, format!("player one compile failed: {error}")))?;
    let red_binary = compile_rust_bot(&red_bot, sdk_file.as_deref(), &red_dir)
        .map_err(|error| (1, format!("player two compile failed: {error}")))?;

    let now = UtcNow::now();
    let timestamp = now.file_stamp();
    let blue_label = sanitize_name(
        blue_bot
            .file_stem()
            .and_then(|stem| stem.to_str())
            .unwrap_or("bot"),
    );
    let red_label = sanitize_name(
        red_bot
            .file_stem()
            .and_then(|stem| stem.to_str())
            .unwrap_or("bot"),
    );
    let match_id = format!("local_{timestamp}_{blue_label}_vs_{red_label}");

    let replay = run_single_game(
        &blue_binary,
        &red_binary,
        &blue_dir,
        &red_dir,
        options.timeout,
    );

    let report = build_report_json(&match_id, &blue_bot, &red_bot, &replay, &now.iso());

    let exe_dir = env::current_exe()
        .ok()
        .and_then(|exe| exe.parent().map(|path| path.to_path_buf()))
        .unwrap_or_else(|| PathBuf::from("."));
    let reports_dir = exe_dir.join("reports");
    fs::create_dir_all(&reports_dir).map_err(|error| {
        (
            1,
            format!("create reports dir {}: {error}", reports_dir.display()),
        )
    })?;
    let output_path = match &options.output {
        Some(output) => {
            let path = if output.is_absolute() {
                output.clone()
            } else {
                reports_dir.join(output)
            };
            if let Some(parent) = path.parent() {
                fs::create_dir_all(parent).map_err(|error| {
                    (
                        1,
                        format!("create output dir {}: {error}", parent.display()),
                    )
                })?;
            }
            path
        }
        None => reports_dir.join(format!(
            "report_{timestamp}_{blue_label}_vs_{red_label}.json"
        )),
    };

    let report_text = format!("{}\n", report.render());
    fs::write(&output_path, report_text).map_err(|error| {
        (
            1,
            format!("write report {}: {error}", output_path.display()),
        )
    })?;

    println!("Match ID : {match_id}");
    println!(
        "Winner   : {} (board side: {})",
        translate_winner(&replay.winner),
        replay.winner
    );
    println!("Reason   : {}", replay.reason);
    println!("Ticks    : {}", replay.log.len());
    println!("Report   : {}", output_path.display());
    Ok(())
}

fn main() {
    if let Err((code, message)) = run() {
        eprintln!("Error: {message}");
        std::process::exit(code);
    }
}
