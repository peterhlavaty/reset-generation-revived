//! The relay: named rooms + ordered delivery, standing in for N-Gage Arena's SNAP game rooms.
//!
//! * `CasinoSystem`: the permanent lobby; its "game server" is the matchmaker bot ([`Casino`]).
//! * Matchmade game rooms: served by a [`GameRoom`] bot (handshake, seating, routing the match
//!   between the players and the room's game server, a host player's engine).
//! * Other rooms (max 4 players): packets are relayed to the other members in order.
//!
//! The engine only starts talking in a room after the room's server has spoken, so every joiner
//! gets a greeting (matchmade rooms: once all matched players are present).
//!
//! Hosted rooms (`serve`): each hosting session sends a random `key` with its serves. A serve for
//! a room another connection serves is refused (`taken`), unless it carries that connection's key:
//! then it is the host's new link (a phone that changed networks reconnects before the relay sees
//! its old connection go), which takes the room and its waiting game over, and the old connection
//! is closed without ending anything. When the server leaves a room whose match was started (its
//! connection lost, or `unserve`), the host has HOST_BACK_MS to serve it again with its key
//! (`"running": true`: the match is not offered as a waiting game); a host's game whose link came
//! back has lost the players' sessions, so they are disconnected and go back in with Quick Match.
//! A host that does not come back ends the match: its players are disconnected (their game says
//! the connection is lost, instead of a frozen board or a start that never comes) and the room is
//! forgotten. A served room never passes the match (channel 0x16) between its players, also not
//! while its host is away.
//!
//! Resume tokens: a player whose game says `"resume": true` in its `hello` gets a secret token with
//! its seat when a hosted match starts (`seat`); the relay keeps only its seal (a hash bound to the
//! room). Shown again (`resume`), after a crash, a restart or a lost connection, it sends the
//! player back into that seat whatever their name now; that seat never goes to anyone by name.
//!
//! Protocol (WebSocket at `/ws`, docs/MULTIPLAYER.md): text frames are JSON control messages
//! `{"t": <type>, …}`, binary frames are game packets (≤ [`MAX_PACKET`] bytes).
//!
//! The core is a single-threaded state machine without I/O: the transport ([`crate::net`])
//! feeds it events with the current time and it answers through each client's [`Sink`].

use crate::casino::{seal, unhex32, Casino, Offer};
use crate::gameroom::GameRoom;
use crate::wire::{frame, hex, CH_SYSTEM};
use indexmap::IndexMap;
use serde_json::{json, Value};
use std::collections::{HashMap, HashSet};
use std::net::{IpAddr, Ipv6Addr};

pub const PROTOCOL_VERSION: u64 = 1;
pub const MAX_PACKET: usize = 2048; // the engine's shared net buffer
pub const MAX_ROOM_MEMBERS: usize = 4; // createGameRoom(name, null, 4, …)
pub const MAX_NAME: usize = 15; // SMArenaValidator
/// Clients ping every 15 s: a connection silent for longer is presumed dead (see `hello`).
pub const STALE_MS: u64 = 20_000;
/// How long a matchmade room waits for all its players before it greets the ones present.
pub const START_WAIT_MS: u64 = 10_000;
/// How long a started hosted match whose game server left waits for its host's game to serve it
/// again (a lost link reconnects every 2 s) before its players are sent away.
pub const HOST_BACK_MS: u64 = 15_000;
/// How long players who still enter the room of a host that did not come back are sent away.
const DEAD_ROOM_MS: u64 = 60_000;
/// Picks: a few at once, then one per PICK_MS (each one can change every waiting chooser's list).
const PICK_MS: u64 = 500;
const PICK_BURST: u64 = 4;
/// A game's password (`serve` with `pw`): PW_MIN..=PW_MAX letters and digits, any case (the
/// game's font has capitals only; a phone or a game pad enters it letter by letter). At least 6:
/// even digits only (10^6) then hold for weeks against the limits below.
pub const PW_MIN: usize = 6;
pub const PW_MAX: usize = 12;
/// Wrong passwords: a few at once, then one per PW_MS per connection, one per PW_NET_MS per
/// network (an IPv4 address, an IPv6 /48: a new connection does not start afresh) and one per
/// PW_GAME_MS per game (from everyone: guesses spread over many networks gain nothing). Even the
/// right password is refused while it is too soon (`slow`). A network's first PW_FREE wrong ones
/// for a game are not held back by the game's limit (they count in it all the same): others
/// guessing cannot keep out a player who has not guessed wrong (or only mistyped). A game keeps
/// count of PW_GAME_NETS networks; one more is held back like those that guessed wrong.
const PW_MS: u64 = 2_000;
const PW_BURST: u64 = 5;
const PW_NET_MS: u64 = 5_000;
const PW_NET_BURST: u64 = 10;
const PW_GAME_MS: u64 = 2_000;
const PW_GAME_BURST: u64 = 30;
const PW_FREE: u32 = 3;
const PW_GAME_NETS: usize = 1_000;
/// `resume` messages one connection may send: a token has 128 random bits (guessing one is
/// hopeless), this only bounds the work (a hash each) and the claims kept.
const RESUME_MAX: u8 = 8;
const LOBBY: &str = "CasinoSystem";
const LOBBY_KEY: &str = "casinosystem";

pub type ClientId = u64;

