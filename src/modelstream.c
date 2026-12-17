// modelstream's native half: a model is not drawn until a thread has read its part of the pak, so that the game's own load
// right after finds it in Windows' file cache. Every model made is read ahead the same way, by a second thread.
#include <windows.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include "filecache.h"
#include "fix.h"
#include "live.h"
#include "modelstream.h"
#include "texstream.h"

#define HL_PRIM(name) \
    __declspec(dllexport) void *hlp_##name(const char **sign) { *sign = NULL; return (void *)name; }

enum { WANTS = 4096, KNOWN = 1 << 14, PAKS = 16, PIECE = 1 << 20, TURN_MS = 5, LIFTED_FRAMES = 6 }; // units put their hair on in the fifth

typedef struct {
    uint64_t at;
    int64_t since;
    double late; // ms, once it is in
    uint32_t size;
    int pak;
    bool in;
} Want;

static Want wants[WANTS]; // in the order asked for
static int nwants;
static HANDLE files[PAKS], wake;

typedef struct {
    uint64_t at;
    uint32_t size;
    int pak;
} Known;

static Known known[KNOWN]; // a stack
static volatile int nknown;
static volatile uint32_t left; // of the one being read
static HANDLE files_ahead[PAKS], turn;
static SRWLOCK lock = SRWLOCK_INIT;
static volatile bool reading, arrived;
static __thread int pak;

// Only while the game draws its 3D scene: static shadow maps and portraits, drawn once and kept, are drawn apart from it.
static volatile bool drawing;
static DWORD main_thread;
static int whole_frames = INT_MAX; // until a loading screen first lifts

static struct {
    int came;
    double late, latest; // ms
    double ahead;        // bytes
} stats;

static int64_t ticks(void) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static double ms_since(int64_t t) {
    LARGE_INTEGER hz;
    QueryPerformanceFrequency(&hz);
    return (ticks() - t) * 1000.0 / hz.QuadPart;
}

static void models_frame(int begins) {
    main_thread = GetCurrentThreadId();
    drawing = begins && !whole_frames;
    if (begins && whole_frames) whole_frames--;
    if (drawing && !reading && wt_live[LIVE_MODEL_STREAM].value >= 0.5 && (nknown || left)) SetEvent(turn);
}
HL_PRIM(models_frame)

// A loading screen or a fade lifts: what is seen first is all there, as without the fix.
static void screen_lifts(double to) {
    if (to < 0.5) whole_frames = LIFTED_FRAMES;
}
HL_PRIM(screen_lifts)

static Want *find(int of, uint64_t at) {
    for (int i = 0; i < nwants; i++)
        if (wants[i].at == at && wants[i].pak == of) return &wants[i];
    return NULL;
}

static void forget(int of, uint64_t at) { // the newest first: a model drawn was often just made
    for (int i = nknown; i--;) {
        if (known[i].at != at || known[i].pak != of) continue;
        memmove(known + i, known + i + 1, (--nknown - i) * sizeof *known);
        return;
    }
}

static void drop(Want *w) { memmove(w, w + 1, (char *)&wants[nwants--] - (char *)(w + 1)); }

static DWORD WINAPI reader(void *arg) {
    static uint8_t bytes[PIECE];
    for (;;) {
        Want next = {.in = true};
        AcquireSRWLockShared(&lock);
        for (int i = 0; i < nwants && next.in; i++) next = wants[i];
        ReleaseSRWLockShared(&lock);
        reading = !next.in;
        if (next.in) {
            WaitForSingleObject(wake, INFINITE);
            continue;
        }
        for (uint32_t done = 0; done < next.size; done += PIECE) {
            uint64_t at = next.at + done;
            OVERLAPPED o = {.Offset = (DWORD)at, .OffsetHigh = (DWORD)(at >> 32)};
            DWORD n;
            ReadFile(files[next.pak], bytes, next.size - done < PIECE ? next.size - done : PIECE, &n, &o); // failed: the game's own read tells
        }
        AcquireSRWLockExclusive(&lock);
        Want *w = find(next.pak, next.at);
        if (w) w->in = true, w->late = ms_since(w->since);
        ReleaseSRWLockExclusive(&lock);
    }
    return 0;
}

