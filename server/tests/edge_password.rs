//! Games with a password (docs/MULTIPLAYER.md "Games with a password"): only a player who gives
//! it is seated, by no way around it (seating at home, older games, the room's name, a dropped
//! player's name); wrong guesses slow down; the password reaches no other player and no log.
#![allow(dead_code)]

include!("harness/mod.rs");

use std::collections::{HashMap, HashSet};

const PW: &str = "Rg42Kx";

/// The waiting list id of the n-th hosted game of a relay.
fn id(n: u64) -> u64 {
    900_000_000 + n
}

/// A host's game (HOST_<nick>_1, hero 1) with this password (None: none); the host's inbox keeps
/// what it heard after `serving`.
fn serve_pw(t: &mut T, nick: &str, players: u32, addr: &str, approve: bool, pw: Option<&str>) -> C {
    let h = t.conn_from(Some(addr));
    t.send(&h, json!({"t": "hello", "v": 1, "name": "RGHost"}));
    h.take();
    let room = format!("HOST_{nick}_1");
    let mut m = json!({"t": "serve", "room": room, "players": players, "name": nick, "hero": 1, "approve": approve});
    if let Some(pw) = pw {
        m["pw"] = json!(pw);
    }
    t.send(&h, m);
    let serving = format!(r#"{{"t":"serving","room":"{room}"}}"#);
    let mut inbox = h.inbox.borrow_mut();
    let n = inbox.len();
    inbox.retain(|o| *o != Out::Text(serving.clone()));
    assert_eq!(inbox.len() + 1, n, "serving");
    drop(inbox);
    h
}

/// A player whose game knows passwords (`hello` with `pick` and `lock`), in the casino lobby.
fn locker_at(t: &mut T, name: &str, addr: &str) -> C {
    let c = t.conn_from(Some(addr));
    t.send(&c, json!({"t": "hello", "v": 1, "name": name, "pick": true, "lock": true}));
    let w = c.texts();
    assert_eq!(w[0]["t"], "welcome");
    assert_eq!(w[0]["lock"], true, "the relay keeps passwords: {w:?}");
    t.send(&c, json!({"t": "join", "room": "CasinoSystem"}));
    c.take();
    c
}

/// The same, choosing in Quick Match (its first list stays in the inbox).
fn waiting_locker(t: &mut T, name: &str, addr: &str) -> C {
    let c = locker_at(t, name, addr);
    t.quick_match(&c);
    c
}

fn games(c: &C) -> Value {
    last_games(&c.texts()).cloned().expect("a games message")
}

fn pick(t: &mut T, c: &C, game: u64) {
    t.send(c, json!({"t": "pick", "id": game}));
}

fn pick_pw(t: &mut T, c: &C, game: u64, pw: &str) {
    t.send(c, json!({"t": "pick", "id": game, "pw": pw}));
}

/// The refusals that came to a connection (lists that changed meanwhile left out).
fn refusals(c: &C) -> Vec<Value> {
    c.texts().into_iter().filter(|m| m["t"] == "pick_refused").collect()
}

fn refused(game: u64, code: &str, ms: u64) -> Vec<Value> {
    vec![json!({"t": "pick_refused", "id": game, "code": code, "ms": ms})]
}

/// What came to a connection, less the lobby chatter (who comes and goes).
fn answers(c: &C) -> Vec<Value> {
    c.texts().into_iter().filter(|m| m["t"] != "peer_joined" && m["t"] != "peer_left").collect()
}

fn start(t: &mut T, host: &C) {
    t.send(host, json!({"t": "start"}));
}

/// Into the hosted match it was sent to (MATCHED_UP): the room, then a seat (the host hears of it).
fn go_in(t: &mut T, c: &C, room: &str) {
    t.lock_ok(c);
    assert_eq!(matched_room(&c.msgs()).as_deref(), Some(room));
    t.send(c, json!({"t": "move", "room": room}));
    seat_take(t, c);
}

// ------------------------------------------------------------------ lists

/// Games that know passwords see a lock on the game (two more fields); older ones do not see it.
#[test]
fn a_game_with_a_password_is_listed_with_a_lock_and_hidden_from_older_games() {
    let mut t = T::new(Config::default());
    serve_pw(&mut t, "Ann", 2, "82.0.0.1", true, Some(PW));
    t.tick(1_000);
    serve_pw(&mut t, "Ben", 2, "82.0.0.2", true, None);
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    let g = games(&p);
    assert_eq!(g["seat"], 0);
    assert_eq!(g["games"], json!([[id(2), "Ben", 1, 0, 2, 0, 1, 0, 0], [id(1), "Ann", 1, 0, 2, 0, 1, 1, 0]]));
    let q = t.chooser_at("Quinn", "82.0.0.4");
    t.quick_match(&q);
    assert_eq!(games(&q)["games"], json!([[id(2), "Ben", 1, 0, 2, 0, 1]]), "7 fields, no game with a password");
}

/// An empty or null password is none; one the relay cannot keep is refused and nothing is offered.
#[test]
fn a_password_the_relay_cannot_keep_offers_nothing_and_an_empty_one_is_none() {
    let mut t = T::new(Config::default());
    let bad = [json!("A B CD"), json!("ABCDEFGHIJKLM"), json!("AB1"), json!("AB12C"), json!("123 45"), json!("HESLO\u{17d}"), json!(42), json!("ab-cd"), json!(true)];
    for (n, pw) in bad.into_iter().enumerate() {
        let h = t.conn_from(Some("82.0.0.1"));
        t.send(&h, json!({"t": "hello", "v": 1, "name": "RGHost"}));
        h.take();
        let room = format!("HOST_Ann_{}", n + 1);
        t.send(&h, json!({"t": "serve", "room": room, "players": 2, "name": "Ann", "hero": 1, "pw": pw}));
        assert_eq!(h.texts(), vec![json!({"t": "error", "op": "serve", "room": room, "code": "bad_pw"})], "{pw}");
    }
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    assert_eq!(games(&p)["games"], json!([]));
    serve_pw(&mut t, "Ben", 2, "82.0.0.2", true, Some(""));
    let h = t.conn_from(Some("82.0.0.5"));
    t.send(&h, json!({"t": "hello", "v": 1, "name": "RGHost"}));
    t.send(&h, json!({"t": "serve", "room": "HOST_Cid_1", "players": 2, "name": "Cid", "hero": 1, "approve": true, "pw": null}));
    let g = games(&p);
    assert_eq!(g["games"], json!([[id(2), "Cid", 1, 0, 2, 0, 1, 0, 0], [id(1), "Ben", 1, 0, 2, 0, 1, 0, 0]]));
    pick(&mut t, &p, id(1));
    assert_eq!(g["seat"], 0);
    assert_eq!(games(&p)["seat"], id(1), "no password: seated");
}

// ------------------------------------------------------------------ picks

/// No password, an empty one, a wrong one, one of another type: refused (the list stays); the
/// right one in any case seats the player.
#[test]
fn only_the_right_password_seats_a_player_and_a_refusal_keeps_the_list() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 2, "82.0.0.1", true, Some(PW));
    ann.take();
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    p.take();
    pick(&mut t, &p, id(1));
    assert_eq!(p.texts(), refused(id(1), "password", 0));
    t.tick(500);
    pick_pw(&mut t, &p, id(1), "");
    assert_eq!(p.texts(), refused(id(1), "password", 0));
    t.tick(500);
    pick_pw(&mut t, &p, id(1), "RG42KY");
    assert_eq!(p.texts(), refused(id(1), "password", 0));
    t.tick(500);
    t.send(&p, json!({"t": "pick", "id": id(1), "pw": 42}));
    assert_eq!(p.texts(), refused(id(1), "password", 0));
    t.tick(500);
    pick_pw(&mut t, &p, id(1), &"RG42KX".repeat(1000));
    assert_eq!(p.texts(), refused(id(1), "password", 0));
    t.tick(2_000);
    pick_pw(&mut t, &p, id(1), "Rg42K");
    assert_eq!(p.texts(), refused(id(1), "password", 0));
    assert!(ann.texts().is_empty(), "no one seated");
    t.tick(2_000);
    pick_pw(&mut t, &p, id(1), "rg42kx");
    assert_eq!(seats(&ann.texts()), Some(vec!["Pia"]));
    let g = games(&p);
    assert_eq!(g["seat"], id(1));
    assert_eq!(g["games"], json!([[id(1), "Ann", 1, 1, 2, 0, 1, 1, 0]]));
}

