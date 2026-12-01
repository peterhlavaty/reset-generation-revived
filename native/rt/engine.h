/* Platform-independent API to the recompiled Reset Generation engine. Single-threaded:
 * call everything from one thread. */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Boots the engine. game_dir holds the DLL's data (*.pak, settings.cfg, ...) and must be
 * writable; dll_path is the original ResetGeneration-Win32-Web.dll (only its data sections
 * and import table are used; the code is the recompiled C). */
int rg_init(const char *dll_path, const char *game_dir, int width, int height, const char *lang);
/* One engine step (the engine paces itself to 32 fps through timeGetTime/Sleep).
 * Returns 0 when the game asked to quit. */
int rg_tick(void);
/* Framebuffer: width*height pixels, 0x00RRGGBB. */
const uint32_t *rg_pixels(void);
/* Java AWT key codes: 37..40 arrows, 10 Enter, 27 Escape, 8 Backspace (Back, and delete in the
 * engine's text fields), 127 Delete, 17 Ctrl, 32 Space, 48..57 digits, 65..90 letters. */
void rg_key(int down, int keycode);
/* The character the key just pressed typed (call right after its rg_key(1, ...)), as AWT's keyTyped
 * gave it to the Java host: the engine's text fields (the in-match message) read text only from
 * it. Dropped when that press did not reach the engine (the host picker or the game list took it). */
void rg_key_char(int ch);
/* A character (0x20..0x7e) typed on a key that has no engine key code (punctuation, the numpad):
 * a press and release of its own that only the engine's text fields act on. */
void rg_key_text(int ch);
/* Pulls engine audio: 8 kHz mono signed 16-bit. len in bytes (even). */
void rg_audio(uint8_t *buf, int len);
void rg_set_volume(int volume);   /* 0..100 */
int rg_in_wait_screen(void);
/* ms the engine runs behind its 32 fps frame schedule (< 0: ahead); for logs */
int rg_frame_lag_ms(void);
/* 1 while one of the engine's text fields has the focus and takes typed keys, 2 when it is the
 * in-match message's (its dialog takes Enter only on Send, which Up reaches from the text);
 * 0 otherwise. Only reads guest memory: for a host's soft keyboard and its typing keys. */
int rg_text_field(void);
/* Deterministic clock for tests: time advances only through Sleep() and rg_advance_ms(). */
void rg_use_virtual_clock(int on);
void rg_advance_ms(uint32_t ms);

/* ------------------------------------------------------------------ online play
 * The engine's SNAP Mobile interface is served by a network client (net.c, relay protocol in
 * docs/MULTIPLAYER.md). The host sets the server and nickname before rg_init; the default is the
 * public relay (server/, deployed with `cargo x deploy`). */
#define RG_ONLINE_SERVER "wss://resetgeneration.rustyapps.com/ws"
void rg_net_configure(const char *server_url, const char *nickname);

/* Hosting a game: this player's engine runs the match (and plays in it); the others join with
 * Quick Match. F5 (keycode 116 to rg_key) or rg_host_request() in the main menu opens a
 * player-count picker drawn over the game (rg_pixels), then the engine's hero select. */
void rg_host_configure(int players, int hero);  /* picker default 2..4; hero 0..9, -1 random, -2 choose (default) */
void rg_host_request(void);
int rg_host_can_start(void);        /* 1 = the main menu is up, nothing is hosted and no host Battle Stats are up (F5, HOST button, host=auto) */
int rg_host_user_stopped(void);     /* 1 = the player ended the last hosting before its match (Back/Esc) */
int rg_host_state(void);            /* 0 idle, 1 picker, 2 hero select, 3 waiting for players, 4 match running */
const char *rg_host_status(void);   /* one line for a title bar ("" before the first host) */
int rg_host_players(void);          /* the player count last chosen (to remember it) */
int rg_host_start(int players, int hero);   /* hosts at once (no picker); 0 if not possible now */

#ifdef __cplusplus
}
#endif
