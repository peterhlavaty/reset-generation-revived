//! The "CasinoSystem": the server-side matchmaker of the original N-Gage Arena, rebuilt from the
//! engine's message classes (docs/MULTIPLAYER.md, "Casino protocol").
//!
//! Quick Match fills games hosted by a player (F5: the host's engine is the game server). Each
//! hosted game has its own seats, whatever the other games do.
//!
//! Games since 2026-11-25 choose: a player's game shows the waiting games (`games` messages to
//! the client, drawn by native/rt/lobby.c over the "Players in Match" screen) and the player
//! picks one (`pick`); only a game hosted from their own network (the same public address: the
//! same home) seats them by itself. The host sees who sat down (`seats`) and starts the game once
//! its seats are taken (`start`), or sends a player away (`kick`).
//!
//! Older games (and older hosts, whose games start as soon as the seats are taken) get a seat
//! right away when a game is waiting:
//!
//! 1. a game hosted from their own network first;
//! 2. otherwise the newest waiting game (a friend who just hosted, not one left waiting long ago);
//! 3. not one they left with Back: Back and Quick Match again goes on to the next game (and
//!    round again once they have seen them all).
//!
//! The "Players in Match" screen lists the host (by the name they play under) and the players
//! already seated in that game, so a player sees whose game they are in. Without a hosted game
//! players wait and are seated when one is hosted. With `match_size` > 0 (tests) players without a
//! hosted game also form `QM_n` rooms of that many, which need a separate game server.
//!
//! A host sends a player away (`kick`) for 10 minutes: none of that host's games (by the host's
//! name, so also their next one) is offered to the player's name, nor to their address unless it
//! is the host's own network (a stranger who comes back under another name stays away). The lists
//! change by themselves when the 10 minutes are over.
//!
//! Once a hosted game starts (its host says so, or an older host's game fills), the players it
//! started with are that match's players: the host's engine waits for all of them, so MATCHED_UP
//! announces them all. One who does not get there (Back or Quick Match during the lock, the
//! connection gone before entering the room) is remembered like a player whose connection dropped
//! in the match. A player whose connection drops in a running hosted match is remembered; their
//! next Quick Match request sends them straight back into it, for as long as the host serves that
//! match (no time limit by default, `rejoin_ms` sets one). While the host's link is coming back
//! (crate::relay::HOST_BACK_MS) the way back is kept but not taken, so the player waits for a
//! game as usual meanwhile; going back later frees the seat they took. Of two ways back (they
//! dropped out of another match meanwhile) the one they dropped out of last goes first, the other
//! one stays (that host's engine still holds their seat). A host that does not come back ends the
//! match and its ways back (the relay disconnects its players). Players matched into a hosted room
//! whose host is gone (it left during the lock) are disconnected instead: no one would start it.
//!
//! Resume tokens: when a hosted game starts, each player whose game keeps them gets a secret
//! token for their seat (`seat`; a [`Pass`] keeps its seal). Such a seat is never given by name:
//! only the connection that shows its token (crate::relay `resume`) goes back into it, by Quick
//! Match as above (also into a game with a password: the token is enough), whatever its name now.
//! Seats of older games go by name as described above. A started hosted match's room admits only
//! the connections sent there.

use crate::relay::{ClientId, Guesses, Net, MAX_NAME};
use crate::wire::*;
use std::collections::{HashMap, HashSet};
use serde_json::{json, Value};
use std::net::IpAddr;

const KEEPALIVE_MS: u64 = 10_000; // clients drop a peer that is silent for 20 s
const LOCK_TIMEOUT_MS: u64 = 3_000; // wait this long for LOCK_PLAYER_IN_GAME answers
/// How long a game a player left with Back is skipped for them.
const DECLINE_MS: u64 = 10 * 60_000;
/// Waiting-list ids of the hosts (players' own ids count up from 1).
const HOST_ID_BASE: u32 = 900_000_000;
/// The waiting list's player count is a u8.
const LIST_MAX: usize = 255;
/// Games offered to a player who chooses.
const GAMES_MAX: usize = 20;
/// Tokens of matches the relay does not know (yet) kept per connection (crate::relay `resume`).
const CLAIMS_MAX: usize = 4;
pub const MATCHMAKER_NAME: &str = "QuickMatch";

/// The heroes by the engine's index, as the profile's `heroType` names them (0x10038940).
pub const HEROES: [&str; 10] = [
    "HEDGEHOG", "PLUMBER", "CYBORG", "LEVEL_50_ELF", "BABE_GUNNER", "MONSTER_TRAINER", "SCIFI_KNIGHT", "NINJA",
    "DR_LOVEBOMBER", "AGGRESSOR",
];

#[derive(Default)]
struct Player {
    id: u32,
    hero: Option<String>,
    random: Option<String>,
}

#[derive(Clone, Copy)]
struct Waiting {
    client: ClientId,
    ch: u8,
}

/// A game hosted by a player, waiting for its players.
struct Hosted {
    room: String,
    key: String,
    /// Players it takes (not counting the host).
    players: usize,
    /// The host's name and hero for the waiting list: the name numbered like a second player's
    /// while another waiting game shows it (two hosts who play under one name: "Ann", "Ann2").
    host: String,
    hero: Option<&'static str>,
    /// The host's own name (their kicks hold by it).
    nick: String,
    addr: Option<IpAddr>,
    list_id: u32,
    /// The players Quick Match gave it so far.
    seated: Vec<Waiting>,
    /// The host's connection, and whether the game starts only when they say so.
    owner: Option<ClientId>,
    approve: bool,
    /// The seated players' names as the host last heard them.
    told: Option<Vec<String>>,
}

/// A hosted game as the host's engine offers it (`serve`).
pub struct Offer<'a> {
    pub room: &'a str,
    /// Players it takes (not counting the host).
    pub players: usize,
    /// The host's name and hero (the engine's index; other values: random) for the lists.
    pub host: Option<&'a str>,
    pub hero: Option<i64>,
    pub addr: Option<IpAddr>,
    pub owner: Option<ClientId>,
    /// Starts when the host says so (`start`), not as soon as the seats are taken.
    pub approve: bool,
    /// Its password (crate::relay::password), if it has one.
    pub pw: Option<String>,
}

/// A game with a password, from its `serve` until its match is over: its list id finds it while
/// it waits and, once it runs, its dropped players' way back.
struct Lock {
    pw: String,
    list_id: u32,
    host: String,
    hero: Option<&'static str>,
    players: usize,
    /// The connections the casino sent into its room: only they get in (crate::relay `enter`).
    admitted: HashSet<ClientId>,
    /// Wrong passwords for this game (from anyone; crate::relay `pick`): a game offered again
    /// starts afresh, under a new list id.
    guesses: Guesses,
}

struct Match {
    group: Vec<Waiting>,
    room: String,
    /// The players it started with: MATCHED_UP's count (a host's engine waits for all of them).
    size: usize,
    /// A game hosted by a player (also a way back into one): its host's engine must still serve
    /// the room when the players are sent there (`QM_n` rooms are not served).
    hosted: bool,
    locked: HashSet<ClientId>,
    deadline: u64,
}

/// A host sent a player away: their name, their address (unless it is the host's own network),
/// when.
struct Kick {
    name: String,
    addr: Option<IpAddr>,
    at: u64,
}

/// A seat given with a resume token: only the connection that shows the token gets it back.
struct Pass {
    /// The seat's name (the player's when it was given: the host's engine knows it by that).
    name: String,
    /// The token's seal (see [`seal`]); the token itself is not kept.
    seal: [u8; 32],
    /// The connection in the seat (or on its way there), or the last one that was.
    holder: Option<ClientId>,
    /// Since when the seat waits for its player (`None`: they are in it or on their way).
    away: Option<u64>,
    /// The player's casino id then (0: unknown): kept when they come back under another name.
    pid: u32,
    /// Its game has the token: the holder answered the LOCK sent after `seat`, entered the room,
    /// or showed the token. Until then a drop gives the seat the old way back (by name).
    confirmed: bool,
}

/// A new resume token: 128 random bits from the OS as 32 hex digits (none if the OS gives none:
/// the seat then goes by name, as an older game's does).
fn new_token() -> Option<String> {
    let mut b = [0u8; 16];
    getrandom::fill(&mut b).ok()?;
    Some(hex(&b))
}

/// What the relay keeps of a resume token, and tells the seat's host: SHA-256 over a label, the
/// room key and the token. It proves the token without being it, and only for that room.
pub fn seal(key: &str, token: &str) -> [u8; 32] {
    use sha2::{Digest, Sha256};
    let mut h = Sha256::new();
    h.update(b"rg-seat-v1\n");
    h.update(key.as_bytes());
    h.update(b"\n");
    h.update(token.as_bytes());
    let mut out = [0u8; 32];
    out.copy_from_slice(&h.finalize());
    out
}

