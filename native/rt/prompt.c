/* A line of text typed over the game: a game's password (docs/MULTIPLAYER.md "Games with a
 * password"). The host's picker (server.c) and the game list (lobby.c) open it. It is a text
 * field of the game's own (engine.h, rg_field_open): rg_key hands it every key while it is open,
 * what is typed comes to put() (rg_key_char, rg_key_text), and rg_text_field says 3, so Android
 * shows its soft keyboard (no suggestions, a password's) and types into it.
 *
 * Letters and digits only (the field's chars; anything else is not typed). The text keeps the
 * case it was typed in (Android's keyboard keeps a copy of it and sends its differences), and is
 * shown and answered in capitals (the font has no others; the relay takes any case). Without a
 * keyboard (a game pad, the touch controls) Up/Down show a letter at the end and change it
 * (A..Z, 0..9), Right takes it; OK also takes a letter shown, Left takes it away (else the last
 * one). Backspace and Delete take away the last character (the field's contract), OK/Enter
 * answers (with RG_PROMPT_MIN characters or more, or none when that is allowed), Back/Esc
 * cancels. OK is Ctrl (Android's action button, the game pads): it answers when it is let go with
 * no other key between, so a desktop's Ctrl+V or Ctrl+Backspace does not.
 *
 * The box is drawn from 58/90 of the frame's height down (rows 232 to 311 at 360 rows): an Android
 * soft keyboard lifts the picture by up to 228 rows (native/android/main.c, LIFT_MAX), so the box
 * stays in sight above it. It covers the lines of the screen it opens over below it (the host's
 * picker's BACK/ESC line, rows 296 to 302). */
#include "prompt.h"
#include "engine.h"
#include "host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int on;
static char title[64], note[64], text[RG_PROMPT_MAX + 1];
static int len, empty_ok, too_short;
static char shown;                        /* the letter Up/Down show at the end, 0 none */
static char last_shown = 'A';
static rg_prompt_done done_fn;
static uint8_t held[256];                 /* keys whose press was ours: their release (and repeats) too */
static int key_now = -1;                  /* the key rg_prompt_key is handling */
static int ctrl_tap;                      /* Ctrl is down and nothing else came since: its release is OK */

static const char letters[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";

static int plain(int ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
}

static char upper(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 32) : c; }

static void add(char c) {
    if (c && plain((unsigned char)c) && len < RG_PROMPT_MAX) {
        text[len++] = c;
        text[len] = 0;
        too_short = 0;
    }
}

/* the field (engine.h): a character typed (one of chars), what it holds */
static void field_put(int ch) {
    shown = 0;
    ctrl_tap = 0;
    add((char)ch);
}
static const char *field_text(void) { return text; }
static const rg_field field = {RG_PROMPT_MAX, 1, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789",
                               field_put, field_text};

static void forget(void) {
    memset(text, 0, sizeof text);
    len = 0;
    shown = 0;
    too_short = 0;
    ctrl_tap = 0;
}

static void shut(void) {
    on = 0;
    done_fn = NULL;
    rg_field_close(&field);
    forget();
}

/* closes the prompt, then tells its owner (who may open it again) */
static void finish(int answered) {
    char answer[RG_PROMPT_MAX + 1];
    rg_prompt_done d = done_fn;
    for (int i = 0; i <= RG_PROMPT_MAX; i++) answer[i] = upper(text[i]);
    shut();
    if (d) d(answered ? answer : NULL);
    memset(answer, 0, sizeof answer);
}

void rg_prompt_open(const char *t, const char *n, const char *init, int eok, rg_prompt_done done) {
    if (on) finish(0);
    snprintf(title, sizeof title, "%s", t ? t : "");
    snprintf(note, sizeof note, "%s", n ? n : "");
    forget();
    for (const char *p = init; p && *p; p++) add(*p);
    /* a release that never came (the window lost the focus while a key was down) must not
       swallow the next press; the key being handled keeps its release ours */
    for (int k = 0; k < 256; k++)
        if (k != key_now) held[k] = 0;
    empty_ok = eok;
    done_fn = done;
    on = 1;
    rg_field_open(&field);
}

int rg_prompt_active(void) { return on; }

void rg_prompt_close(void) {
    if (on) shut();
}

static void ok(void) {
    add(shown);
    shown = 0;
    if (len >= RG_PROMPT_MIN || (!len && empty_ok)) finish(1);
    else if (len) too_short = 1;
}

