/* The game's code changed while it runs: the LEONIDA rows and cave_guard.h. Included by vipatch.c. */
#ifndef LEONIDA_LIVE_CODE_H
#define LEONIDA_LIVE_CODE_H

static int lines_state(const struct pline *l, int n) { struct pgroup g = { "", 0, n, l }; return group_state(g_base, &g); }
static int lines_write(const struct pline *l, int n, int on) {
    static uint8_t b[2048], c[2048];             /* as apply_group: gyro code lines are 512 B (256 corrupted them) */
    for (int k = 0; k < n; k++) if (l[k].n > (int)sizeof b) return -1;   /* nothing written if a line can't fit */
    for (int k = 0; k < n; k++) {
        int i = on ? k : n - 1 - k;              /* on: caves/data first, jump last; off: jump back first */
        if (on) line_new(g_base, &l[i], b, sizeof b);
        else hexb(l[i].orig, b, sizeof b);
        if (phys_rw(g_base + l[i].rva, b, l[i].n, 1) || phys_rw(g_base + l[i].rva, c, l[i].n, 0) || memcmp(b, c, l[i].n)) return -1;
    }
    return 0;
}
/* Live code switches (the LEONIDA rows). A line whose original bytes are all zero is a cave (the eboot's tail padding or the own block),
   any other line a site in the game's code. On: the caves first (nothing jumps there yet), then the sites. Off: the
   sites go back to the game's bytes and the caves stay (a thread may still be in one; once the sites are back nothing
   enters it, and the next game starts without it). The sites are written with the game's threads stopped, as
   own_site_write does. Only for groups whose every site is one whole game instruction (or its immediate, or the
   rel32 of a call), so no stopped thread can be left inside a changed instruction; a nop after a jump to a cave is
   never run, the cave returns past it. src/port/check_live.py checks every line the LEONIDA rows switch this way. */
static int game_stop(void) {                       /* the game's threads stopped for a code write; 0 = stopped */
    if (own_gone(g_pid) || kill(g_pid, SIGSTOP)) return -1;
    usleep(10000);                                 /* a moment for every thread to reach the stop */
    if (own_gone(g_pid)) { kill(g_pid, SIGCONT); return -1; }   /* closed meanwhile: no write through its page tables */
    return 0;
}
static void game_cont(void) { kill(g_pid, SIGCONT); }   /* after every stop, also when the game is gone */
static int line_is_cave(const struct pline *l) { for (const char *h = l->orig; *h; h++) if (*h != '0') return 0; return 1; }
static int live_state(const struct pline *l, int n) {   /* 1 on, 0 off (its caves may stay), -1 neither */
    int sites = 0, on = 0, off = 0, caves = 1;
    for (int i = 0; i < n; i++) {
        int s = lines_state(&l[i], 1);
        if (s != S_DONE && s != S_ORIG) return -1;
        if (line_is_cave(&l[i])) { caves &= s == S_DONE; continue; }
        sites++; on += s == S_DONE; off += s == S_ORIG;
    }
    return on == sites && caves ? 1 : off == sites ? 0 : -1;
}
static int live_write(const struct pline *l, int n, int on) {
    int done[16], nd = 0, r = 0;
    if (n > 16) return -1;
    for (int i = 0; i < n; i++) {                  /* a line neither ours nor the game's (an older build's bytes): nothing */
        int s = lines_state(&l[i], 1);
        if (s != S_DONE && s != S_ORIG) return -1;
    }
    for (int i = 0; on && i < n; i++)
        if (line_is_cave(&l[i]) && lines_state(&l[i], 1) == S_ORIG && lines_write(&l[i], 1, 1)) return -1;
    if (game_stop()) return -1;
    for (int k = 0; k < n && !r; k++) {
        int i = on ? k : n - 1 - k;
        if (line_is_cave(&l[i]) || lines_state(&l[i], 1) == (on ? S_DONE : S_ORIG)) continue;
        if (own_gone(g_pid) || lines_write(&l[i], 1, on)) r = -1;
        else done[nd++] = i;
    }
    while (r && nd && !own_gone(g_pid)) lines_write(&l[done[--nd]], 1, !on);   /* failed: the sites done so far go back */
    game_cont();
    return r;
}
/* No Bloom and No lens flare share the force lines gL[2] and gL[3] (0x97323F: the slot strength read from 1.0;
   0x973250: the branch to the modifier apply path always taken). They stay in while either of the two is on and go
   back only when both are off. */
#define NB_FORCE (&gL[2])
static int nb_force(int want) {
    int fst = live_state(NB_FORCE, 2);
    if (fst < 0) return -1;                        /* not ours nor the game's (an older build's 23-byte line): left alone */
    if (want) return fst == 1 ? 0 : live_write(NB_FORCE, 2, 1);
    int keep = live_state(gL, 2) == 1 || live_state(gNB, 2) == 1;   /* the other patch still on */
    return keep || fst == 0 ? 0 : live_write(NB_FORCE, 2, 0);
}
#endif