/// A seal from its 64 hex digits (a host's `serve`).
pub fn unhex32(s: &str) -> Option<[u8; 32]> {
    if s.len() != 64 || !s.bytes().all(|b| b.is_ascii_hexdigit()) {
        return None;
    }
    let mut out = [0u8; 32];
    for (i, o) in out.iter_mut().enumerate() {
        *o = u8::from_str_radix(&s[2 * i..2 * i + 2], 16).ok()?;
    }
    Some(out)
}

/// Compares two seals in constant time.
fn same_seal(a: &[u8; 32], b: &[u8; 32]) -> bool {
    let mut d = 0u8;
    for (x, y) in a.iter().zip(b) {
        d |= x ^ y;
    }
    std::hint::black_box(d) == 0
}

/// A game being announced on a waiting list: (profile id, profile).
type Entry = (String, Vec<(String, String)>);

#[derive(Default)]
pub struct Casino {
    players: HashMap<ClientId, Player>,
    /// Players waiting for a hosted game (none has a free seat).
    queue: Vec<Waiting>,
    matches: Vec<Match>,
    /// Waiting hosted games, oldest first.
    hosted: Vec<Hosted>,
    /// Hosted matches started (from the start on, so a player lost before entering the room can
    /// come back) or being played: room key -> room name.
    running: HashMap<String, String>,
    /// Room key -> (lower-case) names that lost the connection in it -> when.
    dropped: HashMap<String, HashMap<String, u64>>,
    /// Seats given with a resume token: room key -> them (no name finds them, see `dropped`).
    passes: HashMap<String, Vec<Pass>>,
    /// Tokens each connection showed (crate::relay `resume`) as (room key, seal), while it lasts:
    /// for a match the relay learns of only later (`adopt`), or a seat that waits only later.
    claims: HashMap<ClientId, Vec<(String, [u8; 32])>>,
    /// Started hosted matches: room key -> the connections sent there (only they get in).
    sent: HashMap<String, HashSet<ClientId>>,
    /// Players sent into a hosted room (MATCHED_UP) who have not entered it yet: client -> room key.
    arriving: HashMap<ClientId, String>,
    /// Games with a password: room key -> its lock.
    locks: HashMap<String, Lock>,
    /// Lower-case name -> the hosted games (room keys) they left with Back, and when they last did.
    declined: HashMap<String, (Vec<String>, u64)>,
    /// Lower-case host name -> the players that host sent away.
    kicked: HashMap<String, Vec<Kick>>,
    /// When the next kick or Back runs out: the lists change by themselves then.
    next_expiry: Option<u64>,
    /// The game list each choosing player was last sent.
    games_shown: HashMap<ClientId, String>,
    /// The profile ids each waiting player's "Players in Match" list shows.
    shown: HashMap<ClientId, Vec<String>>,
    /// Nickname -> player id (a player keeps their id between casino visits).
    ids: HashMap<String, u32>,
    next_player_id: u32,
    next_table: u32,
    next_list_id: u32,
    pub match_size: usize,
    /// How long a dropped player may come back (None: as long as the host serves the match).
    pub rejoin_ms: Option<u64>,
    /// A LAN relay (crate::relay::Config::lan_home): every game is each player's home.
    pub lan_home: bool,
    ping_seq: u8,
    next_keepalive: Option<u64>,
}

/// The matchmaker casino descriptor: `[u8 kind][u32 id][u32 a][u32 b][u32 c][string name]`
/// (kind 1 = matchmaker, 2 = friendly; a..c unknown).
fn write_casino(w: &mut Writer) {
    w.u8(1).u32(1).u32(0).u32(0).u32(0).str(MATCHMAKER_NAME);
}

/// Two addresses of one network: the same IPv4 address (a home behind one router), the same
/// IPv6 /64, or two local addresses (a LAN relay: the host's own game comes from 127.0.0.1, the
/// others from 192.168.x.y).
fn same_network(a: Option<IpAddr>, b: Option<IpAddr>) -> bool {
    let plain = |ip: IpAddr| match ip {
        IpAddr::V6(v6) => v6.to_ipv4_mapped().map_or(ip, IpAddr::V4),
        v4 => v4,
    };
    // 100.64.0.0/10 (carrier-grade NAT) is where Tailscale puts a friend reaching a LAN relay
    let local = |ip: IpAddr| match ip {
        IpAddr::V4(v4) => {
            let o = v4.octets();
            v4.is_private() || v4.is_loopback() || v4.is_link_local() || (o[0] == 100 && o[1] & 0xc0 == 64)
        }
        IpAddr::V6(v6) => v6.is_loopback() || v6.segments()[0] & 0xfe00 == 0xfc00 || v6.segments()[0] & 0xffc0 == 0xfe80,
    };
    match (a.map(plain), b.map(plain)) {
        (Some(x), Some(y)) if local(x) && local(y) => true,
        (Some(IpAddr::V4(x)), Some(IpAddr::V4(y))) => x == y,
        (Some(IpAddr::V6(x)), Some(IpAddr::V6(y))) => x.segments()[..4] == y.segments()[..4],
        _ => false,
    }
}

/// Two addresses of one home for the casino: [`same_network`], or on a LAN relay (`lan_home`)
/// any two known addresses: whoever reaches the relay in a player's game is on that player's LAN
/// or VPN, also from addresses that look public (Hamachi 25.0.0.0/8, Radmin VPN 26.0.0.0/8).
fn at_home(lan_home: bool, a: Option<IpAddr>, b: Option<IpAddr>) -> bool {
    (lan_home && a.is_some() && b.is_some()) || same_network(a, b)
}

/// The host's name from a room the engine named `HOST_<name>_<n>` (hosts before 2026-11-25 do
/// not send their name).
fn host_from_room(room: &str) -> String {
    let inner = room.strip_prefix("HOST_").and_then(|r| r.rsplit_once('_')).map(|(name, _)| name);
    inner.filter(|n| !n.is_empty()).unwrap_or(room).to_string()
}

/// Kicks are the host's (by their name, so they hold for the host's next game too); a host
/// without a usable name has them for this game only.
fn kick_key(h: &Hosted) -> String {
    if h.nick.is_empty() { h.key.clone() } else { h.nick.to_lowercase() }
}

impl Casino {
    pub fn new() -> Self {
        Casino { next_table: 1, ping_seq: 1, ..Default::default() }
    }

    /// Hosted games waiting for players (LAN discovery answers, /status).
    pub fn hosted_waiting(&self) -> usize {
        self.hosted.len()
    }

    /// Players waiting in Quick Match (seated in a hosted game or waiting for one).
    pub fn queued(&self) -> usize {
        self.queue.len() + self.hosted.iter().map(|h| h.seated.len()).sum::<usize>()
    }

    /// The profile key/value map the client reads (it crashes on a missing key).
    fn profile(&self, net: &Net, c: ClientId) -> Vec<(String, String)> {
        let p = self.players.get(&c);
        vec![
            ("id".into(), p.map_or(0, |p| p.id).to_string()),
            ("name".into(), net.name(c).to_string()),
            ("fameLevel".into(), "0".into()),
            ("heroType".into(), p.and_then(|p| p.hero.clone()).unwrap_or_else(|| "PLUMBER".into())),
            ("random".into(), p.and_then(|p| p.random.clone()).unwrap_or_else(|| "FALSE".into())),
        ]
    }

    pub fn join(&mut self, net: &Net, c: ClientId) {
        let name = net.name(c).to_string();
        let id = match self.seat_id(c) {
            Some(id) => {
                self.ids.insert(name, id); // and keeps it (see player_id)
                id
            }
            None => self.player_id(&name),
        };
        self.players.insert(c, Player { id, ..Default::default() });
        // The client starts its casino session once the room's server has spoken. Like a peer,
        // the server opens with a transport hello (ch 2: 00) and its keep-alive timeout.
        net.send(c, frame(CH_CONTROL, &[0]));
        net.send(c, frame(CH_SYSTEM, &20000u32.to_le_bytes()));
        if self.next_keepalive.is_none() {
            self.next_keepalive = Some(net.now + KEEPALIVE_MS);
        }
    }