/// An older game that guesses the list id of a game with a password is not seated (and hears of
/// no password: it would not know the message).
#[test]
fn an_older_game_cannot_pick_a_game_with_a_password() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 2, "82.0.0.1", true, Some(PW));
    ann.take();
    let q = t.chooser_at("Quinn", "82.0.0.4");
    t.quick_match(&q);
    q.take();
    pick(&mut t, &q, id(1));
    t.tick(500);
    pick_pw(&mut t, &q, id(1), PW);
    let texts = q.texts();
    assert!(texts.iter().all(|m| m["t"] == "games" && m["games"] == json!([]) && m["seat"] == 0), "{texts:?}");
    assert!(ann.texts().is_empty());
}

// ------------------------------------------------------------------ never seated by itself

/// At home, an older game (seated by the casino), an older chooser and a new one: none is seated
/// in a game with a password; the older game goes to a game without one.
#[test]
fn a_game_with_a_password_seats_no_one_by_itself() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 3, "82.0.0.1", false, Some(PW)); // starts when full
    ann.take();
    let o = t.player_at("Olga", "82.0.0.1");
    t.quick_match(&o);
    let q = t.chooser_at("Quinn", "82.0.0.1");
    t.quick_match(&q);
    let p = waiting_locker(&mut t, "Pia", "82.0.0.1");
    assert!(ann.texts().is_empty(), "no one seated");
    assert!(!got_lock(&o.msgs()));
    assert_eq!(games(&q)["games"], json!([]));
    let g = games(&p);
    assert_eq!(g["seat"], 0);
    assert_eq!(g["games"], json!([[id(1), "Ann", 1, 0, 3, 1, 0, 1, 0]]));
    serve_pw(&mut t, "Ben", 1, "82.0.0.9", false, None);
    assert!(got_lock(&o.msgs()), "the older game goes to a game without a password");
}

/// On a LAN relay every game is at home: still not seated without the password.
#[test]
fn on_a_lan_relay_a_game_with_a_password_seats_no_one_by_itself() {
    let mut t = T::new(Config { lan_home: true, ..Config::default() });
    let ann = serve_pw(&mut t, "Ann", 2, "127.0.0.1", true, Some(PW)); // the relay runs in Ann's game
    ann.take();
    let o = t.player_at("Olga", "192.168.1.20");
    t.quick_match(&o);
    let p = waiting_locker(&mut t, "Pia", "192.168.1.21");
    assert!(ann.texts().is_empty());
    assert!(!got_lock(&o.msgs()));
    let g = games(&p);
    assert_eq!(g["seat"], 0);
    assert_eq!(g["games"], json!([[id(1), "Ann", 1, 0, 2, 1, 1, 1, 0]]));
    pick_pw(&mut t, &p, id(1), PW);
    assert_eq!(seats(&ann.texts()), Some(vec!["Pia"]));
}

// ------------------------------------------------------------------ guessing

/// Wrong passwords: a few at once (picks themselves: 4 at once, then one per 500 ms), then one
/// per 2 s; while it is too soon even the right one is refused (`slow`, with the time to wait).
#[test]
fn wrong_passwords_slow_a_connection_down() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 2, "82.0.0.1", true, Some(PW));
    ann.take();
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    p.take();
    for n in 0..6 {
        pick_pw(&mut t, &p, id(1), "NOPE");
        assert_eq!(p.texts(), refused(id(1), "password", 0), "try {n}");
        t.tick(500);
    }
    pick_pw(&mut t, &p, id(1), "NOPE");
    assert_eq!(p.texts(), refused(id(1), "slow", 1_000));
    t.tick(500);
    pick_pw(&mut t, &p, id(1), PW);
    assert_eq!(p.texts(), refused(id(1), "slow", 500), "the right one too");
    assert!(ann.texts().is_empty());
    t.tick(500);
    pick_pw(&mut t, &p, id(1), PW);
    assert_eq!(seats(&ann.texts()), Some(vec!["Pia"]));
}

/// A new connection does not start afresh: ten wrong passwords from one network at once, then one
/// per 5 s from all of it (an IPv4 address; another network is not slowed down).
#[test]
fn wrong_passwords_slow_a_network_down_across_connections() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 2, "82.0.0.1", true, Some(PW));
    ann.take();
    let a = waiting_locker(&mut t, "Ada", "82.0.0.9");
    let b = waiting_locker(&mut t, "Bea", "82.0.0.9");
    let c = waiting_locker(&mut t, "Cy", "82.0.0.9");
    let d = waiting_locker(&mut t, "Dot", "82.0.0.10");
    for x in [&a, &b, &c, &d] {
        x.take();
    }
    for x in [&a, &a, &a, &a, &b, &b, &b, &b, &c, &c] {
        pick_pw(&mut t, x, id(1), "NOPE");
        assert_eq!(x.texts(), refused(id(1), "password", 0));
    }
    pick_pw(&mut t, &c, id(1), "NOPE");
    assert_eq!(c.texts(), refused(id(1), "slow", 5_000), "the 11th from the network");
    t.disconnect(&c);
    let e = waiting_locker(&mut t, "Eve", "82.0.0.9");
    e.take();
    d.take();
    pick_pw(&mut t, &e, id(1), PW);
    assert_eq!(e.texts(), refused(id(1), "slow", 5_000), "a new connection");
    pick_pw(&mut t, &d, id(1), "NOPE");
    assert_eq!(d.texts(), refused(id(1), "password", 0), "another network");
    assert!(ann.texts().is_empty());
    t.tick(5_000);
    pick_pw(&mut t, &e, id(1), PW);
    assert_eq!(seats(&ann.texts()), Some(vec!["Eve"]));
}

