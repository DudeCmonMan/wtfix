// filecache: small pak reads cost a hard disk a seek each, so they are kept in memory and in wtfix\cache: <pak>.dat has
// the bytes, read in one go at the next start, <pak>.idx where each is, <pak>.files the pak's own list of files with their
// checksums, so that an update costs only the files it changed.
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "filecache.h"
#include "fix.h"

#define HL_PRIM(name) \
    __declspec(dllexport) void *hlp_##name(const char **sign) { *sign = NULL; return (void *)name; }

enum { PIECES = 1 << 18, SLOTS = PIECES * 2, PAKS = 16, MAGIC = 0x33434857, BLOCK = 1 << 20, QUIET_MS = 2000 };

typedef struct { // <pak>.idx: this, then entries
    uint32_t magic, pad;
    uint64_t size, date; // the pak's
} Head;

typedef struct {
    uint64_t at, off, check; // in the pak, in <pak>.dat
    uint32_t n, extent;      // an extent answers any read inside it, the others only the same one
} Entry;

typedef struct {
    Entry e;
    int pak;
    uint8_t *data;        // NULL: an earlier run's, in its pak's ram
    int written, checked; // checked: 1 sound, -1 damaged
    bool whole;           // all of a small file
} Piece;

typedef struct { // of a pak
    uint64_t name, at; // name: its path's hash
    uint32_t size, sum;
} File;

typedef struct { // <pak>.files: this, then Files
    Head pak;
    uint64_t check;
} List;

static struct {
    HANDLE dat, idx;
    uint64_t end; // of dat, the unwritten pieces included
    uint64_t old; // of dat, from earlier runs
    uint8_t *ram; // those, up to ready
    volatile LONG64 ready;
    wchar_t path[MAX_PATH];
    int *extents, nextents; // pieces, by place
} paks[PAKS]; // by the game's number
static Piece pieces[PIECES];
static int npieces, slots[SLOTS], broken;
static uint64_t kept, budget; // budget: the cap in bytes, 0: off
static int cap = -1;
static bool ask, changed;
static SRWLOCK lock = SRWLOCK_INIT;
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;

typedef struct { // the read a thread is in
    uint64_t at;
    int pak, len;
} Read;
static DWORD tls;
static HANDLE wake; // the worker's: a pak's cache was opened, or a build asked for
static SRWLOCK writing = SRWLOCK_INIT;
static volatile LONG64 last_read;

static uint64_t hash(const uint8_t *p, size_t n) {
    uint64_t h = n, w;
    for (; n >= 8; p += 8, n -= 8) memcpy(&w, p, 8), h = (h ^ w) * 0x9E3779B97F4A7C15ull, h ^= h >> 29;
    for (; n; p++, n--) h = (h ^ *p) * 0x9E3779B97F4A7C15ull, h ^= h >> 29;
    return h;
}

static unsigned slot_of(int pak, uint64_t at, uint32_t len) {
    uint64_t h = (at * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)pak << 32 | len) * 0xC2B2AE3D27D4EB4Full;
    return (unsigned)(h >> 40) & (SLOTS - 1);
}

static Piece *find(int pak, uint64_t at, uint32_t len) {
    for (unsigned s = slot_of(pak, at, len); slots[s]; s = (s + 1) & (SLOTS - 1)) {
        Piece *p = &pieces[slots[s] - 1];
        if (p->e.at == at && p->e.n == len && p->pak == pak && p->checked >= 0) return p;
    }
    return NULL;
}

static void add(int pak, Entry e, uint8_t *data) {
    pieces[npieces++] = (Piece){.e = e, .pak = pak, .data = data, .written = !data};
    kept += e.n;
    if (e.extent) return; // index_extents finds it
    unsigned s = slot_of(pak, e.at, e.n);
    while (slots[s]) s = (s + 1) & (SLOTS - 1);
    slots[s] = npieces;
}

static int by_place(const void *a, const void *b) {
    uint64_t x = pieces[*(const int *)a].e.at, y = pieces[*(const int *)b].e.at;
    return (x > y) - (x < y);
}

