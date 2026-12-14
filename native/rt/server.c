/* Hosting a game on this player's engine (every native build), and the engine fixes that go with
 * it. See docs/MULTIPLAYER.md for how and why each piece works (it began as rghost.c, the retired
 * Java build's host DLL; see the git history). In short:
 *   - the engine's LAN host screen (0x100caa80) is built and made the current screen; its entry
 *     creates the server-mode controller (0x1000ecd0) and a TCP acceptor;
 *   - the acceptor's setController (vtable 0x10188b64, slot 1) is replaced by a stub that installs
 *     a fake listener (guest vtable, host stubs) whose accept() hands out "HostConn" objects;
 *   - those connections carry channel 0x16 through the relay: the room's GameRoom bot forwards
 *     each remote player's messages to us as [u16 pid][zlib message] and back;
 *   - a player whose connection drops keeps their seat; coming back (same name, Quick Match) they
 *     get their old key and seat (track_seats, key_alloc, ctrl_command, client_join).
 * The host's engine is the game server and player 0, like the original LAN mode.
 *
 * F5 (rg_key) or rg_host_request() opens a player-count picker drawn over the game
 * (rg_server_compose), then the engine's own hero select, then the LAN host screen; only from the
 * main menu (rg_host_can_start). The relay seats the players who pick this game; a panel shows
 * who sat down and the host starts the game (or removes a player) there: "seats", "start" and
 * "kick" (server/src/casino.rs). Back/Esc stops hosting until the match runs (stop_hosting).
 * After the match the host gets the end screen, then its Battle Stats drawn over the main menu
 * (host_screen_update, take_battle_stats, draw_battle_stats).
 * Everything engine-facing runs on the game thread (rg_server_pump before each tick, and the stubs
 * and hooks the engine calls); the relay socket has a thread that only queues events (in the
 * browser build the same work is polled from rg_server_pump).
 *
 * Each hosted game is HOST_<nick>_<random n> with a random key: a room name that is taken gets a
 * new n, and the key lets this host (and only it) take its room back after its link came back.
 *
 * A game may have a password (the picker's PASSWORD row, prompt.c; rg_host_set_password): it goes
 * with every `serve` ("pw"), and the relay seats only players who give it (docs/MULTIPLAYER.md
 * "Games with a password"). Such a game is offered only on a relay whose welcome says it keeps
 * passwords ("lock"): an older one would seat anyone. The password is shown on the host's panels,
 * never logged. One given that is not a password (revived.ini, --host_password, the browser's
 * storage: not 6 to 12 letters and digits) offers no game until the host sets another: it must
 * not become an open game unnoticed.
 *
 * Test mode (rgtest --server URL ROOM): hosts by itself once the menu is up. */
#ifdef _WIN32
#define _CRT_RAND_S                      /* rand_s (stdlib.h): see host_random */
#endif
#include "server.h"
#include "engine.h"
#include "host.h"
#include "link.h"
#include "net.h"
#include "rt.h"
#include "prompt.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>


#define MAX_SESS 4096              /* slots are never reused: the engine never frees a connection */
#define CH_GAME 0x16
#define HOST_AFTER_FRAMES 300      /* test mode: the intro is skipped by then (keys) */
#define HOLD_MS 0                  /* how long a dropped player's seat is held, ms (0: until the match ends) */
#define AWT_F5 116
#define AWT_ESCAPE 27
#define AWT_BACK_SPACE 8                 /* Android's Back arrives as Escape */
#define MAIN_MENU_VT 0x10181698u         /* the main menu's vtable (constructor 0x1008f500) */
#define SCREENS_VT 0x1017ad24u           /* the screen stack's (one object, built at start-up) */

static int test_mode, test_players = 2;
static uint32_t menu_base;               /* the main menu flow object (constructor 0x1008f500) */
static char url[256], room[72], test_room[72];
static char host_key[17];                /* 16 hex digits, new for each hosted game */
static int remote_players;
static int hosting;                      /* hosted at least once: the relay link stays up */
static volatile int serving;             /* until the engine closes our listener (l_close) */
static int picking;                      /* the host's hero select is up */
static int picker, picker_default = 2, hero_default = -2, swallow_key, match_started;
static uint32_t host_hero = 0xffffffffu; /* 0..9 = that hero, anything else = random */
static uint32_t host_name;               /* guest string: the host's nickname */
static char status[160];
static int serve_sent, served;           /* serve sent on this link / the relay answered "serving" */
static uint32_t reserve_at;              /* when to send serve again (a refused room), 0 = not */
static int stopping;                     /* Back/Esc stopped this hosted game (the host screen is to leave) */
static int user_stopped;                 /* the player ended the last hosting before its match (Back/Esc) */
static uint32_t stop_since, host_acc;    /* host_acc: the LAN host screen's acceptor (0 = none) */
static char host_pw[RG_PROMPT_MAX + 1];  /* the password for the next hosted game ("": none) */
static char game_pw[RG_PROMPT_MAX + 1];  /* the hosted game's, sent with its serve */
static char host_pw_given[64];           /* a password given that is not one ("": none): kept as given */
static int game_pw_bad;                  /* the hosted game was to have that one: it is not offered */
static int picker_row, pw_prompt;        /* the picker's row (0 players, 1 password); its prompt is open */
static int relay_locks = -1;             /* the relay's welcome: 1 keeps passwords, 0 an older relay, -1 not yet */
static int relay_resume = -1;            /* the relay's welcome: 1 gives resume tokens (seats have seals), 0 older, -1 not yet */
static int pw_blocked;                   /* not offered: this relay cannot keep the game's password */

/* ------------------------------------------------------------------ randomness */
/* Room numbers, the hosting key and a random host hero come from the host, never from the
 * engine's RNG (which must stay as it is for the oracle). They must differ between games,
 * processes and devices: a room name that comes again is refused ("taken"), and the key is what
 * lets only this host take its room back. rand_s / /dev/urandom where there are, mixed with the
 * clocks and an address (ASLR), so even the browser build's numbers differ. */
static uint64_t mix64(uint64_t z) {
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}
static uint64_t host_random(void) {
    static uint64_t state;
    uint64_t e = (uint64_t)time(NULL) << 20 ^ host_time_ms() ^ (uint64_t)(uintptr_t)&e << 7;
#ifdef _WIN32
    unsigned int r0 = 0, r1 = 0;
    rand_s(&r0);
    rand_s(&r1);
    e ^= (uint64_t)r0 << 32 ^ r1;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) e ^= (uint64_t)ts.tv_sec << 30 ^ (uint64_t)ts.tv_nsec;
    static uint64_t urandom;
    static int tried;
    if (!tried) {
        tried = 1;
        FILE *f = fopen("/dev/urandom", "rb");
        if (f) { if (fread(&urandom, sizeof urandom, 1, f) != 1) urandom = 0; fclose(f); }
    }
    e ^= urandom;
#endif
    state = mix64(state + 0x9e3779b97f4a7c15ull + mix64(e));
    return state;
}

/* HOST_<nick>_<n>: a random n (1..999999), so that a host who restarts, a second host with the
 * same nickname or a stranger who guesses do not get the same name (the relay refuses a name it
 * serves) */
static void pick_room_name(void) {
    snprintf(room, sizeof room, "HOST_%s_%u", net_nickname(), 1u + (unsigned)(host_random() % 999999u));
}

static uint32_t eng_new(uint32_t n) {
    uint32_t a[1] = {n}, p = rt_guest_call(0x1014f476, 1, a);   /* the engine's operator new */
    memset(M + p, 0, n);
    return p;
}
static uint32_t tcall(uint32_t fn, uint32_t self, int n, uint32_t a0, uint32_t a1, uint32_t a2) {
    uint32_t a[3] = {a0, a1, a2};
    return rt_guest_thiscall(fn, self, n, a);
}

/* ------------------------------------------------------------------ relay link (WebSocket) */
typedef struct ev { struct ev *next; int kind, pid, len; uint8_t data[]; } ev;
enum { EV_JOIN, EV_LEAVE, EV_LOST, EV_DATA, EV_CLOSED, EV_SEATS, EV_UP, EV_SERVING, EV_TAKEN, EV_WELCOME };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER, send_lock = PTHREAD_MUTEX_INITIALIZER;
static ev *ev_head, *ev_tail;
static rt_link *ws;                      /* the relay connection (guarded by send_lock) */
static volatile int ws_up, connecting, no_relay;

static void push_ev(int kind, int pid, const void *data, int len) {
    ev *e = (ev *)calloc(1, sizeof *e + (size_t)(len > 0 ? len : 0));
    e->kind = kind;
    e->pid = pid;
    e->len = len;
    if (len > 0) memcpy(e->data, data, (size_t)len);
    pthread_mutex_lock(&lock);
    if (ev_tail) ev_tail->next = e; else ev_head = e;
    ev_tail = e;
    pthread_mutex_unlock(&lock);
}
static ev *pop_ev(void) {
    pthread_mutex_lock(&lock);
    ev *e = ev_head;
    if (e) { ev_head = e->next; if (!ev_head) ev_tail = NULL; }
    pthread_mutex_unlock(&lock);
    return e;
}

static int ws_send(int opcode, const void *data, size_t len) {
    pthread_mutex_lock(&send_lock);
    rt_link *l = ws_up ? ws : NULL;
    if (l) link_ref(l);
    pthread_mutex_unlock(&send_lock);
    int ok = l && link_send(l, opcode, data, len);
    link_release(l);
    return ok;
}

static void json_str(const char *j, const char *key, char *out, size_t n) {
    char pat[40];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *p = strstr(j, pat);
    out[0] = 0;
    if (!p) return;
    p += strlen(pat);
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < n) { if (*p == '\\' && p[1]) p++; out[i++] = *p++; }
    out[i] = 0;
}
static int json_int(const char *j, const char *key, int dflt) {
    char pat[40];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(j, pat);
    return p ? atoi(p + strlen(pat)) : dflt;
}

/* Game thread. key: this hosted game's (the relay gives a room back to a new link with the same
 * key). A running match is served again without "players": that is what lists a game as waiting
 * (on relays of every version); "running" tells a newer relay that its players were in a match. */
static int held_names(char *out, size_t n);
static void held_seals(char *out, size_t n);
static void send_serve(void) {
    char json[1280], pw[32] = "";
    const char *with = game_pw[0] ? ", with a password" : "";        /* the password itself is not logged */
    if (game_pw[0]) snprintf(pw, sizeof pw, ",\"pw\":\"%s\"", game_pw);
    if (match_started) {
        /* held: whose seats we keep (a relay that restarted knows nothing of them, and can send
         * them back here when they come by Quick Match); seals: those seats' seals (a newer
         * relay then gives them only to their players' resume tokens; older ones ignore it) */
        char names[160], seals[900];
        held_names(names, sizeof names);
        held_seals(seals, sizeof seals);
        snprintf(json, sizeof json, "{\"t\":\"serve\",\"room\":\"%s\",\"key\":\"%s\",\"running\":true,\"held\":[%s],\"seals\":{%s}%s}",
                 room, host_key, names, seals, pw);
        host_log("host: serving room %s on %s again (match running; held: %s)%s", room, url, names[0] ? names : "none", with);
    } else {
        /* name and hero: the joiners' lists show whose game it is; approve: the host starts it
         * (not in test mode: rgtest hosts start by themselves) */
        snprintf(json, sizeof json, "{\"t\":\"serve\",\"room\":\"%s\",\"key\":\"%s\",\"players\":%d,\"name\":\"%s\",\"hero\":%d,\"approve\":%s%s}",
                 room, host_key, remote_players, net_nickname(), host_hero <= 9 ? (int)host_hero : -1, test_mode ? "false" : "true", pw);
        host_log("host: offering room %s on %s for %d remote player(s)%s", room, url, remote_players, with);
    }
    serve_sent = ws_send(1, json, strlen(json));
    memset(json, 0, sizeof json);
    memset(pw, 0, sizeof pw);
    served = 0;
}

/* serve, but a game with a password only once the relay's welcome said it keeps passwords: an
 * older relay would offer it to everyone (EV_WELCOME serves it then) */
