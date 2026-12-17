// texstream's native half; on the game's main thread but for read_turn and read_over.
#include <windows.h>
#include "fix.h"
#include "live.h"
#include "modelstream.h"
#include "texstream.h"
#include "unpack.h"

#define HL_PRIM(name) \
    __declspec(dllexport) void *hlp_##name(const char **sign) { *sign = NULL; return (void *)name; }

static int whole; // inside a function whose result is kept
static bool arrived;

static bool tex_async(void) { return wt_live[LIVE_TEX_STREAM].value >= 0.5 && !whole; }
HL_PRIM(tex_async)

// An image without small mips: the game's empty placeholder until a thread has read it.
static bool tex_later(void) { return tex_async() && wt_in_frame(); }
HL_PRIM(tex_later)

static void tex_whole(int step) { whole += step; }
HL_PRIM(tex_whole)

static DWORD main_thread;

static bool redrawing, stays;

static void tex_frame(void) {
    whole = 0, redrawing = false, wt_frame_over(); // one that threw never stepped back
    main_thread = GetCurrentThreadId();
    wt_unpack_frame();
}
HL_PRIM(tex_frame)

// A portrait is drawn once and kept: one drawn while textures stream in waits here to be drawn again once they are in.
typedef struct {
    void *at[4096];
    int n;
} Streams;
static Streams loading, awaited;
static int begun; // reads asked for while a portrait is drawn
static ULONGLONG give_up;

static void drop(Streams *s, void *stream) {
    for (int i = 0; i < s->n; i++)
        if (s->at[i] == stream) s->at[i--] = s->at[--s->n];
}

static void keep(Streams *s, void *stream) {
    drop(s, stream);
    if (s->n < 4096) s->at[s->n++] = stream;
}

static void *cancelled; // and awaited: read again at once, with other mips, it still is

static void tex_reading(void *stream) {
    keep(&loading, stream), begun++;
    if (stream == cancelled) keep(&awaited, stream);
}
HL_PRIM(tex_reading)

static void tex_arrived(void *stream) {
    arrived = true;
    drop(&loading, stream), drop(&awaited, stream);
    give_up = GetTickCount64() + 5000; // since the last one: a hard disk can be far behind
}
HL_PRIM(tex_arrived)

static void tex_cancelled(void *stream) {
    int before = awaited.n;
    drop(&loading, stream), drop(&awaited, stream);
    cancelled = awaited.n < before ? stream : NULL;
}
HL_PRIM(tex_cancelled)

static void portrait_begin(void) { begun = 0; }
HL_PRIM(portrait_begin)

// A redraw stays on the list only for what it read itself: something else is nearly always streaming.
static bool portrait_again(void) {
    stays = false;
    if (wt_live[LIVE_TEX_STREAM].value < 0.5 || !(redrawing ? begun : loading.n)) return false;
    int first = redrawing && begun < loading.n ? loading.n - begun : 0; // keep() adds at the end
    for (int i = first; i < loading.n; i++) keep(&awaited, loading.at[i]);
    give_up = GetTickCount64() + 5000;
    stays = redrawing;
    return !redrawing;
}
HL_PRIM(portrait_again)

static bool portrait_stays(void) { return stays; }
HL_PRIM(portrait_stays)

static bool portraits_due(void) {
    if (GetTickCount64() >= give_up) awaited.n = 0; // a read that failed never arrives
    return !awaited.n;
}
HL_PRIM(portraits_due)

static void portrait_redraw(int on) { redrawing = on; }
HL_PRIM(portrait_redraw)

static bool portrait_one(void) { return wt_live[LIVE_TEX_STREAM].value >= 0.5; } // one a frame
HL_PRIM(portrait_one)

// A hard disk does one read at a time: the streaming thread's go in pieces, after the main thread's and models'.
__declspec(dllimport) void hl_blocking(bool b);
enum { QUIET_US = 20000 };
static volatile LONG main_reads;
static volatile LONG64 main_read_end, other_read;

static LONG64 now_us(void) {
    static LARGE_INTEGER hz;
    LARGE_INTEGER t;
    if (!hz.QuadPart) QueryPerformanceFrequency(&hz);
    QueryPerformanceCounter(&t);
    return t.QuadPart * 1000000 / hz.QuadPart;
}

static int read_turn(int len) {
    enum { PIECE = 1 << 20, LONGEST_US = 250000 };
    if (!main_thread || wt_live[LIVE_TEX_STREAM].value < 0.5) return len;
    if (GetCurrentThreadId() == main_thread) {
        main_reads = 1;
        return len;
    }
    hl_blocking(true);
    for (LONG64 from = now_us(), t = from; (main_reads || wt_models_reading() || t - main_read_end < QUIET_US) && t - from < LONGEST_US; t = now_us()) Sleep(1);
    hl_blocking(false);
    other_read = now_us();
    return len < PIECE ? len : PIECE;
}
HL_PRIM(read_turn)

static void read_over(void) {
    if (GetCurrentThreadId() != main_thread) {
        other_read = now_us();
        return;
    }
    main_read_end = now_us();
    main_reads = 0;
}
HL_PRIM(read_over)

bool wt_reads_quiet(void) {
    LONG64 t = now_us();
    return !main_reads && t - main_read_end >= QUIET_US && t - other_read >= QUIET_US;
}

static void stream_lost(int at, int of) {
    static int times;
    int n = ++times;
    while (n % 10 == 0) n /= 10;
    if (n == 1) wt_log("texstream: slot %d of %d in the game's list of streams was empty, dropped: %d times now", at, of, times);
}
HL_PRIM(stream_lost)

bool wt_tex_take(void) {
    bool was = arrived;
    arrived = false;
    return was;
}