    /// A player keeps their id when they come back to the casino (after a match). The engine
    /// keys the casino's member map by it and only removes the current id on leave: a changed id
    /// leaves a stale entry holding the engine's own user object, which it deletes when the
    /// connection drops, and then crashes. Not the id a seat given with a token keeps for its
    /// player (`seat_id`): a stranger who logs in under that player's name gets another.
    fn player_id(&mut self, name: &str) -> u32 {
        if let Some(&id) = self.ids.get(name) {
            let kept = self.passes.values().flatten().any(|p| p.away.is_some() && p.pid == id);
            if !kept && !self.players.values().any(|p| p.id == id) {
                return id;
            }
        }
        self.next_player_id += 1;
        if self.ids.len() >= 100_000 {
            self.ids.clear(); // a long-running public server: forget names not seen for a while
        }
        self.ids.insert(name.to_string(), self.next_player_id);
        self.next_player_id
    }

    /// The casino id of the seat whose token this connection showed, while the seat waits and no
    /// one has that id: a player going back under another name is the one the match knew.
    fn seat_id(&self, c: ClientId) -> Option<u32> {
        let pid = self.claims.get(&c)?.iter().find_map(|(key, s)| {
            self.passes.get(key)?.iter().find(|p| p.away.is_some() && p.pid != 0 && same_seal(&p.seal, s)).map(|p| p.pid)
        })?;
        (!self.players.values().any(|p| p.id == pid)).then_some(pid)
    }

    pub fn leave(&mut self, net: &mut Net, c: ClientId) {
        self.left_launch(net, c);
        let waited = self.withdraw(c).is_some();
        self.players.remove(&c);
        if waited {
            self.matchmake(net);
        }
    }

    /// A player of a started hosted game who will not get into its room from here (Back or Quick
    /// Match during the lock, gone from the casino before entering the room): the host's engine
    /// keeps their place, so they are remembered like a player whose connection dropped in the
    /// match and are not sent there now. The others go on without waiting for their lock answer.
    fn left_launch(&mut self, net: &mut Net, c: ClientId) -> bool {
        let name = net.name(c).to_string();
        if let Some(i) = self.matches.iter().position(|m| m.hosted && m.group.iter().any(|q| q.client == c)) {
            let m = &mut self.matches[i];
            m.group.retain(|q| q.client != c);
            m.locked.remove(&c);
            let key = m.room.to_lowercase();
            self.dropped_out(net, &key, c, &name);
            let m = &self.matches[i];
            if m.group.is_empty() {
                self.matches.remove(i);
            } else if m.group.iter().all(|q| m.locked.contains(&q.client)) {
                self.matched_up(net, i);
            }
            return true;
        }
        if let Some(key) = self.arriving.remove(&c) {
            // on the way into its room (the engine leaves the casino first): entering it forgets
            // this, so it is not logged as a drop
            if self.running.contains_key(&key) && !self.pass_away(net.now, &key, c) {
                self.dropped.entry(key).or_default().insert(name.to_lowercase(), net.now);
            }
            return true;
        }
        false
    }

    /// A player is on their way into this room (it takes them from the casino): no longer arriving.
    pub fn entering(&mut self, net: &Net, c: ClientId, key: &str) {
        if self.arriving.get(&c).is_some_and(|k| k == key) {
            self.arriving.remove(&c);
        }
        if let Some(p) = self.passes.get_mut(key).and_then(|ps| ps.iter_mut().find(|p| p.holder == Some(c))) {
            p.away = None;
            p.confirmed = true;
        }
        if let Some(m) = self.dropped.get_mut(key) {
            m.remove(&net.name(c).to_lowercase());
        }
    }

    /// Is this player in a started hosted game they have not reached yet?
    pub fn launched(&self, c: ClientId) -> bool {
        self.arriving.contains_key(&c) || self.matches.iter().any(|m| m.hosted && m.group.iter().any(|q| q.client == c))
    }

    /// Is this room's game offered (waiting for its players)?
    pub fn is_hosted(&self, key: &str) -> bool {
        self.hosted.iter().any(|h| h.key == key)
    }

    /// Has a match been started in this room (and its host not finished it)?
    pub fn is_running(&self, key: &str) -> bool {
        self.running.contains_key(key)
    }

    /// Does this room's game have a password?
    pub fn is_locked(&self, key: &str) -> bool {
        self.locks.contains_key(key)
    }

    /// The game with a password this player may ask for by this list id (its room key): a waiting
    /// game, or the player's own way back into a running match. Any other id (a running match's
    /// that is not their way back) is answered like a game that is gone: no guess is heard for it.
    pub fn locked_game(&self, net: &Net, c: ClientId, id: u32) -> Option<String> {
        if let Some(h) = self.hosted.iter().find(|h| h.list_id == id) {
            return self.locks.contains_key(&h.key).then(|| h.key.clone());
        }
        self.ways_back(net, c).into_iter().find(|(_, l)| l.list_id == id).map(|(k, _)| k.clone())
    }

    /// This game's password (upper case).
    pub fn password(&self, key: &str) -> Option<&str> {
        self.locks.get(key).map(|l| l.pw.as_str())
    }

    /// This game's wrong passwords (see `Lock::guesses`).
    pub fn guesses(&mut self, key: &str) -> Option<&mut Guesses> {
        self.locks.get_mut(key).map(|l| &mut l.guesses)
    }

    /// May this connection enter this room? A game with a password, and any started hosted match,
    /// admit the players the casino sent there, no one else (not one who knows a dropped player's
    /// name and the room's).
    pub fn may_enter(&self, c: ClientId, key: &str) -> bool {
        if let Some(l) = self.locks.get(key) {
            return l.admitted.contains(&c);
        }
        !self.running.contains_key(key) || self.sent.get(key).is_some_and(|s| s.contains(&c))
    }

    /// A connection shows a seat's token (crate::relay `resume`, `seal` its seal). Returns whether
    /// it is the token of a seat in a match the relay knows, and that seat's connection if it is
    /// still here and in the seat (the same player's: their game restarted) to be closed. A token
    /// of a match the relay does not know is kept while the connection lasts (`adopt`); a wrong
    /// one for a match it knows gives nothing and is not kept.
    pub fn claim(&mut self, net: &Net, c: ClientId, key: &str, seal: [u8; 32]) -> (bool, Option<ClientId>) {
        let pass = self.passes.get(key).and_then(|ps| ps.iter().find(|p| same_seal(&p.seal, &seal)));
        if pass.is_none() && self.running.contains_key(key) {
            return (false, None);
        }
        let old = pass.and_then(|p| p.holder.filter(|&o| o != c && p.away.is_none() && net.clients.contains_key(&o)));
        let mine = pass.is_some();
        let claims = self.claims.entry(c).or_default();
        if claims.len() < CLAIMS_MAX && !claims.iter().any(|(k, s)| k == key && same_seal(s, &seal)) {
            claims.push((key.to_string(), seal));
        }
        (mine, old)
    }

    /// A connection is gone: its claims go, and a seat it held waits for its player.
    pub fn gone(&mut self, net: &Net, c: ClientId) {
        self.claims.remove(&c);
        for s in self.sent.values_mut() {
            s.remove(&c);
        }
        for (key, ps) in &mut self.passes {
            for p in ps.iter_mut().filter(|p| p.holder == Some(c) && p.away.is_none()) {
                p.away = Some(net.now);
                if !p.confirmed {
                    self.dropped.entry(key.clone()).or_default().insert(p.name.to_lowercase(), net.now);
                }
            }
        }
    }

    /// The seat this connection holds with a token in this match waits for its player now; false
    /// if it holds none there (its seat goes by name).
    fn pass_away(&mut self, now: u64, key: &str, c: ClientId) -> bool {
        let Some(p) = self.passes.get_mut(key).and_then(|ps| ps.iter_mut().find(|p| p.holder == Some(c))) else { return false };
        p.away.get_or_insert(now);
        if !p.confirmed {
            // its token may never have reached the game: the old way back (by name) as well
            let name = p.name.to_lowercase();
            self.dropped.entry(key.to_string()).or_default().insert(name, now);
        }
        true
    }

    /// Does this connection hold a seat given with a token (in it, on its way, or just left it)?
    pub fn holds_pass(&self, c: ClientId) -> bool {
        self.passes.values().flatten().any(|p| p.holder == Some(c))
    }

    /// Each player whose game keeps resume tokens gets one for their seat in this started match
    /// (`seat`): with it they get the seat back under any name, and no one gets it by name.
    fn give_passes(&mut self, net: &mut Net, key: &str, room: &str, group: &[Waiting]) {
        for q in group {
            if !net.resumes(q.client) {
                continue;
            }
            let Some(token) = new_token() else { continue };
            let name = net.name(q.client).to_string();
            let seal = seal(key, &token);
            let pid = self.players.get(&q.client).map_or(0, |p| p.id);
            net.ctl(q.client, json!({"t": "seat", "room": room, "token": token}));
            if let Some(cl) = net.clients.get_mut(&q.client) {
                cl.seat = Some((key.to_string(), name.clone(), hex(&seal)));
            }
            self.passes.entry(key.to_string()).or_default().push(Pass { name, seal, holder: Some(q.client), away: None, pid, confirmed: false });
        }
    }