// A few ms each frame in play, while the game itself reads nothing: not in a load, nor before a model it waits for.
static DWORD WINAPI reader_ahead(void *arg) {
    static uint8_t bytes[PIECE];
    Known k = {0};
    for (;;) {
        WaitForSingleObject(turn, INFINITE);
        for (int64_t from = ticks(); (nknown || left) && !reading && wt_reads_quiet() && ms_since(from) < TURN_MS;) {
            if (!left) {
                AcquireSRWLockExclusive(&lock);
                if (nknown) k = known[--nknown], left = k.size; // the main thread may have forgotten the last since
                ReleaseSRWLockExclusive(&lock);
                if (!left) continue;
            }
            OVERLAPPED o = {.Offset = (DWORD)k.at, .OffsetHigh = (DWORD)(k.at >> 32)};
            DWORD piece = left < PIECE ? left : PIECE, n;
            ReadFile(files_ahead[k.pak], bytes, piece, &n, &o);
            k.at += piece, left -= piece, stats.ahead += piece;
        }
    }
    return 0;
}

static void model_pak(int number, const wchar_t *path) {
    pak = number < PAKS ? number : -1;
    if (pak < 0 || files[pak]) return;
    AcquireSRWLockExclusive(&lock);
    if (!wake) {
        wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        turn = CreateEventW(NULL, FALSE, FALSE, NULL);
        CloseHandle(CreateThread(NULL, 0, reader, NULL, 0, NULL));
        CloseHandle(CreateThread(NULL, 0, reader_ahead, NULL, 0, NULL));
    }
    if (!files[pak]) {
        files_ahead[pak] = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL); // two reads of one handle take turns
        files[pak] = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    }
    ReleaseSRWLockExclusive(&lock);
}
HL_PRIM(model_pak)

// The game made a model with this geometry of the pak just named.
static bool model_made(double from, double length) {
    if (pak < 0 || wt_live[LIVE_MODEL_STREAM].value < 0.5 || wt_filecache_holds(pak, (uint64_t)from, (uint32_t)length)) return true;
    AcquireSRWLockExclusive(&lock);
    if (nknown < KNOWN) known[nknown++] = (Known){(uint64_t)from, (uint32_t)length, pak};
    ReleaseSRWLockExclusive(&lock);
    return true;
}
HL_PRIM(model_made)

// Whether the game may load this geometry of the pak just named; if not it is asked for, and not drawn.
static bool model_ready(double from, double length) {
    uint64_t at = (uint64_t)from;
    uint32_t size = (uint32_t)length;
    if (pak < 0) return true;
    AcquireSRWLockExclusive(&lock);
    forget(pak, at); // read now, by the game or below
    ReleaseSRWLockExclusive(&lock);
    if (!drawing || wt_live[LIVE_MODEL_STREAM].value < 0.5 || wt_filecache_holds(pak, at, size)) return true;
    AcquireSRWLockExclusive(&lock);
    Want *w = find(pak, at);
    bool ready = w && w->in;
    if (!w) {
        if (nwants == WANTS) { // those that went out of view before they came
            nwants = 0;
            for (int i = 0; i < WANTS; i++)
                if (!wants[i].in) wants[nwants++] = wants[i];
        }
        if (nwants < WANTS) wants[nwants++] = (Want){.at = at, .since = ticks(), .size = size, .pak = pak}, SetEvent(wake);
        else ready = true;
    } else if (ready && GetCurrentThreadId() == main_thread) { // a draw worker leaves the load, and so the range, to it
        stats.came++, stats.late += w->late;
        if (w->late > stats.latest) stats.latest = w->late;
        drop(w), arrived = true;
    }
    ReleaseSRWLockExclusive(&lock);
    return ready;
}
HL_PRIM(model_ready)

bool wt_in_frame(void) { return drawing; }
void wt_frame_over(void) { drawing = false; }
bool wt_models_reading(void) { return reading; }

bool wt_model_take(void) {
    bool was = arrived;
    arrived = false;
    return was;
}

int wt_modelstream_stats(char *out, int size) {
    int n = snprintf(out, size, "%.0f MB read ahead, %d models to go; ", stats.ahead / 1e6, nknown);
    if (!stats.came) return n + snprintf(out + n, size - n, "none late yet");
    return n + snprintf(out + n, size - n, "%d, %.0f ms late on average, %.0f at most; %d asked for", stats.came, stats.late / stats.came, stats.latest, nwants);
}
