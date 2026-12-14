//! Resume tokens: a seat in a hosted match given with a token goes back only to whoever shows the
//! token (whatever their name), never to a name; older games keep the way back by name.
#![allow(dead_code)]

include!("harness/mod.rs");

use rg_server::casino::seal;

/// The list id of the n-th game hosted on this relay.
fn gid(n: u64) -> u64 {
    900_000_000 + n
}

const KEY: &str = "0123456789abcdef";
const ROOM: &str = "HOST_Ann_1";
const PW: &str = "SECRET1";

/// A player whose game keeps resume tokens (`hello` with pick, lock and resume), in the casino.
fn resumer_at(t: &mut T, name: &str, addr: &str) -> C {
    let c = t.conn_from(Some(addr));
    t.send(&c, json!({"t": "hello", "v": 1, "name": name, "pick": true, "lock": true, "resume": true}));
    let w = c.texts();
    assert_eq!((w[0]["t"].as_str(), w[0]["resume"].as_bool()), (Some("welcome"), Some(true)), "{w:?}");
    t.send(&c, json!({"t": "join", "room": "CasinoSystem"}));
    c.take();
    c
}

/// Its welcome name.
fn resumer_named(t: &mut T, name: &str, addr: &str) -> (C, String) {
    let c = t.conn_from(Some(addr));
    t.send(&c, json!({"t": "hello", "v": 1, "name": name, "pick": true, "lock": true, "resume": true}));
    let got = c.texts()[0]["name"].as_str().unwrap().to_string();
    t.send(&c, json!({"t": "join", "room": "CasinoSystem"}));
    c.take();
    (c, got)
}

/// Ann's keyed host link (approve; `pw`: a password); answers to `serve` stay in its inbox.
fn ann(t: &mut T, pw: Option<&str>, running: Option<(&[&str], Value)>) -> C {
    let h = t.conn_from(Some("82.0.0.1"));
    t.send(&h, json!({"t": "hello", "v": 1, "name": "RGHost"}));
    h.take();
    let mut m = json!({"t": "serve", "room": ROOM, "players": 2, "name": "Ann", "hero": 7, "approve": true, "key": KEY});
    if let Some(pw) = pw {
        m["pw"] = json!(pw);
    }
    if let Some((held, seals)) = running {
        m["running"] = json!(true);
        m["held"] = json!(held);
        if !seals.is_null() {
            m["seals"] = seals;
        }
    }
    t.send(&h, m);
    h
}

/// The `seat` token in these messages, for ROOM.
fn token(texts: &[Value]) -> Option<String> {
    texts.iter().find(|m| m["t"] == "seat" && m["room"] == ROOM).map(|m| m["token"].as_str().unwrap().to_string())
}

fn sealed(token: &str) -> String {
    hex(&seal(&ROOM.to_lowercase(), token))
}

/// Into the room the casino sent it to, and seated.
fn go_in(t: &mut T, c: &C) {
    t.lock_ok(c);
    assert_eq!(matched_room(&c.msgs()).as_deref(), Some(ROOM));
    t.send(c, json!({"t": "move", "room": ROOM}));
    seat_take(t, c);
}

