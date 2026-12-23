// Leonida Enhanced radio player (vi-radio.elf). The in-game station plays local MP3, FLAC, WAV and OGG files.
//   music:    /data/leonida-ee/radio/, /mnt/usb0..7/radio/ and /mnt/ext0/radio/
//   settings: /data/leonida-ee/radio/radio.txt   (mode=car|always, shuffle=1, volume=70)
//   control:  UDP 127.0.0.1:9112 (for the LEONIDA Settings rows) or /data/leonida-ee/radio/cmd.txt (fallback):
//             next | prev | pause | resume | stop | vol N | mode car|always | status (UDP only: reply line)
//   mode=car|always applies only to the legacy speaker service.
//   log:      /data/leonida-ee/radio/radio.log   (also the service's lines from UDP 9119)
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <math.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "decoders.h"
#include "playlist.h"
#include "resample.h"                           /* band-limited resampler (lowbit, PR #173) */
#include "../svc/vr_inject.h"
#include <ps5/kernel.h>
#include "onion/proc_dmap.h"
#include "../../game_build.h"                    /* title IDs and the code check the payload uses */

#define DIR_      "/data/leonida-ee/radio"
#define LOCK_PORT 9118
#define MAXT      4096
#define CHUNK     2048                         // decoded frames per read
#define PKT       512                          // stereo frames per UDP packet
#define HIGH      (48000 * 8 / 10)             // keep at most 0.8 s queued in the service

typedef struct { char pad[45]; char msg[3075]; } notify_t;
int sceKernelSendNotificationRequest(int, notify_t *, size_t, int);
int sceKernelGetAppInfo(int pid, void *info);

struct vr_hdr { char magic[4]; uint8_t type, flags; uint16_t reserved; uint32_t seq; };

static FILE *g_log;
static int g_sock = -1, g_logsock = -1;
static struct sockaddr_in g_to;
static uint32_t g_seq;

