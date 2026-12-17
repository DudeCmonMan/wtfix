// texstream's PNGs are decoded on a pool thread with the game's own decoder, not on the main one in one go; until then their
// stream stays in the game's queue. Main thread only, but for decode(). Known by the address of the bytes read, until the game gives them back.
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "fix.h"
#include "unpack.h"

#define HL_PRIM(name) \
    __declspec(dllexport) void *hlp_##name(const char **sign) { *sign = NULL; return (void *)name; }

enum { IMAGES = 64 };

typedef struct {
    const uint8_t *from; // the game's buffer, NULL: given back
    uint8_t *png, *pixels;
    int size, width, height, format;
    volatile LONG busy;
} Image;

static Image *images[IMAGES];
static int format; // of fmt.hdll: 7 RGBA, 8 BGRA, 10 ARGB
static bool (*png_decode)(const uint8_t *, int, uint8_t *, int, int, int, int, int);

static void CALLBACK decode(PTP_CALLBACK_INSTANCE pool, void *arg) {
    Image *m = arg;
    uint8_t *pixels = malloc((size_t)m->width * m->height * 4);
    if (pixels && !png_decode(m->png, m->size, pixels, m->width, m->height, m->width * 4, m->format, 0)) free(pixels), pixels = NULL;
    m->pixels = pixels; // NULL: the game's own decode tells
    InterlockedExchange(&m->busy, 0);
}

static Image **find(const uint8_t *from) {
    for (int i = 0; i < IMAGES; i++)
        if (images[i] && images[i]->from == from) return &images[i];
    return NULL;
}

void wt_unpack_frame(void) {
    for (int i = 0; i < IMAGES; i++) {
        Image *m = images[i];
        if (!m || m->busy || m->from) continue;
        free(m->png), free(m->pixels), free(m), images[i] = NULL;
    }
}

static void image_format(int index) { format = index == 2 ? 7 : index == 1 ? 8 : index == 0 ? 10 : 0; }
HL_PRIM(image_format)

static int big_endian(const uint8_t *p) { return p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// A read is done, of any kind of file.
static void image_read(const uint8_t *from, int size) {
    Image *m;
    if (!png_decode) {
        const char *sign;
        void *(*get)(const char **) = (void *)GetProcAddress(GetModuleHandleW(L"fmt.hdll"), "hlp_png_decode");
        png_decode = get(&sign);
    }
    int i = 0;
    while (i < IMAGES && images[i]) i++;
    if (i == IMAGES || !format || size < 24 || memcmp(from, "\x89PNG\r\n\x1a\n", 8)) return;
    images[i] = m = calloc(1, sizeof *m);
    *m = (Image){.from = from, .png = malloc(size), .size = size, .width = big_endian(from + 16), .height = big_endian(from + 20),
                 .format = format, .busy = 1};
    memcpy(m->png, from, size);
    if (!TrySubmitThreadpoolCallback(decode, m, NULL)) m->busy = 0;
}
HL_PRIM(image_read)

static bool image_ready(const uint8_t *from) {
    Image **m = find(from);
    return !m || !(*m)->busy;
}
HL_PRIM(image_ready)

// The pixels, the game's until it gives the bytes back; NULL: it decodes itself.
static uint8_t *image_take(const uint8_t *from, int wanted) {
    Image **m = find(from);
    return m && !(*m)->busy && (*m)->format == wanted ? (*m)->pixels : NULL;
}
HL_PRIM(image_take)

// Uploaded, or its read was given up.
static void image_gone(const uint8_t *from) {
    Image **m = find(from);
    if (m) (*m)->from = NULL;
}
HL_PRIM(image_gone)
