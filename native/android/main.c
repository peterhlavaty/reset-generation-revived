/* Android host for the recompiled Reset Generation engine (NativeActivity; the only Java class,
 * for the soft keyboard's text, is written by rgtool as DEX with native methods: see "the soft
 * keyboard's text" below).
 *
 * - Game data ships as APK assets and is copied to internal storage on the first run of each
 *   APK build (the engine does ordinary file I/O and writes its saves next to the data).
 * - One engine per process, driven by one activity at a time (Android may run two at once).
 * - The engine draws 640x360 (data pre-patched for that size at build time). The window buffer
 *   is 2x that height at the screen's aspect ratio; the game is scaled 2x into the middle and
 *   the touch controls live in the side bars, so they never cover the playfield.
 * - Input: on-screen d-pad + Action/Select/Back, hardware keyboards and gamepads, Back key. The
 *   text fields (the engine's: the in-match message; the game's own, engine.h rg_field: a
 *   game's password) type what keys type and bring up the soft keyboard, whose words reach them
 *   through a hidden EditText (JNI: KeyCharacterMap, InputMethodManager, EditText).
 * - Audio: AAudio stream fed from the engine's 8 kHz mono mixer.
 * - Pausing (home, screen off) freezes the engine clock so its frame limiter does not try to
 *   catch up on resume. */
#include <aaudio/AAudio.h>
#include <android/asset_manager.h>
#include <android/log.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "engine.h"
#include "host.h"

#define TAG "ResetGeneration"
#define GW 640
#define GH 360
#define SCALE 2
#define BH (GH * SCALE)

/* Java AWT key codes the engine understands */
enum { K_ENTER = 10, K_CTRL = 17, K_ESC = 27, K_LEFT = 37, K_UP = 38, K_RIGHT = 39, K_DOWN = 40 };

/* ------------------------------------------------------------------ host services */
void host_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    __android_log_vprint(ANDROID_LOG_INFO, TAG, fmt, ap);
    va_end(ap);
}

void host_fatal(const char *msg) {
    __android_log_print(ANDROID_LOG_FATAL, TAG, "fatal: %s", msg);
    abort();
}

static uint64_t mono_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static uint64_t paused_total, paused_at;
static int paused = 1;
uint32_t host_time_ms(void) { return (uint32_t)(mono_ms() - paused_total); }
void host_sleep_ms(uint32_t ms) { if (ms) usleep(ms * 1000); }

static void set_paused(int p) {
    if (p == paused) return;
    if (p) paused_at = mono_ms();
    else paused_total += mono_ms() - paused_at;
    paused = p;
}

/* ------------------------------------------------------------------ engine ownership */
/* NativeActivity runs one android_main thread per activity instance, and Android can start a
 * second instance while the first one's thread still runs (seen on the first launch after an
 * APK update: two threads installed the data and booted the engine at the same time, rg_init
 * crashed and the data files were left corrupted). The engine, the runtime and the host state
 * in this file exist once per process, so one activity at a time owns them. Every thread keeps
 * servicing its own looper (Android's UI thread waits for it on lifecycle calls) and holds the
 * engine lock while it handles events or runs a frame, but only the owner's events and frames
 * touch the engine and the host state. The engine boots once, by the first owner that has a
 * window; another activity takes it over when it gains focus (it is the one the user sees),
 * when it gets a window while the owner has none, or when the owner is destroyed. */
struct ime_slot;

typedef struct activity {
    struct android_app *app;
    int focused;                        /* this activity's own focus */
    struct activity *next;
    JNIEnv *env;                        /* its android_main thread's, attached there (text input) */
    int ime;                            /* the soft keyboard was asked for: a text field had the focus */
    int ime_kind;                       /* the kind of field it was asked for (rg_text_field) */
    unsigned ime_serial;                /* kind 3: which opening of the game's own field (rg_field_serial) */
    struct ime_slot *ims;             /* its hidden EditText's state (NULL: no Ime class, keys only) */
} activity;

/* The engine lock is a ticket lock (first come, first served): the owner's thread takes it
 * again right after each frame (which sleeps in the engine's frame limiter while holding it),
 * and a plain mutex would let it starve another activity's thread waiting to handle the events
 * the UI thread waits for. */
static pthread_mutex_t ticket_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ticket_cv = PTHREAD_COND_INITIALIZER;
static unsigned ticket_next, ticket_now;

static void engine_lock(void) {
    pthread_mutex_lock(&ticket_mu);
    unsigned t = ticket_next++;
    while (t != ticket_now) pthread_cond_wait(&ticket_cv, &ticket_mu);
    pthread_mutex_unlock(&ticket_mu);
}

static void engine_unlock(void) {
    pthread_mutex_lock(&ticket_mu);
    ticket_now++;
    pthread_cond_broadcast(&ticket_cv);
    pthread_mutex_unlock(&ticket_mu);
}

static activity *acts;                  /* running activities, newest first */
static activity *owner;                 /* the one the engine draws to and takes input from */
static int focused;                     /* the owner has focus */
static int booted;                      /* rg_init done: nothing calls into the engine before */
static int booting;                     /* an owner is installing the data and booting */
static int quitting;                    /* the engine asked to quit (rg_tick returned 0) */

/* ------------------------------------------------------------------ assets -> internal storage */
/* Copies the APK's assets/game/ files to internal storage once per APK build. Existing saves
 * (settings.cfg, achievements.dat, *.save) are never overwritten.
 *
 * An interrupted install (the app killed or crashed, or two installs at once) must not leave
 * damaged files that pass for installed ones: every file is written under a temporary name,
 * checked against the asset's length, synced and renamed into place, and the stamp is removed
 * first and written last. The stamp names the data format and the APK build and lists every
 * installed file with its size; each start checks those sizes, so a damaged install is redone.
 * Format 1 (a bare build stamp) was written by installs that could run twice at once and
 * corrupt the files they shared, so its installs are redone once. */
#define DATA_FORMAT "rgdata 2"

static int is_save(const char *name) {
    return !strcmp(name, "settings.cfg") || !strcmp(name, "achievements.dat") || strstr(name, ".save") != NULL;
}

/* 1 if dir holds a complete install: the stamp starts with head (format and build), ends with
 * "end", and every file it lists still has the size it was installed with (quiet: the second
 * check, under the install lock, does not log the reason again) */
static int data_installed(const char *dir, const char *head, int quiet) {
    char path[1024], line[512], name[300];
    snprintf(path, sizeof path, "%s/.installed", dir);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int ok = fgets(line, sizeof line, f) && !strcmp(line, head), files = 0, end = 0;
    while (ok && fgets(line, sizeof line, f)) {
        long long size;
        struct stat st;
        if (!strcmp(line, "end\n")) { end = 1; break; }
        if (sscanf(line, "%lld %299s", &size, name) != 2) { ok = 0; break; }
        snprintf(path, sizeof path, "%s/%s", dir, name);
        if (stat(path, &st) != 0 || (long long)st.st_size != size) {
            if (!quiet) host_log("data: %s is missing or damaged, installing the game data again", name);
            ok = 0;
        }
        files++;
    }
    fclose(f);
    return ok && end && files > 0;
}

static int write_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return 0;
        p += w;
        n -= (size_t)w;
    }
    return 1;
}

/* makes the renames in dir durable (before the stamp that vouches for them) */
static void sync_dir(const char *dir) {
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) { fsync(fd); close(fd); }
}

/* Copies asset game/<name> to dir/<name> through a temporary file. Returns its size, -1 on
 * failure (the old file, if any, is left as it was). */
static long long copy_asset(AAssetManager *am, const char *dir, const char *name) {
    char asset[300], path[1024], tmp[1024];
    char buf[65536];                     /* per call: a shared buffer corrupted concurrent copies */
    snprintf(asset, sizeof asset, "game/%s", name);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    snprintf(tmp, sizeof tmp, "%s/.%s.part", dir, name);   /* no ".pak" suffix: the engine lists *.pak */
    AAsset *a = AAssetManager_open(am, asset, AASSET_MODE_STREAMING);
    if (!a) { host_log("data: asset %s missing", asset); return -1; }
    long long want = (long long)AAsset_getLength64(a), done = 0;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644), ok = fd >= 0, k = 0;
    while (ok && (k = AAsset_read(a, buf, sizeof buf)) > 0) {
        ok = write_all(fd, buf, (size_t)k);
        done += k;
    }
    AAsset_close(a);
    if (k < 0) ok = 0;
    if (fd >= 0) {
        if (fsync(fd) != 0) ok = 0;
        if (close(fd) != 0) ok = 0;
    }
    struct stat st;
    if (ok && (done != want || stat(tmp, &st) != 0 || (long long)st.st_size != want)) ok = 0;
    if (ok && rename(tmp, path) != 0) ok = 0;
    if (!ok) {
        host_log("data: could not install %s (%lld of %lld bytes, errno %d)", name, done, want, errno);
        unlink(tmp);
        return -1;
    }
    return want;
}

static int install_files(AAssetManager *am, const char *dir, const char *head) {
    char stamp[1024], tmp[1024], path[1024];
    snprintf(stamp, sizeof stamp, "%s/.installed", dir);
    snprintf(tmp, sizeof tmp, "%s/.installed.part", dir);
    unlink(stamp);                       /* no stamp until every file is in place */
    host_log("data: installing %.*s", (int)strcspn(head, "\n"), head);
    AAssetDir *ad = AAssetManager_openDir(am, "game");
    FILE *list = ad ? fopen(tmp, "w") : NULL;
    if (!list) { if (ad) AAssetDir_close(ad); return 0; }
    fputs(head, list);
    const char *name;
    int n = 0, ok = 1;
    while (ok && (name = AAssetDir_getNextFileName(ad))) {
        struct stat st;
        snprintf(path, sizeof path, "%s/%s", dir, name);
        if (is_save(name)) {             /* the player's own once it exists; not listed (the engine rewrites it) */
            if (stat(path, &st) != 0 && copy_asset(am, dir, name) < 0) ok = 0;
            continue;
        }
        long long size = copy_asset(am, dir, name);
        if (size < 0) { ok = 0; break; }
        fprintf(list, "%lld %s\n", size, name);
        n++;
    }
    AAssetDir_close(ad);
    fputs("end\n", list);
    if (fflush(list) != 0 || fsync(fileno(list)) != 0) ok = 0;
    if (fclose(list) != 0) ok = 0;
    if (ok && n > 0) {
        sync_dir(dir);
        if (rename(tmp, stamp) == 0) {
            sync_dir(dir);
            host_log("installed %d data files into %s", n, dir);
            return 1;
        }
    }
    unlink(tmp);
    return 0;
}

static int install_data(AAssetManager *am, const char *dir, const char *build) {
    char head[160], path[1024];
    snprintf(head, sizeof head, "%s %s\n", DATA_FORMAT, build);
    mkdir(dir, 0755);
    if (data_installed(dir, head, 0)) return 1;
    /* exclusive also against another process of the app (an old one still shutting down) */
    snprintf(path, sizeof path, "%s/.install.lock", dir);
    int lock = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock >= 0) while (flock(lock, LOCK_EX) != 0 && errno == EINTR) {}
    int ok = data_installed(dir, head, 1) || install_files(am, dir, head);
    if (lock >= 0) { flock(lock, LOCK_UN); close(lock); }
    return ok;
}

/* ------------------------------------------------------------------ audio */
#define RING 16384                      /* samples (2 s at 8 kHz) */
static int16_t ring[RING];
static volatile uint32_t ring_r, ring_w;
static AAudioStream *stream;
static int out_rate = 48000;
static double resample_pos;