    /// The seat waiting for this player whose token they showed, in a match its host serves: of
    /// two, the one they dropped out of last. (room key, index in its passes.)
    fn waiting_pass(&self, net: &Net, c: ClientId) -> Option<(String, usize)> {
        let claims = self.claims.get(&c).map(Vec::as_slice).unwrap_or_default();
        let mut best: Option<(u64, String, usize)> = None;
        for (key, ps) in &self.passes {
            let Some(room) = self.running.get(key) else { continue };
            if !net.is_served(room) {
                continue;
            }
            for (i, p) in ps.iter().enumerate() {
                let Some(t) = p.away else { continue };
                let late = self.rejoin_ms.is_some_and(|ms| net.now.saturating_sub(t) > ms);
                // the seat's own connection (Back during the lock) or one that showed its token
                let mine = p.holder == Some(c) || claims.iter().any(|(k, s)| k == key && same_seal(&p.seal, s));
                if !late && mine && best.as_ref().is_none_or(|(bt, bk, _)| (t, key) > (*bt, bk)) {
                    best = Some((t, key.clone(), i));
                }
            }
        }
        best.map(|(_, key, i)| (key, i))
    }

    /// Sends this player (out of Quick Match) back into that seat (`waiting_pass`). Not by name:
    /// the host's engine knows the seat by its seal (crate::gameroom `announce`).
    fn pass_back(&mut self, net: &mut Net, q: Waiting, key: &str, i: usize) {
        let p = &mut self.passes.get_mut(key).unwrap()[i];
        p.holder = Some(q.client);
        p.away = None;
        p.confirmed = true;
        let seat = (key.to_string(), p.name.clone(), hex(&p.seal));
        if let Some(m) = self.dropped.get_mut(key) {
            m.remove(&p.name.to_lowercase()); // the by-name fallback of an unconfirmed seat ends
        }
        if let Some(cl) = net.clients.get_mut(&q.client) {
            cl.seat = Some(seat);
        }
        self.withdraw(q.client);
        let room = self.running[key].clone();
        net.log(&format!("casino: {} goes back into {room} (its seat's token)", net.name(q.client)));
        self.start_match(net, vec![q], room, true);
    }

    /// pass_back for every player waiting in Quick Match who showed a token: whether one went.
    fn passes_back(&mut self, net: &mut Net) -> bool {
        let waiting: Vec<Waiting> = self
            .queue
            .iter()
            .chain(self.hosted.iter().flat_map(|h| h.seated.iter()))
            .filter(|q| self.claims.contains_key(&q.client) || self.holds_pass(q.client))
            .copied()
            .collect();
        let mut any = false;
        for q in waiting {
            if let Some((key, i)) = self.waiting_pass(net, q.client) {
                self.pass_back(net, q, &key, i);
                any = true;
            }
        }
        any
    }

    /// The host's game came back on a new link (`serve` with its key): that link owns the game
    /// now and hears its seats again.
    pub fn host_back(&mut self, net: &mut Net, key: &str, owner: ClientId) {
        if let Some(h) = self.hosted.iter_mut().find(|h| h.key == key) {
            h.owner = Some(owner);
            h.told = None;
        }
        self.send_back(net, key);
        self.refresh(net);
    }

    /// A running match the relay did not know (it restarted, or its host came back after its
    /// players were sent away): the players whose seats its host holds go back in with Quick Match.
    /// A held seat with a seal (`seals`, a newer host's: it was given with a resume token) waits
    /// for that token; the others go by name.
    pub fn adopt(&mut self, net: &mut Net, key: &str, room: &str, held: &[&str], seals: &[(&str, [u8; 32])], pw: Option<String>) {
        net.log(&format!("casino: {room} is a running match (held: {})", held.join(", ")));
        self.running.insert(key.to_string(), room.to_string());
        if let Some(pw) = pw {
            self.next_list_id += 1;
            let lock = Lock {
                pw,
                list_id: HOST_ID_BASE + self.next_list_id,
                host: host_from_room(room),
                hero: None,
                players: held.len().max(1),
                admitted: HashSet::new(),
                guesses: Guesses::default(),
            };
            self.locks.insert(key.to_string(), lock);
        }
        for n in held {
            if let Some(&(_, seal)) = seals.iter().find(|(s, _)| s.eq_ignore_ascii_case(n)) {
                let pass = Pass { name: n.to_string(), seal, holder: None, away: Some(net.now), pid: 0, confirmed: true };
                self.passes.entry(key.to_string()).or_default().push(pass);
            } else {
                self.dropped.entry(key.to_string()).or_default().insert(n.to_lowercase(), net.now);
            }
        }
        // players who showed one of those tokens before: their seat waits
        let ps = self.passes.get(key).map(Vec::as_slice).unwrap_or_default();
        for (&c, cl) in &self.claims {
            if cl.iter().any(|(k, s)| k == key && ps.iter().any(|p| same_seal(&p.seal, s))) {
                net.ctl(c, json!({"t": "resumed", "room": room}));
            }
        }
        self.send_back(net, key);
        self.refresh(net);
    }

    /// Players who may go back into this match and wait in Quick Match (they came back while its
    /// host was away; their game asks only once): into the match now. Those with a token first.
    fn send_back(&mut self, net: &mut Net, key: &str) {
        let resumed = self.passes_back(net);
        if !self.names_back(net, key) && resumed {
            self.matchmake(net); // the seats they leave may be someone else's
        }
    }

    /// send_back by name (older games): whether anyone waited for it.
    fn names_back(&mut self, net: &mut Net, key: &str) -> bool {
        if self.locks.contains_key(key) {
            return false; // with its password: the way back is in their list (`choose`)
        }
        let Some(names) = self.dropped.get(key) else { return false };
        let back: Vec<Waiting> = self
            .queue
            .iter()
            .chain(self.hosted.iter().flat_map(|h| h.seated.iter()))
            .filter(|q| names.contains_key(&net.name(q.client).to_lowercase()))
            .copied()
            .collect();
        if back.is_empty() {
            return false;
        }
        for q in back {
            let name = net.name(q.client).to_string();
            if let Some(room) = self.rejoin_room(net, &name) {
                self.withdraw(q.client); // only now: without a way back they keep waiting
                net.log(&format!("casino: {name} rejoins {room}"));
                self.start_match(net, vec![q], room, true);
            }
        }
        self.matchmake(net);
        true
    }

    /// Takes a player out of Quick Match; returns the hosted game (room key) they were seated in,
    /// or "" if they were waiting for one.
    fn withdraw(&mut self, c: ClientId) -> Option<String> {
        self.shown.remove(&c);
        if let Some(i) = self.queue.iter().position(|q| q.client == c) {
            self.queue.remove(i);
            return Some(String::new());
        }
        let h = self.hosted.iter_mut().find(|h| h.seated.iter().any(|q| q.client == c))?;
        h.seated.retain(|q| q.client != c);
        Some(h.key.clone())
    }

    /// A host player's game (its engine is the game server) takes the next `players` players.
    pub fn add_hosted(&mut self, net: &mut Net, o: Offer) {
        let key = o.room.to_lowercase();
        self.remove_hosted(&key);
        self.next_list_id += 1;
        let nick = o.host.map_or_else(|| host_from_room(o.room), str::to_string);
        let nick: String = nick.chars().filter(|c| c.is_ascii_alphanumeric() || *c == '_').collect();
        let host = self.label_for(&nick);
        let listed = if host == nick { String::new() } else { format!(", listed as {host}") };
        let hero = o.hero.and_then(|h| usize::try_from(h).ok()).and_then(|h| HEROES.get(h).copied());
        let list_id = HOST_ID_BASE + self.next_list_id;
        let locked = if let Some(pw) = o.pw {
            let lock = Lock { pw, list_id, host: host.clone(), hero, players: o.players, admitted: HashSet::new(), guesses: Guesses::default() };
            self.locks.insert(key.clone(), lock);
            ", with a password"
        } else {
            self.locks.remove(&key);
            ""
        };
        self.hosted.push(Hosted {
            room: o.room.to_string(),
            key,
            players: o.players,
            host,
            hero,
            nick,
            addr: o.addr,
            list_id,
            seated: Vec::new(),
            owner: o.owner,
            approve: o.approve,
            told: None,
        });
        let when = if o.approve { "when the host says so" } else { "when full" };
        net.log(&format!("casino: hosted game {} for {} player(s), starts {when}{listed}{locked}", o.room, o.players));
        self.matchmake(net);
    }