/// Ann's started match: Pia (keeps tokens) and Rex (an older game, by name) in its room. Returns
/// (ann, pia, rex, Pia's token).
fn started(t: &mut T, pw: Option<&str>) -> (C, C, C, String) {
    let ann = ann(t, pw, None);
    let pia = resumer_at(t, "Pia", "82.0.0.3");
    let rex = t.conn_from(Some("82.0.0.4"));
    t.send(&rex, json!({"t": "hello", "v": 1, "name": "Rex", "pick": true, "lock": true}));
    t.send(&rex, json!({"t": "join", "room": "CasinoSystem"}));
    for c in [&pia, &rex] {
        t.quick_match(c);
        c.take();
        let mut m = json!({"t": "pick", "id": gid(1)});
        if let Some(pw) = pw {
            m["pw"] = json!(pw);
        }
        t.send(c, m);
    }
    ann.take();
    t.send(&ann, json!({"t": "start"}));
    let (texts, msgs) = pia.split();
    let tok = token(&texts).expect("Pia gets a token with her seat");
    assert!(tok.len() == 32 && tok.bytes().all(|b| b.is_ascii_hexdigit()));
    assert!(got_lock(&msgs));
    let (texts, _) = rex.split();
    assert!(token(&texts).is_none(), "an older game gets none");
    t.lock_ok(&pia);
    t.lock_ok(&rex);
    for c in [&pia, &rex] {
        t.send(c, json!({"t": "move", "room": ROOM}));
        seat_take(t, c);
        c.take();
    }
    let joined: Vec<Value> = ann.texts().into_iter().filter(|m| m["t"] == "player_joined").collect();
    assert_eq!(joined.len(), 2);
    assert_eq!(joined[0]["name"], "Pia");
    assert_eq!(joined[0]["seal"], sealed(&tok), "the host learns the seal, not the token");
    assert_eq!(joined[1], json!({"t": "player_joined", "pid": joined[1]["pid"], "name": "Rex"}), "unchanged for older games");
    (ann, pia, rex, tok)
}

/// The host's `player_joined` messages.
fn joined(h: &C) -> Vec<Value> {
    h.texts().into_iter().filter(|m| m["t"] == "player_joined").collect()
}

#[test]
fn a_squatter_under_the_dropped_name_does_not_get_the_seat_its_token_does() {
    for pw in [None, Some(PW)] {
        let mut t = T::new(Config::default());
        let (ann, _pia, _rex, tok) = started(&mut t, pw);
        t.disconnect(&_pia);
        // someone else logs in as Pia first
        let (sq, name) = resumer_named(&mut t, "Pia", "82.0.0.66");
        assert_eq!(name, "Pia");
        t.quick_match(&sq);
        let (texts, msgs) = sq.split();
        assert!(!got_lock(&msgs), "no way back by name ({pw:?})");
        if let Some(g) = last_games(&texts) {
            assert!(g["games"].as_array().unwrap().iter().all(|e| e[8] != 1), "no YOUR SEAT entry: {g}");
        }
        t.send(&sq, json!({"t": "move", "room": ROOM}));
        assert_eq!(sq.texts()[0]["code"], "not_found", "nor by the room's name");
        // the real Pia comes back as Pia2, with her token
        let (pia2, name) = resumer_named(&mut t, "Pia", "82.0.0.3");
        assert_eq!(name, "Pia2");
        t.send(&pia2, json!({"t": "resume", "room": ROOM, "token": tok}));
        assert_eq!(pia2.texts(), vec![json!({"t": "resumed", "room": ROOM})]);
        t.quick_match(&pia2);
        assert!(got_lock(&pia2.msgs()), "straight back, no password asked ({pw:?})");
        go_in(&mut t, &pia2);
        let j = joined(&ann);
        assert_eq!(j.len(), 1);
        assert_eq!((j[0]["name"].as_str(), j[0]["seal"].as_str()), (Some("Pia"), Some(sealed(&tok).as_str())));
    }
}

#[test]
fn a_token_works_after_a_restart_under_another_name() {
    let mut t = T::new(Config::default());
    let (ann, pia, _rex, tok) = started(&mut t, None);
    t.disconnect(&pia);
    let paula = resumer_at(&mut t, "Paula", "10.9.8.7");
    t.send(&paula, json!({"t": "resume", "room": ROOM, "token": tok}));
    assert_eq!(paula.texts()[0]["t"], "resumed");
    t.quick_match(&paula);
    go_in(&mut t, &paula);
    assert_eq!(joined(&ann)[0]["name"], "Pia", "the seat's name");
}

#[test]
fn the_token_replaces_the_seats_old_connection() {
    let mut t = T::new(Config::default());
    let (ann, pia, _rex, tok) = started(&mut t, None);
    // a phone on a new network: the old connection is not silent long enough to be replaced by name
    let (pia2, name) = resumer_named(&mut t, "Pia", "100.64.0.9");
    assert_eq!(name, "Pia2");
    t.send(&pia2, json!({"t": "resume", "room": ROOM, "token": tok}));
    assert_eq!(pia.closed(), Some(4002));
    assert!(ann.texts().iter().any(|m| m["t"] == "player_left" && m["lost"] == 1), "the host holds the seat");
    t.quick_match(&pia2);
    go_in(&mut t, &pia2);
    assert_eq!(joined(&ann)[0]["seal"], sealed(&tok));
}

