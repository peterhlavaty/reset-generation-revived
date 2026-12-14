/* Drives the recompiled engine through its JNI entry points, the way the Java wrapper
 * (rg.ResetGeneration) did, and answers the engine's calls back into "Java". */
#include "engine.h"
#include "host.h"
#include "net.h"
#include "server.h"
#include "lobby.h"
#include "prompt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>

static int W, H;
static uint32_t env, engine_obj, listener_obj, sound_obj, snap_obj, snap_listener_obj;
static uint32_t fb, sndbuf, sndbuf_h, netbuf, netbuf_h;
static uint32_t x_tick, x_key_down, x_key_up, x_key_typed, x_sound, x_wait, x_volume;
static uint32_t typed_ms;      /* when the last press reached the engine; 0: it did not */
static int typed_key;          /* that press's key code */
static uint16_t key_chr[256];  /* the character each held key typed: its release carries it, as AWT's did */
#define SNDBUF_SIZE 4096
#define NETBUF_SIZE 2048

static uint32_t call(uint32_t fn, int n, ...) {
    uint32_t a[16];
    __builtin_va_list ap;
    __builtin_va_start(ap, n);
    for (int i = 0; i < n; i++) a[i] = __builtin_va_arg(ap, uint32_t);
    __builtin_va_end(ap);
    return rt_guest_call(fn, n, a);
}

void rg_use_virtual_clock(int on) { rt_set_virtual_time(on); }
void rg_advance_ms(uint32_t ms) { rt_advance_time(ms); }