    /// The name a new game shows on the players' lists: its host's, numbered like a second
    /// player's name (`hello`) while another waiting game shows that name in any case: "Ann",
    /// "Ann2", "Ann3". A game keeps it while it waits; one a game freed (it started, or its host
    /// stopped) is given again.
    fn label_for(&self, nick: &str) -> String {
        let taken = |l: &str| self.hosted.iter().any(|h| h.host.eq_ignore_ascii_case(l));
        let mut label = nick.to_string();
        let mut i = 2;
        while !nick.is_empty() && taken(&label) {
            let suffix = i.to_string();
            label = format!("{}{suffix}", &nick[..nick.len().min(MAX_NAME.saturating_sub(suffix.len()))]);
            i += 1;
        }
        label
    }

    /// A choosing player picks a waiting game (by its list id). Only games that choose may: they
    /// were offered the games (and others could make every chooser's list change at will).
    /// `unlocked`: the player gave the game's password (crate::relay checked it); a game with a
    /// password takes no one else. With it, a dropped player also picks their way back into a
    /// running match that has one.
    pub fn choose(&mut self, net: &mut Net, c: ClientId, id: u32, unlocked: bool) {
        if !net.picks(c) {
            return;
        }
        let Some(j) = self.hosted.iter().position(|h| h.list_id == id) else {
            if unlocked && self.go_back(net, c, id) {
                return;
            }
            return self.resend_games(net, c); // gone meanwhile
        };
        let h = &self.hosted[j];
        if h.seated.iter().any(|q| q.client == c) {
            return;
        }
        if h.seated.len() >= h.players || self.was_kicked(net, c, h) || (!unlocked && self.locks.contains_key(&h.key)) {
            return self.resend_games(net, c);
        }
        let q = if let Some(i) = self.queue.iter().position(|q| q.client == c) {
            self.queue.remove(i)
        } else if let Some(o) = self.hosted.iter_mut().find(|o| o.seated.iter().any(|q| q.client == c)) {
            let i = o.seated.iter().position(|q| q.client == c).unwrap();
            o.seated.remove(i)
        } else {
            return; // not in Quick Match
        };
        net.log(&format!("casino: {} picks {}", net.name(c), self.hosted[j].room));
        self.hosted[j].seated.push(q);
        self.matchmake(net);
    }

    fn resend_games(&mut self, net: &mut Net, c: ClientId) {
        self.games_shown.remove(&c);
        self.refresh(net);
    }

    /// The running matches with a password this player dropped out of and may go back into
    /// (their list's way back entries): (room key, its lock), the newest game first.
    fn ways_back(&self, net: &Net, c: ClientId) -> Vec<(&String, &Lock)> {
        let name = net.name(c).to_lowercase();
        let mut ways: Vec<(&String, &Lock)> = self
            .locks
            .iter()
            .filter(|(key, _)| {
                let Some(room) = self.running.get(*key) else { return false };
                let Some(&t) = self.dropped.get(*key).and_then(|d| d.get(&name)) else { return false };
                net.is_served(room) && !self.rejoin_ms.is_some_and(|ms| net.now.saturating_sub(t) > ms)
            })
            .collect();
        ways.sort_by_key(|(_, l)| std::cmp::Reverse(l.list_id));
        ways
    }

    /// A dropped player of a running match with a password picks their way back, with it
    /// (crate::relay checked it): into the match, as Quick Match sends the others (`rejoin_room`).
    fn go_back(&mut self, net: &mut Net, c: ClientId, id: u32) -> bool {
        let ways = self.ways_back(net, c);
        let Some(key) = ways.iter().find(|(_, l)| l.list_id == id).map(|(k, _)| (*k).clone()) else {
            return false;
        };
        let waiting = self.queue.iter().chain(self.hosted.iter().flat_map(|h| h.seated.iter()));
        let Some(q) = waiting.copied().find(|q| q.client == c) else {
            return false; // not in Quick Match
        };
        self.withdraw(c);
        let name = net.name(c).to_string();
        if let Some(d) = self.dropped.get_mut(&key) {
            d.remove(&name.to_lowercase());
        }
        let room = self.running[&key].clone();
        net.log(&format!("casino: {name} rejoins {room}"));
        self.start_match(net, vec![q], room, true);
        self.matchmake(net); // the seat they leave may be someone else's
        true
    }

    /// The host starts their game (`start`): only when every seat is taken.
    pub fn host_start(&mut self, net: &mut Net, owner: ClientId) {
        let Some(i) = self.hosted.iter().position(|h| h.owner == Some(owner)) else { return };
        if self.hosted[i].seated.len() >= self.hosted[i].players {
            net.log(&format!("casino: the host starts {}", self.hosted[i].room));
            self.launch(net, i);
        } else {
            self.hosted[i].told = None; // someone left meanwhile: the host hears who is there
        }
        self.refresh(net);
    }

    /// The host sends a seated player away (`kick`): none of this host's games is offered to them
    /// for DECLINE_MS. The player's address counts too (a stranger comes back under another name
    /// at will), unless it is the host's own network (a LAN relay, the host's family).
    pub fn host_kick(&mut self, net: &mut Net, owner: ClientId, name: &str) {
        let lan_home = self.lan_home;
        let Some(h) = self.hosted.iter_mut().find(|h| h.owner == Some(owner)) else { return };
        let Some(i) = h.seated.iter().position(|q| net.name(q.client).eq_ignore_ascii_case(name)) else {
            h.told = None;
            return self.refresh(net);
        };
        let q = h.seated.remove(i);
        net.log(&format!("casino: the host of {} sends {} away", h.room, net.name(q.client)));
        let addr = net.addr(q.client).filter(|&a| !at_home(lan_home, h.addr, Some(a)));
        let kick = Kick { name: net.name(q.client).to_lowercase(), addr, at: net.now };
        self.kicked.entry(kick_key(h)).or_default().push(kick);
        self.queue.insert(0, q);
        self.matchmake(net);
    }

    /// Has this game's host sent the player away in the last DECLINE_MS?
    fn was_kicked(&self, net: &Net, c: ClientId, h: &Hosted) -> bool {
        let (name, addr) = (net.name(c), net.addr(c));
        self.kicked.get(&kick_key(h)).is_some_and(|ks| {
            ks.iter().any(|k| {
                net.now < k.at + DECLINE_MS && (k.name.eq_ignore_ascii_case(name) || (k.addr.is_some() && self.home(k.addr, addr)))
            })
        })
    }

    /// Are these the same home for this relay ([`at_home`])?
    fn home(&self, a: Option<IpAddr>, b: Option<IpAddr>) -> bool {
        at_home(self.lan_home, a, b)
    }

    /// Starts a hosted game with the players seated in it. It counts as running from now on: a
    /// player lost before entering its room may come back into it.
    fn launch(&mut self, net: &mut Net, i: usize) {
        let h = self.hosted.remove(i);
        for q in &h.seated {
            self.shown.remove(&q.client);
            self.declined.remove(&net.name(q.client).to_lowercase());
            if let Some(cl) = net.clients.get_mut(&q.client) {
                cl.seat = None; // a seal from an earlier match in a room of that name is not this one's
            }
        }
        if net.is_served(&h.room) {
            self.running.insert(h.key.clone(), h.room.clone());
            self.give_passes(net, &h.key, &h.room, &h.seated);
        }
        self.start_match(net, h.seated, h.room, true);
    }

    /// The game is no longer waiting: its seated players wait again (at the front).
    fn remove_hosted(&mut self, key: &str) {
        if let Some(i) = self.hosted.iter().position(|h| h.key == key) {
            let h = self.hosted.remove(i);
            self.queue.splice(0..0, h.seated);
        }
    }

    /// The host's game server is gone (match over, or they stopped hosting): no one can come
    /// back into it, and players seated in it while it waited get another game.
    pub fn game_over(&mut self, net: &mut Net, key: &str) {
        self.running.remove(key);
        self.dropped.remove(key);
        self.passes.remove(key);
        self.sent.remove(key);
        for cl in net.clients.values_mut() {
            if cl.seat.as_ref().is_some_and(|s| s.0 == key) {
                cl.seat = None;
            }
        }
        self.locks.remove(key);
        self.arriving.retain(|_, k| k != key);
        if self.hosted.iter().any(|h| h.key == key) {
            self.remove_hosted(key);
            self.matchmake(net);
        }
    }

