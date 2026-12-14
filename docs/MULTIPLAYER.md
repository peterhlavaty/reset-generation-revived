# Multiplayer: our own server for Quick Match / Online

Status (2026-11-25):

| Piece | State |
|---|---|
| **Hosted games (every build)** | **Works, 2–4 players** — F5 (Android: the HOST button) makes a player's own engine the game server (the original LAN host mode) and they play as player 0; Quick Match puts the others into that game. `native/rt/server.c`; see "Hosted games" |
| Server (`server/`, Rust: relay, casino, game rooms; binary `rg-relay`) | **Done**, tests in `server/tests` (`cargo test -p rg-server`); public instance at `wss://resetgeneration.rustyapps.com/ws` (`cargo x deploy`, see "Running a server") |
| LAN without internet (desktop) | **Done** — the hosting game runs the relay in-process, clients find it by UDP broadcast (`server=auto`, the default); see "LAN relay" |
| Client (`native/rt/net.c` + `native/rt/link.c`, replacing `SNAPMobileClient`) | **Done** (`wss://` and `ws://`): logs in with a nickname (no Arena login screen) and joins hosted games; verified desktop ↔ desktop (LAN and public server) and Android ↔ desktop |
| Browser (https://resetgeneration.rustyapps.com/) | **Done**: joins and hosts like the other builds, through the page's WebSockets (`native/web/src/link.rs`; `net.c` and `server.c` stepped on the game thread, see `NATIVE_PORT.md`); verified browser ↔ desktop both ways. No LAN games |
| Casino system (login, casino enter, Quick Match queue, lock, matched-up) | **Done** — both players listed in "Players in Match", "Game starting…" |
| Game room bot (`server/src/gameroom.rs`: handshake, seating on 0x15, forwarding) | **Done** |
| Game server (channel 0x16) | **Done** by the hosting player's engine (`native/rt/server.c`; verified host ↔ client, including a client killed and coming back) |
| Going back into a match after a crash / dropped connection | **Done**, no time limit: the seat is held as long as the match runs; newer games get it back with a secret resume token under any name, no one gets it by their name (see "Dropped connections" and "Resume tokens") |
| Games with a password | **Done** (2026-12): the host sets one (F5, then PASSWORD); the relay seats only the players who give it, older games never see such a game (tests: `server/tests/edge_password.rs`); see "Games with a password" |
| Friendly arenas, rankings, statistics, achievements, friends | Answered with empty/OK replies so the client does not stall; not implemented |

Until 2026-11-25 there was also a Windows build that ran the original engine DLL in a 32-bit Java
host (the 2020 standalone's launcher) with `rghost.dll`, a JNI helper that patched the same hooks
into the real DLL at run time, and a Java relay client. The native desktop game replaced it; the
sources are in the git history (`src/java/`, `native/win32/rghost.c`).

## Hosted games — working multiplayer

The shortest path to a real match: no second engine instance. The original game had a **LAN host
mode**: the host screen `0x100caa80` runs the server-mode controller and the host plays as local
player 0; clients joined over `tcp://`, which the web build lacks. `native/rt/server.c` turns it
into an online host; the recompiler emits the hooks it needs:

* entry hooks (`DEFAULT_HOOKS` in `recomp.rs`) may do the function's work themselves: a nonzero
  return from `rt_hook` leaves the function (the handler sets `EAX`/`ESP`). Used for the menu flow
  (`0x1008fa80`, `0x1008f500`) and the key allocator `0x10023f40` (the old key of a player coming
  back);
* instruction hooks (`INSN_HOOKS`): `rt_hook(addr)` before one instruction, registers spilled to
  `cpu.r`, optionally skipping to a later address: the `PlaceTileUIState::enter` fix
  (`0x100b2c66`), the host's hero (`0x100ca9d9`, `EDX`) and name (`0x100caa30`, `EDI`), the
  member-clear skip `0x10094eac` and the Battle Stats time (`0x100ed448`, see "Dropped
  connections"). A site that is not an instruction of the export fails the build;
* vtable slots (acceptor `setController`, server dispatch, client join) are replaced only when
  they still hold the expected original.

What happens:

* **F5** (keycode 116 to `rg_key`, or `rg_host_request()`) works only on the main menu while
  nothing is hosted, the host's Battle Stats are not up (F5 closes them) and the player is not
  logged in online (`rg_host_can_start()`: the main menu
  is the current screen of the engine's screen stack; the Android HOST button and `host=auto` use
  it too). It opens the player-count picker (2–4,
  Left/Right or 2–4, Enter, Esc), drawn by `rg_server_compose()` over the engine's frame with a
  small built-in font (`native/rt/font.c`); its keys are kept from the engine. While it is shown
  the host taps Right (a no-op in the main menu) when it opens and every 10 s: the main menu
  otherwise replays the intro after ~35 s without input. Then the engine's own hero select
  (`HeroSelectionScreen`, ctor `0x100dcff0`, the ten heroes plus Random) with a private copy of
  its vtable (`0x101888e0`) whose onSelect/onBack (slots 11/12) are host stubs: Select replaces it
  with the LAN host screen, Back cancels. Random there is the host's own roll (`host_random`, by
  the engine's rule of `0x100dc7e0`): the engine rolls it with the context's generator, seeded
  once at load from `timeGetTime`, which the browser runs on its virtual clock (the same hero on
  every page load). `host_hero=NAME|RANDOM` (and `host=auto`) skip the select. The LAN host
  screen gets a hero list of `host_players` entries.
* The TCP acceptor's `setController` (vtable `0x10188b64`, slot 1) installs a fake listener.
* The relay link (`native/rt/link.c`) runs on its own thread: it picks the relay
  (`relay_for_hosting`, see "LAN relay"), connects as `RGHost` and sends
  `{"t":"serve","room":"HOST_<nick>_<n>","key":K,"players":N-1,"name":"<nick>","hero":H,"approve":true}`
  (`hero`: the engine's hero index 0-9, -1 random; `name`, `hero` and `approve` since 2026-11-25:
  the joiners' list, and the host starts the game, see "Choosing a game"; rgtest hosts send false).
  `n` is random (1..999999) and `key` 16 random hex digits, new for every hosted game (see "When
  the host's link drops"); a room name the relay refuses (`{"t":"error","op":"serve","code":
  "taken"}`) is retried with a new `n`. Each `player_joined` becomes a
  connection object (`accept`); channel 0x16 travels as `[u16 pid][zlib message]` exactly as in
  the Phase 0 design. The game thread takes the link's events in `rg_server_pump()` after every
  tick.
* While hosting, a status strip at the top says how many players are in (counts include the
  host); once a player sits down the start panel replaces it. The desktop game also shows the
  status in its title bar and saves `host_players` (and `host_password`, "Games with a
  password"). Android has a HOST touch button in the main menu (hidden while hosting) and
  remembers both in `revived.ini`.

Relay side: `serve` with `players` registers a hosted game with the casino (`casino.rs`). Every
hosted game has its own seats, whatever the other games do (until 2026-11-25 the queue only fed
the oldest game, so a 3-4 player game nobody joined held up every other one); it starts when its
host says so (`approve`), an older host's game as soon as its seats are taken. Players choose
their game (see "Choosing a game"); a player of an older game asking for Quick Match is seated at
once if a game has a free seat:

1. a game hosted from the player's own network first: the same public IPv4 address or IPv6 /64,
   or two local addresses (a LAN relay; the relay takes the address from nginx's `X-Real-IP` when
   the connection comes from loopback); a player seated elsewhere moves over when such a game
   appears (a choosing player only while not seated);
2. otherwise the newest waiting game (a game left waiting for hours does not catch everyone);
3. not one the player left with Back (CASINO_CANCEL_MATCHMAKING) in the last 10 minutes, while
   another is waiting: Back and Quick Match again goes through the games, then round again;
   never one whose host sent the player away in the last 10 minutes.

The "Players in Match" list shows the host as an entry of its own (profile id 900000000 + n, the
host's name and hero from `serve`; older hosts: the name from the room) and the players seated in
that game; it is kept up to date with EVENT 9 (add) and 10 (remove). Players waiting while no game
has a free seat see each other and are seated when a game is hosted. `rg-relay --match-size`
defaults to 0, so Quick Match never forms `QM_n` rooms that have no game server. When the host's
engine closes the listener (match over, or the host left the host screen) the host sends
`{"t":"unserve"}`, so no one is matched into a dead room, and the status says "F5 = host a new
game" (`host=auto` hosts again by itself whenever a hosting ends, unless the player left it with Back/Esc). Once a game server serves a room, the game room stops
sending EVENT SEAT_LEAVE (the match reports leavers itself): a client still on its win screen that
got it stayed on a black screen.

The host's hero and name: the LAN host screen's entry (`0x100ca920`) rolls the host's hero
(`rand() % 10` at `0x100ca9ce`) and hands the host's player setup, name left empty, to the
controller (`0x100caa30`, vt+0x6c), which sends it to every client. The hooks keep the roll's RNG
call but take the chosen hero, and give the setup the host's nickname, so the end screens say
"Host Wins" instead of a blank name.

The host's end screen: the server controller stops running by itself once the match is decided
(`0x1000d4c0`: phase `game+0x94` not 0 and at most one player alive; `0x100067b0`, `0x1000d550`),
and the LAN host screen's update (`0x100ca8d0`) used to take that like Back: straight to the main
menu, without the winner scene. `server.c` replaces that update (vtable slot `0x10187ab8`): when
the controller stops after a match ran and the acceptor still listens, it copies the controller's
stats (`0x10006840`, `0x10027b10`) and opens the end screen (`0x100db8c0`) in its place, as the
single-player screen (`0x100deaa0`) does; Back/Esc and an emptied lobby still go to the main menu.
The listener closes at the same moment as before.

The host's Battle Stats: the engine's screen (`0x100ece90`, entry `0x100ed2e0`) comes only with
the online client's screen (`0x100ec8b0`) and cannot be used on the host: it keeps the online
user object (`ctx+0xe4`), its entry ends with an online request (user vt+0x10 with the casino,
`0x100ed787`), and its menu takes keys only after the online user's callbacks (`0x100ecc70`,
`0x100ecd60`; filter `0x100ecc10`). `server.c` reads the same lines from the stats copy the end
screen got (`take_battle_stats`: Time Played and Turns Played from the host's record, then the
players by place with Wins, Loses or "-", in `0x100ed2e0`'s order) and draws them over the main
menu once the end screen has gone, laid out like the engine's screen at 640×360
(`draw_battle_stats`: a 240 px title bar, a 210 px column, 19 px rows, "Next" on the left soft
key; scaled with the screen). OK/Enter or Back/Esc closes them once they have been on screen for
0.5 s and 8 frames (a second press meant for the end screen does not; the frames count for a slow
device, where such a press is handed over late), else they close after 10 s on screen; F5 closes
them and opens the picker as usual. Meanwhile no key reaches the menu (a key that comes before the
next tick turns them on itself) and `rg_host_can_start()` is 0, so `host=auto` and the Android
HOST button wait. A host whose main menu is not back within 30 s of the match gets none. They come
only after a match this player hosted: not in single player, not after a match it joined (the
engine's own screen) and not in test mode (rgtest, the oracle). The log shows
`host: battle stats: 0:18, 1 turns, Host Wins, Player2 Loses` with the end screen, then
`battle stats shown (N ms after the match)` and
`battle stats closed (key|time|F5: hosting, N ms on screen)`.

Engine bug fix (every game, host or client): `PlaceTileUIState::enter` (`0x100b2c20`) sets the
state's tile-layer grid (`this+0x84 = this->layer(2)`) only for players still in the game, but
`update` (`0x100b5df0` -> `0x100b5290`) copies board snapshots into it for everyone. A player who
had surrendered (player state 5) therefore wrote through an uninitialised pointer: a crash at
`0x100b5311`/`0x100b5325` or a silently corrupted heap (black screen), seen for the last player to
surrender in 3-4 player games. Both early exits of `enter` now set the grid first.

Second engine fix (same place): the online user object (context service 0x39, vtable
`0x1017b020`) belongs to the app context, yet a casino room also puts it in its member map under
the player id from the profile (`0x10047573`). Leaving the room removes only the current id
(`0x100482c0` -> `0x1000aee0`) and then deletes every remaining member (`0x10094e50`). When the
id had changed between casino visits (our casino used to hand out a new id per join, so after any
match), the stale entry deleted the context's user object; the next tick after a dropped
connection called through it (`0x100ecf90`) and the client crashed a few seconds after losing the
relay. The member delete at `0x10094eac` now skips the context's own object, and the casino keeps
a player's id per nickname (`player_id` in `server/src/casino.rs`), which alone also avoids it.

Verified on one PC (`cargo x lan-test 2|3|4`, first with the Java build, since then with the
native one): 2-, 3- and 4-player matches start; boards, items, heroes and health stay identical on
all screens over many rounds; a client quitting mid-match leaves the host running; when the
players surrender one by one every client reaches the win screen, Battle Stats and the casino; the
host then hosts again and "Play Again" starts the next match. The host's chosen hero is the one
every screen shows, and the host's nickname appears in Battle Stats. Native host ↔ native client
(the client killed mid-match and back in its seat on both screens), LAN discovery with the
in-game relay, and Android host ↔ desktop client over the public server are verified too. If
the host quits, the match ends for everyone (see "When the host's link drops").

### Choosing a game

Since 2026-11-25 the player picks the hosted game and its host starts it. Games say
`"pick":true` in `hello`; the relay then seats them by itself only in a game from their own
network (a chooser, `Client.picks`).

* While a chooser waits in Quick Match (the "Players in Match" screen) the relay sends
  `{"t":"games","on":true,"seat":ID,"games":[[ID,"host",hero,seated,seats,home,ask],...]}`
  whenever that changes: up to 20 games with a free seat (or the player's), own network first,
  then the newest, not those whose host sent the player away. `ID` is the host's list entry id
  (900000000 + n), `host` the host's name, numbered like a second player's name while another
  waiting game shows it ("Ann", "Ann2": also the host's entry on the "Players in Match" list),
  `seat` the player's game (0: none), `seated`/`seats` count the other players
  (not the host), `home` 1 = the player's own network, `ask` 1 = its host starts it.
  `{"t":"games","on":false}` once the player no longer waits.
* `native/rt/lobby.c` draws it over the engine's frame (`rg_lobby_compose`, after
  `rg_server_compose`; counts shown include the host). Without a seat: a list, Up/Down and
  OK/Enter/Space/Ctrl send `{"t":"pick","id":ID}` (the relay moves the player there, or resends
  the list when that game is full or gone); Back leaves Quick Match through the engine as before.
  With a seat: a line at the top, Up/Down open the list again, Back closes it.
* A text field that `server.c` or `lobby.c` draws (a hosted game's password) gets typed text the
  way the engine's own fields do, from every host and with no host code of its own: its owner
  opens it with `rg_field_open` and closes it with `rg_field_close` (`native/rt/engine.h` says
  what such a field must do). While it is open `rg_text_field()` is 3 and the characters typed
  go to its `put()`: the desktop's and the browser's keyboard, and on Android the phone's
  keyboard with whole words, as a password keyboard without suggestions when the field is
  `secret` (docs/NATIVE_PORT.md, "Whole words from a soft keyboard").
* The host's relay link gets `{"t":"seats","room":R,"names":[...],"of":N}` whenever its seated
  players change, and `server.c` shows the start panel (state 3, a player seated): START, only
  when all seats are taken, sends `{"t":"start"}` and the relay starts the match as before
  (MATCHED_UP to everyone in it); a name sends `{"t":"kick","name":X}`: that player goes back to
  the front of the queue and is not offered that host's games (this one and the next) for
  exactly 10 minutes; the kick holds for the player's name, and for their address unless that is
  the host's own network. When it runs out, the game is offered again by itself. The panel's
  and the list's keys, releases too, are kept from the engine; the selection stays on the same
  player when the seats change.
* After START the panel shows "STARTING: k OF m PLAYERS ARE IN" without START/REMOVE rows until
  the match runs. The players launched by START are the match's players: one who presses Back
  during the lock or whose connection drops before entering the room is recorded as dropped, and
  their next Quick Match puts them into that match (the host's engine waits for every seat).
* Back/Esc (Android: Back) stops hosting while the game waits: host screen, start panel,
  STARTING. `server.c` clears the acceptor's "listening" byte (+0x18); the LAN host screen's
  update (`0x100ca8d0`) then returns to the main menu, its exit deletes the acceptor and the host
  sends `unserve`; before its match ran on the host's engine (STARTING) with `"abort":true`,
  and the relay sends the players it sent there away at once (4003) instead of after
  `HOST_BACK_MS`. That key, its repeats and its release never reach the engine. Android's system
  Back reaches the game as Esc: the manifest opts out of predictive back
  (`android:enableOnBackInvokedCallback="false"`; with targetSdk 36 the system would close the
  activity instead).
* The relay ignores picks beyond 4 at once, then more than one per 500 ms. The player's own game
  is always in the list, even past the 20th entry. On a LAN relay 100.64.0.0/10 (Tailscale)
  counts as a local network too, and since `Config::lan_home` (the desktop game's own relay,
  `rg-relay --lan`) every game counts as each player's own network, whatever the addresses:
  VPNs such as Hamachi (25.0.0.0/8) or Radmin VPN (26.0.0.0/8) use public address space.
* A game starts only with all its seats taken (no starting with fewer players). Older games are
  seated as before (never in a game whose host sent them away); older hosts' games start when
  full. `cargo x lan-test N` waits for "host: N of N player(s) seated" and presses Enter in the
  host's window (rgtool posts keys to the window itself: `keys --pid=N` reaches the game without
  the focus).

### Games with a password

Since 2026-12 a host can give a game a password: only a player who gives it gets a seat. The
host sets it in the picker (Down to PASSWORD, OK: `native/rt/prompt.c`; empty: none); the game
remembers it like the player count (`rg_host_set_password` / `rg_host_password`: desktop and
Android `host_password=` in `revived.ini`, the browser `localStorage` `rg-host-password`).

* A password is 6-12 letters and digits, any case: the relay keeps it in capitals and compares
  capitals (the game's font has capitals only, keyboard layouts differ, and a game pad or the
  touch controls enter it letter by letter). At least 6 (`PW_MIN`): with the limits below a game
  hears about 1,800 wrong guesses an hour at most, so a 4-digit PIN would fall within hours,
  while 6 letters and digits (36^6, 2.2 billion) hold for decades. `serve` carries it as `"pw"`
  (waiting and `running` alike); an empty or null `pw` is none; anything else is refused with
  `{"t":"error","op":"serve","room":R,"code":"bad_pw"}` and the game is not offered.
* The host's game takes the password it is given (`revived.ini`, `--host_password`, the
  browser's storage) by the same rule, blanks around it left out. One that is not a password is
  not taken for none: no game is offered until the host sets another (the waiting panel says
  "THE PASSWORD IS NOT VALID", the picker "PASSWORD: NOT VALID", the log "host: the password
  given for hosted games is not 6 to 12 letters or digits …", the password itself never), and it
  stays where it was given until then.
* The relay's `welcome` says `"lock":true` (it keeps games with a password). The host's game
  sends a serve with a password only after that welcome; from a relay without it (an older one,
  which would seat anyone) it offers nothing: "THE SERVER CANNOT KEEP A PASSWORD", and the log
  says "host: the relay … cannot keep a password: the game is not offered".
* Games that know passwords say `"lock":true` in `hello`. Their `games` entries have two more
  fields, `[ID,"host",hero,seated,seats,home,ask,lock,back]`: `lock` 1 = it asks for a password
  (a padlock in the list, `*` in `font.c`), `back` 1 = the player's own held seat in a running
  match with a password (below). Older games are never offered a game with a password, and a
  pick of its id by an older game only resends their list.
* `{"t":"pick","id":ID,"pw":"…"}` picks it. A missing or wrong password, or one sent too soon
  after wrong ones, gets `{"t":"pick_refused","id":ID,"code":"password"|"slow","ms":N}` (`ms`:
  how long to wait, for `slow`); the list stays as it was, and the joining game asks again
  ("WRONG PASSWORD - TRY AGAIN", "TOO MANY TRIES - WAIT N S"). The comparison takes the same
  time whatever the password (it runs over PW_MAX bytes and never stops early). Only a waiting
  game's id and the player's own way back are asked for a password: a pick of a running
  match's id (not the player's way back) is answered like one for a game that is gone, so it
  tells nothing about a guess.
* Wrong passwords: 5 at once, then one per 2 s per connection; 10 at once, then one per 5 s
  per network (an IPv4 address, an IPv6 /48), whatever the connection: a new one does not start
  afresh; and 30 at once, then one per 2 s per game, from everyone (guesses spread over many
  networks gain nothing). A /48, not a /64: a home or a server is commonly given a /48 or a
  /56, whose /64s would each guess on their own; IPv4 users behind one carrier NAT share far
  more already. While it is too soon even the right password is refused (`slow`), so guessing
  faster learns nothing. The game's limit does not hold back a network's first three wrong
  passwords for that game (`Guesses::fresh`); they count for it all the same, so it may run
  ahead. Others guessing from many networks thus cannot keep out a player who gives the right
  password, nor one who mistyped it twice; one whose network guessed wrong three times waits
  like the guessers. (A game keeps count of 1,000 networks; more are held back from the start.)
  A pick without a password is not counted. (Picks themselves: 4 at once, then one per 500 ms.)
* No way around it. The casino never seats anyone in such a game by itself: not at home, not an
  older game, not on a LAN relay (`lan_home`). Its room admits only the connections the casino
  sent there after the password (`Casino::may_enter`): `create`/`join`/`move` by name gets
  `{"t":"error","op":…,"room":R,"code":"not_found"}` (what a room that is not there gets:
  a name cannot be tried out), also under a dropped player's name, and the room is not in
  `rooms`.
* No one makes a hosted game's room (`HOST_…`, or a room a game serves) by its name: only the
  players the casino sends there do (`Net::expected`); the others get `not_found`. Otherwise,
  after a relay restart, a stranger who knew a running match's name could sit in its room when
  the host's game serves it again, and hear the players who gave its password. A `serve` does
  not take over a room players made by another name, nor the lobby (`taken`). What is left:
  after a relay restart whoever serves a running match's name first holds it (the relay keeps
  nothing to tell the host apart; the host's game keeps trying and its players are not sent
  back), but the name can no longer be found out by asking. The stranger cannot name the seals
  of the seats given with resume tokens, so a held seat it names with a seal goes to no one. It
  can name seats without seals, as an older host does: those then go by name, and it draws their
  players, token or not, as before resume tokens (see "Resume tokens", what is left).
* Going back into such a match: a game with resume tokens (below, "Resume tokens") goes back
  with its token, under any name and without the password: the token was given only to a
  player the password let in, it cannot be guessed, and a game restarted after a crash no
  longer has the password it gave. Older games: Quick Match does not send a dropped player back
  by name (a name alone would take the seat). Their next list (a game that knows passwords) has
  the seat first, `back` 1, picked with the password like a game; the joining game remembers
  the passwords it gave in this session and picks a way back by itself. An older game under that
  name stays in Quick Match. A relay that restarted learns the password again from the host's
  `running` serve (`adopt`). Someone who logs in under the name of a dropped player whose game
  is older keeps that player out: the player comes back as `Bob2`, and the held seat goes by the
  name (no one gets it, the squatter neither). A seat given with a token has no `back` entry at
  all (the squatter's list does not show it) and waits for its token: the real player, back as
  `Bob2`, shows the token and Quick Match sends them straight into the seat.
* Play Again: the host's next game has its password again; the joining games send the one they
  kept for that host when the player picks it.
* The password is never logged (the relay logs "with a password" and "gave a wrong password";
  `--log-packets` logs binary frames only; the games log "with a password"), never sent to other
  players, and is in no `games`, `rooms` or `status`. It travels in the clear on `ws://` (LAN
  relays, the port-80 fallback) and is kept in plain text in `revived.ini`: it keeps strangers
  out of a game, it is no account password.
* Tests: `server/tests/edge_password.rs`: the cases above, and a randomized run that checks after
  every step that no one got a seat, a room or a match with a password without giving it, older
  games saw no such game, no password reached anyone or the log, and wrong guesses kept to the
  limits (`RG_FUZZ_SEEDS`, `RG_FUZZ_STEPS` make it longer). `cargo x lan-test 2 --password=PWTEST`:
  the host offers it with the password, the joiners type it (`--keys=…,17500:TEXT=PWTEST`, and
  `cargo x keys "RETURN,TEXT=PWTEST,RETURN"` posts it as characters: posted keys would type what
  this PC's keyboard layout makes of them, a Slovak layout's digit row gives accents).
* The prompt (`native/rt/prompt.c`) is a text field of the game's own (`rg_field`, above:
  letters and digits, at most 12, `secret`): on Android the phone's keyboard comes up as a
  password keyboard without suggestions. It keeps the case it was typed in (the keyboard's copy
  of the text must match it) and shows and answers capitals. OK takes 6 or more characters (the
  host's prompt also none); fewer: "AT LEAST 6 LETTERS OR DIGITS". Without a keyboard Up/Down
  show a letter and Right takes it. OK is Ctrl (Android's action button, the game pads): the
  prompt answers when it is let go with no other key between, so a desktop's Ctrl+V or
  Ctrl+Backspace does not send a password half typed. On Windows AltGr comes as LeftCtrl +
  RightAlt: the desktop game hands no Ctrl (OK) for it. The box (rows 232-311 at 360 rows) covers
  the lines of the picker or list under it.
* Verified (2026-12-14, against a local relay running this code): Android (emulator, Gboard)
  and the browser joined a protected game hosted by the desktop game, and the desktop game
  joined protected games hosted by Android and by the browser. The joiners saw the lock. A wrong
  password got WRONG PASSWORD (desktop, Android and browser joiners), a too quick retry TOO MANY
  TRIES (desktop), and cancelling left the player unseated. The right password, in any case,
  seated the player and the match ran. The host's password was kept (`revived.ini`,
  `localStorage`), shown on the waiting and start panels, and in no log. An older relay never
  got the protected game (the host says THE SERVER CANNOT KEEP A PASSWORD), and a game from
  before passwords was never seated in one. After the fixes of the same day (6 characters, the
  network's first three wrong passwords, `not_found`, the Ctrl tap, a password given that is not
  one), again against a local relay: the desktop joiner got WRONG PASSWORD, then AT LEAST 6 for 5
  characters, then was seated with the right one answered by a Ctrl tap and played; an open game
  and `lan-test 2 --password=…` ran; a host given `a!b c` offered nothing (THE PASSWORD IS NOT
  VALID, PASSWORD: NOT VALID) until a password was typed in the picker; the Android prompt over
  Gboard showed its lines apart and covered the picker's lines.

### When the host's link drops

* The host's relay link reconnects every 2 s and serves the same room and key again. The relay
  takes the room over for a `serve` with the same `key`: the new connection becomes the room's
  server, an old connection still present is closed (WebSocket close 4002, "replaced") and the
  waiting game keeps its seats. Another key, or none, gets `taken`: an older host without a key
  does not get its started match back either (anyone could serve that name), its players are sent
  away after `HOST_BACK_MS`. The room of a started match whose host left stays until then, also
  when it is empty.
* Once the match runs the host serves it as `{"t":"serve","room","key","running":true,
  "held":[names],"seals":{name:seal}}`: never listed as a waiting game (also after a relay restart; older hosts
  without `running` are listed again then). While the host's link is down, its engine holds the
  seats of its relay players; when the link comes back, the relay closes those players (4004,
  "host back") and records them as dropped, so their next Quick Match puts them back in (a seat
  given with a resume token: when the player's game shows the token again, which it does on
  every login); one who already waits in Quick Match is sent back at once. A `running` serve the relay does not know
  (a restarted relay, or the host came back after `HOST_BACK_MS`) is taken as that match: the
  `held` names (up to 8, each once in any case) are recorded as dropped from it and go back in
  the same way; a held seat that `seals` names (it was given with a resume token) waits for that
  token instead, and the players who showed it on this relay before are told `resumed` and sent
  back. Each held name's seal is looked up in `seals` by that name (any case); other entries are
  ignored, however many there are, so none can push a held seat's seal out.
* If the server of a started match leaves and does not come back within 15 s (`HOST_BACK_MS`),
  the relay closes every player of that room (4003, "host gone"); their engines show "connection
  lost". The relay never forwards game packets (channel 0x16) between the players of a served
  room: after the host died, the clients answered each other's packets endlessly and each received
  packet used up a JNI slot until the table was full (`native/rt/jni.c` now makes classes and IDs
  once and reuses local references in a ring: the engine never deletes them, a JVM drops them
  when the native call returns).
* A `hello` with the name of a connection that is still in a match, from the same address, takes
  that connection over (a restarted game keeps its name and goes back in), as does any `hello`
  for a connection that has been silent for a while. Not by address a connection that holds a
  seat given with a resume token (one home, a carrier's shared address, every game of
  `cargo x lan-test` on 127.0.0.1): its restarted game gets another name and takes the seat back
  with its token, which closes the old connection.
* A stalled uplink does not freeze the match. `link_send` only queues the frame; each link's
  writer thread sends the queue in order (`native/rt/link.c`; TLS records go out from a copy, so
  the reader never waits for a send). A link whose `send()` gets nothing out for 15 s
  (`SO_SNDTIMEO`), whose oldest queued frame has waited 15 s (a trickling uplink), or that has
  more than 2 MB waiting ends like any dropped link (above: seats held, reconnect, rejoin). The
  relay reads each client while it writes to it (`server/src/net.rs`: split socket, a writer per
  client); it drops a client whose sends get nowhere for 20 s or that falls 1,024 messages
  behind. Before 2026-12, a host whose uplink filled up blocked its game thread in a TLS send that
  held the lock its reader needed, while the relay, blocked sending to that host, did not read it
  either: the match froze for everyone. Until the kernel's send buffer is full (tens of KB, minutes
  of game traffic) a silent uplink is not seen by the game; the relay drops a host it has not heard
  from for 60 s, and the host reconnects.

### LAN relay (no setup)

With `server=auto` (the default) nobody types an address (`native/rt/link.c`): a game hosted on
this network if there is one, else the public server; without internet the host's game runs the
relay itself.

* Hosting (`relay_for_hosting`): `online` → the public server; `auto` → the public server if it
  answers `GET /status`, else this device's own relay; `lan` → the own relay. The desktop game
  runs that relay **in-process** (`native/desktop/src/lan.rs`: the `rg-server` library, the same
  Rust server as the public one, on TCP 8787 (HTTP `GET /status`, WebSocket `/ws`) plus a UDP
  discovery responder on 8787), started on first use and ending with the game. If 8787 is taken
  by another relay (`/status` answers), that one is used; by anything else, hosting fails with a
  message in the status. Android has no relay of its own: it hosts on the public server.
* Joining (`relay_for_joining`, at login): `auto` broadcasts `RGR-DISCOVER 1` (UDP 8787) to every
  interface's broadcast address, 255.255.255.255 and 127.0.0.1 each second for 2.5 s; hosts answer
  `RGR-HOST 1 <port> <waiting hosted games> <host nick>`. A host with a waiting game wins;
  otherwise the first answer, 1.5 s later. Nothing found → the public server. `lan` searches up
  to 20 s and fails with the engine's "cannot connect" error; `online` skips the search.
* Windows Firewall asks once, on the host only (inbound TCP/UDP 8787 for `ResetGeneration.exe`).
  If that prompt was cancelled (Windows then adds inbound Block rules for the exe, which win over
  any Allow) or the rule only covers the other network type, clients time out. `LAN-Setup.exe` in
  the Windows release (`tools/lan-setup`, asks for elevation) removes those Block rules and allows
  TCP/UDP 8787 from `LocalSubnet` in every profile (rule group "Reset Generation Revived";
  `--remove` deletes it). A third-party firewall (ESET, Norton...) replaces Windows Firewall and
  drops the connections silently; a VPN client can hide the PC too.

A manual `server=ws://…` works everywhere (a relay you run yourself, see "Running a server").

Test aids (desktop game): `--keys=T:KEY,...` presses keys T ms after start (`ESC`, `RETURN`,
`UP`/`DOWN`/`LEFT`/`RIGHT`, `SPACE`, `CTRL`, `F5`, or a hex AWT code; `T:TEXT=abc` types abc),
`--window_x=`/`--window_y=`, `--scale=1`, `--log=PATH`, `--nickname=`, `--host=auto`,
`--host_players=N`, `--host_hero=NAME|RANDOM`, `--host_password=X` (empty: none);
`RT_NET_DEBUG=1` logs every packet and relay message.

### Dropped connections and going back into a match

A client whose game crashed or lost the network can go back into the match it was in: start the
game again (or choose Quick Match) — at any time while the match runs; there is no time limit.
A game with resume tokens (below) goes back under any name, an older one with the **same
nickname**. Meanwhile the match goes on; that player's turns time out.

What the engine does on its own is not enough. Its acceptor is polled all match long and the
per-connection handshake (`0x1000d8c0`) takes a late joiner in, but always as a **new** player:
next free key (`0x10023f40`) and seat (`0x10024c60`). A player who came back to a 3-player match
became player 4, with no base and no hero, and crashed on their first move (`0x100b4a90` finds no
hero entity). Giving them the old key and seat is not enough either: once the engine has seen the
connection drop (leave command, `0x1005c530`) it sends that player nothing more. So the host holds
the seat instead (`native/rt/server.c`):

* Relay: `player_left` carries `lost: 1` when the connection dropped (not a normal leave or a
  surrender). The host then does **not** tell the engine: the session stays "connected" (sends to
  it are dropped) for as long as the match runs (`HOLD_MS` = 0: no limit; a positive value would
  close it after that long, and the engine would see the leave). A
  served room is kept while its host serves it, even with no members (in a 2-player match the
  only client's drop emptied it: the player came back into a new room without the host); it
  goes at `unserve`.
* Casino (`server/src/casino.rs`): a hosted room becomes `running` when its players are sent
  into it; a player whose connection drops in it is remembered in `dropped` with the time (a
  seat given with a resume token: its pass waits for the token instead, never for the name). Their
  next Quick Match request (case 9), at any time while the room is served (`rejoin_ms: None`;
  `rg-relay --rejoin-secs N` would set a limit), is answered as usual and then starts a one-player match into that room instead of queueing. `unserve` (the host's listener
  closed: match over) forgets the room.
* Host side (`track_seats`): a new connection with the same seal as a held session (a seat given
  with a resume token; `player_joined` carries it), or, for seats without one, the same name,
  gets its old seat (preset in the pending join, so state 3 skips the seat search) and key (hook on
  the key allocator `0x10023f40`). The handshake sends the battle state on the new connection;
  then the held session takes over the new relay player id (the engine keeps using its old
  connection object for that key: `0x1005c340` does not register a key twice).
* The handshake also dispatches a join command (type 0xc) for the player. Applied to a player
  who is already in the game it replaces their player object (`0x10010010`, game+0x14 -> +0x2c
  by seat) and record (`0x10027450`, game+0x1c -> +0x10 by key) with empty ones, on every
  machine: the others crashed a minute later (`0x1004a0f4`). The host hooks the server
  controller's dispatch (vtable `0x101779a0` slot 9) and sends that one command only to the
  player coming back; the host's game does not apply it.
* The player coming back needs it (their screen stays black without it), but must keep the
  objects from the battle state, or their game dies a few minutes later. So every game (not
  only a host) replaces the client's join handler (vtable `0x10188d18` slot 0x58, `0x100e16a0`)
  with a stub in `native/rt/server.c`: for a key and seat the game already has, the old objects
  are put back.
* Battle Stats' "Time Played" is the player record's end minus start (`+0x13c`, `+0x138`, ms on
  the engine clock `0x100edc60`, which starts with the process). The battle state carries each
  record's elapsed time and its loader sets start = now - elapsed (`0x100273b2`): in a game
  restarted to come back that is before its clock began, and the screen's unsigned compare
  (`0x100ed448`) showed 0:00. A hook there compares the elapsed time instead (every game).
* Relay `hello`: names are unique per server, so a restarted client used to become `Player22`
  while its old connection was still open (a crash or a frozen PC leaves a half-open TCP
  connection that only the 60 s idle timer closes). A connection with the same name that has
  sent nothing (not even a ping, every 15 s) for `STALE_MS` = 20 s is now closed first, so the
  player keeps their name and the casino finds them.
* Host: the engine never destroys connection objects, so session slots are never reused
  (`MAX_SESS` 4096; it was 64, which a long-running host could use up), and nothing is sent on a
  closed session.

### Resume tokens

A name is no proof: anyone may log in as `Bob`. Since 2026-12 a seat goes back to its player by a
secret the relay gave that player's game when the match started, whatever their name then.

* Who: a game says `"resume":true` in `hello`, a relay `"resume":true` in `welcome` (every
  welcome: a host's game learns it there too). A game sends tokens only to a relay that said so.
* When a hosted match starts (its room served), each player whose game said `resume` gets
  `{"t":"seat","room":R,"token":T}` before the LOCK that sends it there: `T` is 128 random bits
  from the OS (`getrandom`), 32 lower-case hex digits. The relay keeps only its seal,
  `SHA-256("rg-seat-v1\n" + room key + "\n" + T)` (`casino::seal`), bound to the match (the room
  key) and the seat (its name in the match). The host's engine learns the seal, never the token:
  `player_joined` carries `"seal"` (64 hex digits) and, as `name`, the seat's name (older hosts
  know the seat by it).
* The game keeps the token (`net.c`, at most 4, 12 hours, per relay URL) and its frontend stores
  it like the host password: desktop `resume_<nickname>=` in `revived.ini` (per nickname: games
  started from one folder share the file), Android `resume=` in its `revived.ini` (written to a
  new file and renamed over it), the browser `localStorage` `rg-resume-<nickname>`. Entries are
  `<unix time>,<room>,<token>,<relay url>`, joined by `;` (`rg_net_resume` / `rg_net_set_resume`).
* After every welcome that says `resume` the game sends `{"t":"resume","room":R,"token":T}` for
  each token it keeps for that relay, before the engine's first request. The relay compares the
  seal in constant time and answers `{"t":"resumed","room":R}` only for a seat of that match
  (nothing at all otherwise). Its next Quick Match request (case 9) is answered as usual and then
  sends it into that seat: no list, no password, no `back` entry. The casino id is the one the
  seat had (the players' screens know it), unless someone else has it now.
* If the seat's old connection is still there (a game restarted faster than the relay saw the old
  link drop), the token closes it (4002, "replaced"); the host's engine holds the seat as for a
  dropped player and gives it to the token's connection.
* A seat given with a token is never given by name, neither in an open game nor in one with a
  password: a dropped token seat is not recorded in `dropped`, a started hosted match admits only
  the connections the casino sent there (`Casino::sent`, `may_enter`), the host's `track_seats`
  matches a held seat with a seal only to the same seal (`same_seat`), and a `hello` does not
  take over a token holder's connection by its address. A stranger who logs in under the
  player's name gets no seat, no `back` entry and no room; the real player, back as `Bob2`, gets
  the seat with the token. A stranger under that name does not get the seat's casino id either.
  Older games' seats go by name as before (their only way back).
* The same connection keeps its seat without showing the token: Back or Quick Match on "Game
  starting" (before it got into the room) puts it back into the seat with its next Quick Match,
  as for an older game.
* Until the player's game has shown it got the token (its LOCK answer after the `seat`, entering
  the room, or showing the token), a drop also keeps the old way back by name: a `seat` sent to a
  connection that was already dead (a phone that lost its network while waiting) never reached
  the game, and the seat must not be lost for the whole match. Such a seat goes to whoever asks
  under that name first, as an older game's does (a stranger who waits for it under the name in
  an open game gets it); the window is normally milliseconds (the LOCK answer follows the `seat`
  at once). It is not bound to the player's network: a phone that lost it usually comes back on
  another one, which is the case this way back is for.
* A game with a password: the token alone takes the seat back, without the password. The relay
  gives a token only to a player the password let in, 128 random bits are not guessed, and a
  game restarted after a crash no longer has the password it gave (it keeps it for the session
  only): asking for it again would fail exactly the players the way back is for.
* A normal leave (surrender, match over: the relay's `left` with the room) ends the token; the
  game forgets it too. A match whose host is gone (4003) ends it on the relay; the game's entry
  stays unused until it expires. A wrong token, one for another room, or a malformed one gets
  nothing, not even an answer; a connection may send 8 `resume` (`RESUME_MAX`) and 4 are
  remembered (`CLAIMS_MAX`). That only bounds the work: 128 random bits are not guessed (2^128
  tries for one seat), so no limit across connections is needed. Seals are compared in constant
  time (`same_seal`).
* Tokens are never logged (`--log-packets` logs binary packets only; the relay logs "has a seat
  waiting", the game "comes with a resume token") and never sent to anyone but their player; the
  host's engine and the other players get the seal at most. A game does not ask for tokens over a
  `wss://` address that fell back to plain `ws://` (`link_fell_back`: port 80 when TLS fails,
  which anyone on the path can cause by blocking 443): its seat then goes by name, as with an
  older relay.
* Relay restart: the host's `running` serve names each held seat's seal (`"seals"`), so the new
  relay waits for those tokens (`adopt`); players who showed a token before the host came back
  are told `resumed` and sent in when it does. The host's relay link dropping and coming back
  changes nothing (the passes stay with the room; the host keeps the seals with its sessions).
* Compatibility: older games (no `resume`) keep the way back by name; an older host works with a
  newer relay (it matches the seat by the `name` the relay gives, the seat's); a newer game
  with an older relay (no `resume` in its welcome) sends no token and goes back by name, and a
  newer host then matches by name only.

Verified 2026-12-14 on one PC against a local relay, behind a proxy that cut one player's
connection: in a `lan-test 3` match a joiner's link was cut and its game quit; another game from
its own folder logged in under that name and Quick Match found no game for it; the restarted
game logged in as `Player32`, Quick Match sent it straight into its seat (same key, seat and
casino id, on every screen) and the match ran to Battle Stats, after which the stored tokens
were gone. The same in a game with a password (no password typed on the way back) and with the
browser as the player (the page closed and opened again, the token in `localStorage`). And
after a relay restart under a running match (the test relay stopped and started on the same
port): the host served the match again with its seals, and the player, back through the lost
connection dialog and Quick Match, went into its seat by the token. With the relay before resume
tokens the new games asked for none and a restarted player went back by name, as before. No log
held a token.

What is left:

* An older game's seat goes by name: someone who logs in under that name first keeps the player
  out (see "Games with a password"). So does a seat whose token never reached the game (above).
* A player who comes back without the token (another device, cleared browser storage, a
  desktop nickname changed: the token is kept per nickname) cannot get the seat back; it stays
  held until the match ends. So does one whose game crashed in the frame between getting the
  token and storing it.
* After a relay restart, whoever serves a running match's name first holds it (see "Games with a
  password"). The stranger cannot name the seals, so a held seat it names with a seal goes to no
  one. But it can name seats without seals, as an older host does: those go by name, and it
  draws their players, token or not, as before resume tokens. Refusing the way back by name to a
  connection that showed a token for that room would close this, but would also strand token
  holders behind an older host after a relay restart; it waits until older hosts are gone. A
  host-side secret does not fix the first-serve rule cheaply: the host already has one (its
  `key`), but a restarted relay has nothing to check it against. Something that survives the
  restart would have to vouch for the host (a file on the relay, or the players' games carrying
  a hash of the host's key next to their token), and `serve` would need a provisional owner that
  a later, proven host replaces; it would still protect nothing while the stranger comes first and
  the players' games are older.
* An older host's serve after a relay restart has no seals: its seats go by name.
* Tokens travel in the clear over a `ws://` address set on purpose (LAN relays, a local relay)
  and are kept in plain text (`revived.ini`, `localStorage`), like the host password.

Client login state (`native/rt/net.c`): the engine logs in with `login()` and never calls
`startLoginScreen()`, which is what reset `loginErrorState`/`loginCancelled`. One failed attempt (no host found yet, a dropped broadcast) therefore made every later attempt report
"cannot connect" (and a logout made them report "cancelled") until the game was restarted. A
login request now clears both. A lost connection (`handleError`) also clears the queued actions
except a logout, so a half-finished join cannot run on the dead socket.

## How online worked in 2008–2010

Nokia **SNAP Mobile** (N-Gage Arena) provided accounts, named game rooms and per-room "game
servers". RedLynx's Java glue (`com.redlynx.mt.snapmobile`) exposes rooms and packets to the
native engine; everything above that — the engine's **MT** networking layer, the casino
(matchmaking) protocol, seating, and the match itself — is in the engine DLL.

```
engine MT layer ──JNI──► SNAPMobileClient (Java)  ──►  SNAP server: rooms, game servers
                         replaced by: native/rt/net.c ──WebSocket──► our relay
```

### Engine-facing contract (unchanged)

Engine → host (`NativeSNAPMobileInterface`): `init`, `startLoginScreen`, `getLoginScreenStatus`,
`login`, `logout`, `isLoggedIn`, `createRoom`, `joinRoom`, `moveToRoom`, `leaveRoom`,
`send(len)` (bytes in the shared 2 KB buffer), friends/presence calls.
Host → engine (`NativeSNAPMobileEventListener`): `onArenaLoginCompleted/Cancelled`,
`onConnected` (joined a room), `onDataReceived(len, room)`, `onDisconnectedFromGameRoom`,
`onDisconnectedFromNAF`, `onFriendList`, ….

## Relay protocol (ours)

WebSocket at `/ws`. Text frames are JSON control messages, binary frames are game packets.

| Client → server | Server → client |
|---|---|
| `{"t":"hello","v":1,"name":"Nick"}` (games: `"pick":true,"lock":true,"resume":true`) | `{"t":"welcome","id","name","lock":true,"resume":true}` (name made unique; `lock`: keeps games with a password; `resume`: gives resume tokens) |
| `{"t":"create"\|"join"\|"move","room":"X"}` | `{"t":"joined","room","members":[…]}` or `{"t":"error","code":"not_found"\|"full"…}` |
| `{"t":"serve",…,"pw":"PW"}` (a host's game with a password) | `{"t":"serving","room"}` or `{"t":"error","op":"serve","code":"bad_pw"}` |
| `{"t":"pick","id":ID,"pw":"PW"}` | a seat (a new `games`), or `{"t":"pick_refused","id","code":"password"\|"slow","ms"}` |
| `{"t":"leave"}` | `{"t":"left"}`; others get `peer_joined` / `peer_left` |
| `{"t":"ping"}` | `{"t":"pong"}` |
| (a hosted match starts) | `{"t":"seat","room","token"}` to each player whose `hello` said `resume` (see "Resume tokens") |
| `{"t":"resume","room":R,"token":T}` (after a welcome with `resume`) | `{"t":"resumed","room"}` for that match's seat, else nothing |
| `{"t":"serve",…,"running":true,"held":[names],"seals":{name:seal}}` (a host, match running) | the host's engine gets `{"t":"player_joined","pid","name","seal"}` (`seal` for a seat given with a token) |
| `{"t":"rooms"}` | `{"t":"rooms","rooms":[…]}` |
| binary packet (≤ 2048 bytes) | relayed in order to the other room members — except in `CasinoSystem` |

Rooms hold 4 players; `CasinoSystem` is a permanent lobby (1,000) whose packets go to the
casino bot instead of other players. The bot behaves like an MT peer: it opens with a
transport hello (channel 2 `00`) and the keep-alive frame, accepts the client's hello (`20`),
answers its pings and pings every 10 s. Without the hello the client never starts its own
keep-alive and drops the connection ("Connection lost") 20 s after entering the casino.
Because the greeting follows right behind `joined`, the clients enter a room on their WebSocket
reader when `joined` arrives (the reader in `native/rt/net.c`),
not on the action thread after the request returns: a greeting that won that race was dropped
as "not in a room", and the client then lost the casino 20 s later now and then (typically
when coming back to the casino after a match).

**Room greeting.** The engine only starts talking in a room after the room's server has
spoken. Plain rooms: the relay sends each joiner one frame (`05 00 01 20 4e 00 00`).
Matchmade rooms get a `GameRoom` bot that greets like the casino bot (channel 2 `00` +
keep-alive) once all players sent there are present (max 10 s), because the engine's
handshake packets are lost on players who have not joined yet. A player who left during the
lock is not waited for (they come back later through Quick Match and are greeted at once).

## The engine's wire format (reconstructed)

Inside a game packet: one or more frames `[u16 length][u8 channel][payload]`, little-endian.

| Channel | Use |
|---|---|
| 1 | keep-alive: `u32 20000` on join (peer timeout, ms), then 1-byte sequence pings |
| 2 | transport control: `00` = hello on join, `20` = accept, 1-byte ping replies (same sequence) |
| 3 | key/value "command": session hello (`name`, `pid`, `passwd`, `roomname` = room URL, …) |
| 0x11 | casino-system messages |
| 0x12 / 0x13 | messages to a matchmaker / friendly casino |
| 0x15 | seating in a game room (`SEAT_RESERVE`/`SEAT_TAKE`/`SEAT_LEAVE` + `u32` player id) |
| 0x16 | the game protocol: client ↔ authoritative game server (see below) |

Casino messages: `[u8 type][u8 action]` + fields; type 0 REQUEST, 1 RESPONSE, 2 EVENT; the
42 actions are in `server/src/casino.rs`. Strings are the engine's string object
`[u32 refcount|flags][u32 length][u32 capacity][bytes]` (flags bits 28–30 = 2: UTF-16).
Key/value maps: `u32 count` + key/value string pairs. A generic RESPONSE is `[u8 result
(0 = OK)][u32 value]`.

Messages the bot handles (the engine's deserializers are the reference; addresses are in the
engine DLL):

| Message | Layout |
|---|---|
| REQUEST `CASINOSYSTEM_LOGIN` | `u32 1`, string `"Reset Generation v. 1.1.3"` |
| RESPONSE login | generic + profile map + `u8 1` + casino descriptor |
| profile map | `id`, `name`, `fameLevel`, `heroType`, `random` (the client crashes on a missing key) |
| casino descriptor | `u8 kind` (1 matchmaker, 2 friendly), `u32 id`, 3 × `u32`, string name |
| REQUEST `CASINO_ENTER` (ch 0x12) | `u32 casino id` → RESPONSE generic + profile map + casino descriptor |
| REQUEST `CASINO_MATCHMAKING` | string hero (`PLUMBER`…), string random (`FALSE`) → RESPONSE generic + `u8 n` + profile maps of the players already waiting |
| EVENT `CASINO_ENTER` / `CASINO_MATCHMAKING` (8 / 9) | string id + profile map. 9 adds a player to the waiting screen's list (the screen exists while queued); 8 registers it in the client's casino, where the seating events look ids up |
| EVENT `CASINO_CANCEL_MATCHMAKING` (10) | string id: removes a player from the list |
| REQUEST `LOCK_PLAYER_IN_GAME` (29, ch 0x11) | `u32 0` → "Game starting…"; the client answers RESPONSE 29. `UNLOCK_PLAYER_FROM_GAME` (30) shows "matchmaking failed" |
| EVENT `CASINO_MATCHED_UP` | string casino name, table: string room, string address, `u8`, `u8`, `u32` players, settings (`u8 0`, `u8`, string address, `u8`) |

The address is an MT URL: `naf://rg.com:80/QM_1?hosted=yes`. The path is the SNAP room the
client moves to; `hosted` decides whether it creates or joins it. (A `room=` query parameter
breaks the client's room check — leave it out.) The login and casino flow also includes
`GET_STATISTICS`, `GET_ACHIEVEMENTS`, `REGISTER_FRIENDS` and `GET_FRIENDLY_CASINO_LIST`,
currently answered with empty OK responses.

## Running a server

The server is one small Rust program (`server/`, binary `rg-relay`: tokio on one thread, about
1 MB of memory). The public instance runs behind nginx on `resetgeneration.rustyapps.com` (`wss://` on
port 443 for the games and browsers, plain `ws://` on port 80 for builds before 2026-11-25 and as
the games' fallback; `GET /status` for counters).

```bash
cargo run -p rg-server --release -- --listen 0.0.0.0:8787    # a server of your own
                                 # --log-packets hex-dumps traffic (pkt: from players, srv: from
                                 # a hosting game; DROPPED: no such player); --match-size N also forms QM_n
                                 # rooms (for rgtest --server); --rejoin-secs N limits going back
cargo test -p rg-server
cargo x deploy           # build for Linux (static musl) and install it on the public server:
                         #   one binary, a systemd unit and an nginx site for the subdomain;
                         #   nothing else on that machine is touched
cargo x deploy-web       # the browser version (dist/web) into /var/www/resetgeneration, served by
                         #   the same nginx site at https://<domain>/ (static, precompressed .gz)
cargo x deploy-status    # GET /status          cargo x deploy-logs [N]    journal lines
cargo x deploy-ssh CMD   # one command there    cargo x undeploy           remove it again
```

The site sends `/ws` and `/status` to the relay and serves the browser version for everything else
(on port 80 only `/ws` and `/status`; the rest redirects to https). `deploy` restarts the relay
only when its binary or unit changed (a restart drops everyone connected). `deploy` reads
`deploy.local.ini` (git-ignored; copy `deploy.example.ini`): host, user, SSH key
(a passphrase can come from a file) and the domain. SSH is pure Rust (russh), no `ssh` needed.

Clients: desktop `revived.ini` next to the program, Android `files/revived.ini` in the app's
storage: `server=auto|online|lan|ws://<host>:8787/ws` (default `auto`), `nickname=…` (default
`PlayerNNNN`, Android `DroidNNNN`). The client speaks `ws://` and `wss://` (`native/rt/link.c`:
TLS 1.2 by BearSSL, which rgtool downloads like a toolchain, trusting the Let's Encrypt roots in
`native/rt/tls_roots.h`). When TLS to the standard port fails it retries `ws://` on port 80, so a
device whose clock is wrong (certificates cannot be checked) still plays; the log says so.

## The game room (done)

Quick Match end to end, as served by `casino.rs` and `gameroom.rs` (first verified with two
`rgtest` clients):

1. `CASINO_MATCHMAKING` → the "Players in Match" screen opens while the player waits; it lists
   the players from the RESPONSE and from later EVENTs 9, minus EVENTs 10 (not the seating
   events). The list may hold entries that are not casino players (the host of a hosted game).
2. Group full → EVENT `CASINO_ENTER` per other member, REQUEST `LOCK_PLAYER_IN_GAME`
   ("Game starting…"), and after every RESPONSE 29 (or 3 s) EVENT `CASINO_MATCHED_UP`.
3. Each player moves to the room (`naf://rg.com:80/QM_n?hosted=yes|no`), is greeted once all
   are present, and sends channel 2 `00`, a channel-3 hello (`name`, `pid`, `roomname`), and
   REQUEST `SEAT_TAKE(pid)` on 0x15.
4. The bot answers RESPONSE `SEAT_TAKE` ok (this creates the client's game session,
   `0x100eb060` → `0x100ead20`) and sends EVENT `SEAT_TAKE` (string id) about every seated
   player to everyone; `SEAT_LEAVE` when a player leaves. Other channels are forwarded.

The clients then wait for the first game-server message on channel 0x16: in a hosted game the
host's engine sends it (see "Hosted games").

## The game protocol (channel 0x16) — reconstructed

Channel 0x16 is **client ↔ authoritative game server**, not peer-to-peer lockstep.

* Framing: each MT message on 0x16 is one bare zlib stream (zlib 1.2.3, standard header,
  stream end required), no prefix. One message per MT packet. Receive `0x1005d100`
  (`conn->vt+0x7c(0x16)`), send `0x1005d1c0`.
* Message header (`0x1000c020` read, `0x1000d160` write), all `u32` LE: id, flag (1), kind,
  sender, N, recipient[N] (player keys, 0 = server), +0x30 (ignored), +0x34 turn, +0x38,
  +0x3c, +0x40, then the kind payload. Kinds 0–16 (2, 11, 13 invalid; table `0x1000c510`).
* Handshake: server M1 = kind 0 blob (`u32 len` + bytes) holding the whole world
  (`0x1003c4a0` dump, loader `0x1003e440`) + `u32` player key; client M2 = player info
  (name, hero, its player object); server M3 = slot; server M4 = battle state + queued events
  → the client is in the match. In-match messages go to the server, which re-addresses them
  and checks state hashes (mismatch → kind 10, `PLAYER_SYNC_ERROR`).
* Producer: only the engine's **server-mode controller** (`0x1000ecd0` ctor, vtable
  `0x101779a0`, per-frame `0x1000ddf0` → state machine `0x1000d8c0`). Sessions attach only
  through `0x1000d730`, called from the "TCP" acceptor `0x100df540`/`0x100df5f0` of the LAN
  host screen `0x100ca920` (listen URL `tcp://:12345`; join `tcp://%s:%u`). Single-player
  builds a controller too (`0x100debf0`, `0x100dea4a`, `0x100dee2d`), so the engine always
  plays against a local server. The DLL imports no socket API, so the `tcp://` transport
  has nothing underneath it in this build. Strings `MT_GAMESERVER`, `MT_HOSTMIGRATION`,
  `hosted`, `server`, `bluetooth` suggest the MT layer knew game-server and host roles.
* Rebuilding the game server outside the engine is not realistic (world and battle formats are
  large), so the engine's own controller runs on the hosting player's machine.

## History: the headless game server (plan "D", Phase 0)

Before hosted games, the plan was a **headless second engine instance** in server mode (the
recompiled engine, no rendering/input) joining the relay room as the game server. Phase 0 proved
that the engine's own server-mode controller can serve real clients; the findings below are what
the hosts (`rghost.dll` then, `native/rt/server.c` now) are built on. The later phases
(launching that server on the host's device, a Cloudflare relay, TLS for Android) were overtaken: the hosting player's own
engine serves the match, the relay is the Rust server, and every build plays through it.

### Phase 0 result (2026-10-17)

`rgtest <dll> <dir> N <out> --realtime --server ws://host:8787/ws QM_1 --keys "250:ESC"` runs the
engine as the room's game server (`native/rt/server.c`); one `rgtest` client in Quick Match
(relay started with `--match-size 1`) receives M1 (world dump, ~2 KB), M3, M4 and shows the match
screen (two castles on the field). Transport findings:

* **No tcp:// and no multi-peer naf://.** The only MT transport in this DLL is NAF (SNAP rooms);
  `tcp://` URLs fail in the connection factory (`0x10118de0`), and one NAF connection is one room
  membership (`send(len)` has no room argument), so one engine cannot serve several players over
  its own transport. Option (c) is what works: create the sessions ourselves.
* **What the controller needs.** The LAN host screen `0x100caa80` (ctor; arguments: context
  `[menuflow+0x10]`, a list of hero ids whose *length* selects the mission, `MissionID` 2..4 in
  `data/levels/maps/*.xml`; an empty list crashes `0x1003fd50`) and its entry `0x100ca920` create
  the controller (`0x1000ecd0`, mode flags 3) and a TCP acceptor (vtable `0x10188b64`). The
  screen's per-frame code calls the acceptor's poll (slot 2, `0x100df540`), which asks a listener
  object (`[acceptor+8]`, `vt+0x4c` accept) for a connection, wraps it in a session (`0x1005d320`)
  and attaches it (`0x1000d730`). The host builds the screen itself: the hook on the menu flow
  constructor (`0x1008f500`, `rt_hook`) yields the flow object, `host_game()` calls the screen
  constructor and the flow's set-screen method (`vt+0x14`). No menu navigation is needed.
* **We replace the acceptor's slot 1** (`setController`, `0x100df500`, which would listen on
  `tcp://:12345`) with a stub that installs a fake listener and sets `[acceptor+0x18]`. The
  listener hands out "HostConn" objects: guest objects whose vtable implements the connection
  methods a session uses: `+0x14` address object (printed only), `+0x18` state (≥ 2),
  `+0x2c` alive, `+0x5c` close, `+0x68` send(channel, ptr, len) (raw bytes, here the zlib
  stream), `+0x7c` recv(channel, flag) (an MT message object: `0x1011f700(msg, capacity)`, with
  the bytes written through its ByteStream at `+0xc`; the *ostream part at +8* has
  `write(buf, n)` at vtable slot 0 = `0x100f3b90`; slot 0 of the primary vtable is a double
  reader). Anything else is a fatal that names the slot.
* **MT framing for large messages** (`mt_packets`/`mt_messages` in `server/src/wire.rs`): a message is
  `[u8 channel][payload]`, cut into packets `[u16 header][bytes]`; header = length | piece << 10;
  the pieces of a split message are numbered 1, 2, … and the last one is 0, so a message that
  fits one packet has piece 0 (the earlier "frames" were this with piece 0). Packet payload is
  at most 874 bytes (the fragmenter cap = MTU 876 − 2 from `initNative`). The shift 10 is derived
  from that cap; the casino connection starts with cap 254 (shift 8), but only the game
  connection is fragmented by us.
* **Relay protocol for the server role** (implemented, tested in `server/tests`): the server says
  `hello` then `{"t":"serve","room":"QM_1"}`; it gets `{"t":"player_joined","pid":N,"name":…}`
  when the player has taken its seat (its client session exists) and `player_left` (with
  `"lost":1` if the connection dropped); binary frames both
  ways are `[u16 LE pid][zlib message]`. The server pings every 15 s (the relay reaps idle
  connections after 60 s). A `join` of a matchmade room that does not exist yet is treated as
  `create` (the client sends `join` for the `hosted=yes` player).
* **Recompiler**: `resolve_jump_tables` now also completes tables Ghidra only partially resolved
  (`0x10010147` had one of its two targets: "indirect call to unknown address 10010153").
  `DEFAULT_HOOKS` / `--hook` add `rt_hook()` calls at function entries.

**Fixed: crash in the first game event** — a recompiler bug, not the event data. Ghidra's P-code for
`BSR`/`BSF` writes 31 (or 0) to the destination when the source is 0, but hardware leaves it
unchanged, and the compiler relies on that (`MOV EAX,-1; BSR EAX,ECX` at `0x1001e10c`). Cells with
an empty piece mask therefore got type 31 instead of "no change"; `fix_bitscan` in the recompiler (`recomp.rs`)
now skips the destination write. Original symptom: shortly after the match screen appears both the
client and the server crash in `0x10018940` (the board's "existing combos" check, called from the
event processor `0x1001dbe0`): it indexes a 5-entry colour table with the cell type, and at that
call every cell of the board reads type 31 (the first two calls, during setup, show normal
boards). Not yet known whether the event data from the server is wrong (host-local player 0 is
also in the match, no input), a recompiler fault in the event path, or a state the single-player
path never produces. Debugging aids: `RT_NET_DEBUG=1` (server I/O, menu events),
`RT_HEAP_CHECK=1` (poisoned free blocks), `RT_CRASH_STACK=1` (rgtest prints host return
addresses on a crash; resolve with `llvm-addr2line` against a `-O0 -g` build of the generated
file, then read the `/* guest-address */` comments around that C line). Also still open from the plan: the host-local player 0 should be removed, the
client's 40 s join window and `hosted` semantics for two players, a headless build without the
menu flow, and the relay's idle timeout handling when the server drops.

### What is still open

* The host-local player 0 in `rgtest --server`, a headless build without the menu flow.

Debugging tools: `cargo x build-native-test --calltrace --trace <hex,…>` then `cargo x
native-test` (or `build/native/rgtest` directly), `RT_LIVE_TRIGGER=<addr>:<n>`, `RT_NET_DEBUG=1`,
relay `--log-packets`. Two `rgtest` clients: `RG_NICK=Alice …` / `RG_NICK=Bob …` with keys
`250:ESC,350:DOWN,400:RETURN,700:RETURN,800:RETURN,900:RETURN` (`--realtime`).