static int cmp_str(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

/* The tutorial forces the first block onto a target (FUN_100d4c00), but the placement tool starts at the
 * pointer position, where the piece's ghost sits over existing blocks and cannot be seen (the ghost
 * layer is drawn under the blocks). When a forced target is set, start the cursor a few cells to the
 * left of it, on free ground: visible, and the player still has to move and rotate it. */
static int hook_tile_tool(void) {
    uint32_t tool = cpu.r[ECX], target = LD32(tool + 0x18), cursor = LD32(tool + 0x28);
    if (!target || !cursor || !M[target + 0xad]) return 0;
    ST32(cursor + 0x24, LD32(target + 0x98) - 3);
    ST32(cursor + 0x28, LD32(target + 0x9c));
    return 0;
}

/* Debug aid (RG_DEBUG_WINLOSE=<frame>): after that tick, open the engine's built-in WIN_LOSE_TEST screen
 * (the debug menu entry FUN_100c7c70 that previews the end-of-match win/lose scenes; the shipped main
 * menu does not link it) so those screens can be screenshotted without playing a match to the end. */
static uint32_t dbg_menu;
static int hook_dbg_menu_ctor(void) { dbg_menu = cpu.r[ECX]; return 0; }
static void debug_winlose(void) {
    static int frames, done;
    const char *e = getenv("RG_DEBUG_WINLOSE");
    if (!e || done || !dbg_menu || ++frames < atoi(e)) return;
    done = 1;
    uint32_t scr = rt_heap_alloc(0x20), a[1] = {LD32(dbg_menu + 0x10)}, a3[1] = {scr};
    memset(M + scr, 0, 0x20);
    rt_guest_thiscall(0x100c7c70, scr, 1, a);
    rt_guest_thiscall(LD32(LD32(dbg_menu) + 0x14), dbg_menu, 1, a3);
}

int rg_init(const char *dll_path, const char *game_dir, int width, int height, const char *lang) {
    static rt_image img;
    W = width;
    H = height;
    static char absdir[1024];
#ifdef _WIN32
    if (!_fullpath(absdir, game_dir, sizeof absdir)) snprintf(absdir, sizeof absdir, "%s", game_dir);
#else
    if (!realpath(game_dir, absdir)) snprintf(absdir, sizeof absdir, "%s", game_dir);
#endif
    game_dir = absdir;
    rt_mem_init();
    rt_dispatch_init();
    if (!rt_load_image(&img, dll_path, game_dir)) return 0;
    rt_jni_init();
    rt_hook_add(0x100d5350, hook_tile_tool);
    if (!rg_server_enabled()) rt_hook_add(0x1008f500, hook_dbg_menu_ctor);
    rg_server_init();
    env = rt_jni_env();
    engine_obj = rt_jni_new_object("rg/natives/NativeGameEngine");
    listener_obj = rt_jni_new_object("rg/natives/NativeInputEventListener");
    sound_obj = rt_jni_new_object("rg/natives/NativeSoundOutputDevice");
    snap_obj = rt_jni_new_object("com/redlynx/mt/snapmobile/NativeSNAPMobileInterface");
    snap_listener_obj = rt_jni_new_object("com/redlynx/mt/snapmobile/NativeSNAPMobileEventListener");

    host_log("rg: DllMain");
    call(img.entry, 3, img.base, 1, 0);
    char home[1024];
#ifdef _WIN32
    if (!_fullpath(home, game_dir, sizeof home)) snprintf(home, sizeof home, "%s", game_dir);
#else
    if (!realpath(game_dir, home)) snprintf(home, sizeof home, "%s", game_dir);
#endif
    for (char *c = home; *c; c++) if (*c == '\\') *c = '/';
    call(rt_export("NativeGameEngine_setHomeDirectory"), 3, env, engine_obj, rt_jni_new_string(home));

    fb = rt_heap_alloc((uint32_t)(W * (H + 1) * 4));
    memset(M + fb, 0, (size_t)W * (H + 1) * 4);
    uint32_t fbh = rt_jni_new_direct_buffer(fb, (uint32_t)(W * (H + 1) * 4));
    host_log("rg: init %dx%d", W, H);
    call(rt_export("NativeGameEngine_init@"), 11, env, engine_obj, fbh, rt_jni_new_string(lang ? lang : "en"),
         0, W, H, rt_jni_new_string(""), 0, 0, 0);

    netbuf = rt_heap_alloc(NETBUF_SIZE);
    memset(M + netbuf, 0, NETBUF_SIZE);
    netbuf_h = rt_jni_new_direct_buffer(netbuf, NETBUF_SIZE);
    call(rt_export("NativeSNAPMobileInterface_initNative"), 5, env, snap_obj, netbuf_h, NETBUF_SIZE, 876);
    net_attach(M + netbuf, NETBUF_SIZE);

    /* data packages, in name order like the Java wrapper's directory listing */
    DIR *d = opendir(game_dir);
    char *names[64];
    int n = 0;
    struct dirent *e;
    while (d && (e = readdir(d)) && n < 64) {
        size_t l = strlen(e->d_name);
        if (l > 4 && !strcmp(e->d_name + l - 4, ".pak")) names[n++] = strdup(e->d_name);
    }
    if (d) closedir(d);
    qsort(names, (size_t)n, sizeof names[0], cmp_str);
    for (int i = 0; i < n; i++) {
        call(rt_export("NativeGameEngine_notifyDataPackageReady"), 3, env, engine_obj, rt_jni_new_string(names[i]));
        free(names[i]);
    }
    host_log("rg: %d data packages", n);

    sndbuf = rt_heap_alloc(SNDBUF_SIZE);
    sndbuf_h = rt_jni_new_direct_buffer(sndbuf, SNDBUF_SIZE);
    x_tick = rt_export("NativeGameEngine_tick");
    x_key_down = rt_export("NativeInputEventListener_onKeyPressed@");
    x_key_up = rt_export("NativeInputEventListener_onKeyReleased@");
    x_key_typed = rt_export("NativeInputEventListener_onKeyTyped@");
    x_sound = rt_export("NativeSoundOutputDevice_onSoundBufferEmpty");
    x_wait = rt_export("NativeGameEngine_isInWaitScreen");
    x_volume = rt_export("NativeGameEngine_setVolume");
    return 1;
}

/* Like the Java host's CLEAR_EACH_FRAME: above 240x320 the art does not cover the screen, so
 * pixels the engine does not redraw would stay on screen as trails. A tick that draws nothing
 * (the engine is ahead of its frame schedule) keeps the previous frame instead of showing black. */
int rg_tick(void) {
    static uint32_t *prev;
    size_t n = (size_t)W * (H + 1);
    if (!prev) prev = malloc(n * 4);
    uint32_t *px = (uint32_t *)(M + fb);
    net_dispatch_events();
    rg_server_pump();
    debug_winlose();
    if (prev) { memcpy(prev, px, n * 4); memset(px, 0, n * 4); }
    int r = (int)(call(x_tick, 2, env, engine_obj) & 0xff);
    if (prev) {
        size_t i = 0;
        while (i < n && px[i] == 0) i++;
        if (i == n) memcpy(px, prev, n * 4);
    }
    return r;
}

const uint32_t *rg_pixels(void) {
    const uint32_t *px = rg_lobby_compose(rg_server_compose((const uint32_t *)(M + fb), W, H), W, H);
    return rg_prompt_compose(px, W, H);
}

/* Same arguments the Java host passed (java.awt.event.KeyEvent): Ctrl is KEY_LOCATION_LEFT (2),
 * other keys STANDARD (1); the key char is the character for Enter/Esc, CHAR_UNDEFINED otherwise.
 * A password prompt (prompt.c) takes every key while it is open. */
void rg_key(int down, int keycode) {
    if (!rg_prompt_key(down, keycode) && !rg_server_key(down, keycode) && !rg_lobby_key(down, keycode))
        rg_engine_key(down, keycode);
    else if (down) typed_ms = 0;
}

void rg_engine_key(int down, int keycode) {
    /* The engine reads a key event's time only to join a typed character to its press: 0x10001c60
     * takes the first queued press of that time, whatever character it already has (0x10001730
     * drops the time). Keys handed over in one frame shared a millisecond and the second
     * character replaced the first, so every key event gets a time of its own. */
    static uint32_t last_t;
    uint32_t t = rt_now_ms();
    if ((int32_t)(t - last_t) <= 0) t = last_t + 1;
    last_t = t;
    uint32_t chr = (keycode == 10 || keycode == 27 || keycode == 32) ? (uint32_t)keycode : 0xffffu;
    uint32_t loc = keycode == 17 ? 2 : 1;
    if (keycode >= 0 && keycode < 256) {
        if (down) {
            key_chr[keycode] = 0;
            typed_ms = t;
            typed_key = keycode;
        }
        else if (key_chr[keycode]) { chr = key_chr[keycode]; key_chr[keycode] = 0; }
    }
    call(down ? x_key_down : x_key_up, 6, env, listener_obj, t, (uint32_t)keycode, chr, loc);
}

/* ------------------------------------------------------------------ the game's own text fields */
/* (engine.h) What is typed goes to the open field instead of the engine: the press it came with
 * went to the field's owner (rg_key asks it first), so the engine has no press to join it to. */
static const rg_field *field;            /* the open one, NULL none */
static unsigned field_serial;

void rg_field_open(const rg_field *f) {
    field = f;
    field_serial++;
}

void rg_field_close(const rg_field *f) {
    if (field == f) field = NULL;
}

const rg_field *rg_field_now(void) { return field; }
unsigned rg_field_serial(void) { return field_serial; }

/* 1 = a field of the game's own is open, so ch is its: put() gets it if the field takes it */
static int field_char(int ch) {
    if (!field) return 0;
    const char *t = field->text ? field->text() : "";
    if (ch >= 0x20 && ch <= 0x7e && (!field->chars || strchr(field->chars, ch)) && (int)strlen(t) < field->max && field->put)
        field->put(ch);
    return 1;
}

/* The engine's text fields (the in-match message) read text only from AWT's keyTyped. Its
 * listener (0x10001c60) joins a typed character to the queued press with the same timestamp and
 * drops it if there is none, so it carries that press's time. rgtest never calls it, so the
 * oracle's key events stay as they were. */
void rg_key_char(int ch) {
    if (field_char(ch)) { typed_ms = 0; return; }
    if (!typed_ms || ch <= 0 || ch > 0xff) return;
    if (typed_key >= 0 && typed_key < 256) key_chr[typed_key] = (uint16_t)ch;
    call(x_key_typed, 4, env, listener_obj, typed_ms, (uint32_t)ch);
    typed_ms = 0;                        /* one character per press */
}

/* A character from a key the engine has no code for (punctuation, the numpad): a tap of AWT's
 * VK_COMMA (0x2c, engine key id 0x11 in 0x100012c0), which no action binds and the key settings
 * cannot bind (0x10051c20), with the character joined to its press. Only the text field's key
 * handler (0x100e2e20) acts on it: it inserts the character of any press that has one. */
void rg_key_text(int ch) {
    if (ch < 0x20 || ch > 0x7e || field_char(ch)) return;
    rg_key(1, 0x2c);
    rg_key_char(ch);
    rg_key(0, 0x2c);
}

void rg_audio(uint8_t *buf, int len) {
    while (len > 0) {
        int n = len > SNDBUF_SIZE ? SNDBUF_SIZE : len;
        call(x_sound, 4, env, sound_obj, sndbuf_h, (uint32_t)n);
        memcpy(buf, M + sndbuf, (size_t)n);
        buf += n;
        len -= n;
    }
}

void rg_set_volume(int v) { call(x_volume, 3, env, engine_obj, (uint32_t)v); }
int rg_in_wait_screen(void) { return (int)(call(x_wait, 2, env, engine_obj) & 0xff); }
/* The frame timer is 0x101b8284 (the tick's limiter 0x100eddc0): +8 the time of the next frame,
 * +0xc a clock whose +4 is its start (0x100edc60: timeGetTime() - start). While the engine is
 * behind, it neither draws nor sleeps, and a hosting engine's game time runs slower than real
 * time. Only reads guest memory. */
int rg_frame_lag_ms(void) {
    uint32_t t = LD32(0x101b8284), clock = t ? LD32(t + 0xc) : 0;
    return clock ? (int)(rt_now_ms() - LD32(clock + 4) - LD32(t + 8)) : 0;
}

/* Whether a listener with vtable vt is registered with the engine's input device at ctx + dev
 * (ctx 0x101b828c, FUN_100021f0; +0x20 the actions, +0x24 the raw keys). Its listeners are a list
 * at +4 {head, tail, count} of nodes {prev, next, data} (0x10104a40 appends); what is added or
 * removed while the device dispatches waits in its pending lists until the dispatch ends, so
 * between engine steps the list is current. Only reads guest memory. */
static int input_listener(uint32_t dev, uint32_t vt) {
    uint32_t ctx = LD32(0x101b828c), d = ctx ? LD32(ctx + dev) : 0;
    uint32_t n = d ? LD32(d + 4) : 0;
    for (int i = 0; n && i < 256; n = LD32(n + 4), i++) {
        uint32_t l = LD32(n + 8);
        if (l && LD32(l) == vt) return 1;
    }
    return 0;
}

/* A text field (the editor, 0x100e3030) takes raw keys only while it has the focus: focusing it
 * (0x100e3090) registers its key listener (vtable 0x10188f3c, handler 0x100e2e20), blurring it
 * (0x100e3100) removes it. The in-match message menu (0x100c28c0, message_menu.xml) registers its
 * action listener (vtable 0x101870e8) while it is open (0x1008ddc0). A field of the game's own
 * (rg_field_open) is drawn over all of that and takes the keys, so it comes first. */
int rg_text_field(void) {
    if (field) return 3;
    if (!env || !input_listener(0x24, 0x10188f3c)) return 0;
    return input_listener(0x20, 0x101870e8) ? 2 : 1;
}

/* ------------------------------------------------------------------ online events -> engine */
void rg_ev_simple(const char *name) {
    char exp[96];
    snprintf(exp, sizeof exp, "NativeSNAPMobileEventListener_%s@", name);
    call(rt_export(exp), 2, env, snap_listener_obj);
}
void rg_ev_int(const char *name, int v) {
    char exp[96];
    snprintf(exp, sizeof exp, "NativeSNAPMobileEventListener_%s@", name);
    call(rt_export(exp), 3, env, snap_listener_obj, (uint32_t)v);
}
void rg_ev_str(const char *name, const char *s) {
    char exp[96];
    snprintf(exp, sizeof exp, "NativeSNAPMobileEventListener_%s@", name);
    call(rt_export(exp), 3, env, snap_listener_obj, rt_jni_new_string(s));
}
void rg_ev_data(int len, const char *room) {
    call(rt_export("NativeSNAPMobileEventListener_onDataReceived@"), 4, env, snap_listener_obj, (uint32_t)len,
         rt_jni_new_string(room));
}

/* ------------------------------------------------------------------ engine -> "Java" */
rt_jvalue rt_java_call(uint32_t obj, const char *name, const char *sig, const rt_jvalue *args, int nargs) {
    rt_jvalue r;
    r.j = 0;
    (void)nargs;
    if (obj == snap_obj) {
        const char *s0 = nargs > 0 ? rt_jni_string(args[0].l) : NULL;
        if (!strcmp(name, "init")) r.i = net_init();
        else if (!strcmp(name, "startLoginScreen")) net_start_login();
        else if (!strcmp(name, "stopLoginScreen")) net_stop_login();
        else if (!strcmp(name, "getLoginScreenStatus")) r.i = net_login_status();
        else if (!strcmp(name, "loginWasCancelled")) r.i = net_login_cancelled();
        else if (!strcmp(name, "isLoggedIn")) r.i = net_is_logged_in();
        else if (!strcmp(name, "login")) r.i = net_login();
        else if (!strcmp(name, "logout")) { if (getenv("RT_NET_DEBUG")) rt_dump_calltrace(); net_logout(); }
        else if (!strcmp(name, "createRoom")) { net_room("create", s0); r.l = rt_jni_new_string(s0 ? s0 : ""); }
        else if (!strcmp(name, "joinRoom")) net_room("join", s0);
        else if (!strcmp(name, "moveToRoom")) net_room("move", s0);
        else if (!strcmp(name, "leaveRoom")) net_leave(s0);
        else if (!strcmp(name, "send")) r.i = net_send(args[0].i);
        else if (!strcmp(name, "getFriendList")) net_friend_list();
        else { /* friends and presence: not supported by the relay yet */ }
        return r;
    }
    if (!strcmp(name, "startRecording")) return r;          /* microphone: not supported */
    host_log("java call %s%s ignored", name, sig);
    return r;
}

void rg_ev_friend_list_empty(void) {
    uint32_t a = rt_jni_new_object("array"), b = rt_jni_new_object("array"), c = rt_jni_new_object("array");
    call(rt_export("NativeSNAPMobileEventListener_onFriendList@"), 5, env, snap_listener_obj, a, b, c);
}