static aaudio_data_callback_result_t audio_cb(AAudioStream *s, void *user, void *data, int32_t frames) {
    (void)s; (void)user;
    int16_t *out = (int16_t *)data;
    double step = 8000.0 / out_rate;
    for (int32_t i = 0; i < frames; i++) {
        uint32_t avail = ring_w - ring_r;
        int16_t v = 0;
        if (avail > 1) {
            int16_t a = ring[ring_r % RING], b = ring[(ring_r + 1) % RING];
            v = (int16_t)(a + (b - a) * resample_pos);       /* linear interpolation */
            resample_pos += step;
            while (resample_pos >= 1.0) { resample_pos -= 1.0; ring_r++; }
        }
        out[i] = v;
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void audio_start(void) {
    AAudioStreamBuilder *b;
    if (stream) return;                 /* already playing (focus and a takeover both start it) */
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return;
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 1);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setDataCallback(b, audio_cb, NULL);
    if (AAudioStreamBuilder_openStream(b, &stream) == AAUDIO_OK) {
        out_rate = AAudioStream_getSampleRate(stream);
        AAudioStream_requestStart(stream);
        host_log("audio: %d Hz", out_rate);
    }
    AAudioStreamBuilder_delete(b);
}

static void audio_stop(void) {
    if (stream) { AAudioStream_requestStop(stream); AAudioStream_close(stream); stream = NULL; }
}

/* keep ~100 ms of engine audio queued */
static void audio_pump(void) {
    static uint8_t buf[2048];
    while (ring_w - ring_r < 800) {
        rg_audio(buf, 512);
        for (int i = 0; i < 256; i++) { ring[ring_w % RING] = ((int16_t *)buf)[i]; ring_w++; }
    }
}

/* ------------------------------------------------------------------ touch controls */
typedef struct { int key; float cx, cy, r; const char *label; int down, sent; } button;   /* sent: the engine got the press */
static button buttons[] = {
    {K_UP, 0, 0, 0, "up", 0}, {K_DOWN, 0, 0, 0, "down", 0}, {K_LEFT, 0, 0, 0, "left", 0}, {K_RIGHT, 0, 0, 0, "right", 0},
    {K_CTRL, 0, 0, 0, "action", 0}, {K_ENTER, 0, 0, 0, "select", 0}, {K_ESC, 0, 0, 0, "back", 0},
    {K_CTRL, 0, 0, 0, "drop", 0}, {0, 0, 0, 0, "host", 0},
};
#define B_DROP 7
#define B_HOST 8               /* host a game: shown only where F5 works (host_button_on) */

int rg_host_can_start(void);   /* server.c: 1 = the main menu is up and nothing is being hosted */

/* shown and active only where hosting can start (like F5): elsewhere the request is refused,
 * and the button would only cover the screen */
static int host_button_on(void) { return booted && rg_host_can_start(); }

/* The game drops a piece when Action is held for 500 ms. The Drop button is a tap that holds
 * Ctrl for DROP_MS by itself, so no finger has to stay down. */
#define DROP_MS 700
static int drop_pending;
static uint64_t drop_release_at;
#define NB (int)(sizeof buttons / sizeof buttons[0])
static int bw;                           /* window buffer width (height is BH) */
static int game_x;                       /* left edge of the game image in the buffer */
static int controls_visible = 1;
static uint64_t last_pad_input;
static int pointer_button[16];           /* which button each touch pointer holds (-1 none) */
/* the soft keyboard over a text field (see ime_follow) */
#define LIFT_MAX (228 * SCALE)           /* the message dialog's top edge (game row 228) at the screen's top */
static int lift;                         /* buffer rows the image is moved up */
static int kb;                           /* buffer rows the soft keyboard covers (0: none; no touch controls while > 0) */
static int ime_tap;                      /* a tap on the game while a text field has the focus: keyboard again */
static int send_pending;                 /* Enter in the message: Up went to Send, Enter follows after the next step */

#ifdef RG_DIAG
/* Diagnostics build: an on-screen overlay (top-left; tap it to hide/show) and logcat lines
 * showing what input the host receives and how fast the engine runs. For remote debugging
 * on devices we cannot touch: the user sends a screenshot or screen recording. */
static struct {
    int show;
    unsigned events, hovers, cancels;
    int tool, act, last_btn;                 /* last pointer 0 event */
    float x, y;
    uint64_t down_at[NB];                    /* per button (8 overflowed on the HOST button) */
    unsigned taps[NB], hold_last[NB], hold_max[NB];
    unsigned ticks_s, frames_s, tick_max_s;  /* last full second */
    unsigned ticks, frames, tick_max;        /* current second */
    uint64_t sec_at;
} dg = { .show = 1 };
#endif

static void layout_controls(void) {
    float side = (float)game_x;               /* width of each side bar */
    float u = BH / 10.0f;
    float lx = side > 3 * u ? side / 2 : 2.2f * u, ly = BH * 0.62f;
    float d = 1.25f * u, r = 0.85f * u;
    buttons[0] = (button){K_UP, lx, ly - d, r, "up", 0};
    buttons[1] = (button){K_DOWN, lx, ly + d, r, "down", 0};
    buttons[2] = (button){K_LEFT, lx - d, ly, r, "left", 0};
    buttons[3] = (button){K_RIGHT, lx + d, ly, r, "right", 0};
    float rx = bw - (side > 3 * u ? side / 2 : 2.2f * u);
    buttons[4] = (button){K_CTRL, rx, ly, 1.5f * u, "action", 0};
    buttons[5] = (button){K_ENTER, lx, 1.1f * u, 0.7f * u, "select", 0};
    buttons[6] = (button){K_ESC, rx, 1.1f * u, 0.7f * u, "back", 0};
    buttons[B_DROP] = (button){K_CTRL, rx, ly - 3.0f * u, 0.95f * u, "drop", 0};
    buttons[B_HOST] = (button){0, lx, 3.0f * u, 0.62f * u, "host", 0};
}

static void drop_release(void) {
    if (!drop_pending) return;
    drop_pending = 0;
    rg_key(0, K_CTRL);
}

static void press(int b, int down) {
    if (buttons[b].down == down) return;
    buttons[b].down = down;
#ifdef RG_DIAG
    if (down) { dg.down_at[b] = mono_ms(); dg.taps[b]++; }
    else if (dg.down_at[b]) {
        dg.hold_last[b] = (unsigned)(mono_ms() - dg.down_at[b]);
        if (dg.hold_last[b] > dg.hold_max[b]) dg.hold_max[b] = dg.hold_last[b];
        host_log("diag: button %s released after %u ms", buttons[b].label, dg.hold_last[b]);
        dg.down_at[b] = 0;
    }
#endif
    if (!booted) return;                   /* a touch before the engine is up only lights the button */
    if (b == B_HOST) {
        if (down && host_button_on()) rg_host_request();
        return;
    }
    if (b == B_DROP) {                     /* released by the main loop after DROP_MS */
        if (down) {
            if (!drop_pending) rg_key(1, K_CTRL);
            drop_pending = 1;
            drop_release_at = mono_ms() + DROP_MS;
        }
        return;
    }
    if (!down && !buttons[b].sent) return;  /* pressed before the engine was up: no release either */
    buttons[b].sent = down;
    rg_key(down, buttons[b].key);
}

static int hit(float x, float y) {
    int best = -1;
    float bestd = 1e9f;
    int host_on = host_button_on();
    for (int i = 0; i < NB; i++) {
        if (i == B_HOST && !host_on) continue;
        float dx = x - buttons[i].cx, dy = y - buttons[i].cy, dd = dx * dx + dy * dy;
        float reach = buttons[i].r * 1.35f;
        if (dd < reach * reach && dd < bestd) { best = i; bestd = dd; }
    }
    return best;
}

/* Soft-key labels drawn by the engine in the bottom corners of the game image act as
 * Select / Back when tapped. */
static int hit_softkeys(float x, float y) {
    if (y < BH - BH / 9) return -1;
    if (x >= game_x && x < game_x + 160) return 5;
    if (x >= game_x + GW * SCALE - 160 && x < game_x + GW * SCALE) return 6;
    return -1;
}

/* The controls are white shapes at various opacities, so they are rendered once into an
 * alpha mask (rebuilt only when a button changes state) and composited cheaply each frame. */
static uint8_t *mask;
static int mask_y0[2048], mask_y1[2048];  /* per row: x range containing coverage */
static unsigned mask_key = ~0u;           /* state the mask was built for */
static int dirty = 1;                     /* window content must be redrawn */

static void cover(int x, int y, int a) {
    if (x < 0 || x >= bw || y < 0 || y >= BH) return;
    uint8_t *m = &mask[y * bw + x];
    *m = (uint8_t)(a + *m * (255 - a) / 255);
    if (x < mask_y0[y]) mask_y0[y] = x;
    if (x > mask_y1[y]) mask_y1[y] = x;
}

static void mask_circle(float cx, float cy, float r, int alpha, int ring_only) {
    int x0 = (int)(cx - r - 1), x1 = (int)(cx + r + 1), y0 = (int)(cy - r - 1), y1 = (int)(cy + r + 1);
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            float d2 = (x - cx) * (x - cx) + (y - cy) * (y - cy);
            if (d2 > r * r) continue;
            if (ring_only && d2 < (r - 4) * (r - 4)) continue;
            cover(x, y, alpha);
        }
}

static void mask_triangle(float cx, float cy, float s, int dir, int alpha) {
    /* dir: 0 up 1 down 2 left 3 right */
    for (int y = (int)(cy - s); y <= (int)(cy + s); y++)
        for (int x = (int)(cx - s); x <= (int)(cx + s); x++) {
            float u = (x - cx) / s, v = (y - cy) / s;
            float along = dir == 0 ? -v : dir == 1 ? v : dir == 2 ? -u : u;
            float across = (dir < 2) ? u : v;
            if (along < -0.5f || along > 0.6f) continue;
            if (fabsf(across) > (0.6f - along) * 0.9f) continue;
            cover(x, y, alpha);
        }
}

static int text_w(const char *s, int sc) { return (int)strlen(s) * 6 * sc - sc; }

/* centred at cx, top at y */
static void mask_text(float cx, int y, int sc, const char *s, int alpha) {
    int x = (int)cx - text_w(s, sc) / 2;
    for (; *s; s++, x += 6 * sc) {
        const uint8_t *g = rt_glyph(*s);
        if (!g) continue;
        for (int r = 0; r < 7; r++)
            for (int c = 0; c < 5; c++)
                if (g[r] >> (4 - c) & 1)
                    for (int dy = 0; dy < sc; dy++)
                        for (int dx = 0; dx < sc; dx++) cover(x + c * sc + dx, y + r * sc + dy, alpha);
    }
}

static void build_mask(void) {
    unsigned key = (unsigned)(controls_visible && !kb) | (unsigned)bw << 1;
    int host_on = host_button_on();
    for (int i = 0; i < NB; i++) key = key * 31 + (unsigned)buttons[i].down;
    key = key * 31 + (unsigned)host_on;
    if (key == mask_key && mask) return;
    mask_key = key;
    dirty = 1;
    free(mask);
    mask = (uint8_t *)calloc((size_t)bw * BH, 1);
    for (int y = 0; y < BH; y++) { mask_y0[y] = bw; mask_y1[y] = -1; }
    if (!controls_visible || kb) return;
    for (int i = 0; i < NB; i++) {
        if (i == B_HOST && !host_on) continue;
        button *b = &buttons[i];
        mask_circle(b->cx, b->cy, b->r, b->down ? 150 : 70, 0);
        mask_circle(b->cx, b->cy, b->r, 140, 1);
        if (i < 4) mask_triangle(b->cx, b->cy, b->r * 0.55f, i, 200);
        else if (i == 4) {
            mask_circle(b->cx, b->cy, b->r * 0.35f, 170, 0);
            mask_text(b->cx, (int)(b->cy + b->r) + 14, 4, "ROTATE / OK", 230);
        } else if (i == B_HOST) {
            mask_text(b->cx, (int)b->cy - 10, 3, "HOST", 230);
        } else if (i == B_DROP) {
            mask_text(b->cx, (int)(b->cy + b->r) + 10, 4, "DROP", 230);
            /* a down arrow onto a bar: "place" */
            mask_triangle(b->cx, b->cy - b->r * 0.1f, b->r * 0.5f, 1, 200);
            for (int k = -(int)(b->r * 0.45f); k <= (int)(b->r * 0.45f); k++)
                for (int t = 0; t < 5; t++) cover((int)(b->cx + k), (int)(b->cy + b->r * 0.5f + t), 200);
        } else {
            /* select: horizontal bar; back: "x" */
            for (int k = -(int)(b->r * 0.4f); k <= (int)(b->r * 0.4f); k++)
                for (int t = -2; t <= 2; t++) {
                    if (i == 5) cover((int)(b->cx + k), (int)(b->cy + t), 200);
                    else {
                        cover((int)(b->cx + k), (int)(b->cy + k + t), 200);
                        cover((int)(b->cx + k), (int)(b->cy - k + t), 200);
                    }
                }
        }
    }
}