static void L(const char *fmt, ...) {
    if (!g_log) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(g_log, "[%ld.%03ld] ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
    va_list a;
    va_start(a, fmt);
    vfprintf(g_log, fmt, a);
    va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}
static void Ls(const char *s) { L("%s", s); }
static void notify(const char *fmt, ...) {
    notify_t n;
    memset(&n, 0, sizeof n);
    va_list a;
    va_start(a, fmt);
    vsnprintf(n.msg, sizeof n.msg, fmt, a);
    va_end(a);
    L("NOTE %s", n.msg);                       /* log only: no on-screen notifications (user 2026-12-01) */
}
static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* radio inject (RADIO-INJECT.md, default; /data/leonida-ee/radio/tv.txt = old TV path): the music goes into the game's own wave player
   through a ring in game memory instead of the ShellUI TV service. */
static int g_inject;
static void ri_pkt(uint8_t type, const void *data, int bytes);
static void pkt(uint8_t type, const void *data, int bytes) {
    if (g_inject) { ri_pkt(type, data, bytes); return; }
    static uint8_t b[sizeof(struct vr_hdr) + PKT * 4];
    struct vr_hdr h = {{'V', 'R', 'A', 'D'}, type, 0, 0, g_seq++};
    memcpy(b, &h, sizeof h);
    if (bytes) memcpy(b + sizeof h, data, bytes);
    sendto(g_sock, b, sizeof h + bytes, 0, (struct sockaddr *)&g_to, sizeof g_to);
}
static void set_volume(int v) { uint32_t u = v < 0 ? 0 : v > 100 ? 100 : (uint32_t)v; pkt(5, &u, 4); }

// frames queued in the service, -1 = no answer
static long ping(void) {
    pkt(4, NULL, 0);
    char r[64];
    ssize_t n = recv(g_sock, r, sizeof r - 1, 0);
    if (n <= 4 || memcmp(r, "PONG", 4)) return -1;
    r[n] = 0;
    return strtol(r + 5, NULL, 10);
}
static void drain_service_log(void) {
    char b[600];
    ssize_t n;
    while (g_logsock >= 0 && (n = recv(g_logsock, b, sizeof b - 1, MSG_DONTWAIT)) > 0) {
        b[n] = 0;
        if (n && b[n - 1] == '\n') b[n - 1] = 0;
        L("%s", b);
    }
}

// ---------------- settings + playlist ----------------
static int g_shuffle = 1, g_volume = 70, g_mode_car = 1;
static double g_target = -12;                 /* loudness=: LUFS every song is levelled to (0 = off) */
static int g_user_pause;                      /* defined below (= 1: starts Off); declared here for autostart= */
static int g_use_tags = 1;                     /* radio.txt tags=0: song names from file names only (issue #146) */
static void load_settings(void) {
    FILE *f = fopen(DIR_ "/radio.txt", "r");
    if (!f) {
        if ((f = fopen(DIR_ "/radio.txt", "w"))) {
            fprintf(f, "# Leonida Enhanced radio. Put music (mp3 / flac / wav / ogg) in /data/leonida-ee/radio/ or USB:/radio/\n# mode=car: only in vehicles (pauses on foot), mode=always: everywhere\nmode=car\nshuffle=1\nvolume=70\n# autostart=1: play right away; 0: wait for Radio -> On in the LEONIDA tab\nautostart=0\n");
            fclose(f);
        }
        return;
    }
    char l[128];
    while (fgets(l, sizeof l, f)) {
        if (!strncmp(l, "shuffle=", 8)) g_shuffle = atoi(l + 8) != 0;
        else if (!strncmp(l, "volume=", 7)) g_volume = atoi(l + 7);
        else if (!strncmp(l, "mode=", 5)) g_mode_car = strncmp(l + 5, "always", 6) != 0;
        else if (!strncmp(l, "autostart=", 10)) g_user_pause = atoi(l + 10) == 0;
        else if (!strncmp(l, "loudness=", 9)) g_target = atof(l + 9);
        else if (!strncmp(l, "tags=", 5)) g_use_tags = atoi(l + 5) != 0;
    }
    fclose(f);
}
static struct radio_track g_tracks[MAXT];
static int g_nt;
/* Stations per folder (issue #149): songs right in radio/ = folder 0 "Custom"; every subfolder of radio/ (PS5 and USB, same
   name = same station) with songs = one more folder. Each folder is its own playlist; the payload maps folder k to wheel
   station k and sends "folder k" when the player tunes it. folders.txt tells the payload the list. */
#define MAXF RADIO_MAX_FOLDERS
static struct { char name[64]; int n, *ord, pos; double start; char dirs[4][256]; int nd; char shown[48]; int cover; } g_f[MAXF];
static int g_nf, g_fcur;
static int folder_of(const char *name) {
    for (int k = 0; k < g_nf; k++) if (!strcmp(g_f[k].name, name)) return k;
    if (g_nf >= MAXF) return -1;
    snprintf(g_f[g_nf].name, sizeof g_f[g_nf].name, "%s", name);
    return g_nf++;
}
static void scan_files(const char *dir, const char *fname) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    int f = -1;
    while ((e = readdir(d)) && g_nt < MAXT) {
        if (e->d_name[0] == '.' || !vr_is_audio(e->d_name)) continue;
        char p[512]; struct stat st;
        if (snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p ||
            lstat(p, &st) || !S_ISREG(st.st_mode)) continue;
        if (f < 0) {
            if ((f = folder_of(fname)) < 0) { L("more than %d folders: %s left out", MAXF, dir); break; }
            if (g_f[f].nd < 4) snprintf(g_f[f].dirs[g_f[f].nd++], sizeof g_f[f].dirs[0], "%s", dir);   /* for station.txt / cover */
        }
        int dup = 0;                           /* the same song on the PS5 and on USB: keep one (data folder is scanned first) */
        for (int k = 0; k < g_nt && !dup; k++) {
            if (g_tracks[k].folder != f) continue;
            const char *b = strrchr(g_tracks[k].path, '/');
            dup = b && !strcmp(b + 1, e->d_name);
        }
        if (dup) { L("skip duplicate %s/%s", dir, e->d_name); continue; }
        char *path = strdup(p);
        if (!path) { L("cannot store more track names"); break; }
        g_tracks[g_nt++] = (struct radio_track){path, f};
    }
    closedir(d);
}
/* station.txt (first non-empty line, not starting with #) = the name on the wheel; cover.png / cover.jpg / cover.jpeg =
   the wheel icon: decoded (stb_image, public domain, PNG + JPEG only), centre-cropped to a square, scaled to 128x128 RGBA
   and written to /data/leonida-ee/radio/covers/<k>.rgba for the payload (issue #131, bystritskiy's idea). */
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_SIMD
#define STBI_NO_THREAD_LOCALS             /* no TLS: avoids pthread_key_* imports */
#define STBI_ASSERT(x) ((void)0)          /* no abort() import */
#define STB_IMAGE_IMPLEMENTATION
#include "../third_party/stb_image.h"
static unsigned char *read_all(const char *p, int *n) {
    FILE *f = fopen(p, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *b = sz > 0 && sz < (16 << 20) ? malloc((size_t)sz) : NULL;
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
    fclose(f); *n = (int)sz; return b;
}
static int cover_write(const char *src, int k) {
    int n = 0, w = 0, h = 0, c = 0;
    unsigned char *file = read_all(src, &n);
    if (!file) return 0;
    unsigned char *img = stbi_load_from_memory(file, n, &w, &h, &c, 4);
    free(file);
    if (!img || w < 1 || h < 1) { L("cover %s: cannot decode (%s)", src, stbi_failure_reason()); if (img) stbi_image_free(img); return 0; }
    static unsigned char out[128 * 128 * 4];
    int s = w < h ? w : h, x0 = (w - s) / 2, y0 = (h - s) / 2;
    for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) {       /* box average of the source pixels under each output pixel */
        int sx0 = x0 + x * s / 128, sx1 = x0 + (x + 1) * s / 128, sy0 = y0 + y * s / 128, sy1 = y0 + (y + 1) * s / 128;
        if (sx1 <= sx0) sx1 = sx0 + 1;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        unsigned acc[4] = {0}, cnt = 0;
        for (int yy = sy0; yy < sy1 && yy < h; yy++) for (int xx = sx0; xx < sx1 && xx < w; xx++) {
            const unsigned char *p = img + ((size_t)yy * w + xx) * 4;
            for (int q = 0; q < 4; q++) acc[q] += p[q];
            cnt++;
        }
        for (int q = 0; q < 4; q++) out[(y * 128 + x) * 4 + q] = (unsigned char)(cnt ? acc[q] / cnt : 0);
    }
    stbi_image_free(img);
    char dst[256]; snprintf(dst, sizeof dst, DIR_ "/covers/%d.rgba", k);
    FILE *f = fopen(dst, "wb");
    int ok = f && fwrite(out, 1, sizeof out, f) == sizeof out;
    if (f) fclose(f);
    L("cover %s (%dx%d) -> %s %s", src, w, h, dst, ok ? "OK" : "write failed");
    return ok;
}
static void station_info(int k) {
    radio_text(g_f[k].shown, sizeof g_f[k].shown, g_f[k].name, 1);
    g_f[k].cover = 0;
    char dst[256]; snprintf(dst, sizeof dst, DIR_ "/covers/%d.rgba", k); unlink(dst);
    for (int d = 0; d < g_f[k].nd; d++) {
        char p[512]; FILE *f;
        snprintf(p, sizeof p, "%s/station.txt", g_f[k].dirs[d]);
        if ((f = fopen(p, "r"))) {
            char l[128];
            while (fgets(l, sizeof l, f)) {
                size_t m = strlen(l); while (m && (l[m - 1] == '\n' || l[m - 1] == '\r' || l[m - 1] == ' ')) l[--m] = 0;
                char *s = l; while (*s == ' ' || *s == '\t') s++;
                if (!*s || *s == '#') continue;
                radio_text(g_f[k].shown, sizeof g_f[k].shown, s, 1);
                break;
            }
            fclose(f);
        }
        static const char *const cv[] = { "cover.png", "cover.jpg", "cover.jpeg", "cover.PNG", "cover.JPG" };
        for (int i = 0; i < 5 && !g_f[k].cover; i++) {
            snprintf(p, sizeof p, "%s/%s", g_f[k].dirs[d], cv[i]);
            if (!access(p, F_OK)) g_f[k].cover = cover_write(p, k);
        }
        if (!g_f[k].cover) {                   /* no cover.*: the first .png / .jpg / .jpeg in the folder */
            DIR *dd = opendir(g_f[k].dirs[d]); struct dirent *e;
            while (dd && !g_f[k].cover && (e = readdir(dd))) {
                const char *x = strrchr(e->d_name, '.');
                if (e->d_name[0] == '.' || !x || (strcasecmp(x, ".png") && strcasecmp(x, ".jpg") && strcasecmp(x, ".jpeg"))) continue;
                snprintf(p, sizeof p, "%s/%s", g_f[k].dirs[d], e->d_name);
                g_f[k].cover = cover_write(p, k);
            }
            if (dd) closedir(dd);
        }
    }
}
static void scan(const char *dir) {
    scan_files(dir, "Custom");
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    char names[64][64]; int nn = 0;
    while ((e = readdir(d)) && nn < (int)(sizeof names / sizeof names[0])) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= 64) continue;
        char p[512]; struct stat st;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (lstat(p, &st) || !S_ISDIR(st.st_mode)) continue;
        snprintf(names[nn++], 64, "%s", e->d_name);
    }
    closedir(d);
    for (int a = 1; a < nn; a++) for (int b = a; b > 0 && strcmp(names[b - 1], names[b]) > 0; b--) {   /* by name */
        char t[64]; memcpy(t, names[b], 64); memcpy(names[b], names[b - 1], 64); memcpy(names[b - 1], t, 64);
    }
    for (int k = 0; k < nn; k++) { char p[512]; snprintf(p, sizeof p, "%s/%s", dir, names[k]); scan_files(p, names[k]); }
}
/* ---- song tags (issue #146): "Artist - Title" from the file's own tags, the file name when there are none ----
   MP3: ID3v2.2/2.3/2.4 (TIT2/TPE1, TT2/TP1; Latin-1, UTF-16 with BOM, UTF-16BE, UTF-8), else ID3v1 at the end.
   FLAC: VORBIS_COMMENT TITLE= / ARTIST=. Out as UTF-8, control chars become spaces. */