#[test]
fn older_games_keep_the_way_back_by_name() {
    let mut t = T::new(Config::default());
    let (ann, _pia, rex, _tok) = started(&mut t, None);
    t.disconnect(&rex);
    let rex2 = t.chooser_at("Rex", "82.0.0.4");
    t.quick_match(&rex2);
    assert!(got_lock(&rex2.msgs()));
    t.lock_ok(&rex2);
    t.send(&rex2, json!({"t": "move", "room": ROOM}));
    seat_take(&mut t, &rex2);
    assert_eq!(joined(&ann), vec![json!({"t": "player_joined", "pid": 3, "name": "Rex"})]);
}

#[test]
fn a_wrong_token_gets_nothing() {
    let mut t = T::new(Config::default());
    let (_ann, pia, _rex, tok) = started(&mut t, None);
    t.disconnect(&pia);
    let eve = resumer_at(&mut t, "Eve", "82.0.0.66");
    let mut wrong = tok.clone().into_bytes();
    wrong[0] = if wrong[0] == b'0' { b'1' } else { b'0' };
    let wrong = String::from_utf8(wrong).unwrap();
    for m in [
        json!({"t": "resume", "room": ROOM, "token": wrong}),
        json!({"t": "resume", "room": ROOM, "token": tok.to_uppercase()}),
        json!({"t": "resume", "room": ROOM, "token": 5}),
        json!({"t": "resume", "room": "HOST_Bob_1", "token": tok}), // a token is good for its room only
        json!({"t": "resume", "token": tok}),
    ] {
        t.send(&eve, m);
    }
    assert!(eve.take().is_empty(), "no answer");
    t.quick_match(&eve);
    assert!(!got_lock(&eve.msgs()));
    // a connection has RESUME_MAX tries: after them even the right token is not heard
    for _ in 0..3 {
        t.send(&eve, json!({"t": "resume", "room": ROOM, "token": wrong}));
    }
    t.send(&eve, json!({"t": "resume", "room": ROOM, "token": tok}));
    assert!(eve.texts().is_empty());
}

#[test]
fn leaving_the_match_the_normal_way_ends_the_token() {
    let mut t = T::new(Config::default());
    let (_ann, pia, _rex, tok) = started(&mut t, None);
    t.send(&pia, json!({"t": "move", "room": "CasinoSystem"}));
    t.disconnect(&pia);
    let pia2 = resumer_at(&mut t, "Pia", "82.0.0.3");
    t.send(&pia2, json!({"t": "resume", "room": ROOM, "token": tok}));
    assert!(pia2.texts().is_empty());
    t.quick_match(&pia2);
    assert!(!got_lock(&pia2.msgs()));
}

#[test]
fn the_host_relinks_and_the_token_still_works() {
    let mut t = T::new(Config::default());
    let (ann, pia, _rex, tok) = started(&mut t, None);
    // the host's game comes back on a new link: the players in the room are sent away (4004)
    t.disconnect(&ann);
    let pia_seal = sealed(&tok);
    let ann2 = ann_running(&mut t, &["Pia", "Rex"], json!({"Pia": pia_seal}));
    assert_eq!(pia.closed(), Some(4004));
    let (sq, _) = resumer_named(&mut t, "Pia", "82.0.0.66");
    t.quick_match(&sq);
    assert!(!got_lock(&sq.msgs()), "the squatter gets nothing");
    let pia2 = resumer_at(&mut t, "Pia", "82.0.0.3");
    t.send(&pia2, json!({"t": "resume", "room": ROOM, "token": tok}));
    t.quick_match(&pia2);
    go_in(&mut t, &pia2);
    assert_eq!(joined(&ann2)[0]["seal"], pia_seal);
}

/// Ann's game serving its running match again (a new link, the same key).
fn ann_running(t: &mut T, held: &[&str], seals: Value) -> C {
    let h = ann(t, None, Some((held, seals)));
    assert!(h.texts().contains(&json!({"t": "serving", "room": ROOM})));
    h
}

