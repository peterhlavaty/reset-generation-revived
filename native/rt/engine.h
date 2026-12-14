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
 * it. Dropped when that press did not reach the engine (the host picker or the game list took it).
 * While a text field of the game's own is open (rg_field_open) it goes to that field instead. */
void rg_key_char(int ch);
/* A character (0x20..0x7e) typed on a key that has no engine key code (punctuation, the numpad):
 * a press and release of its own that only the engine's text fields act on; while a text field of
 * the game's own is open, only the character, to that field. */
void rg_key_text(int ch);
/* Pulls engine audio: 8 kHz mono signed 16-bit. len in bytes (even). */
void rg_audio(uint8_t *buf, int len);
void rg_set_volume(int volume);   /* 0..100 */
int rg_in_wait_screen(void);
/* ms the engine runs behind its 32 fps frame schedule (< 0: ahead); for logs */
int rg_frame_lag_ms(void);
/* 1 while one of the engine's text fields has the focus and takes typed keys, 2 when it is the
 * in-match message's (its dialog takes Enter only on Send, which Up reaches from the text), 3
 * while a text field of the game's own is open (rg_field_now); 0 otherwise. Only reads guest
 * memory and host state: for a host's soft keyboard and its typing keys. */
int rg_text_field(void);

/* ------------------------------------------------------------------ the game's own text fields
 * A text field that the game draws itself over the engine's picture (server.c, lobby.c: a game's
 * password) gets typed text from every host the way the engine's fields do, and no host needs
 * code of its own for it. Its owner opens it with rg_field_open and closes it with rg_field_close
 * (game thread, like everything here). While it is open:
 *  - rg_text_field() returns 3, so a host with a soft keyboard brings that up (Android);
 *  - what is typed (rg_key_char after a press, rg_key_text) goes to the field's put() instead of
 *    the engine: only characters of its `chars`, and only while text() is shorter than `max`
 *    (not the '\b' a Backspace may carry either);
 *  - keys still come through rg_key: the owner's key handler, which rg_key asks before the
 *    engine (rg_server_key, rg_lobby_key), should take every key while its field is open:
 *    Backspace (8) and Delete (127) take away the last character, Enter (10) answers, Esc (27)
 *    cancels; letters and digits do nothing as keys (their characters come to put()).
 * A host whose keyboard keeps a copy of the text (Android's EditText, whose differences it sends
 * as characters and Backspaces) starts that copy from text() whenever the field opens, also when
 * it opens again (rg_field_serial changes), and after each key that reaches the field itself.
 * So put(ch) must append ch to text() and Backspace must take away text()'s last character. */
typedef struct rg_field {
    int max;                       /* the most characters it holds (at most 255) */
    int secret;                    /* a password: a keyboard should neither suggest nor learn what is typed */
    const char *chars;             /* the characters it takes (NULL: all of 0x20..0x7e) */
    void (*put)(int ch);           /* a character typed into it: one of chars */
    const char *(*text)(void);     /* what it holds now */
} rg_field;
void rg_field_open(const rg_field *f);    /* f is the open field (another one that was open is not) */
void rg_field_close(const rg_field *f);   /* f is closed, if it is the open one */
const rg_field *rg_field_now(void);       /* the open field, NULL when none is */
unsigned rg_field_serial(void);           /* + 1 at every rg_field_open */
/* Deterministic clock for tests: time advances only through Sleep() and rg_advance_ms(). */
void rg_use_virtual_clock(int on);
void rg_advance_ms(uint32_t ms);

/* ------------------------------------------------------------------ online play
 * The engine's SNAP Mobile interface is served by a network client (net.c, relay protocol in
 * docs/MULTIPLAYER.md). The host sets the server and nickname before rg_init; the default is the
 * public relay (server/, deployed with `cargo x deploy`). */
#define RG_ONLINE_SERVER "wss://resetgeneration.rustyapps.com/ws"
void rg_net_configure(const char *server_url, const char *nickname);
/* Resume tokens: the way back into a hosted match's seat after a crash, a restart or a lost
 * connection, whatever the nickname then (docs/MULTIPLAYER.md, "Resume tokens"). The host keeps
 * them across runs like a password (they are secrets: never log or show them): rg_net_set_resume
 * after rg_net_configure with what it stored, then store rg_net_resume's text whenever the number
 * it returns changes (out NULL: only that number). Entries "<unix time>,<room>,<token>,<relay url>"
 * joined by ';' (at most 4, kept 12 hours; ASCII without '#', '"' or '\'); a list that does not
 * fit in n keeps the entries that do. */
void rg_net_set_resume(const char *list);
int rg_net_resume(char *out, int n);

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
/* The next hosted game's password: 6 to 12 letters and digits (the relay's rule), kept in capitals;
 * "" (or blanks) none. Anything else is not a password: rg_host_password gives it back as it was
 * given, and no game is offered until another is set (the host's screens say so). The picker's
 * PASSWORD row sets it too: hosts remember it like the player count (rg_host_password). */
void rg_host_set_password(const char *pw);
const char *rg_host_password(void);
int rg_host_start(int players, int hero);   /* hosts at once (no picker); 0 if not possible now */

#ifdef __cplusplus
}
#endif
