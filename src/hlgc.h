// libhl's collector as HashLink 2.0 lays it out.
#pragma once
#include <stddef.h>

typedef struct HlPage {
    unsigned char *base, *marks;
    int size, kind, block_size;
    unsigned char size_id, need_flush;
    short first_block;
    int blocks, pad, free[4];
    void *free_data;
    unsigned char *sizes; // in blocks; 0 inside an object
    long long size_ref;
    struct HlPage *next;
} HlPage;
_Static_assert(offsetof(HlPage, next) == 0x50, "libhl's page header");
enum { HL_PAGE_LISTS = 36, HL_KIND_DYNAMIC = 0, HL_KIND_NO_POINTERS = 2 }; // kind: bit 1 set holds no pointers

// Found where libhl frees empty pages.
#define HL_PAGES_PATTERN "4B 8B B4 FC ?? ?? ?? ?? 4D 8B F5 48 85 F6 0F 84"
#define HL_PAGES_OPERAND 4 // from libhl's base
