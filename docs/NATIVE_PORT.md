# Native port: recompiled engine, desktop game, Android APK

The native desktop game (Windows, Linux, macOS) and the Android version run the original x86
engine as **portable C produced by static recompilation** — option C of `ANDROID_PLAN.md`. No
emulator and no JIT: every instruction of `ResetGeneration-Win32-Web.dll` is translated ahead of
time.

```
game/ResetGeneration/ResetGeneration-Win32-Web.dll
   │  cargo x ghidra-export: Ghidra 12.2 headless + tools/ghidra_scripts/ExportPcode.java
   ▼
decompiled/native/pcode.txt        raw P-code of all 476k instructions (local, git-ignored)
   │  cargo x recomp (tools/rgtool/src/recomp.rs; the build commands run it when needed)
   ▼
build/native/gen/rg_gen_*.c        ~11,000 C functions + address→function table (generated)
   │  + native/rt/      runtime: guest memory, dispatch, Win32 + JNI shims, engine glue, online
   │                    client + game host + relay links
   │  + native/host/desktop/host.c + native/desktop (Rust: window, sound)  → desktop game
   │  + native/host/desktop/rgtest.c   headless test driver
   │  + native/android/main.c          NativeActivity host (NDK)
   ▼
ResetGeneration(.exe)  /  rgtest  /  libresetgen.so → dist/ResetGeneration-Revived-<ver>.apk
```

## How the translation works

* **Input is Ghidra P-code**, not x86 decoded by hand: Ghidra's SLEIGH spec gives exact
  semantics for every instruction, including flags. `ExportPcode.java` writes one line per
  instruction and P-code op, plus Ghidra's function entries and switch-table targets.
* **One C function per guest function.** Entries are Ghidra's functions, plus code addresses
  found in data (vtables: 1,271 extra) and in instruction immediates (callbacks pushed as
  arguments). A function's body is everything reachable from its entry without crossing a
  call; code shared between functions is duplicated; a jump into another entry is a tail call.
* **Guest memory** is one flat 4 GB reservation; guest pointers stay 32-bit (`M + addr`).
  Memory map: stack `0x00100000`, TEB `0x00400000`, JNI tables `0x00500000`, image
  `0x10000000`, heap `0x20000000`, VirtualAlloc `0x40000000`, host stubs `0xF0000000+`.