static void composite_controls(uint32_t *px, int stride) {
    for (int y = 0; y < BH; y++) {
        const uint8_t *m = mask + (size_t)y * bw;
        uint32_t *row = px + (size_t)y * stride;
        for (int x = mask_y0[y]; x <= mask_y1[y]; x++) {
            unsigned a = m[x];
            if (!a) continue;
            uint32_t d = row[x];
            uint32_t r = ((d & 0xff) * (255 - a) + 255 * a) / 255;
            uint32_t g = (((d >> 8) & 0xff) * (255 - a) + 255 * a) / 255;
            uint32_t b = (((d >> 16) & 0xff) * (255 - a) + 255 * a) / 255;
            row[x] = 0xff000000u | b << 16 | g << 8 | r;
        }
    }
}

#ifdef RG_DIAG
#define DG_LINES 8
#define DG_SC 2
static int dg_x(void) { return game_x + 8; }
static int dg_w(void) { return 36 * 6 * DG_SC; }
static int dg_h(void) { return DG_LINES * 9 * DG_SC + 6; }

static void dg_text(uint32_t *px, int stride, int x, int y, const char *s) {
    for (; *s; s++, x += 6 * DG_SC) {
        const uint8_t *g = rt_glyph(*s);
        if (!g) continue;
        for (int r = 0; r < 7; r++)
            for (int c = 0; c < 5; c++)
                if (g[r] >> (4 - c) & 1)
                    for (int dy = 0; dy < DG_SC; dy++)
                        for (int dx = 0; dx < DG_SC; dx++) px[(size_t)(y + r * DG_SC + dy) * stride + x + c * DG_SC + dx] = 0xffffffffu;
    }
}

static void diag_draw(uint32_t *px, int stride) {
    if (!dg.show) return;
    int x0 = dg_x(), y0 = 8;
    for (int y = y0; y < y0 + dg_h() && y < BH; y++)
        for (int x = x0 - 4; x < x0 + dg_w() && x < bw; x++) px[(size_t)y * stride + x] = 0xff000000u;
    char l[64];
    int y = y0 + 3;
    snprintf(l, sizeof l, "BUF %dX%d GX %d", bw, BH, game_x); dg_text(px, stride, x0, y, l); y += 9 * DG_SC;
    snprintf(l, sizeof l, "TICKS %u/S FRAMES %u/S MAX %uMS", dg.ticks_s, dg.frames_s, dg.tick_max_s); dg_text(px, stride, x0, y, l); y += 9 * DG_SC;
    snprintf(l, sizeof l, "EV %u ACT %d TOOL %d BTN %d", dg.events, dg.act, dg.tool, dg.last_btn); dg_text(px, stride, x0, y, l); y += 9 * DG_SC;
    snprintf(l, sizeof l, "XY %d,%d", (int)dg.x, (int)dg.y); dg_text(px, stride, x0, y, l); y += 9 * DG_SC;
    snprintf(l, sizeof l, "HOVER %u CANCEL %u", dg.hovers, dg.cancels); dg_text(px, stride, x0, y, l); y += 9 * DG_SC;
    snprintf(l, sizeof l, "ACTION N %u LAST %uMS MAX %uMS", dg.taps[4], dg.hold_last[4], dg.hold_max[4]); dg_text(px, stride, x0, y, l); y += 9 * DG_SC;
    snprintf(l, sizeof l, "DROP N %u LAST %uMS MAX %uMS", dg.taps[B_DROP], dg.hold_last[B_DROP], dg.hold_max[B_DROP]); dg_text(px, stride, x0, y, l); y += 9 * DG_SC;
    snprintf(l, sizeof l, "TOOL 1 FINGER 2 PEN 3 MOUSE"); dg_text(px, stride, x0, y, l);
}

static void diag_second(uint64_t now) {
    if (now - dg.sec_at < 1000) return;
    dg.sec_at = now;
    dg.ticks_s = dg.ticks; dg.frames_s = dg.frames; dg.tick_max_s = dg.tick_max;
    dg.ticks = dg.frames = dg.tick_max = 0;
    dirty = 1;
}
#endif

/* ------------------------------------------------------------------ rendering */
static ANativeWindow *window;

static void setup_window(void) {
    int ww = ANativeWindow_getWidth(window), wh = ANativeWindow_getHeight(window);
    if (ww < wh) { int t = ww; ww = wh; wh = t; }
    bw = (int)((long)BH * ww / wh);
    if (bw < GW * SCALE) bw = GW * SCALE;
    bw &= ~1;
    game_x = (bw - GW * SCALE) / 2;
    ANativeWindow_setBuffersGeometry(window, bw, BH, WINDOW_FORMAT_RGBX_8888);
    layout_controls();
    mask_key = ~0u;
    dirty = 1;
    host_log("window %dx%d -> buffer %dx%d", ww, wh, bw, BH);
}

static uint32_t last_frame[GW * GH];

static void present(void) {
    const uint32_t *src = rg_pixels();
    build_mask();
    static uint64_t forced_at;                /* repaint at least once a second, whatever changed */
    if (mono_ms() - forced_at > 1000) { forced_at = mono_ms(); dirty = 1; }
    if (memcmp(last_frame, src, sizeof last_frame) != 0) {
        memcpy(last_frame, src, sizeof last_frame);
        dirty = 1;
#ifdef RG_DIAG
        dg.frames++;
#endif
    }
    if (!dirty || !window) return;
    ANativeWindow_Buffer buf;
    if (ANativeWindow_lock(window, &buf, NULL) != 0) return;
    if (buf.width != bw || buf.height != BH) { ANativeWindow_unlockAndPost(window); setup_window(); return; }
    uint32_t *px = (uint32_t *)buf.bits;
    for (int y = 0; y < BH; y++) {
        uint32_t *row = px + (size_t)y * buf.stride;
        if (y + lift >= BH) {                 /* behind the soft keyboard */
            for (int x = 0; x < bw; x++) row[x] = 0xff000000u;
            continue;
        }
        const uint32_t *s = last_frame + ((y + lift) / SCALE) * GW;
        uint32_t *d = row + game_x;
        for (int x = 0; x < GW; x++) {
            uint32_t c = s[x];
            uint32_t v = 0xff000000u | (c & 0x00ff00u) | (c >> 16 & 0xff) | (c & 0xff) << 16;
            d[2 * x] = v;
            d[2 * x + 1] = v;
        }
        /* side bars: extend each row's edge pixel outward so the scene's background fills the screen */
        for (int x = 0; x < game_x; x++) row[x] = d[0];
        for (int x = game_x + GW * SCALE; x < bw; x++) row[x] = d[GW * SCALE - 1];
    }
    composite_controls(px, buf.stride);
#ifdef RG_DIAG
    diag_draw(px, buf.stride);
#endif
    ANativeWindow_unlockAndPost(window);
    /* Android may hand back an older buffer next time (double buffering): draw two frames */
    static int again;
    dirty = again = !again;
}

/* ------------------------------------------------------------------ text input */
/* The engine's text fields (the in-match message) take text only from the character of a key
 * press (rg_key_char, rg_key_text). Android gives a native app key codes, not characters, and no
 * soft keyboard of its own, so the few framework calls this needs go through JNI on the
 * activity's android_main thread (attached in android_main): the character from the key's
 * KeyCharacterMap, and InputMethodManager, which passes requests to the UI thread itself. Every
 * call clears a Java exception it caused and then reports failure. */
static int jx(JNIEnv *env) {
    if (!(*env)->ExceptionCheck(env)) return 0;
    (*env)->ExceptionClear(env);
    return 1;
}

/* the activity's decor view (a local reference) or NULL */
static jobject decor_view(JNIEnv *env, jobject act) {
    jclass ac = (*env)->FindClass(env, "android/app/Activity");
    jmethodID gw = ac ? (*env)->GetMethodID(env, ac, "getWindow", "()Landroid/view/Window;") : NULL;
    jobject win = gw ? (*env)->CallObjectMethod(env, act, gw) : NULL;
    if (jx(env) || !win) return NULL;
    jclass wc = (*env)->FindClass(env, "android/view/Window");
    jmethodID gd = wc ? (*env)->GetMethodID(env, wc, "getDecorView", "()Landroid/view/View;") : NULL;
    jobject decor = gd ? (*env)->CallObjectMethod(env, win, gd) : NULL;
    return jx(env) ? NULL : decor;
}

/* The character key event ev types (0 none, < 0 a dead key: KeyCharacterMap.COMBINING_ACCENT set),
 * from its device's key map with its modifier state: Shift, Caps Lock, AltGr and the layout
 * chosen for a hardware keyboard apply. The soft keyboard's characters and adb's `input text`
 * come as key events of the virtual keyboard (device -1) while no EditText takes them. */
static int key_get(JNIEnv *env, const AInputEvent *ev) {
    if (!env) return 0;
    if ((*env)->PushLocalFrame(env, 8) < 0) { jx(env); return 0; }
    int ch = 0;
    jclass kc = (*env)->FindClass(env, "android/view/KeyCharacterMap");
    jmethodID load = kc ? (*env)->GetStaticMethodID(env, kc, "load", "(I)Landroid/view/KeyCharacterMap;") : NULL;
    jmethodID get = load ? (*env)->GetMethodID(env, kc, "get", "(II)I") : NULL;
    if (get) {
        jobject map = (*env)->CallStaticObjectMethod(env, kc, load, (jint)AInputEvent_getDeviceId(ev));
        if (jx(env)) map = (*env)->CallStaticObjectMethod(env, kc, load, (jint)-1);   /* device gone: the virtual one */
        if (map && !jx(env)) {
            ch = (*env)->CallIntMethod(env, map, get, (jint)AKeyEvent_getKeyCode(ev), (jint)AKeyEvent_getMetaState(ev));
            if (jx(env)) ch = 0;
        }
    }
    jx(env);
    (*env)->PopLocalFrame(env, NULL);
    return ch;
}

/* the character ev types, 0 for none and for a dead key */
static int key_char(JNIEnv *env, const AInputEvent *ev) {
    int ch = key_get(env, ev);
    return ch < 0 ? 0 : ch;
}

/* The engine's font has printable ASCII only: an accented Latin letter (Slovak, Czech, German
 * layouts) types its plain letter, as on the desktop (plain() in native/desktop/src/main.rs);
 * any other character it cannot show is 0. */
static int plain_char(int c) {
    static const struct { uint16_t c; char p; } acc[] = {
        {0xe1, 'a'}, {0xe4, 'a'}, {0xe0, 'a'}, {0xe2, 'a'}, {0x105, 'a'}, {0x10d, 'c'}, {0x107, 'c'}, {0xe7, 'c'},
        {0x10f, 'd'}, {0xe9, 'e'}, {0x11b, 'e'}, {0xeb, 'e'}, {0xe8, 'e'}, {0xea, 'e'}, {0x119, 'e'},
        {0xed, 'i'}, {0xee, 'i'}, {0xef, 'i'}, {0x13a, 'l'}, {0x13e, 'l'}, {0x142, 'l'},
        {0x148, 'n'}, {0x144, 'n'}, {0xf1, 'n'}, {0xf3, 'o'}, {0xf4, 'o'}, {0xf6, 'o'}, {0x151, 'o'},
        {0xf2, 'o'}, {0xf5, 'o'}, {0x155, 'r'}, {0x159, 'r'}, {0x161, 's'}, {0x15b, 's'}, {0xdf, 's'},
        {0x165, 't'}, {0xfa, 'u'}, {0x16f, 'u'}, {0xfc, 'u'}, {0x171, 'u'}, {0xf9, 'u'}, {0xfb, 'u'},
        {0xfd, 'y'}, {0xff, 'y'}, {0x17e, 'z'}, {0x17a, 'z'}, {0x17c, 'z'},
    };
    if (c >= 0x20 && c <= 0x7e) return c;
    int lo = c;                               /* an upper-case letter's lower case */
    if (c >= 0xc0 && c <= 0xde && c != 0xd7) lo = c + 0x20;
    else if (c == 0x178) lo = 0xff;
    else if (c == 0x1e9e) lo = 0xdf;
    else if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17e)) lo = c + (c & 1);
    else if (c >= 0x100 && c <= 0x177) lo = c | 1;
    for (size_t i = 0; i < sizeof acc / sizeof acc[0]; i++)
        if (acc[i].c == lo) return lo != c ? acc[i].p - 32 : acc[i].p;
    return 0;
}