/// Wrong passwords for one game from many networks: thirty at once, then one per 2 s for the game
/// (from anyone); while it is too soon even the right one is refused. A network's first three
/// wrong ones are not held back (they count all the same): the others guessing do not keep out a
/// player who has not guessed wrong, nor one who mistyped twice. Another game is not slowed.
#[test]
fn wrong_passwords_slow_a_game_down_from_any_network() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 3, "82.0.0.1", true, Some(PW));
    t.tick(1_000);
    let ben = serve_pw(&mut t, "Ben", 2, "82.0.0.2", true, Some("BENPWD"));
    let guessers: Vec<C> = (0..10).map(|n| waiting_locker(&mut t, &format!("G{n}"), &format!("83.0.0.{n}"))).collect();
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    let r = waiting_locker(&mut t, "Rex", "82.0.0.4");
    let q = waiting_locker(&mut t, "Quo", "82.0.0.5");
    for x in guessers.iter().chain([&p, &r, &q, &ann, &ben]) {
        x.take();
    }
    for g in &guessers {
        for _ in 0..3 {
            pick_pw(&mut t, g, id(1), "NOPE");
            assert_eq!(g.texts(), refused(id(1), "password", 0));
        }
    }
    pick_pw(&mut t, &guessers[0], id(1), "NOPE");
    assert_eq!(guessers[0].texts(), refused(id(1), "slow", 2_000), "the 31st for the game");
    pick_pw(&mut t, &guessers[1], id(1), PW);
    assert_eq!(guessers[1].texts(), refused(id(1), "slow", 2_000), "even the right one, from a network that guessed wrong");
    pick_pw(&mut t, &r, id(1), PW);
    assert_eq!(seats(&ann.texts()), Some(vec!["Rex"]), "a network that has not guessed wrong is heard");
    for _ in 0..2 {
        pick_pw(&mut t, &p, id(1), "NOPE");
        assert_eq!(refusals(&p), refused(id(1), "password", 0));
    }
    pick_pw(&mut t, &p, id(1), PW);
    assert_eq!(seats(&ann.texts()), Some(vec!["Rex", "Pia"]), "nor one that mistyped twice");
    for _ in 0..3 {
        pick_pw(&mut t, &q, id(1), "NOPE");
        assert_eq!(refusals(&q), refused(id(1), "password", 0));
    }
    // the five heard while the game's limit held the others back counted for it (2 s each)
    pick_pw(&mut t, &q, id(1), PW);
    assert_eq!(refusals(&q), refused(id(1), "slow", 12_000), "a third wrong one: held back like the others");
    assert!(ann.texts().is_empty());
    pick_pw(&mut t, &guessers[2], id(2), "BENPWD");
    assert_eq!(seats(&ben.texts()), Some(vec!["G2"]), "another game is not slowed down");
    t.tick(12_000);
    pick_pw(&mut t, &q, id(1), PW);
    assert_eq!(seats(&ann.texts()), Some(vec!["Rex", "Pia", "Quo"]));
    pick_pw(&mut t, &guessers[3], id(1), "NOPE");
    assert_eq!(refusals(&guessers[3]), refused(id(1), "password", 0), "one per 2 s");
    pick_pw(&mut t, &guessers[4], id(1), "NOPE");
    assert_eq!(refusals(&guessers[4]), refused(id(1), "slow", 2_000));
}

/// Networks that keep guessing cannot keep out a player who gives the right password (three of
/// them, a wrong guess every 100 ms each): the player's network has not guessed wrong. What they
/// get heard stays within the game's limit and their first three each.
#[test]
fn guessing_networks_cannot_keep_a_player_out() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 1, "82.0.0.1", true, Some(PW));
    let att: Vec<C> = (0..3).map(|n| locker_at(&mut t, &format!("A{n}"), &format!("91.0.0.{n}"))).collect();
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    p.take();
    ann.take();
    let mut heard = 0;
    for step in 0..600 {
        for a in &att {
            pick_pw(&mut t, a, id(1), "NOPE12");
            heard += refusals(a).iter().filter(|r| r["code"] == "password").count();
        }
        if step % 50 == 0 {
            t.send(&ann, json!({"t": "ping"}));
            t.send(&p, json!({"t": "ping"}));
        }
        t.tick(100);
    }
    assert!(heard <= 3 * 3 + 30 + 60_000 / 2_000, "{heard} heard in 60 s");
    assert!(ann.texts().iter().all(|m| m["t"] != "seats"));
    pick_pw(&mut t, &p, id(1), PW);
    assert_eq!(seats(&ann.texts()), Some(vec!["Pia"]));
}

/// IPv6: a /48 is one network (one home or server is commonly given one), so its /64s share the
/// wrong passwords; another /48 is not slowed down.
#[test]
fn wrong_passwords_count_for_an_ipv6_48() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 2, "82.0.0.1", true, Some(PW));
    ann.take();
    let xs: Vec<C> = (0..3).map(|n| waiting_locker(&mut t, &format!("X{n}"), &format!("2001:db8:7:{n}::1"))).collect();
    let y = waiting_locker(&mut t, "Yan", "2001:db8:8::1");
    for x in xs.iter().chain([&y]) {
        x.take();
    }
    for i in [0, 0, 0, 0, 1, 1, 1, 1, 2, 2] {
        pick_pw(&mut t, &xs[i], id(1), "NOPE");
        assert_eq!(xs[i].texts(), refused(id(1), "password", 0));
    }
    pick_pw(&mut t, &xs[2], id(1), PW);
    assert_eq!(xs[2].texts(), refused(id(1), "slow", 5_000), "the 11th from the /48");
    pick_pw(&mut t, &y, id(1), "NOPE");
    assert_eq!(y.texts(), refused(id(1), "password", 0), "another /48");
    assert!(ann.texts().is_empty());
}

/// A running match's list id is no one's to ask for but its dropped players': a pick for it, right
/// or wrong, is answered like one for a game that is gone (no refusal says a guess was wrong).
#[test]
fn a_running_match_answers_no_guesses() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 1, "82.0.0.1", true, Some(PW));
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    pick_pw(&mut t, &p, id(1), PW);
    start(&mut t, &ann);
    go_in(&mut t, &p, "HOST_Ann_1");
    let r = waiting_locker(&mut t, "Rex", "82.0.0.4");
    r.take();
    for pw in ["NOPE", PW] {
        pick_pw(&mut t, &r, id(1), pw);
        let (texts, m) = r.split();
        assert!(texts.iter().all(|x| x["t"] == "games"), "{texts:?}");
        assert!(!got_lock(&m));
        t.tick(500);
    }
}

// ------------------------------------------------------------------ the room's name

/// What a room op by name gets that does not enter: the answer for a room that is not there.
fn not_found(op: &str, room: &str) -> Vec<Value> {
    vec![json!({"t": "error", "op": op, "room": room, "code": "not_found"})]
}