#[test]
fn after_a_relay_restart_the_host_teaches_the_seals() {
    // the relay restarted: it knows nothing; Pia's game logs in and shows its token first
    let tok = "00112233445566778899aabbccddeeff";
    let mut t = T::new(Config::default());
    let pia = resumer_at(&mut t, "Pia", "82.0.0.3");
    t.send(&pia, json!({"t": "resume", "room": ROOM, "token": tok}));
    assert!(pia.texts().is_empty(), "not known yet");
    t.quick_match(&pia);
    assert!(!got_lock(&pia.msgs()));
    // a squatter under Pia's name (she is Pia; it gets Pia2) and an older game under Rex's
    let (sq, _) = resumer_named(&mut t, "Pia", "82.0.0.66");
    // the host's game serves its match again: Pia's seat with its seal, Rex's by name
    let ann = ann_running(&mut t, &["Pia", "Rex"], json!({"Pia": sealed(tok)}));
    let (texts, msgs) = pia.split();
    assert!(texts.contains(&json!({"t": "resumed", "room": ROOM})));
    assert!(got_lock(&msgs), "Pia, waiting, goes back now");
    t.quick_match(&sq);
    assert!(!got_lock(&sq.msgs()));
    let rex = t.chooser_at("Rex", "82.0.0.4");
    t.quick_match(&rex);
    assert!(got_lock(&rex.msgs()), "an older game's seat goes by name, as before");
    go_in(&mut t, &pia);
    assert_eq!(joined(&ann)[0]["seal"], sealed(tok));
}

#[test]
fn an_older_host_after_a_relay_restart_gives_seats_by_name() {
    let tok = "00112233445566778899aabbccddeeff";
    let mut t = T::new(Config::default());
    let _ann = ann_running(&mut t, &["Pia"], Value::Null);
    let pia = resumer_at(&mut t, "Pia", "82.0.0.3");
    t.send(&pia, json!({"t": "resume", "room": ROOM, "token": tok}));
    assert!(pia.texts().is_empty(), "no seat with that token");
    t.quick_match(&pia);
    assert!(got_lock(&pia.msgs()), "by name (the residual of older hosts)");
}

#[test]
fn a_running_match_admits_only_who_the_casino_sent() {
    let mut t = T::new(Config::default());
    let (_ann, _pia, rex, _tok) = started(&mut t, None);
    t.disconnect(&rex);
    let rex2 = t.chooser_at("Rex", "82.0.0.4");
    t.send(&rex2, json!({"t": "move", "room": ROOM}));
    assert_eq!(rex2.texts()[0]["code"], "not_found", "also an older game goes in only through Quick Match");
}

#[test]
fn the_token_is_never_logged_nor_shown_to_anyone_else() {
    let log = Rc::new(RefCell::new(Vec::<String>::new()));
    let l2 = log.clone();
    let cfg = Config { log_packets: true, ..Config::default() };
    let mut t = T { relay: Relay::new(cfg, Box::new(move |s| l2.borrow_mut().push(s.to_string()))), now: 1_000_000 };
    let ann = ann(&mut t, None, None);
    let pia = resumer_at(&mut t, "Pia", "82.0.0.3");
    let rex = resumer_at(&mut t, "Rex", "82.0.0.4");
    for c in [&pia, &rex] {
        t.quick_match(c);
        t.send(c, json!({"t": "pick", "id": gid(1)}));
    }
    t.send(&ann, json!({"t": "start"}));
    let raw = |c: &C| c.take().iter().map(|o| format!("{o:?}")).collect::<Vec<_>>().join("\n");
    let (p, r) = (raw(&pia), raw(&rex));
    let tp = p.split("\\\"token\\\":\\\"").nth(1).unwrap()[..32].to_string();
    let tr = r.split("\\\"token\\\":\\\"").nth(1).unwrap()[..32].to_string();
    assert_ne!(tp, tr);
    assert!(!r.contains(&tp) && !p.contains(&tr));
    for c in [&pia, &rex] {
        t.lock_ok(c);
        t.send(c, json!({"t": "move", "room": ROOM}));
        seat_take(&mut t, c);
        t.bin(c, &frame(CH_GAME, &[0, 1, 2, 3]));
    }
    t.disconnect(&pia);
    let pia2 = resumer_at(&mut t, "Pia", "82.0.0.3");
    t.send(&pia2, json!({"t": "resume", "room": ROOM, "token": tp}));
    t.quick_match(&pia2);
    go_in(&mut t, &pia2);
    let (a, r) = (raw(&ann), raw(&rex));
    for tok in [&tp, &tr] {
        assert!(!a.contains(tok.as_str()), "the host never sees a token");
        assert!(!log.borrow().iter().any(|l| l.contains(tok.as_str())), "never logged");
    }
    assert!(!r.contains(&tp));
    assert!(log.borrow().len() > 20, "the log ran");
}