static void index_extents(int pak) { // under the lock
    int n = 0;
    for (int i = 0; i < npieces; i++) n += pieces[i].pak == pak && pieces[i].e.extent;
    int *ids = realloc(paks[pak].extents, (n + 1) * sizeof *ids);
    n = 0;
    for (int i = 0; i < npieces; i++)
        if (pieces[i].pak == pak && pieces[i].e.extent && pieces[i].checked >= 0) ids[n++] = i;
    qsort(ids, n, sizeof *ids, by_place);
    paks[pak].extents = ids, paks[pak].nextents = n;
}

static Piece *inside(int pak, uint64_t at, uint32_t len) {
    int lo = 0, hi = paks[pak].nextents;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (pieces[paks[pak].extents[mid]].e.at <= at) lo = mid + 1;
        else hi = mid;
    }
    if (!lo) return NULL;
    Piece *p = &pieces[paks[pak].extents[lo - 1]];
    return at + len <= p->e.at + p->e.n && p->checked >= 0 ? p : NULL;
}

static Piece *holding(int pak, uint64_t at, uint32_t len) {
    Piece *p = find(pak, at, len);
    return p ? p : inside(pak, at, len);
}

// A piece's bytes; NULL: damaged, or not read into memory yet.
static const uint8_t *bytes_of(Piece *p) {
    if (p->data) return p->data;
    if (p->e.off + p->e.n > (uint64_t)InterlockedOr64(&paks[p->pak].ready, 0)) return NULL;
    const uint8_t *bytes = paks[p->pak].ram + p->e.off;
    if (!p->checked) p->checked = hash(bytes, p->e.n) == p->e.check ? 1 : -1;
    return p->checked > 0 ? bytes : NULL;
}

static int file_io(HANDLE f, uint64_t at, void *data, DWORD n, int write) {
    OVERLAPPED o = {.Offset = (DWORD)at, .OffsetHigh = (DWORD)(at >> 32)};
    DWORD done = 0;
    return (write ? WriteFile(f, data, n, &done, &o) : ReadFile(f, data, n, &done, &o)) && done == n;
}

// A pak's next pieces as one block, the bytes before the entries that name them. 0: none left.
static int write_next(void) {
    static uint8_t bytes[BLOCK + WT_CACHE_LIMIT];
    static Entry entries[BLOCK / 256];
    static int ids[BLOCK / 256];
    int pak = -1, n = 0;
    DWORD size = 0;
    AcquireSRWLockShared(&lock);
    int to = npieces;
    ReleaseSRWLockShared(&lock);
    for (int i = 0; i < to && size < BLOCK && n < BLOCK / 256; i++) {
        Piece *p = &pieces[i];
        if (p->written || (pak >= 0 && p->pak != pak)) continue;
        pak = p->pak, ids[n] = i, entries[n++] = p->e;
        memcpy(bytes + size, bytes_of(p), p->e.n), size += p->e.n;
    }
    if (!n) return 0;
    LARGE_INTEGER end;
    broken = !file_io(paks[pak].dat, entries[0].off, bytes, size, 1) || !GetFileSizeEx(paks[pak].idx, &end) ||
             !file_io(paks[pak].idx, end.QuadPart, entries, n * sizeof *entries, 1);
    if (broken) wt_log("filecache: cannot write to wtfix\\cache (error %lu): no more is kept", GetLastError());
    for (int i = 0; i < n; i++) pieces[ids[i]].written = 1;
    return !broken;
}

static int write_block(void) {
    if (!TryAcquireSRWLockExclusive(&writing)) return 0; // never waited for: the worker's blocks are at low priority
    int more = !broken && budget && write_next();
    ReleaseSRWLockExclusive(&writing);
    return more;
}

void wt_filecache_write(void) {
    while (write_block()) {}
}

static struct {
    volatile LONG running, files, total, full;
    uint64_t need; // bytes the missing files will take
} fill;

// The load is done and the screen still covered: the writes cost no visible frame. A fill writes its own, for minutes.
__declspec(dllimport) void hl_blocking(bool b);
static void screen_covered(void) {
    ask = false;
    if (fill.running) return;
    hl_blocking(true);
    wt_filecache_write();
    hl_blocking(false);
}
HL_PRIM(screen_covered)