static void try_serve(void) {
    if (game_pw_bad) return;
    if (game_pw[0] && relay_locks < 1) {
        if (relay_locks == 0 && !pw_blocked) {
            pw_blocked = 1;
            host_log("host: the relay %s cannot keep a password: the game is not offered", url);
        }
        return;
    }
    send_serve();
}

/* a frame from the relay (op 1 text, 2 binary; msg NUL-terminated) */
static void on_relay_frame(int op, const uint8_t *msg, size_t len) {
    if (op == 1) {
        char t[24];
        json_str((const char *)msg, "t", t, sizeof t);
        if (!strcmp(t, "player_joined")) {
            /* "name\0seal\0": the seal (a relay with resume tokens: the hash it keeps of the
             * player's token, never the token) is 64 hex digits, or "" */
            char data[32 + 72], *seal;
            json_str((const char *)msg, "name", data, 32);
            seal = data + strlen(data) + 1;
            json_str((const char *)msg, "seal", seal, 72);
            int hexits = 0;
            while ((seal[hexits] >= '0' && seal[hexits] <= '9') || (seal[hexits] >= 'a' && seal[hexits] <= 'f')) hexits++;
            if (hexits != 64 || seal[64]) seal[0] = 0;
            push_ev(EV_JOIN, json_int((const char *)msg, "pid", -1), data, (int)(seal - data + strlen(seal) + 1));
        } else if (!strcmp(t, "player_left")) {
            push_ev(json_int((const char *)msg, "lost", 0) ? EV_LOST : EV_LEAVE, json_int((const char *)msg, "pid", -1), NULL, 0);
        } else if (!strcmp(t, "seats")) {
            push_ev(EV_SEATS, 0, msg, (int)len + 1);
        } else if (!strcmp(t, "serving")) {
            char r[72];
            json_str((const char *)msg, "room", r, sizeof r);
            push_ev(EV_SERVING, 0, r, (int)strlen(r) + 1);
        } else if (!strcmp(t, "error")) {
            char op[16], code[24], r[72];
            host_log("host: relay error %s", (const char *)msg);
            json_str((const char *)msg, "op", op, sizeof op);
            json_str((const char *)msg, "code", code, sizeof code);
            json_str((const char *)msg, "room", r, sizeof r);
            if (!strcmp(op, "serve") && !strcmp(code, "taken")) push_ev(EV_TAKEN, 0, r, (int)strlen(r) + 1);
        } else if (!strcmp(t, "welcome")) {
            /* "lock":true: it keeps games with a password; "resume":true: it gives resume tokens
             * (a name never holds a quote) */
            int lock = strstr((const char *)msg, "\"lock\":true") != NULL, resume = strstr((const char *)msg, "\"resume\":true") != NULL;
            push_ev(EV_WELCOME, lock | resume << 1, NULL, 0);
        } else if (getenv("RT_NET_DEBUG")) host_log("host: relay %s", (const char *)msg);
    } else if (len >= 2) {
        push_ev(EV_DATA, msg[0] | msg[1] << 8, msg + 2, (int)len - 2);
    }
}

/* the link is open: we introduce ourselves before anything else can go out on it, then it becomes
 * `ws` (with a reference of its own); the game thread serves the room again (EV_UP) */
static void link_up(rt_link *l) {
    static const char hello[] = "{\"t\":\"hello\",\"v\":1,\"name\":\"RGHost\"}";
    link_send(l, 1, hello, sizeof hello - 1);
    link_ref(l);
    pthread_mutex_lock(&send_lock);
    ws = l;
    ws_up = 1;
    pthread_mutex_unlock(&send_lock);
    connecting = 0;
    push_ev(EV_UP, 0, NULL, 0);
}

/* the link ended: the reader's reference goes, and the game thread closes `ws` (EV_CLOSED) */
static void link_down(rt_link *l) {
    link_release(l);
    pthread_mutex_lock(&send_lock);
    ws_up = 0;
    pthread_mutex_unlock(&send_lock);
    push_ev(EV_CLOSED, 0, NULL, 0);
}

static rt_link *open_relay(void) {
    char buf[128];
    const char *u = relay_for_hosting(net_server_url(), net_nickname(), buf, sizeof buf);
    no_relay = !u;
    rt_link *l = u ? link_open(u, "host") : NULL;
    if (l) snprintf(url, sizeof url, "%s", u);
    return l;
}

#ifndef RT_NO_THREADS
/* connects (off the game thread: a dead server must not freeze the game), then reads */
static void *link_thread(void *arg) {
    (void)arg;
    rt_link *l = open_relay();
    if (!l) { connecting = 0; return NULL; }
    link_up(l);
    uint8_t *msg = (uint8_t *)malloc(1 << 20);
    size_t len;
    int op;
    while ((op = link_read(l, msg, 1 << 20, &len)) != 0) on_relay_frame(op, msg, len);
    free(msg);
    link_down(l);
    return NULL;
}
#else
/* Without threads (the browser build): the same, stepped from rg_server_pump. */
static rt_link *pending;                 /* the link being opened or read (the reader's reference) */
static uint32_t pending_since;

static void link_start(void) {
    pending = open_relay();
    pending_since = host_time_ms();
    if (!pending) connecting = 0;
}

static void link_step(void) {
    if (!pending) return;
    if (!ws_up) {                        /* still connecting */
        int s = link_state(pending);
        if (s == 1) link_up(pending);
        else if (s < 0 || host_time_ms() - pending_since > 10000) {
            link_close(pending);
            link_release(pending);
            pending = NULL;
            connecting = 0;
        }
        return;
    }
    static uint8_t *msg;
    if (!msg) msg = (uint8_t *)malloc(1 << 20);
    for (;;) {
        size_t len;
        int op = link_poll(pending, msg, 1 << 20, &len);
        if (op == 0) return;
        if (op < 0) { link_down(pending); pending = NULL; return; }
        on_relay_frame(op, msg, len);
    }
}
#endif

/* ------------------------------------------------------------------ sessions */
typedef struct {
    int used, pid, accepted, closed;
    uint32_t obj, addr;                  /* guest connection and address objects */
    ev *in_head, *in_tail;
    char name[32];                       /* relay nickname (a seat given with a resume token: the seat's) */
    char seal[65];                       /* that seat's seal, "" none: held, it goes only to that seal */
    int key, slot;                       /* the engine's player key and seat (0 = not yet known) */
    int checked;                         /* rejoin: looked for a held seat */
    int away;                            /* the relay connection dropped; the engine is not told (seat held) */
    uint32_t away_since;
    int heir_of;                         /* rejoin: index + 1 of the held session this one takes over */
} sess_t;
static sess_t sess[MAX_SESS];
static int nsess;                        /* slots handed out so far */
static uint32_t srv_ctrl;                /* the engine's server controller (pending joins at +0x94) */
static int force_key, drop_join_key, rejoin_off;

static sess_t *by_pid(int pid) {
    sess_t *r = NULL, *live = NULL;      /* the newest session with this pid; the newest one in the game */
    for (int i = 0; i < nsess; i++) {
        if (!sess[i].used || sess[i].pid != pid) continue;
        r = &sess[i];
        if (!sess[i].closed && !sess[i].away) live = r;
    }
    return live ? live : r;
}
static sess_t *sess_of(uint32_t obj) { uint32_t i = LD32(obj + 4); return i < (uint32_t)nsess ? &sess[i] : NULL; }

static void to_player(sess_t *s, const uint8_t *data, uint32_t len) {
    uint8_t *buf = (uint8_t *)malloc((size_t)len + 2);
    buf[0] = (uint8_t)s->pid;
    buf[1] = (uint8_t)(s->pid >> 8);
    memcpy(buf + 2, data, len);
    /* The engine counts it as sent either way, and a lost message leaves that player waiting for
     * it: link.c ends a link whose send failed (EV_CLOSED holds the seats, the players come back
     * with the whole battle state); this says whose message it was. */
    if (!ws_send(2, buf, (size_t)len + 2))
        host_log("host: %u bytes for player %d not sent (relay link %s)", len, s->pid, ws_up ? "failed" : "down");
    free(buf);
}

static void free_queue(sess_t *s) {
    while (s->in_head) { ev *n = s->in_head->next; free(s->in_head); s->in_head = n; }
    s->in_tail = NULL;
}

/* the pending join of a session, or 0 (ctrl+0x94: list of {prev, next, entry}; entry = {conn
 * wrapper (our object at +0x7c), state, info, key +0xc, seat +0x10}) */
static uint32_t pending_entry(sess_t *s) {
    if (!srv_ctrl || !s->obj) return 0;
    for (uint32_t node = LD32(srv_ctrl + 0x94); node; node = LD32(node + 4)) {
        uint32_t ent = LD32(node + 8);
        if (ent && LD32(ent) && LD32(LD32(ent) + 0x7c) == s->obj) return ent;
    }
    return 0;
}

/* The new connection has its battle state: the held session now belongs to it. */
static void take_over(sess_t *s) {
    sess_t *old = &sess[s->heir_of - 1];
    s->heir_of = 0;
    host_log("host: player %d (%s) is back in the match (was player %d)", s->pid, s->name, old->pid);
    free_queue(old);
    for (int i = 0; i < nsess; i++)      /* an older game's session with that relay pid is not it */
        if (&sess[i] != old && &sess[i] != s && sess[i].pid == s->pid) sess[i].pid = -1;
    old->pid = s->pid;
    old->away = 0;
    old->in_head = s->in_head;           /* anything the new connection sent after its handshake */
    old->in_tail = s->in_tail;
    s->in_head = s->in_tail = NULL;
    s->used = 0;                         /* by_pid finds the held session now */
}

/* Is newcomer s the player of held seat o? Through a relay that gives resume tokens, a seat with a
 * seal goes only to that seal (the player showed its token, whatever their name now), a seat
 * without one by name to a newcomer without one; through an older relay ("resume" not in its
 * welcome: no seals), by name. Not known yet (-1): by seal, as with a newer one. */
static int same_seat(const sess_t *o, const sess_t *s) {
    if (relay_resume != 0 && (o->seal[0] || s->seal[0])) return o->seal[0] && !strcmp(o->seal, s->seal);
    return !strcasecmp(o->name, s->name);
}

static void track_seats(void) {
    uint32_t now = host_time_ms();
    for (int i = 0; i < nsess; i++) {
        sess_t *s = &sess[i];
        if (HOLD_MS && s->used && s->away && now - s->away_since > HOLD_MS) {
            s->away = 0;
            s->closed = 1;
            host_log("host: player %d (%s) did not come back; the engine is told", s->pid, s->name);
        }
        if (!s->used || s->closed || s->key || !s->accepted) continue;
        uint32_t ent = pending_entry(s);
        if (!ent) continue;
        uint32_t st = LD32(ent + 4), key = LD32(ent + 0xc), slot = LD32(ent + 0x10);
        if (st == 3 && slot == 0 && !s->checked && s->name[0]) {
            s->checked = 1;
            for (int j = 0; j < nsess; j++) {
                sess_t *o = &sess[j];
                if (o != s && o->used && !o->closed && o->away && o->key > 0 && o->slot > 0 && same_seat(o, s)) {
                    o->away_since = now;         /* do not give the seat up during the handshake */
                    s->heir_of = j + 1;
                    ST32(ent + 0x10, (uint32_t)o->slot);
                    force_key = o->key;
                    drop_join_key = o->key;
                    host_log("host: player %d (%s) comes back: key %d, seat %d", s->pid, s->name, o->key, o->slot);
                    break;
                }
            }
        }
        if (st == 4 && key) {
            s->key = (int)key;
            s->slot = (int)slot;
            host_log("host: player %d (%s) is key %u, seat %u", s->pid, s->name, key, slot);
        }
    }
}