/// Ann's match started with Pia and Rex (both keep tokens), before their LOCK answers. Returns
/// (ann, pia, rex, Pia's token, Rex's token).
fn launched(t: &mut T) -> (C, C, C, String, String) {
    let ann = ann(t, None, None);
    let pia = resumer_at(t, "Pia", "82.0.0.2");
    let rex = resumer_at(t, "Rex", "82.0.0.3");
    for c in [&pia, &rex] {
        t.quick_match(c);
        t.send(c, json!({"t": "pick", "id": gid(1)}));
    }
    t.send(&ann, json!({"t": "start"}));
    let tp = token(&pia.split().0).expect("Pia's token");
    let tr = token(&rex.split().0).expect("Rex's token");
    (ann, pia, rex, tp, tr)
}

#[test]
fn back_or_quick_match_during_the_lock_keeps_the_seat_for_the_same_connection() {
    for how in ["back", "quick match"] {
        let mut t = T::new(Config::default());
        let (_ann, pia, rex, _, _) = launched(&mut t);
        if how == "back" {
            t.cancel(&rex);
            rex.take();
            t.lock_ok(&pia);
            t.quick_match(&rex); // the next Quick Match goes back into the match
        } else {
            t.quick_match(&rex); // asked again on "Game starting"
            t.lock_ok(&pia);
        }
        assert!(got_lock(&rex.msgs()), "{how}: Rex's own connection goes back into his seat");
    }
    // an older game the same way, by name (as before)
    let mut t = T::new(Config::default());
    let ann = ann(&mut t, None, None);
    let pia = resumer_at(&mut t, "Pia", "82.0.0.2");
    let rex = t.chooser_at("Rex", "82.0.0.3");
    for c in [&pia, &rex] {
        t.quick_match(c);
        t.send(c, json!({"t": "pick", "id": gid(1)}));
    }
    t.send(&ann, json!({"t": "start"}));
    t.cancel(&rex);
    rex.take();
    t.lock_ok(&pia);
    t.quick_match(&rex);
    assert!(got_lock(&rex.msgs()));
}

#[test]
fn a_player_who_drops_during_the_lock_comes_back_with_the_token() {
    let mut t = T::new(Config::default());
    let (_ann, pia, rex, _, tr) = launched(&mut t);
    t.lock_ok(&rex); // his game has the token
    t.disconnect(&rex);
    t.lock_ok(&pia);
    let (sq, name) = resumer_named(&mut t, "Rex", "90.0.0.1");
    assert_eq!(name, "Rex");
    t.quick_match(&sq);
    assert!(!got_lock(&sq.msgs()), "not by name");
    let rex2 = resumer_at(&mut t, "Rex", "82.0.0.3");
    t.send(&rex2, json!({"t": "resume", "room": ROOM, "token": tr}));
    t.quick_match(&rex2);
    assert!(got_lock(&rex2.msgs()));
}