static void read_ahead(int i) {
    enum { CHUNK = 4 << 20 };
    ULONGLONG t = GetTickCount64();
    uint8_t *ram = malloc(paks[i].old);
    paks[i].ram = ram;
    for (uint64_t at = 0; ram && at < paks[i].old; at += CHUNK) {
        DWORD n = paks[i].old - at < CHUNK ? (DWORD)(paks[i].old - at) : CHUNK;
        if (!file_io(paks[i].dat, at, ram + at, n, 0)) break;
        InterlockedExchange64(&paks[i].ready, at + n);
    }
    wt_log("filecache: %.1f of %.1f MB in memory after %llu ms", paks[i].ready / 1e6, paks[i].old / 1e6, GetTickCount64() - t);
}

// Writes wait until the game has read nothing for a while: they move a hard disk's head away from what it reads next.
static void build(void);
static DWORD WINAPI worker(void *arg) {
    for (;;) {
        WaitForSingleObject(wake, 500);
        bool asked = fill.running; // looked at first: a build needs every cache in memory
        for (int i = 0; i < PAKS; i++) {
            AcquireSRWLockShared(&lock);
            int next = paks[i].old && !paks[i].ram;
            ReleaseSRWLockShared(&lock);
            if (next) read_ahead(i);
        }
        if (asked) build();
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        while (!fill.running && (LONG64)GetTickCount64() - last_read >= QUIET_MS && write_block()) {}
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
    }
    return 0;
}

int wt_filecache_cap(void) { return cap; }

void wt_filecache_set_cap(int mb) {
    cap = mb < 0 ? -1 : mb < WT_CACHE_MIN_CAP ? WT_CACHE_MIN_CAP : mb;
    budget = mb < 0 ? 0 : cap * 1000000ull;
}

static BOOL CALLBACK start(INIT_ONCE *o, void *arg, void **out) {
    wchar_t folder[MAX_PATH];
    swprintf(folder, MAX_PATH, L"%ls\\cache", wt_root());
    CreateDirectoryW(folder, NULL);
    tls = TlsAlloc();
    wt_filecache_set_cap((int)wt_number("cache", "memory_cap", 512));
    if (!budget) wt_log("filecache: off (memory_cap)");
    ask = budget && wt_number("cache", "ask_to_build_cache", 1) >= 0.5;
    wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    CloseHandle(CreateThread(NULL, 0, worker, NULL, 0, NULL));
    return TRUE;
}

static HANDLE open_cache(const wchar_t *name, const wchar_t *type) {
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%ls\\cache\\%ls.%ls", wt_root(), name, type);
    return CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                       FILE_FLAG_WRITE_THROUGH, NULL); // written when we choose, not when Windows does
}

static HANDLE open_pak(const wchar_t *path) {
    return CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
}

// A pak tree's entry: name, flags, then a folder's entries, or a file's place, size and checksum.
static const uint8_t *list_tree(const uint8_t *p, uint64_t folder, uint32_t header, File *files, int *n) {
    uint64_t name = folder * 0x9E3779B97F4A7C15ull + hash(p + 1, p[0]);
    p += 1 + p[0];
    int flags = *p++;
    if (flags & 1) {
        int32_t count;
        memcpy(&count, p, 4), p += 4;
        while (count-- > 0) p = list_tree(p, name, header, files, n);
        return p;
    }
    double far_at;
    int32_t near_at;
    File f = {.name = name};
    if (flags & 2) memcpy(&far_at, p, 8), p += 8, f.at = header + (uint64_t)far_at;
    else memcpy(&near_at, p, 4), p += 4, f.at = header + near_at;
    memcpy(&f.size, p, 4), memcpy(&f.sum, p + 4, 4);
    if (f.size) files[(*n)++] = f;
    return p + 8;
}

static File *pak_files(const wchar_t *path, int *n) {
    enum { LEAST = 14 }; // bytes of a file in the tree
    uint8_t head[12];
    File *files = NULL;
    *n = 0;
    HANDLE f = open_pak(path);
    if (file_io(f, 0, head, 12, 0) && !memcmp(head, "PAK", 3)) {
        uint32_t header;
        memcpy(&header, head + 4, 4);
        uint8_t *tree = malloc(header);
        files = malloc((header / LEAST + 1) * sizeof *files);
        if (file_io(f, 0, tree, header, 0)) list_tree(tree + 12, 0, header, files, n);
        free(tree);
    }
    CloseHandle(f);
    return files;
}