static int remote_connected(void) {
    int n = 0;
    for (int i = 0; i < nsess; i++) if (sess[i].used && !sess[i].closed) n++;
    return n;
}
/* a match is running while a remote player's connection is alive */
static int match_live(void) {
    for (int i = 0; i < nsess; i++) if (sess[i].used && sess[i].accepted && !sess[i].closed) return 1;
    return 0;
}
/* "A","B": the players of this match whose seats are held (send_serve); returns how many */
static int held_names(char *out, size_t n) {
    int k = 0;
    size_t len = 0;
    out[0] = 0;
    for (int i = 0; i < nsess; i++) {
        sess_t *s = &sess[i];
        if (!s->used || s->closed || !s->away || s->key <= 0 || !s->name[0] || strchr(s->name, '"') || strchr(s->name, '\\')) continue;
        int w = snprintf(out + len, n - len, "%s\"%s\"", k ? "," : "", s->name);
        if (w < 0 || (size_t)w >= n - len) { out[len] = 0; break; }   /* the ones that fit */
        len += (size_t)w;
        k++;
    }
    return k;
}
/* "A":"<seal>",…: the held seats that have a seal (send_serve) */
static void held_seals(char *out, size_t n) {
    size_t len = 0;
    out[0] = 0;
    for (int i = 0; i < nsess; i++) {
        sess_t *s = &sess[i];
        if (!s->used || s->closed || !s->away || s->key <= 0 || !s->name[0] || !s->seal[0] || strchr(s->name, '"') || strchr(s->name, '\\')) continue;
        int w = snprintf(out + len, n - len, "%s\"%s\":\"%s\"", len ? "," : "", s->name, s->seal);
        if (w < 0 || (size_t)w >= n - len) { out[len] = 0; break; }
        len += (size_t)w;
    }
}

/* ------------------------------------------------------------------ guest objects (MT transport) */
static uint32_t listener_obj, conn_vt, addr_vt, hs_vt, hs_str;

/* ------------------------------------------------------------------ the start panel */
#define MAX_SEATS 3
static char seat_name[MAX_SEATS][32];    /* the players seated in our waiting game (relay "seats") */
static int nseated, start_sel, starting;
static uint8_t held[256];                /* keys whose press the panel or the picker took: their release too */

static void seats_clear(void) { nseated = 0; start_sel = 0; starting = 0; }

/* {"t":"seats","room":"..","names":["Pia","Quinn"],"of":2}. The selection stays on the player it
 * was on (when they leave, on START): OK must never remove someone the host did not choose. A
 * "seats" after START means the relay lists the game again (the start did not happen). */
static void seats_update(const char *j) {
    const char *p = strstr(j, "\"names\":[");
    char chosen[32] = "";
    if (start_sel > 0 && start_sel <= nseated) snprintf(chosen, sizeof chosen, "%s", seat_name[start_sel - 1]);
    nseated = 0;
    starting = 0;
    if (p) {
        p += 9;
        while (*p == '"' && nseated < MAX_SEATS) {
            char *o = seat_name[nseated];
            size_t i = 0;
            for (p++; *p && *p != '"'; p++)
                if (i + 1 < sizeof seat_name[0]) o[i++] = *p;
            o[i] = 0;
            nseated++;
            if (*p) p++;
            if (*p == ',') p++;
        }
    }
    start_sel = 0;
    for (int i = 0; chosen[0] && i < nseated; i++)
        if (!strcmp(seat_name[i], chosen)) start_sel = i + 1;
    host_log("host: %d of %d player(s) seated", nseated, remote_players);
}

/* the panel: while players sit down, and after START until the match runs (STARTING) */
static int start_panel(void) { return serving && !match_started && (nseated > 0 || starting); }

/* Up/Down choose, OK starts the game (all seats taken) or removes that player. After START the
 * relay no longer lists the game and ignores both, so the panel offers neither until the match
 * runs or the relay lists the game again ("seats"); Back/Esc stops hosting (rg_server_key). */
static int start_panel_key(int k) {
    if (k != 38 && k != 40 && k != 10 && k != 32 && k != 17) return 0;
    if (starting || stopping) return 1;  /* stopping: the host screen leaves in a moment */
    if (k == 38 && start_sel > 0) start_sel--;
    else if (k == 40 && start_sel < nseated) start_sel++;
    else if (k != 38 && k != 40 && start_sel == 0) {
        if (nseated >= remote_players && ws_send(1, "{\"t\":\"start\"}", 13)) {
            starting = 1;
            host_log("host: starting the game");
        }
    } else if (k != 38 && k != 40) {
        char json[96];
        snprintf(json, sizeof json, "{\"t\":\"kick\",\"name\":\"%s\"}", seat_name[start_sel - 1]);
        if (ws_send(1, json, strlen(json))) host_log("host: removing %s from the game", seat_name[start_sel - 1]);
        start_sel = 0;
    }
    return 1;
}

static void bad_slot(int slot) {
    rt_fatal("host: unimplemented MT object method (vtable slot 0x%x, this=%08x, ret=%08x)", slot, cpu.r[ECX], LD32(cpu.r[ESP]));
}
static uint32_t make_vtable(const char *name, int slots) {
    uint32_t vt = rt_heap_alloc((uint32_t)slots * 4);
    for (int i = 0; i < slots; i++) {
        char *n = (char *)malloc(64);
        snprintf(n, 64, "%s+0x%x", name, i * 4);
        ST32(vt + (uint32_t)i * 4, rt_stub_register(n, bad_slot, i * 4));
    }
    return vt;
}

/* acceptor (0x100df500): setController(controller) -> our listener instead of tcp://:12345.
 * +0x18 is "listening": the LAN host screen's update (0x100ca8d0) leaves for the main menu once it
 * is 0, and its exit deletes the acceptor, which closes the listener (l_close). That is how
 * Back/Esc stops hosting (the screen itself ignores every key): stop_hosting, or here when the key
 * came before the screen was up. */
static void acc_set_controller(int arg) {
    (void)arg;
    uint32_t acc = cpu.r[ECX], ctrl = rt_arg(0);
    ST32(acc + 4, ctrl);
    ST32(acc + 8, listener_obj);
    ST8(acc + 0x18, stopping ? 0 : 1);
    srv_ctrl = ctrl;
    host_acc = acc;
    host_log("host: controller %08x attached to the acceptor %08x", ctrl, acc);
    rt_ret(1, 1);
}
static void any_dtor(int arg) { (void)arg; rt_ret(cpu.r[ECX], 1); }
static void l_accept(int arg) {
    (void)arg;
    for (int i = 0; i < nsess; i++) {
        sess_t *s = &sess[i];
        if (s->used && !s->accepted && !s->closed) {     /* not one who already left again */
            s->accepted = 1;
            s->obj = rt_heap_alloc(0x400);
            memset(M + s->obj, 0, 0x400);
            ST32(s->obj, conn_vt);
            ST32(s->obj + 4, (uint32_t)i);
            host_log("host: accepted player %d (conn %08x)", s->pid, s->obj);
            rt_ret(s->obj, 0);
            return;
        }
    }
    rt_ret(0, 0);
}
/* A game's players are out of it: none of them is held for a rejoin any more. */
static void close_sessions(void) {
    for (int i = 0; i < nsess; i++) {
        if (!sess[i].used) continue;
        sess[i].closed = 1;
        sess[i].away = 0;
        sess[i].heir_of = 0;
    }
}
/* The hosted game is over: the relay must stop sending Quick Match players to this room. */
static void end_serving(void) {
    serving = 0;
    host_acc = 0;
    reserve_at = 0;
    seats_clear();
    close_sessions();                    /* that game's players */
    /* abort: its match never ran here (Back/Esc after START, or a start that timed out): the
     * relay sends the players it sent here away at once instead of waiting for us to come back */
    const char *msg = match_started ? "{\"t\":\"unserve\"}" : "{\"t\":\"unserve\",\"abort\":true}";
    ws_send(1, msg, strlen(msg));
}
/* The engine's game server is gone (match over, or the host left the host screen). */
static void l_close(int arg) {
    (void)arg;
    host_log("host: listener closed");
    end_serving();
    rt_ret(0, 0);
}

/* conn.address(): callers only print it (vtable slot 0x14 no-op; string object at +0xc -> header
 * -> char* at +0xc) */
static void addr_nop(int arg) { (void)arg; rt_ret(0, 1); }
static void c_address(int arg) {
    (void)arg;
    sess_t *s = sess_of(cpu.r[ECX]);
    if (s && !s->addr) {
        char name[32];
        snprintf(name, sizeof name, "relay:player%d", s->pid);
        s->addr = rt_heap_alloc(0x20);
        uint32_t hdr = rt_heap_alloc(0x20);
        memset(M + s->addr, 0, 0x20);
        memset(M + hdr, 0, 0x20);
        ST32(hdr + 0xc, rt_strdup_guest(name));
        ST32(s->addr, addr_vt);
        ST32(s->addr + 0xc, hdr);
    }
    rt_ret(s ? s->addr : 0, 0);
}
static void c_dtor(int arg) { (void)arg; rt_ret(cpu.r[ECX], 1); }
static void c_state(int arg) { (void)arg; rt_ret(3, 0); }
static void c_alive(int arg) { (void)arg; sess_t *s = sess_of(cpu.r[ECX]); rt_ret(s && !s->closed, 0); }
static void c_close(int arg) {
    (void)arg;
    sess_t *s = sess_of(cpu.r[ECX]);
    if (s) { host_log("host: the engine closes the connection of player %d", s->pid); s->closed = 1; }
    rt_ret(0, 0);
}
/* RT_NET_DEBUG: a game message with the time and its first bytes (one zlib stream: inflate
 * offline; its u32 header is id, flag, kind, sender, N, recipients[N], ... turn) */
static void dbg_msg(const char *dir, int pid, const uint8_t *p, uint32_t len) {
    if (!getenv("RT_NET_DEBUG")) return;
    char hex[2 * 128 + 1];
    uint32_t n = len < 128 ? len : 128;
    for (uint32_t i = 0; i < n; i++) snprintf(hex + 2 * i, 3, "%02x", p[i]);
    hex[2 * n] = 0;
    host_log("host: %u %s player %d: %u bytes %s%s", host_time_ms(), dir, pid, len, hex, n < len ? "..." : "");
}
static void c_send(int arg) {
    (void)arg;
    sess_t *s = sess_of(cpu.r[ECX]);
    uint32_t ch = rt_arg(0), ptr = rt_arg(1), len = rt_arg(2);
    /* not to a closed session (its relay pid may belong to a player who has come back since), nor
     * to one whose player is away (see track_seats) */
    if (s && !s->closed && !s->away && ch == CH_GAME && len <= 1u << 20) {
        dbg_msg("->", s->pid, M + ptr, len);
        to_player(s, M + ptr, len);
        /* handshake state 4 sends the battle state, then gives up registering a key it has */
        if (s->heir_of) { uint32_t ent = pending_entry(s); if (ent && LD32(ent + 4) == 4) take_over(s); }
    }
    rt_ret(1, 3);
}
/* recv(channel, flag) -> MT message object (ByteStream at +0xc) or 0 */
static void c_recv(int arg) {
    (void)arg;
    uint32_t obj = cpu.r[ECX], ch = rt_arg(0);
    sess_t *s = sess_of(obj);
    if (!s || ch != CH_GAME || !s->in_head) { rt_ret(0, 2); return; }
    ev *e = s->in_head;
    s->in_head = e->next;
    if (!s->in_head) s->in_tail = NULL;
    /* never freed by us: the engine may keep messages (the real connection pools them) */
    uint32_t msg = eng_new(0x48);
    tcall(0x1011f700, msg, 1, (uint32_t)e->len + 0x40, 0, 0);       /* MT message constructor */
    uint32_t buf = rt_heap_alloc((uint32_t)e->len + 1);
    memcpy(M + buf, e->data, (size_t)e->len);
    uint32_t os = msg + 0xc + 8;                                    /* ostream part: write(buf, len) */
    tcall(LD32(LD32(os)), os, 2, buf, (uint32_t)e->len, 0);
    rt_heap_free(buf);
    dbg_msg("<-", s->pid, e->data, (uint32_t)e->len);
    free(e);
    rt_ret(msg, 2);
}

/* ------------------------------------------------------------------ rejoin */
/* 0x10023f40 key allocation (entry hook): a player coming back gets their old key */
static int hook_key_alloc(void) {
    if (force_key <= 0) return 0;
    uint32_t pool = cpu.r[ECX], used = LD32(pool + 0x1c);
    int k = force_key;
    force_key = 0;
    ST8(used + (uint32_t)k, 1);
    cpu.r[EAX] = (uint32_t)k;
    cpu.r[ECX] = used;
    cpu.r[ESP] += 4;                                                /* ret */
    return 1;
}
/* the server controller's command dispatch (vtable 0x101779a0 slot 9, 0x1000e150): the join
 * command for a player coming back goes only to them */
