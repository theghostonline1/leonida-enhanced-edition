"""The 64-bit pointers in the LEONIDA tab's data (patches.h, g_names): writes and checks src/tab_pointers.h.

The tab's lines are written for eboot base 0x400000. From firmware 14 the game loads somewhere else on every start, so
the payload adds the difference to every pointer in them (src/tab_base.h) and needs to know where the pointers are. A
range check on the values cannot tell: some label hashes look like addresses. This follows the tables the way the game
and tabrows.py read them.

  python3 -B src/port/tab_pointers.py           compare tab_pointers.h with patches.h (the Makefile runs this)
  python3 -B src/port/tab_pointers.py --write   write tab_pointers.h, after tabrows.py changed the tab's data
"""
import re
import struct
import sys
from pathlib import Path

import tabrows
from tabrows import BASE, LABELS, ROW_LIST, TAB_END, Mem

SRC = Path(__file__).resolve().parent.parent
OUT = SRC / "tab_pointers.h"
LINE = re.compile(r'\{(0x[0-9A-Fa-f]+), (\d+), "([0-9a-f]*)", "([0-9a-f]*)"\}')
TAB = (0xE804EC0, TAB_END)
BSS = (0xE6E1DA8, 0xE6E4000)
IMAGE_END = 0xE840000             # end of the own memory block, the highest address a tab pointer can have
ROW_SIZE = 104
ROW_FIELDS = (0, 16, 24, 32, 40, 88, 96)   # list link, value, item vtable, two links, accessor, title record
# The settings page's records from 1.2.0 that no row list leads to: page object, accessor and its functions, the
# (global, offset) table, two list heads in the bss tail.
FIXED = {0xE806040, 0xE806070, 0xE806078, 0xE806080, 0xE6E3200, 0xE6E3208} | set(range(0xE806090, 0xE8061A0, 16))


def tab_lines(header):
    body = header.partition("g_names[] = {")[2].partition("};")[0]
    out = {}
    for m in LINE.finditer(body):
        at = int(m[1], 16)
        if any(lo <= at < hi for lo, hi in (TAB, BSS)):
            out[at] = bytes.fromhex(m[4])
    return out


def pointers(data):
    """Addresses of the pointers, the row objects' ones left out: every 104-byte line has them at ROW_FIELDS."""
    mem = Mem(data)
    slots = set(FIXED)
    n = mem.q(LABELS)
    objs = LABELS + 8 + 16 * n
    slots.update(range(LABELS + 16, objs, 16))                 # n (hash, object) entries
    slots.update(range(objs, objs + 16 * n + 64, 8))           # n (vtable, text) objects and their vtable
    at = ROW_LIST
    rows = []
    while mem.q(at):                                           # the row list, up to its null
        rows.append(mem.q(at) - BASE)
        slots.add(at)
        at += 8
    objects = {a for a, d in data.items() if len(d) == ROW_SIZE}
    if not set(rows) <= objects:
        raise SystemExit("a row in the list is not a 104-byte line")
    for a in sorted(slots) + [a + f for a in sorted(objects) for f in ROW_FIELDS]:
        v = mem.q(a)
        if v and not BASE < v < BASE + IMAGE_END:
            raise SystemExit(f"{a:#x} holds {v:#x}: not a pointer")
    for a, d in data.items():                                  # no pointer may cross the end of a line
        if any(a < s + 8 and s < a and s + 8 > a for s in slots) or any(s < a + len(d) < s + 8 for s in slots):
            raise SystemExit(f"a pointer crosses the edge of line {a:#x}")
    return sorted(slots)


def runs(slots):
    out = []
    i = 0
    while i < len(slots):
        step = slots[i + 1] - slots[i] if i + 1 < len(slots) else 8
        n = 1
        while i + n < len(slots) and step <= 16 and slots[i + n] == slots[i] + n * step:
            n += 1
        out.append((slots[i], step if n > 1 else 8, n))
        i += n
    return out


def header(slots):
    lines = [f"    {{0x{a:X}u, {step}, {n}}}," for a, step, n in runs(slots)]
    return "\n".join([
        "/* Where the LEONIDA tab's lines (patches.h, g_names) hold pointers: {first, step, count}. The row objects are not",
        "   in the list: every 104-byte line has its pointers at TAB_ROW_PTRS. Written by port/tab_pointers.py --write. */",
        "#ifndef LEONIDA_TAB_POINTERS_H",
        "#define LEONIDA_TAB_POINTERS_H",
        "static const struct { uint32_t at; uint16_t step, n; } TAB_PTRS[] = {",
        *lines,
        "};",
        "static const uint8_t TAB_ROW_PTRS[] = { " + ", ".join(map(str, ROW_FIELDS)) + " };",
        "#endif", ""])


if __name__ == "__main__":
    if sys.argv[1:] not in ([], ["--write"]):
        raise SystemExit(__doc__)
    data = tab_lines((SRC / "patches.h").read_text(encoding="utf-8"))
    slots = pointers(data)
    text = header(slots)
    if sys.argv[1:]:
        OUT.write_text(text, encoding="utf-8", newline="\n")
    elif not OUT.exists() or OUT.read_text(encoding="utf-8") != text:
        raise SystemExit("tab_pointers.h does not match patches.h: run src/port/tab_pointers.py --write")
    rows = sum(len(d) == ROW_SIZE for d in data.values())
    print(f"tab pointers: {len(slots)} in tables, {rows} row objects with {len(ROW_FIELDS)} each")