static void save_files(const wchar_t *name, const Head *pak, const File *files, int n) {
    HANDLE f = open_cache(name, L"files");
    List head = {*pak, hash((const uint8_t *)files, n * sizeof *files)};
    SetEndOfFile(f);
    file_io(f, 0, &head, sizeof head, 1), file_io(f, sizeof head, (void *)files, n * sizeof *files, 1);
    CloseHandle(f);
}

// What was saved for that version of a pak; none when it was not, or is damaged.
static File *saved_files(const wchar_t *name, const Head *pak, int *n) {
    HANDLE f = open_cache(name, L"files");
    List head;
    LARGE_INTEGER size;
    File *files = NULL;
    *n = 0;
    if (GetFileSizeEx(f, &size) && file_io(f, 0, &head, sizeof head, 0) && !memcmp(&head.pak, pak, sizeof *pak)) {
        *n = (int)((size.QuadPart - sizeof head) / sizeof *files);
        files = malloc(*n * sizeof *files + 1);
        if (!file_io(f, sizeof head, files, *n * sizeof *files, 0) || hash((uint8_t *)files, *n * sizeof *files) != head.check) *n = 0;
    }
    CloseHandle(f);
    return files;
}

static int by_start(const void *a, const void *b) {
    uint64_t x = ((const File *)a)->at, y = ((const File *)b)->at;
    return (x > y) - (x < y);
}

static int by_name(const void *a, const void *b) {
    uint64_t x = ((const File *)a)->name, y = ((const File *)b)->name;
    return (x > y) - (x < y);
}

// A pak changed: the pieces of files with the same name, size and checksum go where the file is now, the others go.
static int move_pieces(Entry *entries, int n, File *was, int nwas, File *now, int nnow) {
    int moved = 0;
    qsort(was, nwas, sizeof *was, by_start), qsort(now, nnow, sizeof *now, by_name);
    for (int i = 0; i < n; i++) {
        Entry e = entries[i];
        int lo = 0, hi = nwas;
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            if (was[mid].at <= e.at) lo = mid + 1;
            else hi = mid;
        }
        const File *from = lo ? &was[lo - 1] : NULL;
        if (!from || e.at + e.n > from->at + from->size) continue;
        const File *to = bsearch(from, now, nnow, sizeof *now, by_name);
        if (!to || to->size != from->size || to->sum != from->sum) continue;
        e.at += to->at - from->at, entries[moved++] = e;
    }
    return moved;
}

static void cut(HANDLE f, uint64_t at) {
    SetFilePointerEx(f, (LARGE_INTEGER){.QuadPart = at}, NULL, FILE_BEGIN), SetEndOfFile(f);
}