/// Only the players the casino sent in (after the password) enter the room: not a stranger who
/// knows its name, not someone under a dropped player's name; its room is not in `rooms`. They get
/// what a room that is not there gets, waiting or running: the name cannot be tried out.
#[test]
fn a_room_with_a_password_is_entered_only_by_the_players_sent_there() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 1, "82.0.0.1", true, Some(PW));
    let s = t.player_at("Sam", "82.0.0.7");
    for op in ["join", "move", "create"] {
        for room in ["HOST_Ann_1", "HOST_Ann_2"] {
            t.send(&s, json!({"t": op, "room": room}));
            assert_eq!(s.texts(), not_found(op, room), "{op} {room}");
        }
    }
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    pick_pw(&mut t, &p, id(1), PW);
    start(&mut t, &ann);
    go_in(&mut t, &p, "HOST_Ann_1");
    assert!(ann.texts().contains(&json!({"t": "player_joined", "pid": 1, "name": "Pia"})));
    t.send(&p, json!({"t": "rooms"}));
    let r: Vec<Value> = p.texts().into_iter().filter(|m| m["t"] == "rooms").collect();
    assert_eq!(r.len(), 1);
    assert!(!r[0].to_string().to_lowercase().contains("host_ann_1"), "{r:?}");
    for op in ["join", "move", "create"] {
        t.send(&s, json!({"t": op, "room": "host_ann_1"}));
        assert_eq!(answers(&s), not_found(op, "host_ann_1"), "{op}, running");
    }
    t.send(&p, json!({"t": "move", "room": "HOST_Ann_1"}));
    assert!(p.texts().iter().any(|m| m["t"] == "joined"), "already inside");
    t.disconnect(&p); // Pia's game crashes
    let p2 = t.player_at("Pia", "82.0.0.3");
    t.send(&p2, json!({"t": "move", "room": "HOST_Ann_1"}));
    assert_eq!(answers(&p2), not_found("move", "HOST_Ann_1"));
}

/// No one makes a hosted game's room (`HOST_…`, or one a game server serves) by its name: only
/// the players the casino sends there do. After a relay restart a stranger who knew a match's name
/// would otherwise sit in its room when the host's game serves it again, and hear the players who
/// gave its password. A room players made by another name is not a game's: no game serves it.
#[test]
fn no_one_makes_a_hosted_games_room_by_its_name() {
    let mut t = T::new(Config::default());
    let s = t.player_at("Sam", "90.0.0.1");
    for op in ["create", "move", "join"] {
        for room in ["HOST_Ann_123456", "host_ann_123456"] {
            t.send(&s, json!({"t": op, "room": room}));
            assert_eq!(answers(&s), not_found(op, room), "{op} {room}");
        }
    }
    // the relay restarted: the host's game serves its running match again
    let h = t.conn_from(Some("82.0.0.1"));
    t.send(&h, json!({"t": "hello", "v": 1, "name": "RGHost"}));
    h.take();
    let serve = json!({"t": "serve", "room": "HOST_Ann_123456", "key": "0123456789abcdef", "running": true, "held": ["Pia"], "pw": PW});
    t.send(&h, serve);
    assert_eq!(h.texts(), vec![json!({"t": "serving", "room": "HOST_Ann_123456"})]);
    t.send(&s, json!({"t": "create", "room": "HOST_Ann_123456"}));
    assert_eq!(answers(&s), not_found("create", "HOST_Ann_123456"));
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    pick_pw(&mut t, &p, id(1), PW);
    go_in(&mut t, &p, "HOST_Ann_123456");
    assert!(h.texts().contains(&json!({"t": "player_joined", "pid": 1, "name": "Pia"})));
    t.bin(&p, &[0x16, 0x00, 0x02, 0xaa, 0xbb]);
    let heard = s.take().into_iter().filter(|o| !matches!(o, Out::Text(m) if m.contains("\"t\":\"peer_"))).count();
    assert_eq!(heard, 0, "the stranger hears nothing of the match (only the lobby's comings and goings)");
    // an open game's room: the same before the casino sends anyone there
    serve_pw(&mut t, "Ben", 1, "82.0.0.2", true, None);
    t.send(&s, json!({"t": "move", "room": "HOST_Ben_1"}));
    assert_eq!(answers(&s), not_found("move", "HOST_Ben_1"));
    // a room by another name is made as before, and no game serves it
    t.send(&s, json!({"t": "create", "room": "Room1"}));
    assert!(answers(&s).contains(&json!({"t": "joined", "op": "create", "room": "Room1", "members": ["Sam"]})));
    let x = t.conn_from(Some("90.0.0.2"));
    t.send(&x, json!({"t": "hello", "v": 1, "name": "RGHost"}));
    x.take();
    t.send(&x, json!({"t": "serve", "room": "Room1", "players": 1, "name": "Xia", "hero": 1}));
    assert_eq!(x.texts(), vec![json!({"t": "error", "op": "serve", "room": "Room1", "code": "taken"})]);
}

// ------------------------------------------------------------------ the way back

/// A dropped player's seat is held, but Quick Match does not send someone under their name back:
/// a game that knows passwords lists the way back (`way back` 1), picked with the password.
#[test]
fn a_dropped_player_goes_back_into_a_match_with_a_password_only_with_it() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 1, "82.0.0.1", true, Some(PW));
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    pick_pw(&mut t, &p, id(1), PW);
    start(&mut t, &ann);
    go_in(&mut t, &p, "HOST_Ann_1");
    ann.take();
    t.disconnect(&p);
    assert_eq!(ann.texts(), vec![json!({"t": "player_left", "pid": 1, "lost": 1})]);
    let o = t.player_at("Pia", "82.0.0.3"); // an older game under her name
    t.quick_match(&o);
    assert!(!got_lock(&o.msgs()), "not straight back");
    t.disconnect(&o);
    let p2 = waiting_locker(&mut t, "Pia", "82.0.0.3");
    let (texts, m) = p2.split();
    assert!(!got_lock(&m), "not straight back");
    assert_eq!(last_games(&texts).unwrap()["games"], json!([[id(1), "Ann", 1, 1, 1, 0, 0, 1, 1]]));
    pick(&mut t, &p2, id(1));
    assert_eq!(p2.texts(), refused(id(1), "password", 0));
    t.tick(500);
    pick_pw(&mut t, &p2, id(1), "RG42KY");
    assert_eq!(p2.texts(), refused(id(1), "password", 0));
    t.tick(500);
    pick_pw(&mut t, &p2, id(1), "rG42kX");
    go_in(&mut t, &p2, "HOST_Ann_1");
    assert!(ann.texts().contains(&json!({"t": "player_joined", "pid": 2, "name": "Pia"})));
}

/// Someone else (another name) cannot take a dropped player's way back, password or not.
#[test]
fn the_way_back_is_only_the_dropped_players() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 1, "82.0.0.1", true, Some(PW));
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    pick_pw(&mut t, &p, id(1), PW);
    start(&mut t, &ann);
    go_in(&mut t, &p, "HOST_Ann_1");
    t.disconnect(&p);
    let r = waiting_locker(&mut t, "Rex", "82.0.0.3");
    assert_eq!(games(&r)["games"], json!([]));
    pick_pw(&mut t, &r, id(1), PW);
    let (texts, m) = r.split();
    assert!(!got_lock(&m));
    assert!(texts.iter().all(|x| x["t"] == "games"), "{texts:?}");
}

