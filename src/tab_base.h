/* The LEONIDA tab at any load address. Its lines (patches.h, g_names) hold 64-bit pointers written for eboot base
   0x400000. From firmware 14 the game loads at a different address on every start, so the difference is added to those
   pointers whenever a line's bytes are taken from the table. At 0x400000 nothing changes. Included by vipatch.c. */
#ifndef LEONIDA_TAB_BASE_H
#define LEONIDA_TAB_BASE_H
#include "tab_pointers.h"

#define TAB_BASE    0x400000u    /* the eboot base the tab's lines are written for (src/port/tabrows.py BASE) */
#define TAB_ROW_LEN 104          /* a row object */

static void tab_move(uint8_t *p, uint64_t by) { uint64_t v; memcpy(&v, p, 8); v += by; memcpy(p, &v, 8); }
/* b holds the n bytes of the g_names line at rva as in patches.h: its pointers changed for a game loaded at base */
static void tab_rebase(uint64_t base, uint32_t rva, uint32_t n, uint8_t *b) {
    uint64_t by = base - TAB_BASE;
    if (!by) return;
    if (n == TAB_ROW_LEN) {
        for (size_t i = 0; i < sizeof TAB_ROW_PTRS; i++) tab_move(b + TAB_ROW_PTRS[i], by);
        return;
    }
    for (size_t i = 0; i < sizeof TAB_PTRS / sizeof TAB_PTRS[0]; i++)
        for (uint32_t k = 0, at = TAB_PTRS[i].at; k < TAB_PTRS[i].n; k++, at += TAB_PTRS[i].step)
            if (at >= rva && at + 8 <= rva + n) tab_move(b + (at - rva), by);
}
/* A line's new bytes as this game needs them, and how many */
static int line_new(uint64_t base, const struct pline *l, uint8_t *b, int max) {
    int n = hexb(l->new_, b, max);
    if (l >= g_names && l < g_names + sizeof g_names / sizeof g_names[0] && n == (int)l->n) tab_rebase(base, l->rva, l->n, b);
    return n;
}
#endif