static void ctrl_command(int arg) {
    (void)arg;
    uint32_t ctrl = cpu.r[ECX], c = rt_arg(0);
    if (drop_join_key > 0 && c && tcall(0x1000ce50, c, 0, 0, 0, 0) == 0xc && (int)LD32(c + 0x44) == drop_join_key) {
        static uint32_t only;
        if (!only) only = rt_heap_alloc(4);
        uint32_t keys = LD32(c + 0x24), n = LD32(c + 0x2c);         /* recipients (player keys) */
        ST32(only, (uint32_t)drop_join_key);
        ST32(c + 0x24, only);
        ST32(c + 0x2c, 1);
        tcall(0x1005c1d0, LD32(ctrl + 0x8c), 1, c, 0, 0);            /* broadcast to the sessions */
        ST32(c + 0x24, keys);
        ST32(c + 0x2c, n);
        host_log("host: join command for key %d sent only to that player (coming back; %u recipients)", drop_join_key, n);
        drop_join_key = 0;
        tcall(0x100f3e70, c, 1, 0, 0, 0);                          /* unref */
        if (!tcall(0x10112570, c, 0, 0, 0, 0)) tcall(LD32(LD32(c)), c, 1, 1, 0, 0);   /* delete */
    } else {
        tcall(0x1000e150, ctrl, 1, c, 0, 0);
    }
    rt_ret(0, 1);
}
/* The client controller's join handler (vtable 0x10188d18 slot 0x58, 0x100e16a0), every instance:
 * for a key and seat already in the game, put the old player objects back after it. */
static uint32_t join_rec(uint32_t g, int key) {
    uint32_t recs = LD32(g + 0x1c);
    return recs && key > 0 && key < (int)LD32(recs + 0xc) && LD32(recs + 0x10) ? LD32(recs + 0x10) + 4u * (uint32_t)key : 0;
}
static uint32_t join_seat(uint32_t g, int seat) {
    uint32_t seats = LD32(g + 0x14);
    return seats && seat > 0 && seat <= 4 && LD32(seats + 0x2c) ? LD32(seats + 0x2c) + 4u * (uint32_t)seat : 0;
}
static void client_join(int arg) {
    (void)arg;
    uint32_t g = cpu.r[ECX], c = rt_arg(0);
    int key = c ? (int)LD32(c + 0x44) : 0, seat = c ? (int)LD32(c + 0x48) : 0;
    uint32_t r = join_rec(g, key), p = join_seat(g, seat);
    uint32_t old_rec = r ? LD32(r) : 0, old_player = p ? LD32(p) : 0;
    tcall(0x100e16a0, g, 1, c, 0, 0);                              /* releases cmd */
    if (old_rec && old_player && (r = join_rec(g, key)) && (p = join_seat(g, seat))) {
        ST32(r, old_rec);
        ST32(p, old_player);
        host_log("host: back in a match: key %d, seat %d kept", key, seat);
    }
    rt_ret(0, 1);
}

/* ------------------------------------------------------------------ engine fixes (every instance) */
static void save_regs(uint32_t *r) { memcpy(r, cpu.r, sizeof cpu.r); }
static void load_regs(const uint32_t *r) { memcpy(cpu.r, r, sizeof cpu.r); }

/* PlaceTileUIState::enter (0x100b2c20), before `cmp eax,5` at 0x100b2c66: for a player who has
 * surrendered or been knocked out (state 5, or no player object) it returns early without setting
 * the tile layer (this+0x84 = this->layer(2), 0x1008cbc0), which update still writes into: a
 * crash or heap corruption for the last player to surrender in a 3-4 player match. */
static int hook_place_tile(void) {
    uint32_t self = cpu.r[ESI], st = cpu.r[EAX];
    if (st != 5 && LD32(LD32(LD32(self + 0x10) + 0x2c) + st * 4)) return 0;
    uint32_t r[8];
    save_regs(r);
    uint32_t layer = tcall(0x1008cbc0, self, 1, 2, 0, 0);
    load_regs(r);
    ST32(self + 0x84, layer);
    return 0;
}
/* Casino member clear (0x10094eac: mov edx,[ecx]; push 1; call [edx]): never delete the context's
 * own online user object (context 0x101b828c, user at +0xe4), which a stale member entry may hold. */
static int hook_member_clear(void) {
    uint32_t ctx = LD32(0x101b828c);
    return ctx && cpu.r[ECX] == LD32(ctx + 0xe4);
}
/* Battle Stats (0x100ed2e0), before `cmp eax,ecx; jbe` at 0x100ed448: EAX and ECX are the local
 * player's record end and start (+0x13c, +0x138: ms on the engine clock 0x100edc60, which starts
 * with the process). A player back in a running match after a restart has the record from the
 * battle state, whose loader sets start = now - elapsed (0x100273b2): before this process's clock
 * began, a negative start, and the unsigned compare showed "Time Played 0:00". Compare the
 * elapsed time itself (ECX 0); a record that starts after the clock is left as it is. */
static int hook_time_played(void) {
    uint32_t end = cpu.r[EAX], start = cpu.r[ECX];
    if (end && end <= start && (int32_t)(end - start) > 0) {
        host_log("rt: Time Played: the record began before this process (%u s)", (end - start) / 1000u);
        cpu.r[EAX] = end - start;
        cpu.r[ECX] = 0;
    }
    return 0;
}

/* ------------------------------------------------------------------ the host's hero and name */
/* LAN host entry (0x100ca920): at 0x100ca9d9 (mov ebp,edx) EDX is the host's random hero, rolled
 * with a generator seeded from the clock that came out the same game after game: a random hero
 * is the host's own roll (test mode keeps the engine's, its runs stay repeatable) */
static int hook_host_hero(void) {
    if (host_hero <= 9) cpu.r[EDX] = host_hero;
    else if (serving && !test_mode) cpu.r[EDX] = (uint32_t)(host_random() % 10);
    return 0;
}
/* at 0x100caa30 EDI is the host's player setup (+0 name string): give it the nickname */
static int hook_host_name(void) {
    if (!host_name || !cpu.r[EDI]) return 0;
    uint32_t r[8];
    save_regs(r);
    tcall(0x100f10b0, cpu.r[EDI], 1, host_name, 0, 0);               /* std::string assign */
    load_regs(r);
    return 0;
}

/* ------------------------------------------------------------------ the host's Battle Stats */
/* The online client's screen (0x100ec8b0) leaves the engine's Battle Stats (0x100ece90, enter
 * 0x100ed2e0) under its end screen; the host's LAN screen has none, and that screen cannot be
 * shown here: its constructor keeps the online user object (ctx+0xe4), its entry ends with an
 * online request (user vt+0x10 with the casino ctx+0xe8, 0x100ed787), and its menu takes keys
 * only once the online user's callbacks set +0x40 (0x100ecc70) or +0x90 (0x100ecd60; filter
 * 0x100ecc10). The host gets the same lines instead, taken from the stats copy the end screen got
 * (host_screen_update) and drawn over the main menu once the end screen has gone
 * (draw_battle_stats). Guest reads only: nothing here changes what the engine does.
 * A record: +4 name, +8 type (2 = AI), +0x40 turns, +0x134 rank (1 won, < 1 none), +0x138 start
 * and +0x13c end (ms, engine clock). */
#define STATS_ROWS 8
#define STATS_MS 10000                   /* on screen this long without a key (then host=auto hosts again) */
#define STATS_GRACE_MS 500               /* OK/Back count after this long on screen... */
#define STATS_GRACE_FRAMES 8             /* ...and this many frames: a second press for the end screen */
#define STATS_WAIT_MS 30000              /* none if the main menu is not back this long after the match */
static int stats_state;                  /* 0 none, 1 taken (waiting for the main menu), 2 shown */
static uint32_t stats_at;                /* when taken, then when first drawn (host_time_ms) */
static int stats_frames;                 /* frames drawn since shown (rg_server_compose), up to the grace's */
static uint32_t stats_secs;
static int stats_turns, stats_rows;
static struct { char name[40]; const char *result; } stats_row[STATS_ROWS];

/* the record of key i (0x10027430: none outside 0..count-1) */
static uint32_t stats_rec(uint32_t stats, int i) {
    return i >= 0 && i < (int32_t)LD32(stats + 0xc) ? LD32(LD32(stats + 0x10) + 4u * (uint32_t)i) : 0;
}
/* a record's name: a string (header: +0 refs, encoding in bits 28..30; +4 length; +0xc chars; c_str
 * 0x100ee800 gives "" for an encoding of 2 or more); an empty one is "CPU" or "PLAYER", as the end
 * screen (0x100db8c0) says */
static void stats_name(uint32_t rec, char *out, size_t n) {
    uint32_t hdr = LD32(rec + 4);
    size_t k = 0;
    if (hdr && (LD32(hdr) >> 28 & 7) < 2) {
        uint32_t len = LD32(hdr + 4), p = LD32(hdr + 0xc);
        while (p && k < len && k + 1 < n && LD8(p + (uint32_t)k)) { out[k] = (char)LD8(p + (uint32_t)k); k++; }
    }
    out[k] = 0;
    if (!k) snprintf(out, n, "%s", LD32(rec + 8) == 2 ? "CPU" : "PLAYER");
}
/* The lines of Battle Stats (0x100ed2e0): Time Played (m:ss) and Turns Played from the local
 * player's record, then for place 1..count+1 the (last) record ranked there, else the first
 * unranked one (rank < 1) after the one taken before, with "Wins" (rank 1), "Loses" (ranked) or
 * "-". The local player is the host: its record has the nickname (hook_host_name), and its key is
 * 1 (the LAN host entry 0x100ca920 adds the host first, 0x10023eb0 hands out 1 first). */
static void take_battle_stats(uint32_t stats) {
    int count = (int32_t)LD32(stats + 0xc), last = -1;
    if (count > 64) count = 64;              /* 5 slots for up to 4 players: never near */
    stats_rows = 0;
    for (int place = 1; place <= count + 1 && stats_rows < STATS_ROWS; place++) {
        int ranked = -1, unranked = -1;
        for (int i = 0; i <= count; i++) {
            uint32_t r = stats_rec(stats, i);
            if (!r) continue;
            int32_t rank = (int32_t)LD32(r + 0x134);
            if (rank == place) ranked = i;
            else if (unranked < 0 && i > last && rank <= 0) unranked = i;
        }
        if (ranked < 0 && unranked < 0) continue;
        if (ranked < 0) last = unranked;
        uint32_t r = stats_rec(stats, ranked >= 0 ? ranked : unranked);
        int32_t rank = (int32_t)LD32(r + 0x134);
        stats_name(r, stats_row[stats_rows].name, sizeof stats_row[0].name);
        stats_row[stats_rows++].result = rank == 1 ? "Wins" : rank > 0 ? "Loses" : "-";   /* the font draws capitals */
    }
    const char *nick = net_nickname();
    char nm[40];
    uint32_t me = 0, r1 = stats_rec(stats, 1);
    for (int i = 0; i < count && !me; i++) {
        uint32_t r = stats_rec(stats, i == 0 ? 1 : i == 1 ? 0 : i);  /* key 1 first */
        if (!r) continue;
        stats_name(r, nm, sizeof nm);
        if (!strcmp(nm, nick)) me = r;
    }
    if (!me) me = r1;
    uint32_t start = me ? LD32(me + 0x138) : 0, end = me ? LD32(me + 0x13c) : 0;
    stats_secs = end && (int32_t)(end - start) > 0 ? (end - start) / 1000u : 0;   /* as hook_time_played */
    stats_turns = me ? (int32_t)LD32(me + 0x40) : 0;
    stats_state = 1;
    stats_at = host_time_ms();
    char line[160];
    size_t len = 0;
    line[0] = 0;
    for (int i = 0; i < stats_rows && len < sizeof line; i++) {
        int w = snprintf(line + len, sizeof line - len, "%s%s %s", i ? ", " : "", stats_row[i].name, stats_row[i].result);
        if (w < 0) break;
        len += (size_t)w;
    }
    host_log("host: battle stats: %u:%02u, %d turns, %s%s", stats_secs / 60, stats_secs % 60, stats_turns, line,
             me ? "" : " (no record of the host)");
}
static void close_stats(const char *why) {
    if (stats_state == 2) host_log("host: battle stats closed (%s, %u ms on screen)", why, stats_frames ? host_time_ms() - stats_at : 0u);
    else if (stats_state) host_log("host: battle stats dropped (%s, %u ms after the match)", why, host_time_ms() - stats_at);
    stats_state = 0;
}