/// A running match the relay did not know (it restarted) keeps its password: its held seats are
/// a way back with it only.
#[test]
fn a_running_match_the_relay_adopts_keeps_its_password() {
    let mut t = T::new(Config::default());
    let h = t.conn_from(Some("82.0.0.1"));
    t.send(&h, json!({"t": "hello", "v": 1, "name": "RGHost"}));
    h.take();
    let serve = json!({"t": "serve", "room": "HOST_Ann_1", "key": "0123456789abcdef", "running": true, "held": ["Pia"], "pw": PW});
    t.send(&h, serve);
    assert_eq!(h.texts(), vec![json!({"t": "serving", "room": "HOST_Ann_1"})]);
    let o = t.player_at("Pia", "82.0.0.3");
    t.quick_match(&o);
    assert!(!got_lock(&o.msgs()), "not straight back");
    t.disconnect(&o);
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    assert_eq!(games(&p)["games"], json!([[id(1), "Ann", -1, 1, 1, 0, 0, 1, 1]]));
    pick_pw(&mut t, &p, id(1), PW);
    go_in(&mut t, &p, "HOST_Ann_1");
    assert!(h.texts().contains(&json!({"t": "player_joined", "pid": 1, "name": "Pia"})));
}

/// The host offers its game again (another password): the old one no longer seats anyone.
#[test]
fn a_game_offered_again_asks_for_its_new_password() {
    let mut t = T::new(Config::default());
    let ann = serve_pw(&mut t, "Ann", 2, "82.0.0.1", true, Some(PW));
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    pick_pw(&mut t, &p, id(1), PW);
    assert_eq!(seats(&ann.texts()), Some(vec!["Pia"]));
    t.send(&ann, json!({"t": "unserve"}));
    p.take();
    t.send(&ann, json!({"t": "serve", "room": "HOST_Ann_1", "players": 2, "name": "Ann", "hero": 1, "approve": true, "pw": "NEW123"}));
    let g = games(&p);
    assert_eq!(g["seat"], 0);
    assert_eq!(g["games"], json!([[id(2), "Ann", 1, 0, 2, 0, 1, 1, 0]]));
    t.tick(500);
    pick_pw(&mut t, &p, id(2), PW);
    assert_eq!(p.texts(), refused(id(2), "password", 0));
    t.tick(500);
    pick_pw(&mut t, &p, id(2), "new123");
    assert_eq!(seats(&ann.texts()), Some(vec!["Pia"]));
}

// ------------------------------------------------------------------ secrecy

/// The password is in no message to anyone (host, players, older games, `rooms`, `status`) and in
/// no log line, also with `--log-packets`; nor are wrong guesses.
#[test]
fn the_password_reaches_no_one_and_no_log() {
    let log = Rc::new(RefCell::new(Vec::<String>::new()));
    let l2 = log.clone();
    let cfg = Config { log_packets: true, ..Config::default() };
    let mut t = T { relay: Relay::new(cfg, Box::new(move |s| l2.borrow_mut().push(s.to_string()))), now: 1_000_000 };
    let mut seen = String::new();
    let mut keep = |cs: &[&C]| {
        for c in cs {
            for o in c.take() {
                match o {
                    Out::Text(s) => seen.push_str(&s),
                    Out::Binary(b) => seen.push_str(&String::from_utf8_lossy(&b)),
                    Out::Close(_, why) => seen.push_str(why),
                }
            }
        }
    };
    let ann = serve_pw(&mut t, "Ann", 2, "82.0.0.1", true, Some("Secret42"));
    let p = waiting_locker(&mut t, "Pia", "82.0.0.3");
    let r = waiting_locker(&mut t, "Rex", "82.0.0.4");
    let q = t.chooser_at("Quinn", "82.0.0.5");
    t.quick_match(&q);
    let o = t.player_at("Olga", "82.0.0.1");
    t.quick_match(&o);
    keep(&[&ann, &p, &r, &q, &o]);
    pick_pw(&mut t, &p, id(1), "Wrong77");
    t.tick(500);
    pick_pw(&mut t, &p, id(1), "secret42");
    pick_pw(&mut t, &r, id(1), "SECRET42");
    keep(&[&ann, &p, &r, &q, &o]);
    start(&mut t, &ann);
    for c in [&p, &r] {
        t.lock_ok(c);
        t.send(c, json!({"t": "move", "room": "HOST_Ann_1"}));
        seat_take(&mut t, c);
    }
    t.send(&o, json!({"t": "move", "room": "HOST_Ann_1"}));
    t.send(&q, json!({"t": "rooms"}));
    t.bin(&ann, &frame(CH_TABLE, &Writer::new().u8(RESPONSE).u8(13).u32(7).done()));
    t.disconnect(&r);
    keep(&[&ann, &p, &r, &q, &o]);
    seen.push_str(&t.relay.status().to_string());
    let seen = seen.to_uppercase();
    assert!(seen.contains("PLAYER_JOINED") && seen.contains("NOT_FOUND"), "the flow ran");
    assert!(!seen.contains("SECRET42") && !seen.contains("WRONG77"), "{seen}");
    let logs = log.borrow().join("\n");
    assert!(logs.contains("with a password") && logs.contains("wrong password"), "{logs}");
    let logs = logs.to_uppercase();
    assert!(!logs.contains("SECRET42") && !logs.contains("WRONG77"), "{logs}");
}

// ------------------------------------------------------------------ a randomized run

/// Small xorshift64 PRNG (as in edge_fuzz.rs): deterministic, no dependencies.
struct Rng(u64);

impl Rng {
    fn new(seed: u64) -> Self {
        Rng((seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) ^ 0x2545_f491_4f6c_dd1d) | 1)
    }
    fn next(&mut self) -> u64 {
        let mut x = self.0;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        self.0 = x;
        x
    }
    fn below(&mut self, n: usize) -> usize {
        (self.next() % n as u64) as usize
    }
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum Kind {
    /// knows passwords (`pick` and `lock`)
    Locker,
    /// chooses a game, knows no passwords (`pick`)
    Chooser,
    /// seated by the relay (neither)
    Older,
}

struct Player {
    c: C,
    name: String,
    kind: Kind,
    addr: &'static str,
    online: bool,
    lock: bool,
    matched: Option<String>,
}

struct Host {
    c: C,
    nick: &'static str,
    addr: &'static str,
    players: u32,
    n: u32,
    room: String,
    pws: &'static [&'static str],
    started: bool,
}

/// Addresses: Ann's network, others, an IPv6 /48 shared with Ben (two /64s), an IPv4-mapped one.
const ADDRS: [&str; 8] = ["82.0.0.1", "82.0.0.7", "82.0.0.8", "82.0.0.2", "2001:db8:1:2::5", "2001:db8:1:2::6", "2001:db8:1:3::7", "::ffff:82.0.0.7"];
const WRONG: [&str; 4] = ["Wrong77", "Secret43", "Hidden8X", "Zz0Zz0"];
const ANN_PWS: [&str; 3] = ["Secret42", "Qz9Kx7", "Lock5Door"];
const BEN_PWS: [&str; 2] = ["Hidden7", "Pz4Pz4"];