int rg_prompt_key(int down, int k) {
    if (k < 0 || k > 255) return on;
    if (!down) {
        if (!held[k]) return 0;
        held[k] = 0;
        if (k == 17 && ctrl_tap && on) {  /* ctrl let go with nothing between: OK */
            key_now = k;
            ok();
            key_now = -1;
        }
        if (k == 17) ctrl_tap = 0;
        return 1;
    }
    if (held[k]) return 1;                /* a repeat of a press the prompt took (also the one that closed it) */
    if (!on) return 0;
    held[k] = 1;
    key_now = k;
    ctrl_tap = 0;
    switch (k) {
    case 38: case 40: {                   /* up, down: the letter at the end */
        if (len >= RG_PROMPT_MAX) break;
        if (!shown) shown = last_shown;
        else {
            int n = (int)sizeof letters - 1, i = (int)(strchr(letters, shown) - letters) + (k == 38 ? 1 : -1);
            shown = letters[(i + n) % n];
        }
        last_shown = shown;
        break;
    }
    case 39:                              /* right: takes it */
        add(shown);
        shown = 0;
        break;
    case 37:                              /* left: the letter shown, else the last one */
        if (shown) shown = 0;
        else if (len) text[--len] = 0;
        break;
    case 8: case 127:                     /* backspace, delete: the last character (rg_field) */
        shown = 0;
        if (len) text[--len] = 0;
        break;
    case 10:                              /* enter */
        ok();
        break;
    case 17:                              /* ctrl (Android and the game pads: OK), on its release */
        ctrl_tap = 1;
        break;
    case 27:                              /* back/esc */
        finish(0);
        break;
    default:                              /* letters, digits: their characters type (put) */
        break;
    }
    key_now = -1;
    return 1;
}

const uint32_t *rg_prompt_compose(const uint32_t *fb, int w, int h) {
    if (!on || w <= 0 || h <= 0) return fb;
    static uint32_t *buf;
    static size_t cap;
    size_t n = (size_t)w * h;
    if (cap < n) { free(buf); buf = (uint32_t *)malloc(n * 4); cap = buf ? n : 0; }
    if (!buf) return fb;
    memcpy(buf, fb, n * 4);
    const uint32_t gold = 0xffc828, white = 0xffffff, pale = 0xc8d2ff, dim = 0x8088a8, warn = 0xff7860;
    int u = h / 90 < w / 160 ? h / 90 : w / 160;
    if (u < 2) u = 2;                                       /* 4 px at 640x360 */
    int sc = u >= 4 ? u / 2 : 1;                            /* 2 at 640x360 */
    int bw = w - 4 * u < 120 * u ? w - 4 * u : 120 * u, bh = 20 * u, inner = bw - 4 * u;
    int x = (w - bw) / 2, y = h * 58 / 90;
    if (y + bh > h) y = h - bh;
    if (y < 0) y = 0;
    char line[96];
    rt_draw_panel(buf, w, h, x, y, bw, bh);
    snprintf(line, sizeof line, "%s", title);
    rt_text_fit(line, sc, inner);
    rt_draw_text_centred(buf, w, h, y + 2 * u, sc, line, gold);
    if (too_short) snprintf(line, sizeof line, "AT LEAST %d LETTERS OR DIGITS", RG_PROMPT_MIN);
    else snprintf(line, sizeof line, "%s", note);
    if (line[0]) {
        rt_text_fit(line, 1, inner);
        rt_draw_text_centred(buf, w, h, y + 6 * u + u / 2, 1, line, warn);
    }
    /* the text in a box of RG_PROMPT_MAX + 1 glyphs: the letters, then the one Up/Down show (or
       a cursor) */
    int gw = 6 * sc, boxw = (RG_PROMPT_MAX + 1) * gw + 2 * u, bx = (w - boxw) / 2, by = y + 9 * u;
    rt_fill_rect(buf, w, h, bx, by, bx + boxw, by + 5 * u, 0x10162e);
    int tx = bx + u, ty = by + (5 * u - 7 * sc) / 2;
    char caps[RG_PROMPT_MAX + 1];
    for (int i = 0; i <= RG_PROMPT_MAX; i++) caps[i] = upper(text[i]);
    rt_draw_text(buf, w, h, tx, ty, sc, caps, white);
    char end[2] = {shown ? shown : '_', 0};
    if (len < RG_PROMPT_MAX) rt_draw_text(buf, w, h, tx + len * gw, ty, sc, end, shown ? gold : dim);
    static const char *const keys[] = {"TYPE IT, OR UP/DOWN AND RIGHT   OK/ENTER: DONE   BACK/ESC: CANCEL",
                                       "UP/DOWN, RIGHT: LETTERS  OK: DONE  BACK: CANCEL", "OK: DONE  BACK: CANCEL"};
    const char *k = keys[2];
    for (int i = 0; i < 2; i++)
        if (rt_text_width(keys[i], 1) <= inner) { k = keys[i]; break; }
    rt_draw_text_centred(buf, w, h, y + 16 * u, 1, k, pale);
    return buf;
}
