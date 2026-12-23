/* The LEONIDA tab for a game that is not loaded at 0x400000 (tab_base.h): the tab's lines are put into two images, one
   at the normal base and one at a firmware 14 base, and followed as the game follows them. */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "patches.h"
#pragma GCC diagnostic pop

static int hexb(const char *h, uint8_t *o, int max) {
    int n = 0; unsigned v;
    while (h[0] && h[1] && n < max && sscanf(h, "%2x", &v) == 1) { o[n++] = (uint8_t)v; h += 2; }
    return n;
}
#include "tab_base.h"

#define IMAGE_SIZE 0xE840000u
#define ROW_LIST   0xE805C00u
#define LABELS     0xE806400u
#define NAMES      (sizeof g_names / sizeof g_names[0])
struct game { uint64_t base; uint8_t *image; };

static void put(struct game *g, uint64_t base) {
    static uint8_t b[2048];
    g->base = base;
    assert(g->image || (g->image = malloc(IMAGE_SIZE)));
    memset(g->image, 0, IMAGE_SIZE);
    for (size_t i = 0; i < NAMES; i++) {
        assert(line_new(base, &g_names[i], b, sizeof b) == (int)g_names[i].n);
        memcpy(g->image + g_names[i].rva, b, g_names[i].n);
    }
}
static uint64_t q(const struct game *g, uint32_t rva) { uint64_t v; assert(rva + 8 <= IMAGE_SIZE); memcpy(&v, g->image + rva, 8); return v; }
static uint32_t d(const struct game *g, uint32_t rva) { uint32_t v; assert(rva + 4 <= IMAGE_SIZE); memcpy(&v, g->image + rva, 4); return v; }
static uint32_t ptr(const struct game *g, uint32_t rva) {   /* a pointer, as an offset in the image */
    uint64_t v = q(g, rva);
    assert(v > g->base && v - g->base < IMAGE_SIZE);
    return (uint32_t)(v - g->base);
}
/* the text of a label, the way the tab's names code finds it: hash in the list, its object, the object's text */
static const char *label(const struct game *g, uint32_t hash) {
    uint64_t n = q(g, LABELS);
    for (uint32_t i = 0; i < n; i++)
        if (q(g, LABELS + 8 + 16 * i) == hash) return (const char *)g->image + ptr(g, ptr(g, LABELS + 16 + 16 * i) + 8);
    return NULL;
}
static int rows(const struct game *a, const struct game *b) {   /* every row of both, compared */
    int n = 0;
    for (; q(a, ROW_LIST + 8 * (uint32_t)n); n++) {
        uint32_t at = ptr(a, ROW_LIST + 8 * (uint32_t)n), rec = ptr(a, at + 96);
        assert(ptr(b, ROW_LIST + 8 * (uint32_t)n) == at && ptr(b, at + 96) == rec);
        assert(ptr(a, at) == at + 24 && ptr(b, at) == at + 24);                    /* links into the object itself */
        for (size_t i = 0; i < sizeof TAB_ROW_PTRS; i++) assert(ptr(a, at + TAB_ROW_PTRS[i]) == ptr(b, at + TAB_ROW_PTRS[i]));
        assert(!memcmp(a->image + rec, b->image + rec, 80));                       /* the title record has no pointers */
        for (int k = 2; k < 6; k += 1 + (k == 2)) {                                /* section, title and description */
            const char *x = label(a, d(a, rec + 4 * (uint32_t)k)), *y = label(b, d(b, rec + 4 * (uint32_t)k));
            assert(x && y && *x && !strcmp(x, y));
        }
    }
    assert(!q(b, ROW_LIST + 8 * (uint32_t)n));
    return n;
}

int main(void) {
    static struct game old, moved;
    static uint8_t raw[2048], b[2048];
    static const uint64_t bases[] = { 0x119d8000, 0x4cde0000, 0xdab8000, 0x7f69228000 };
    put(&old, TAB_BASE);
    for (size_t i = 0; i < NAMES; i++) {                       /* the normal base: exactly the bytes in patches.h */
        hexb(g_names[i].new_, raw, sizeof raw);
        assert(!memcmp(old.image + g_names[i].rva, raw, g_names[i].n));
    }
    int n = 0;
    for (size_t k = 0; k < sizeof bases / sizeof bases[0]; k++) {
        put(&moved, bases[k]);
        n = rows(&old, &moved);
        size_t changed = 0;                                    /* nothing but pointers changed, each by the difference */
        for (uint32_t at = 0xE6E1DA8; at + 8 <= 0xE80B000; at += 8) {
            if (q(&old, at) == q(&moved, at)) continue;
            assert(q(&moved, at) - q(&old, at) == bases[k] - TAB_BASE && ptr(&old, at) == ptr(&moved, at));
            changed++;
        }
        assert(changed == 832);                                /* 475 in the tables, 7 in each of 51 row objects */
        assert(!memcmp(old.image, moved.image, 0xE6E1DA8) && !memcmp(old.image + 0xE80B000, moved.image + 0xE80B000, IMAGE_SIZE - 0xE80B000));
        /* a label whose hash looks like an address keeps it */
        assert(label(&moved, 0x06B41B53) && !strcmp(label(&moved, 0x06B41B53), label(&old, 0x06B41B53)));
    }
    assert(n == 48);
    for (size_t i = 0; i < sizeof GROUPS / sizeof GROUPS[0]; i++)   /* no other group's bytes depend on the base */
        for (int j = 0; GROUPS[i].l != g_names && j < GROUPS[i].n; j++) {
            const struct pline *l = &GROUPS[i].l[j];
            hexb(l->new_, raw, sizeof raw);
            assert(line_new(bases[0], l, b, sizeof b) == (int)l->n && !memcmp(raw, b, l->n));
        }
    printf("LEONIDA tab at another base: %d rows and their labels checked\n", n);
    return 0;
}