static void tg_put(char *o, size_t n, size_t *k, uint32_t c) {
    if (c < 0x20 || c == 0x7F) c = ' ';
    char t[4]; int m;
    if (c < 0x80) { t[0] = (char)c; m = 1; }
    else if (c < 0x800) { t[0] = (char)(0xC0 | c >> 6); t[1] = (char)(0x80 | (c & 63)); m = 2; }
    else if (c < 0x10000) { t[0] = (char)(0xE0 | c >> 12); t[1] = (char)(0x80 | (c >> 6 & 63)); t[2] = (char)(0x80 | (c & 63)); m = 3; }
    else { t[0] = (char)(0xF0 | c >> 18); t[1] = (char)(0x80 | (c >> 12 & 63)); t[2] = (char)(0x80 | (c >> 6 & 63)); t[3] = (char)(0x80 | (c & 63)); m = 4; }
    if (*k + (size_t)m >= n) return;
    memcpy(o + *k, t, (size_t)m); *k += (size_t)m;
}
static void tg_trim(char *o) {
    size_t l = strlen(o);
    while (l && o[l - 1] == ' ') o[--l] = 0;
    size_t s = 0; while (o[s] == ' ') s++;
    if (s) memmove(o, o + s, strlen(o + s) + 1);
}
static void tg_text(const uint8_t *p, size_t len, char *o, size_t n) {   /* ID3 text frame body -> UTF-8 */
    size_t k = 0; o[0] = 0;
    if (!len || n < 2) return;
    uint8_t enc = p[0]; p++; len--;
    if (enc == 1 || enc == 2) {
        int be = enc == 2;
        if (len >= 2 && p[0] == 0xFF && p[1] == 0xFE) { be = 0; p += 2; len -= 2; }
        else if (len >= 2 && p[0] == 0xFE && p[1] == 0xFF) { be = 1; p += 2; len -= 2; }
        for (size_t i = 0; i + 1 < len; i += 2) {
            uint32_t c = be ? (uint32_t)(p[i] << 8 | p[i + 1]) : (uint32_t)(p[i + 1] << 8 | p[i]);
            if (!c) break;
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < len) {
                uint32_t d = be ? (uint32_t)(p[i + 2] << 8 | p[i + 3]) : (uint32_t)(p[i + 3] << 8 | p[i + 2]);
                if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); i += 2; }
            }
            tg_put(o, n, &k, c);
        }
    } else if (enc == 3) {
        for (size_t i = 0; i < len && p[i] && k + 1 < n; i++) o[k++] = p[i] < 0x20 ? ' ' : (char)p[i];
    } else {
        for (size_t i = 0; i < len && p[i]; i++) tg_put(o, n, &k, p[i]);
    }
    o[k] = 0; tg_trim(o);
}
static uint32_t tg_ss(const uint8_t *b) { return (uint32_t)(b[0] & 0x7F) << 21 | (uint32_t)(b[1] & 0x7F) << 14 | (uint32_t)(b[2] & 0x7F) << 7 | (b[3] & 0x7F); }
static void tg_id3(FILE *f, char *ti, char *ar, size_t n) {
    uint8_t h[10];
    if (fread(h, 1, 10, f) == 10 && !memcmp(h, "ID3", 3) && h[3] >= 2 && h[3] <= 4) {
        uint32_t sz = tg_ss(h + 6);
        if (sz > 4u << 20) sz = 4u << 20;
        uint8_t *t = malloc(sz ? sz : 1);
        if (t && fread(t, 1, sz, f) == sz) {
            int v = h[3]; size_t at = 0;
            if ((h[5] & 0x80) && v < 4) {                      /* tag-wide unsynchronisation (2.2 / 2.3): undo FF 00 */
                size_t w = 0;
                for (size_t i = 0; i < sz; i++) { t[w++] = t[i]; if (t[i] == 0xFF && i + 1 < sz && !t[i + 1]) i++; }
                sz = (uint32_t)w;
            }
            if ((h[5] & 0x40) && v >= 3 && sz >= 4)            /* extended header */
                at = v == 4 ? tg_ss(t) : 4 + ((uint32_t)t[0] << 24 | (uint32_t)t[1] << 16 | (uint32_t)t[2] << 8 | t[3]);
            size_t hl = v == 2 ? 6 : 10;
            while (at + hl <= sz && t[at]) {
                const uint8_t *fr = t + at; uint32_t fl;
                if (v == 2) fl = (uint32_t)fr[3] << 16 | (uint32_t)fr[4] << 8 | fr[5];
                else if (v == 4) fl = tg_ss(fr + 4);
                else fl = (uint32_t)fr[4] << 24 | (uint32_t)fr[5] << 16 | (uint32_t)fr[6] << 8 | fr[7];
                if (fl > sz - at - hl) break;
                int skip = v >= 3 && (v == 4 ? (fr[9] & 0x0E) : (fr[9] & 0xC0));   /* compressed / encrypted / unsync frame */
                if (!skip) {
                    if (!memcmp(fr, v == 2 ? "TT2" : "TIT2", v == 2 ? 3 : 4)) tg_text(fr + hl, fl, ti, n);
                    else if (!memcmp(fr, v == 2 ? "TP1" : "TPE1", v == 2 ? 3 : 4)) tg_text(fr + hl, fl, ar, n);
                }
                at += hl + fl;
            }
        }
        free(t);
    }
    if (ti[0]) return;
    uint8_t v1[128];                                           /* ID3v1: the last 128 bytes */
    if (!fseek(f, -128, SEEK_END) && fread(v1, 1, 128, f) == 128 && !memcmp(v1, "TAG", 3)) {
        size_t k = 0;
        for (int i = 3; i < 33 && v1[i]; i++) tg_put(ti, n, &k, v1[i]);
        ti[k] = 0; tg_trim(ti);
        if (!ar[0]) { k = 0; for (int i = 33; i < 63 && v1[i]; i++) tg_put(ar, n, &k, v1[i]); ar[k] = 0; tg_trim(ar); }
    }
}
static int tg_key(const uint8_t *b, const char *k) {   /* case-insensitive prefix (no strncasecmp: PS5 libc imports) */
    for (; *k; b++, k++) { uint8_t c = *b; if (c >= 'a' && c <= 'z') c -= 32; if (c != (uint8_t)*k) return 0; }
    return 1;
}
static uint32_t tg_le(const uint8_t *b) { return b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }
static void tg_flac(FILE *f, char *ti, char *ar, size_t n) {
    uint8_t h[4];
    if (fread(h, 1, 4, f) != 4 || memcmp(h, "fLaC", 4)) return;
    for (int blocks = 0; blocks < 64 && fread(h, 1, 4, f) == 4; blocks++) {
        uint32_t len = (uint32_t)h[1] << 16 | (uint32_t)h[2] << 8 | h[3];
        if ((h[0] & 0x7F) == 4) {                              /* VORBIS_COMMENT */
            uint8_t *b = len < (1u << 20) ? malloc(len ? len : 1) : NULL;
            if (b && fread(b, 1, len, f) == len && len >= 8) {
                uint64_t at = 4 + (uint64_t)tg_le(b);
                if (at + 4 <= len) {
                    uint32_t cnt = tg_le(b + at); at += 4;
                    for (uint32_t i = 0; i < cnt && at + 4 <= len; i++) {
                        uint32_t cl = tg_le(b + at); at += 4;
                        if (cl > len - at) break;
                        char *dst = NULL; uint32_t kl = 0;
                        if (cl > 6 && tg_key(b + at, "TITLE=")) { dst = ti; kl = 6; }
                        else if (cl > 7 && tg_key(b + at, "ARTIST=")) { dst = ar; kl = 7; }
                        if (dst && !dst[0]) {
                            size_t m = cl - kl < n - 1 ? cl - kl : n - 1;
                            memcpy(dst, b + at + kl, m); dst[m] = 0;
                            for (size_t j = 0; j < m; j++) if ((uint8_t)dst[j] < 0x20) dst[j] = ' ';
                            tg_trim(dst);
                        }
                        at += cl;
                    }
                }
            }
            free(b);
            return;
        }
        if (h[0] & 0x80) return;                               /* last metadata block */
        if (fseek(f, (long)len, SEEK_CUR)) return;
    }
}
static char g_song_ti[160], g_song_ar[160];   /* the song's title and artist (artist "" = none) for the wheel label */
static const char *title_of(const char *p, char *out, size_t n) {
    g_song_ti[0] = g_song_ar[0] = 0;
    if (g_use_tags) {
        char ti[160] = "", ar[160] = "";
        FILE *f = fopen(p, "rb");
        if (f) {
            const char *e = strrchr(p, '.');
            if (e && !strcasecmp(e, ".flac")) tg_flac(f, ti, ar, sizeof ti);
            else if (e && !strcasecmp(e, ".mp3")) tg_id3(f, ti, ar, sizeof ti);
            fclose(f);
        }
        if (ti[0]) {
            snprintf(g_song_ti, sizeof g_song_ti, "%s", ti); snprintf(g_song_ar, sizeof g_song_ar, "%s", ar);
            if (ar[0]) snprintf(out, n, "%s - %s", ar, ti); else snprintf(out, n, "%s", ti);
            return out;
        }
    }
    const char *b = strrchr(p, '/');
    snprintf(out, n, "%s", b ? b + 1 : p);
    char *dot = strrchr(out, '.');
    if (dot) *dot = 0;
    snprintf(g_song_ti, sizeof g_song_ti, "%s", out);
    return out;
}