/// What the relay sends to one connection.
#[derive(Debug, Clone, PartialEq)]
pub enum Out {
    Text(String),
    Binary(Vec<u8>),
    Close(u16, &'static str),
}

pub type Sink = Box<dyn Fn(Out)>;

pub struct Client {
    pub id: ClientId,
    pub name: Option<String>,
    /// Where it connects from (the player's public address behind the proxy), if known.
    pub addr: Option<IpAddr>,
    /// Its game lets the player choose a hosted game (`hello` with `pick`, since 2026-11-25).
    pub picks: bool,
    /// Its game knows games with a password (`hello` with `lock`): it is offered them and asked
    /// for the password; older games never see them.
    pub locks: bool,
    /// Its game keeps resume tokens (`hello` with `resume`): it gets one with its seat in a hosted
    /// match (`seat`) and shows it to go back (`resume`).
    pub resumes: bool,
    /// `resume` messages it may still send.
    resumes_left: u8,
    /// Its seat given with a token: (room key, the seat's name, the token's seal in hex); its
    /// room's host is told these with the player (crate::gameroom `announce`), never the token.
    pub seat: Option<(String, String, String)>,
    room: Option<String>,
    serves: Option<String>,
    /// The hosting session's key from `serve` (its next link proves with it that it is the host).
    host_key: Option<String>,
    /// Pick rate limit: picks are taken while this is not ahead of the clock.
    pick_at: u64,
    /// Wrong password rate limit (like `pick_at`).
    pw_at: u64,
    pub last_seen: u64,
    greeted: HashSet<String>,
    out: Sink,
}

struct Expected {
    count: usize,
    until: u64,
}

/// A started hosted match whose game server left: since when, and the host's key (only a serve
/// with that key takes it back; an older host without a key has dropped its players' sessions
/// with its link, so its match cannot go on).
struct Orphan {
    since: u64,
    key: Option<String>,
    /// its link dropped (else it unserved after the match: only those still in the room wait)
    lost: bool,
}

/// How a game server stops serving its room.
#[derive(Clone, Copy, PartialEq)]
enum Stop {
    /// its connection is gone
    Lost,
    /// `unserve`: its match is over, or the host left (its next game on the same link too)
    Done,
    /// `unserve` with `"abort":true`: the host stopped before its match ran on its engine (Back/Esc
    /// after START): the players sent there are sent away at once
    Abort,
}

/// Shared state the bots use: the connections, the rooms the matchmaker announced, the game
/// servers, the clock and the log.
pub struct Net {
    pub clients: IndexMap<ClientId, Client>,
    expected: HashMap<String, Expected>,
    servers: HashMap<String, ClientId>,
    /// Connections a bot wants closed (the relay closes them once the current event is handled).
    closing: Vec<(ClientId, u16, &'static str)>,
    log: Box<dyn Fn(&str)>,
    pub now: u64,
}

impl Net {
    pub fn send(&self, c: ClientId, bytes: Vec<u8>) {
        if let Some(c) = self.clients.get(&c) {
            (c.out)(Out::Binary(bytes));
        }
    }
    pub fn ctl(&self, c: ClientId, msg: Value) {
        if let Some(c) = self.clients.get(&c) {
            (c.out)(Out::Text(msg.to_string()));
        }
    }
    pub fn addr(&self, c: ClientId) -> Option<IpAddr> {
        self.clients.get(&c).and_then(|c| c.addr)
    }
    pub fn picks(&self, c: ClientId) -> bool {
        self.clients.get(&c).is_some_and(|c| c.picks)
    }
    pub fn locks(&self, c: ClientId) -> bool {
        self.clients.get(&c).is_some_and(|c| c.locks)
    }
    pub fn resumes(&self, c: ClientId) -> bool {
        self.clients.get(&c).is_some_and(|c| c.resumes)
    }
    /// The seat this connection holds with a token in this room (key): (its name, the seal).
    pub fn seat_in(&self, c: ClientId, key: &str) -> Option<(&str, &str)> {
        let (k, name, seal) = self.clients.get(&c)?.seat.as_ref()?;
        (k == key).then_some((name.as_str(), seal.as_str()))
    }
    pub fn name(&self, c: ClientId) -> &str {
        self.clients.get(&c).and_then(|c| c.name.as_deref()).unwrap_or("?")
    }
    pub fn log(&self, s: &str) {
        (self.log)(s);
    }
    /// The matchmaker announces how many players a game room will have.
    pub fn expect_room(&mut self, name: &str, count: usize) {
        self.expected.insert(name.to_lowercase(), Expected { count, until: self.now + START_WAIT_MS });
    }
    pub fn is_served(&self, room: &str) -> bool {
        self.servers.contains_key(&room.to_lowercase())
    }
    /// Closes a connection once the current event is handled (a bot cannot drop clients itself).
    pub fn close_later(&mut self, c: ClientId, code: u16, reason: &'static str) {
        self.closing.push((c, code, reason));
    }
}

enum Bot {
    Plain,
    Casino,
    Game(Box<GameRoom>),
}

struct Room {
    name: String,
    members: Vec<ClientId>,
    max: usize,
    permanent: bool,
    bot: Bot,
    start_at: Option<u64>,
}

#[derive(Clone, Debug)]
pub struct Config {
    /// Players per automatic `QM_n` room (0: Quick Match only fills games hosted by a player).
    pub match_size: usize,
    /// How long a player whose connection dropped may go back into their match (None: as long
    /// as the host serves it).
    pub rejoin_ms: Option<u64>,
    /// Connections silent for longer than this are closed (clients ping every 15 s).
    pub idle_ms: u64,
    pub log_packets: bool,
    /// A LAN relay (the desktop game's own, `rg-relay --lan`): every game counts as each player's
    /// own network, whatever the addresses (VPNs such as Hamachi use public address space):
    /// seated at home by itself, listed first, a kick holds for the name only (crate::casino).
    pub lan_home: bool,
}

impl Default for Config {
    fn default() -> Self {
        Config { match_size: 0, rejoin_ms: None, idle_ms: 60_000, log_packets: false, lan_home: false }
    }
}

#[derive(Default, Clone, Copy)]
struct Stats {
    packets: u64,
    bytes: u64,
    connections: u64,
}

pub struct Relay {
    pub net: Net,
    rooms: IndexMap<String, Room>,
    casino: Casino,
    cfg: Config,
    next_id: u64,
    stats: Stats,
    next_reap: u64,
    /// Started hosted matches whose game server left: room key -> since when, by whom.
    orphans: HashMap<String, Orphan>,
    /// Rooms whose host did not come back: room key -> until when anyone entering is sent away.
    dead: HashMap<String, u64>,
    /// Wrong password rate limit per network (like `Client::pw_at`).
    pw_nets: HashMap<IpAddr, u64>,
}

fn valid_name(s: &str) -> bool {
    (1..=MAX_NAME).contains(&s.len()) && s.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_')
}

fn valid_key(s: &str) -> bool {
    (1..=64).contains(&s.len()) && s.bytes().all(|b| b.is_ascii_alphanumeric())
}

/// A resume token as the relay gives them: 32 lower-case hex digits.
fn valid_token(s: &str) -> bool {
    s.len() == 32 && s.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

fn valid_room(s: &str) -> bool {
    (1..=64).contains(&s.len()) && s.bytes().all(|b| (0x20..=0x7e).contains(&b))
}

/// A game's password as the relay keeps it (upper case), if this is one ([`PW_MIN`], [`PW_MAX`]).
pub fn password(s: &str) -> Option<String> {
    let ok = (PW_MIN..=PW_MAX).contains(&s.len()) && s.bytes().all(|b| b.is_ascii_alphanumeric());
    ok.then(|| s.to_ascii_uppercase())
}

/// Is `given` (any case) this password? It takes as long wherever they differ.
fn same_password(want: &str, given: &str) -> bool {
    let (a, b) = (want.as_bytes(), given.as_bytes());
    let mut diff = u8::from(a.len() != b.len());
    for i in 0..PW_MAX {
        diff |= a.get(i).copied().unwrap_or(0) ^ b.get(i).map_or(0, u8::to_ascii_uppercase);
    }
    std::hint::black_box(diff) == 0
}

/// The network a wrong password counts for: an IPv4 address (also IPv4-mapped), an IPv6 /48 (what
/// one home or server is commonly given: a /64 would let one of them guess from 65,536 networks).
fn pw_network(ip: IpAddr) -> IpAddr {
    match ip {
        IpAddr::V6(v6) => match v6.to_ipv4_mapped() {
            Some(v4) => IpAddr::V4(v4),
            None => {
                let s = v6.segments();
                IpAddr::V6(Ipv6Addr::new(s[0], s[1], s[2], 0, 0, 0, 0, 0))
            }
        },
        v4 => v4,
    }
}

/// A rate limit's next free time from `at` (`burst` at once, then one per `ms`).
fn rate_next(at: u64, now: u64, ms: u64, burst: u64) -> u64 {
    at.max(now.saturating_sub((burst - 1) * ms))
}

/// A game's wrong passwords (crate::casino keeps them with its password, crate::relay `pick`
/// counts them): its rate limit's next free time, and how many came from each network.
#[derive(Default)]
pub struct Guesses {
    at: u64,
    nets: HashMap<IpAddr, u32>,
}

impl Guesses {
    /// Is this network's guess heard even while the game's limit holds the others back (it has
    /// guessed wrong fewer than PW_FREE times)?
    fn fresh(&self, net: Option<IpAddr>) -> bool {
        net.is_some_and(|n| self.nets.get(&n).map_or(self.nets.len() < PW_GAME_NETS, |&k| k < PW_FREE))
    }

    fn wrong(&mut self, net: Option<IpAddr>, next: u64) {
        self.at = next;
        if let Some(n) = net {
            if self.nets.len() < PW_GAME_NETS || self.nets.contains_key(&n) {
                *self.nets.entry(n).or_insert(0) += 1;
            }
        }
    }
}

impl Relay {
    pub fn new(cfg: Config, log: Box<dyn Fn(&str)>) -> Self {
        let mut casino = Casino::new();
        casino.match_size = cfg.match_size;
        casino.rejoin_ms = cfg.rejoin_ms;
        casino.lan_home = cfg.lan_home;
        let mut rooms = IndexMap::new();
        rooms.insert(
            LOBBY_KEY.to_string(),
            Room { name: LOBBY.into(), members: Vec::new(), max: 1000, permanent: true, bot: Bot::Casino, start_at: None },
        );
        Relay {
            net: Net {
                clients: IndexMap::new(),
                expected: HashMap::new(),
                servers: HashMap::new(),
                closing: Vec::new(),
                log,
                now: 0,
            },
            rooms,
            casino,
            cfg,
            next_id: 1,
            stats: Stats::default(),
            next_reap: 0,
            orphans: HashMap::new(),
            dead: HashMap::new(),
            pw_nets: HashMap::new(),
        }
    }

    /// Registers a new connection.
    pub fn connect(&mut self, now: u64, out: Sink) -> ClientId {
        self.connect_from(now, out, None)
    }

    /// Registers a new connection from this address (hosted games from a player's own network
    /// come first in Quick Match).
    pub fn connect_from(&mut self, now: u64, out: Sink, addr: Option<IpAddr>) -> ClientId {
        self.net.now = now;
        let id = self.next_id;
        self.next_id += 1;
        self.net.clients.insert(
            id,
            Client {
                id,
                name: None,
                addr,
                picks: false,
                locks: false,
                resumes: false,
                resumes_left: RESUME_MAX,
                seat: None,
                room: None,
                serves: None,
                host_key: None,
                pick_at: 0,
                pw_at: 0,
                last_seen: now,
                greeted: HashSet::new(),
                out,
            },
        );
        self.stats.connections += 1;
        id
    }

    fn ctl(&self, c: ClientId, msg: Value) {
        self.net.ctl(c, msg);
    }

    pub fn on_text(&mut self, now: u64, c: ClientId, text: &str) {
        self.net.now = now;
        self.text(c, text);
        self.settle();
    }

    fn text(&mut self, c: ClientId, text: &str) {
        let Some(client) = self.net.clients.get_mut(&c) else { return };
        let now = self.net.now;
        client.last_seen = now;
        let logged_in = client.name.is_some();
        let Ok(m) = serde_json::from_str::<Value>(text) else {
            return self.ctl(c, json!({"t": "error", "code": "bad_json"}));
        };
        let Some(t) = m.get("t").and_then(Value::as_str) else {
            return self.ctl(c, json!({"t": "error", "code": "bad_message"}));
        };
        if t != "hello" && t != "ping" && !logged_in {
            return self.ctl(c, json!({"t": "error", "op": t, "code": "not_logged_in"}));
        }
        let room = m.get("room").and_then(Value::as_str);
        match t {
            "hello" => self.hello(c, &m),
            "ping" => self.ctl(c, json!({"t": "pong", "ts": m.get("ts").cloned().unwrap_or(Value::Null)})),
            "create" | "join" | "move" => self.enter(c, room, t),
            "leave" => self.leave(c, false, true),
            "serve" => self.serve(c, room, &m),
            "unserve" => {
                if self.net.clients[&c].serves.is_some() {
                    let abort = m.get("abort").and_then(Value::as_bool) == Some(true);
                    self.stop_serving(c, if abort { Stop::Abort } else { Stop::Done });
                }
            }
            "resume" => self.resume(c, room, m.get("token").and_then(Value::as_str)),
            "rooms" => self.ctl(c, json!({"t": "rooms", "rooms": self.room_list()})),
            // Quick Match: a player picks a hosted game; its host starts it or sends a player away
            "pick" => {
                if let Some(id) = m.get("id").and_then(Value::as_u64).and_then(|id| u32::try_from(id).ok()) {
                    if self.pick_allowed(c) {
                        self.pick(c, id, m.get("pw").and_then(Value::as_str));
                    }
                }
            }
            "start" => self.casino.host_start(&mut self.net, c),
            "kick" => {
                if let Some(name) = m.get("name").and_then(Value::as_str) {
                    self.casino.host_kick(&mut self.net, c, name);
                }
            }
            _ => self.ctl(c, json!({"t": "error", "op": t, "code": "unknown_type"})),
        }
    }

    fn hello(&mut self, c: ClientId, m: &Value) {
        if m.get("v").and_then(Value::as_f64) != Some(PROTOCOL_VERSION as f64) {
            self.ctl(c, json!({"t": "error", "op": "hello", "code": "version", "server": PROTOCOL_VERSION}));
            return self.close(c, 4000, "protocol version");
        }
        let Some(base) = m.get("name").and_then(Value::as_str).filter(|n| valid_name(n)) else {
            return self.ctl(c, json!({"t": "error", "op": "hello", "code": "bad_name"}));
        };
        // Names are display names only (no accounts); make them unique per server. A connection
        // with this name that has been silent for longer than a ping interval is the same player
        // whose game crashed or lost the network: it is dropped, so they keep their name (and can
        // go back into their match). So is one from the same address that is in a match (or on
        // its way there): a game that restarts after a network blip comes back before the old
        // connection is silent for long (match traffic), and only its old name finds the match.
        // It is closed as lost, so the host holds the seat and the casino the way back.
        let now = self.net.now;
        let addr = self.net.addr(c);
        let playing = |o: &Client| {
            let in_game = o.room.as_ref().is_some_and(|k| matches!(self.rooms.get(k), Some(Room { bot: Bot::Game(_), .. })));
            in_game || self.casino.launched(o.id)
        };
        let stale: Vec<ClientId> = self
            .net
            .clients
            .values()
            .filter(|o| {
                o.id != c
                    && o.serves.is_none()
                    && o.name.as_deref().is_some_and(|n| n.eq_ignore_ascii_case(base))
                    && (o.last_seen + STALE_MS < now || (addr.is_some() && o.addr == addr && playing(o) && !self.casino.holds_pass(o.id)))
            })
            .map(|o| o.id)
            .collect();
        for o in stale {
            self.net.log(&format!("replacing connection c{o} of {}", self.net.name(o)));
            self.close(o, 4002, "replaced");
        }
        let taken: HashSet<String> = self
            .net
            .clients
            .values()
            .filter(|o| o.id != c)
            .filter_map(|o| o.name.as_ref().map(|n| n.to_lowercase()))
            .collect();
        let mut name = base.to_string();
        let mut i = 2;
        while taken.contains(&name.to_lowercase()) {
            let suffix = i.to_string();
            name = format!("{}{suffix}", &base[..base.len().min(MAX_NAME - suffix.len())]);
            i += 1;
        }
        self.net.log(&format!("hello c{c} as {name}"));
        let cl = self.net.clients.get_mut(&c).unwrap();
        cl.name = Some(name.clone());
        cl.picks = m.get("pick").and_then(Value::as_bool) == Some(true);
        cl.locks = m.get("lock").and_then(Value::as_bool) == Some(true);
        cl.resumes = m.get("resume").and_then(Value::as_bool) == Some(true);
        // `lock`: this relay keeps games with a password (a host's game serves one only then);
        // `resume`: it gives resume tokens and takes them back (`resume`), and tells hosts seals
        let welcome = json!({"t": "welcome", "v": PROTOCOL_VERSION, "id": format!("c{c}"), "name": name, "lock": true, "resume": true});
        self.ctl(c, welcome);
    }

    /// A player's game shows the token of a seat it was given (`seat`), e.g. after it restarted or
    /// lost its connection. The token of a seat waiting in a match: `resumed`, and Quick Match
    /// sends the player back into it whatever their name now (crate::casino `pass_back`); that
    /// seat's old connection, still here, is the same player's and is closed. The token of a match
    /// the relay does not know (it restarted) is kept for when its host serves it again (`adopt`).
    /// Any other gets no answer at all.
    fn resume(&mut self, c: ClientId, room: Option<&str>, token: Option<&str>) {
        let cl = self.net.clients.get_mut(&c).unwrap();
        if cl.resumes_left == 0 {
            return;
        }
        cl.resumes_left -= 1;
        let (Some(room), Some(token)) = (room.filter(|r| valid_room(r)), token.filter(|t| valid_token(t))) else { return };
        let key = room.to_lowercase();
        let (mine, old) = self.casino.claim(&self.net, c, &key, seal(&key, token));
        if let Some(o) = old {
            self.net.log(&format!("replacing connection c{o} of {}: its seat's token is back", self.net.name(o)));
            self.close(o, 4002, "replaced");
        }
        if mine {
            self.net.log(&format!("{} has a seat waiting in {room}", self.net.name(c)));
            self.ctl(c, json!({"t": "resumed", "room": room}));
        }
    }

    /// create: make the room (joins it if it exists and has space: two players creating the same
    /// private room should meet, not fail); join: only an existing room; move: join if it
    /// exists, else create (SNAPMobileClient.moveToRoom).
    fn enter(&mut self, c: ClientId, room_name: Option<&str>, op: &str) {
        let Some(room_name) = room_name.filter(|r| valid_room(r)) else {
            return self.ctl(c, json!({"t": "error", "op": op, "code": "bad_room"}));
        };
        let key = room_name.to_lowercase();
        if self.dead.get(&key).is_some_and(|&t| self.net.now < t) && !self.net.is_served(&key) {
            // sent there before its host was gone: nothing will ever start in it
            self.net.log(&format!("{} -> {room_name}: its host is gone", self.net.name(c)));
            return self.close(c, 4003, "host gone");
        }
        // a game with a password, and any started hosted match: only the players the casino sent
        // there get in, not whoever knows its room's name (nor a dropped player's name); the
        // others hear what they would of a room that is not there, so names cannot be tried out
        let not_found = json!({"t": "error", "op": op, "room": room_name, "code": "not_found"});
        let inside = self.net.clients[&c].room.as_deref() == Some(key.as_str());
        if !inside && !self.casino.may_enter(c, &key) {
            self.net.log(&format!("{} -> {room_name}: refused, not sent there", self.net.name(c)));
            return self.ctl(c, not_found);
        }
        // a hosted game's room (HOST_…, or one a game server serves) is made only for the players
        // the matchmaker sends there: no one makes it by its name first (they would be in it when
        // the host's game comes to serve it, e.g. after a relay restart)
        let reserved = key.starts_with("host_") || self.net.is_served(&key);
        if reserved && !self.rooms.contains_key(&key) && !self.net.expected.contains_key(&key) {
            self.net.log(&format!("{} -> {room_name}: refused, a hosted game's room", self.net.name(c)));
            return self.ctl(c, not_found);
        }
        self.casino.entering(&self.net, c, &key);
        if let Some(cur) = self.net.clients[&c].room.clone() {
            if cur == key {
                let r = &self.rooms[&key];
                return self.ctl(c, json!({"t": "joined", "op": op, "room": r.name, "members": self.member_names(&key)}));
            }
            self.leave(c, false, true);
        }
        if let Some(room) = self.rooms.get(&key) {
            if room.members.len() >= room.max {
                return self.ctl(c, json!({"t": "error", "op": op, "room": room_name, "code": "full"}));
            }
        } else {
            let exp = self.net.expected.remove(&key);
            if op == "join" && exp.is_none() {
                return self.ctl(c, json!({"t": "error", "op": op, "room": room_name, "code": "not_found"}));
            }
            let mut room = Room {
                name: room_name.to_string(),
                members: Vec::new(),
                max: MAX_ROOM_MEMBERS,
                permanent: false,
                bot: Bot::Plain,
                start_at: None,
            };
            if let Some(exp) = exp {
                let mut g = GameRoom::new(room_name, exp.count);
                if let Some(&server) = self.net.servers.get(&key) {
                    g.attach_server(&self.net, server);
                }
                room.bot = Bot::Game(Box::new(g));
                // start without the missing players after a while (they would never be greeted)
                room.start_at = Some(exp.until.max(self.net.now));
            }
            self.rooms.insert(key.clone(), room);
            self.net.log(&format!("room + {room_name}"));
        }
        let room = self.rooms.get_mut(&key).unwrap();
        room.members.push(c);
        self.net.clients.get_mut(&c).unwrap().room = Some(key.clone());
        let name = self.net.name(c).to_string();
        self.net.log(&format!("{name} -> {} ({})", room.name, room.members.len()));
        let room_name = room.name.clone();
        let members = self.member_names(&key);
        self.ctl(c, json!({"t": "joined", "op": op, "room": room_name, "members": members}));
        let room = self.rooms.get_mut(&key).unwrap();
        match &mut room.bot {
            Bot::Game(g) => g.join(&self.net, c),
            Bot::Casino => self.casino.join(&self.net, c),
            Bot::Plain => greet(&mut self.net, &room.members, &key),
        }
        for &o in room.members.iter().filter(|&&o| o != c) {
            self.net.ctl(o, json!({"t": "peer_joined", "room": room_name, "name": name}));
        }
    }

    /// A game server process (a host player's engine) offers to serve a matchmade room: it is not
    /// a player and is not seated. With `players`, Quick Match fills the room with that many;
    /// `name` and `hero` (the host's, the engine's hero index) show on the joiners' lists; with
    /// `approve` the game starts when the host says so (`start`). `key` (random per hosting
    /// session) lets the host's next link take the room back; `running` says its match has
    /// started (it is never offered as a waiting game).
    fn serve(&mut self, c: ClientId, room_name: Option<&str>, m: &Value) {
        let Some(room_name) = room_name.filter(|r| valid_room(r)) else {
            return self.ctl(c, json!({"t": "error", "op": "serve", "code": "bad_room"}));
        };
        let key = room_name.to_lowercase();
        // `pw`: only players who give it get in; one the relay cannot keep is refused, never
        // dropped (the game would be open to anyone)
        let pw = match m.get("pw") {
            None | Some(Value::Null) => None,
            Some(Value::String(s)) if s.is_empty() => None,
            Some(v) => match v.as_str().and_then(password) {
                Some(pw) => Some(pw),
                None => return self.ctl(c, json!({"t": "error", "op": "serve", "room": room_name, "code": "bad_pw"})),
            },
        };
        let host_key = m.get("key").and_then(Value::as_str).filter(|k| valid_key(k)).map(str::to_string);
        let running = m.get("running").and_then(Value::as_bool) == Some(true);
        if self.net.clients[&c].room.is_some() {
            self.leave(c, false, true);
        }
        let taken = || json!({"t": "error", "op": "serve", "room": room_name, "code": "taken"});
        // Whose room is it? Served by another connection: this host's earlier link if it has the
        // same key. Its started match's server left less than HOST_BACK_MS ago: that host's (an
        // older host, without a key, only after a lost link). A match room without a server and
        // without a started match (a `QM_n` room): no one's, a new game must not get into it; nor
        // into a room players made by its name (they would be in the game's room) or the lobby.
        let old = self.net.servers.get(&key).copied().filter(|&o| o != c);
        let back = if let Some(o) = old {
            if host_key.is_none() || self.net.clients[&o].host_key != host_key {
                return self.ctl(c, taken());
            }
            true
        } else if let Some(orphan) = self.orphans.get(&key) {
            let same = matches!((&orphan.key, &host_key), (Some(a), Some(b)) if a == b);
            if !same {
                return self.ctl(c, taken());
            }
            true
        } else {
            let left = self.rooms.get(&key).is_some_and(|r| match r.bot {
                Bot::Game(_) | Bot::Casino => true,
                Bot::Plain => !r.members.is_empty(),
            });
            if left && self.net.servers.get(&key) != Some(&c) {
                return self.ctl(c, taken());
            }
            false
        };
        if self.net.clients[&c].serves.as_ref().is_some_and(|s| *s != key) {
            self.stop_serving(c, Stop::Done); // a host's next game
        }
        if let Some(o) = old {
            self.retire(o, &key);
        }
        self.orphans.remove(&key);
        self.dead.remove(&key); // a new game: whoever enters it now is welcome
        self.net.servers.insert(key.clone(), c);
        let cl = self.net.clients.get_mut(&c).unwrap();
        cl.serves = Some(key.clone());
        cl.host_key = host_key;
        self.net.log(&format!("{} serves {room_name}{}", self.net.name(c), if back { " again" } else { "" }));
        self.ctl(c, json!({"t": "serving", "room": room_name}));
        if back {
            self.players_back(&key);
        }
        let exists = if let Some(room) = self.rooms.get_mut(&key) {
            if let Bot::Game(g) = &mut room.bot {
                g.attach_server(&self.net, c);
            }
            true
        } else {
            false
        };
        if back {
            return self.casino.host_back(&mut self.net, &key, c);
        }
        // A running match the relay does not know (it restarted, or the host's link came back
        // after its players were sent away): the host holds the seats named in `held`; `seals`
        // (a newer host's) gives the seal of each seat that was given with a resume token.
        if running && !self.casino.is_running(&key) {
            // each name once (in any case), at most 8 (a match has 4 players)
            let mut held: Vec<&str> = Vec::new();
            for n in m.get("held").and_then(Value::as_array).into_iter().flatten().filter_map(Value::as_str) {
                if held.len() < 8 && valid_name(n) && !held.iter().any(|h| h.eq_ignore_ascii_case(n)) {
                    held.push(n);
                }
            }
            // the seal of each held seat, looked up by its name: other entries, however many,
            // cannot push a held seat's seal out (it would then go by name)
            let seals_by_name = m.get("seals").and_then(Value::as_object);
            let seals: Vec<(&str, [u8; 32])> = held
                .iter()
                .filter_map(|&n| {
                    let o = seals_by_name?;
                    let s = o.get(n).or_else(|| o.iter().find(|(k, _)| k.eq_ignore_ascii_case(n)).map(|(_, s)| s))?;
                    Some((n, unhex32(s.as_str()?)?))
                })
                .collect();
            return self.casino.adopt(&mut self.net, &key, room_name, &held, &seals, pw);
        }
        // A host player's game (rg.HostServer): Quick Match fills its room with `players` players.
        if let Some(n) = m.get("players").and_then(Value::as_f64) {
            if n.fract() == 0.0 && n > 0.0 && n < 100.0 && !exists && !running && !self.casino.is_running(&key) {
                let offer = Offer {
                    room: room_name,
                    players: n as usize,
                    host: m.get("name").and_then(Value::as_str).filter(|n| valid_name(n)),
                    hero: m.get("hero").and_then(Value::as_i64),
                    addr: self.net.addr(c),
                    owner: Some(c),
                    approve: m.get("approve").and_then(Value::as_bool) == Some(true),
                    pw,
                };
                self.casino.add_hosted(&mut self.net, offer);
            }
        }
    }

    /// A started match then waits HOST_BACK_MS for its host's game to serve it again, also after
    /// `unserve` (whoever still waits in its room, on an end screen, is sent away then), unless the
    /// host aborted it; a waiting game ends at once (its players get another).
    fn stop_serving(&mut self, c: ClientId, how: Stop) {
        let Some(cl) = self.net.clients.get_mut(&c) else { return };
        let Some(key) = cl.serves.take() else { return };
        let host_key = cl.host_key.take();
        self.net.servers.remove(&key);
        let running = self.casino.is_running(&key);
        if running && how == Stop::Abort {
            self.net.log(&format!("the server of {key} stops before its match: its players are sent away"));
            return self.host_gone(&key);
        }
        if running {
            let lost = how == Stop::Lost;
            let why = if lost {
                format!("is lost: its match waits {HOST_BACK_MS} ms for its host")
            } else {
                format!("stops after its match: players still in its room are sent away in {HOST_BACK_MS} ms")
            };
            self.net.log(&format!("the server of {key} {why}"));
            self.orphans.insert(key.clone(), Orphan { since: self.net.now, key: host_key, lost });
        } else {
            if self.casino.is_hosted(&key) {
                self.net.log(&format!("the server of {key} stops: its game is no longer offered"));
            }
            self.casino.game_over(&mut self.net, &key);
        }
        if let Some(room) = self.rooms.get_mut(&key) {
            if let Bot::Game(g) = &mut room.bot {
                g.detach_server();
            }
            // an orphan's room stays: the host's game knows its players by their session ids,
            // which a new room would hand out again from 1
            if room.members.is_empty() && !room.permanent && !self.orphans.contains_key(&key) {
                self.remove_room(&key);
            }
        }
    }

    /// The host's earlier link, replaced by its new one: closed without ending its game.
    fn retire(&mut self, o: ClientId, key: &str) {
        if let Some(Room { bot: Bot::Game(g), .. }) = self.rooms.get_mut(key) {
            g.detach_server();
        }
        if let Some(cl) = self.net.clients.get_mut(&o) {
            cl.serves = None;
            cl.host_key = None;
        }
        self.net.log(&format!("c{o} is replaced as the server of {key}"));
        self.close(o, 4002, "replaced");
    }

    /// The host's game is back on a new link, but that game lost its players' sessions with its
    /// old link: the players in the room are disconnected and, remembered as dropped, go back in
    /// with Quick Match (the host gives them their seats again).
    fn players_back(&mut self, key: &str) {
        let Some(Room { bot: Bot::Game(_), members, .. }) = self.rooms.get(key) else { return };
        for p in members.clone() {
            self.close(p, 4004, "host back");
        }
    }

    /// A started match whose host did not come back: its players are disconnected (their game
    /// says the connection is lost; the match cannot go on) and the room is forgotten. Players
    /// still on their way there are sent away when they arrive.
    fn host_gone(&mut self, key: &str) {
        self.net.log(&format!("{key}: the match is over"));
        self.casino.game_over(&mut self.net, key);
        self.net.expected.remove(key);
        self.dead.insert(key.to_string(), self.net.now + DEAD_ROOM_MS);
        if let Some(room) = self.rooms.get(key) {
            for p in room.members.clone() {
                self.close(p, 4003, "host gone");
            }
        }
        self.remove_room(key);
    }

    /// `lost`: the connection dropped. `reply`: tell the client it left (a `leave` request).
    fn leave(&mut self, c: ClientId, lost: bool, reply: bool) {
        let Some(key) = self.net.clients.get(&c).and_then(|cl| cl.room.clone()) else {
            if reply {
                self.net.ctl(c, json!({"t": "left", "room": null}));
            }
            return;
        };
        let room = self.rooms.get_mut(&key).expect("client in a missing room");
        room.members.retain(|&m| m != c);
        let name = self.net.clients[&c].name.clone();
        {
            let cl = self.net.clients.get_mut(&c).unwrap();
            cl.greeted.remove(&key);
            cl.room = None;
        }
        match &mut room.bot {
            Bot::Game(g) => {
                g.leave(&self.net, c, lost);
                if let Some(name) = &name {
                    // a game room: may the player come back?
                    if lost {
                        self.casino.dropped_out(&self.net, &key, c, name);
                    } else {
                        self.casino.left_game(&key, c, name);
                        let cl = self.net.clients.get_mut(&c).unwrap();
                        if cl.seat.as_ref().is_some_and(|s| s.0 == key) {
                            cl.seat = None; // its token is over
                        }
                    }
                }
            }
            Bot::Casino => self.casino.leave(&mut self.net, c),
            Bot::Plain => {}
        }
        let room_name = room.name.clone();
        let reason = if lost { "disconnected" } else { "left" };
        if reply {
            self.net.ctl(c, json!({"t": "left", "room": room_name}));
        }
        for &o in &room.members {
            self.net.ctl(o, json!({"t": "peer_left", "room": room_name, "name": name, "reason": reason}));
        }
        // a hosted match stays while its host serves it: a player whose connection dropped may come back
        if room.members.is_empty() && !room.permanent && !self.net.servers.contains_key(&key) && !self.orphans.contains_key(&key) {
            self.remove_room(&key);
        }
    }

    fn remove_room(&mut self, key: &str) {
        if let Some(mut room) = self.rooms.shift_remove(key) {
            if let Bot::Game(g) = &mut room.bot {
                g.close();
            }
            self.net.log(&format!("room - {}", room.name));
        }
    }

    pub fn on_binary(&mut self, now: u64, c: ClientId, bytes: &[u8]) {
        self.net.now = now;
        self.binary(c, bytes);
        self.settle();
    }

    fn binary(&mut self, c: ClientId, bytes: &[u8]) {
        let now = self.net.now;
        let Some(client) = self.net.clients.get_mut(&c) else { return };
        client.last_seen = now;
        let (serves, room) = (client.serves.clone(), client.room.clone());
        if let Some(key) = serves {
            let delivered = match self.rooms.get(&key) {
                Some(Room { bot: Bot::Game(g), .. }) => g.from_server(&self.net, bytes),
                _ => false,
            };
            if self.cfg.log_packets {
                let drop = if delivered { "" } else { " DROPPED" };
                self.net.log(&format!("srv {}@{} {}{}: {}", self.net.name(c), key, bytes.len(), drop, hex(bytes)));
            }
            return;
        }
        let Some(key) = room else {
            return self.ctl(c, json!({"t": "error", "op": "data", "code": "not_in_room"}));
        };
        if bytes.is_empty() || bytes.len() > MAX_PACKET {
            return self.ctl(c, json!({"t": "error", "op": "data", "code": "bad_size"}));
        }
        self.stats.packets += 1;
        self.stats.bytes += bytes.len() as u64;
        let room = self.rooms.get_mut(&key).unwrap();
        if self.cfg.log_packets {
            self.net.log(&format!("pkt {}@{} {}: {}", self.net.name(c), room.name, bytes.len(), hex(bytes)));
        }
        match &mut room.bot {
            Bot::Game(g) => g.packet(&self.net, c, bytes), // server-side logic, not broadcast
            Bot::Casino => self.casino.packet(&mut self.net, c, bytes),
            Bot::Plain => {
                for &o in room.members.iter().filter(|&&o| o != c) {
                    self.net.send(o, bytes.to_vec());
                }
            }
        }
    }

    /// The connection is gone (closed by the client, the network or the relay).
    pub fn disconnect(&mut self, now: u64, c: ClientId) {
        self.net.now = now;
        self.drop_client(c);
        self.settle();
    }

    fn drop_client(&mut self, c: ClientId) {
        let Some(cl) = self.net.clients.get_mut(&c) else { return };
        // it is going: nothing more for it (the casino tidies up its lists while it leaves)
        cl.out = Box::new(|_| {});
        self.stop_serving(c, Stop::Lost);
        self.leave(c, true, false);
        self.casino.gone(&self.net, c);
        let name = self.net.clients.shift_remove(&c).and_then(|cl| cl.name).unwrap_or_default();
        self.net.log(&format!("bye c{c} {name}"));
    }

    /// Drops a connection and tells the transport to close it.
    fn close(&mut self, c: ClientId, code: u16, reason: &'static str) {
        if let Some(cl) = self.net.clients.get(&c) {
            (cl.out)(Out::Close(code, reason));
        }
        self.drop_client(c);
    }

    /// Closes the connections the bots asked to close (closing one can ask for more).
    fn settle(&mut self) {
        loop {
            let closing = std::mem::take(&mut self.net.closing);
            if closing.is_empty() {
                break;
            }
            for (c, code, reason) in closing {
                self.close(c, code, reason);
            }
        }
    }

    /// Takes a pick unless the client picks faster than PICK_MS on average (after a few at once).
    fn pick_allowed(&mut self, c: ClientId) -> bool {
        let now = self.net.now;
        let Some(cl) = self.net.clients.get_mut(&c) else { return false };
        let next = cl.pick_at.max(now.saturating_sub((PICK_BURST - 1) * PICK_MS));
        if next > now {
            return false;
        }
        cl.pick_at = next + PICK_MS;
        true
    }

    /// A pick: a game with a password takes the player only with it (`pw`, any case). Refused:
    /// `pick_refused` with `password` (none or a wrong one) or `slow` (too many wrong ones lately,
    /// from this connection, its network or for this game; `ms` until the next one is heard). The
    /// game's limit does not hold back a network's first PW_FREE wrong ones (`Guesses::fresh`). An
    /// older game is never offered such a game, and an id that is no one's to ask for (a running
    /// match's, not this player's way back): the pick is answered like one for a game that is
    /// gone. The password is never logged.
    fn pick(&mut self, c: ClientId, id: u32, pw: Option<&str>) {
        let key = if self.net.locks(c) { self.casino.locked_game(&self.net, c, id) } else { None };
        let Some(key) = key else {
            return self.casino.choose(&mut self.net, c, id, false);
        };
        let refused = |code: &str, ms: u64| json!({"t": "pick_refused", "id": id, "code": code, "ms": ms});
        let Some(given) = pw.filter(|p| !p.is_empty()) else {
            return self.ctl(c, refused("password", 0));
        };
        let now = self.net.now;
        let net = self.net.addr(c).map(pw_network);
        let mine = self.net.clients.get(&c).map_or(0, |cl| rate_next(cl.pw_at, now, PW_MS, PW_BURST));
        let theirs = rate_next(net.and_then(|n| self.pw_nets.get(&n).copied()).unwrap_or(0), now, PW_NET_MS, PW_NET_BURST);
        let (game, fresh) = self
            .casino
            .guesses(&key)
            .map_or((0, false), |g| (rate_next(g.at, now, PW_GAME_MS, PW_GAME_BURST), g.fresh(net)));
        let next = if fresh { mine.max(theirs) } else { mine.max(theirs).max(game) };
        if next > now {
            return self.ctl(c, refused("slow", next - now));
        }
        if !self.casino.password(&key).is_some_and(|want| same_password(want, given)) {
            if let Some(cl) = self.net.clients.get_mut(&c) {
                cl.pw_at = mine + PW_MS;
            }
            if let Some(n) = net {
                self.pw_nets.insert(n, theirs + PW_NET_MS);
            }
            if let Some(g) = self.casino.guesses(&key) {
                g.wrong(net, game + PW_GAME_MS);
            }
            self.net.log(&format!("{} gave a wrong password for game {id}", self.net.name(c)));
            return self.ctl(c, refused("password", 0));
        }
        self.casino.choose(&mut self.net, c, id, true);
    }

    /// Timers: keep-alives, lock timeouts, waiting game rooms, hosts that do not come back, idle
    /// connections. Call it often (every few hundred ms).
    pub fn tick(&mut self, now: u64) {
        self.net.now = now;
        self.timers(now);
        self.settle();
    }

    fn timers(&mut self, now: u64) {
        self.casino.tick(&mut self.net);
        let mut gone: Vec<String> =
            self.orphans.iter().filter(|(_, o)| now >= o.since + HOST_BACK_MS).map(|(k, _)| k.clone()).collect();
        gone.sort(); // the same order every run
        for key in gone {
            if self.orphans.remove(&key).is_some_and(|o| o.lost) {
                self.net.log(&format!("the host of {key} did not come back"));
            }
            self.host_gone(&key);
        }
        self.dead.retain(|_, &mut t| now < t);
        for room in self.rooms.values_mut() {
            if let Bot::Game(g) = &mut room.bot {
                if room.start_at.is_some_and(|t| now >= t) {
                    room.start_at = None;
                    g.start(&self.net);
                }
                g.tick(&self.net);
            }
        }
        if now >= self.next_reap {
            self.next_reap = now + 10_000;
            let idle: Vec<ClientId> = self
                .net
                .clients
                .values()
                .filter(|c| c.last_seen + self.cfg.idle_ms < now)
                .map(|c| c.id)
                .collect();
            for c in idle {
                self.close(c, 4001, "idle");
            }
            // rooms announced by the matchmaker that nobody entered
            self.net.expected.retain(|_, e| e.until + 60_000 > now);
            // networks whose wrong passwords no longer count
            self.pw_nets.retain(|_, &mut at| rate_next(at, now, PW_NET_MS, PW_NET_BURST) == at);
        }
    }

    fn member_names(&self, key: &str) -> Vec<String> {
        self.rooms[key].members.iter().map(|&m| self.net.name(m).to_string()).collect()
    }

    fn room_list(&self) -> Vec<Value> {
        self.rooms
            .iter()
            .filter(|(key, _)| !self.casino.is_locked(key)) // games with a password are not listed
            .map(|(_, r)| json!({"name": r.name, "players": r.members.len(), "max": r.max, "lobby": r.permanent}))
            .collect()
    }

    /// Hosted games waiting for players (LAN discovery answers).
    pub fn hosted_waiting(&self) -> usize {
        self.casino.hosted_waiting()
    }

    pub fn status(&self) -> Value {
        json!({
            "players": self.net.clients.len(),
            "rooms": self.rooms.values().filter(|r| !r.permanent).count(),
            "hosted": self.casino.hosted_waiting(),
            "queued": self.casino.queued(),
            "packets": self.stats.packets,
            "bytes": self.stats.bytes,
            "connections": self.stats.connections,
        })
    }
}

/// Rooms without a bot greet each joiner at once (the engine waits for the server to speak).
fn greet(net: &mut Net, members: &[ClientId], key: &str) {
    let hello = frame(CH_SYSTEM, &20000u32.to_le_bytes());
    for &m in members {
        if let Some(cl) = net.clients.get_mut(&m) {
            if cl.greeted.insert(key.to_string()) {
                (cl.out)(Out::Binary(hello.clone()));
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn passwords() {
        assert_eq!(password("ab12cd").as_deref(), Some("AB12CD"));
        assert_eq!(password("123456").as_deref(), Some("123456"));
        assert_eq!(password("ABCDEFGHIJKL").as_deref(), Some("ABCDEFGHIJKL"));
        assert_eq!(password(""), None);
        assert_eq!(password("AB12C"), None, "shorter than PW_MIN");
        assert_eq!(password("ABCDEFGHIJKLM"), None, "longer than PW_MAX");
        assert_eq!(password("AB CDEF"), None);
        assert_eq!(password("Ž12345"), None);
        assert!(same_password("AB12CD", "ab12cd"));
        assert!(same_password("AB12CD", "AB12CD"));
        assert!(!same_password("AB12CD", "AB12C"));
        assert!(!same_password("AB12CD", "AB12CD0"));
        assert!(!same_password("AB12CD", "AB12CE"));
        assert!(!same_password("AB12CD", ""));
        assert!(!same_password("AB12CD", &"AB12CD".repeat(100)));
    }

    #[test]
    fn password_networks() {
        let ip = |s: &str| s.parse::<IpAddr>().unwrap();
        assert_eq!(pw_network(ip("81.2.3.4")), ip("81.2.3.4"));
        assert_eq!(pw_network(ip("::ffff:81.2.3.4")), ip("81.2.3.4"));
        assert_eq!(pw_network(ip("2a02:1:2:3:aaaa::1")), ip("2a02:1:2::"));
        assert_eq!(pw_network(ip("2a02:1:2:ffff::1")), ip("2a02:1:2::"), "one /48");
        assert_ne!(pw_network(ip("2a02:1:3::1")), ip("2a02:1:2::"));
    }
}