/// The network wrong passwords count for (as the relay's pw_network).
fn network(addr: &str) -> String {
    if addr.starts_with("2001:db8:1:") {
        "2001:db8:1::/48".into()
    } else {
        addr.trim_start_matches("::ffff:").into()
    }
}

/// Everything a connection got since the last look: its texts, its casino messages, and all of
/// it in capitals (to look for a password in).
fn drain(c: &C) -> (Vec<Value>, Vec<Msg>, String) {
    let all = c.take();
    let mut raw = String::new();
    for o in &all {
        match o {
            Out::Text(s) => raw.push_str(s),
            Out::Binary(b) => raw.push_str(&String::from_utf8_lossy(b)),
            Out::Close(_, why) => raw.push_str(why),
        }
        raw.push('\n');
    }
    c.inbox.borrow_mut().extend(all);
    let (texts, msgs) = c.split();
    (texts, msgs, raw.to_uppercase())
}

#[derive(Default)]
struct Seen {
    seated: u64,
    wrong: u64,
    slow: u64,
    hidden: u64,
}

struct World {
    t: T,
    r: Rng,
    seed: u64,
    step: usize,
    log: Rc<RefCell<Vec<String>>>,
    logged: usize,
    hosts: Vec<Host>,
    players: Vec<Player>,
    /// room -> its password (capitals); rooms without one are not here
    room_pw: HashMap<String, String>,
    /// room -> the connections that gave its password (and were not refused)
    admitted: HashMap<String, HashSet<u64>>,
    /// list id -> the room it offered (learned from the lists)
    ids: HashMap<u64, String>,
    /// a connection, a network or a game -> (its first wrong password, how many)
    tries: HashMap<String, (u64, u64)>,
    /// a game -> the networks that guessed it wrong (each one's first three are not held back)
    guessed: HashMap<String, HashSet<String>>,
    trace: Vec<String>,
    next: usize,
}