// ---------------- commands ----------------
enum { C_NONE, C_NEXT, C_PREV, C_STOP, C_JUMP, C_FOLDER };
static int g_want_folder = -1;
static int g_paused;                           // what the service was told (user pause OR auto pause)
static int g_user_pause = 1, g_auto_pause;   /* starts Off: plays only after Radio -> On (LEONIDA tab / resume), unless autostart=1 */
static void apply_pause(void) {
    int eff = g_user_pause || g_auto_pause;
    if (eff == g_paused) return;
    g_paused = eff;
    pkt(eff ? 6 : 7, NULL, 0);
}
static double g_cmd_t;
static int g_ctl = -1;                         // UDP 127.0.0.1:9112 control port (LEONIDA Settings rows)
static int g_cur;                              // playlist index now playing
static char g_title[256];
static void apply_mode(void);
static int do_cmd(const char *c) {
    if (!strncmp(c, "mode", 4)) {
        const char *m = c + 4;
        while (*m == ' ') m++;
        g_mode_car = strncmp(m, "always", 6) != 0;
        apply_mode();
        notify("📻 mode: %s", g_mode_car ? "in vehicles" : "everywhere");
        return C_NONE;
    }
    if (!strncmp(c, "folder", 6)) {             /* the payload: the player tuned folder station N */
        int k = atoi(c + 6);
        if (k < 0 || k >= g_nf || k == g_fcur) return C_NONE;
        g_want_folder = k; return C_FOLDER;
    }
    if (!strncmp(c, "next", 4)) return C_NEXT;
    if (!strncmp(c, "prev", 4)) return C_PREV;
    if (!strncmp(c, "stop", 4)) return C_STOP;
    if (!strncmp(c, "pause", 5)) { g_user_pause = 1; apply_pause(); notify("📻 paused"); }
    else if (!strncmp(c, "resume", 6)) { g_user_pause = 0; apply_pause(); notify("📻 playing"); }
    else if (!strncmp(c, "vol", 3)) { g_volume = atoi(c + 3); set_volume(g_volume); notify("📻 volume %d", g_volume); }
    return C_NONE;
}
static int poll_cmd(void) {
    int r = C_NONE;
    char c[128];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t n;
    while (r == C_NONE && g_ctl >= 0 && (n = recvfrom(g_ctl, c, sizeof c - 1, MSG_DONTWAIT, (struct sockaddr *)&from, &fl)) > 0) {
        c[n] = 0;
        while (n && (c[n - 1] == '\n' || c[n - 1] == '\r')) c[--n] = 0;
        L("ctl: %s", c);
        if (!strncmp(c, "status", 6)) {
            char a[400];
            int m = snprintf(a, sizeof a, "%s %d/%d vol %d mode %s %s", g_paused ? "paused" : "playing", g_cur + 1, g_nt,
                             g_volume, g_mode_car ? "car" : "always", g_title);
            sendto(g_ctl, a, m, 0, (struct sockaddr *)&from, fl);
            continue;
        }
        r = do_cmd(c);
    }
    if (r != C_NONE || now_s() - g_cmd_t < 0.5) return r;
    g_cmd_t = now_s();
    drain_service_log();
    FILE *f = fopen(DIR_ "/cmd.txt", "r");
    if (!f) return C_NONE;
    if (!fgets(c, sizeof c, f)) c[0] = 0;
    fclose(f);
    unlink(DIR_ "/cmd.txt");
    return do_cmd(c);
}

// ---------------- the game: "in a vehicle" (GTA VI PPSA38500 v01.003.001) ----------------
// The vehicle lookup at 0x6A10D4A calls 0x106D0. Live field validation is pending.
#define RVA_ECS_STR  0xDC0927Cu   // u32 component slots per entity
#define RVA_ECS_WRD  0xDC09288u   // u16 component index per (entity, slot)
#define RVA_ECS_TBL  0xDC09298u   // {base +0, stride +8} at +0x470/+0x478 for slot 0x47
#define ECS_SLOT_VEH 0x47
#define VEH_FLAG_IN  0x20         // component +0x10, vehicle at +0x8A8
static pid_t g_gpid = -1;
static uint64_t g_gbase;
static double g_gchk, g_gpoll, g_vpoll;
static int g_inveh = -1;                       // -1 unknown / no game, 0 on foot, 1 in a vehicle
static int title_of_pid(pid_t pid, char out[16]) {
    uint8_t info[0x100];
    memset(info, 0, sizeof info);
    if (sceKernelGetAppInfo(pid, info)) return -1;
    for (size_t i = 0; i + 9 <= sizeof info; i++) {
        size_t k;
        for (k = 0; k < 9; k++) {
            uint8_t c = info[i + k];
            if (k < 4 ? (c < 'A' || c > 'Z') : (c < '0' || c > '9')) break;
        }
        if (k == 9) { memcpy(out, info + i, 9); out[9] = 0; return 0; }
    }
    return -1;
}
static char g_gtid[16];                        // find_gta: the title ID of the game it found
static pid_t find_gta(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t sz = 0;
    uint8_t *buf, *p;
    pid_t found = -1;
    char tid[16];
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) || !(buf = malloc(sz))) return -1;
    if (sysctl(mib, 4, buf, &sz, NULL, 0)) { free(buf); return -1; }
    for (p = buf; p < buf + sz;) {
        struct kinfo_proc *ki = (struct kinfo_proc *)p;
        if (ki->ki_structsize <= 0) break;
        p += ki->ki_structsize;
        if (ki->ki_pid <= 0 || strncmp(ki->ki_comm, "eboot.bin", 9)) continue;
        if (!title_of_pid(ki->ki_pid, tid) && game_title_known(tid)) { found = ki->ki_pid; memcpy(g_gtid, tid, 10); break; }
    }
    free(buf);
    return found;
}
static int grd(uint64_t va, void *dst, size_t n) { return g_gpid >= 0 && onion_proc_copyout(g_gpid, va, dst, n) == 0; }
/* A game is written to only once its code is the one the payload checks (game_build.h), at the base the player
   uses: a game of another build or with another layout is left alone, as the payload leaves it. */