/* Asks for the soft keyboard (show 1) or sends it away (0). The view it is asked for must be
 * the one the input method serves: the decor view, as NativeActivity's own content view cannot
 * take the focus (which is why ANativeActivity_showSoftInput does nothing). Flags 0: an explicit
 * request, which the keyboard honours in landscape (its full-screen mode) too. 1 = accepted. */
static int ime_request(activity *a, int show) {
    JNIEnv *env = a->env;
    if (!env) return 0;
    if ((*env)->PushLocalFrame(env, 16) < 0) { jx(env); return 0; }
    jboolean ok = JNI_FALSE;
    jobject act = a->app->activity->clazz;
    jobject decor = decor_view(env, act);
    jclass cc = decor ? (*env)->FindClass(env, "android/content/Context") : NULL;
    jmethodID gs = cc ? (*env)->GetMethodID(env, cc, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : NULL;
    jstring name = gs ? (*env)->NewStringUTF(env, "input_method") : NULL;
    jobject imm = name ? (*env)->CallObjectMethod(env, act, gs, name) : NULL;
    jclass ic = imm && !jx(env) ? (*env)->FindClass(env, "android/view/inputmethod/InputMethodManager") : NULL;
    if (ic && show) {
        jmethodID m = (*env)->GetMethodID(env, ic, "showSoftInput", "(Landroid/view/View;I)Z");
        if (m) ok = (*env)->CallBooleanMethod(env, imm, m, decor, 0);
    } else if (ic) {
        jclass vc = (*env)->FindClass(env, "android/view/View");
        jmethodID gt = vc ? (*env)->GetMethodID(env, vc, "getWindowToken", "()Landroid/os/IBinder;") : NULL;
        jobject token = gt ? (*env)->CallObjectMethod(env, decor, gt) : NULL;
        jmethodID m = token && !jx(env) ? (*env)->GetMethodID(env, ic, "hideSoftInputFromWindow", "(Landroid/os/IBinder;I)Z") : NULL;
        if (m) ok = (*env)->CallBooleanMethod(env, imm, m, token, 0);
    }
    if (jx(env)) ok = JNI_FALSE;
    (*env)->PopLocalFrame(env, NULL);
    return ok == JNI_TRUE;
}

/* How many rows at the bottom of the window (its pixels) the soft keyboard covers, -1 on failure;
 * *h the window's height. The window is never resized for the keyboard (full screen,
 * edge-to-edge), but its visible display frame leaves the keyboard (and the navigation bar) out. */
static int ime_cover(activity *a, int *h) {
    JNIEnv *env = a->env;
    if (!env) return -1;
    if ((*env)->PushLocalFrame(env, 8) < 0) { jx(env); return -1; }
    int cover = -1;
    jobject decor = decor_view(env, a->app->activity->clazz);
    jclass vc = decor ? (*env)->FindClass(env, "android/view/View") : NULL;
    jclass rc = vc ? (*env)->FindClass(env, "android/graphics/Rect") : NULL;
    jmethodID init = rc ? (*env)->GetMethodID(env, rc, "<init>", "()V") : NULL;
    jmethodID frame = init ? (*env)->GetMethodID(env, vc, "getWindowVisibleDisplayFrame", "(Landroid/graphics/Rect;)V") : NULL;
    jmethodID height = frame ? (*env)->GetMethodID(env, vc, "getHeight", "()I") : NULL;
    jfieldID bottom = height ? (*env)->GetFieldID(env, rc, "bottom", "I") : NULL;
    jobject r = bottom ? (*env)->NewObject(env, rc, init) : NULL;
    if (r) {
        (*env)->CallVoidMethod(env, decor, frame, r);
        int wh = jx(env) ? 0 : (*env)->CallIntMethod(env, decor, height);
        if (!jx(env) && wh > 0) {
            int c = wh - (*env)->GetIntField(env, r, bottom);
            *h = wh;
            cover = c < 0 ? 0 : c > wh ? wh : c;
        }
    }
    jx(env);
    (*env)->PopLocalFrame(env, NULL);
    return cover;
}

/* ------------------------------------------------------------------ the soft keyboard's text */
/* A soft keyboard commits whole words (suggestions, glide and voice typing, an accent picked by a
 * long press, paste) only into a view with an InputConnection. Served on the decor view (above)
 * it can only send key events, and text of more than one character then comes as one
 * ACTION_MULTIPLE event whose characters a native app cannot read. So while a text field has the
 * focus, an EditText takes the keyboard's input: 1x1 at the window's top-left and never seen
 * (NativeActivity owns the window's surface, the views are not drawn), added to the window when
 * a field gets the focus and removed when it loses it (the keyboard's connection goes with it, so
 * keys are keys again). What changes in its text goes to the field as the characters typed and
 * Backspaces (the difference from what was sent before, ui_text); the keyboard's Send/Go comes
 * to on_input as the Enter key (TextView's default for an editor action other than Done).
 *
 * The framework calls back into the APK's only class, written as DEX by rgtool
 * (tools/rgtool/src/dex.rs): com.appliedflux.resetgeneration.Ime, a Runnable and TextWatcher
 * whose methods are this file's (RegisterNatives). Its run() (posted with runOnUiThread) and
 * afterTextChanged run on the UI thread and talk to the game thread through an ime_slot under
 * ime_mu; the game thread never waits for the UI thread. Without the class (it did not load)
 * the keyboard is asked for on the decor view as before (ime_request).
 *
 * The EditText's text stands for the field's text before its cursor. An engine field's own text
 * cannot be read, so its EditText starts empty and edits go on from wherever its cursor is; the
 * game's own field (kind 3, engine.h rg_field) says what it holds, so its EditText starts with
 * that (the seed) and the keyboard can delete it too. Whenever a key reaches the field directly
 * (an arrow, Enter, a typed key the EditText did not see), the EditText starts again: empty, or
 * from the game's field's text as that key left it.
 *
 * At most IME_SLOTS activities of a process get an EditText (a slot and its global references
 * stay with an activity that is gone): the activity is singleTask and the process ends with its
 * last activity (leave), so it is normally one. */
#define IME_CLASS "com.appliedflux.resetgeneration.Ime"
#define IME_SLOTS 8                      /* activities of a process that get one (a slot is never reused) */
#define IME_OPS 1024                     /* edits waiting for the game thread */
#define IME_TEXT 255                     /* the most characters a field gets from the EditText */

typedef struct ime_slot {
    jobject obj, act;                    /* global: the Ime object, its activity (set before `used`) */
    /* guarded by ime_mu */
    int used;
    int want, kind, max_len, secret;     /* the session the game thread asks for (0: none), its field */
    char chars[96];                      /* the characters that field takes ("": all printable ASCII) */
    char seed[IME_TEXT + 1];             /* the text its EditText starts with (kind 3: the field's) */
    int show, reset, posted;             /* asked: the keyboard again, a text from the seed; run() is on its way */
    int ui_session, ui_len, ui_focused;  /* the UI thread's: its session, the text's length, the focus */
    struct { int session, op; } ops[IME_OPS];   /* op: a character, 8 Backspace, 10 Enter */
    unsigned op_r, op_w;
    int lost;                            /* edits dropped (the game thread did not keep up) */
    /* UI thread only */
    jobject et;                          /* global: the EditText (from the first session on) */
    int et_session, tries;
    int setting;                         /* the text is being set (ui_set): no edit, only the shadow follows */
    char et_chars[96];                   /* the session's chars (copied from chars when it starts) */
    char shadow[IME_TEXT];               /* the text as the field got it (plain characters) */
    int shadow_n, shadow_nl;             /* its length; whether the EditText's text ends with a line break */
} ime_slot;

static pthread_mutex_t ime_mu = PTHREAD_MUTEX_INITIALIZER;
static ime_slot ime_slots[IME_SLOTS];
static int map_key(int32_t code);
static void ime_drain(activity *a, int max);

/* a method of a framework class, NULL if it has none */
static jmethodID jm(JNIEnv *env, const char *cls, const char *name, const char *sig) {
    jclass c = (*env)->FindClass(env, cls);
    jmethodID m = c ? (*env)->GetMethodID(env, c, name, sig) : NULL;
    if (jx(env)) m = NULL;
    if (c) (*env)->DeleteLocalRef(env, c);
    return m;
}

static jobject ime_imm(JNIEnv *env, jobject act) {   /* InputMethodManager (local) or NULL */
    jmethodID gs = jm(env, "android/content/Context", "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    jstring name = gs ? (*env)->NewStringUTF(env, "input_method") : NULL;
    jobject imm = name ? (*env)->CallObjectMethod(env, act, gs, name) : NULL;
    return jx(env) ? NULL : imm;
}

/* UI thread: the slot of an Ime object, NULL if none */
static ime_slot *ime_find(JNIEnv *env, jobject self) {
    for (int i = 0; i < IME_SLOTS; i++) {
        pthread_mutex_lock(&ime_mu);
        int used = ime_slots[i].used;
        pthread_mutex_unlock(&ime_mu);
        if (used && (*env)->IsSameObject(env, ime_slots[i].obj, self)) return &ime_slots[i];
    }
    return NULL;
}

/* UI thread, ime_mu held: an edit for the game thread */
static void ime_push(ime_slot *s, int op) {
    if (s->op_w - s->op_r >= IME_OPS) { s->lost++; return; }
    s->ops[s->op_w % IME_OPS].session = s->et_session;
    s->ops[s->op_w % IME_OPS].op = op;
    s->op_w++;
}

/* UI thread: the keyboard did not come (the view had no size or focus yet): run() again soon */
static void ui_retry(JNIEnv *env, ime_slot *s) {
    if (++s->tries > 20) { host_log("ime: the keyboard did not come"); return; }
    jmethodID pd = jm(env, "android/view/View", "postDelayed", "(Ljava/lang/Runnable;J)Z");
    if (pd) (*env)->CallBooleanMethod(env, s->et, pd, s->obj, (jlong)50);
    jx(env);
    pthread_mutex_lock(&ime_mu);
    s->show = 1;
    pthread_mutex_unlock(&ime_mu);
}

/* UI thread: the EditText takes the focus and the keyboard comes up for it (flags 0: an explicit
 * request, honoured in landscape too) */
static void ui_show(JNIEnv *env, ime_slot *s) {
    jmethodID rf = jm(env, "android/view/View", "requestFocus", "()Z");
    jboolean focus = rf ? (*env)->CallBooleanMethod(env, s->et, rf) : JNI_FALSE;
    if (jx(env)) focus = JNI_FALSE;
    jobject imm = focus ? ime_imm(env, s->act) : NULL;
    jmethodID ss = imm ? jm(env, "android/view/inputmethod/InputMethodManager", "showSoftInput", "(Landroid/view/View;I)Z") : NULL;
    jboolean shown = ss ? (*env)->CallBooleanMethod(env, imm, ss, s->et, 0) : JNI_FALSE;
    if (jx(env)) shown = JNI_FALSE;
    pthread_mutex_lock(&ime_mu);
    s->ui_focused = focus == JNI_TRUE;
    pthread_mutex_unlock(&ime_mu);
    if (shown == JNI_TRUE) {
        host_log("ime: keyboard asked for (session %d%s)", s->et_session, s->tries ? ", after a retry" : "");
        s->tries = 0;
    } else ui_retry(env, s);
}

/* UI thread: the EditText's text is now `text` (a CharSequence): what changed against the shadow,
 * the text as the field got it, goes to the field as Backspaces and characters (none while
 * `setting`). The text is mapped as the field takes it: plain_char (accents made plain; emoji,
 * CJK and controls left out), then only the session's chars. A prefix diff: from the first
 * character that differs, the rest is taken back and typed again, which is also right for an edit
 * in the middle (autocorrect, the keyboard's cursor moved) as long as the field's cursor stays at
 * the end of what it got. A line break inside the text (pasted lines) is a space; one at its end
 * is Enter (a keyboard that types Enter as text). Returns the text's length (UTF-16), -1 if it
 * could not be read. */
static int ui_text(JNIEnv *env, ime_slot *s, jobject text) {
    jmethodID ts = jm(env, "java/lang/Object", "toString", "()Ljava/lang/String;");
    jstring str = ts ? (jstring)(*env)->CallObjectMethod(env, text, ts) : NULL;
    const jchar *c = str && !jx(env) ? (*env)->GetStringChars(env, str, NULL) : NULL;
    if (!c) { jx(env); if (str) (*env)->DeleteLocalRef(env, str); return -1; }
    char m[IME_TEXT];
    int n = (*env)->GetStringLength(env, str), mn = 0, nl = n > 0 && c[n - 1] == '\n';
    for (int i = 0; i < n - nl; i++) {
        int p = c[i] == '\n' ? ' ' : plain_char(c[i]);
        if (p && s->et_chars[0] && !strchr(s->et_chars, p)) p = 0;
        if (p && mn < IME_TEXT) m[mn++] = (char)p;
    }
    (*env)->ReleaseStringChars(env, str, c);
    (*env)->DeleteLocalRef(env, str);
    int same = 0;
    while (same < mn && same < s->shadow_n && m[same] == s->shadow[same]) same++;
    pthread_mutex_lock(&ime_mu);
    if (!s->setting) {
        for (int i = same; i < s->shadow_n; i++) ime_push(s, 8);
        for (int i = same; i < mn; i++) ime_push(s, m[i]);
        if (nl && !s->shadow_nl) ime_push(s, 10);
    }
    s->ui_len = n;
    pthread_mutex_unlock(&ime_mu);
    memcpy(s->shadow, m, (size_t)mn);
    s->shadow_n = mn;
    s->shadow_nl = nl;
    return n;
}

/* UI thread: the EditText's text becomes seed (printable ASCII) with the cursor at its end, and
 * that is no edit (`setting`): the shadow takes it as what the field holds. 1 = done. */
static int ui_set(JNIEnv *env, ime_slot *s, const char *seed) {
    jmethodID st = jm(env, "android/widget/TextView", "setText", "(Ljava/lang/CharSequence;)V");
    jmethodID ss = st ? jm(env, "android/widget/EditText", "setSelection", "(I)V") : NULL;
    jstring str = ss ? (*env)->NewStringUTF(env, seed) : NULL;
    int ok = str != NULL;
    s->shadow_n = s->shadow_nl = 0;      /* also if setText fails: a cleared shadow only makes Backspaces of what the field holds */
    s->setting = 1;
    if (ok) {
        (*env)->CallVoidMethod(env, s->et, st, str);
        ok = !jx(env);
    }
    if (ok) {                            /* the shadow from what the filters let in, also if no watcher was called */
        jmethodID gt = jm(env, "android/widget/TextView", "getText", "()Ljava/lang/CharSequence;");
        jobject text = gt ? (*env)->CallObjectMethod(env, s->et, gt) : NULL;
        if (jx(env)) text = NULL;
        jint n = text ? ui_text(env, s, text) : 0;
        (*env)->CallVoidMethod(env, s->et, ss, n < 0 ? 0 : n);   /* the cursor at its end */
        ok = !jx(env);
        if (text) (*env)->DeleteLocalRef(env, text);
    }
    s->setting = 0;
    if (str) (*env)->DeleteLocalRef(env, str);
    return ok;
}

/* UI thread: the session ends: nothing typed (a password) stays in the EditText, the keyboard
 * goes and the EditText leaves the window */
static void ui_end(JNIEnv *env, ime_slot *s) {
    if (!s->et_session) return;
    s->et_session = 0;                   /* what removing it changes is no edit */
    pthread_mutex_lock(&ime_mu);
    s->ui_session = s->ui_len = s->ui_focused = 0;
    pthread_mutex_unlock(&ime_mu);
    ui_set(env, s, "");
    jobject imm = ime_imm(env, s->act);
    jmethodID wt = jm(env, "android/view/View", "getWindowToken", "()Landroid/os/IBinder;");
    jobject token = wt ? (*env)->CallObjectMethod(env, s->et, wt) : NULL;
    jmethodID hide = imm && token && !jx(env) ? jm(env, "android/view/inputmethod/InputMethodManager", "hideSoftInputFromWindow", "(Landroid/os/IBinder;I)Z") : NULL;
    if (hide) (*env)->CallBooleanMethod(env, imm, hide, token, 0);
    jx(env);
    jmethodID gp = jm(env, "android/view/View", "getParent", "()Landroid/view/ViewParent;");
    jobject parent = gp ? (*env)->CallObjectMethod(env, s->et, gp) : NULL;
    jmethodID rv = parent && !jx(env) ? jm(env, "android/view/ViewGroup", "removeView", "(Landroid/view/View;)V") : NULL;
    if (rv) (*env)->CallVoidMethod(env, parent, rv, s->et);
    jx(env);
}

/* UI thread: a session starts for a field of this kind: the EditText, with the keyboard options
 * for that field (at most max characters, only chars when not "", secret: a password) and seed
 * as its text, joins the window (or, still there from the field before, the keyboard restarts on
 * it with them: no flicker). 1 = done. */
static int ui_start(JNIEnv *env, ime_slot *s, int session, int kind, int max, int secret, const char *chars, const char *seed) {
    if (!s->et) {
        jclass ec = (*env)->FindClass(env, "android/widget/EditText");
        jmethodID init = ec ? (*env)->GetMethodID(env, ec, "<init>", "(Landroid/content/Context;)V") : NULL;
        jobject et = init ? (*env)->NewObject(env, ec, init, s->act) : NULL;
        jmethodID tw = et ? jm(env, "android/widget/TextView", "addTextChangedListener", "(Landroid/text/TextWatcher;)V") : NULL;
        jmethodID se = tw ? jm(env, "android/view/View", "setSaveEnabled", "(Z)V") : NULL;
        jmethodID ft = se ? jm(env, "android/view/View", "setFocusableInTouchMode", "(Z)V") : NULL;
        jmethodID af = ft ? jm(env, "android/view/View", "setImportantForAutofill", "(I)V") : NULL;
        jmethodID cv = af ? jm(env, "android/widget/TextView", "setCursorVisible", "(Z)V") : NULL;
        int ok = !jx(env) && cv != NULL;
        if (ok) { (*env)->CallVoidMethod(env, et, tw, s->obj); ok = !jx(env); }
        if (ok) { (*env)->CallVoidMethod(env, et, se, JNI_FALSE); ok = !jx(env); }   /* nothing of it is restored with the activity */
        if (ok) { (*env)->CallVoidMethod(env, et, ft, JNI_TRUE); ok = !jx(env); }
        if (ok) { (*env)->CallVoidMethod(env, et, af, (jint)8); ok = !jx(env); }     /* NO_EXCLUDE_DESCENDANTS: no autofill popup over the game */
        /* a blinking cursor would make the window lay out its views twice a second, for nothing:
           the views are never drawn */
        if (ok) { (*env)->CallVoidMethod(env, et, cv, JNI_FALSE); ok = !jx(env); }
        if (!ok) { host_log("ime: no EditText"); return 0; }
        s->et = (*env)->NewGlobalRef(env, et);
    }
    int attached = s->et_session != 0;
    s->et_session = session;
    s->tries = 0;
    snprintf(s->et_chars, sizeof s->et_chars, "%s", chars);
    jmethodID it = jm(env, "android/widget/TextView", "setInputType", "(I)V");
    jmethodID io = jm(env, "android/widget/TextView", "setImeOptions", "(I)V");
    jmethodID sf = jm(env, "android/widget/TextView", "setFilters", "([Landroid/text/InputFilter;)V");
    jmethodID ac = jm(env, "android/app/Activity", "addContentView", "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V");
    jmethodID lo = jm(env, "android/view/View", "layout", "(IIII)V");
    jclass lc = (*env)->FindClass(env, "android/view/ViewGroup$LayoutParams");
    jmethodID li = lc ? (*env)->GetMethodID(env, lc, "<init>", "(II)V") : NULL;
    jclass fc = li ? (*env)->FindClass(env, "android/text/InputFilter$LengthFilter") : NULL;
    jmethodID fi = fc ? (*env)->GetMethodID(env, fc, "<init>", "(I)V") : NULL;
    jclass ic = fi ? (*env)->FindClass(env, "android/text/InputFilter") : NULL;
    jobject lp = ic ? (*env)->NewObject(env, lc, li, 1, 1) : NULL;
    jobject len = lp ? (*env)->NewObject(env, fc, fi, (jint)max) : NULL;
    jobjectArray filters = len ? (*env)->NewObjectArray(env, chars[0] ? 2 : 1, ic, len) : NULL;
    if (filters && chars[0]) {           /* only the field's characters (DigitsKeyListener is an InputFilter too) */
        jclass dc = (*env)->FindClass(env, "android/text/method/DigitsKeyListener");
        jmethodID gi = dc ? (*env)->GetStaticMethodID(env, dc, "getInstance", "(Ljava/lang/String;)Landroid/text/method/DigitsKeyListener;") : NULL;
        jstring acc = gi ? (*env)->NewStringUTF(env, chars) : NULL;
        jobject dk = acc ? (*env)->CallStaticObjectMethod(env, dc, gi, acc) : NULL;
        if (jx(env)) dk = NULL;
        if (dk) (*env)->SetObjectArrayElement(env, filters, 1, dk);
        else filters = (*env)->NewObjectArray(env, 1, ic, len);   /* ui_text drops the rest itself */
    }
    int ok = !jx(env) && it && io && sf && ac && lo && filters;
    if (ok) { (*env)->CallVoidMethod(env, s->et, sf, filters); ok = !jx(env); }
    /* TYPE_CLASS_TEXT, single line; a password: VISIBLE_PASSWORD (no suggestions, nothing
       learnt; visible, as the game shows what is typed) */
    if (ok) { (*env)->CallVoidMethod(env, s->et, it, (jint)(secret ? 0x91 : 0x01)); ok = !jx(env); }
    /* SEND (the message) or GO, which TextView turns into the Enter key; NO_FULLSCREEN and
       NO_EXTRACT_UI: the game stays in sight above the keyboard in landscape; a password:
       NO_PERSONALIZED_LEARNING */
    if (ok) {
        (*env)->CallVoidMethod(env, s->et, io, (jint)((kind == 2 ? 4 : 2) | 0x2000000 | 0x10000000 | (secret ? 0x1000000 : 0)));
        ok = !jx(env);
    }
    if (ok) ok = ui_set(env, s, seed);
    if (!ok) {
        host_log("ime: cannot set up the EditText");
        ui_end(env, s);                  /* an EditText from the field before leaves the window too */
        return 0;
    }
    if (attached) {
        jobject imm = ime_imm(env, s->act);
        jmethodID ri = imm ? jm(env, "android/view/inputmethod/InputMethodManager", "restartInput", "(Landroid/view/View;)V") : NULL;
        if (ri) (*env)->CallVoidMethod(env, imm, ri, s->et);
        jx(env);
    } else {
        (*env)->CallVoidMethod(env, s->act, ac, s->et, lp);
        if (!jx(env)) (*env)->CallVoidMethod(env, s->et, lo, 0, 0, 1, 1);   /* a size now: no focus for a view without one */
        else ok = 0;
        if (jx(env)) ok = 0;
        if (!ok) {
            host_log("ime: the EditText did not join the window");
            ui_end(env, s);
            return 0;
        }
    }
    pthread_mutex_lock(&ime_mu);
    s->ui_session = session;             /* on_input passes typing keys to it from now on (ime_types) */
    pthread_mutex_unlock(&ime_mu);
    return 1;
}

/* UI thread: the EditText starts again from seed without an edit (a key reached the field
 * directly: moved its cursor, sent it, changed the game's own field): later edits start from the
 * field as it is then */
static void ui_seed(JNIEnv *env, ime_slot *s, const char *seed) {
    ui_set(env, s, seed);
    jobject imm = ime_imm(env, s->act);
    jmethodID ri = imm ? jm(env, "android/view/inputmethod/InputMethodManager", "restartInput", "(Landroid/view/View;)V") : NULL;
    if (ri) (*env)->CallVoidMethod(env, imm, ri, s->et);   /* the keyboard drops the word it was composing */
    jx(env);
}

/* Ime.run(), UI thread: does what the game thread asked for */
static void JNICALL ime_run(JNIEnv *env, jobject self) {
    ime_slot *s = ime_find(env, self);
    if (!s) return;
    char chars[sizeof s->chars], seed[sizeof s->seed];
    pthread_mutex_lock(&ime_mu);
    int want = s->want, kind = s->kind, max = s->max_len, secret = s->secret, show = s->show, reset = s->reset;
    memcpy(chars, s->chars, sizeof chars);
    memcpy(seed, s->seed, sizeof seed);
    s->show = s->reset = s->posted = 0;
    pthread_mutex_unlock(&ime_mu);
    if ((*env)->PushLocalFrame(env, 64) < 0) { jx(env); return; }
    if (want != s->et_session) {
        if (want) show = ui_start(env, s, want, kind, max, secret, chars, seed);
        else ui_end(env, s);
    } else if (want && reset) ui_seed(env, s, seed);
    if (want && show && s->et_session) ui_show(env, s);
    jx(env);
    (*env)->PopLocalFrame(env, NULL);
}

/* Ime.afterTextChanged(Editable), UI thread: the EditText's text changed (the keyboard, a key it
 * typed, paste): see ui_text */
static void JNICALL ime_after(JNIEnv *env, jobject self, jobject text) {
    ime_slot *s = ime_find(env, self);
    if (!s || !s->et_session || !text) return;
    if ((*env)->PushLocalFrame(env, 8) < 0) { jx(env); return; }
    ui_text(env, s, text);
    jx(env);
    (*env)->PopLocalFrame(env, NULL);
}

static void JNICALL ime_nothing(JNIEnv *env, jobject self, jobject text, jint a, jint b, jint c) {
    (void)env; (void)self; (void)text; (void)a; (void)b; (void)c;
}

/* android_main's thread, engine lock held: a's Ime object, from the APK's class loader (this
 * thread's FindClass sees only the system's classes) */
static void ime_init(activity *a) {
    static int registered, slots;
    JNIEnv *env = a->env;
    if (!env || slots == IME_SLOTS) return;
    if ((*env)->PushLocalFrame(env, 16) < 0) { jx(env); return; }
    jobject act = a->app->activity->clazz;
    jmethodID gl = jm(env, "android/content/Context", "getClassLoader", "()Ljava/lang/ClassLoader;");
    jobject loader = gl ? (*env)->CallObjectMethod(env, act, gl) : NULL;
    jmethodID lc = loader && !jx(env) ? jm(env, "java/lang/ClassLoader", "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;") : NULL;
    jstring name = lc ? (*env)->NewStringUTF(env, IME_CLASS) : NULL;
    jclass cls = name ? (jclass)(*env)->CallObjectMethod(env, loader, lc, name) : NULL;
    if (jx(env)) cls = NULL;
    if (cls && !registered) {
        static const JNINativeMethod m[] = {
            {"run", "()V", (void *)ime_run},
            {"beforeTextChanged", "(Ljava/lang/CharSequence;III)V", (void *)ime_nothing},
            {"onTextChanged", "(Ljava/lang/CharSequence;III)V", (void *)ime_nothing},
            {"afterTextChanged", "(Landroid/text/Editable;)V", (void *)ime_after},
        };
        registered = (*env)->RegisterNatives(env, cls, m, 4) == JNI_OK;
        jx(env);
    }
    jobject obj = cls && registered ? (*env)->AllocObject(env, cls) : NULL;
    if (jx(env)) obj = NULL;
    if (obj) {
        ime_slot *s = &ime_slots[slots++];
        s->obj = (*env)->NewGlobalRef(env, obj);
        s->act = (*env)->NewGlobalRef(env, act);
        pthread_mutex_lock(&ime_mu);
        s->used = 1;
        pthread_mutex_unlock(&ime_mu);
        a->ims = s;
    } else host_log("ime: no %s: the soft keyboard sends keys only", IME_CLASS);
    (*env)->PopLocalFrame(env, NULL);
}

/* game thread (env its own), engine lock held: run() goes to the UI thread, unless one is on
 * its way (it reads what is asked when it runs) */
static void ime_post(JNIEnv *env, ime_slot *s) {
    pthread_mutex_lock(&ime_mu);
    int post = !s->posted;
    s->posted = 1;
    pthread_mutex_unlock(&ime_mu);
    if (!post) return;
    int ok = 0;
    if ((*env)->PushLocalFrame(env, 4) == 0) {
        jmethodID ru = jm(env, "android/app/Activity", "runOnUiThread", "(Ljava/lang/Runnable;)V");
        if (ru) (*env)->CallVoidMethod(env, s->act, ru, s->obj);
        ok = ru && !jx(env);
        (*env)->PopLocalFrame(env, NULL);
    }
    if (!ok) {
        jx(env);
        host_log("ime: cannot reach the UI thread");
        pthread_mutex_lock(&ime_mu);
        s->posted = 0;
        pthread_mutex_unlock(&ime_mu);
    }
}

/* game thread: the text of the game's own field when it is open, "" otherwise (an engine field's
 * text cannot be read: its EditText starts empty) */
static const char *ime_field_text(void) {
    const rg_field *f = rg_field_now();
    const char *t = f && f->text ? f->text() : NULL;
    return t ? t : "";
}

/* game thread: a new session for a field of this kind (0: none, the EditText goes); the game's own
 * field (3) tells how many characters it takes, which, whether it is a password, and its text */
static void ime_session(JNIEnv *env, ime_slot *s, int kind) {
    static int sessions;
    const rg_field *f = kind == 3 ? rg_field_now() : NULL;
    const char *seed = ime_field_text();
    pthread_mutex_lock(&ime_mu);
    s->want = kind ? ++sessions : 0;
    s->kind = kind;
    s->max_len = f && f->max > 0 && f->max < IME_TEXT ? f->max : IME_TEXT;
    s->secret = f && f->secret;
    snprintf(s->chars, sizeof s->chars, "%s", f && f->chars ? f->chars : "");
    snprintf(s->seed, sizeof s->seed, "%s", f ? seed : "");
    s->show = kind != 0;
    s->reset = 0;
    pthread_mutex_unlock(&ime_mu);
    ime_post(env, s);
}

/* game thread: the keyboard again (show) and/or the EditText started again (reset) because a key
 * reached the field directly: an engine field's EditText empty (only if it holds text), the game's
 * own field's from its text as that key left it (so call this after the key) */
static void ime_ask(activity *a, int show, int reset) {
    ime_slot *s = a->ims;
    if (!s) return;
    const char *t = ime_field_text();
    pthread_mutex_lock(&ime_mu);
    int on = s->want != 0;
    reset = reset && on && (s->kind == 3 || s->ui_len > 0);
    if (reset) snprintf(s->seed, sizeof s->seed, "%s", s->kind == 3 ? t : "");
    s->show |= show && on;
    s->reset |= reset;
    pthread_mutex_unlock(&ime_mu);
    if (on && (show || reset)) ime_post(a->env, s);
}

/* ime_mu held: the EditText of the field that has the focus has the window's focus, so the
 * keyboard app sees every key before on_input does */
static int ime_on(const ime_slot *s) {
    return s->want && s->ui_session == s->want && s->ui_focused;
}

/* game thread: the same, the lock taken here */
static int ime_keys(activity *a) {
    ime_slot *s = a->ims;
    if (!s) return 0;
    pthread_mutex_lock(&ime_mu);
    int on = ime_on(s);
    pthread_mutex_unlock(&ime_mu);
    return on;
}

/* game thread: whether the EditText types key event ev (on_input passes it on to it): what
 * types a character, a dead key, a keyboard's modifiers (Ctrl+V pastes, Ctrl+A selects: Ctrl is
 * not the game's Action/OK here, which would answer a password prompt before the V) and Del while
 * it holds text. Del with nothing there (the field's text from before), Forward Del, Enter, the
 * arrows, Back and the gamepad (its A is still OK) go to the field as keys. */
static int ime_types(activity *a, int code, const AInputEvent *ev) {
    ime_slot *s = a->ims;
    if (!s) return 0;
    pthread_mutex_lock(&ime_mu);
    int on = ime_on(s), len = s->ui_len;
    pthread_mutex_unlock(&ime_mu);
    if (!on) return 0;
    if (code == AKEYCODE_DEL) return len > 0;
    if (code == AKEYCODE_FORWARD_DEL || code == AKEYCODE_NUMPAD_ENTER) return 0;
    if ((code >= AKEYCODE_A && code <= AKEYCODE_Z) || (code >= AKEYCODE_0 && code <= AKEYCODE_9) || code == AKEYCODE_SPACE) return 1;
    if (code == AKEYCODE_CTRL_LEFT || code == AKEYCODE_CTRL_RIGHT || code == AKEYCODE_META_LEFT ||
        code == AKEYCODE_META_RIGHT || code == AKEYCODE_ALT_LEFT || code == AKEYCODE_ALT_RIGHT) return 1;
    if (map_key(code)) return 0;         /* the d-pad, Enter, Back, the gamepad */
    return key_get(a->env, ev) != 0;     /* punctuation, the numpad, AltGr, a dead key */
}

/* The soft keyboard follows the text fields (the engine's, the game's own): asked for when one
 * gets the focus, sent away when none has it; with the Ime class a field of another kind, or the
 * game's own field opened again (rg_field_serial), gets a new session (its own keyboard options,
 * the EditText started from the field's text). While it is up the image moves up, so the field
 * stays in sight above it: by the rows it covers, at most until the message dialog's top reaches
 * the screen's (the game's own fields are drawn below that line); the touch controls are off. A
 * field that keeps the focus after the player closed the keyboard (Back) gets it again with a tap
 * on the game. The keyboard's text goes to the field here, a few edits a step (ime_drain). Engine
 * lock held, after an engine step. */
static void ime_follow(activity *a) {
    int kind = rg_text_field(), tf = kind != 0;
    unsigned serial = kind == 3 ? rg_field_serial() : 0;
    if (a->ims) {
        if (kind != a->ime_kind || serial != a->ime_serial) {
            ime_session(a->env, a->ims, kind);
            host_log("ime: %s (field kind %d)", kind ? "text input" : "no text input", kind);
        } else if (tf && (ime_tap || !a->ime)) ime_ask(a, 1, 0);   /* a tap, or the focus back */
        a->ime_kind = kind;
        a->ime_serial = serial;
        a->ime = tf;
    } else if (tf != a->ime || (tf && ime_tap)) {
        int ok = ime_request(a, tf);
        host_log("ime: %s the soft keyboard (%s)", tf ? "show" : "hide", ok ? "accepted" : "not accepted");
        a->ime = tf;
    }
    ime_tap = 0;
    ime_drain(a, 32);
    static uint64_t polled;
    uint64_t now = mono_ms();
    if ((!tf && !kb) || now - polled < 100) return;
    polled = now;
    int h = 0, c = ime_cover(a, &h);
    /* over 15 % of the window: the keyboard (the navigation bar alone covers less) */
    int k = c > 0 && c * 100 > h * 15 ? (int)((int64_t)c * BH / h) : 0;
    int l = k > LIFT_MAX ? LIFT_MAX : k;
    if (l == lift && k == kb) return;
    if (k && !kb) {                           /* it came up: what the touch controls hold is let go */
        for (int i = 0; i < NB; i++) if (buttons[i].down) press(i, 0);
        for (int i = 0; i < 16; i++) pointer_button[i] = -1;
    }
    if (!k != !kb) host_log("ime: keyboard %s (%d of %d rows)", k ? "up" : "down", c, h);
    kb = k;
    lift = l;
    dirty = 1;
}

/* ------------------------------------------------------------------ input */
static int map_key(int32_t code) {
    switch (code) {
    case AKEYCODE_DPAD_UP: case AKEYCODE_W: return K_UP;
    case AKEYCODE_DPAD_DOWN: case AKEYCODE_S: return K_DOWN;
    case AKEYCODE_DPAD_LEFT: case AKEYCODE_A: return K_LEFT;
    case AKEYCODE_DPAD_RIGHT: case AKEYCODE_D: return K_RIGHT;
    case AKEYCODE_BUTTON_A: case AKEYCODE_DPAD_CENTER: case AKEYCODE_CTRL_LEFT: case AKEYCODE_CTRL_RIGHT:
    case AKEYCODE_SPACE: case AKEYCODE_BUTTON_R1: return K_CTRL;
    case AKEYCODE_BUTTON_START: case AKEYCODE_ENTER: case AKEYCODE_BUTTON_X: case AKEYCODE_BUTTON_L1: return K_ENTER;
    case AKEYCODE_BUTTON_B: case AKEYCODE_BACK: case AKEYCODE_ESCAPE: case AKEYCODE_BUTTON_SELECT: return K_ESC;
    default: return 0;
    }
}

/* A key pressed while one of the engine's text fields has the focus types, as on the desktop:
 * letters, digits and Space reach the engine with their AWT key code and the character they
 * type, Del deletes before the cursor (AWT Backspace 8) and Forward Del at it (Delete 127); other
 * keys that type a character (punctuation, the numpad, AltGr) send only that (rg_key_text).
 * The rest (d-pad, Enter, Back, gamepad buttons) act as always. 0: not a typing key. */
static int text_key(int32_t code) {
    if (code >= AKEYCODE_A && code <= AKEYCODE_Z) return 'A' + (code - AKEYCODE_A);
    if (code >= AKEYCODE_0 && code <= AKEYCODE_9) return '0' + (code - AKEYCODE_0);
    if (code == AKEYCODE_SPACE) return 32;
    if (code == AKEYCODE_DEL) return 8;
    if (code == AKEYCODE_FORWARD_DEL) return 127;
    return 0;
}

#define NHELD 512
static int held[NHELD];                  /* per Android key code: the AWT key its press holds (-1: a tap already
                                         * released, -2: the EditText typed it, -3: a tap whose repeats tap again) */

/* The engine holds a key press back for one step when no character came with it (0x10001be0
 * waits for its keyTyped), but not the release: a release sent in the same step reaches the
 * engine first, and the key then stays down for it (in a text field the editor repeats a held
 * Backspace, 0x100e2f20, until the text is gone). A soft keyboard sends a key's press and release
 * at the same moment, so a release waits until two engine steps have run since its press. */
#define NLATE 32
static struct { int key; unsigned due; } late[NLATE];   /* releases waiting for their engine step */
static int nlate;
static unsigned steps;                   /* engine steps run (rg_tick) */
static unsigned press_step[256];         /* per AWT key: the step its last press went in */

static void key_down(int k) {
    rg_key(1, k);
    press_step[k & 255] = steps;
}

static void key_up(int k) {
    unsigned due = press_step[k & 255] + 2;
    if ((int)(steps - due) >= 0) { rg_key(0, k); return; }
    if (nlate == NLATE) {                /* full (cannot happen with two hands): the oldest goes now */
        rg_key(0, late[0].key);
        memmove(late, late + 1, sizeof late[0] * --nlate);
    }
    late[nlate].key = k;
    late[nlate++].due = due;
}

/* after each engine step: the releases whose time has come, in their order */
static void late_keys(void) {
    steps++;
    int n = 0;
    for (int i = 0; i < nlate; i++) {
        if ((int)(steps - late[i].due) >= 0) rg_key(0, late[i].key);
        else late[n++] = late[i];
    }
    nlate = n;
}

/* Enter in a text field (typing: rg_text_field()); the message dialog takes Enter only on Send,
 * so Up goes there, and Enter follows after the next engine step (send_pending) */
static void enter_key(int typing) {
    if (typing == 2) {
        key_down(K_UP);
        key_up(K_UP);
        send_pending = 1;
    } else {
        key_down(K_ENTER);
        key_up(K_ENTER);
    }
}

/* Engine lock held: up to max (0: all) of the EditText's edits go to the field that has the focus,
 * in their order. A character is a tap of a key with it (rg_key_text), a Backspace the AWT
 * Backspace with its keyTyped '\b' as AWT sent it: a press with a character is not held back a
 * step (0x10001be0), so it keeps its place among the characters and its release can follow at
 * once. Edits of an earlier session, or with no field to take them, are dropped. */
static void ime_drain(activity *a, int max) {
    ime_slot *s = a->ims;
    if (!s) return;
    int typing = booted ? rg_text_field() : 0;
    for (int n = 0; !max || n < max; n++) {
        pthread_mutex_lock(&ime_mu);
        int have = s->op_r != s->op_w, op = 0, ok = 0, lost = s->lost;
        if (have) {
            ok = s->want && s->ops[s->op_r % IME_OPS].session == s->want;
            op = s->ops[s->op_r % IME_OPS].op;
            s->op_r++;
        }
        s->lost = 0;
        pthread_mutex_unlock(&ime_mu);
        if (lost) host_log("ime: %d edits lost", lost);
        if (!have) return;
        if (!ok || !typing) continue;
        if (op == 8) {
            rg_key(1, 8);
            rg_key_char(8);
            rg_key(0, 8);
        } else if (op == 10) {
            /* sent or answered: what was typed after the Enter (the rest of a pasted text) would
               go to whatever has the focus next, so it goes nowhere, and the EditText starts
               again from the field */
            enter_key(typing);
            pthread_mutex_lock(&ime_mu);
            s->op_r = s->op_w;
            pthread_mutex_unlock(&ime_mu);
            ime_ask(a, 0, 1);
            return;
        } else rg_key_text(op);
    }
}

/* engine lock held (see android_main) */
static int32_t on_input(struct android_app *app, AInputEvent *ev) {
    activity *a = (activity *)app->userData;
    if (a != owner) return 0;            /* another activity drives the engine */
    int type = AInputEvent_getType(ev);
    if (type == AINPUT_EVENT_TYPE_KEY) {
        int code = AKeyEvent_getKeyCode(ev), action = AKeyEvent_getAction(ev);
        if (code <= 0 || code >= NHELD) return 0;
        if (action == AKEY_EVENT_ACTION_UP) {     /* releases what its press pressed, whatever has the focus now */
            int k = held[code];
            held[code] = 0;
            if (k == -2) return 0;               /* the EditText typed it: its release is the EditText's too */
            if (k > 0) key_up(k);
            return k || map_key(code);
        }
        if (action != AKEY_EVENT_ACTION_DOWN) return map_key(code) != 0;
        if (AKeyEvent_getRepeatCount(ev) > 0 && held[code] != -3) return held[code] == -2 ? 0 : held[code] || map_key(code);
        int typing = booted ? rg_text_field() : 0;
        int soft = AInputEvent_getDeviceId(ev) == -1 || (AKeyEvent_getFlags(ev) & AKEY_EVENT_FLAG_SOFT_KEYBOARD);
        if (typing) {
            ime_drain(a, 0);             /* what the EditText has typed comes first (Send after the words) */
            if (code == AKEYCODE_TAB) {  /* it would move the focus off the EditText: the keyboard would type into nothing */
                held[code] = -1;
                return 1;
            }
            if (ime_types(a, code, ev)) {
                held[code] = -2;         /* the EditText types it: dead keys, Ctrl+V, the layout's characters */
                if (!soft) { controls_visible = 0; last_pad_input = mono_ms(); }
                return 0;
            }
        }
        int k = typing ? text_key(code) : 0, ch = 0;
        if (typing && (code == AKEYCODE_ENTER || code == AKEYCODE_NUMPAD_ENTER)) {
            if (typing == 2) {           /* the message dialog takes Enter only on Send: Up goes there */
                enter_key(typing);
                ime_ask(a, 0, 1);        /* the message is sent: the EditText starts empty again */
                held[code] = -1;
                return 1;
            }
            k = K_ENTER;
        } else if (typing && !k && !map_key(code)) {
            ch = plain_char(key_char(a->env, ev));
            if (!ch) return 0;           /* types nothing the engine can show: the system's */
            rg_key_text(ch);
            ime_ask(a, 0, 1);            /* typed past the EditText: it starts again from the field */
            held[code] = -1;
            return 1;
        } else if (k && k != 8 && k != 127) {
            ch = plain_char(key_char(a->env, ev));
        }
        if (!k) k = map_key(code);
        if (!k) return 0;
        if (booted) {
            key_down(k);
            if (ch) rg_key_char(ch);     /* right after its press: the engine joins the two by their time */
            held[code] = k;
            /* With the EditText focused the keyboard app gets each key first and hands its release
               back through its InputConnection, which a restart (ime_ask below) ends; it may also
               keep a release (Gboard keeps Del's while the EditText is empty). A release that does
               not come leaves the key held, and the engine's editor repeats a held Backspace or
               arrow until the text is gone. So such a key is a tap (its release follows its press,
               key_up). The system's repeats of a held Backspace, Delete or arrow tap again; not of
               Enter or Back, whose first press closes the field: the next would reach what comes
               after it. */
            if (typing && ime_keys(a)) {
                key_up(k);
                held[code] = k == 8 || k == 127 || (k >= K_LEFT && k <= K_DOWN) ? -3 : -1;
            }
        }
        /* a key that reached the field itself (moved its cursor, edited at it, answered a password
           prompt that may open again): the EditText no longer stands for the field's text before
           the cursor, so it starts again (from the game's own field's text as the key left it) */
        if (typing) ime_ask(a, 0, 1);
        /* a soft keyboard's keys are typing, not a gamepad: the touch controls stay */
        if (code != AKEYCODE_BACK && !(typing && soft)) { controls_visible = 0; last_pad_input = mono_ms(); }
        return 1;
    }
    if (type == AINPUT_EVENT_TYPE_MOTION) {
        int src = AInputEvent_getSource(ev);
        if (src & AINPUT_SOURCE_JOYSTICK) {     /* analog stick / hat as d-pad */
            float hx = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_HAT_X, 0);
            float hy = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_HAT_Y, 0);
            float sx = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_X, 0);
            float sy = AMotionEvent_getAxisValue(ev, AMOTION_EVENT_AXIS_Y, 0);
            float x = fabsf(hx) > fabsf(sx) ? hx : sx, y = fabsf(hy) > fabsf(sy) ? hy : sy;
            press(2, x < -0.5f); press(3, x > 0.5f); press(0, y < -0.5f); press(1, y > 0.5f);
            controls_visible = 0;
            last_pad_input = mono_ms();
            return 1;
        }
        if (!window) return 0;
        if (kb) return 1;                       /* the soft keyboard is up: no touch controls (let go when it came up) */
        controls_visible = 1;
        int action = AMotionEvent_getAction(ev);
        int masked = action & AMOTION_EVENT_ACTION_MASK;
        int idx = (action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
        int ww = ANativeWindow_getWidth(window), wh = ANativeWindow_getHeight(window);
        size_t n = AMotionEvent_getPointerCount(ev);
        if (masked == AMOTION_EVENT_ACTION_DOWN && booted) {   /* a tap on the game in a text field: the keyboard again */
            float x = AMotionEvent_getX(ev, 0) * bw / ww, y = AMotionEvent_getY(ev, 0) * BH / wh;
            if (hit(x, y) < 0 && hit_softkeys(x, y) < 0 && rg_text_field()) ime_tap = 1;
        }
#ifdef RG_DIAG
        {
            float dx = AMotionEvent_getX(ev, 0) * bw / ww, dy = AMotionEvent_getY(ev, 0) * BH / wh;
            dg.events++;
            dg.act = masked;
            dg.tool = AMotionEvent_getToolType(ev, 0);
            dg.x = dx; dg.y = dy;
            if (masked == AMOTION_EVENT_ACTION_HOVER_ENTER || masked == AMOTION_EVENT_ACTION_HOVER_MOVE ||
                masked == AMOTION_EVENT_ACTION_HOVER_EXIT) dg.hovers++;
            if (masked == AMOTION_EVENT_ACTION_CANCEL) dg.cancels++;
            if (masked == AMOTION_EVENT_ACTION_DOWN && dg.show && dx >= dg_x() && dx < dg_x() + dg_w() && dy < 8 + dg_h() && hit(dx, dy) < 0) {
                dg.show = 0;                       /* tap the overlay to hide it; tap its corner to bring it back */
            } else if (masked == AMOTION_EVENT_ACTION_DOWN && !dg.show && dx < game_x + 120 && dy < 120 && hit(dx, dy) < 0) {
                dg.show = 1;
            }
            if (masked != AMOTION_EVENT_ACTION_MOVE && masked != AMOTION_EVENT_ACTION_HOVER_MOVE)
                host_log("diag: act=%d tool=%d x=%d y=%d btn=%d n=%d", masked, dg.tool, (int)dx, (int)dy, hit(dx, dy), (int)n);
            dirty = 1;
        }
#endif
        for (size_t i = 0; i < n; i++) {
            int id = AMotionEvent_getPointerId(ev, i) & 15;
            float x = AMotionEvent_getX(ev, i) * bw / ww, y = AMotionEvent_getY(ev, i) * BH / wh;
            int up = (masked == AMOTION_EVENT_ACTION_UP || masked == AMOTION_EVENT_ACTION_CANCEL) ||
                     (masked == AMOTION_EVENT_ACTION_POINTER_UP && (int)i == idx);
            int b = up ? -1 : hit(x, y);
            if (b < 0 && !up && (masked == AMOTION_EVENT_ACTION_DOWN || masked == AMOTION_EVENT_ACTION_POINTER_DOWN) && (int)i == idx)
                b = hit_softkeys(x, y);
            if (b < 0 && !up && pointer_button[id] >= 4) b = pointer_button[id];   /* keep holding Action etc. */
            if (pointer_button[id] != b) {
                if (pointer_button[id] >= 0) press(pointer_button[id], 0);
                pointer_button[id] = b;
                if (b >= 0) press(b, 1);
            }
        }
#ifdef RG_DIAG
        dg.last_btn = pointer_button[AMotionEvent_getPointerId(ev, 0) & 15];
#endif
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ lifecycle */
/* (which activity drives the engine: see "engine ownership" above) */
static char data_dir[512];

/* engine lock held: the owner stops driving the engine; what it holds down is released */
static void let_go(void) {
    focused = 0;
    set_paused(1);
    audio_stop();
    for (int i = 0; i < NB; i++) if (buttons[i].down) press(i, 0);
    drop_release();
    for (int i = 0; i < 16; i++) pointer_button[i] = -1;
    window = NULL;
}

/* engine lock held: the engine moves to activity a (its window, focus and input) */
static void adopt(activity *a) {
    if (owner == a) return;
    if (owner) {
        host_log("engine: moves from activity %p to %p", (void *)owner->app->activity, (void *)a->app->activity);
        if (owner->ims && owner->ime_kind && a->env) ime_session(a->env, owner->ims, 0);   /* its EditText goes */
        owner->ime_kind = owner->ime = 0;
        owner->ime_serial = 0;
        let_go();
    }
    owner = a;
    window = a->app->window;
    focused = a->focused;
    if (window) setup_window();
    if (booted && focused) { audio_start(); set_paused(0); }
    ALooper_wake(a->app->looper);        /* its thread may be waiting for events, not running frames */
}

/* engine lock held: activity a is being destroyed (its android_main returns after this) */
static void leave(activity *a) {
    for (activity **p = &acts; *p; p = &(*p)->next)
        if (*p == a) { *p = a->next; break; }
    if (owner != a) return;
    if (!acts || quitting) {
        /* The engine and runtime keep their state in process-wide globals and cannot be
         * re-initialised, so a process that outlives its last activity would relaunch into the
         * dead engine. Take the process down with the activity (exit flushes saves). */
        audio_stop();
        exit(0);
    }
    adopt(acts);                         /* the newest activity still running */
}

/* engine lock held (see android_main) */
static void on_cmd(struct android_app *app, int32_t cmd) {
    activity *a = (activity *)app->userData;
    if (cmd == APP_CMD_GAINED_FOCUS) { a->focused = 1; a->ime = 0; }   /* back: a focused text field gets its keyboard again */
    if (cmd == APP_CMD_LOST_FOCUS || cmd == APP_CMD_PAUSE) a->focused = 0;
    if (a != owner && (cmd == APP_CMD_GAINED_FOCUS || (cmd == APP_CMD_INIT_WINDOW && !window))) adopt(a);
    if (a != owner) return;              /* the engine is another activity's */
    switch (cmd) {
    case APP_CMD_INIT_WINDOW:
        window = app->window;
        setup_window();
        break;
    case APP_CMD_TERM_WINDOW:
        window = NULL;
        break;
    case APP_CMD_GAINED_FOCUS:
        focused = 1;
        if (booted) { audio_start(); set_paused(0); }
        break;
    case APP_CMD_LOST_FOCUS:
    case APP_CMD_PAUSE:
        focused = 0;
        set_paused(1);
        audio_stop();
        for (int i = 0; i < NB; i++) if (buttons[i].down) press(i, 0);
        drop_release();
        break;
    case APP_CMD_WINDOW_RESIZED:
    case APP_CMD_CONFIG_CHANGED:
        if (window) setup_window();
        break;
    }
}

static char cfg_server[200] = "auto", cfg_nick[32];
static char cfg_pw[16];                /* the hosted games' password ("" none), as rg_host_password keeps it */
static int cfg_players = 2;
static int cfg_net_debug;              /* net_debug=1: RT_NET_DEBUG (an app has no environment to set it in) */
static char cfg_resume[1600];          /* the resume tokens (engine.h rg_net_resume): a secret, like the password */
static int cfg_resume_gen;             /* rg_net_resume's number when cfg_resume was saved */

static void save_config(void) {
    /* written beside it and renamed over it: a kill while writing (the resume tokens are saved when
     * a match starts) leaves the old file, not half of one */
    char path[600], tmp[610];
    snprintf(path, sizeof path, "%s/../revived.ini", data_dir);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    FILE *f = fopen(tmp, "w");
    if (f) {
        fprintf(f, "server=%s\nnickname=%s\nhost_players=%d\nhost_password=%s\nresume=%s\n%s", cfg_server, cfg_nick, cfg_players, cfg_pw,
                cfg_resume, cfg_net_debug ? "net_debug=1\n" : "");
        if (fclose(f) == 0) rename(tmp, path);
        else unlink(tmp);
    }
}

static void read_config(void) {
    /* files/../revived.ini: server=auto|online|lan|ws://host:port/ws, nickname=Name, host_players=2..4,
     * host_password=LETTERS (the hosted games' password, empty none: the app's own storage),
     * resume=… (the way back into a match after a restart: rg_net_set_resume), net_debug=1
     * (network traces in the log) */
    char path[600], line[1700], *server = cfg_server, *nick = cfg_nick;
    snprintf(path, sizeof path, "%s/../revived.ini", data_dir);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "server=", 7)) snprintf(server, sizeof cfg_server, "%s", line + 7);
        if (!strncmp(line, "nickname=", 9)) snprintf(nick, sizeof cfg_nick, "%s", line + 9);
        if (!strncmp(line, "host_players=", 13)) cfg_players = atoi(line + 13);
        if (!strncmp(line, "host_password=", 14)) snprintf(cfg_pw, sizeof cfg_pw, "%s", line + 14);
        if (!strncmp(line, "resume=", 7)) snprintf(cfg_resume, sizeof cfg_resume, "%s", line + 7);
        if (!strcmp(line, "net_debug=1")) { cfg_net_debug = 1; setenv("RT_NET_DEBUG", "1", 1); }
    }
    if (f) fclose(f);
    if (!nick[0]) {
        srand((unsigned)mono_ms());
        snprintf(nick, sizeof cfg_nick, "Droid%04d", rand() % 9000 + 1000);
        save_config();
    }
    rg_net_configure(server, nick);
    rg_net_set_resume(cfg_resume);
    cfg_resume_gen = rg_net_resume(cfg_resume, sizeof cfg_resume);   /* as the game keeps them (old ones gone) */
    rg_host_configure(cfg_players, -2);
    rg_host_set_password(cfg_pw);
    snprintf(cfg_pw, sizeof cfg_pw, "%s", rg_host_password());   /* as the game keeps it */
    host_log("online: %s as %s", server, nick);
}

