#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The least cap holds every file of up to 64 KB and the others' headers: a full cache learns nothing new.
enum { WT_CACHE_LIMIT = 65536, WT_CACHE_MIN_CAP = 400 };

void wt_filecache_write(void);
void wt_filecache_fill(void);      // on a thread
float wt_filecache_progress(void); // 0 to 1; -1: no fill is running
int wt_filecache_missing(void);    // files not cached or out of date
bool wt_filecache_changed(void);   // whether a pak is another than at the last start
bool wt_filecache_offer(void);     // [cache] ask_to_build_cache, until a save is played
bool wt_filecache_holds(int pak, uint64_t at, uint32_t n);
int wt_filecache_stats(char *out, int size);
int wt_filecache_cap(void);        // [cache] memory_cap as used, in MB; -1: off
void wt_filecache_set_cap(int mb); // at once; a lower one cuts what is kept at the next start

#ifdef __cplusplus
}
#endif