static pid_t g_gcand, g_grej = -1;             // pid being checked; pid refused (its code differs)
static uint64_t g_gcbase;                      // where the pid being checked has its eboot
/* From firmware 14 the game loads at a different address on every start. 0 = not known yet: checked again later. */
static uint64_t eboot_base(pid_t pid) {
    uint32_t h;
    if (kernel_dynlib_handle(pid, "eboot.bin", &h)) return 0;
    intptr_t b = kernel_dynlib_mapbase_addr(pid, h);
    return b > 0 ? (uint64_t)b : 0;
}
static int gcrd(uint64_t va, void *dst, size_t n) { return onion_proc_copyout(g_gcand, va, dst, n) ? -1 : 0; }
static int gwr(uint64_t va, const void *src, size_t n) { return g_gpid >= 0 && onion_proc_copyin(g_gpid, va, src, n) == 0; }

// ---------------- radio ring and shared player state ----------------
#define RI_MAGIC  0x44415249u                  /* "IRAD", written by the payload */
#define RI_NFR    65536u                       /* ring frames */
#define RI_BLK    0xC00u                       /* the cave's block before the ring data */
#define RI_HIGH   (48000 * 3 / 10)             /* keep 0.3 s queued in the game */
struct ri_st { uint64_t mallocfn, ring; uint32_t wpos, rpos, target, clock; float gain; uint32_t hr, lock, ver; };
static uint64_t g_ri_ring;                     /* ring we are writing to (0 = not ready) */
static uint32_t g_ri_w;                        /* our write position (frames) */
static uint32_t g_ri_flush;
static double g_ri_log;
static char g_ri_title[RADIO_SONG_SIZE];
static void ri_title(void) {                   /* the current song name into the game (also after the game cleared it) */
    if (g_gpid < 0) return;
    size_t n = strnlen(g_ri_title, sizeof g_ri_title - 1);
    char b[RADIO_SONG_SIZE]; memcpy(b, g_ri_title, n); b[n] = 0;
    gwr(g_gbase + RADIO_SONG, b, n + 1);
}
static int ri_state(struct ri_st *st) {
    return grd(g_gbase + RADIO_STATE, st, sizeof *st) && st->ver == RI_MAGIC;
}
static void ri_gain(void) {
    float gn = (float)(g_volume < 0 ? 0 : g_volume > 100 ? 100 : g_volume) / 100.0f / 32768.0f;
    gwr(g_gbase + RADIO_STATE + 0x20, &gn, 4);
}
/* frames queued in the game, -1 = no ring yet (payload not installed / game not running) */
static void lb_watch(uint32_t rpos, uint32_t queued);
static long ri_fill(void) {
    struct ri_st st;
    if (g_gpid < 0 || !ri_state(&st) || !st.ring) { g_ri_ring = 0; return -1; }
    if (st.ring != g_ri_ring) {                /* new ring (game start): continue where the cave reads */
        g_ri_ring = st.ring; g_ri_w = st.rpos;
        gwr(g_gbase + RADIO_STATE + 0x10, &g_ri_w, 4);
        ri_gain();
        ri_title();
        L("inject: ring %llx, read pos %u, target %x", (unsigned long long)st.ring, st.rpos, st.target);
    }
    if (now_s() - g_ri_log > 60) {
        g_ri_log = now_s();
        ri_title();
        uint32_t c[4] = {0}; grd(g_gbase + RADIO_STATE + 0x30, c, 16);
        L("inject: w %u r %u target %x calls %u hits %u under %u allocs %u", g_ri_w, st.rpos, st.target, c[0], c[1], c[2], c[3]);
    }
    uint32_t q = g_ri_w - st.rpos;
    if (q > RI_NFR) {                          /* the cave restarted from our position: start again there */
        g_ri_w = st.rpos; gwr(g_gbase + RADIO_STATE + 0x10, &g_ri_w, 4); q = 0;
    }
    lb_watch(st.rpos, q);
    return (long)q;
}
static void ri_pkt(uint8_t type, const void *data, int bytes) {
    if (type == 5) { ri_gain(); return; }      /* volume: g_volume is already set */
    if (type == 8) {                           /* next / previous: drop what is queued */
        g_ri_flush++; gwr(g_gbase + RADIO_STATE + 0x40, &g_ri_flush, 4); return;
    }
    if (type != 2 || !g_ri_ring || bytes <= 0) return;
    const uint8_t *p = data;
    uint32_t n = (uint32_t)bytes / 4;
    while (n) {
        uint32_t at = g_ri_w & (RI_NFR - 1), k = RI_NFR - at < n ? RI_NFR - at : n;
        if (!gwr(g_ri_ring + RI_BLK + (uint64_t)at * 4, p, (size_t)k * 4)) { L("inject: ring write failed"); g_ri_ring = 0; return; }
        g_ri_w += k; p += k * 4; n -= k;
    }
    gwr(g_gbase + RADIO_STATE + 0x10, &g_ri_w, 4);
}
// 1 in a vehicle, 0 on foot, -1 unknown (no player ped yet / loading)
// ---------------- live broadcast (idea from lowbit's viradio, PR #122) ----------------
/* Custom runs like a real station: while nobody hears it (the game does not take music from the ring) its time keeps
   going, so tuning back in lands where the station is now (maybe the next song). Time = the game clock (u32 ms at RVA
   0xACEF23C, last word of the 16-byte update at 0x4380BE3). Recheck pause and slow time in game.
   The car with its engine running keeps taking music, so it never counts as away. */
#define RVA_GAME_MS 0xACEF23Cu
static uint32_t g_lb_rpos, g_lb_ms;
static int g_lb_have, g_lb_away;
static double g_lb_jump;                        /* > 0: seconds the station moved on while away */
static void lb_watch(uint32_t rpos, uint32_t queued) {
    uint32_t ms;
    if (!grd(g_gbase + RVA_GAME_MS, &ms, 4)) { g_lb_have = 0; return; }
    if (!g_lb_have) { g_lb_have = 1; g_lb_rpos = rpos; g_lb_ms = ms; g_lb_away = 0; return; }
    if (rpos != g_lb_rpos) {
        uint32_t away = ms - g_lb_ms;
        if (g_lb_away && away > 1500 && away < 6u * 3600 * 1000) {
            g_lb_jump = away / 1000.0;
            L("broadcast: back on Custom after %.1f s (game time) away", g_lb_jump);
        }
        g_lb_rpos = rpos; g_lb_ms = ms; g_lb_away = 0;
    } else if (queued >= RI_HIGH / 2 && ms - g_lb_ms > 1500) g_lb_away = 1;   /* full and nobody takes it */
    else if (queued < RI_HIGH / 2) g_lb_ms = ms;                               /* we are behind, not them */
}