/* ------------------------------------------------------------------ the host's end screen */
/* The LAN host screen's update (vtable 0x10187aac slot 3, 0x100ca8d0) polls the acceptor (slot 2),
 * runs the server controller (slot 5, 0x1000ddf0) and goes back to the main menu (its slot 6, a
 * pop) once the controller stops running (slot 7: byte +0x28 clear) or the acceptor stops
 * listening (+0x18). The controller stops by itself when the match is decided (0x1000d4c0, slot
 * 24: game phase +0x94 not 0 and at most one player alive; 0x100067b0: phase 8; 0x1000d550: a
 * player's key released), after it has sent the result to the players: so the joiners got their
 * end screens and the host the main menu. The single-player screen (0x100deaa0) and the online
 * client's (0x100ec8b0) open the end screen instead (0x100db8c0, ctx and a copy of the
 * controller's stats). This update does the same once a match ran (phase not 0) and hosting was
 * not stopped (Back/Esc); the host screen's exit deletes the controller and the acceptor as before
 * (l_close), and who leaves mid-match is reported as before (c_alive). */
static uint32_t end_stats;               /* the last match's stats (a guest object, reused) */
static void host_screen_update(int arg) {
    (void)arg;
    uint32_t self = cpu.r[ECX], ctrl = LD32(self + 0x14), acc = LD32(self + 0x18);
    if (!ctrl || !acc) { rt_ret(0, 0); return; }
    tcall(LD32(LD32(acc) + 8), acc, 0, 0, 0, 0);                    /* acceptor: poll */
    tcall(LD32(LD32(ctrl) + 0x14), ctrl, 0, 0, 0, 0);               /* controller: update */
    int running = (uint8_t)tcall(LD32(LD32(ctrl) + 0x1c), ctrl, 0, 0, 0, 0);
    int listening = LD8(acc + 0x18) != 0;
    if (running && listening) { rt_ret(0, 0); return; }
    uint32_t game = LD32(ctrl + 0x14);
    if (!running && listening && game && LD32(game + 0x94) != 0) {
        if (!end_stats) {
            end_stats = eng_new(0x18);
            tcall(0x100273d0, end_stats, 0, 0, 0, 0);               /* stats constructor */
        }
        tcall(0x10027b10, end_stats, 1, tcall(0x10006840, ctrl, 0, 0, 0, 0), 0, 0);   /* copy: the controller goes */
        if (serving && !test_mode) take_battle_stats(end_stats);    /* shown after the end screen */
        uint32_t end = eng_new(0x5c);
        tcall(0x100db8c0, end, 2, LD32(self + 0x10), end_stats, 0); /* end screen (ctx, stats) */
        host_log("host: the match is over; end screen");
        tcall(LD32(LD32(self) + 0x1c), self, 1, end, 0, 0);       /* replaceTop, as single player does */
    } else {
        tcall(LD32(LD32(self) + 0x18), self, 0, 0, 0, 0);         /* back to the main menu */
    }
    rt_ret(0, 0);
}

/* ------------------------------------------------------------------ hosting */
/* The screen on top (the screen stack: +4 current, +8 next). The stack is taken from a main menu
 * that is still alive (its vtable; menu_base is the newest one, an older one may be deleted), and
 * kept: it is built once at start-up. */
static uint32_t screens;
static int screens_unknown;              /* an engine whose screen stack differs: not checked */
static uint32_t current_screen(void) {
    if (menu_base && LD32(menu_base) == MAIN_MENU_VT) {
        uint32_t s = LD32(menu_base + 0x10);
        if (s && LD32(s) == SCREENS_VT) screens = s;
        else if (!screens && !screens_unknown) {
            screens_unknown = 1;
            host_log("host: the engine's screen stack differs; hosting is not limited to the main menu");
        }
    }
    return screens ? LD32(screens + 4) : 0;
}
/* Hosting starts only here: elsewhere the hero select and the host screen would be queued on a
 * main menu that is not running (and come up much later, or never), and the picker would take the
 * keys of whatever is on screen. Not while logged in online either (the Online menus). */
static int menu_current(void) {
    if (!menu_base || LD32(menu_base) != MAIN_MENU_VT) return 0;
    uint32_t cur = current_screen();
    return screens ? cur == menu_base : screens_unknown;
}
static int can_host_here(void) { return menu_current() && !net_is_logged_in(); }

static void set_screen(uint32_t screen) { tcall(LD32(LD32(menu_base) + 0x14), menu_base, 1, screen, 0, 0); }

/* Back/Esc while the game waits for its players (host screen, panel, STARTING): see
 * acc_set_controller. The engine then closes the listener and l_close unserves the room. */
static void stop_hosting(void) {
    if (stopping) return;
    host_log("host: hosting stopped (Back/Esc)");
    stopping = 1;
    user_stopped = 1;                        /* if the host screen is not up yet, it leaves at once */
    stop_since = host_time_ms();
    if (host_acc) ST8(host_acc + 0x18, 0);
}

/* What the menus would do for "host a LAN game": build the LAN host screen (a hero list whose
 * length selects the mission and the player count). */
static uint32_t build_host_screen(int players) {
    uint32_t ctx = LD32(menu_base + 0x10), list = eng_new(0xc);
    for (int i = 0; i < players; i++) {
        uint32_t val = eng_new(4);
        ST32(val, (uint32_t)i);
        tcall(0x10104a40, list, 1, val, 0, 0);                      /* list.push_back(&hero) */
    }
    uint32_t screen = eng_new(0x3c);
    tcall(0x100caa80, screen, 2, ctx, list, 0);
    host_log("host: host screen %08x for %d players, host hero %d", screen, players, (int)host_hero);
    return screen;
}

static void start_serving(void) {
    close_sessions();                    /* a previous game's players */
    serving = 1;
    match_started = 0;
    stopping = 0;
    host_acc = 0;
    reserve_at = 0;
    serve_sent = served = 0;
    seats_clear();
    snprintf(host_key, sizeof host_key, "%016llx", (unsigned long long)host_random());
    snprintf(game_pw, sizeof game_pw, "%s", host_pw);
    game_pw_bad = host_pw_given[0] != 0;
    if (game_pw_bad)
        host_log("host: the password given for hosted games is not %d to %d letters or digits: the game is not offered (PASSWORD in the host picker)",
                 RG_PROMPT_MIN, RG_PROMPT_MAX);
    pw_blocked = 0;
    if (ws_up) try_serve();               /* hosting again on the open relay connection (else EV_UP) */
    hosting = 1;
}

/* The host picks a hero in the engine's own hero select (HeroSelectionScreen, ctor 0x100dcff0:
 * (ctx, std::string *out, bool popOnSelect), 0xb8 bytes) with a private copy of its 13-slot vtable
 * (0x101888e0): onSelect (slot 11, 0x100dc7e0) and onBack (slot 12, 0x100dbfc0) run here. */
static int hs_done, pick_players;
static uint32_t hs_obj, hs_seen;          /* the hero select, and when it was last on top */
static void hs_on_select(int arg) {
    (void)arg;
    uint32_t self = cpu.r[ECX];
    if (!hs_done) {
        hs_done = 1;
        /* Random (-2) is the host's own roll: the engine rolls it with the context's generator
         * (ctx+0xe0), seeded once at load from timeGetTime (0x10009012), which in the browser runs
         * on the virtual clock: the same hero on every page load. Rolled by the engine's rule
         * (0x100dc7f7: one of 9 while byte [+0x34]+9 is set, else of 10), flagged at +0xb1 as the
         * engine does (the Random voice); 0x100dc7e0 then only names the hero. */
        if (!test_mode && (int32_t)LD32(self + 0x68) == -2) {
            uint32_t n = LD8(LD32(self + 0x34) + 9) ? 9u : 10u;
            ST32(self + 0x68, (uint32_t)(host_random() % n));
            ST8(self + 0xb1, 1);
        }
        tcall(0x100dc7e0, self, 0, 0, 0, 0);                       /* resolves Random; no pop */
        int hero = (int)LD32(self + 0x68);
        host_hero = (hero >= 0 && hero <= 9) ? (uint32_t)hero : 0xffffffffu;
        picking = 0;
        uint32_t lan = build_host_screen(pick_players);
        tcall(0x1008f0e0, self, 1, lan, 0, 0);                     /* Screen::replaceTop */
        start_serving();
    }
    rt_ret(0, 0);
}
static void hs_on_back(int arg) {
    (void)arg;
    uint32_t self = cpu.r[ECX];
    if (!hs_done) {
        hs_done = 1;
        picking = 0;
        user_stopped = 1;
        host_log("host: hosting cancelled");
        tcall(0x100dbfc0, self, 0, 0, 0, 0);                       /* back to the menu */
    }
    rt_ret(0, 0);
}
static void show_hero_select(int players) {
    if (!hs_str) { hs_str = eng_new(4); tcall(0x100f0e10, hs_str, 2, rt_strdup_guest(""), 0, 0); }   /* never freed by the screen */
    uint32_t hs = eng_new(0xb8);
    tcall(0x100dcff0, hs, 3, LD32(menu_base + 0x10), hs_str, 0);
    tcall(0x100dd5b0, hs, 0, 0, 0, 0);                              /* the ten heroes */
    tcall(0x100dd340, hs, 1, (uint32_t)-2, 0, 0);                   /* and Random */
    ST32(hs, hs_vt);
    hs_done = 0;
    pick_players = players;
    picking = 1;
    hs_obj = hs;
    hs_seen = host_time_ms();
    set_screen(hs);
    host_log("host: hero select %08x", hs);
}

/* hero: 0..9 = that hero, -1 = random, -2 = the host chooses in the hero select. Test mode hosts
 * as before, once the main menu exists (rgtest's keys may still be working the menus). */
static int host_start(int players, int hero, const char *room_name) {
    if (!menu_base || match_live() || picking || serving || (!test_mode && !can_host_here())) {
        host_log("host: cannot host now (only from the main menu, and not while hosting)");
        return 0;
    }
    user_stopped = 0;
    if (stats_state) close_stats("hosting again");
    const char *nick = net_nickname();
    if (room_name) snprintf(room, sizeof room, "%s", room_name);
    else pick_room_name();
    host_name = rt_strdup_guest(nick);
    players = players < 2 ? 2 : players > 4 ? 4 : players;
    remote_players = players - 1;
    host_log("host: hosting %s for %d players (server=%s)", room, players, net_server_url());
    if (hero == -2) { show_hero_select(players); return 1; }
    host_hero = (hero >= 0 && hero <= 9) ? (uint32_t)hero : 0xffffffffu;
    set_screen(build_host_screen(players));
    start_serving();
    return 1;
}

/* ------------------------------------------------------------------ menu hooks */
static int hook_menu_ctor(void) { menu_base = cpu.r[ECX]; return 0; }
static const char *ev_name(uint32_t ev) { uint32_t hdr = LD32(ev + 4); return (const char *)(M + LD32(hdr + 12)); }
static int hook_menu(void) {
    if (getenv("RT_NET_DEBUG")) {
        uint32_t ev = LD32(cpu.r[ESP] + 4);
        host_log("host: menu event type %u \"%s\" (this=%08x)", LD32(ev), ev_name(ev), cpu.r[ECX]);
    }
    return 0;
}

/* ------------------------------------------------------------------ API */
void rg_server_enable(const char *u, const char *r) {
    test_mode = 1;
    rg_net_configure(u, NULL);
    snprintf(test_room, sizeof test_room, "%s", r);
}
int rg_server_enabled(void) { return test_mode; }

