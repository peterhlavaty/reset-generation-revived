/* A line of text typed over the game (prompt.c): a game's password, asked for by the host's
 * picker (server.c) and by the game list (lobby.c). Letters and digits only, shown in capitals;
 * typed on a keyboard or a phone's soft keyboard (it is a text field of the game's own,
 * rg_field_open in engine.h), or letter by letter with the arrows (a game pad, the touch
 * controls). Game thread only. */
#pragma once
#include <stdint.h>

#define RG_PROMPT_MIN 6                    /* the relay's PW_MIN (server/src/relay.rs) */
#define RG_PROMPT_MAX 12                   /* the relay's PW_MAX */

/* The answer: the text (letters and digits, in capitals; RG_PROMPT_MIN..RG_PROMPT_MAX of them, or
 * none when empty_ok), or NULL when the player cancelled (Back/Esc). Called from rg_prompt_key,
 * after the prompt closed (it may open the prompt again). */
typedef void (*rg_prompt_done)(const char *text);

/* Opens the prompt (one that is open is cancelled first): its title (cut to fit), a note under
 * it (NULL: none), the text to start with; empty_ok: OK on no text is an answer (else it does
 * nothing). */
void rg_prompt_open(const char *title, const char *note, const char *text, int empty_ok, rg_prompt_done done);
int rg_prompt_active(void);
void rg_prompt_close(void);                /* closes it without an answer (what it asked for went away) */
int rg_prompt_key(int down, int keycode);  /* 1 = the key is the prompt's (every press while it is open) */
const uint32_t *rg_prompt_compose(const uint32_t *fb, int w, int h);   /* the frame with the prompt */