// ---------------- loudness levelling (idea from lowbit's viradio, PR #122) ----------------
/* ITU-R BS.1770 integrated loudness (K-weighting, 400 ms blocks with 75 % overlap, gates -70 LUFS absolute and
   -10 LU relative), measured once per song in the player's idle time and cached in loudness.txt. Each song is then
   played at g_target LUFS (gain limited to -24..+6 dB), with a peak limiter so it never clips. */
#define LOUD_CACHE DIR_ "/loudness.txt"
static double g_lufs[MAXT];                     /* 0 = not measured yet, <= -99 = could not */
static double g_dur[MAXT];                      /* seconds, 0 = unknown, < 0 = unreadable */
static long g_fsize[MAXT];
static long fsize(const char *p) { struct stat st; return stat(p, &st) ? -1 : (long)st.st_size; }
static float track_gain(int i) {
    if (g_target == 0) return 1.0f;
    double l = i >= 0 && i < g_nt ? g_lufs[i] : 0, db;
    if (l > -99 && l < 0) db = g_target - l;
    else db = g_target + 8;                     /* not measured yet: a typical modern master (about -8 LUFS) */
    if (db < -24) db = -24;
    if (db > 6) db = 6;
    return (float)pow(10, db / 20);
}
static double track_dur(int i) {
    if (g_dur[i] == 0) {
        unsigned r = 0, c = 0; vr_dec *d = vr_open(g_tracks[i].path, &r, &c);
        unsigned long long n = d ? vr_length(d) : 0;
        g_dur[i] = d && n && r ? (double)n / r : -1;
        if (d) vr_close(d);
    }
    return g_dur[i];
}
static struct {
    int track; vr_dec *d; unsigned rate, ch, hop, in_hop;
    double b[3], a[3], ha[3], z[2][4], acc, *sub; size_t nsub, cap; long total;
} g_m = { .track = -1 };
static void meter_open(int i) {
    memset(&g_m, 0, sizeof g_m);
    g_m.track = i;
    if (!(g_m.d = vr_open(g_tracks[i].path, &g_m.rate, &g_m.ch)) || !g_m.rate) return;
    double fs = g_m.rate, f0 = 1681.974450955533, G = 3.999843853973347, Q = 0.7071752369554196;   /* stage 1: high shelf */
    double K = sin(M_PI * f0 / fs) / cos(M_PI * f0 / fs), Vh = pow(10, G / 20), Vb = pow(Vh, 0.4996667741545416), a0 = 1 + K / Q + K * K;
    g_m.b[0] = (Vh + Vb * K / Q + K * K) / a0; g_m.b[1] = 2 * (K * K - Vh) / a0; g_m.b[2] = (Vh - Vb * K / Q + K * K) / a0;
    g_m.a[1] = 2 * (K * K - 1) / a0; g_m.a[2] = (1 - K / Q + K * K) / a0;
    f0 = 38.13547087602444; Q = 0.5003270373238773;                                                 /* stage 2: high pass */
    K = sin(M_PI * f0 / fs) / cos(M_PI * f0 / fs); a0 = 1 + K / Q + K * K;
    g_m.ha[1] = 2 * (K * K - 1) / a0; g_m.ha[2] = (1 - K / Q + K * K) / a0;
    g_m.hop = g_m.rate / 10;                     /* 100 ms sums: 4 make a 400 ms block, stepping 100 ms */
}
static double gated(void) {
    double sum = 0, g = 0; size_t nb = 0, ng = 0;
    for (size_t i = 3; i < g_m.nsub; i++) {
        double p = (g_m.sub[i] + g_m.sub[i - 1] + g_m.sub[i - 2] + g_m.sub[i - 3]) / 4;
        if (-0.691 + 10 * log10(p + 1e-20) > -70) { sum += p; nb++; }
    }
    if (!nb) return -100;
    double rel = -0.691 + 10 * log10(sum / nb) - 10;
    for (size_t i = 3; i < g_m.nsub; i++) {
        double p = (g_m.sub[i] + g_m.sub[i - 1] + g_m.sub[i - 2] + g_m.sub[i - 3]) / 4, l = -0.691 + 10 * log10(p + 1e-20);
        if (l > -70 && l > rel) { g += p; ng++; }
    }
    return ng ? -0.691 + 10 * log10(g / ng) : -100;
}
static void meter_finish(void) {
    int i = g_m.track;
    double l = g_m.d ? gated() : -100, dur = g_m.d && g_m.rate ? (double)g_m.total / g_m.rate : 0;
    if (g_m.d) vr_close(g_m.d);
    free(g_m.sub);
    g_lufs[i] = l;
    if (dur > 0) g_dur[i] = dur;
    FILE *f = fopen(LOUD_CACHE, "a");
    if (f) { fprintf(f, "%.2f %.3f %ld %s\n", l, dur, g_fsize[i], g_tracks[i].path); fclose(f); }
    L("loudness: %.1f LUFS, %.0f s: %s", l, dur, g_tracks[i].path);
    memset(&g_m, 0, sizeof g_m); g_m.track = -1;
}
/* a slice of work (about 16k frames): the next song without a value, starting with the one on air */
static void meter_step(void) {
    if (g_target == 0) return;
    if (g_m.track < 0) {
        for (int k = 0; k < g_nt && g_m.track < 0; k++) {
            int i = (g_cur + k) % g_nt;
            if (g_lufs[i] != 0) continue;
            meter_open(i);
            if (!g_m.d) meter_finish();          /* unreadable: stored as -100 */
            else break;
        }
        if (g_m.track < 0) return;
    }
    static int16_t buf[2048 * 8];
    for (int chunk = 0; chunk < 8; chunk++) {
        long n = vr_read(g_m.d, buf, 2048);
        if (n <= 0) { meter_finish(); return; }
        g_m.total += n;
        unsigned chs = g_m.ch > 2 ? 2 : g_m.ch;
        for (long i = 0; i < n; i++) {
            for (unsigned c = 0; c < chs; c++) {
                double x = buf[i * g_m.ch + c] / 32768.0, *z = g_m.z[c];
                double y1 = g_m.b[0] * x + z[0];
                z[0] = g_m.b[1] * x - g_m.a[1] * y1 + z[1];
                z[1] = g_m.b[2] * x - g_m.a[2] * y1;
                double y2 = y1 + z[2];                 /* high pass: b = {1, -2, 1} */
                z[2] = -2 * y1 - g_m.ha[1] * y2 + z[3];
                z[3] = y1 - g_m.ha[2] * y2;
                g_m.acc += y2 * y2;
            }
            if (++g_m.in_hop == g_m.hop) {
                if (g_m.nsub == g_m.cap) {
                    size_t cap = g_m.cap ? g_m.cap * 2 : 4096; double *np = realloc(g_m.sub, cap * sizeof *np);
                    if (!np) { meter_finish(); return; }
                    g_m.sub = np; g_m.cap = cap;
                }
                g_m.sub[g_m.nsub++] = g_m.acc / g_m.hop * (chs == 1 ? 2 : 1);   /* mono counts on both sides */
                g_m.acc = 0; g_m.in_hop = 0;
            }
        }
    }
}
static void load_loudness(void) {
    for (int i = 0; i < g_nt; i++) g_fsize[i] = fsize(g_tracks[i].path);
    FILE *f = fopen(LOUD_CACHE, "r"); char line[700]; int hit = 0;
    while (f && fgets(line, sizeof line, f)) {
        double l, dur; long sz; int off = 0;
        if (sscanf(line, "%lf %lf %ld %n", &l, &dur, &sz, &off) < 3 || !off) continue;
        for (char *q = line; *q; q++) if (*q == '\r' || *q == '\n') { *q = 0; break; }
        for (int i = 0; i < g_nt; i++)
            if (!strcmp(g_tracks[i].path, line + off) && g_fsize[i] == sz) { g_lufs[i] = l; if (dur > 0) g_dur[i] = dur; hit++; }
    }
    if (f) fclose(f);
    L("loudness: target %.1f LUFS, %d of %d songs known from loudness.txt", g_target, hit, g_nt);
}