* **Registers:** EAX..EDI are copied into C locals at function entry and spilled around calls,
  so the C compiler keeps them in host registers. Flags are function-local (MSVC code never
  keeps flags live across a call) and dead flag computations disappear in the optimiser.
  x87, DF and rare registers live in a register file indexed by Ghidra's register offsets;
  80-bit x87 values are host doubles (the engine's hot code is integer/fixed-point).
* **Calls** push the real return address on the guest stack (code that inspects it still
  works) and call the C function; `RET` pops it and returns. Indirect calls and jumps go
  through `rt_call()` (hash table), which also routes the fake addresses of imports and JNI
  functions to host stubs.
* **Fast paths:** `REP MOVS/STOS` become `memmove`/`memset`; `CPUID` reports a Pentium
  without SSE2, so the CRT never takes its SSE2 paths (the only instructions left untranslated).

## Runtime (native/rt)

| File | Role |
|---|---|
| `rt.h`, `rt.c` | memory access helpers used by generated code, dispatch, string ops, CPUID, 80-bit floats |
| `win32.c` | PE loader (sections, exports, IAT → stubs), guest heap, the 86 kernel32/winmm imports |
| `jni.c` | fake `JNIEnv` (240-entry table in guest memory): strings, direct buffers, `Call*Method` → host |
| `engine.c`, `engine.h` | boot sequence and per-frame API (`rg_init`, `rg_tick`, `rg_key`, `rg_audio`, `rg_pixels`) |
| `net.c`, `net.h` | online play: the engine's SNAP Mobile interface on the relay (`MULTIPLAYER.md`) |
| `link.c`, `link.h`, `tls_roots.h` | relay links: WebSocket over TCP, `wss://` by BearSSL (downloaded by rgtool), sent by a writer thread per link (callers only queue; a stalled link ends after 15 s); LAN discovery, the relay choice (`server=` auto, online, lan) |

The Win32/JNI behaviour is checked call by call against the original DLL with the oracle
(`native/oracle`, `cargo x oracle`; see "Testing").

## Building

All through rgtool; toolchains are downloaded into `.toolchains/` on demand.

```bash
cargo x ghidra-export      # once per DLL change (the builds below run it when pcode.txt is
                           #   missing): JDK 25 + Ghidra 12.2, several minutes
cargo x build-desktop      # dist/ResetGeneration-Revived-<os>/ (+ .zip): the desktop game
cargo x build-android      # dist/ResetGeneration-Revived-<version>.apk  [--abis=arm64-v8a,x86_64]
cargo x build-native-test  # build/native/rgtest(.exe): headless test driver  [--calltrace]
```

The recompiler regenerates `build/native/gen` when the P-code or rgtool changed; C objects are
compiled in parallel and only when out of date. The generated code is ~90 MB of C, so keep the
checkout out of synced folders (OneDrive and the like).

Per platform:

* **Windows** (desktop): llvm-mingw (`cargo x setup llvm-mingw`) and the Rust target
  `x86_64-pc-windows-gnullvm` (added automatically). One static `.exe`, no DLLs.
* **Linux**: a C compiler, `pkg-config`, `libasound2-dev` (ALSA); the window is X11 (also under
  XWayland), loaded at run time.
* **macOS**: the Xcode command line tools.
* **Android**: Android SDK with NDK (≥ 26) and build-tools (found via `ANDROID_HOME` or the
  Android Studio default); the APK is debug-signed with `build/android/debug.keystore`.
* CI (`.github/workflows/native.yml`) builds the desktop game on Windows, Linux and macOS, the
  APK and the browser version (the Ghidra P-code is cached between runs). A push to main then
  publishes them as the rolling `latest` pre-release with fixed asset names
  (`ResetGeneration-Revived-{windows,linux,macos}.zip`, `-android.apk`; `cargo x
  github-release`, `tools/rgtool/src/release.rs`): the tag is moved to the commit and each asset
  replaced (uploaded as `<name>.new`, then renamed, so the README's download links never
  break). GitHub does not let the workflow's token create or move a tag over a commit that
  changes workflow files: the tag then stays (or goes on the nearest parent that takes it) and
  only the assets and notes are updated. The APK is signed with the repository secret
  `APK_KEYSTORE` (base64 of `build/android/debug.keystore`, written by `RG_APK_KEYSTORE` in
  `android.rs`): Android only updates an app signed with the same key. Without the secret a key
  made in CI is kept in the Actions cache (`apk-signing-key-v1`), which GitHub evicts after 7
  days unused, and fork pull requests can read caches: set the secret. CI unsets RUSTFLAGS for
  the desktop builds (`no_rustflags`: the toolchain action's `-D warnings` would replace the
  crt-static flags). macOS builds target macOS 11
  (`MACOSX_DEPLOYMENT_TARGET`) on Apple Silicon. Zips keep the Unix mode bits (the program 755),
  so unzipping on Linux/macOS leaves it executable.

## Desktop game

`native/desktop` (Rust, package `rg-native`) links the engine (built by `build-desktop` into
`build/native/desktop/librgengine.a`) and gives it a [minifb](https://crates.io/crates/minifb)
window and [tinyaudio](https://crates.io/crates/tinyaudio) sound:

* The engine runs on the main thread at its own 32 fps pace; the 640×360 frame is shown scaled
  with the aspect ratio kept (the window can be resized). Keys are sent as Java AWT codes
  (arrows, Enter, Esc, Backspace (8: Back like Esc, and delete in text fields), Delete, Ctrl,
  Space, letters, digits). The in-match message is the engine's PC text field ("abc",
  `0x100e2e20`): it inserts the character joined to a press (AWT's keyTyped, `rg_key_char`) on
  any key the engine has a code for, so it types what the keyboard layout gives (Slovak/Czech:
  digits with Shift or on the numpad; AltGr characters such as @, which come in the window's
  character messages like any other, while AltGr's Ctrl reaches the engine as a Ctrl press that
  the text field ignores). Punctuation and the numpad, which have no engine key,
  type through `rg_key_text` (a tap of AWT's VK_COMMA, engine key id 0x11, which nothing binds).
  The engine's font is ASCII: the hosts type accented Latin letters as their plain letters
  (`plain`: š → s), and drop other characters. Every key event gets its own timestamp: the
  engine joins a character to the first queued press of the same time (`0x10001c60`).
* Sound: the engine's 8 kHz mono mix goes into a queue (~100 ms) that the audio thread resamples
  to 44.1 kHz stereo.
* Next to the program: `data/` (the game data, pre-patched for 640×360 by
  `tools/rgtool/src/pakpatch.rs`; saves go there too, so the folder must be writable),
  `revived.ini` (`server=auto|online|lan|ws://…`, `nickname=`, `scale=fit|1|2|4`,
  `fullscreen=`, `host_players=`, `host_hero=`, `host_password=`, and `resume_<nickname>=` with
  the resume tokens, saved under a file lock since games started from one folder share the file;
  written on first start, `--key=value` arguments override it), `ResetGeneration.log`
  (`--log=PATH` elsewhere), `README.txt` for players, and on Windows `LAN-Setup.exe`. The game
  runs with `data/` as its current directory, so a folder name with non-ASCII characters works.
* Windows: borderless fullscreen on the window's monitor with F11 or Alt+Enter (remembered),
  the icon as an exe resource (llvm-mingw `windres`); one self-contained `.exe` (static CRT).
* Online: joins games (Quick Match) like Android and hosts them: F5 in the main menu (or `host=auto`,
  `host_players=2..4`, `host_hero=NAME|RANDOM`); the title bar shows the hosting status. Hosting
  without internet (or with `server=lan`) runs the relay in the game (`src/lan.rs`, the
  `rg-server` library on port 8787 with LAN discovery; `docs/MULTIPLAYER.md`, "LAN relay").

This is the Windows game since 2026-11-25; before, Windows had a build that ran the original
engine DLL in a 32-bit Java host (`docs/WINDOWS_PORT.md`).

## Web browser (WebAssembly)

`cargo x build-web` → `dist/web/` (a static site: `index.html`, `rg_web.js`, `rg_web_bg.wasm`
~12 MB / ~3 MB compressed, `data/` ~32 MB); `cargo x serve-web [PORT]` serves it on
`http://localhost:8080/`. Public copy: **https://resetgeneration.rustyapps.com/** (`cargo x
deploy-web`: static files, served by nginx from the relay's site). Everything the other builds do,
online play included (Quick Match, hosting with F5 or the HOST touch button), except LAN games.

* **Build.** The generated C, `native/rt` (without `link.c`) and `native/web/c` are compiled
  for `wasm32-unknown-unknown` with clang (the Android NDK's, or `RG_WASM_CC`/`RG_WASM_AR`) against
  a small C library of our own (`native/web/libc`: strings, printf family, a case-insensitive
  in-memory file system, pthread stubs that refuse threads), archived as
  `build/web/librgengine.a` and linked into the Rust crate `native/web` (`rg-web`), which
  wasm-bindgen turns into the page's module (rgtool installs the wasm-bindgen CLI matching
  `Cargo.lock` into `.toolchains/`). Rust supplies `malloc`/`free`, the transcendental math
  (`libm` crate), the console and the clocks (`native/web/src/libc.rs`).
* **Memory.** One linear memory, and guest addresses *are* memory addresses (`M = 0`): an offset
  base does not work, because clang folds constant guest addresses into wasm load offsets, which
  do not wrap. `rt_mem_init` grows the memory to `RT_GUEST_END` (~381 MB) before anything else
  allocates, and the guest gets a fixed map above the Rust heap (`native/rt/host.h`): the image
  at `0x10000000` (the loader checks it ends below the heap), a 96 MB heap (a match uses ~20),
  VirtualAlloc space, stack, TEB and the JNI objects.
* **Main loop.** `requestAnimationFrame` runs `rg_tick` on the virtual clock as rgtest does
  (1 ms a tick plus what the engine sleeps, so `Sleep` never blocks) until the engine clock has
  caught up with the page's; far behind (a hidden tab) it carries on instead of racing.
* **Data and saves.** `data/files.txt` lists the patched data (`patched_data`, as for the other
  builds); the page fetches it into the file system under `/game`. Files the engine writes
  (settings, saved games, achievements) go to `localStorage` (`rg:<path>`, base64) and are put
  back at the next start.
* **Input and sound.** Keyboard (arrows, Enter, Esc, Backspace, Delete, Ctrl, Space, letters,
  digits; punctuation, the numpad and AltGr characters type into the in-match message, as on the
  desktop). AltGr (Ctrl+Alt on Windows, the `AltGraph` state elsewhere) sends only the character
  (`rg_key_text`); Ctrl+key types nothing, Alt+key and Meta+key stay the browser's, and every
  release goes to the engine whatever the modifiers (Windows lets AltGr's Ctrl go while Alt is
  still down). On touch
  screens on-screen buttons (`data-key` elements) laid out like Android's: d-pad, ROTATE / OK
  (Ctrl), DROP (`data-hold="700"`: a tap holds Ctrl 700 ms by itself), SELECT, BACK, HOST;
  `?touch=1` shows them without a touch screen. Web Audio plays the 8 kHz mix in short
  buffers ~0.1 s ahead, once the player has pressed something (browsers block sound before).
* **Online.** One thread, so nothing may block (`RT_NO_THREADS`, set for wasm in `link.h`): the
  relay links are the page's WebSockets (`native/web/src/link.rs`: `link_open` returns at once,
  frames queue up between animation frames, `link_poll` hands them out), and the work that runs
  on threads elsewhere is stepped on the game thread before every tick — `net.c`'s worker as a
  state machine (one action at a time; a request is sent and its reply looked for in the frames
  that came in), `server.c`'s relay link from `rg_server_pump`. The relay is the public server
  (`?server=ws://…/ws` picks another; a page cannot find LAN games). The name comes from the
  field at the top left (`?nick=`), kept in `localStorage` (`rg-nick`; made up at first; the
  resume tokens in `rg-resume-<nickname>`). F5 is the host key there, not "reload". The page
  closes its links on `pagehide` (closed, navigated elsewhere, or put into the back/forward
  cache, where Chrome keeps a frozen page's WebSockets open: the relay saw no drop until the
  page came back), so the relay and the match's host see the drop at once; a page restored from
  that cache shows "Connection lost" and reconnects like after a lost network. Verified
  2026-11-25: browser ↔ desktop both ways (each one hosting) on a local relay, and the deployed
  page joining a desktop host on the public server.
* **Testing.** `?keys=F:KEY,…&shots=F,…` in the page address presses keys and takes screenshots
  at engine frames like rgtest's `--keys`/`--shots` (the page then pulls sound like rgtest, so
  the frames match); `serve-web` saves the shots as `build/shots/web-FFFFF.png`, and
  `cargo x img-diff` compares them with `build/native/test/frame_FFFFF.png`.

## Android app

Install the debug APK by sideloading: copy `dist/ResetGeneration-Revived-<version>.apk` to the
phone and open it (allow "install unknown apps" for the file manager), or
`adb install -r dist/ResetGeneration-Revived-<version>.apk`.

* NativeActivity; no Java source: its one class (the soft keyboard's text, below) is DEX that
  rgtool writes. Min SDK 26 (Android 8), target 36; arm64-v8a + x86_64,
  16 KB page-aligned native library.
* Game data ships as assets and is copied to internal storage on first launch of each build
  (saves are kept). The paks are pre-patched for the 640×360 engine size (`pakpatch.rs`).
* The window buffer is 720 px high at the screen's aspect ratio; the game is drawn 2× in the
  middle and the touch controls sit in the side bars: d-pad (left), Action (right, tap/hold
  like Ctrl), Select and Back (top corners). Tapping the engine's "Select"/"Back" soft-key
  labels at the bottom corners works too. Gamepads and keyboards: d-pad/stick, A = Action,
  Start/X = Select, B/Back = Back; on-screen controls hide while a pad is used.
* **Typing** (the in-match *Message*). `rg_text_field()` (engine.c) reads from guest memory
  whether a text field has the focus: the editor's key listener (vtable `0x10188f3c`) on the
  raw key device, and the message menu's action listener (`0x101870e8`) for which one it is.
  While it does, keys type as on the desktop: the character comes from the key's
  `KeyCharacterMap` with its meta state (JNI on the android_main thread, which is attached to
  the VM), accented letters become plain ones, Del is Backspace, Forward Del deletes at the
  cursor; W/A/S/D and Space type instead of moving; Back stays Back. Enter in the message's
  text sends: the dialog takes Enter only on *Send*, so Up (which wraps there) goes in one
  engine step and Enter in the next. The soft keyboard follows the field: `InputMethodManager.
  showSoftInput` on the decor view when it gets the focus (NativeActivity's own view cannot take
  it, so `ANativeActivity_showSoftInput` does nothing), `hideSoftInputFromWindow` when it has
  gone. While the keyboard is up (`getWindowVisibleDisplayFrame`) the image moves up by what
  it covers (at most until the dialog's top reaches the screen's), the touch controls are off,
  and a tap on the game asks for the keyboard again (after the phone's Back put it away). A
  soft keyboard sends a key's press and release at once; the engine holds back a press that
  comes without a character for one step but not its release, and its editor then repeats a
  held Backspace until the text is gone, so a release goes to the engine no sooner than two
  steps after its press.
* **Whole words from a soft keyboard.** A soft keyboard commits text (suggestions, glide and
  voice typing, an accent picked by a long press, paste) only into a view with an
  `InputConnection`; served on the decor view it can only send key events, and text of more
  than one character then comes as one `ACTION_MULTIPLE` event whose characters native code
  cannot read. So while a field has the focus, a hidden 1×1 `EditText` (never drawn:
  NativeActivity owns the surface) takes the keyboard. The APK's one class,
  `com.appliedflux.resetgeneration.Ime` (a `Runnable` and `TextWatcher` whose four methods are
  native, registered by `main.c`; rgtool writes it as `classes.dex`, `tools/rgtool/src/dex.rs`,
  and the SDK's `dexdump` verifies it), adds, focuses and removes the EditText on the UI
  thread; `afterTextChanged` turns each change of its text into Backspaces and characters (the
  difference from what the field got, accents made plain by `plain_char`), which the game
  thread hands the field in order, up to 32 a step and all of them before a key: a character
  as `rg_key_text`, a Backspace as the AWT Backspace with its keyTyped `'\b'` (a press with a
  character is not held back a step, so it keeps its place). The keyboard's Send/Go comes as
  the Enter key; what comes after an Enter in the same text (the rest of a pasted text) is
  dropped, as it would go to whatever has the focus next. Hardware keys that type (letters,
  digits, punctuation, dead keys, and Ctrl/Alt/Meta, so Ctrl+V pastes and Ctrl+A selects) go
  through the EditText too; Tab does nothing (it would move the focus off the EditText). A key
  that reaches the field itself (arrows, Enter, Back, Forward Del, Del while the EditText is
  empty) starts the EditText again after it: empty for an engine field, whose text cannot be
  read. Such a key is a tap, its release right after its press: with the EditText focused the
  keyboard app sees every key first and hands its release back through its connection, which
  that restart ends (and Gboard keeps Del's release while the EditText is empty); a release
  that does not come leaves the key held, and the engine's editor repeats a held Backspace or
  arrow until the text is gone. The system's repeats of a held Del, Forward Del or arrow tap
  again. A text field of the game's own (`rg_field_open` in `native/rt/engine.h`,
  `rg_text_field()` 3, such as a hosted game's password) says what it holds, so its EditText
  starts from that text, and again after each key that reached it; it takes at most the
  field's `max` characters and only its `chars`, and a `secret` one gets a visible-password
  keyboard without suggestions or learning, with Go. If the class does not load, the keys-only
  path above stays (log: `ime: no com.appliedflux.resetgeneration.Ime`).

  Verified (2026-12-14) on the Android 17 emulator with Gboard: a suggestion, a glided word and
  an accent from a long press (ê arrives as e) reach the message; a run of punctuation from
  `adb shell input text`; Forward Del, Del and Left mid-text edit at the cursor (one Del takes
  one character); Ctrl+A then Del; Back puts the keyboard away and a tap on the game brings it
  back; the touch controls and a hardware d-pad work after typing. In an online match against
  the desktop game hosting on the public relay the messages arrived as typed. A test field of
  the game's own (a temporary hook in `server.c`) got the password keyboard, its filter, Del,
  Forward Del and its text after reopening on Android, and typed text and both deletes on the
  desktop.
  The password prompt (`native/rt/prompt.c`, docs/MULTIPLAYER.md) is such a field: `secret`,
  letters and digits, at most 12. On the same emulator it brought up the password keyboard over
  the lifted prompt, letters typed there and one picked with the d-pad (Up/Down, Right) made one
  password, and a protected game was both joined (a wrong password refused, the right one
  seated) and hosted (the password kept in `revived.ini`) against the desktop game on a local
  relay.
* **Drop button** (above Action): a tap that holds Ctrl for 700 ms by itself. The engine drops a
  piece when Ctrl has been held 500 ms (`FUN_100d4ed0` polls the key-down time), which is awkward
  on a touchscreen.
* The tutorial only accepts a drop at its forced target (position and rotation compared in
  `FUN_100d4c00`; the target is the blinking outline). The piece cursor starts one cell off and its
  ghost sits over existing blocks, so it is nearly invisible. Move it with the d-pad, tap Action
  to rotate, then drop. A tutorial popup swallows the first key press while it is shown.
* **Tutorial dialogue centring.** The tutorial / story dialogue screen (speech box, text, portrait)
  is laid out for 240 px width. The recompiler (`recomp.rs`) has a `PATCHES` table that shifts its three x
  positions by (640 - 240) / 2 = 200 at recompile time (`FUN_100b8570`: box centre `0x78`, text
  `0x4b`, portrait x). Constants are for the native 640x360 build.
* **Win/lose screen centring.** The end-of-match scenes (`menus.pak` `heroNN_win` / `_loseNN`,
  `end_arena_menu`) are drawn by `FUN_100dafa0` straight onto the screen with 240-wide coordinates.
  The recompiler (`XOFF_FUNCS`, `XOFF_DRAW`) sets `rt_xoff = 200` while that function runs, and the
  engine's device draw `FUN_10052de0` (surface, &pos, &rect, frame) adds it to pos.x (restored on
  return); draws coming from the text-box widgets (return address 0x100a2xxx) are skipped because
  they centre on the real screen width themselves. Verified in the headless driver with the
  engine's built-in `WIN_LOSE_TEST` screen (the debug "View" animation), sprites, labels and
  "ABUSED BY" text centred; a real match end was not reached. The debug screen is opened with
  `RG_DEBUG_WINLOSE=<tick>` (`engine.c`): after the main menu is up, DOWN x3 + RETURN on "View".
* **Scrolling text centring.** The menu component `RG_SCROLLING_TEXT` (Battle Stats, rankings,
  "Are you sure you want to disconnect?", info pages, settings notices; draw `FUN_1004b850`) lays
  its text out over the whole screen width but centres its 210 px panel (`FUN_1004b720`), so on
  640 the text ran beside an empty panel and under the soft keys. Both screen-width loads
  (`0x1004b8a8`, `0x1004b73e`) are patched to 240 and the function is in `XOFF_FUNCS` with text
  shifted too (`rt_xoff_text`): the phone layout, centred under the 240 px header.
* **Ghost / highlight clipped on the right.** The board's tile views (the block-placement ghost,
  highlight layers; `FUN_100867c0`) draw only the viewport columns `[start, grid+0x18+1)`; `grid+0x18`
  is 13 (sized for 240 px). On 640 the centred board starts at viewport column 4, so tile columns 10-11
  were never drawn. The recompiler patches the viewport load at `0x10086822` (`VIEW_COLS_EXTRA`); the
  retired Java-hosted Windows build got the same fix from `DllPatcher` (31 columns).
* **Tutorial piece ghost.** The ghost of the piece being placed lives in an overlay layer drawn
  under the blocks, and the tutorial starts the cursor on top of existing blocks, so it was
  invisible. `hook_tile_tool` (engine.c, hooked at `FUN_100d5350`, the placement tool's
  activation) moves the start of the cursor 3 cells left of the forced target when one is set.
  Full path: move Right x3, rotate once, hold (or tap Drop).
* The native host clears the framebuffer before every tick (as the old Java host did);
  a tick that draws nothing keeps the previous frame.
* Audio: AAudio, the engine's 8 kHz mono mix resampled to the device rate.
* Pause/resume freezes the engine clock so its 32 fps limiter does not race on resume.
* Online: `files/revived.ini` in the app's internal storage holds `server=`, `nickname=`,
  `host_players=`, `host_password=` and `resume=` (written on first launch with the build's
  default server and a random name). `resume=` keeps the resume tokens, the way back into a
  match's seat after the app restarted (docs/MULTIPLAYER.md "Resume tokens"); the file is saved
  to a new one renamed over the old, as a token given or dropped mid-match must survive a kill.
  `net_debug=1` there turns on `RT_NET_DEBUG` (an app has no environment to set it in). Every
  1024 ticks the log shows the engine's time per tick and how far it runs behind its 32 fps
  frame schedule.

## Testing

`cargo x native-test [FRAMES] [--size WxH] [--keys "F:KEY,…"] [--shots F,F] [--realtime]` (or
`build/native/rgtest <dll> <data dir> <frames> <out dir> …` directly) runs the engine (virtual clock unless `--realtime`), writes `hashes.txt` (framebuffer hash per
frame) and PPM screenshots. `RG_NICK` / `RG_SERVER` set the online identity.

Verified (2026-10-17): boot, intro, menus, wipes, tutorial with input on the desktop driver;
the APK on an Android 15 x86_64 emulator (intro, menu, touch d-pad/Select into a mode);
Quick Match through login, casino and matchmaking against the local relay.

Verified (2026-11-25): the desktop game on Windows (intro, menus, an online match joined through
the public server against a Windows host); the APK on an Android 17 x86_64 emulator (`cargo x
android-run`, `android-keys`, `android-shot`): intro, menus and an online match against a
Windows host. Linux and macOS builds come from CI and were not run here.

Verified (2026-12-01): the APK on the Android 17 emulator in an online match against a Windows
host: *Message* opens Gboard and the image moves up; Gboard taps and `adb shell input text`
type letters, digits, Shift capitals and punctuation, one Backspace tap deletes one character,
Del and Forward Del work through `adb shell input keyevent`; Gboard's Enter sends (the host shows
it) and the keyboard goes away; Back puts the keyboard away and a tap on the game brings it
back; Back, Up, Esc cancels without sending; outside the field W/D/Space and Back act as before.

Verified (2026-12-01): typing in the browser, in headless Chrome driven over the DevTools
protocol (`Input.dispatchKeyEvent`: trusted key events), in an online match against a Windows
host on a local relay: letters, Shift capitals, digits, punctuation, the numpad, Backspace,
Delete at the cursor, accented letters (š → s, É → E) and AltGr characters keyed as Windows sends
them (Ctrl+Alt with the character: @ # & { } [ ] \ | < > ~; € dropped) show in the field and in
the host's speech bubble; Ctrl+V, Ctrl+C and Alt+Q type nothing. The protocol cannot set the
`AltGraph` state, so that path and a physical AltGr key were not tried.

Verified (2026-11-25): the browser build in headless Chrome (intro, menus, settings, the
tutorial; saves kept across page loads); every compared frame equals rgtest's bit for bit
(`img-diff`, frames 450–2000 with the same keys).

Differential testing against the original: `cargo x oracle [FRAMES] [rgtest options]` (Windows)
builds two test drivers from rgtest.c and runs them on the same input. `build/oracle/rg-oracle.exe`
is a 32-bit program that runs the **original DLL on the real CPU** (`native/oracle/oracle.c`):
the runtime's PE loader maps it, and its imports and JNI calls go through trampolines at
`RT_STUB_BASE` into the same `win32.c`/`jni.c`/`engine.c`; guest addresses are real addresses
(the compact map of `host.h`) and the code runs on the guest stack at rgtest's addresses.
`build/oracle/rgtest-pure.exe` is the recompiled engine without our widescreen patches and hooks
(`recomp --pure`, `RT_PURE`) in the same map. Every frame's hash and every Win32/JNI call's result
(`RT_API_TRACE=file`: "name result") must be equal; the first difference is reported with
screenshots of the first different frame from both sides. (It replaced a Python/Unicorn emulator,
against which 155,659 calls matched after the early fixes.)

Verified (2026-11-25): `cargo x oracle 2001` with the intro skipped and the tutorial played
(keys): all 2001 frames and 628,875 Win32/JNI calls identical. The patched build differs from
frame 602 on (the widescreen speech boxes), as it should.

Debug build (`cargo x build-native-test --calltrace`): crashes print the last 48 function
entries and the guest call stack; `cargo x build-native-test --trace a,b` logs entries of chosen
functions; `RT_LIVE_TRIGGER=addr:N` logs the N function entries after `addr`;
`RT_NET_DEBUG=1` logs the game packets with their time (joiner: `net: <ms> send|data`; host:
`host: <ms> ->|<- player N` with the message's first 128 bytes in hex).

## Known limits

* On 20:9 phones the side bars are narrow, so the d-pad and Action button overlap the edges of
  the game image (translucent). A layout option (smaller game, wider bars) would help.
* Debug-signed APK (`build/android/debug.keystore`); a release key is needed for Play.
* C++ exceptions / SEH unwinding are not implemented (`RaiseException` aborts); none were seen.
