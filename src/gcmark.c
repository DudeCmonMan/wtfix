// libhl's search for what is in use, run beside the game; its stop starts from our marks and rechecks written pages.
#include "hlgc.h"
#include "sigscan.h"
#include "fix.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    void **cur, **end;
    int size;
} MarkStack;

typedef struct {
    int kind, pad;
    void *more, *vtable;
    uint32_t *pointers; // a bit for each word that holds one
} RunType;

typedef struct {
    int count;
    bool stopping;
    void **threads;
    void *global_lock;
} HlThreads;

static HlPage **pages;
static MarkStack *mark_stack;
static const volatile int *mark_threads, *moved_objects;
static void (*libhl_before_mark)(void), (*libhl_dispatch)(MarkStack *, bool), (*collect)(void), (*release)(void *);
static void (*stats)(double *, double *, double *);
static void **(*grow)(MarkStack *);
static void ***(*get_roots)(int *);
static HlThreads *(*get_threads)(void);
static bool (*try_acquire)(void *);

// One range for libhl's memory, so one call lists what was written; empty units keep VirtualQuery's regions small.

enum { UNIT = 1 << 16, UNITS = 1 << 19, GAP = 16, FREE = 0, TAKEN, LET_GO };
static unsigned char *arena;
static volatile unsigned char unit_state[UNITS]; // LET_GO at a page's first unit alone
static int unit_count[UNITS];                    // of a page, at its first unit
static int high, lowest;                         // units ever used; none free below, as far as known
static volatile long waiting;                    // pages let go, not given back yet
static HANDLE wake;

static void *WINAPI arena_alloc(void *at, SIZE_T size, DWORD type, DWORD protect) {
    int n = (int)((size + UNIT - 1) / UNIT), run = 0, i = lowest;
    bool large = n >= GAP - 1;
    if (large) n++; // never committed; given back with the page
    for (; i < UNITS && run < n; i++)
        run = unit_state[i] == FREE && (large ? run || i % GAP == 0 : i % GAP != GAP - 1) ? run + 1 : 0;
    if (run < n) return NULL;
    int start = i - n;
    while (!VirtualAlloc(arena + (size_t)start * UNIT, size, MEM_COMMIT, protect)) {
        if (!waiting) return NULL;
        Sleep(1); // out of memory, with some on its way back
    }
    for (int k = start; k < i; k++) unit_state[k] = TAKEN;
    unit_count[start] = n;
    if (start == lowest) lowest = i;
    if (i > high) high = i;
    return arena + (size_t)start * UNIT;
}

// Only noted: giving memory back takes longer than the stop.
static BOOL WINAPI arena_free(void *p, SIZE_T size, DWORD type) {
    size_t at = (unsigned char *)p - arena;
    if (at >= (size_t)UNITS * UNIT) return VirtualFree(p, size, type); // from before the arena
    unit_state[at / UNIT] = LET_GO;
    if (InterlockedIncrement(&waiting) == 1) SetEvent(wake);
    return TRUE;
}

static void give_back(void) {
    while (waiting)
        for (int i = 0; i < high; i++) {
            if (unit_state[i] != LET_GO) continue;
            int n = unit_count[i];
            VirtualFree(arena + (size_t)i * UNIT, (size_t)n * UNIT, MEM_DECOMMIT);
            for (int k = 0; k < n; k++) unit_state[i + k] = FREE; // each once: the game may take it at once
            if (i < lowest) lowest = i;
            InterlockedDecrement(&waiting);
        }
}

typedef struct {
    uint64_t base;
    uint32_t size, block_size, inverse, blocks, first;
    int kind;
    unsigned char *sizes;
    uint64_t *marks;
    HlPage *page;
} Chunk;

enum { STEP = 4096 }; // 256 MB
typedef enum { IDLE, SEARCHING, READY } State;
static volatile State state;
static volatile bool stop;
static Chunk *chunks;
static int nchunks, room;
static int chunk_at[1 << 20]; // by address, every 64 KB, as libhl's own table: 0 none
static uint64_t *marks[2]; // one for the search; the other may be the one libhl was given last
static size_t marks_size[2];
static int mine;