/* Installs the data and boots the engine. Runs on the owner's thread without the engine lock,
 * since it takes a while and the other activities' threads must keep answering the UI thread
 * meanwhile; `booting` keeps it the only boot in the process, and nothing calls into the engine
 * until `booted` is set. */
static void boot(struct android_app *app) {
    if (!install_data(app->activity->assetManager, data_dir, RG_DATA_STAMP))
        host_fatal("could not install the game data (APK assets missing, or no storage space)");
    read_config();
    char dll[600];
    snprintf(dll, sizeof dll, "%s/ResetGeneration-Win32-Web.dll", data_dir);
    if (!rg_init(dll, data_dir, GW, GH, "en")) host_fatal("engine failed to start");
}

/* engine lock held: a's thread runs frames (or the boot) instead of waiting for events */
static int wants_frames(activity *a) {
    return owner == a && window && (booted ? focused : !booting);
}

void android_main(struct android_app *app) {
    activity self = {app, 0, NULL};
    app->userData = &self;
    app->onAppCmd = on_cmd;
    app->onInputEvent = on_input;
    ANativeActivity_setWindowFlags(app->activity, AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_FULLSCREEN, 0);
    /* JNI for text input (key characters, the soft keyboard): attached for the thread's lifetime,
     * detached before android_main returns (ART aborts on a thread that exits attached) */
    JavaVM *vm = app->activity->vm;
    if ((*vm)->AttachCurrentThread(vm, &self.env, NULL) != JNI_OK) self.env = NULL;
    engine_lock();
    ime_init(&self);
    self.next = acts;
    acts = &self;
    if (!owner) {                        /* the process's first activity */
        for (int i = 0; i < 16; i++) pointer_button[i] = -1;
        paused_at = mono_ms();           /* clock starts paused until the window has focus */
        snprintf(data_dir, sizeof data_dir, "%s/game", app->activity->internalDataPath);
        owner = &self;
    } else {
        host_log("engine: activity %p started while %p drives the engine (%s)", (void *)app->activity,
                 (void *)owner->app->activity, booted ? "running" : booting ? "booting" : "not booted");
    }
    engine_unlock();

    int busy = 0;
    for (;;) {
        int events;
        struct android_poll_source *src;
        while (ALooper_pollOnce(busy ? 0 : -1, NULL, &events, (void **)&src) >= 0) {
            engine_lock();
            if (src) src->process(app, src);
            if (app->destroyRequested) {
                leave(&self);            /* exits the process if this was its last activity */
                engine_unlock();
                if (self.env) (*vm)->DetachCurrentThread(vm);
                return;
            }
            busy = wants_frames(&self);
            engine_unlock();
        }
        engine_lock();
        if (owner == &self && !booted && !booting && window) {
            booting = 1;
            engine_unlock();
            boot(app);
            engine_lock();
            booting = 0;
            booted = 1;
            /* the engine may have moved to another activity meanwhile: start it there */
            if (focused) { audio_start(); set_paused(0); }
            if (owner != &self) ALooper_wake(owner->app->looper);
        }
        if (owner == &self && booted && focused && window) {
            uint64_t t0 = mono_ms();
            if (drop_pending && t0 >= drop_release_at) drop_release();
            if (!rg_tick()) { quitting = 1; ANativeActivity_finish(app->activity); }
            late_keys();
            if (send_pending) {          /* Enter in the message: Up went in a step earlier, so the engine sees it first */
                send_pending = 0;
                key_down(K_ENTER);
                key_up(K_ENTER);
            }
            if (rg_host_players() != cfg_players) { cfg_players = rg_host_players(); save_config(); }
            if (strcmp(rg_host_password(), cfg_pw)) {   /* the picker's PASSWORD row */
                snprintf(cfg_pw, sizeof cfg_pw, "%s", rg_host_password());
                save_config();
            }
            if (rg_net_resume(NULL, 0) != cfg_resume_gen) {   /* a match gave us a resume token, or one ended */
                cfg_resume_gen = rg_net_resume(cfg_resume, sizeof cfg_resume);
                save_config();
            }
            uint64_t t1 = mono_ms();
#ifdef RG_DIAG
            dg.ticks++;
            if (t1 - t0 > dg.tick_max) dg.tick_max = (unsigned)(t1 - t0);
            diag_second(t1);
#endif
            audio_pump();
            ime_follow(&self);
            if (!controls_visible && mono_ms() - last_pad_input > 30000) controls_visible = 1;
            present();
            static unsigned ticks;
            static uint64_t tick_ms, present_ms;
            tick_ms += t1 - t0;
            present_ms += mono_ms() - t1;
            if (++ticks % 1024 == 0) {
                host_log("tick %u: engine %llu ms, audio+present %llu ms per 1024 ticks, wait screen %d, "
                         "%d ms behind the frame schedule", ticks, (unsigned long long)tick_ms,
                         (unsigned long long)present_ms, rg_in_wait_screen(), rg_frame_lag_ms());
                tick_ms = present_ms = 0;
            }
        }
        busy = wants_frames(&self);
        engine_unlock();
    }
}