impl World {
    fn new(seed: u64) -> Self {
        let log = Rc::new(RefCell::new(Vec::<String>::new()));
        let l2 = log.clone();
        let cfg = Config { log_packets: seed % 2 == 1, lan_home: seed.is_multiple_of(3), ..Config::default() };
        let t = T { relay: Relay::new(cfg, Box::new(move |s| l2.borrow_mut().push(s.to_string()))), now: 1_000_000 };
        let mut w = World {
            t,
            r: Rng::new(seed),
            seed,
            step: 0,
            log,
            logged: 0,
            hosts: Vec::new(),
            players: Vec::new(),
            room_pw: HashMap::new(),
            admitted: HashMap::new(),
            ids: HashMap::new(),
            tries: HashMap::new(),
            guessed: HashMap::new(),
            trace: Vec::new(),
            next: 0,
        };
        let setup: [(&'static str, &'static str, &'static [&'static str]); 3] =
            [("Ann", "82.0.0.1", &ANN_PWS), ("Ben", "2001:db8:1:2::9", &BEN_PWS), ("Cid", "82.0.0.9", &[])];
        for (nick, addr, pws) in setup {
            let players = 1 + w.r.below(3) as u32;
            let pw = pws.first().copied();
            let c = serve_pw(&mut w.t, nick, players, addr, true, pw);
            let room = format!("HOST_{nick}_1");
            if let Some(pw) = pw {
                w.room_pw.insert(room.clone(), pw.to_ascii_uppercase());
            }
            w.hosts.push(Host { c, nick, addr, players, n: 1, room, pws, started: false });
        }
        w
    }

    fn fail(&self, what: String) -> ! {
        panic!("seed {} step {}: {what}\nlast steps:\n{}", self.seed, self.step, self.trace.join("\n"));
    }

    fn note(&mut self, s: String) {
        self.trace.push(s);
        if self.trace.len() > 30 {
            self.trace.remove(0);
        }
    }

    fn online(&mut self) -> Option<usize> {
        let on: Vec<usize> = (0..self.players.len()).filter(|&i| self.players[i].online).collect();
        (!on.is_empty()).then(|| on[self.r.below(on.len())])
    }

    fn hello(&mut self, name: &str, kind: Kind, addr: &'static str) {
        let c = self.t.conn_from(Some(addr));
        let mut m = json!({"t": "hello", "v": 1, "name": name});
        if kind != Kind::Older {
            m["pick"] = json!(true);
        }
        if kind == Kind::Locker {
            m["lock"] = json!(true);
        }
        self.t.send(&c, m);
        self.t.send(&c, json!({"t": "join", "room": "CasinoSystem"}));
        self.note(format!("{name} ({kind:?}, {addr}) connects as c{}", c.id));
        self.players.push(Player { c, name: name.into(), kind, addr, online: true, lock: false, matched: None });
    }

    fn kind(&mut self) -> Kind {
        [Kind::Locker, Kind::Locker, Kind::Chooser, Kind::Older][self.r.below(4)]
    }

    /// One random step, then what everyone got is checked.
    fn step(&mut self, seen: &mut Seen) {
        let mut picked: Option<(usize, u64, Option<String>, bool)> = None;
        let a = self.r.below(100);
        match a {
            0..=7 if self.players.len() < 14 => {
                let name = format!("P{}", self.next);
                self.next += 1;
                let (kind, addr) = (self.kind(), ADDRS[self.r.below(ADDRS.len())]);
                self.hello(&name, kind, addr);
            }
            0..=17 => {
                if let Some(i) = self.online() {
                    self.note(format!("{} quick match", self.players[i].name));
                    let c = self.players[i].c.clone();
                    self.t.quick_match(&c);
                }
            }
            18..=21 => {
                if let Some(i) = self.online() {
                    self.note(format!("{} cancels", self.players[i].name));
                    let c = self.players[i].c.clone();
                    self.t.cancel(&c);
                }
            }
            22..=44 => {
                if let Some(i) = self.online() {
                    let mut known: Vec<u64> = self.ids.keys().copied().collect();
                    known.sort_unstable();
                    let game = if !known.is_empty() && self.r.below(3) > 0 {
                        known[self.r.below(known.len())]
                    } else {
                        id(1 + self.r.below(8) as u64)
                    };
                    let right = self.ids.get(&game).and_then(|r| self.room_pw.get(r)).cloned();
                    let (pw, is_right) = match self.r.below(10) {
                        0 => (None, false),
                        1 => (Some(json!("")), false),
                        2 => (Some(json!(42)), false),
                        3 => (Some(Value::Null), false),
                        4..=6 if right.is_some() => {
                            let mixed: String = right
                                .unwrap()
                                .chars()
                                .map(|ch| if self.r.below(2) == 0 { ch.to_ascii_lowercase() } else { ch })
                                .collect();
                            (Some(json!(mixed)), true)
                        }
                        _ => (Some(json!(WRONG[self.r.below(WRONG.len())])), false),
                    };
                    let mut m = json!({"t": "pick", "id": game});
                    if let Some(pw) = &pw {
                        m["pw"] = pw.clone();
                    }
                    self.note(format!("{} picks {game} with {:?}", self.players[i].name, pw));
                    let c = self.players[i].c.clone();
                    self.t.send(&c, m);
                    let given = pw.as_ref().and_then(|p| p.as_str()).filter(|s| !s.is_empty()).map(String::from);
                    picked = Some((i, game, given, is_right));
                }
            }
            45..=46 => {
                // a guessing spree: wrong passwords as fast as picks may come (the rate limits)
                let mut locked: Vec<u64> = self.ids.iter().filter(|(_, r)| self.room_pw.contains_key(*r)).map(|(&g, _)| g).collect();
                locked.sort_unstable();
                let lockers: Vec<usize> = (0..self.players.len()).filter(|&i| self.players[i].online && self.players[i].kind == Kind::Locker).collect();
                if !locked.is_empty() && !lockers.is_empty() {
                    let (i, game) = (lockers[self.r.below(lockers.len())], locked[self.r.below(locked.len())]);
                    let c = self.players[i].c.clone();
                    for _ in 0..8 {
                        let pw = WRONG[self.r.below(WRONG.len())];
                        self.note(format!("{} guesses {pw} for {game}", self.players[i].name));
                        self.t.send(&c, json!({"t": "pick", "id": game, "pw": pw}));
                        self.look(Some((i, game, Some(pw.to_string()), false)), seen);
                        self.t.tick(500);
                    }
                }
            }
            47..=58 => {
                for p in self.players.iter().filter(|p| p.online) {
                    self.t.send(&p.c, json!({"t": "ping"}));
                }
                for h in &self.hosts {
                    self.t.send(&h.c, json!({"t": "ping"}));
                }
                let ms = [100, 300, 500, 1_000, 2_000, 5_000, 12_000][self.r.below(7)];
                self.note(format!("{ms} ms pass"));
                self.t.tick(ms);
            }
            59..=64 => {
                if let Some(i) = self.online() {
                    let mut rooms: Vec<String> = self.hosts.iter().map(|h| h.room.clone()).collect();
                    rooms.extend(self.room_pw.keys().cloned());
                    rooms.sort();
                    let room = rooms[self.r.below(rooms.len())].clone();
                    let op = ["join", "move", "create"][self.r.below(3)];
                    self.note(format!("{} {op} {room}", self.players[i].name));
                    let c = self.players[i].c.clone();
                    self.t.send(&c, json!({"t": op, "room": room}));
                }
            }
            65..=74 => {
                let waiting: Vec<usize> = (0..self.players.len()).filter(|&i| self.players[i].online && self.players[i].lock).collect();
                if !waiting.is_empty() {
                    let i = waiting[self.r.below(waiting.len())];
                    self.note(format!("{} takes the lock", self.players[i].name));
                    self.players[i].lock = false;
                    let c = self.players[i].c.clone();
                    self.t.lock_ok(&c);
                }
            }
            75..=81 => {
                let sent: Vec<usize> = (0..self.players.len()).filter(|&i| self.players[i].online && self.players[i].matched.is_some()).collect();
                if !sent.is_empty() {
                    let i = sent[self.r.below(sent.len())];
                    let room = self.players[i].matched.take().unwrap();
                    self.note(format!("{} goes into {room}", self.players[i].name));
                    let c = self.players[i].c.clone();
                    self.t.send(&c, json!({"t": "move", "room": room}));
                    seat_take(&mut self.t, &c);
                }
            }
            82..=86 => {
                let h = self.r.below(self.hosts.len());
                self.note(format!("{} starts", self.hosts[h].nick));
                let c = self.hosts[h].c.clone();
                start(&mut self.t, &c);
            }
            87..=88 => {
                if !self.players.is_empty() {
                    let h = self.r.below(self.hosts.len());
                    let name = self.players[self.r.below(self.players.len())].name.clone();
                    self.note(format!("{} sends {name} away", self.hosts[h].nick));
                    let c = self.hosts[h].c.clone();
                    self.t.send(&c, json!({"t": "kick", "name": name}));
                }
            }
            89..=92 => {
                if let Some(i) = self.online() {
                    self.note(format!("{} drops", self.players[i].name));
                    self.players[i].online = false;
                    let c = self.players[i].c.clone();
                    self.t.disconnect(&c);
                }
            }
            93..=96 => {
                let gone: Vec<usize> = (0..self.players.len()).filter(|&i| !self.players[i].online).collect();
                let taken: HashSet<String> = self.players.iter().filter(|p| p.online).map(|p| p.name.to_ascii_uppercase()).collect();
                let gone: Vec<usize> = gone.into_iter().filter(|&i| !taken.contains(&self.players[i].name.to_ascii_uppercase())).collect();
                if !gone.is_empty() && self.players.len() < 24 {
                    let i = gone[self.r.below(gone.len())];
                    let (name, addr, kind) = (self.players[i].name.clone(), self.players[i].addr, self.kind());
                    self.hello(&name, kind, addr);
                    let c = self.players.last().unwrap().c.clone();
                    self.t.quick_match(&c);
                }
            }
            _ => {
                let h = self.r.below(self.hosts.len());
                if !self.hosts[h].pws.is_empty() && !self.hosts[h].started {
                    let pw = self.hosts[h].pws[self.r.below(self.hosts[h].pws.len())];
                    let host = &mut self.hosts[h];
                    let old = host.room.clone();
                    host.n += 1;
                    host.room = format!("HOST_{}_{}", host.nick, host.n);
                    let (c, room) = (host.c.clone(), host.room.clone());
                    let m = json!({"t": "serve", "room": room, "players": host.players, "name": host.nick, "hero": 1, "approve": true, "pw": pw});
                    self.room_pw.remove(&old); // gone: its name is a plain room now
                    self.room_pw.insert(room.clone(), pw.to_ascii_uppercase());
                    self.note(format!("{room} offered again, another password"));
                    self.t.send(&c, json!({"t": "unserve"}));
                    self.t.send(&c, m);
                }
            }
        }
        self.look(picked, seen);
    }

    fn admitted_names(&self, room: &str) -> HashSet<String> {
        let ids = self.admitted.get(room);
        self.players.iter().filter(|p| ids.is_some_and(|s| s.contains(&p.c.id))).map(|p| p.name.to_ascii_uppercase()).collect()
    }

    fn secret(&self, raw: &str, who: &str) {
        for s in ANN_PWS.iter().chain(&BEN_PWS).chain(&WRONG) {
            if raw.contains(&s.to_ascii_uppercase()) {
                self.fail(format!("{who} got a password ({s}): {raw}"));
            }
        }
    }

    /// Checks what everyone got: no seat, room or match with a password without it, no password
    /// anywhere, older games never see such a game, wrong passwords slow down.
    fn look(&mut self, picked: Option<(usize, u64, Option<String>, bool)>, seen: &mut Seen) {
        let now = self.t.now;
        let mut got: Vec<(usize, Vec<Value>, Vec<Msg>)> = Vec::new();
        for i in 0..self.players.len() {
            let (texts, msgs, raw) = drain(&self.players[i].c);
            self.secret(&raw, &self.players[i].name);
            got.push((i, texts, msgs));
        }
        // the pick first: the right password may seat, a wrong one only slows down
        if let Some((i, game, given, is_right)) = picked {
            let p = &self.players[i];
            let refusals: Vec<&Value> = got[i].1.iter().filter(|m| m["t"] == "pick_refused" && m["id"] == game).collect();
            if is_right && refusals.iter().any(|m| m["code"] == "password") {
                self.fail(format!("{} was refused the right password", p.name));
            }
            if is_right && refusals.is_empty() && p.kind == Kind::Locker {
                let room = self.ids[&game].clone();
                self.admitted.entry(room).or_default().insert(p.c.id);
            }
            if given.is_some() && refusals.iter().any(|m| m["code"] == "password") {
                seen.wrong += 1;
                for (key, ms, burst) in [(format!("c{}", p.c.id), 2_000, 5), (network(p.addr), 5_000, 10), (format!("g{game}"), 2_000, 30)] {
                    let e = self.tries.entry(key.clone()).or_insert((now, 0));
                    e.1 += 1;
                    let mut most = burst + (now - e.0) / ms;
                    if key.starts_with('g') {
                        let nets = self.guessed.entry(key.clone()).or_default();
                        nets.insert(network(p.addr));
                        most += 3 * nets.len() as u64;
                    }
                    if e.1 > most {
                        let n = e.1;
                        self.fail(format!("{key}: {n} wrong passwords tried, at most {most} may be"));
                    }
                }
            }
        }
        for (i, texts, msgs) in got {
            let (cid, kind, name) = (self.players[i].c.id, self.players[i].kind, self.players[i].name.clone());
            let inside = |w: &World, room: &str| !w.room_pw.contains_key(room) || w.admitted.get(room).is_some_and(|s| s.contains(&cid));
            for m in &texts {
                match m["t"].as_str().unwrap_or("") {
                    "welcome" => self.players[i].name = m["name"].as_str().unwrap().to_string(),
                    "joined" => {
                        let room = m["room"].as_str().unwrap();
                        if !inside(self, room) {
                            self.fail(format!("{name} got into {room} without its password: {m}"));
                        }
                    }
                    "error" if m["code"] == "locked" => self.fail(format!("{name} learned a room has a password: {m}")),
                    "error" if m["code"] == "not_found" && self.room_pw.contains_key(m["room"].as_str().unwrap_or("")) => seen.hidden += 1,
                    "pick_refused" => {
                        if kind != Kind::Locker {
                            self.fail(format!("{name} ({kind:?}) was told about a password: {m}"));
                        }
                        let ms = m["ms"].as_u64().unwrap();
                        // a game's limit may run ahead: its guessing networks' first three each
                        let nets = self.guessed.get(&format!("g{}", m["id"])).map_or(0, |n| n.len() as u64);
                        match m["code"].as_str() {
                            Some("password") if ms == 0 => {}
                            Some("slow") if (1..=5_000.max(2_000 * (1 + 3 * nets))).contains(&ms) => seen.slow += 1,
                            _ => self.fail(format!("{name}: {m}")),
                        }
                    }
                    "games" if m["on"] == true => {
                        let seat = m["seat"].as_u64().unwrap_or(0);
                        if let Some(room) = self.ids.get(&seat) {
                            if !inside(self, room) {
                                self.fail(format!("{name} got a seat in {room} without its password: {m}"));
                            }
                        }
                        for e in m["games"].as_array().unwrap() {
                            let e = e.as_array().unwrap();
                            let host = e[1].as_str().unwrap();
                            let locked = host.starts_with("Ann") || host.starts_with("Ben");
                            if kind != Kind::Locker {
                                if e.len() != 7 || locked {
                                    self.fail(format!("{name} ({kind:?}) was offered {e:?}"));
                                }
                                continue;
                            }
                            if e.len() != 9 || e[7] != json!(u8::from(locked)) {
                                self.fail(format!("{name}: {e:?}"));
                            }
                            if e[8] == 0 {
                                if let Some(h) = self.hosts.iter().find(|h| h.nick == host) {
                                    self.ids.insert(e[0].as_u64().unwrap(), h.room.clone());
                                }
                            }
                        }
                    }
                    _ => {}
                }
            }
            if got_lock(&msgs) {
                self.players[i].lock = true;
            }
            if let Some(room) = matched_room(&msgs) {
                if !inside(self, &room) {
                    self.fail(format!("{name} was sent into {room} without its password"));
                }
                if self.room_pw.contains_key(&room) {
                    seen.seated += 1;
                }
                if let Some(h) = self.hosts.iter_mut().find(|h| h.room == room) {
                    h.started = true;
                }
                self.players[i].matched = Some(room);
            }
        }
        for h in 0..self.hosts.len() {
            let (texts, _, raw) = drain(&self.hosts[h].c);
            self.secret(&raw, self.hosts[h].nick);
            for m in &texts {
                let room = match m["t"].as_str() {
                    Some("seats") => m["room"].as_str().unwrap_or(&self.hosts[h].room).to_string(),
                    Some("player_joined") => self.hosts[h].room.clone(),
                    _ => continue,
                };
                if !self.room_pw.contains_key(&room) {
                    continue;
                }
                let ok = self.admitted_names(&room);
                let names: Vec<String> = match m["t"].as_str() {
                    Some("seats") => m["names"].as_array().unwrap().iter().map(|n| n.as_str().unwrap().to_ascii_uppercase()).collect(),
                    _ => vec![m["name"].as_str().unwrap().to_ascii_uppercase()],
                };
                if let Some(n) = names.iter().find(|n| !ok.contains(*n)) {
                    self.fail(format!("{n} got a seat in {room} without its password: {m}"));
                }
            }
        }
        let log = self.log.borrow()[self.logged..].join("\n");
        self.logged = self.log.borrow().len();
        self.secret(&log.to_uppercase(), "the log");
    }
}