// Spare work is offered and taken in one step each, without a lock.
enum { MOST_SEARCHERS = 16, SHARED = 256, NONE = 0, OFFERED, TAKING };
typedef struct {
    _Alignas(64) uint64_t *todo;
    size_t n, room;
    HANDLE handle, go;
    uint64_t ahead[32]; // asked from memory, read 32 objects later
    DWORD thread;
    volatile bool guarded;
    CONTEXT before_fault;
    _Alignas(64) volatile long offer;
    uint64_t offered[SHARED];
} Searcher;
static Searcher searchers[MOST_SEARCHERS];
static int nsearchers; // at work now
// Beside the game each thread slows it a little; in the stop none does.
static int search_threads, recheck_threads, search_priority = THREAD_PRIORITY_BELOW_NORMAL;

static Chunk *find(uint64_t p, uint32_t *block) {
    Chunk *c = &chunks[chunk_at[p >> 16 & 0xFFFFF]];
    uint64_t off = p - c->base;
    if (off >= c->size) return NULL;
    uint32_t b = (uint32_t)((uint32_t)off * (uint64_t)c->inverse >> 32);
    if (b * c->block_size != off || b >= c->blocks || (c->sizes && (b < c->first || !c->sizes[b]))) return NULL;
    *block = b;
    return c;
}

static void keep(Searcher *s, uint64_t p) {
    if (s->n == s->room) s->todo = realloc(s->todo, (s->room *= 2) * sizeof *s->todo);
    s->todo[s->n++] = p;
}

static void mark(Searcher *s, uint64_t p) {
    uint32_t b;
    Chunk *c = find(p, &b);
    if (!c) return;
    volatile unsigned char *marks = (unsigned char *)c->marks + (b >> 3), bit = (unsigned char)(1 << (b & 7));
    if (*marks & bit) return;
    if (nsearchers == 1) *marks |= bit;
    else if (__atomic_fetch_or(marks, bit, __ATOMIC_RELAXED) & bit) return; // another thread's, just now
    if (!(c->kind & HL_KIND_NO_POINTERS)) keep(s, p);
}

static void look_into(Searcher *s, uint64_t at, uint64_t low, uint64_t end) { // the words libhl's own search reads
    uint32_t b;
    Chunk *c = find(at, &b);
    if (!c) return;
    uint64_t *word = (uint64_t *)at;
    uint32_t n = (c->sizes ? c->sizes[b] * c->block_size : c->block_size) / 8, k = 0;
    uint32_t *pointers = NULL;
    if (c->kind == HL_KIND_DYNAMIC) {
        RunType *t = (RunType *)word[0];
        if (!t) return;
        if (t->pointers && t->kind != HFUN) {
            pointers = t->pointers;
            if (t->kind == HENUM)
                pointers += *(int *)&word[1], word += 2, n -= 2;
            else
                k = 1;
        }
    }
    uint64_t first = (uint64_t)word;
    if (end <= first) return;
    if (low > first + k * 8) k = (uint32_t)((low - first) / 8);
    if (end < first + n * 8) n = (uint32_t)((end - first) / 8);
    for (; k < n; k++)
        if ((!pointers || pointers[k >> 5] >> (k & 31) & 1) && word[k]) mark(s, word[k]);
}