static void pak_named(int number, const wchar_t *path) {
    InitOnceExecuteOnce(&once, start, NULL, NULL);
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!budget || number < 0 || number >= PAKS || !GetFileAttributesExW(path, GetFileExInfoStandard, &a)) return;
    Head now = {MAGIC, 0, (uint64_t)a.nFileSizeHigh << 32 | a.nFileSizeLow,
                (uint64_t)a.ftLastWriteTime.dwHighDateTime << 32 | a.ftLastWriteTime.dwLowDateTime}, was = {0};
    const wchar_t *name = path;
    for (const wchar_t *p = path; *p; p++)
        if (*p == '/' || *p == '\\') name = p + 1;
    HANDLE dat = open_cache(name, L"dat"), idx = open_cache(name, L"idx");
    if (dat == INVALID_HANDLE_VALUE || idx == INVALID_HANDLE_VALUE)
        return wt_log("filecache: cannot open wtfix\\cache\\%ls.* (error %lu): not used for this pak", name, GetLastError());
    LARGE_INTEGER dat_size, idx_size;
    GetFileSizeEx(dat, &dat_size), GetFileSizeEx(idx, &idx_size);
    Entry *entries = NULL;
    int n = 0;
    if (file_io(idx, 0, &was, sizeof was, 0) && was.magic == MAGIC) {
        n = (int)((idx_size.QuadPart - sizeof now) / sizeof *entries);
        entries = malloc(n * sizeof *entries + 1);
        if (!file_io(idx, sizeof now, entries, n * sizeof *entries, 0)) n = 0;
    }
    if (memcmp(&was, &now, sizeof now)) {
        int nwas, nnow, had = n;
        File *from = saved_files(name, &was, &nwas), *to = pak_files(path, &nnow);
        n = move_pieces(entries, n, from, nwas, to, nnow);
        if (had) changed = true, wt_log("filecache: %ls changed: %d of %d pieces kept", name, n, had);
        cut(idx, 0);
        file_io(idx, 0, &now, sizeof now, 1), file_io(idx, sizeof now, entries, n * sizeof *entries, 1);
        save_files(name, &now, to, nnow);
        free(from), free(to);
    }
    AcquireSRWLockExclusive(&lock);
    int used = 0;
    uint64_t end = 0;
    for (; used < n && npieces < PIECES; used++) {
        Entry e = entries[used];
        uint64_t stop = e.off + e.n;
        if (e.n > WT_CACHE_LIMIT || e.off < end || stop > (uint64_t)dat_size.QuadPart || kept + (stop - end) > budget) break;
        kept += e.off - end; // what a change left unused
        add(number, e, NULL), end = stop;
    }
    cut(idx, sizeof now + (uint64_t)used * sizeof *entries), cut(dat, end); // what is over the budget or cut short goes
    index_extents(number);
    wcsncpy(paks[number].path, path, MAX_PATH - 1);
    paks[number].dat = dat, paks[number].idx = idx, paks[number].end = paks[number].old = end;
    ReleaseSRWLockExclusive(&lock);
    free(entries);
    SetEvent(wake);
    wt_log("filecache: %ls: %d pieces, %.1f MB from earlier runs", name, used, end / 1e6);
}
HL_PRIM(pak_named)

// Around a pak read: cache_at and cache_get before it (the bytes, or -1), cache_put after it.

static void cache_at(int number, double at) {
    InitOnceExecuteOnce(&once, start, NULL, NULL);
    Read *r = TlsGetValue(tls);
    if (!r) TlsSetValue(tls, r = malloc(sizeof *r));
    last_read = GetTickCount64();
    *r = (Read){(uint64_t)at, number >= 0 && number < PAKS && paks[number].dat ? number : -1, 0};
}
HL_PRIM(cache_at)

static int cache_get(uint8_t *out, int pos, int len) {
    Read *r = TlsGetValue(tls);
    if (r->pak < 0 || len <= 0 || len > WT_CACHE_LIMIT || !budget) return -1;
    r->len = len;
    AcquireSRWLockShared(&lock);
    Piece *p = holding(r->pak, r->at, len);
    const uint8_t *bytes = p ? bytes_of(p) : NULL;
    if (bytes) memcpy(out + pos, bytes + (r->at - p->e.at), len);
    ReleaseSRWLockShared(&lock);
    return bytes ? len : -1;
}
HL_PRIM(cache_get)

static int cache_put(const uint8_t *out, int pos, int n) {
    Read *r = TlsGetValue(tls);
    if (r->pak < 0 || n <= 0 || n != r->len || broken || fill.running) return 0; // a build has made room for its own files only
    uint8_t *data = malloc(n);
    memcpy(data, out + pos, n);
    Entry e = {.at = r->at, .check = hash(data, n), .n = n};
    AcquireSRWLockExclusive(&lock);
    int keep = npieces < PIECES && kept + n <= budget && !holding(r->pak, r->at, n);
    if (keep) e.off = paks[r->pak].end, paks[r->pak].end += n, add(r->pak, e, data);
    ReleaseSRWLockExclusive(&lock);
    if (!keep) free(data);
    return keep;
}
HL_PRIM(cache_put)

bool wt_filecache_holds(int pak, uint64_t at, uint32_t n) {
    AcquireSRWLockShared(&lock);
    bool held = holding(pak, at, n) != NULL;
    ReleaseSRWLockShared(&lock);
    return held;
}

