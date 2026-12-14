/* Connections to a relay (server/, docs/MULTIPLAYER.md) for the online client (net.c) and the
 * host (server.c): WebSocket client links, and which relay to use (server=auto|online|lan|URL,
 * LAN discovery on UDP 8787). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define RELAY_PORT 8787

typedef struct rt_link rt_link;

/* Connects and upgrades to a WebSocket. NULL on failure (logged as "<who>: ..."). The link has
 * one reference, the caller's (and its writer thread one of its own until it is closed). */
rt_link *link_open(const char *url, const char *who);
void link_ref(rt_link *l);
void link_release(rt_link *l);   /* frees the link with its last reference */
/* Queues one frame (masked, as from a client) and returns at once (link.c: the link's writer
 * thread sends it; the browser: the page's WebSocket); any thread, in order. 0 once the link is
 * closed or broken. A frame that fails later (in link.c also 15 s without progress, or 2 MB
 * waiting) ends the link: its link_read returns 0. */
int link_send(rt_link *l, int opcode, const void *data, size_t len);
/* The next text (1) or binary (2) frame into buf (a NUL is added after it: cap must leave room);
 * pings are answered and pongs skipped. 0 when the connection ended (or a frame was too big). */
int link_read(rt_link *l, uint8_t *buf, size_t cap, size_t *len);
/* Queues a close frame after what is queued; the writer then shuts the connection down (a waiting
 * link_read returns 0). Does not wait: a frame that must reach the relay before the process exits
 * would have to wait for that (no caller needs it). Every link from link_open is closed before
 * its last release (its writer runs until then). */
void link_close(rt_link *l);
/* 1 when a wss:// address fell back to plain ws:// (link.c: port 80, when TLS fails): what goes
 * over the link can be read on the way, and anyone on the path can cause the fallback (by
 * blocking 443), so net.c sends no resume token over it. The browser never falls back. */
int link_fell_back(rt_link *l);

/* The browser build has one thread (RT_NO_THREADS): its links (the page's WebSocket,
 * native/web/src/link.rs) never block. link_open returns at once and connects in the background;
 * net.c and server.c step their work on the game thread and poll. */
#if defined(__wasm__) && !defined(RT_NO_THREADS)
#define RT_NO_THREADS
#endif
#ifdef RT_NO_THREADS
int link_state(rt_link *l);   /* 0 connecting, 1 open, -1 closed or failed */
/* link_read that does not wait: 1 or 2 a frame, 0 nothing yet, -1 the connection ended */
int link_poll(rt_link *l, uint8_t *buf, size_t cap, size_t *len);
#endif

/* The relay to join through for a server setting: "online" (or empty) the public server, "auto" a
 * game hosted on the LAN if one answers within 2.5 s else the public server, "lan" only the LAN
 * (20 s), anything else is the address itself. Blocks; NULL if nothing was found. */
const char *relay_for_joining(const char *setting, char *buf, size_t n);
/* The relay a hosted game is offered on: "online" the public server, "auto" the public server if
 * it answers else this device's own LAN relay, "lan" the own relay. NULL if none can be used. */
const char *relay_for_hosting(const char *setting, const char *nick, char *buf, size_t n);
/* Whether a relay answers GET /status at url (1 s). */
int relay_reachable(const char *url);

/* Starts a LAN relay on this device (the desktop game runs one in-process) and returns its
 * address, or NULL; set by the platform host, NULL where there is none (Android). */
typedef const char *(*relay_starter)(const char *nick);
void rg_set_relay_starter(relay_starter fn);