// A stale pointer can lead to memory the game is still filling: the search is then given up and libhl does its own.
static volatile bool faulted;
static LONG CALLBACK on_fault(EXCEPTION_POINTERS *e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    for (Searcher *s = searchers; s < searchers + MOST_SEARCHERS; s++)
        if (s->guarded && s->thread == GetCurrentThreadId()) {
            s->guarded = false, faulted = true;
            *e->ContextRecord = s->before_fault;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void add(HlPage *p) {
    if (nchunks == room) chunks = realloc(chunks, (room *= 2) * sizeof *chunks);
    for (int u = 0; u < p->size >> 16; u++) chunk_at[(((uint64_t)p->base >> 16) + u) & 0xFFFFF] = nchunks;
    chunks[nchunks++] = (Chunk){(uint64_t)p->base, p->size, p->block_size, p->blocks > 1 ? 0xFFFFFFFFu / p->block_size + 1 : 0,
                                p->blocks, p->first_block, p->kind, p->sizes, (uint64_t *)p->marks, p};
}

static void describe(void) { // libhl's pages, under its lock
    size_t words = 0;
    nchunks = 1;
    for (int i = 0; i < HL_PAGE_LISTS; i++)
        for (HlPage *p = pages[i]; p; p = p->next) add(p), words += (p->blocks + 63) / 64;
    if (words * 8 > marks_size[mine]) free(marks[mine]), marks[mine] = malloc(marks_size[mine] = words * 8 * 5 / 4);
}

static void ***seeds;
static int nseeds;
static volatile long idle, running;
static HANDLE done;

static void offer(Searcher *s) { // the oldest: most is behind them
    if (s->offer != NONE || s->n < 2 * SHARED) return;
    memcpy(s->offered, s->todo, sizeof s->offered);
    s->n -= SHARED;
    memcpy(s->todo, s->todo + s->n, sizeof s->offered);
    InterlockedExchange(&s->offer, OFFERED);
}

static bool take(Searcher *s) { // false: all is done, or given up
    InterlockedIncrement(&idle);
    while (!faulted && !stop) {
        for (Searcher *from = searchers; from < searchers + nsearchers; from++) {
            if (from->offer != OFFERED) continue;
            InterlockedDecrement(&idle);
            if (InterlockedCompareExchange(&from->offer, TAKING, OFFERED) == OFFERED) {
                memcpy(s->todo, from->offered, sizeof from->offered);
                s->n = SHARED;
                InterlockedExchange(&from->offer, NONE);
                return true;
            }
            InterlockedIncrement(&idle);
        }
        if (idle == nsearchers) return false;
        _mm_pause();
    }
    return false;
}

static void follow(Searcher *s) {
    s->thread = GetCurrentThreadId();
    s->n = 0, s->guarded = true;
    memset(s->ahead, 0, sizeof s->ahead);
    RtlCaptureContext(&s->before_fault); // and back here
    if (!faulted)
        for (int i = (int)(s - searchers); i < nseeds; i += nsearchers) mark(s, (uint64_t)*seeds[i]);
    for (unsigned k = 0, empty = 0; !faulted && !stop; k++) {
        uint64_t p = s->ahead[k % 32], next = s->n ? s->todo[--s->n] : 0;
        s->ahead[k % 32] = next;
        _mm_prefetch((const char *)next, _MM_HINT_T0);
        if (p) look_into(s, p, 0, UINT64_MAX);
        empty = p || next ? 0 : empty + 1;
        if (nsearchers > 1 && k % 64 == 0) offer(s);
        if (empty == 32) {
            if (!take(s)) break;
            empty = 0;
        }
    }
    s->guarded = false;
}

static void (*job)(Searcher *);
static DWORD WINAPI help(void *arg) {
    for (;;) {
        WaitForSingleObject(((Searcher *)arg)->go, INFINITE);
        job(arg);
        if (!InterlockedDecrement(&running)) SetEvent(done);
    }
    return 0;
}

static void together(void (*what)(Searcher *), int threads, int priority) { // the first being the caller's
    job = what, nsearchers = threads, running = threads - 1;
    for (int i = 1; i < threads; i++) SetThreadPriority(searchers[i].handle, priority), SetEvent(searchers[i].go);
    what(&searchers[0]);
    if (threads > 1) WaitForSingleObject(done, INFINITE);
}

static bool search(void) {
    memset(chunk_at, 0, sizeof chunk_at);
    for (int i = 0; i < high && !stop; i += STEP) { // a little at a time: each page's next write costs the game
        ResetWriteWatch(arena + (size_t)i * UNIT, (size_t)STEP * UNIT);
        Sleep(1);
    }
    void *lock = get_threads()->global_lock;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL); // the game may be waiting for this lock
    while (!try_acquire(lock)) {
        if (stop) return false;
        Sleep(0);
    }
    describe();
    void ***roots = get_roots(&nseeds);
    seeds = malloc(nseeds * sizeof *seeds);
    memcpy(seeds, roots, nseeds * sizeof *seeds);
    release(lock);
    SetThreadPriority(GetCurrentThread(), search_priority);

    uint64_t *at = marks[mine];
    memset(at, 0, marks_size[mine]);
    for (int i = 1; i < nchunks; i++) chunks[i].marks = at, at += (chunks[i].blocks + 63) / 64;
    faulted = false, idle = 0;
    for (int i = 0; i < search_threads; i++) searchers[i].offer = NONE;
    together(follow, search_threads, search_priority);
    free(seeds);
    return !faulted && !stop;
}

static DWORD WINAPI work(void *arg) {
    for (;;) {
        WaitForSingleObject(wake, INFINITE);
        give_back();
        if (state == SEARCHING) state = search() ? READY : IDLE;
    }
    return 0;
}

enum { PAGE = 4096, MOST_WRITTEN = 1 << 16 }; // beyond it libhl's own search is as fast
static void *written[MOST_WRITTEN];
static ULONG_PTR nwritten;
static bool ours;
static double collected_at;

// Larger objects only in the written page: libhl would search them whole.
static void look_again(Searcher *s, Chunk *c, uint32_t from, uint32_t to, uint32_t next, uint64_t page) {
    for (uint32_t b = from; b < to; b++) {
        uint64_t left = c->marks[b >> 6] >> (b & 63);
        if (!left) {
            b |= 63;
            continue;
        }
        b += __builtin_ctzll(left);
        if (b >= to) return;
        uint64_t at = c->base + (uint64_t)b * c->block_size;
        if ((c->sizes ? c->sizes[b] * c->block_size : c->block_size) > PAGE) look_into(s, at, page, page + PAGE);
        else if (b >= next && (!c->sizes || c->sizes[b])) keep(s, at); // not a place since swept and taken by another
    }
}

static void recheck(Searcher *s) { // a part of the list each; an object across two parts is kept twice
    int part = (int)(s - searchers);
    Chunk *last = NULL;
    uint32_t next = 0;
    s->n = 0;
    for (ULONG_PTR i = nwritten * part / nsearchers, end = nwritten * (part + 1) / nsearchers; i < end; i++) {
        uint64_t page = (uint64_t)written[i];
        Chunk *c = &chunks[chunk_at[page >> 16 & 0xFFFFF]];
        if (page - c->base >= c->size || c->kind & HL_KIND_NO_POINTERS) continue;
        if (c != last) last = c, next = 0;
        uint32_t off = (uint32_t)(page - c->base), from = off / c->block_size, to = (off + PAGE - 1) / c->block_size + 1;
        if (to > c->blocks) to = c->blocks;
        if (from >= to) continue;
        if (from < c->first) from = c->first;
        if (c->sizes) // an object is 255 blocks at most
            for (int back = 0; back < 255 && from > c->first && !c->sizes[from]; back++) from--;
        look_again(s, c, from, to, next, page);
        next = to;
    }
    for (int i = 1 + part; i < nchunks; i += nsearchers) // not watched: from before the arena
        if (chunks[i].base - (uint64_t)arena >= (uint64_t)UNITS * UNIT && !(chunks[i].kind & HL_KIND_NO_POINTERS))
            for (uint32_t off = 0; off < chunks[i].size; off += PAGE)
                look_again(s, &chunks[i], chunks[i].first, chunks[i].blocks, off ? chunks[i].blocks : 0, chunks[i].base + off);
}

static void push_written(void) { // for libhl's threads to follow
    together(recheck, recheck_threads, THREAD_PRIORITY_NORMAL);
    for (Searcher *s = searchers; s < searchers + nsearchers; s++) {
        while ((size_t)(mark_stack->end - mark_stack->cur) <= s->n) mark_stack->cur = grow(mark_stack);
        memcpy(mark_stack->cur, s->todo, s->n * sizeof *s->todo);
        mark_stack->cur += s->n;
    }
}

static void before_mark(void) {
    libhl_before_mark();
    double n, held;
    stats(&collected_at, &n, &held);
    ours = false;
    if (state == SEARCHING) {
        stop = true;
        for (int i = 0; i < search_threads; i++) // on a busy PC Windows may leave them waiting for seconds
            SetThreadPriority(searchers[i].handle, THREAD_PRIORITY_NORMAL);
        while (state == SEARCHING) SwitchToThread();
        stop = false;
    }
    if (state != READY) return;
    state = IDLE;
    DWORD page;
    nwritten = MOST_WRITTEN;
    if (*mark_threads < 2 || *moved_objects || GetWriteWatch(0, arena, (size_t)high * UNIT, written, &nwritten, &page) ||
        nwritten == MOST_WRITTEN)
        return;
    int known = nchunks;
    for (int i = 1; i < known; i++) chunks[i].page->marks = (unsigned char *)chunks[i].marks;
    for (int i = 0; i < HL_PAGE_LISTS; i++) // made since the search began; their marks are libhl's
        for (HlPage *p = pages[i]; p; p = p->next)
            if (chunks[chunk_at[(uint64_t)p->base >> 16 & 0xFFFFF]].page != p) add(p);
    mine = !mine;
    ours = true;
}

static void dispatch(MarkStack *stack, bool all) {
    if (ours) push_written();
    libhl_dispatch(stack, all);
}

static double start_after; // of the heap, allocated since the last collection

static void gc_mark_frame(void) {
    double allocated, n, held;
    stats(&allocated, &n, &held);
    if (state == READY)
        collect();
    else if (state == IDLE && !waiting && allocated - collected_at > start_after * held)
        state = SEARCHING, SetEvent(wake);
}

__declspec(dllexport) void *hlp_gc_mark_frame(const char **sign) {
    *sign = NULL;
    return (void *)gc_mark_frame;
}

static int call_through(unsigned char *operand, void **slot, void *target) { // call [rip+x]
    return wt_write(slot, &target, sizeof target) || wt_rip_set(operand, slot);
}

static int call_to(unsigned char *operand, unsigned char *jump, void *target) { // call x, too far for it
    unsigned char code[14] = {0xFF, 0x25};
    memcpy(code + 6, &target, sizeof target);
    return wt_write(jump, code, sizeof code) || wt_rip_set(operand, jump);
}

static bool installed;
int wt_gcmark_installed(void) { return installed; }

// It relies on more of libhl than the patterns show, so only the tested build.
#define TESTED 0x992E575F522DCFBDull

int wt_gcmark_install(double start, int searching, int rechecking) { // before anything else patches libhl's code
    HMODULE hl = GetModuleHandleW(L"libhl.dll");
    WtRange text;
    if (wt_section(hl, ".text", &text)) return wt_log("gcmark: no libhl.dll loaded"), -1;
    uint64_t hash = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < text.size; i++) hash = (hash ^ text.start[i]) * 0x100000001B3ull;
    if (hash != TESTED) return wt_log("gcmark: not tested with this libhl.dll (%llx): its own collections stay", hash), -1;
    unsigned char *lists, *alloc, *let_go, *clear, *stack, *start_threads, *moved;
    const struct {
        const char *pattern;
        unsigned char **hit;
    } code[] = {
        {HL_PAGES_PATTERN, &lists},
        {"41 B9 04 00 00 00 41 B8 00 30 00 00 48 8B D6 33 C9 FF 15", &alloc},
        {"41 B8 00 80 00 00 C1 F8 03 29 05 ?? ?? ?? ?? FF 15", &let_go},
        {"33 D2 48 8B C8 4C 89 64 24 30 E8 ?? ?? ?? ?? E8 ?? ?? ?? ?? 33 F6 4C 8D 25", &clear},
        {"83 3D ?? ?? ?? ?? 01 48 8D 0D ?? ?? ?? ?? 48 8B 6C 24 58 0F 8F", &stack},
        {"B2 01 C6 05 ?? ?? ?? ?? 01 E8 ?? ?? ?? ?? 48 8B 0D", &start_threads},
        {"83 3D ?? ?? ?? ?? 00 74 ?? 44 8B 0D", &moved},
    };
    for (int i = 0; i < (int)(sizeof code / sizeof *code); i++)
        if (wt_find(&text, code[i].pattern, code[i].hit) != 1)
            return wt_log("gcmark: libhl.dll differs (place %d): its own collections stay", i), -1;
    void **slots = (void **)wt_section_slack(hl, ".rdata", 16);
    unsigned char *jumps = wt_section_slack(hl, ".text", 32);
    arena = VirtualAlloc(NULL, (size_t)UNITS * UNIT, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (!slots || !jumps || !arena) return wt_log("gcmark: no room: libhl's own collections stay"), -1;

    int rva;
    memcpy(&rva, lists + HL_PAGES_OPERAND, 4);
    pages = (HlPage **)((unsigned char *)hl + rva);
    mark_threads = (const int *)wt_rip_target(stack + 2, stack + 7);
    mark_stack = (MarkStack *)wt_rip_target(stack + 10, stack + 14);
    moved_objects = (const int *)wt_rip_target(moved + 2, moved + 7);
    libhl_before_mark = (void (*)(void))(void *)wt_rip_target(clear + 16, clear + 20);
    libhl_dispatch = (void (*)(MarkStack *, bool))(void *)wt_rip_target(start_threads + 10, start_threads + 14);
#define EXPORT(f, name) *(void **)&f = (void *)GetProcAddress(hl, name)
    EXPORT(collect, "hl_gc_major");
    EXPORT(stats, "hl_gc_stats");
    EXPORT(grow, "hl_gc_mark_grow");
    EXPORT(get_roots, "hl_gc_get_roots");
    EXPORT(get_threads, "hl_gc_threads_info");
    EXPORT(try_acquire, "hl_mutex_try_acquire");
    EXPORT(release, "hl_mutex_release");
#undef EXPORT
    start_after = start;

    chunks = calloc(room = 1 << 14, sizeof *chunks); // the first: none
    DWORD_PTR cpus, all;
    GetProcessAffinityMask(GetCurrentProcess(), &cpus, &all);
    int most = __builtin_popcountll(cpus) / 2; // the others are for the game
    if (most < 1) most = 1;
    if (most > MOST_SEARCHERS) most = MOST_SEARCHERS;
    search_threads = searching < 1 ? 1 : searching > most ? most : searching;
    recheck_threads = rechecking < 1 ? 1 : rechecking > most ? most : rechecking;
    wake = CreateEventW(NULL, FALSE, FALSE, NULL), done = CreateEventW(NULL, FALSE, FALSE, NULL);
    AddVectoredExceptionHandler(1, on_fault);
    for (int i = 0; i < most; i++) {
        searchers[i].todo = malloc((searchers[i].room = 1 << 16) * sizeof(uint64_t));
        searchers[i].go = CreateEventW(NULL, FALSE, FALSE, NULL);
        searchers[i].handle = CreateThread(NULL, 0, i ? help : work, &searchers[i], 0, NULL);
        if (!searchers[i].todo || !searchers[i].go || !searchers[i].handle) return wt_log("gcmark: no threads: libhl's own collections stay"), -1;
    }
    if (!wake || !done) return wt_log("gcmark: no threads: libhl's own collections stay"), -1;
    // In an order that leaves libhl sound wherever it stops.
    if (call_through(let_go + 17, slots, arena_free) || call_through(alloc + 19, slots + 1, arena_alloc) ||
        call_to(start_threads + 10, jumps, dispatch) || call_to(clear + 16, jumps + 16, before_mark))
        return wt_log("gcmark: could not patch libhl.dll"), -1;
    installed = true;
    wt_log("gcmark: %d threads search for what is in use beside the game, %d look again in the stop, from %.2f of the heap allocated",
           search_threads, recheck_threads, start);
    return 0;
}