void rg_host_configure(int players, int hero) {
    picker_default = players < 2 ? 2 : players > 4 ? 4 : players;
    hero_default = hero < -2 || hero > 9 ? -2 : hero;
}

/* RG_PROMPT_MIN..RG_PROMPT_MAX letters and digits (the relay's rule), kept in capitals; blanks
 * around them are left out, and nothing (or only blanks) is no password. Anything else is not a
 * password: it is kept as it was given (rg_host_password gives it back, so the hosts keep it
 * where it came from), and no game is offered until another is set (start_serving). */
void rg_host_set_password(const char *pw) {
    const char *a = pw ? pw : "", *b;
    while (*a == ' ' || *a == '\t' || *a == '\r' || *a == '\n') a++;
    for (b = a + strlen(a); b > a && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\r' || b[-1] == '\n'); b--) {}
    int n = (int)(b - a), ok = n == 0 || (n >= RG_PROMPT_MIN && n <= RG_PROMPT_MAX);
    for (int i = 0; ok && i < n; i++)
        ok = (a[i] >= 'A' && a[i] <= 'Z') || (a[i] >= 'a' && a[i] <= 'z') || (a[i] >= '0' && a[i] <= '9');
    memset(host_pw, 0, sizeof host_pw);
    memset(host_pw_given, 0, sizeof host_pw_given);
    if (!ok) {
        snprintf(host_pw_given, sizeof host_pw_given, "%s", pw);
        host_log("host: the password given for hosted games is not %d to %d letters or digits: no game is "
                 "offered until another is set (PASSWORD in the host picker)", RG_PROMPT_MIN, RG_PROMPT_MAX);
        return;
    }
    for (int i = 0; i < n; i++) host_pw[i] = a[i] >= 'a' && a[i] <= 'z' ? (char)(a[i] - 32) : a[i];
}

const char *rg_host_password(void) { return host_pw_given[0] ? host_pw_given : host_pw; }

/* the picker's password prompt answered (NULL: cancelled, the password stays) */
static void picker_password(const char *pw) {
    pw_prompt = 0;
    picker_row = 0;
    if (!pw) return;
    rg_host_set_password(pw);
    host_log("host: the next game %s", host_pw[0] ? "has a password" : "has no password");
}

/* The end screen has gone and the main menu is back: the host's Battle Stats come up. From
 * rg_server_pump, and from rg_server_key for a key that comes before the next pump: keys are
 * handed over before the tick, so a press right after the end screen (one meant for it) would
 * otherwise reach the main menu and open what is selected there. */
static void stats_show_if_ready(uint32_t now) {
    if (stats_state != 1 || serving || picker || picking || match_live() || !can_host_here()) return;
    stats_state = 2;
    stats_frames = 0;
    host_log("host: battle stats shown (%u ms after the match)", now - stats_at);
    stats_at = now;
}

/* 1 = the main menu is up and nothing is being hosted: F5 and the Android HOST button work. Not
 * while the host's Battle Stats are up or about to come up (host=auto waits for them). */
int rg_host_can_start(void) {
    return !picker && !picking && !serving && !stats_state && !match_live() && can_host_here();
}

void rg_host_request(void) {
    if (stats_state && can_host_here()) close_stats("F5: hosting");
    if (picker || picking || serving || match_live()) { host_log("host: already hosting"); return; }
    if (!rg_host_can_start()) { host_log("host: hosting starts from the main menu"); return; }
    picker = picker_default;
    picker_row = 0;
    host_log("host: choosing the number of players");
}

int rg_host_state(void) {
    if (picker) return 1;
    if (picking) return 2;
    if (serving) return match_started ? 4 : 3;
    return 0;
}

int rg_host_players(void) { return picker_default; }

int rg_host_user_stopped(void) { return user_stopped; }

int rg_host_start(int players, int hero) { return !picker && host_start(players, hero, NULL); }

const char *rg_host_status(void) {
    int wanted = remote_players, n = remote_connected();
    const char *stop = test_mode ? "" : " - Back/Esc: stop";
    switch (rg_host_state()) {
    case 1: return "Host a game: number of players";
    case 2: return "Hosting: choose your hero (Back = cancel)";
    case 3:
        if (game_pw_bad) snprintf(status, sizeof status, "Hosting: the password is not %d to %d letters or digits; the game is not offered%s", RG_PROMPT_MIN, RG_PROMPT_MAX, stop);
        else if (!ws_up && no_relay) snprintf(status, sizeof status, "Cannot host: no server (no internet, and this device cannot run a LAN relay)%s", stop);
        else if (!ws_up) snprintf(status, sizeof status, "Hosting: connecting to the server...%s", stop);
        else if (starting) snprintf(status, sizeof status, "Hosting: starting the game, %d/%d players are in%s", n + 1, wanted + 1, stop);
        else if (pw_blocked) snprintf(status, sizeof status, "Hosting: this server cannot keep a password; the game is not offered%s", stop);
        else if (!served && !nseated) snprintf(status, sizeof status, "Hosting: offering the game...%s", stop);
        else if (nseated && start_sel > 0 && start_sel <= nseated) snprintf(status, sizeof status, "Hosting: OK/Enter removes %s from your game", seat_name[start_sel - 1]);
        else if (nseated >= wanted) snprintf(status, sizeof status, "Hosting: all players are in, OK/Enter starts the game");
        else if (nseated) snprintf(status, sizeof status, "Hosting: %d/%d players are in (others: Quick Match)", nseated + 1, wanted + 1);
        else snprintf(status, sizeof status, "Hosting, waiting for players %d/%d (others: Quick Match)%s", n + 1, wanted + 1, stop);
        return status;
    case 4:
        if (n < wanted) snprintf(status, sizeof status, "Hosting: match running, %d/%d players still connected", n + 1, wanted + 1);
        else snprintf(status, sizeof status, "Hosting: match running");
        return status;
    }
    return hosting && rg_host_can_start() ? "F5 = host a new game" : "";   /* F5 works only there */
}

/* Key filter in front of the engine (rg_key): F5, the picker's keys, the start panel's, and
 * Back/Esc while a hosted game waits. A key taken here is taken down and up (held[], swallow_key);
 * a release whose press went elsewhere goes on (the engine or the lobby saw it go down). */
int rg_server_key(int down, int k) {
    if (swallow_key && k == swallow_key) { if (!down) swallow_key = 0; return 1; }
    if (k >= 0 && k < 256 && !down && held[k]) { held[k] = 0; return 1; }
    if (k == AWT_F5) { if (down && !test_mode) rg_host_request(); return 1; }
    /* Back/Esc stops a game that waits for its players (the engine's host screen ignores it, but
     * kept it: it opened the in-match menu when the match began). Test mode hosts as before. */
    if (down && (k == AWT_ESCAPE || k == AWT_BACK_SPACE) && rg_host_state() == 3 && !test_mode) {
        swallow_key = k;
        stop_hosting();
        return 1;
    }
    if (down && start_panel() && start_panel_key(k)) { if (k >= 0 && k < 256) held[k] = 1; return 1; }
    /* The host's Battle Stats: OK/Enter or Back/Esc closes them (not in their first moments: a
     * second press meant for the end screen); no key reaches the main menu under them. */
    if (down && stats_state == 1) stats_show_if_ready(host_time_ms());
    if (stats_state == 2) {
        if (!down) return 0;                                        /* pressed before they came up */
        if (k >= 0 && k < 256) held[k] = 1;
        if ((k == 10 || k == 32 || k == 17 || k == AWT_ESCAPE || k == AWT_BACK_SPACE) &&
            stats_frames >= STATS_GRACE_FRAMES && host_time_ms() - stats_at >= STATS_GRACE_MS)
            close_stats("key");
        return 1;
    }
    if (!picker) return 0;
    if (!down) return 0;
    if (k >= 0 && k < 256) held[k] = 1;
    int n = picker;
    switch (k) {
    case 38: case 40: picker_row = k == 40; return 1;              /* up, down: the row */
    case 37: n--; break;                                            /* left */
    case 39: n++; break;                                            /* right */
    case '2': case '3': case '4': n = k - '0'; break;
    case 10: case 32: case 17:                                      /* enter, space, ctrl */
        if (picker_row == 1) {                                      /* the password: typed in the prompt */
            pw_prompt = 1;
            char note[64];
            snprintf(note, sizeof note, "%d TO %d LETTERS OR DIGITS - NONE: LEAVE IT EMPTY", RG_PROMPT_MIN, RG_PROMPT_MAX);
            rg_prompt_open("PASSWORD FOR YOUR GAME", note, rg_host_password(), 1, picker_password);
            return 1;                                               /* its release: held[] */
        }
        held[k] = 0;                                                /* swallow_key (repeats too) */
        picker_default = picker;
        picker = 0;
        swallow_key = k;
        host_start(picker_default, hero_default, NULL);
        return 1;
    case AWT_ESCAPE: case AWT_BACK_SPACE:                           /* cancel */
        held[k] = 0;
        picker = 0;
        user_stopped = 1;
        swallow_key = k;
        host_log("host: cancelled");
        return 1;
    default: return 1;
    }
    picker = n < 2 ? 2 : n > 4 ? 4 : n;
    return 1;
}

/* ------------------------------------------------------------------ drawing */
/* tip at cx + dir*r; clipped (the frame may be any size) */
static void triangle(uint32_t *px, int w, int h, int cx, int cy, int dir, int r, uint32_t c) {
    for (int dx = 0; dx <= r; dx++) {
        int x = cx + dir * dx;
        if (x < 0 || x >= w) continue;
        for (int dy = -(r - dx); dy <= r - dx; dy++)
            if (cy + dy >= 0 && cy + dy < h) px[(size_t)(cy + dy) * w + x] = c;
    }
}

/* the start panel: who sat down, START, and REMOVE for each of them; after START only how many
 * have arrived (the relay acts on neither START nor REMOVE any more) */
static void draw_start_panel(uint32_t *buf, int w, int h) {
    const uint32_t gold = 0xffc828, white = 0xffffff, pale = 0xc8d2ff, dim = 0x8088a8;
    int u = h / 90 < 2 ? 2 : h / 90, sc = u >= 4 ? u / 2 : 1;
    int items = starting ? 1 : 1 + nseated, rowh = 6 * u;
    int bw = w - 4 * u < 120 * u ? w - 4 * u : 120 * u, bh = 30 * u + items * rowh;
    if (bh > h - 2 * u) bh = h - 2 * u;
    int x = (w - bw) / 2, y = (h - bh) / 2, ly = y + 15 * u;
    char line[96];
    rt_draw_panel(buf, w, h, x, y, bw, bh);
    rt_draw_text_centred(buf, w, h, y + 4 * u, sc + 1, "YOUR GAME", gold);
    if (starting) {
        snprintf(line, sizeof line, "STARTING: %d OF %d PLAYERS ARE IN", remote_connected() + 1, remote_players + 1);
        rt_draw_text_centred(buf, w, h, y + 10 * u, 1, line, pale);
        rt_draw_text_centred(buf, w, h, ly + (rowh - u - 7 * sc) / 2, sc, "STARTING...", gold);
        rt_draw_text_centred(buf, w, h, y + bh - 9 * u, 1, "THE MATCH BEGINS WHEN ALL OF THEM ARE IN", pale);
        rt_draw_text_centred(buf, w, h, y + bh - 4 * u - 2, 1, test_mode ? "" : "BACK/ESC: STOP HOSTING", pale);
        return;
    }
    snprintf(line, sizeof line, "%d OF %d PLAYERS ARE IN (WITH YOU)   PASSWORD: %s", nseated + 1, remote_players + 1, game_pw);
    if (!game_pw[0] || rt_text_width(line, 1) > bw - 4 * u)
        snprintf(line, sizeof line, "%d OF %d PLAYERS ARE IN (WITH YOU)", nseated + 1, remote_players + 1);
    rt_draw_text_centred(buf, w, h, y + 10 * u, 1, line, pale);
    int full = nseated >= remote_players;
    for (int i = 0; i < items; i++) {
        int ry = ly + i * rowh, ty = ry + (rowh - u - 7 * sc) / 2;
        if (i == start_sel) rt_fill_rect(buf, w, h, x + 3 * u, ry, x + bw - 3 * u, ry + rowh - u, 0x34468a);
        if (i == 0) {
            if (full) snprintf(line, sizeof line, "START THE GAME");
            else snprintf(line, sizeof line, "START: WAITING FOR %d MORE", remote_players - nseated);
            rt_draw_text_centred(buf, w, h, ty, sc, line, full ? gold : dim);
        } else {
            rt_draw_text(buf, w, h, x + 6 * u, ty, sc, seat_name[i - 1], white);
            rt_draw_text(buf, w, h, x + bw - 6 * u - rt_text_width("REMOVE", sc), ty, sc, "REMOVE", pale);
        }
    }
    rt_draw_text_centred(buf, w, h, y + bh - 9 * u, 1, "PLAYERS YOU DO NOT KNOW: REMOVE THEM, OTHERS GET THE SEAT", pale);
    rt_draw_text_centred(buf, w, h, y + bh - 4 * u - 2, 1, "UP/DOWN: CHOOSE   OK/ENTER: DO IT   BACK/ESC: STOP HOSTING", pale);
}

/* the host's Battle Stats (take_battle_stats), laid out as the engine's screen is on a joiner at
 * 360 rows: a 240 px grey title bar at y 10-34, a 210 px dark column from y 40 down, the lines
 * 19 px apart from y 50 (label left, value right, 9 px in from the column's sides), a spacer
 * before the players, and the "Next" soft key at the bottom left. The main menu behind is dimmed;
 * the font has capitals only. Any frame size: u = h/90. */
static void draw_battle_stats(uint32_t *buf, int w, int h) {
    const uint32_t white = 0xffffff, pale = 0xc8d2ff, bar = 0x2a2a2a, edge = 0x6a6a6a;
    int u = h / 90 < 2 ? 2 : h / 90, sc = u >= 4 ? u / 2 : 1;      /* 4 and 2 at 360 rows */
    int tw = 60 * u > w ? w : 60 * u, cw = 105 * u / 2 > w - 2 * u ? w - 2 * u : 105 * u / 2;
    int tx = (w - tw) / 2, ty = 5 * u / 2, th = 6 * u, cx = (w - cw) / 2, top = 10 * u;
    int rh = 19 * u / 4, lx = cx + 2 * u + 1, rx = cx + cw - 2 * u - 1, y = top + 5 * u / 2;
    char v[24], name[40];
    rt_shade_rect(buf, w, h, 0, 0, w, h, 150);
    rt_fill_rect(buf, w, h, tx, ty, tx + tw, ty + th, edge);
    rt_fill_rect(buf, w, h, tx + 1, ty + 1, tx + tw - 1, ty + th - 1, bar);
    rt_draw_text_centred(buf, w, h, ty + (th - 7 * sc) / 2, sc, "BATTLE STATS", white);
    rt_shade_rect(buf, w, h, cx + 1, top + 1, cx + cw - 1, h, 110);
    rt_fill_rect(buf, w, h, cx, top, cx + cw, top + 1, edge);
    rt_fill_rect(buf, w, h, cx, top, cx + 1, h, edge);
    rt_fill_rect(buf, w, h, cx + cw - 1, top, cx + cw, h, edge);
    snprintf(v, sizeof v, "%u:%02u", stats_secs / 60, stats_secs % 60);
    rt_draw_text(buf, w, h, lx, y, sc, "TIME PLAYED", white);
    rt_draw_text(buf, w, h, rx - rt_text_width(v, sc), y, sc, v, white);
    y += rh;
    snprintf(v, sizeof v, "%d", stats_turns);
    rt_draw_text(buf, w, h, lx, y, sc, "TURNS PLAYED", white);
    rt_draw_text(buf, w, h, rx - rt_text_width(v, sc), y, sc, v, white);
    y += rh + 15 * u / 4;                                           /* the engine's spacer line */
    for (int i = 0; i < stats_rows && y + 7 * sc <= h - 8 * u; i++, y += rh) {
        const char *res = stats_row[i].result;
        int rw = rt_text_width(res, sc);
        snprintf(name, sizeof name, "%s", stats_row[i].name);
        rt_text_fit(name, sc, rx - lx - rw - 6 * sc);
        rt_draw_text(buf, w, h, lx, y, sc, name, white);
        rt_draw_text(buf, w, h, rx - rw, y, sc, res, white);
    }
    rt_draw_text_centred(buf, w, h, h - 4 * u - 2, 1, "OK/ENTER OR BACK/ESC: CLOSE", pale);
    int kw = 24 * u > w / 3 ? w / 3 : 24 * u, kh = 6 * u;           /* the soft key, as "Next" */
    rt_fill_rect(buf, w, h, 0, h - kh, kw, h, edge);
    rt_fill_rect(buf, w, h, 0, h - kh + 1, kw - 1, h, bar);
    rt_draw_text(buf, w, h, (kw - rt_text_width("NEXT", sc)) / 2, h - kh + (kh - 7 * sc) / 2, sc, "NEXT", white);
}

const uint32_t *rg_server_compose(const uint32_t *fb, int w, int h) {
    int st = rg_host_state(), stats = st == 0 && stats_state == 2;
    if (stats) {
        /* The grace and the time-out count from the first frame. The grace also counts frames,
         * for a slow device: a key pressed while one step takes long is handed over only after
         * that step, late, though it was meant for the end screen. */
        if (!stats_frames) stats_at = host_time_ms();
        if (stats_frames < STATS_GRACE_FRAMES) stats_frames++;
    }
    if (st != 1 && st != 3 && !stats) return fb;
    static uint32_t *buf;
    static size_t cap;
    size_t n = (size_t)w * h;
    if (cap < n) { free(buf); buf = (uint32_t *)malloc(n * 4); cap = buf ? n : 0; }
    if (!buf) return fb;
    memcpy(buf, fb, n * 4);
    if (stats) {
        draw_battle_stats(buf, w, h);
        return buf;
    }
    const uint32_t gold = 0xffc828, white = 0xffffff, pale = 0xc8d2ff;
    if (st == 3 && start_panel()) {
        draw_start_panel(buf, w, h);
        return buf;
    }
    if (st == 3) {
        /* nobody sat down yet: the engine's LAN host screen draws nothing of its own, so the frame
         * is whatever it last drew (the main menu, a piece of an empty arena). Cover it with the
         * start panel's box; the status line stays at the top. The frame behind it is dimmed:
         * it is a leftover, not the game. */
        rt_shade_rect(buf, w, h, 0, 0, w, h, 140);
        int u = h / 90 < 2 ? 2 : h / 90, sc = u >= 4 ? u / 2 : 1;
        int bw = w - 4 * u < 120 * u ? w - 4 * u : 120 * u, bh = 34 * u;
        if (bh > h - 2 * u) bh = h - 2 * u;
        int x = (w - bw) / 2, y = (h - bh) / 2;
        char line[96];
        rt_draw_panel(buf, w, h, x, y, bw, bh);
        rt_draw_text_centred(buf, w, h, y + 4 * u, sc + 1, "YOUR GAME", gold);
        if (game_pw_bad) snprintf(line, sizeof line, "THE PASSWORD IS NOT VALID");
        else if (!ws_up && no_relay) snprintf(line, sizeof line, "CANNOT HOST: NO SERVER");
        else if (!ws_up) snprintf(line, sizeof line, "CONNECTING TO THE SERVER...");
        else if (pw_blocked) snprintf(line, sizeof line, "THE SERVER CANNOT KEEP A PASSWORD");
        else if (!served) snprintf(line, sizeof line, "OFFERING THE GAME...");
        else snprintf(line, sizeof line, "WAITING FOR PLAYERS: %d OF %d", remote_connected() + 1, remote_players + 1);
        rt_text_fit(line, sc, bw - 4 * u);
        rt_draw_text_centred(buf, w, h, y + 14 * u, sc, line, white);
        if (game_pw_bad) {
            char fix[2][64];
            snprintf(fix[0], sizeof fix[0], "BACK/ESC, THEN PASSWORD: %d TO %d LETTERS OR DIGITS", RG_PROMPT_MIN, RG_PROMPT_MAX);
            snprintf(fix[1], sizeof fix[1], "PASSWORD: %d TO %d LETTERS OR DIGITS", RG_PROMPT_MIN, RG_PROMPT_MAX);
            rt_draw_text_centred(buf, w, h, y + 21 * u, 1, rt_text_width(fix[0], 1) <= bw - 4 * u ? fix[0] : fix[1], 0xff7860);
        } else if (pw_blocked) {
            static const char *const again[] = {"BACK/ESC, THEN HOST AGAIN WITHOUT A PASSWORD", "HOST AGAIN WITHOUT A PASSWORD"};
            rt_draw_text_centred(buf, w, h, y + 21 * u, 1, rt_text_width(again[0], 1) <= bw - 4 * u ? again[0] : again[1], 0xff7860);
        } else if (game_pw[0]) {
            snprintf(line, sizeof line, "PASSWORD: %s", game_pw);
            rt_draw_text_centred(buf, w, h, y + 21 * u, 1, line, gold);
        }
        rt_draw_text_centred(buf, w, h, y + bh - 9 * u, 1, "THE OTHERS CHOOSE QUICK MATCH, THEN YOUR GAME", pale);
        rt_draw_text_centred(buf, w, h, y + bh - 4 * u - 2, 1, test_mode ? "" : "BACK/ESC: STOP HOSTING", pale);
        const char *s = rg_host_status();                           /* status line at the top */
        rt_shade_rect(buf, w, h, 0, 0, w, 11, 80);
        rt_draw_text_centred(buf, w, h, 2, 1, s, white);
        return buf;
    }
    int u = h / 90 < 2 ? 2 : h / 90;                                /* 4 px at 360 rows */
    int bw = w - 4 * u < 110 * u ? w - 4 * u : 110 * u, bh = 70 * u;
    if (bh > h - 2 * u) bh = h - 2 * u;
    int x = (w - bw) / 2, y = (h - bh) / 2;
    rt_draw_panel(buf, w, h, x, y, bw, bh);
    int sc = u >= 4 ? u / 2 : 1;                                    /* 2 at 360 rows */
    rt_draw_text_centred(buf, w, h, y + 4 * u, sc + 1, "HOST A GAME", gold);
    rt_draw_text_centred(buf, w, h, y + 12 * u, sc, "NUMBER OF PLAYERS", white);
    char d[2] = {(char)('0' + picker), 0};
    int big = 3 * sc + 1, cy = y + 26 * u;
    rt_draw_text_centred(buf, w, h, cy - 7 * big / 2, big, d, white);
    const uint32_t dim = 0x8088a8;
    if (picker > 2) triangle(buf, w, h, w / 2 - 14 * u, cy, -1, 3 * u, picker_row ? dim : gold);
    if (picker < 4) triangle(buf, w, h, w / 2 + 14 * u, cy, 1, 3 * u, picker_row ? dim : gold);
    char line[80];
    snprintf(line, sizeof line, "YOU + %d OTHER PLAYER%s", picker - 1, picker == 2 ? "" : "S");
    rt_draw_text_centred(buf, w, h, y + 37 * u, sc, line, pale);
    /* the PASSWORD row (Down): OK types it in the prompt (prompt.c) */
    int py = y + 44 * u;
    if (picker_row) rt_fill_rect(buf, w, h, x + 3 * u, py, x + bw - 3 * u, py + 6 * u - u, 0x34468a);
    snprintf(line, sizeof line, "PASSWORD: %s", host_pw_given[0] ? "NOT VALID" : host_pw[0] ? host_pw : "NONE");
    rt_draw_text_centred(buf, w, h, py + (5 * u - 7 * sc) / 2, sc, line, host_pw_given[0] ? 0xff7860 : host_pw[0] ? gold : picker_row ? white : dim);
    rt_draw_text_centred(buf, w, h, y + 53 * u, 1, "THE OTHERS CHOOSE QUICK MATCH, THEN YOUR GAME", pale);
    if (picker_row) {
        rt_draw_text_centred(buf, w, h, y + 59 * u, 1, "OK/ENTER: TYPE THE PASSWORD   UP: NUMBER OF PLAYERS", pale);
        rt_draw_text_centred(buf, w, h, y + 64 * u, 1, "BACK/ESC: CANCEL", pale);
    } else {
        rt_draw_text_centred(buf, w, h, y + 59 * u, 1, "LEFT/RIGHT: CHANGE   DOWN: PASSWORD", pale);
        rt_draw_text_centred(buf, w, h, y + 64 * u, 1, "OK/ENTER: CONTINUE   BACK/ESC: CANCEL", pale);
    }
    return buf;
}

/* ------------------------------------------------------------------ glue */
void rg_server_init(void) {
    rt_hook_add(0x1008fa80, hook_menu);
    rt_hook_add(0x1008f500, hook_menu_ctor);
    /* engine fixes, every instance */
    rt_hook_add(0x100b2c66, hook_place_tile);
    rt_hook_add(0x10094eac, hook_member_clear);
    rt_hook_add(0x100ed448, hook_time_played);
    if (LD32(0x10188d70) == 0x100e16a0) ST32(0x10188d70, rt_stub_register("client.join", client_join, 0));
    else host_log("host: engine differs; going back into a match is not safe");
    /* hosting */
    rt_hook_add(0x100ca9d9, hook_host_hero);
    rt_hook_add(0x100caa30, hook_host_name);
    rt_hook_add(0x10023f40, hook_key_alloc);
    if (LD32(0x101779c4) == 0x1000e150) ST32(0x101779c4, rt_stub_register("server.command", ctrl_command, 0));
    else { rejoin_off = 1; host_log("host: engine differs; players who lose the connection are not held"); }
    uint32_t lvt = make_vtable("listener", 32);
    ST32(lvt + 0x00, rt_stub_register("listener.dtor", any_dtor, 0));
    ST32(lvt + 0x4c, rt_stub_register("listener.accept", l_accept, 0));
    ST32(lvt + 0x5c, rt_stub_register("listener.close", l_close, 0));
    listener_obj = rt_heap_alloc(0x20);
    memset(M + listener_obj, 0, 0x20);
    ST32(listener_obj, lvt);
    conn_vt = make_vtable("conn", 40);
    ST32(conn_vt + 0x00, rt_stub_register("conn.dtor", c_dtor, 0));
    addr_vt = make_vtable("addr", 24);
    ST32(addr_vt + 0x14, rt_stub_register("addr.nop", addr_nop, 0));
    ST32(conn_vt + 0x14, rt_stub_register("conn.address", c_address, 0));
    ST32(conn_vt + 0x18, rt_stub_register("conn.state", c_state, 0));
    ST32(conn_vt + 0x2c, rt_stub_register("conn.alive", c_alive, 0));
    ST32(conn_vt + 0x5c, rt_stub_register("conn.close", c_close, 0));
    ST32(conn_vt + 0x68, rt_stub_register("conn.send", c_send, 0));
    ST32(conn_vt + 0x7c, rt_stub_register("conn.recv", c_recv, 0));
    if (LD32(0x10188b68) == 0x100df500) ST32(0x10188b68, rt_stub_register("acceptor.setController", acc_set_controller, 0));
    else host_log("host: acceptor vtable differs; hosting will not work");
    end_stats = 0;                       /* a new engine: a new guest heap */
    stats_state = 0;
    if (LD32(0x10187ab8) == 0x100ca8d0) ST32(0x10187ab8, rt_stub_register("lanHostScreen.update", host_screen_update, 0));
    else host_log("host: LAN host screen differs; the host gets no end screen");
    hs_vt = rt_heap_alloc(13 * 4);
    memcpy(M + hs_vt, M + 0x101888e0, 13 * 4);
    ST32(hs_vt + 11 * 4, rt_stub_register("hostHeroSelect.onSelect", hs_on_select, 0));
    ST32(hs_vt + 12 * 4, rt_stub_register("hostHeroSelect.onBack", hs_on_back, 0));
    if (test_mode) host_log("host: test mode, relay %s room %s", net_server_url(), test_room);
}

void rg_server_pump(void) {
    uint32_t now = host_time_ms();
    static int frames, hosted;
    if (test_mode && !hosted && menu_base && ++frames > HOST_AFTER_FRAMES) {
        hosted = 1;
        host_start(test_players, -1, test_room);
    }
    /* The picker belongs to the main menu: it closes when something else comes up (the intro, a
     * dialog of the engine, an invitation), and its keys go to that again. */
    if (picker && !can_host_here()) {
        picker = 0;
        if (pw_prompt) rg_prompt_close();
        pw_prompt = 0;
        host_log("host: the main menu went away; host picker closed");
    }
    /* The host's Battle Stats (take_battle_stats) come up once the main menu is back after the
     * end screen, and go with OK/Back (rg_server_key), after STATS_MS, or with the main menu. */
    if (stats_state == 1 && now - stats_at > STATS_WAIT_MS) close_stats("the main menu did not come back");
    else if (stats_state == 1) stats_show_if_ready(now);
    else if (stats_state == 2 && (serving || picker || picking || !can_host_here())) close_stats("the main menu went away");
    else if (stats_state == 2 && now - stats_at > STATS_MS) close_stats("time");
    /* A hero select that is no longer on top for a while (the engine replaced it) did not end
     * through onSelect/onBack: hosting would stay blocked. */
    if (picking && screens) {
        if (current_screen() == hs_obj) hs_seen = now;
        else if (now - hs_seen > 5000) {
            picking = 0;
            host_log("host: the hero select went away; hosting cancelled");
        }
    }
    /* The main menu replays the intro after ~35 s without input, and the picker keeps the keys
     * from the engine: tap Right (does nothing in the main menu) when it opens and every 10 s. */
    static uint32_t last_nudge;
    static int nudged_picker;
    if (picker && (!nudged_picker || now - last_nudge > 10000)) {
        nudged_picker = 1;
        last_nudge = now;
        rg_engine_key(1, 39);
        rg_engine_key(0, 39);
    }
    if (!picker) nudged_picker = 0;
#ifdef RT_NO_THREADS
    link_step();                         /* also after hosting ended: the closed link is let go */
#endif
    if (!hosting) return;
    static uint32_t retry, last_ping;
    if (!ws_up && !connecting && !ws && (now - retry > 2000 || !retry)) {
        retry = now ? now : 1;
        connecting = 1;
#ifdef RT_NO_THREADS
        link_start();
#else
        pthread_t t;
        if (pthread_create(&t, NULL, link_thread, NULL) == 0) pthread_detach(t);
        else connecting = 0, no_relay = 1;   /* threads cannot be started */
#endif
    }
    if (ws_up && now - last_ping > 15000) { last_ping = now; ws_send(1, "{\"t\":\"ping\"}", 12); }
    if (reserve_at && (int32_t)(now - reserve_at) >= 0) {
        reserve_at = 0;
        if (serving && ws_up) try_serve();
    }
    /* Back/Esc before the host screen was up, and it never came (the main menu went away): the
     * relay is told here; should the screen still come, it leaves at once (acc_set_controller) */
    if (stopping && serving && !host_acc && now - stop_since > 3000) {
        host_log("host: the host screen did not come up; the game is no longer offered");
        end_serving();
    }
    track_seats();
    if (serving && !match_started && remote_players > 0 && remote_connected() >= remote_players) {
        match_started = 1;
        starting = 0;
    }
    ev *e;
    while ((e = pop_ev())) {
        sess_t *s = by_pid(e->pid);
        if (e->kind == EV_JOIN) {
            /* the same relay pid in a new game, or (a relay that restarted) of someone new while the
             * player who had it is away */
            if (s && (s->closed || s->away)) s = NULL;
            if (!s) {
                if (nsess < MAX_SESS) s = &sess[nsess++];
                else host_log("host: no player slot left");
                if (s) {
                    memset(s, 0, sizeof *s);
                    s->used = 1;
                    s->pid = e->pid;
                    if (e->len > 0) snprintf(s->name, sizeof s->name, "%.*s", e->len, (const char *)e->data);
                    int nl = 0;                         /* then the seat's seal, if any */
                    while (nl < e->len && e->data[nl]) nl++;
                    if (nl + 1 < e->len) snprintf(s->seal, sizeof s->seal, "%.*s", e->len - nl - 1, (const char *)e->data + nl + 1);
                    host_log("host: player %d (%s) joined", e->pid, s->name);
                }
            }
            free(e);
        } else if (e->kind == EV_LEAVE || e->kind == EV_LOST) {
            if (s && s->away) {
                /* held already (their link or ours dropped): the relay may tell of that
                 * connection's end only now; the seat stays held */
            } else if (s && e->kind == EV_LOST && serving && !rejoin_off && s->key > 0 && !s->closed) {
                s->away = 1;            /* the seat is held: see track_seats */
                s->away_since = host_time_ms();
                free_queue(s);
                host_log("host: player %d (%s) lost the connection; seat %d held", e->pid, s->name, s->slot);
            } else if (s) {
                s->closed = 1;
                host_log("host: player %d left", e->pid);
            }
            free(e);
        } else if (e->kind == EV_DATA && s && !s->away) {      /* an away player is not in the game */
            e->next = NULL;
            if (s->in_tail) s->in_tail->next = e; else s->in_head = e;
            s->in_tail = e;
        } else if (e->kind == EV_SEATS) {
            if (serving && !match_started) seats_update((const char *)e->data);
            free(e);
        } else if (e->kind == EV_UP) {
            relay_locks = relay_resume = -1;                /* until its welcome */
            if (serving && !serve_sent) try_serve();        /* the same room and key: it is ours again */
            free(e);
        } else if (e->kind == EV_WELCOME) {
            relay_locks = e->pid & 1;
            relay_resume = e->pid >> 1 & 1;
            if (serving && !serve_sent) try_serve();        /* a game with a password waited for it */
            free(e);
        } else if (e->kind == EV_SERVING) {
            if (serving && !strcmp((const char *)e->data, room)) served = 1;
            free(e);
        } else if (e->kind == EV_TAKEN) {
            /* Another connection serves that room: someone else's game with the same name (a
             * waiting game takes a new number), or our own older link that the relay has not
             * seen end (a relay without keys; the room is tried again until that link is gone). */
            if (serving && !strcmp((const char *)e->data, room)) {
                if (!match_started && !test_mode) {
                    pick_room_name();
                    host_log("host: that room name is taken; the game is offered as %s", room);
                    reserve_at = (now + 500) | 1;
                } else {
                    host_log("host: room %s is still held by an older connection; trying again", room);
                    reserve_at = (now + 5000) | 1;
                }
            }
            free(e);
        } else if (e->kind == EV_CLOSED) {
            host_log("host: relay connection lost");
            seats_clear();
            serve_sent = served = 0;
            reserve_at = 0;
            relay_locks = relay_resume = -1;                /* the next relay says again (its welcome) */
            pw_blocked = 0;
            pthread_mutex_lock(&send_lock);
            rt_link *l = ws;
            ws = NULL;
            pthread_mutex_unlock(&send_lock);
            if (l) { link_close(l); link_release(l); }
            /* While the match runs, its players' links went with ours: their seats are held, as
             * for a player who dropped (the engine is not told), and they come back through Quick
             * Match once we serve the room again (the relay sends them away on that). Before it
             * runs they are let go (seats come again from the relay). */
            int kept = 0;
            for (int i = 0; i < nsess; i++) {
                sess_t *o = &sess[i];
                if (!o->used || o->closed) continue;
                if (serving && match_started && !rejoin_off && o->key > 0) {
                    if (!o->away) { o->away = 1; o->away_since = now; free_queue(o); kept++; }
                } else o->closed = 1;
            }
            if (kept) host_log("host: %d player(s) keep their seats until they are back", kept);
            free(e);
        } else {
            if (e->kind == EV_DATA) {          /* an away player's packets are expected: counted */
                static unsigned dropped;
                if (dropped++ % 100 == 0)
                    host_log("host: %d bytes from relay session %d dropped (%s; %u so far)", e->len, e->pid,
                             s ? "player away" : "no such player", dropped);
            }
            free(e);
        }
    }
}