#[test]
fn a_login_from_the_same_address_under_the_name_does_not_close_a_token_holder() {
    // one home, CGNAT, or every game of a `cargo x lan-test` on 127.0.0.1
    let mut t = T::new(Config::default());
    let (_ann, pia, _rex, _tok) = started(&mut t, None);
    let (_sq, name) = resumer_named(&mut t, "Pia", "82.0.0.3");
    assert_eq!(name, "Pia2");
    assert_eq!(pia.closed(), None, "the playing token holder stays");
    // an older game's connection is replaced from its own address, as before
    let mut t = T::new(Config::default());
    let (_ann, _pia, rex, _tok) = started(&mut t, None);
    let (_rex2, name) = resumer_named(&mut t, "Rex", "82.0.0.4");
    assert_eq!(name, "Rex");
    assert_eq!(rex.closed(), Some(4002));
}

#[test]
fn a_token_not_shown_before_quick_match_still_works_when_shown() {
    let mut t = T::new(Config::default());
    let (ann, pia, _rex, tok) = started(&mut t, None);
    t.disconnect(&ann);
    let _ann2 = ann_running(&mut t, &["Pia", "Rex"], json!({"Pia": sealed(&tok)}));
    assert_eq!(pia.closed(), Some(4004));
    let pia2 = resumer_at(&mut t, "Pia", "82.0.0.3");
    t.quick_match(&pia2);
    assert!(!got_lock(&pia2.msgs()));
    t.send(&pia2, json!({"t": "resume", "room": ROOM, "token": tok}));
    t.quick_match(&pia2);
    assert!(got_lock(&pia2.msgs()), "with the token: back");
}

/// The `seat` message goes to a connection that is already dead (a phone that lost its network
/// while waiting; the relay has not noticed yet): the game never got the token. Unconfirmed, the
/// seat keeps the old way back by name, for an older game and for one that keeps tokens.
fn half_open(resumes: bool) -> bool {
    let mut t = T::new(Config::default());
    let ann = ann(&mut t, None, None);
    let pia = if resumes { resumer_at(&mut t, "Pia", "82.0.0.2") } else { t.chooser_at("Pia", "82.0.0.2") };
    let rex = resumer_at(&mut t, "Rex", "82.0.0.3");
    for c in [&pia, &rex] {
        t.quick_match(c);
        t.send(c, json!({"t": "pick", "id": gid(1)}));
    }
    t.tick(1_000);
    t.send(&ann, json!({"t": "start"}));
    t.lock_ok(&rex); // Pia's connection is dead: no answer, no ping
    t.tick(4_000); // the lock times out: MATCHED_UP
    t.send(&rex, json!({"t": "move", "room": ROOM}));
    seat_take(&mut t, &rex);
    t.send(&ann, json!({"t": "ping"}));
    t.send(&rex, json!({"t": "ping"}));
    t.tick(17_000); // longer than STALE_MS since Pia's last message
    let p2 = if resumes { resumer_at(&mut t, "Pia", "10.9.9.9") } else { t.chooser_at("Pia", "10.9.9.9") };
    assert!(pia.closed().is_some(), "the dead connection is replaced");
    t.quick_match(&p2);
    got_lock(&p2.msgs())
}

#[test]
fn a_seat_whose_token_never_reached_the_game_goes_back_by_name() {
    assert!(half_open(false), "an older game");
    assert!(half_open(true), "a game that keeps tokens");
}

/// Residual (docs/MULTIPLAYER.md): after a relay restart, a stranger who serves the room's name
/// first, as an older host (`held` without `seals`), draws the held players by name, token or not.
#[test]
fn after_a_relay_restart_a_stranger_posing_as_an_older_host_draws_by_name() {
    let mut t = T::new(Config::default());
    let pia = resumer_at(&mut t, "Pia", "82.0.0.3");
    t.send(&pia, json!({"t": "resume", "room": ROOM, "token": "00112233445566778899aabbccddeeff"}));
    let st = t.conn_from(Some("66.6.6.6"));
    t.send(&st, json!({"t": "hello", "v": 1, "name": "RGHost"}));
    t.send(&st, json!({"t": "serve", "room": ROOM, "key": "ffffffffffffffff", "running": true, "held": ["Pia"]}));
    t.quick_match(&pia);
    assert!(got_lock(&pia.msgs()), "the residual: as before resume tokens");
    // with seals it names, it draws no one: they match no token
    let mut t = T::new(Config::default());
    let pia = resumer_at(&mut t, "Pia", "82.0.0.3");
    t.send(&pia, json!({"t": "resume", "room": ROOM, "token": "00112233445566778899aabbccddeeff"}));
    let st = t.conn_from(Some("66.6.6.6"));
    t.send(&st, json!({"t": "hello", "v": 1, "name": "RGHost"}));
    let fake = "ab".repeat(32);
    t.send(&st, json!({"t": "serve", "room": ROOM, "key": "ffffffffffffffff", "running": true, "held": ["Pia"], "seals": {"Pia": fake}}));
    t.quick_match(&pia);
    let (texts, msgs) = pia.split();
    assert!(!texts.iter().any(|m| m["t"] == "resumed") && !got_lock(&msgs));
}

