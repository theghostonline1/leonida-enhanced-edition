/* Where the LEONIDA tab's lines (patches.h, g_names) hold pointers: {first, step, count}. The row objects are not
   in the list: every 104-byte line has its pointers at TAB_ROW_PTRS. Written by port/tab_pointers.py --write. */
#ifndef LEONIDA_TAB_POINTERS_H
#define LEONIDA_TAB_POINTERS_H
static const struct { uint32_t at; uint16_t step, n; } TAB_PTRS[] = {
    {0xE6E3200u, 8, 2},
    {0xE805C00u, 8, 48},
    {0xE806040u, 8, 1},
    {0xE806070u, 8, 3},
    {0xE806090u, 16, 17},
    {0xE806410u, 16, 132},
    {0xE806C48u, 8, 272},
};
static const uint8_t TAB_ROW_PTRS[] = { 0, 16, 24, 32, 40, 88, 96 };
#endif