static int in_vehicle(void) {
    uint64_t ped = 0, words = 0, tbl = 0, cbase = 0, cstride = 0;
    uint32_t id = 0, slots = 0, fl = 0;
    uint16_t w = 0;
    if (!grd(g_gbase + RADIO_PED, &ped, 8) || !ped || !grd(ped + 0x9C, &id, 4)) return -1;
    if ((id & 0x3E0000) != 0x60000) return -1;
    if (!grd(g_gbase + RVA_ECS_STR, &slots, 4) || !grd(g_gbase + RVA_ECS_WRD, &words, 8) || !words) return -1;
    uint32_t idx = (id & 0x1FFFF) * slots + ECS_SLOT_VEH;
    if (!grd(words + (uint64_t)idx * 2, &w, 2)) return -1;
    if (w == 0xFFFF) return 0;                 // no such component: on foot
    if (!grd(g_gbase + RVA_ECS_TBL, &tbl, 8) || !tbl) return -1;
    if (!grd(tbl + ECS_SLOT_VEH * 0x10, &cbase, 8) || !grd(tbl + ECS_SLOT_VEH * 0x10 + 8, &cstride, 8)) return -1;
    if (!grd(w * cstride + cbase + 0x10, &fl, 4)) return -1;
    return (fl & VEH_FLAG_IN) ? 1 : 0;
}
static int poll_game(void) {
    double t = now_s();
    if (t - g_gpoll < 0.25) return C_NONE;     // 4 reads a second
    g_gpoll = t;
    if (g_gpid < 0 || t - g_gchk > 3.0) {     // (re)find GTA VI every 3 s
        g_gchk = t;
        pid_t p = find_gta();
        if (p != g_grej) g_grej = -1;
        if (p >= 0 && p != g_gpid) {
            g_gcand = p;
            g_gcbase = eboot_base(p);
            enum game_build b = p == g_grej ? GAME_MISMATCH : game_build_check(g_gcbase, gcrd);
            if (b == GAME_MISMATCH && p != g_grej) {
                L("game: pid %d left alone: not the " GAME_VERSION " code at 0x%llx", (int)p, (unsigned long long)g_gcbase);
                g_grej = p;
            }
            if (b != GAME_MATCH) p = -1;       // unreadable: checked again at the next poll
        }
        if (p != g_gpid) {
            g_gpid = p;
            g_inveh = -1;
            if (p >= 0) {
                g_gbase = g_gcbase;
                L("game: GTA VI %s pid %d (eboot base 0x%llx, code checked)", g_gtid, (int)p, (unsigned long long)g_gbase);
            }
            else L("game: GTA VI not running");
        }
    }
    if (g_gpid < 0) { g_auto_pause = g_mode_car && !g_inject; apply_pause(); return C_NONE; }
    if (t - g_vpoll >= 0.25) {
        g_vpoll = t;
        int v = in_vehicle();
        if (v >= 0 && v != g_inveh) { L("vehicle: %s", v ? "in" : "out"); g_inveh = v; }
    }
    g_auto_pause = g_mode_car && g_inveh != 1 && !g_inject;   /* inject: the game decides where it is heard */
    apply_pause();
    return C_NONE;
}

static void apply_mode(void) {
    g_auto_pause = g_mode_car && (g_gpid < 0 || g_inveh != 1) && !g_inject;
    apply_pause();
}

// waits until the service has room (or a command arrives)
static int wait_room(void) {
    for (;;) {
        int c = poll_cmd();
        if (!c) c = poll_game();
        if (c) return c;
        if (g_paused) { g_lb_have = 0; meter_step(); usleep(20000); continue; }
        if (g_inject) {                        /* no ring yet: wait (the cave allocates it on its first call) */
            long q = ri_fill();
            if (g_lb_jump > 0) return C_JUMP;
            if (q >= 0 && q < RI_HIGH) return C_NONE;
            double t0 = now_s(), want = q < 0 ? 0.1 : 0.02;
            meter_step();                      /* idle time: measure loudness */
            double left = want - (now_s() - t0);
            usleep(left > 0.001 ? (useconds_t)(left * 1e6) : 1000);
            continue;
        }
        long q = ping();
        if (q < 0 || q < HIGH) return C_NONE;
        usleep(20000);
    }
}