static void keep_extent(int pak, uint64_t at, uint32_t n, const uint8_t *bytes) {
    Entry e = {.at = at, .check = hash(bytes, n), .n = n, .extent = 1};
    AcquireSRWLockExclusive(&lock);
    int known = inside(pak, at, n) != NULL;
    int room = npieces < PIECES && kept + n <= budget;
    if (!known && room) {
        uint8_t *data = malloc(n);
        memcpy(data, bytes, n);
        e.off = paks[pak].end, paks[pak].end += n;
        add(pak, e, data);
    }
    ReleaseSRWLockExclusive(&lock);
    if (!known && !room) fill.full = 1;
}

// The bytes from the first mip TextureStream.getValidMip streams from (32 px; whole blocks) to the file's end.
static uint32_t small_mips(const uint8_t *dds, uint32_t size) {
    uint32_t h, w, mips, dx10 = !memcmp(dds + 84, "DX10", 4), layers = 1, caps2;
    memcpy(&h, dds + 12, 4), memcpy(&w, dds + 16, 4), memcpy(&mips, dds + 28, 4), memcpy(&caps2, dds + 112, 4);
    if (dx10) memcpy(&layers, dds + 140, 4);
    if (mips < 2 || mips > 16 || layers > 1 || caps2 & 0x200 || !w || !h) return 0;
    uint64_t blocks = 0, pixels = 0, small_blocks = 0, small_pixels = 0, data = size - (dx10 ? 148 : 128);
    uint32_t first = 0;
    while (first < mips - 1 && (w >> first > 32 || h >> first > 32)) first++;
    for (uint32_t m = 0; m < mips; m++) {
        uint32_t x = w >> m ? w >> m : 1, y = h >> m ? h >> m : 1;
        blocks += (uint64_t)((x + 3) / 4) * ((y + 3) / 4), pixels += (uint64_t)x * y;
    }
    int packed = data == blocks * 8 || data == blocks * 16;
    while (packed && first && ((w >> first) & 3 || (h >> first) & 3)) first--;
    for (uint32_t m = first; m < mips; m++) {
        uint32_t x = w >> m ? w >> m : 1, y = h >> m ? h >> m : 1;
        small_blocks += (uint64_t)((x + 3) / 4) * ((y + 3) / 4), small_pixels += (uint64_t)x * y;
    }
    uint64_t n = packed ? small_blocks * (data / blocks) : small_pixels * (data / pixels);
    return n <= WT_CACHE_LIMIT ? (uint32_t)n : 0;
}

static void fill_file(int pak, HANDLE f, uint64_t at, uint32_t size) {
    static uint8_t bytes[WT_CACHE_LIMIT];
    if (size <= WT_CACHE_LIMIT) {
        if (file_io(f, at, bytes, size, 0)) keep_extent(pak, at, size, bytes);
        return;
    }
    uint32_t n = 4096;
    if (!file_io(f, at, bytes, n, 0)) return;
    if (!memcmp(bytes, "HMD", 3)) { // a model's header, and the 256 bytes a read of its last ones goes on for
        uint32_t header;
        memcpy(&header, bytes + 4, 4);
        uint32_t want = header < WT_CACHE_LIMIT - 512 ? header + 512 : WT_CACHE_LIMIT;
        if (want > n && !file_io(f, at, bytes, want, 0)) return;
        keep_extent(pak, at, want, bytes);
    } else {
        keep_extent(pak, at, 256, bytes);
        uint32_t tail = memcmp(bytes, "DDS ", 4) ? 0 : small_mips(bytes, size);
        if (tail && file_io(f, at + size - tail, bytes, tail, 0)) keep_extent(pak, at + size - tail, tail, bytes);
    }
}

// A small file may also have been learned whole; of a big one play learns parts only.
static bool built(int pak, const File *f) {
    AcquireSRWLockShared(&lock);
    bool small = f->size <= WT_CACHE_LIMIT;
    Piece *p = small ? holding(pak, f->at, f->size) : inside(pak, f->at, 256);
    if (p) p->whole = small;
    ReleaseSRWLockShared(&lock);
    return p != NULL;
}