    /// A player's connection dropped while in a hosted match (not a normal leave): the next time
    /// they ask for Quick Match they go back into it, the host's engine takes them in again. A seat
    /// given with a resume token waits for its token instead (not for the name).
    pub fn dropped_out(&mut self, net: &Net, key: &str, c: ClientId, name: &str) {
        let Some(room) = self.running.get(key).cloned() else { return };
        if self.pass_away(net.now, key, c) {
            net.log(&format!("casino: {name} dropped out of {room} (may rejoin with its seat's token)"));
            return;
        }
        net.log(&format!("casino: {name} dropped out of {room} (may rejoin)"));
        self.dropped.entry(key.to_string()).or_default().insert(name.to_lowercase(), net.now);
    }

    /// A player left a hosted match the normal way (surrendered, match over): no rejoin.
    pub fn left_game(&mut self, key: &str, c: ClientId, name: &str) {
        if let Some(ps) = self.passes.get_mut(key) {
            ps.retain(|p| p.holder != Some(c));
        }
        if let Some(m) = self.dropped.get_mut(key) {
            m.remove(&name.to_lowercase());
        }
    }

    /// The running hosted match this player dropped out of, if they may still go back. While its
    /// host's link is coming back (the room unserved for a few seconds) the way back is kept, so
    /// a player may have two (they played another match meanwhile): the one they dropped out of
    /// last.
    fn rejoin_room(&mut self, net: &Net, name: &str) -> Option<String> {
        let name = name.to_lowercase();
        let mut last: Option<(u64, String)> = None;
        for (key, names) in self.dropped.iter_mut() {
            let Some(&t) = names.get(&name) else { continue };
            let over = !self.running.contains_key(key);
            if over || self.rejoin_ms.is_some_and(|ms| net.now.saturating_sub(t) > ms) {
                names.remove(&name);
                continue;
            }
            if self.locks.contains_key(key) {
                continue; // with its password only: the way back is in their list (`choose`)
            }
            if net.is_served(&self.running[key]) && last.as_ref().is_none_or(|(lt, lk)| (t, key) > (*lt, lk)) {
                last = Some((t, key.clone()));
            }
        }
        let (_, key) = last?;
        self.dropped.get_mut(&key)?.remove(&name);
        self.running.get(&key).cloned()
    }

    /// Has the player left this hosted game with Back (lately)?
    fn declined(&self, net: &Net, c: ClientId, key: &str) -> bool {
        self.declined
            .get(&net.name(c).to_lowercase())
            .is_some_and(|(keys, t)| net.now < t + DECLINE_MS && keys.iter().any(|k| k == key))
    }

    /// The hosted game a waiting player gets: their own network's, else the newest; not one they
    /// left with Back while there is another.
    fn pick(&mut self, net: &Net, c: ClientId) -> Option<usize> {
        let free: Vec<usize> = (0..self.hosted.len())
            .rev()
            .filter(|&i| self.hosted[i].seated.len() < self.hosted[i].players && !self.locks.contains_key(&self.hosted[i].key))
            .collect();
        if free.is_empty() {
            return None;
        }
        let free: Vec<usize> = free.into_iter().filter(|&i| !self.was_kicked(net, c, &self.hosted[i])).collect();
        let mut open: Vec<usize> = free.iter().copied().filter(|&i| !self.declined(net, c, &self.hosted[i].key)).collect();
        if open.is_empty() {
            // seen them all: round again
            self.declined.remove(&net.name(c).to_lowercase());
            open = free;
        }
        let addr = net.addr(c);
        open.iter().copied().find(|&i| self.home(self.hosted[i].addr, addr)).or(open.first().copied())
    }

    /// Seats waiting players: anyone in a game from their own network (also a player of an
    /// older game seated elsewhere; one who chooses only while they have not), then the older
    /// games' players in the game `pick` gives them. Players who choose pick a game themselves.
    fn place(&mut self, net: &Net) {
        let now = net.now;
        self.declined.retain(|_, (_, t)| now < *t + DECLINE_MS);
        for k in self.kicked.values_mut() {
            k.retain(|k| now < k.at + DECLINE_MS);
        }
        self.kicked.retain(|_, k| !k.is_empty());
        let kicks = self.kicked.values().flatten().map(|k| k.at);
        self.next_expiry = kicks.chain(self.declined.values().map(|(_, t)| *t)).min().map(|t| t + DECLINE_MS);
        // until nothing moves: a player going home frees a seat that may be someone else's home
        // (each player moves home at most once)
        let mut moved = true;
        while moved {
            moved = false;
            let waiting: Vec<(Waiting, Option<usize>)> = self
                .queue
                .iter()
                .map(|&q| (q, None))
                .chain(self.hosted.iter().enumerate().flat_map(|(i, h)| h.seated.iter().map(move |&q| (q, Some(i)))))
                .collect();
            for (q, at) in waiting {
                let addr = net.addr(q.client);
                if at.is_some_and(|i| self.home(self.hosted[i].addr, addr)) || (at.is_some() && net.picks(q.client)) {
                    continue;
                }
                let home = (0..self.hosted.len()).rev().find(|&i| {
                    let h = &self.hosted[i];
                    h.seated.len() < h.players
                        && self.home(h.addr, addr)
                        && !self.locks.contains_key(&h.key) // also at home: only with its password
                        && !self.declined(net, q.client, &h.key)
                        && !self.was_kicked(net, q.client, h)
                });
                if let Some(j) = home {
                    match at {
                        Some(i) => self.hosted[i].seated.retain(|o| o.client != q.client),
                        None => self.queue.retain(|o| o.client != q.client),
                    }
                    self.hosted[j].seated.push(q);
                    moved = true;
                }
            }
        }
        let mut i = 0;
        while i < self.queue.len() {
            if net.picks(self.queue[i].client) {
                i += 1;
                continue;
            }
            match self.pick(net, self.queue[i].client) {
                Some(j) => {
                    let q = self.queue.remove(i);
                    self.hosted[j].seated.push(q);
                }
                None => i += 1,
            }
        }
    }

    /// Seats waiting players, starts the games whose seats are all taken (unless their host
    /// starts them) and updates the lists. Without a hosted game, `QM_n` rooms of `match_size`
    /// players (if enabled).
    fn matchmake(&mut self, net: &mut Net) {
        self.place(net);
        self.refresh(net); // also those whose game starts now see whose it is
        while let Some(i) = self.hosted.iter().position(|h| !h.approve && h.seated.len() >= h.players) {
            self.launch(net, i);
        }
        if self.hosted.is_empty() {
            while self.match_size > 0 && self.queue.len() >= self.match_size {
                let group: Vec<Waiting> = self.queue.drain(..self.match_size).collect();
                for q in &group {
                    self.shown.remove(&q.client);
                }
                let room = format!("QM_{}", self.next_table);
                self.next_table += 1;
                self.start_match(net, group, room, false);
            }
        }
        self.refresh(net);
    }

    /// What a waiting player's "Players in Match" list should show: seated in a hosted game, its
    /// host and the other players seated in it; else the others waiting for a game.
    fn list_for(&self, net: &Net, c: ClientId) -> Vec<Entry> {
        let entry = |o: ClientId| {
            let p = self.profile(net, o);
            (p[0].1.clone(), p)
        };
        let Some(h) = self.hosted.iter().find(|h| h.seated.iter().any(|q| q.client == c)) else {
            return self.queue.iter().filter(|q| q.client != c).take(LIST_MAX).map(|q| entry(q.client)).collect();
        };
        let host = vec![
            ("id".to_string(), h.list_id.to_string()),
            ("name".to_string(), h.host.clone()),
            ("fameLevel".to_string(), "0".to_string()),
            ("heroType".to_string(), h.hero.unwrap_or("PLUMBER").to_string()),
            ("random".to_string(), if h.hero.is_some() { "FALSE" } else { "TRUE" }.to_string()),
        ];
        let mut list = vec![(h.list_id.to_string(), host)];
        list.extend(h.seated.iter().filter(|q| q.client != c).map(|q| entry(q.client)));
        list
    }