/// Random players (games that know passwords, older ones, from the hosts' own networks and
/// others) pick, guess, enter rooms by name, drop and come back as the same name, while hosts
/// start, send players away and offer their games again with other passwords: no one gets into a
/// game with a password without giving it, older games never see one, no password reaches anyone
/// or the log, and wrong guesses stay within the rate limits. RG_FUZZ_SEEDS / RG_FUZZ_STEPS make
/// a longer run (default 40 seeds of 400 steps).
#[test]
fn a_random_crowd_gets_into_games_with_a_password_only_with_it() {
    let env = |k: &str, d: u64| std::env::var(k).ok().and_then(|v| v.parse().ok()).unwrap_or(d);
    let (seeds, steps) = (env("RG_FUZZ_SEEDS", 40), env("RG_FUZZ_STEPS", 400));
    let base = env("RG_FUZZ_BASE", 0);
    let mut seen = Seen::default();
    for seed in base..base + seeds {
        let mut w = World::new(seed);
        for s in 0..steps as usize {
            w.step = s;
            w.step(&mut seen);
        }
        let status = w.t.relay.status().to_string().to_uppercase();
        w.secret(&status, "the status");
    }
    assert!(seen.seated > 0 && seen.wrong > 0 && seen.slow > 0 && seen.hidden > 0, "the run reached every case: {}/{}/{}/{}", seen.seated, seen.wrong, seen.slow, seen.hidden);
}