#[test]
fn a_squatter_does_not_take_the_seats_casino_id() {
    let mut t = T::new(Config::default());
    let (_ann, pia, _rex, tok) = started(&mut t, None);
    // Pia's casino id: the first player's
    let wes = t.player_at("Wes", "82.0.0.9");
    t.quick_match(&wes); // no game free: Wes waits in the queue, the others' list shows him
    t.disconnect(&pia);
    let (sq, _) = resumer_named(&mut t, "Pia", "82.0.0.66");
    t.quick_match(&sq);
    let mut list = Vec::new();
    waiting_list(&sq.msgs(), &mut list);
    let wes_id = list.iter().find(|e| e.1 == "Wes").map(|e| e.0.clone()).expect("Wes in the squatter's list");
    let mut list = Vec::new();
    waiting_list(&wes.msgs(), &mut list);
    let sq_id = list.iter().find(|e| e.1 == "Pia").map(|e| e.0.clone()).expect("the squatter in Wes's list");
    assert_ne!(sq_id, "1", "Pia's id stays hers");
    assert_ne!(sq_id, wes_id);
    // the real Pia, back with her token, has it again
    let pia2 = resumer_at(&mut t, "Pia", "82.0.0.3");
    t.send(&pia2, json!({"t": "resume", "room": ROOM, "token": tok}));
    t.quick_match(&pia2);
    assert!(got_lock(&pia2.msgs()));
}

/// A running serve whose `seals` has many other entries (a broken or hostile host) and its held
/// names more than once: each held seat's seal is looked up by its name, so no other entry pushes
/// it out (the seat would then go by name, to a squatter), and a name is one seat in any case.
#[test]
fn other_seals_do_not_push_a_held_seats_seal_out() {
    let tok = "00112233445566778899aabbccddeeff";
    let log = Rc::new(RefCell::new(Vec::<String>::new()));
    let l2 = log.clone();
    let mut t = T { relay: Relay::new(Config::default(), Box::new(move |s| l2.borrow_mut().push(s.to_string()))), now: 1_000_000 };
    // the relay restarted: a squatter is first under Pia's name and waits in Quick Match; the real
    // Pia, now Pia2, shows her token
    let (sq, n) = resumer_named(&mut t, "Pia", "203.0.113.9");
    assert_eq!(n, "Pia");
    t.quick_match(&sq);
    let (pia, n) = resumer_named(&mut t, "Pia", "82.0.0.3");
    assert_eq!(n, "Pia2");
    t.send(&pia, json!({"t": "resume", "room": ROOM, "token": tok}));
    let mut seals = serde_json::Map::new();
    for i in 0..1000 {
        seals.insert(format!("N{i}"), json!("00".repeat(32))); // before "Pia" in either key order
    }
    seals.insert("Pia".into(), json!(sealed(tok).to_uppercase()));
    let ann = ann_running(&mut t, &["Pia", "pia", "PIA"], Value::Object(seals));
    assert!(log.borrow().iter().any(|l| l.ends_with("is a running match (held: Pia)")), "{:?}", log.borrow());
    assert!(pia.texts().contains(&json!({"t": "resumed", "room": ROOM})));
    assert!(!got_lock(&sq.msgs()), "the seat does not go by name");
    t.quick_match(&sq);
    assert!(!got_lock(&sq.msgs()), "the seat does not go by name");
    t.quick_match(&pia);
    go_in(&mut t, &pia);
    assert_eq!(joined(&ann)[0]["seal"], sealed(tok));
}