    /// The games a choosing player is offered: `[list id, host, hero index or -1, seated,
    /// seats, same network (0/1), the host starts it (0/1)]`, their own network's first, then the
    /// newest, and always the one they sit in (the client finds its seat among these); and the list
    /// id of the game they sit in (0: none).
    ///
    /// A game that knows passwords (`hello` with `lock`) gets two more fields, `[…, password
    /// (0/1), way back (0/1)]`, and first the running matches with a password it may go back into
    /// (`way back` 1: its seat; picked with the password). Older games are not offered games with
    /// a password.
    fn games_for(&self, net: &Net, c: ClientId) -> (Vec<Value>, u32) {
        let addr = net.addr(c);
        let locks = net.locks(c);
        let seat = self.hosted.iter().find(|h| h.seated.iter().any(|q| q.client == c)).map_or(0, |h| h.list_id);
        let mut games: Vec<&Hosted> = self
            .hosted
            .iter()
            .rev()
            .filter(|h| h.list_id == seat || (h.seated.len() < h.players && !self.was_kicked(net, c, h)))
            .filter(|h| locks || !self.locks.contains_key(&h.key))
            .collect();
        games.sort_by_key(|h| !self.home(h.addr, addr)); // stable: newest first within
        let hero_index = |hero: Option<&str>| hero.and_then(|n| HEROES.iter().position(|&x| x == n)).map_or(-1, |i| i as i64);
        let mut list: Vec<Value> = Vec::new();
        if locks {
            for (_, l) in self.ways_back(net, c).into_iter().take(GAMES_MAX / 2) {
                list.push(json!([l.list_id, l.host, hero_index(l.hero), l.players, l.players, 0, 0, 1, 1]));
            }
        }
        let room = GAMES_MAX - list.len();
        if let Some(p) = games.iter().position(|h| h.list_id == seat).filter(|&p| p >= room) {
            let own = games.remove(p);
            games.truncate(room - 1);
            games.push(own); // it sorts after all the others shown
        }
        list.extend(games.into_iter().take(room).map(|h| {
            let home = self.home(h.addr, addr) as u8;
            let mut e = json!([h.list_id, h.host, hero_index(h.hero), h.seated.len(), h.players, home, h.approve as u8]);
            if locks {
                let a = e.as_array_mut().unwrap();
                a.push(json!(self.locks.contains_key(&h.key) as u8));
                a.push(json!(0));
            }
            e
        }));
        (list, seat)
    }

    /// Brings every waiting player's list up to date: EVENT CASINO_CANCEL_MATCHMAKING (10,
    /// `[string id]`) removes an entry, EVENT CASINO_MATCHMAKING (9, `[string id][profile]`) adds
    /// one. Players who choose also get the games (`games`, `on: false` once they no longer
    /// wait), hosts who start their game the players seated in it (`seats`).
    fn refresh(&mut self, net: &Net) {
        let waiting: Vec<Waiting> = self.queue.iter().chain(self.hosted.iter().flat_map(|h| h.seated.iter())).copied().collect();
        for q in waiting.iter().filter(|q| net.picks(q.client)) {
            let (games, seat) = self.games_for(net, q.client);
            let msg = json!({"t": "games", "on": true, "seat": seat, "games": games});
            let text = msg.to_string();
            if self.games_shown.get(&q.client) != Some(&text) {
                net.ctl(q.client, msg);
                self.games_shown.insert(q.client, text);
            }
        }
        let gone: Vec<ClientId> = self.games_shown.keys().copied().filter(|c| !waiting.iter().any(|q| q.client == *c)).collect();
        for c in gone {
            self.games_shown.remove(&c);
            net.ctl(c, json!({"t": "games", "on": false}));
        }
        for h in self.hosted.iter_mut().filter(|h| h.approve) {
            let names: Vec<String> = h.seated.iter().map(|q| net.name(q.client).to_string()).collect();
            if h.told.as_ref() != Some(&names) {
                if let Some(o) = h.owner {
                    net.ctl(o, json!({"t": "seats", "room": h.room, "names": names, "of": h.players}));
                }
                h.told = Some(names);
            }
        }
        for q in waiting {
            let want = self.list_for(net, q.client);
            let had = self.shown.remove(&q.client).unwrap_or_default();
            for id in had.iter().filter(|id| !want.iter().any(|(w, _)| w == *id)) {
                reply(net, q.client, EVENT, 10, q.ch, |w| {
                    w.str(id);
                });
            }
            for (id, p) in want.iter().filter(|(id, _)| !had.contains(id)) {
                reply(net, q.client, EVENT, 9, q.ch, |w| {
                    w.str(id).kv(p);
                });
            }
            self.shown.insert(q.client, want.into_iter().map(|(id, _)| id).collect());
        }
    }

    /// A full group is announced in three steps:
    /// 1. EVENT CASINO_ENTER `[string id][profile]` for each other member (the game room's
    ///    seating events name players by id, resolved among the players the client's casino knows);
    /// 2. REQUEST LOCK_PLAYER_IN_GAME (casino-system channel) -> "Game starting"; the client
    ///    answers with a RESPONSE;
    /// 3. once all have answered (or after a timeout), EVENT CASINO_MATCHED_UP with the room.
    ///
    /// `hosted`: a hosted game's room (its host's engine serves it).
    fn start_match(&mut self, net: &Net, group: Vec<Waiting>, room: String, hosted: bool) {
        let names: Vec<&str> = group.iter().map(|q| net.name(q.client)).collect();
        net.log(&format!("casino: matched {} -> {room}", names.join(", ")));
        for q in &group {
            for o in group.iter().filter(|o| o.client != q.client) {
                let p = self.profile(net, o.client);
                reply(net, q.client, EVENT, 8, q.ch, |w| {
                    w.str(&p[0].1).kv(&p);
                });
            }
        }
        for q in &group {
            reply(net, q.client, REQUEST, 29, CH_CASINO, |w| {
                w.u32(0);
            });
        }
        let size = group.len();
        self.matches.push(Match { group, room, size, hosted, locked: HashSet::new(), deadline: net.now + LOCK_TIMEOUT_MS });
    }

    /// A player acknowledged LOCK_PLAYER_IN_GAME.
    fn locked(&mut self, net: &mut Net, c: ClientId) {
        let Some(i) = self.matches.iter().rposition(|m| m.group.iter().any(|q| q.client == c)) else {
            return;
        };
        for p in self.passes.values_mut().flatten().filter(|p| p.holder == Some(c)) {
            p.confirmed = true; // the LOCK came after its `seat` on this connection
        }
        let m = &mut self.matches[i];
        m.locked.insert(c);
        if m.group.iter().all(|q| m.locked.contains(&q.client)) {
            self.matched_up(net, i);
        }
    }

    /// Tells each player of a locked group the game room to move to. A hosted room whose host
    /// left meanwhile would never start: its players are disconnected instead (their game then
    /// says so), and remembered in case the host's link comes back.
    fn matched_up(&mut self, net: &mut Net, i: usize) {
        let m = self.matches.remove(i);
        let group: Vec<Waiting> = m.group.into_iter().filter(|q| self.players.contains_key(&q.client)).collect();
        let room = m.room;
        let key = room.to_lowercase();
        if m.hosted && !net.is_served(&room) {
            net.log(&format!("casino: the host of {room} is gone: its players are sent away"));
            for q in &group {
                let name = net.name(q.client).to_string();
                self.dropped_out(net, &key, q.client, &name);
                net.close_later(q.client, 4003, "host gone");
            }
            return;
        }
        // The room greets once the players sent there now are in. One who left during the lock is
        // still in the match (MATCHED_UP's count) but comes back later through Quick Match, into
        // a room that greets at once; waiting for them held the others on "Game starting" for
        // START_WAIT_MS.
        net.expect_room(&room, group.len());
        if net.is_served(&room) {
            self.running.insert(key.clone(), room.clone());
        }
        for (i, q) in group.iter().enumerate() {
            if m.hosted {
                self.arriving.insert(q.client, key.clone());
                self.sent.entry(key.clone()).or_default().insert(q.client);
                if let Some(l) = self.locks.get_mut(&key) {
                    l.admitted.insert(q.client);
                }
            }
            let b = format!("naf://rg.com:80/{room}?hosted={}", if i == 0 { "yes" } else { "no" });
            reply(net, q.client, EVENT, 31, q.ch, |w| {
                // casino name, table: [string room][string address][u8][u8][u32 players][settings]
                // settings: [u8 kind=0][u8][string address][u8]
                w.str(MATCHMAKER_NAME).str(&room).str(&b).u8(0).u8(1).u32(m.size as u32);
                w.u8(0).u8(0).str(&b).u8(0);
            });
        }
    }

    pub fn tick(&mut self, net: &mut Net) {
        while let Some(i) = self.matches.iter().position(|m| net.now >= m.deadline) {
            self.matched_up(net, i);
        }
        if self.next_expiry.is_some_and(|t| net.now >= t) {
            self.matchmake(net); // a kick or Back ran out: that game is offered (seated) again
        }
        if let Some(t) = self.next_keepalive {
            if net.now >= t {
                if self.players.is_empty() {
                    self.next_keepalive = None;
                } else {
                    self.ping_seq = self.ping_seq % 255 + 1;
                    for &c in self.players.keys() {
                        net.send(c, frame(CH_SYSTEM, &[self.ping_seq]));
                    }
                    self.next_keepalive = Some(net.now + KEEPALIVE_MS);
                }
            }
        }
    }