// The files no built piece covers, counted or read.
static void walk_paks(bool read) {
    for (int i = 0; i < PAKS; i++) {
        if (!paks[i].dat) continue;
        int n;
        File *files = pak_files(paks[i].path, &n);
        HANDLE f = read ? open_pak(paks[i].path) : NULL;
        for (int k = 0; k < n && !(read && fill.full); k++) {
            if (built(i, &files[k])) continue;
            if (read) fill_file(i, f, files[k].at, files[k].size);
            else fill.need += files[k].size <= WT_CACHE_LIMIT ? files[k].size : 1300; // a big one's header and small mips
            InterlockedIncrement(read ? &fill.files : &fill.total);
        }
        free(files);
        if (!read) continue;
        CloseHandle(f);
        AcquireSRWLockExclusive(&lock);
        index_extents(i);
        ReleaseSRWLockExclusive(&lock);
        wt_filecache_write();
    }
}

int wt_filecache_missing(void) {
    fill.total = 0, fill.need = 0;
    walk_paks(false);
    return fill.total;
}

// What updates left unused goes, then, if still short, what play learned that no build reads; the rest is written anew.
static void make_room(void) {
    AcquireSRWLockExclusive(&writing);
    for (int i = 0; i < PAKS; i++)
        if (paks[i].dat && !broken) cut(paks[i].idx, sizeof(Head));
    AcquireSRWLockExclusive(&lock);
    uint64_t live = 0, had = kept, old[PAKS] = {0};
    int count = npieces;
    for (int i = 0; i < count; i++) live += pieces[i].e.n;
    bool tight = live + fill.need > budget;
    for (int i = 0; i < PAKS; i++) paks[i].end = 0;
    memset(slots, 0, sizeof slots), npieces = 0, kept = 0;
    for (int i = 0; i < count; i++) {
        Piece p = pieces[i];
        const uint8_t *bytes = bytes_of(&p);
        if (!bytes || (tight && !p.e.extent && !p.whole)) {
            free(p.data);
            continue;
        }
        p.e.off = paks[p.pak].end, paks[p.pak].end += p.e.n;
        if (!p.data) memmove(paks[p.pak].ram + p.e.off, bytes, p.e.n), old[p.pak] = paks[p.pak].end;
        add(p.pak, p.e, p.data), pieces[npieces - 1].written = 0;
    }
    for (int i = 0; i < PAKS; i++) {
        if (!paks[i].dat) continue;
        paks[i].old = paks[i].ready = old[i], paks[i].ram = realloc(paks[i].ram, old[i] + 1);
        index_extents(i);
    }
    wt_log("filecache: made room: %.1f of %.1f MB kept, %.1f MB to add", kept / 1e6, had / 1e6, fill.need / 1e6);
    ReleaseSRWLockExclusive(&lock), ReleaseSRWLockExclusive(&writing);
    wt_filecache_write();
}

static void build(void) {
    ULONGLONG t = GetTickCount64();
    fill.files = fill.full = 0;
    wt_filecache_missing();
    if (kept + fill.need > budget) make_room();
    walk_paks(true);
    wt_log("filecache: filled from the paks in %.1f s: %ld files, %d pieces, %.1f MB%s", (GetTickCount64() - t) / 1e3, fill.files,
           npieces, kept / 1e6, fill.full ? "; stopped at memory_cap" : "");
    fill.running = 0;
}

void wt_filecache_fill(void) {
    if (!wake || !budget || InterlockedExchange(&fill.running, 1)) return;
    SetEvent(wake);
}

float wt_filecache_progress(void) {
    if (!fill.running) return -1;
    return fill.total ? (float)fill.files / fill.total : 0;
}

bool wt_filecache_changed(void) { return changed; }
bool wt_filecache_offer(void) { return ask && paks[0].dat; }

int wt_filecache_stats(char *out, int size) {
    if (!wake || !budget) return snprintf(out, size, "off");
    if (fill.running) return snprintf(out, size, "reading the paks: %ld of %ld files, %.0f MB", fill.files, fill.total, kept / 1e6);
    return snprintf(out, size, "%d pieces, %.0f MB, capped at %d MB%s", npieces, kept / 1e6, cap,
                    broken ? "; its folder cannot be written" : fill.full ? "; full" : "");
}