// plays one track; returns the command that ended it (C_NONE = track finished)
static double g_pos_s;                         /* seconds of the current song sent so far */
static float g_lvl, g_lim = 1;                  /* song level gain (glides), limiter gain */
static int play(const char *path, double start) {
    unsigned rate = 0, ch = 0;
    vr_dec *d = vr_open(path, &rate, &ch);
    if (!d) { L("cannot open %s", path); return C_NONE; }
    g_pos_s = 0;
    if (start > 0.5 && !vr_seek(d, (unsigned long long)(start * rate))) g_pos_s = start;
    g_lvl = track_gain(g_cur);
    notify("📻 %s", title_of(path, g_title, sizeof g_title));
    if (g_inject) {
        radio_title(g_ri_title, g_f[g_fcur].shown, g_song_ti, g_song_ar);
        ri_title();
    }
    L("playing %s (%u Hz, %u ch) at %.0f s, level %.2f", path, rate, ch, g_pos_s, g_lvl);
    static int16_t in[CHUNK * 8];
    static int16_t out[PKT * 2];
    static float outf[PKT * 2];
    rs_t rs;                                     // to 48 kHz (resample.h, lowbit PR #173; was linear interpolation)
    if (rs_open(&rs, rate, CHUNK)) { L("cannot play %u Hz", rate); vr_close(d); return C_NONE; }
    int k = 0, end = 0, cmd = C_NONE;
    while (!end) {
        long got = vr_read(d, in, CHUNK);
        if (got > 0) rs_push(&rs, in, got, ch);
        else { rs_flush(&rs); end = 1; }
        for (int n; (n = rs_pull(&rs, outf + 2 * k, PKT - k)) > 0;) {
            if ((k += n) == PKT) {
                if ((cmd = wait_room())) goto done;
                /* level (glides to the measured value) and a peak limiter: never above 30000 */
                float g0 = g_lvl, g1 = g_lvl + (track_gain(g_cur) - g_lvl) * 0.02f, peak = 0;
                for (int j = 0; j < PKT * 2; j++) { float v = fabsf(outf[j]) * g1; if (v > peak) peak = v; }
                if (peak * g_lim > 30000.0f) g_lim = 30000.0f / peak;
                for (int j = 0; j < PKT; j++) {
                    float g = (g0 + (g1 - g0) * j / PKT) * g_lim;
                    for (int c = 0; c < 2; c++) { float v = outf[2 * j + c] * g; out[2 * j + c] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
                }
                g_lvl = g1; g_lim += (1.0f - g_lim) * 0.002f;
                pkt(2, out, PKT * 4);
                g_pos_s += (double)PKT / 48000.0;
                k = 0;
            }
        }
    }
    if (k) {
        for (int j = 0; j < k * 2; j++) { float v = outf[j] * g_lvl * g_lim; out[j] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
        pkt(2, out, k * 4);
        g_pos_s += (double)k / 48000.0;
    }
    if (g_dur[g_cur] == 0 && g_pos_s > 0) g_dur[g_cur] = g_pos_s;   /* played to its end: its length, without reading it again */
done:
    rs_close(&rs);
    vr_close(d);
    return cmd;
}

int main(void) {
    mkdir("/data/leonida-ee", 0777);
    mkdir(DIR_, 0777);
    g_log = fopen(DIR_ "/radio.log", "w");
    L("Leonida Enhanced radio player for GTA VI 01.003.001");

    int lock = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in la;
    memset(&la, 0, sizeof la);
    la.sin_family = AF_INET;
    la.sin_port = htons(LOCK_PORT);
    la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (lock < 0 || bind(lock, (struct sockaddr *)&la, sizeof la)) { notify("📻 radio already running"); return 1; }

    g_logsock = socket(AF_INET, SOCK_DGRAM, 0);
    la.sin_port = htons(9119);
    if (bind(g_logsock, (struct sockaddr *)&la, sizeof la)) { close(g_logsock); g_logsock = -1; }

    g_ctl = socket(AF_INET, SOCK_DGRAM, 0);
    la.sin_port = htons(9112);
    if (bind(g_ctl, (struct sockaddr *)&la, sizeof la)) { L("control port 9112 busy: cmd.txt only"); close(g_ctl); g_ctl = -1; }

    load_settings();
    scan(DIR_);
    for (int u = 0; u < 8; u++) { char p[32]; snprintf(p, sizeof p, "/mnt/usb%d/radio", u); scan(p); }
    scan("/mnt/ext0/radio");   /* PS5 extended storage (USB) */
    if (!g_nt) { notify("📻 no music found in %s, USB:/radio or /mnt/ext0/radio", DIR_); return 1; }
    qsort(g_tracks, g_nt, sizeof g_tracks[0], radio_track_order);
    if (g_shuffle) {
        srand((unsigned)time(NULL));
        for (int i = g_nt - 1; i > 0; i--) {
            int j = rand() % (i + 1);
            struct radio_track x = g_tracks[i]; g_tracks[i] = g_tracks[j]; g_tracks[j] = x;
        }
    }
    L("%d tracks, shuffle %d, volume %d, mode %s", g_nt, g_shuffle, g_volume, g_mode_car ? "car" : "always");
    {
        static int order[MAXT];
        int sizes[MAXF] = {0};
        for (int t = 0; t < g_nt; t++) sizes[g_tracks[t].folder]++;
        int next = 0;
        for (int k = 0; k < g_nf; k++) {
            g_f[k].ord = order + next;
            next += sizes[k];
            g_f[k].n = 0;
        }
        for (int t = 0; t < g_nt; t++) {
            int k = g_tracks[t].folder;
            g_f[k].ord[g_f[k].n++] = t;
        }
        FILE *ff = fopen(DIR_ "/folders.txt.tmp", "w");
        if (ff) fprintf(ff, "%d\n", g_nf);
        mkdir(DIR_ "/covers", 0777);
        for (int k = 0; k < g_nf; k++) {
            station_info(k);
            L("folder %d \"%s\" (shown \"%s\", cover %s): %d songs", k, g_f[k].name, g_f[k].shown, g_f[k].cover ? "yes" : "no", g_f[k].n);
            if (ff) fprintf(ff, "%d|%d|%d|%s\n", k, g_f[k].n, g_f[k].cover, g_f[k].shown);   /* k|songs|cover 0/1|name */
        }
        if (ff) { fclose(ff); rename(DIR_ "/folders.txt.tmp", DIR_ "/folders.txt"); }
    }
    load_loudness();

    g_inject = access(DIR_ "/tv.txt", F_OK) != 0;   /* default: the game's own radio; tv.txt = old ShellUI TV path */
    if (g_inject) L("inject: music through the game's own radio (wave player), no TV service");
    else if (vr_inject_service(Ls) < 0) { notify("📻 speaker service could not start (radio.log)"); return 1; }

    g_sock = socket(AF_INET, SOCK_DGRAM, 0);
    struct timeval tv = {.tv_sec = 0, .tv_usec = 200 * 1000};
    setsockopt(g_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    memset(&g_to, 0, sizeof g_to);
    g_to.sin_family = AF_INET;
    g_to.sin_port = htons(9110);
    g_to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    set_volume(g_volume);
    pkt(1, NULL, 0);
    apply_pause();                             /* starts Off unless autostart=1 */

    /* every folder starts on air at a random song and point (live broadcast) and keeps its place while another plays */
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    for (int k = 0; k < g_nf; k++) {
        if (!g_f[k].n) continue;
        g_f[k].pos = g_inject ? rand() % g_f[k].n : 0;
        double d = track_dur(g_f[k].ord[g_f[k].pos]);
        g_f[k].start = g_inject && d > 30 ? (rand() % 1000) / 1000.0 * (d - 20) : 0;
    }
    g_fcur = 0;
    while (g_fcur < g_nf - 1 && !g_f[g_fcur].n) g_fcur++;
    L("broadcast starts in folder %d \"%s\" at song %d/%d, %.0f s in", g_fcur, g_f[g_fcur].name, g_f[g_fcur].pos + 1, g_f[g_fcur].n, g_f[g_fcur].start);
    for (;;) {
        int fn = g_f[g_fcur].n, pos = g_f[g_fcur].pos, i = g_f[g_fcur].ord[pos];
        double start = g_f[g_fcur].start;
        g_f[g_fcur].start = 0;
        g_cur = i;
        int c = play(g_tracks[i].path, start);
        if (c == C_STOP) break;
        if (c == C_FOLDER) {                   /* another folder station: this one keeps its place */
            g_f[g_fcur].start = g_pos_s > (double)RI_HIGH / 48000.0 ? g_pos_s - (double)RI_HIGH / 48000.0 : 0;
            pkt(8, NULL, 0);
            int k = g_want_folder; g_want_folder = -1;
            if (k >= 0 && k < g_nf && g_f[k].n) { g_fcur = k; L("folder %d \"%s\": song %d/%d at %.0f s", k, g_f[k].name, g_f[k].pos + 1, g_f[k].n, g_f[k].start); }
            continue;
        }
        if (c == C_JUMP) {                     /* the station moved on while nobody listened */
            double t = g_pos_s - (double)RI_HIGH / 48000.0 + g_lb_jump;
            g_lb_jump = 0;
            pkt(8, NULL, 0);
            track_dur(g_f[g_fcur].ord[pos]);   /* the song on air only (one file): it resumes in place */
            pos = radio_jump(g_dur, g_f[g_fcur].ord, fn, pos, &t);   /* past it, lengths known so far only */
            g_f[g_fcur].pos = pos; g_f[g_fcur].start = t;
            L("broadcast: on air now song %d/%d at %.0f s", pos + 1, fn, t);
            continue;
        }
        if (c == C_NEXT || c == C_PREV) pkt(8, NULL, 0);   // drop what is still queued of this track
        g_f[g_fcur].pos = c == C_PREV ? (pos + fn - 1) % fn : (pos + 1) % fn;
    }
    pkt(8, NULL, 0);
    pkt(3, NULL, 0);
    notify("📻 radio stopped");
    drain_service_log();
    return 0;
}