    pub fn packet(&mut self, net: &mut Net, c: ClientId, bytes: &[u8]) {
        for (ch, data) in parse_frames(bytes) {
            match ch {
                CH_CASINO | CH_MATCHMAKER | CH_FRIENDLY => self.message(net, c, data, ch),
                CH_COMMAND => net.log(&format!("casino: {} command {}", net.name(c), hex(data))),
                CH_SYSTEM if data.len() == 1 => net.send(c, frame(CH_CONTROL, data)), // pong
                CH_CONTROL if data == [0] => net.send(c, frame(CH_CONTROL, &[0x20])), // accept
                CH_CONTROL | CH_SYSTEM => {} // pong / keep-alive setting
                _ => net.log(&format!("casino: {} ch{} {}", net.name(c), ch, hex(data))),
            }
        }
    }

    fn message(&mut self, net: &mut Net, c: ClientId, data: &[u8], ch: u8) {
        let mut r = Reader::new(data);
        let (Ok(t), Ok(action)) = (r.u8(), r.u8()) else {
            net.log(&format!("casino: {} short message {}", net.name(c), hex(data)));
            return;
        };
        net.log(&format!(
            "casino: {} ch{ch} {} {} {}",
            net.name(c),
            type_name(t),
            action_name(action),
            hex(r.rest())
        ));
        if t == RESPONSE && action == 29 {
            return self.locked(net, c);
        }
        if t != REQUEST {
            return;
        }
        if self.request(net, c, &mut r, action, ch).is_err() {
            net.log(&format!("casino: {} sent a truncated {}", net.name(c), action_name(action)));
        }
    }

    fn request(&mut self, net: &mut Net, c: ClientId, r: &mut Reader, action: u8, ch: u8) -> Res<()> {
        match action {
            0 => {
                // CASINOSYSTEM_LOGIN: u32 version, string client version
                let version = r.u32()?;
                let client_version = r.str()?;
                net.log(&format!("casino: login {} protocol {version} ({client_version})", net.name(c)));
                // response: generic + profile key/value map + u8 has-casino + casino descriptor
                let p = self.profile(net, c);
                respond(net, c, 0, 0, CH_CASINO, |w| {
                    w.kv(&p).u8(1);
                    write_casino(w);
                });
            }
            5 => {
                // GET_STATISTICS -> generic + stats: string, 9 x u32, u32 count (+ items)
                let name = net.name(c).to_string();
                respond(net, c, 5, 0, ch, |w| {
                    w.str(&name);
                    for _ in 0..10 {
                        w.u32(0);
                    }
                });
            }
            6 => {
                // GET_ACHIEVEMENTS -> generic + 200-byte achievement block (none unlocked online)
                respond(net, c, 6, 0, ch, |w| {
                    w.bytes(&[0; 200]);
                });
            }
            8 => {
                // CASINO_ENTER: u32 casino id -> generic + key/value map + casino descriptor
                let id = r.u32()?;
                let p = self.profile(net, c);
                respond(net, c, 8, id, ch, |w| {
                    w.kv(&p);
                    write_casino(w);
                });
            }
            9 => {
                // CASINO_MATCHMAKING: string hero, string flag -> generic + u8 count + kv maps
                let hero = r.str()?;
                let flag = r.str()?;
                if let Some(p) = self.players.get_mut(&c) {
                    p.hero = Some(hero);
                    p.random = Some(flag);
                }
                self.withdraw(c);
                self.left_launch(net, c); // asked again before getting there: the way back below
                if let Some((key, i)) = self.waiting_pass(net, c) {
                    // a seat given with a token waits for them: back into it (whatever their name)
                    respond(net, c, 9, 0, ch, |w| {
                        w.u8(0);
                    });
                    self.pass_back(net, Waiting { client: c, ch }, &key, i);
                    self.matchmake(net);
                    return Ok(());
                }
                let name = net.name(c).to_string();
                if let Some(back) = self.rejoin_room(net, &name) {
                    respond(net, c, 9, 0, ch, |w| {
                        w.u8(0);
                    });
                    net.log(&format!("casino: {name} rejoins {back}"));
                    self.start_match(net, vec![Waiting { client: c, ch }], back, true);
                    // the seat they leave (they waited there while their match's host was away)
                    // may be someone else's
                    self.matchmake(net);
                    return Ok(());
                }
                // seated first, so the answer lists the game they are in (the screen it opens
                // takes later changes as events)
                self.queue.push(Waiting { client: c, ch });
                self.place(net);
                let list = self.list_for(net, c);
                respond(net, c, 9, 0, ch, |w| {
                    w.u8(list.len() as u8);
                    for (_, p) in &list {
                        w.kv(p);
                    }
                });
                self.shown.insert(c, list.into_iter().map(|(id, _)| id).collect());
                self.matchmake(net);
            }
            10 => {
                // CASINO_CANCEL_MATCHMAKING (Back on the "Players in Match" screen): next time
                // the player gets another game, if there is one. Back that crosses the host's
                // start comes too late: that match is theirs (not sent there now, a way back).
                self.left_launch(net, c);
                if let Some(key) = self.withdraw(c).filter(|k| !k.is_empty() && !net.picks(c)) {
                    let d = self.declined.entry(net.name(c).to_lowercase()).or_default();
                    if !d.0.contains(&key) {
                        d.0.push(key);
                    }
                    d.1 = net.now;
                }
                respond(net, c, 10, 0, ch, |_| {});
                self.matchmake(net);
            }
            _ => respond(net, c, action, 0, ch, |_| {}),
        }
        Ok(())
    }
}

fn reply(net: &Net, c: ClientId, t: u8, action: u8, ch: u8, body: impl FnOnce(&mut Writer)) {
    let mut w = Writer::new();
    w.u8(t).u8(action);
    body(&mut w);
    net.send(c, frame(ch, &w.done()));
}

/// Generic RESPONSE: `[u8 result (0 = ok)][u32 value]` + extra fields.
fn respond(net: &Net, c: ClientId, action: u8, value: u32, ch: u8, extra: impl FnOnce(&mut Writer)) {
    reply(net, c, RESPONSE, action, ch, |w| {
        w.u8(0).u32(value);
        extra(w);
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn networks() {
        let ip = |s: &str| Some(s.parse::<IpAddr>().unwrap());
        assert!(same_network(ip("81.2.3.4"), ip("81.2.3.4")));
        assert!(same_network(ip("81.2.3.4"), ip("::ffff:81.2.3.4")));
        assert!(!same_network(ip("81.2.3.4"), ip("81.2.3.5")));
        assert!(same_network(ip("2a02:1:2:3:aaaa::1"), ip("2a02:1:2:3:bbbb::2")));
        assert!(!same_network(ip("2a02:1:2:3::1"), ip("2a02:1:2:4::1")));
        assert!(!same_network(None, None));
        assert!(same_network(ip("127.0.0.1"), ip("192.168.0.59")));
        assert!(same_network(ip("10.0.0.2"), ip("fe80::1")));
        assert!(!same_network(ip("127.0.0.1"), ip("81.2.3.4")));
        // Tailscale (100.64.0.0/10) on a LAN relay
        assert!(same_network(ip("127.0.0.1"), ip("100.101.102.103")));
        assert!(same_network(ip("100.64.0.1"), ip("100.127.255.254")));
        assert!(!same_network(ip("127.0.0.1"), ip("100.128.0.1")));
        assert!(!same_network(ip("127.0.0.1"), ip("100.63.255.255")));
    }

    #[test]
    fn a_lan_relay_is_one_home() {
        let ip = |s: &str| Some(s.parse::<IpAddr>().unwrap());
        // Hamachi (25.0.0.0/8) and Radmin VPN (26.0.0.0/8) are public address space
        assert!(!at_home(false, ip("127.0.0.1"), ip("25.1.2.3")));
        assert!(at_home(true, ip("127.0.0.1"), ip("25.1.2.3")));
        assert!(at_home(true, ip("192.168.0.2"), ip("26.10.0.7")));
        assert!(at_home(false, ip("81.2.3.4"), ip("81.2.3.4")));
        assert!(!at_home(true, None, ip("25.1.2.3")), "an unknown address is no one's home");
        assert!(!at_home(true, None, None));
    }

    #[test]
    fn host_names_from_rooms() {
        assert_eq!(host_from_room("HOST_Peter_1"), "Peter");
        assert_eq!(host_from_room("HOST_my_name_12"), "my_name");
        assert_eq!(host_from_room("HOST_X"), "HOST_X");
        assert_eq!(host_from_room("QM_3"), "QM_3");
    }
}
