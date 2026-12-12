/*
 * arc-panel: generic player for HONGTAI USB screens (fw 3.4), such as arc's
 * 6.67" panel: a 2400x1080 landscape shown through a 1080x2400 framebuffer,
 * rotated 90 degrees cw. The bundle states the device: its display port, USB
 * id, the size it reports, its framebuffer and the rotation (90 or 270).
 *
 * The look lives in a bundle built on the Mac by `arctl build`; this program
 * only plays it. The landscape is split along x into regions that start on
 * 16-row framebuffer boundaries, so each region is a whole number of JPEG MCU
 * rows in the framebuffer (the region at the framebuffer's end may close with a
 * partial one). Animation regions are pre-encoded strips (baked here, with the
 * restart markers already numbered for their position). Stats regions are a
 * baked background plus a widget table, re-encoded only when a shown value
 * changes. A frame is the strips spliced under one header: no image work per
 * frame; animation strips go from their file to the panel by sendfile. Stats strips are
 * encoded by jpegenc.h, which gives libjpeg-turbo's bytes for this setting.
 *
 * A raw-pixel screen (the device's pixels: rgb565be or rgb565le; the 428x142
 * strip takes bare little-endian RGB565) gets the framebuffer itself, 2 bytes a
 * pixel, without the length and checksum: stats regions only, each band drawn
 * as for JPEG and packed instead of encoded.
 *
 *   arc-panel run   [--bundle DIR] [--port P]... [--once OUT.jpg [--metrics V,..] [--graphs SEED]]
 *                   [--keep-on-exit] [--keep-others] [--other P]... [--lock FILE] [--optional]
 *   arc-panel check  DIR            worst-case frame size against the 260 KB budget
 *   arc-panel off   [--usb VID:PID]... [--screen P]... [--lock FILE] [--frames WxH]... [--retry S]
 *                                   screens off, except those a player drives
 *   arc-panel info  [--usb VID:PID]... [--screen P]...
 *                                   what each screen is and answers (read only: device info)
 *
 * Idle screens: once run has its screen, it turns off every other screen of the
 * same USB id that no player drives (--keep-others leaves them as they are).
 * A player holds its port with flock(2) (and TIOCEXCL), so off and the idle
 * step skip a driven screen; FILE (default ~/.local/share/arc/screens.lock)
 * serialises finding and claiming screens, so a screen a player is restarting
 * (0x01: it re-enumerates) is not turned off before the player takes it back.
 *
 * Animation strips are baked on the build machine by arc-bake (panel/arc-bake.c),
 * which decodes JPEG frames; the player never links a decoder.
 *
 * SIGHUP reloads the bundle from the same path (normally ~/.local/share/arc/current/panel);
 * an invalid bundle is refused and the old one keeps playing.
 *
 * --optional (a second screen, such as the strip: --bundle .../current/strip):
 * without a bundle the player drives nothing and sleeps until a SIGHUP brings
 * one; a SIGHUP onto a profile without one gives the screen back (its stop)
 * and waits again. --port may be given several times: the ports to search
 * instead of every port of the USB id.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stddef.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sendfile.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "jpegenc.h"
#include "sdnotify.h"
#include "textfmt.h"

#define FB_MAX JE_W_MAX      /* largest framebuffer width and height (landscape height and width) */
#define MAX_FRAME (260 * 1024)
#define SCAN_CAP (MAX_FRAME + JE_SLACK) /* a stats scan's buffer: the budget plus the encoder's slack */
#define BAND 16              /* rows of a band: one MCU row */
#define MAX_REGIONS 8
#define MAX_WIDGETS 64
#define MAX_FONTS 16
#define MAX_RINGS 8
#define MAX_GRAPHS 8
#define HDR_CAP 1024

/* One band of framebuffer rows: where a stats band is drawn, and a scratch
 * buffer between renders (strip sums at load, the no-sendfile path). On the
 * heap, sized for the bundle's framebuffer (band_reserve at load): a static
 * buffer for the widest screen (2400) would be resident whole, and the static
 * players' data and heap are counted in full by the RSS measure (docs/players-small.md). */
static unsigned char *band;
static size_t band_cap;
static int band_reserve(size_t n) {
    if (n <= band_cap) return 0;
    unsigned char *p = realloc(band, n);
    if (!p) return -1;
    band = p; band_cap = n;
    return 0;
}

static volatile sig_atomic_t stopping, reload;
static void on_term(int s) { (void)s; stopping = 1; }
static void on_hup(int s) { (void)s; reload = 1; }

/* Messages go out with write(2): the player links no stdio (textfmt.h). */
static void die(const char *m) { tf_say(2, m, ": ", strerror(errno), "\n", NULL); exit(1); }
static int fail(const char *what, const char *detail) { tf_say(2, "bundle: ", what, " ", detail ? detail : "", "\n", NULL); return -1; }

/* dst = the strings up to NULL, joined and cut to n - 1 bytes. */
static char *join(char *dst, size_t n, ...) {
    va_list ap;
    va_start(ap, n);
    size_t k = 0;
    for (const char *s; (s = va_arg(ap, const char *));)
        while (*s && k + 1 < n) dst[k++] = *s++;
    va_end(ap);
    dst[k] = 0;
    return dst;
}

/* A small file (sysfs), NUL-terminated in buf[n]; 0 bytes when unreadable. */
static ssize_t read_small(const char *path, char *buf, size_t n) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t k = fd < 0 ? 0 : read(fd, buf, n - 1);
    if (fd >= 0) close(fd);
    if (k < 0) k = 0;
    buf[k] = 0;
    return k;
}

/* Numbers from procfs, sysfs and --metrics, read without scanf/strtod. */
static const char *skip_ws(const char *p) {
    while (*p == ' ' || (*p >= '\t' && *p <= '\r')) p++;
    return p;
}

/* An unsigned decimal after whitespace, as %llu reads procfs; NULL when there is no digit. */
static const char *scan_u64(const char *p, unsigned long long *v) {
    p = skip_ws(p);
    if (*p < '0' || *p > '9') return NULL;
    unsigned long long x = 0;
    while (*p >= '0' && *p <= '9') x = x * 10 + (unsigned)(*p++ - '0');
    *v = x;
    return p;
}

/* [-+]digits after whitespace, as atol and strtoll read it (0 when there are none). */
static long long parse_int(const char *p, const char **end) {
    p = skip_ws(p);
    int neg = *p == '-';
    if (*p == '-' || *p == '+') p++;
    long long x = 0;
    while (*p >= '0' && *p <= '9') x = x * 10 + (*p++ - '0');
    if (end) *end = p;
    return neg ? -x : x;
}

/* [-+]digits[.digits] or nan, as strtod reads it: the digits as an integer
 * divided by a power of ten is one correctly rounded IEEE division of two exact
 * values, the same double strtod returns, while there are at most 15 digits. */
static double parse_dec(const char *p, const char **end) {
    p = skip_ws(p);
    int neg = *p == '-';
    if (*p == '-' || *p == '+') p++;
    if ((p[0] | 32) == 'n' && (p[1] | 32) == 'a' && (p[2] | 32) == 'n') { if (end) *end = p + 3; return NAN; }
    unsigned long long x = 0;
    double scale = 1;
    while (*p >= '0' && *p <= '9') x = x * 10 + (unsigned)(*p++ - '0');
    if (*p == '.')
        for (p++; *p >= '0' && *p <= '9'; p++) { x = x * 10 + (unsigned)(*p - '0'); scale *= 10; }
    if (end) *end = p;
    double v = (double)x / scale;
    return neg ? -v : v;
}

/* The entries of dir named prefix*, in strcmp order (the order glob(3) gave). */
#define MAX_NAMES 64
static int list_names(const char *dir, const char *prefix, char names[][32]) {
    DIR *d = opendir(dir);
    int n = 0;
    if (!d) return 0;
    size_t pl = strlen(prefix);
    for (struct dirent *e; (e = readdir(d)) && n < MAX_NAMES;) {
        if (strncmp(e->d_name, prefix, pl) || strlen(e->d_name) >= 32) continue;
        int k = n++;
        while (k > 0 && strcmp(names[k - 1], e->d_name) > 0) { memcpy(names[k], names[k - 1], 32); k--; }
        memcpy(names[k], e->d_name, strlen(e->d_name) + 1);
    }
    closedir(d);
    return n;
}

/* ------------------------------ JPEG encoding ------------------------------ */

/* Stats strips are encoded by jpegenc.h, byte-identical to libjpeg-turbo for
 * this setting (the strips baked by arc-bake with libjpeg splice with them). */
static struct je enc;

static int sof_offset(const unsigned char *h, size_t n) {
    for (size_t i = 2; i + 8 < n;) {
        unsigned m = h[i + 1], len = (h[i + 2] << 8) | h[i + 3];
        if (m == 0xC0) return (int)i + 5;
        i += 2 + len;
    }
    return -1;
}

/* Headers must match except for the SOF image height. */
static int same_tables(const unsigned char *a, const unsigned char *b, size_t n) {
    int s = sof_offset(a, n);
    if (s < 0 || sof_offset(b, n) != s) return 0;
    return !memcmp(a, b, s) && !memcmp(a + s + 2, b + s + 2, n - s - 2);
}

static uint32_t bsum(const unsigned char *p, size_t n) {
    uint32_t s = 0;
    for (size_t i = 0; i < n; i++) s += p[i];
    return s;
}

/* --------------------------------- bundle ---------------------------------- */

enum { R_ANIM = 0, R_STATS = 1 };
enum { W_TEXT = 0, W_RING = 1, W_BAR = 2, W_GRAPH = 3 };
enum { M_CPU, M_TEMP, M_RAM, M_DISK, M_NET_DOWN, M_NET_UP, M_UPTIME_H, M_CLOCK, M_DATE, M_COUNT };
/* Metric sources a theme declares (panel.bin v4): widget metric M_COUNT + i reads
 * source i. A number from a file: after the first occurrence of key (or from the
 * start), skip `field` numbers; value = number * scale + offset, or for a counter
 * (rate) its change per second, clamped to [lo, hi]. Unavailable (no file, no
 * key, no number, first sample of a counter) is NAN: the widget shows `missing`. */
#define MAX_SOURCES 8
#define M_ALL (M_COUNT + MAX_SOURCES)
#define SOURCE_REC (128 + 32 + 4 + 4 * 8)
struct msource {
    char path[128], key[32];
    uint8_t field, rate;
    double scale, offset, lo, hi;
    int fd, have;            /* have: prev holds the last reading of a counter */
    double prev; struct timespec prev_t;
};
enum { A_LEFT, A_MID, A_RIGHT };
enum { V_ASC, V_MID, V_BASE };

/* Glyph alpha and ring thresholds stay in the compact forms the builder writes
 * (run-length rows, per-row spans): checked whole at load, decoded per band. */
#define GLYPH_W_MAX 1024
#define BUNDLE_VERSION 6
struct glyph { uint32_t cp; int16_t adv, x0, y0; uint16_t w, h; const unsigned char *rle; uint32_t rle_len; };
/* A font whose glyphs the builder turned by an angle (glyphs.bin: the font id
 * with bit 7 set, then cos and sin in Q14): each glyph's bitmap is turned about
 * its origin, and the pen runs along the turned baseline. */
struct font { int present, turned; int16_t ascent, descent, cs, sn; int n; struct glyph *g; };
/* ext[t - 1]: the x range (box-relative, [lo, hi)) of the pixels whose threshold
 * is t, found at load: a change of value redraws only the thresholds between. */
struct ringmap { int r; const unsigned char *spans; int32_t ext[100][2]; };

/* A history graph (panel.bin v6): the widget's box (x, y, w, h), line colour a
 * and fill colour b for its metric; optionally a second series (metric2, its
 * own colours) drawn on the same scale. Every `period` samples (one a second)
 * it keeps the mean of the available values, so `n` samples span n * period
 * seconds, oldest at the left. A sample is 16 bits (g_enc): no floats are kept.
 * The scale is lo..hi (fixed), or for auto lo..lo + (hi - lo) * 2^k with the
 * smallest k that holds every sample shown (hi is the floor). */
#define GRAPH_REC 32
#define G_NONE 0xFFFF      /* a sample with no value: nothing is drawn there */
struct graph {
    uint8_t wid, metric2, lw4, autoscale; /* metric2 0xFF: one series; lw4: line width in quarter pixels */
    uint8_t a2[3], b2[3], alpha[2];       /* second series' line and fill colours; fill alpha per series */
    uint16_t n, period;
    double lo, hi;
    uint16_t *hist;                       /* 2 series x n samples, a ring: hist[k * n + (head + j) % n] is sample j */
    uint16_t head, tick;                  /* head: the oldest sample (the next write); tick: samples in acc */
    uint32_t gen;                         /* bumped on every change of hist: the widget's change key */
    double acc[2]; uint16_t nacc[2];      /* the period's sum and count of available values */
};
/* Widget records are 64 bytes; a field a kind does not use is 0 there, and two
 * such fields carry options: a bar's valign byte is its direction (BAR_UP: it
 * fills from the bottom up; 0: from the left), and a text's w and h are its
 * travel (dx, dy): its anchor moves by dx p / 100, dy p / 100 (rounded toward
 * zero) at its metric's percentage p, as a bar's level does. */
#define BAR_UP 1
#define KEY_MAX 56 /* a widget's change key: its text (at most 47 bytes) after a percentage */
struct widget {
    uint8_t type, region, metric, ref, halign, valign;
    uint8_t marks;        /* a bar drawn as marks: its index in bundle.mk (0xFF: a filled bar) */
    uint8_t head;         /* a ring with a head: its index in bundle.hd (0xFF: none) */
    uint8_t follow;       /* a text that follows a ring's head: that widget's index (0xFF: fixed) */
    int16_t x, y, w, h;
    uint8_t a[3], b[3];
    int16_t lo, hi;
    char fmt[32], missing[8];
    char conv;            /* printf conversion of fmt: 'd' or 'f' (or 0 for strftime metrics) */
    char shown[KEY_MAX];  /* widget_key: last sampled text, or value as text, for change detection */
    char drawn[KEY_MAX];  /* the same, as encoded in the region's cached bands */
    int32_t dlo, dhi;     /* landscape x range it touched there */
    int16_t dpct;         /* a ring: the value encoded there */
};

/* A bar drawn as marks (panel.bin v6, an optional section after the graphs, with
 * sprites.bin): sprite `mark` repeated every `pitch` px along the box for the
 * part the value has not reached, sprite `last` (or none, 0xFF: mark) in the
 * final place, sprite `head` (or none) at the value. Sprites are straight-alpha
 * RGBA, each within the box. */
#define MARKS_REC 8
#define MAX_SPRITES 16
#define SPRITE_MAX 256
/* reached (or none, 0xFF): the sprite shown at the places the value has reached
 * (stored + 1, 0 none); stagger: every second place (the 2nd, 4th, ...) is drawn
 * that many px lower (negative: higher). */
struct marks { uint8_t wid, mark, last, head, reached; int8_t stagger; uint16_t pitch; };

/* A ring with a head (an optional section after the marks): sprite spr centred
 * at c[pct] for pct 0..100, the point of the ring's centre line at that value,
 * baked by the builder. Text widgets may follow it (widget.follow). */
#define HEAD_REC (4 + 101 * 4)
struct head { uint8_t wid, spr; int16_t c[101][2]; };
struct sprite { uint16_t w, h; const unsigned char *px; };

struct region {
    uint8_t kind;
    uint16_t x, w;                /* landscape columns x..x+w */
    uint16_t fb_row, start_row, rows; /* framebuffer rows fb_row..fb_row+w: MCU rows start_row.. (the last may be partial) */
    int fd;
    /* anim: strips are sent from the file (sendfile), never read into memory */
    uint32_t count, cur, *offs, *sums; /* sums: per-strip byte sums, computed at load */
    /* stats: the scan is one entropy-coded segment per band (MCU row) with RST
     * markers between; bands[k] locates band k's segment, valid when cached */
    unsigned char *scan; size_t scan_len; uint32_t scan_sum; int dirty, cached;
    struct { uint32_t off, len; } *bands;
};

/* The screen a bundle is built for (panel.bin v5): which display port drives
 * it, how it is found (USB id and the size it reports), and its framebuffer:
 * fb_w x fb_h, showing the landscape (fb_h x fb_w) rotated 90 degrees cw
 * (landscape x = framebuffer row, y = column fb_w-1-y) or 270 (x = row
 * fb_h-1-x, y = column y). */
enum { PX_JPEG, PX_RGB565BE, PX_RGB565LE, PX_COUNT };
struct device {
    uint8_t port, rot270, pixels; /* pixels: what a frame is (PX_*): JPEG in the length and checksum envelope, or bare RGB565 */
    uint16_t vid, pid, rep_w, rep_h, fb_w, fb_h;
};
#define DEVICE_REC 16
#define N_DISPLAY_PORTS 1 /* display_ports[] below: 0 = HONGTAI over CDC-ACM */

struct bundle {
    char dir[PATH_MAX];
    uint16_t fps; uint8_t brightness, quality;
    struct device dev;
    uint16_t lw, lh;              /* landscape size: fb_h x fb_w */
    int nreg, nwid;
    uint8_t order[MAX_REGIONS];   /* regions in framebuffer order (reversed at 270) */
    struct region reg[MAX_REGIONS];
    struct widget wid[MAX_WIDGETS];
    struct font fonts[MAX_FONTS];
    struct ringmap rings[MAX_RINGS];
    unsigned char *glyph_blob, *ring_blob;
    unsigned char hdr[HDR_CAP]; size_t hdr_len; uint32_t hdr_sum;
    struct msource src[MAX_SOURCES]; int nsrc;
    struct graph gr[MAX_GRAPHS]; int ngr;
    struct marks mk[MAX_WIDGETS]; int nmk;
    struct head hd[MAX_RINGS]; int nhd;
    struct sprite spr[MAX_SPRITES]; int nspr;
    unsigned char *sprite_blob;
};

static void bundle_free(struct bundle *b) {
    for (int i = 0; i < b->nreg; i++) {
        struct region *r = &b->reg[i];
        if (r->fd >= 0) close(r->fd);
        free(r->offs); free(r->sums); free(r->scan); free(r->bands);
    }
    for (int i = 0; i < MAX_FONTS; i++) free(b->fonts[i].g);
    for (int i = 0; i < b->nsrc; i++) if (b->src[i].fd >= 0) close(b->src[i].fd);
    for (int i = 0; i < b->ngr; i++) free(b->gr[i].hist);
    free(b->glyph_blob); free(b->ring_blob); free(b->sprite_blob);
    memset(b, 0, sizeof *b);
}

static unsigned char *slurp_at(const char *dir, const char *name, size_t *len) {
    char p[PATH_MAX];
    join(p, sizeof p, dir, "/", name, NULL);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { fail("cannot open", p); return NULL; }
    off_t n = lseek(fd, 0, SEEK_END);
    unsigned char *buf = malloc(n ? n : 1);
    if (pread(fd, buf, n, 0) != n) { close(fd); free(buf); fail("cannot read", p); return NULL; }
    close(fd);
    *len = n;
    return buf;
}

#define RD(dst, p, n) do { memcpy(&(dst), (p), (n)); (p) += (n); } while (0)

/* One row of run-length alpha into row[0..w), or skipped when row is NULL.
 * 0x00-0x3F: t+1 zeros; 0x40-0x7F: t-0x3F times 255; 0x80-0xFF: t-0x7F literals follow.
 * NULL when the data ends early or a run crosses the end of the row. */
static const unsigned char *rle_row(const unsigned char *q, const unsigned char *end, unsigned w, unsigned char *row) {
    for (unsigned x = 0; x < w;) {
        if (q >= end) return NULL;
        unsigned t = *q++, n;
        if (t < 0x80) {
            n = (t & 0x3F) + 1;
            if (n > w - x) return NULL;
            if (row) memset(row + x, t < 0x40 ? 0 : 255, n);
        } else {
            n = t - 0x7F;
            if (n > w - x || n > (size_t)(end - q)) return NULL;
            if (row) memcpy(row + x, q, n);
            q += n;
        }
        x += n;
    }
    return q;
}

static int load_glyphs(struct bundle *b) {
    size_t n;
    if (!(b->glyph_blob = slurp_at(b->dir, "glyphs.bin", &n))) return -1;
    const unsigned char *q = b->glyph_blob, *end = q + n;
    if (n < 5 || memcmp(q, "WGLY", 4)) return fail("bad", "glyphs.bin");
    int nf = q[4]; q += 5;
    for (int i = 0; i < nf; i++) {
        if (q + 7 > end) return fail("truncated", "glyphs.bin");
        int fid = q[0] & 0x7F, turned = q[0] >> 7;
        if (fid >= MAX_FONTS || b->fonts[fid].present) return fail("font id out of range", NULL);
        struct font *f = &b->fonts[fid];
        q++; RD(f->ascent, q, 2); RD(f->descent, q, 2);
        uint16_t cnt; RD(cnt, q, 2);
        f->cs = 16384; f->sn = 0;
        if (turned) {
            if (end - q < 4) return fail("truncated", "glyphs.bin");
            RD(f->cs, q, 2); RD(f->sn, q, 2);
            if (f->cs < -16384 || f->cs > 16384 || f->sn < -16384 || f->sn > 16384) return fail("bad font angle", "glyphs.bin");
        }
        f->n = cnt; f->present = 1; f->turned = turned;
        f->g = calloc(cnt ? cnt : 1, sizeof *f->g);
        for (int k = 0; k < cnt; k++) {
            struct glyph *g = &f->g[k];
            if (q + 18 > end) return fail("truncated", "glyphs.bin");
            uint32_t len;
            RD(g->cp, q, 4); RD(g->adv, q, 2); RD(g->x0, q, 2); RD(g->y0, q, 2); RD(g->w, q, 2); RD(g->h, q, 2); RD(len, q, 4);
            if (g->w > GLYPH_W_MAX) return fail("glyph too wide", "glyphs.bin");
            if (len > (size_t)(end - q)) return fail("truncated", "glyphs.bin");
            const unsigned char *r = g->rle = q, *gend = q + len;
            g->rle_len = len;
            for (int y = 0; y < g->h && r; y++) r = rle_row(r, gend, g->w, NULL);
            if (r != gend) return fail("bad glyph runs", "glyphs.bin");
            q = gend;
        }
    }
    return 0;
}

static int load_rings(struct bundle *b) {
    size_t n;
    if (!(b->ring_blob = slurp_at(b->dir, "rings.bin", &n))) return -1;
    const unsigned char *q = b->ring_blob, *end = q + n;
    if (n < 5 || memcmp(q, "ARCR", 4)) return fail("bad", "rings.bin");
    int nr = q[4]; q += 5;
    if (nr > MAX_RINGS) return fail("too many rings", NULL);
    for (int i = 0; i < nr; i++) {
        if (q + 2 > end) return fail("truncated", "rings.bin");
        uint16_t r; RD(r, q, 2);
        size_t side = 2 * (size_t)r + 1;
        b->rings[i].r = r; b->rings[i].spans = q;
        for (int t = 0; t < 100; t++) { b->rings[i].ext[t][0] = INT32_MAX; b->rings[i].ext[t][1] = INT32_MIN; }
        for (size_t y = 0; y < side; y++) { /* spans in order, inside the row */
            if (q >= end) return fail("truncated", "rings.bin");
            size_t ns = *q++, next = 0;
            for (size_t k = 0; k < ns; k++) {
                uint16_t sx, sn;
                if (end - q < 4) return fail("truncated", "rings.bin");
                RD(sx, q, 2); RD(sn, q, 2);
                if (!sn || sx < next || sx + (size_t)sn > side) return fail("bad ring span", "rings.bin");
                if (sn > (size_t)(end - q)) return fail("truncated", "rings.bin");
                for (int x = 0; x < sn; x++) {
                    int t = q[x];
                    if (t < 1 || t > 100) continue; /* never drawn */
                    int32_t *e = b->rings[i].ext[t - 1];
                    if (sx + x < e[0]) e[0] = sx + x;
                    if (sx + x + 1 > e[1]) e[1] = sx + x + 1;
                }
                q += sn; next = sx + (size_t)sn;
            }
        }
    }
    return 0;
}

/* sprites.bin: "ARCI", a count, then per sprite its width, height (1..SPRITE_MAX)
 * and width x height RGBA pixels, straight alpha. Only a bundle with marks has it. */
static int load_sprites(struct bundle *b) {
    size_t n;
    if (!(b->sprite_blob = slurp_at(b->dir, "sprites.bin", &n))) return -1;
    const unsigned char *q = b->sprite_blob, *end = q + n;
    if (n < 5 || memcmp(q, "ARCI", 4)) return fail("bad", "sprites.bin");
    int ns = q[4]; q += 5;
    if (!ns || ns > MAX_SPRITES) return fail("bad sprite count", "sprites.bin");
    for (int i = 0; i < ns; i++) {
        struct sprite *s = &b->spr[i];
        if (end - q < 4) return fail("truncated", "sprites.bin");
        RD(s->w, q, 2); RD(s->h, q, 2);
        if (!s->w || !s->h || s->w > SPRITE_MAX || s->h > SPRITE_MAX) return fail("bad sprite size", "sprites.bin");
        if ((size_t)(end - q) < (size_t)s->w * s->h * 4) return fail("truncated", "sprites.bin");
        s->px = q; q += (size_t)s->w * s->h * 4;
    }
    if (q != end) return fail("trailing bytes in", "sprites.bin");
    b->nspr = ns;
    return 0;
}

static const struct glyph *find_glyph(const struct font *f, uint32_t cp) {
    for (int i = 0; i < f->n; i++) if (f->g[i].cp == cp) return &f->g[i];
    return NULL;
}

static uint32_t utf8_next(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = *p++;
    if (c >= 0xC0 && c < 0xE0 && *p) c = ((c & 0x1F) << 6) | (*p++ & 0x3F);
    else if (c >= 0xE0 && p[0] && p[1]) { c = ((c & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F); p += 2; }
    *s = (const char *)p;
    return c;
}

/* Every character a widget can print must be in its font: checked at load. */
static int covered(const struct font *f, const char *s) {
    while (*s) if (!find_glyph(f, utf8_next(&s))) return 0;
    return 1;
}

static int load_strips(struct bundle *b, struct region *r, const char *name) {
    char p[PATH_MAX];
    join(p, sizeof p, b->dir, "/", name, NULL);
    r->fd = open(p, O_RDONLY | O_CLOEXEC);
    if (r->fd < 0) return fail("cannot open", p);
    unsigned char head[12];
    if (pread(r->fd, head, 12, 0) != 12 || memcmp(head, "ARCS", 4)) return fail("bad strips", p);
    uint16_t sr, rows;
    memcpy(&r->count, head + 4, 4); memcpy(&sr, head + 8, 2); memcpy(&rows, head + 10, 2);
    if (!r->count || sr != r->start_row || rows != r->rows) return fail("strips do not match region", p);
    r->offs = malloc((r->count + 1) * 4);
    if (pread(r->fd, r->offs, (r->count + 1) * 4, 12) != (ssize_t)((r->count + 1) * 4)) return fail("bad table", p);
    uint32_t hl;
    off_t hpos = 12 + (off_t)(r->count + 1) * 4;
    unsigned char h[HDR_CAP];
    if (pread(r->fd, &hl, 4, hpos) != 4 || hl > HDR_CAP || pread(r->fd, h, hl, hpos + 4) != (ssize_t)hl) return fail("bad header", p);
    int sof = sof_offset(h, hl);
    if (sof < 0 || (h[sof + 2] << 8 | h[sof + 3]) != b->dev.fb_w) return fail("strips are not as wide as the framebuffer", p);
    if (!b->hdr_len) { memcpy(b->hdr, h, hl); b->hdr_len = hl; }
    else if (hl != b->hdr_len || !same_tables(b->hdr, h, hl)) return fail("tables differ", p);
    off_t size = lseek(r->fd, 0, SEEK_END);
    for (uint32_t i = 0; i < r->count; i++)
        if (r->offs[i + 1] < r->offs[i] || r->offs[i + 1] - r->offs[i] > MAX_FRAME) return fail("bad offsets", p);
    if (r->offs[r->count] > size) return fail("strips past the end of the file", p);
    /* the image checksum needs each strip's byte sum; frames are sent without being
     * read, so sum them once here, streaming through a small buffer */
    r->sums = calloc(r->count, 4);
    unsigned char *chunk = band; /* not in use while loading; a stack chunk would stay resident */
    off_t at = r->offs[0];
    size_t have = 0, used = 0;
    for (uint32_t i = 0; i < r->count; i++)
        for (uint32_t left = r->offs[i + 1] - r->offs[i]; left;) {
            if (used == have) {
                ssize_t got = pread(r->fd, chunk, band_cap, at);
                if (got <= 0) return fail("cannot read strips", p);
                at += got; have = (size_t)got; used = 0;
            }
            size_t n = have - used < left ? have - used : left;
            r->sums[i] += bsum(chunk + used, n);
            used += n; left -= (uint32_t)n;
        }
    return 0;
}

/* A source path: absolute, printable ASCII without spaces, at most 127 bytes, no
 * empty, "." or ".." component (the builder's source_path_error, same rule). */
static int source_path_ok(const char *p) {
    size_t n = strnlen(p, 128);
    if (n == 0 || n > 127 || p[0] != '/' || n == 1) return 0;
    for (size_t i = 0; i < n; i++) if (p[i] < 0x21 || p[i] > 0x7E) return 0;
    for (const char *c = p + 1;;) { /* each component after a '/' */
        const char *e = strchr(c, '/');
        size_t len = e ? (size_t)(e - c) : strlen(c);
        if (len == 0 || (len == 1 && c[0] == '.') || (len == 2 && c[0] == '.' && c[1] == '.')) return 0;
        if (!e) return 1;
        c = e + 1;
    }
}

static int is_digit(char c) { return c >= '0' && c <= '9'; }

/* The number a source reads from text: after the first occurrence of key (from
 * the start when key is ""), skip `field` numbers ([-+]digits[.digits]) and read
 * the next; NAN when the key or the number is not there. */
static double source_number(const char *text, const char *key, int field) {
    const char *p = text;
    if (*key) { if (!(p = strstr(text, key))) return NAN; p += strlen(key); }
    for (int k = 0;; k++) {
        while (*p && !is_digit(*p) && !((*p == '-' || *p == '+') && is_digit(p[1]))) p++;
        if (!*p) return NAN;
        const char *e;
        double v = parse_dec(p, &e);
        if (k == field) return v;
        p = e;
    }
}

static int load_bundle(const char *path, struct bundle *b) {
    memset(b, 0, sizeof *b);
    for (int i = 0; i < MAX_REGIONS; i++) b->reg[i].fd = -1;
    if (!realpath(path, b->dir)) return fail("cannot resolve", path);
    size_t n;
    unsigned char *pb = slurp_at(b->dir, "panel.bin", &n);
    if (!pb) return -1;
    const unsigned char *q = pb, *end = pb + n;
    int rc = -1;
    if (n < 16 || memcmp(q, "ARCP", 4)) { fail("bad", "panel.bin"); goto out; }
    q += 4;
    uint16_t ver, lw, lh; RD(ver, q, 2);
    if (ver != BUNDLE_VERSION) {
        char v[64], n1[24], n2[24];
        join(v, sizeof v, tf_u64(n1, ver), " (this player reads ", tf_u64(n2, BUNDLE_VERSION), "; rebuild the theme)", NULL);
        fail("panel.bin has version", v); goto out;
    }
    RD(b->fps, q, 2); RD(b->brightness, q, 1); RD(b->quality, q, 1);
    uint8_t nr, nw; RD(nr, q, 1); RD(nw, q, 1); RD(lw, q, 2); RD(lh, q, 2);
    if (nr < 1 || nr > MAX_REGIONS || nw > MAX_WIDGETS || !b->fps || b->fps > 60) { fail("bad geometry", NULL); goto out; }
    if (end - q < DEVICE_REC) { fail("truncated", "panel.bin"); goto out; }
    struct device *d = &b->dev;
    uint16_t rot;
    RD(d->port, q, 1); RD(d->pixels, q, 1); RD(rot, q, 2); RD(d->vid, q, 2); RD(d->pid, q, 2);
    RD(d->rep_w, q, 2); RD(d->rep_h, q, 2); RD(d->fb_w, q, 2); RD(d->fb_h, q, 2);
    d->rot270 = rot == 270;
    if (d->port >= N_DISPLAY_PORTS || d->pixels >= PX_COUNT || (rot != 90 && rot != 270) || !d->fb_w || !d->fb_h || d->fb_w > FB_MAX || d->fb_h > FB_MAX
        || lw != d->fb_h || lh != d->fb_w) { fail("bad device (port, rotation 90 or 270, framebuffer up to 2400x2400 matching the landscape)", NULL); goto out; }
    if (d->pixels != PX_JPEG && (size_t)d->fb_w * d->fb_h * 2 > MAX_FRAME) { fail("a raw frame is over the frame budget", NULL); goto out; }
    if (band_reserve((size_t)BAND * d->fb_w * 3)) { fail("out of memory", NULL); goto out; }
    b->lw = lw; b->lh = lh;
    b->nreg = nr; b->nwid = nw;
    unsigned expect_x = 0;
    for (int i = 0; i < nr; i++) {
        struct region *r = &b->reg[i];
        char file[64];
        if (q + 6 + 64 > end) { fail("truncated", "panel.bin"); goto out; }
        RD(r->kind, q, 1); q++; RD(r->x, q, 2); RD(r->w, q, 2); RD(file, q, 64);
        file[63] = 0;
        /* at 270 the framebuffer runs the landscape backwards: region i ends where region i-1 starts */
        r->fb_row = d->rot270 ? lw - r->x - r->w : r->x;
        if (r->x != expect_x || !r->w || r->x + r->w > lw || r->fb_row % 16 || (r->w % 16 && r->fb_row + r->w != lw)) {
            fail("regions must tile the width, starting on 16-row framebuffer boundaries (only the framebuffer's last may end off one)", NULL); goto out;
        }
        expect_x += r->w;
        r->start_row = r->fb_row / 16; r->rows = (r->w + 15) / 16;
        b->order[d->rot270 ? nr - 1 - i : i] = (uint8_t)i;
        if (r->kind == R_ANIM && d->pixels != PX_JPEG) { fail("a raw-pixel screen takes stats regions only", NULL); goto out; }
        if (r->kind == R_ANIM) { if (load_strips(b, r, file)) goto out; }
        else if (r->kind == R_STATS) {
            char p[PATH_MAX];
            join(p, sizeof p, b->dir, "/", file, NULL);
            r->fd = open(p, O_RDONLY | O_CLOEXEC);
            if (r->fd < 0 || lseek(r->fd, 0, SEEK_END) != (off_t)r->w * d->fb_w * 3) { fail("bad background", p); goto out; }
            r->dirty = 1;
        } else { fail("unknown region kind", NULL); goto out; }
    }
    if (expect_x != lw) { fail("regions do not cover the width", NULL); goto out; }
    for (int i = 0; i < nw; i++) {
        struct widget *w = &b->wid[i];
        if (q + 64 > end) { fail("truncated", "panel.bin"); goto out; }
        RD(w->type, q, 1); RD(w->region, q, 1); RD(w->metric, q, 1); RD(w->ref, q, 1); RD(w->halign, q, 1); RD(w->valign, q, 1);
        RD(w->x, q, 2); RD(w->y, q, 2); RD(w->w, q, 2); RD(w->h, q, 2);
        RD(w->a, q, 3); RD(w->b, q, 3); RD(w->lo, q, 2); RD(w->hi, q, 2);
        RD(w->fmt, q, 32); RD(w->missing, q, 8);
        w->fmt[31] = 0; w->missing[7] = 0; w->marks = 0xFF; w->head = 0xFF;
        w->follow = 0xFF; /* a text's hi: the widget it follows + 1 (0: fixed) */
        if (w->type == W_TEXT && w->hi) {
            if (w->hi < 1 || w->hi > nw) { fail("bad widget", NULL); goto out; }
            w->follow = (uint8_t)(w->hi - 1);
        }
        if (w->region >= nr || b->reg[w->region].kind != R_STATS) { fail("bad widget", NULL); goto out; }
    }
    if (q + 1 > end) { fail("truncated", "panel.bin"); goto out; }
    uint8_t ns; RD(ns, q, 1);
    if (ns > MAX_SOURCES) { fail("too many metric sources", NULL); goto out; }
    for (int i = 0; i < ns; i++) {
        struct msource *s = &b->src[i];
        if (end - q < SOURCE_REC) { fail("truncated", "panel.bin"); goto out; }
        RD(s->path, q, 128); RD(s->key, q, 32); RD(s->field, q, 1); RD(s->rate, q, 1); q += 2;
        RD(s->scale, q, 8); RD(s->offset, q, 8); RD(s->lo, q, 8); RD(s->hi, q, 8);
        s->fd = -1;
        b->nsrc = i + 1;
        if (s->path[127] || !source_path_ok(s->path)) { s->path[127] = 0; fail("metric source path refused (absolute, no spaces, '.' or '..', at most 127 bytes)", s->path); goto out; }
        int key_ok = !s->key[31];
        for (int k = 0; key_ok && s->key[k]; k++) key_ok = s->key[k] >= 0x20 && s->key[k] <= 0x7E;
        if (!key_ok || s->rate > 1 || !isfinite(s->scale) || !isfinite(s->offset) || !isfinite(s->lo) || !isfinite(s->hi) || !(s->lo < s->hi)) {
            fail("bad metric source", s->path); goto out;
        }
        s->fd = open(s->path, O_RDONLY | O_CLOEXEC); /* may not exist yet: retried every sample */
    }
    if (q + 1 > end) { fail("truncated", "panel.bin"); goto out; }
    uint8_t ng; RD(ng, q, 1);
    if (ng > MAX_GRAPHS) { fail("too many graphs", NULL); goto out; }
    for (int i = 0; i < ng; i++) {
        struct graph *g = &b->gr[i];
        if (end - q < GRAPH_REC) { fail("truncated", "panel.bin"); goto out; }
        RD(g->wid, q, 1); RD(g->metric2, q, 1); RD(g->lw4, q, 1); RD(g->autoscale, q, 1);
        RD(g->a2, q, 3); RD(g->b2, q, 3); RD(g->alpha, q, 2); RD(g->n, q, 2); RD(g->period, q, 2);
        RD(g->lo, q, 8); RD(g->hi, q, 8);
        b->ngr = i + 1;
        const struct widget *w = g->wid < nw ? &b->wid[g->wid] : NULL;
        if (!w || w->type != W_GRAPH || w->ref != i || g->autoscale > 1 || !g->lw4 || g->lw4 > 64 || g->n < 2 || g->n > (w->w > 0 ? w->w : 0)
            || !g->period || g->period > 3600 || !isfinite(g->lo) || !isfinite(g->hi) || !(g->lo < g->hi) || 4 * w->h < 2 * g->lw4) {
            fail("bad graph", NULL); goto out;
        }
        if (!(g->hist = malloc((size_t)g->n * 2 * sizeof *g->hist))) { fail("out of memory", NULL); goto out; }
        for (int k = 0; k < 2 * g->n; k++) g->hist[k] = G_NONE;
    }
    if (q < end) { /* sprites: only a bundle that has them carries these sections and sprites.bin */
        /* bars drawn as marks: a count (0 only when ring heads follow), then the records */
        uint8_t nm; RD(nm, q, 1);
        if (nm > nw || (size_t)(end - q) < (size_t)nm * MARKS_REC || (!nm && q == end)) { fail("bad marks section", "panel.bin"); goto out; }
        if (load_sprites(b)) goto out;
        for (int i = 0; i < nm; i++) {
            struct marks *k = &b->mk[i];
            uint8_t reached;
            RD(k->wid, q, 1); RD(k->mark, q, 1); RD(k->last, q, 1); RD(k->head, q, 1); RD(k->pitch, q, 2);
            RD(reached, q, 1); RD(k->stagger, q, 1);
            k->reached = reached ? (uint8_t)(reached - 1) : 0xFF;
            b->nmk = i + 1;
            if (k->wid >= nw || b->wid[k->wid].type != W_BAR || b->wid[k->wid].marks != 0xFF || k->mark >= b->nspr
                || (k->last != 0xFF && k->last >= b->nspr) || (k->head != 0xFF && k->head >= b->nspr)
                || (k->reached != 0xFF && k->reached >= b->nspr) || !k->pitch) {
                fail("bad marks", NULL); goto out;
            }
            b->wid[k->wid].marks = (uint8_t)i;
        }
        if (q < end) { /* rings with a head: a count, then per ring its sprite and 101 centres */
            uint8_t nh; RD(nh, q, 1);
            if (!nh || nh > MAX_RINGS || (size_t)(end - q) < (size_t)nh * HEAD_REC) { fail("bad heads section", "panel.bin"); goto out; }
            for (int i = 0; i < nh; i++) {
                struct head *h = &b->hd[i];
                RD(h->wid, q, 1); RD(h->spr, q, 1); q += 2; RD(h->c, q, sizeof h->c);
                b->nhd = i + 1;
                if (h->wid >= nw || b->wid[h->wid].type != W_RING || b->wid[h->wid].head != 0xFF || h->spr >= b->nspr) { fail("bad head", NULL); goto out; }
                b->wid[h->wid].head = (uint8_t)i;
            }
        }
    }
    if (q != end) { fail("trailing bytes in", "panel.bin"); goto out; }
    for (int i = 0; i < nw; i++)
        if (b->wid[i].metric >= M_COUNT + ns) { fail("widget names a metric source the bundle lacks", NULL); goto out; }
    for (int i = 0; i < ng; i++) {
        const struct graph *g = &b->gr[i];
        int m1 = b->wid[g->wid].metric, m2 = g->metric2;
        if (m1 == M_CLOCK || m1 == M_DATE || (m2 != 0xFF && (m2 >= M_COUNT + ns || m2 == M_CLOCK || m2 == M_DATE))) {
            fail("a graph shows a number: not the clock or the date, or a source the bundle lacks", NULL); goto out;
        }
    }
    if (load_glyphs(b) || load_rings(b)) goto out;
    for (int i = 0; i < nw; i++) {
        struct widget *w = &b->wid[i];
        if (w->type == W_TEXT) {
            if (w->ref >= MAX_FONTS || !b->fonts[w->ref].present) { fail("widget font missing", w->fmt); goto out; }
            if (w->metric == M_CLOCK || w->metric == M_DATE) {
                w->conv = 0;
                if (!tf_time_ok(w->fmt)) { fail("clock/date format: a conversion this player does not support (no widths, + or E/O)", w->fmt); goto out; }
            } else if (tf_literal(w->fmt)) w->conv = 'l'; /* a label: no conversion, printed as it is */
            else if ((w->conv = tf_num_conv(w->fmt)) < 0) { fail("widget format needs exactly one %[-+ #0][width<=99][.prec<=9]d or f", w->fmt); goto out; }
            if (!covered(&b->fonts[w->ref], w->missing)) { fail("missing text not covered", w->missing); goto out; }
            if ((w->w || w->h) && (w->metric == M_CLOCK || w->metric == M_DATE)) { fail("a clock or date text does not travel", w->fmt); goto out; }
            if (w->follow != 0xFF) {
                const struct widget *t = &b->wid[w->follow];
                if (t->type != W_RING || t->head == 0xFF || t->region != w->region) { fail("a text follows a widget that is not a ring with a head in its region", w->fmt); goto out; }
                if (w->w || w->h) { fail("a text that follows a ring's head does not travel", w->fmt); goto out; }
            }
        } else if (w->type == W_RING) {
            if (w->ref >= MAX_RINGS || !b->rings[w->ref].spans) { fail("widget ring missing", NULL); goto out; }
            int r = b->rings[w->ref].r, rw = b->reg[w->region].w;
            if (w->x - r < 0 || w->x + r >= rw || w->y - r < 0 || w->y + r >= lh) { fail("ring outside region", NULL); goto out; }
            if (w->head != 0xFF) { /* the head inside the region at every value */
                const struct head *h = &b->hd[w->head];
                const struct sprite *s = &b->spr[h->spr];
                for (int k = 0; k <= 100; k++) {
                    int x0 = h->c[k][0] - s->w / 2, y0 = h->c[k][1] - s->h / 2;
                    if (x0 < 0 || y0 < 0 || x0 + s->w > rw || y0 + s->h > lh) { fail("a ring's head outside its region", NULL); goto out; }
                }
            }
        } else if (w->type == W_BAR) {
            if (w->x < 0 || w->y < 0 || w->x + w->w > b->reg[w->region].w || w->y + w->h > lh) { fail("bar outside region", NULL); goto out; }
            if (w->valign > BAR_UP || (w->valign == BAR_UP && w->marks != 0xFF)) { fail("bad bar direction (up: filled bars only)", NULL); goto out; }
            if (w->marks != 0xFF) { /* every sprite within the box */
                const struct marks *k = &b->mk[w->marks];
                uint8_t ids[4] = {k->mark, k->last, k->head, k->reached};
                int st = k->stagger < 0 ? -k->stagger : k->stagger;
                for (int j = 0; j < 4; j++) /* places (all but the head) staggered: their height plus the stagger */
                    if (ids[j] != 0xFF && (b->spr[ids[j]].w > w->w || b->spr[ids[j]].h + (j == 2 ? 0 : st) > w->h)) { fail("a mark larger than its bar", NULL); goto out; }
            }
        } else if (w->type == W_GRAPH) {
            if (w->ref >= ng || b->gr[w->ref].wid != i) { fail("graph widget without its graph", NULL); goto out; }
            if (w->x < 0 || w->y < 0 || w->w < 2 || w->h < 2 || w->x + w->w > b->reg[w->region].w || w->y + w->h > lh) { fail("graph outside region", NULL); goto out; }
        } else { fail("unknown widget", NULL); goto out; }
    }
    for (int i = 0; i < nr; i++)
        if (b->reg[i].kind == R_STATS) {
            /* JPEG: the scan, up to the budget; raw: the region's pixels, 2 bytes each */
            b->reg[i].scan = malloc(b->dev.pixels == PX_JPEG ? SCAN_CAP : (size_t)b->reg[i].w * b->dev.fb_w * 2);
            b->reg[i].bands = calloc(b->reg[i].rows, sizeof *b->reg[i].bands);
        }
    rc = 0;
out:
    free(pb);
    return rc;
}

/* ------------------------------ live metrics ------------------------------ */

struct metrics { double v[M_ALL]; time_t now; };
static int fd_stat = -1, fd_mem = -1, fd_net = -1, fd_up = -1, fd_temp = -1;
static unsigned long long prev_busy, prev_total, prev_rx, prev_tx;
static struct timespec prev_net_t;
static char rbuf[8192];

static ssize_t read0(int fd) {
    ssize_t n = fd < 0 ? 0 : pread(fd, rbuf, sizeof rbuf - 1, 0);
    if (n < 0) n = 0;
    rbuf[n] = 0;
    return n;
}

static void open_sources(void) {
    fd_stat = open("/proc/stat", O_RDONLY | O_CLOEXEC);
    fd_mem = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
    fd_net = open("/proc/net/dev", O_RDONLY | O_CLOEXEC);
    fd_up = open("/proc/uptime", O_RDONLY | O_CLOEXEC);
    char hw[MAX_NAMES][32], p[PATH_MAX], name[64];
    int nh = list_names("/sys/class/hwmon", "hwmon", hw);
    for (int i = 0; i < nh && fd_temp < 0; i++) {
        if (read_small(join(p, sizeof p, "/sys/class/hwmon/", hw[i], "/name", NULL), name, sizeof name) > 0 &&
            (!strncmp(name, "k10temp", 7) || !strncmp(name, "coretemp", 8) || !strncmp(name, "zenpower", 8)))
            fd_temp = open(join(p, sizeof p, "/sys/class/hwmon/", hw[i], "/temp1_input", NULL), O_RDONLY | O_CLOEXEC);
    }
}

static void sample(struct metrics *m) {
    read0(fd_stat);
    unsigned long long v[8] = {0};
    const char *q = strncmp(rbuf, "cpu", 3) ? NULL : rbuf + 3; /* as sscanf "cpu %llu ...": up to 8 fields */
    for (int i = 0; i < 8 && q; i++) q = scan_u64(q, &v[i]);
    unsigned long long total = 0;
    for (int i = 0; i < 8; i++) total += v[i];
    unsigned long long busy = total - v[3] - v[4];
    if (prev_total && total > prev_total) { /* iowait may go backwards (proc(5)): clamp */
        double c = 100.0 * ((double)busy - (double)prev_busy) / (double)(total - prev_total);
        m->v[M_CPU] = c < 0 ? 0 : c > 100 ? 100 : c;
    }
    prev_busy = busy; prev_total = total;

    read0(fd_mem);
    unsigned long long mt = 0, ma = 0;
    char *p = strstr(rbuf, "MemTotal:"); if (p) scan_u64(p + 9, &mt);
    p = strstr(rbuf, "MemAvailable:"); if (p) scan_u64(p + 13, &ma);
    m->v[M_RAM] = mt ? 100.0 * (mt - ma) / mt : 0;

    m->v[M_TEMP] = NAN;
    if (read0(fd_temp) > 0) m->v[M_TEMP] = parse_int(rbuf, NULL) / 1000.0;

    read0(fd_net);
    unsigned long long rx = 0, tx = 0;
    char *line = strchr(rbuf, '\n'); if (line) line = strchr(line + 1, '\n');
    while (line && *++line) {
        char *colon = strchr(line, ':');
        if (!colon) break;
        char *name = line; while (*name == ' ') name++;
        if (strncmp(name, "lo:", 3)) {
            unsigned long long f[9];
            const char *q = colon + 1; /* as sscanf with nine %llu: received bytes first, sent bytes ninth */
            for (int i = 0; i < 9 && q; i++) q = scan_u64(q, &f[i]);
            if (q) { rx += f[0]; tx += f[8]; }
        }
        line = strchr(line, '\n');
    }
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    double dt = (now.tv_sec - prev_net_t.tv_sec) + (now.tv_nsec - prev_net_t.tv_nsec) / 1e9;
    if (prev_net_t.tv_sec && dt > 0) {
        /* an interface going away lowers the totals: not traffic, show 0 for that second */
        m->v[M_NET_DOWN] = rx >= prev_rx ? (rx - prev_rx) * 8 / 1e6 / dt : 0;
        m->v[M_NET_UP] = tx >= prev_tx ? (tx - prev_tx) * 8 / 1e6 / dt : 0;
    }
    prev_rx = rx; prev_tx = tx; prev_net_t = now;

    struct statvfs fs;
    if (statvfs("/", &fs) == 0) {
        double used = (double)(fs.f_blocks - fs.f_bfree), avail = (double)fs.f_bavail;
        m->v[M_DISK] = 100.0 * used / (used + avail);
    }
    read0(fd_up);
    m->v[M_UPTIME_H] = parse_dec(rbuf, NULL) / 3600.0;
    m->now = time(NULL);
}

static double clamp_to(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

/* The bundle's metric sources into m->v[M_COUNT..]: one pread each; a missing
 * file is opened again next time, a read error closes it. */
static void sample_sources(struct bundle *b, struct metrics *m) {
    for (int i = 0; i < b->nsrc; i++) {
        struct msource *s = &b->src[i];
        double v = NAN;
        if (s->fd < 0) s->fd = open(s->path, O_RDONLY | O_CLOEXEC);
        ssize_t n = s->fd < 0 ? -1 : pread(s->fd, rbuf, sizeof rbuf - 1, 0);
        if (n < 0 && s->fd >= 0) { close(s->fd); s->fd = -1; }
        double raw = NAN;
        if (n >= 0) { rbuf[n] = 0; raw = source_number(rbuf, s->key, s->field); }
        if (s->rate) {
            struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
            double dt = (now.tv_sec - s->prev_t.tv_sec) + (now.tv_nsec - s->prev_t.tv_nsec) / 1e9;
            if (!isnan(raw) && s->have && dt > 0) v = raw >= s->prev ? (raw - s->prev) / dt : 0; /* a counter reset reads 0 */
            s->have = !isnan(raw); s->prev = raw; s->prev_t = now;
        } else v = raw;
        m->v[M_COUNT + i] = isnan(v) ? NAN : clamp_to(v * s->scale + s->offset, s->lo, s->hi);
    }
}

/* ------------------------------ graph history ------------------------------ */

/* A graph sample is s = (value - lo) / (hi - lo) >= 0 kept in 16 bits, a float
 * without sign: code 0 is 0 (and every s below 2^-12), code E<<11 | m (E 1..31)
 * is (2048 + m) * 2^(E - 24), so 2^-12 <= s < 2^19 with 12 significant bits;
 * from 524032 (the largest code) on, s keeps the largest code. s is drawn as a fraction of a top >= 1 that
 * holds every s shown, so the error is at most 2^-12 of the graph's height
 * (0.26 px on a 1080 px tall graph). Only frexp, ldexp and lround, all exact:
 * the glibc tests and the musl player draw the same pixels. */
static uint16_t g_enc(double s) {
    if (isnan(s)) return G_NONE;
    if (!(s >= 0x1p-12)) return 0;
    if (s >= 0x1p19) return G_NONE - 1;
    int e;
    double f = frexp(s, &e); /* s = f * 2^e, f in [0.5, 1), -11 <= e <= 19 */
    long m = lround((2 * f - 1) * 2048);
    if (m == 2048) { m = 0; e++; }
    unsigned c = (unsigned)(e + 12) << 11 | (unsigned)m;
    return c >= G_NONE ? G_NONE - 1 : (uint16_t)c;
}

static double g_dec(uint16_t c) { return c ? ldexp(2048 + (c & 2047), (c >> 11) - 24) : 0; }

/* A value as a graph's sample: below lo is lo; above hi is hi on a fixed scale. */
static uint16_t graph_code(const struct graph *g, double v) {
    if (isnan(v)) return G_NONE;
    double s = (v - g->lo) / (g->hi - g->lo);
    return g_enc(s < 0 ? 0 : !g->autoscale && s > 1 ? 1 : s);
}

static void graph_push(struct graph *g, uint16_t c0, uint16_t c1) {
    g->hist[g->head] = c0; g->hist[g->n + g->head] = c1;
    g->head = (uint16_t)((g->head + 1) % g->n);
    g->gen++;
}

/* Once a sample (a second): every graph adds the values to its period's sums,
 * and at the end of a period keeps their mean (none when no value was available). */
static void graph_sample(struct bundle *b, const struct metrics *m) {
    for (int i = 0; i < b->ngr; i++) {
        struct graph *g = &b->gr[i];
        for (int k = 0; k < 2; k++) {
            int mi = k ? g->metric2 : b->wid[g->wid].metric;
            double v = mi == 0xFF ? NAN : m->v[mi];
            if (!isnan(v)) { g->acc[k] += v; g->nacc[k]++; }
        }
        if (++g->tick < g->period) continue;
        uint16_t c[2];
        for (int k = 0; k < 2; k++) c[k] = graph_code(g, g->nacc[k] ? g->acc[k] / g->nacc[k] : NAN);
        graph_push(g, c[0], c[1]);
        g->tick = 0; g->acc[0] = g->acc[1] = 0; g->nacc[0] = g->nacc[1] = 0;
    }
}

/* Metric mi of bundle a reads what metric mj of bundle b reads (a source by its declaration). */
static int same_metric(const struct bundle *a, int mi, const struct bundle *b, int mj) {
    if (mi == 0xFF || mj == 0xFF || mi < M_COUNT || mj < M_COUNT) return mi == mj;
    const struct msource *s = &a->src[mi - M_COUNT], *t = &b->src[mj - M_COUNT];
    return !strcmp(s->path, t->path) && !strcmp(s->key, t->key) && s->field == t->field && s->rate == t->rate
        && s->scale == t->scale && s->offset == t->offset && s->lo == t->lo && s->hi == t->hi;
}

/* On a reload, a graph that shows what a graph of the old bundle showed (same
 * metrics, period and scale) keeps its newest samples, so switching profiles
 * does not empty the history. */
static void graph_carry(struct bundle *nb, const struct bundle *ob) {
    for (int i = 0; i < nb->ngr; i++) {
        struct graph *g = &nb->gr[i];
        for (int j = 0; j < ob->ngr; j++) {
            const struct graph *o = &ob->gr[j];
            if (!same_metric(nb, nb->wid[g->wid].metric, ob, ob->wid[o->wid].metric) || !same_metric(nb, g->metric2, ob, o->metric2)
                || o->period != g->period || o->autoscale != g->autoscale || o->lo != g->lo || o->hi != g->hi) continue;
            int k = o->n < g->n ? o->n : g->n;
            for (int t = 0; t < k; t++) {
                int at_ = (o->head + o->n - k + t) % o->n;
                graph_push(g, o->hist[at_], o->hist[o->n + at_]);
            }
            g->tick = o->tick;
            memcpy(g->acc, o->acc, sizeof g->acc); memcpy(g->nacc, o->nacc, sizeof g->nacc);
            break;
        }
    }
}

/* The top a graph is drawn to, in units of hi - lo: 1 on a fixed scale; the
 * smallest power of two that holds every sample on an auto scale. */
static double graph_top(const struct graph *g) {
    if (!g->autoscale) return 1;
    double mx = 0, t = 1;
    for (int k = 0; k < 2 * g->n; k++)
        if (g->hist[k] != G_NONE && g_dec(g->hist[k]) > mx) mx = g_dec(g->hist[k]);
    while (t < mx) t *= 2;
    return t;
}

/* Histories for check, between 0 and the scale's floor (an auto graph scales
 * to fit, so 0..1 spans the box either way). Shape 0 is full; then for each
 * period p of 2..12 samples a square wave with the second series in phase and
 * in opposite phase, a sawtooth with the second series rising and falling;
 * then 24 seeds of uniform noise and 8 of noise at 0 or 1. Which costs most
 * depends on the box (on the fixtures: a sawtooth, or noise), so check tries
 * them all per graph. tests/inv (panel_props size) searches wider. */
#define G_PERIODS 11
#define G_SHAPES (1 + 4 * G_PERIODS + 32)
static void graph_shape(struct graph *g, int shape) {
    int n = g->n, p = 2 + (shape - 1) / 4 % G_PERIODS, v = (shape - 1) % 4;
    uint32_t r = 2463534242u + (uint32_t)shape * 2654435761u;
    for (int k = 0; k < 2; k++)
        for (int j = 0; j < n; j++) {
            double s;
            r ^= r << 13; r ^= r >> 17; r ^= r << 5;
            if (shape == 0) s = 1;
            else if (shape <= 4 * G_PERIODS) {
                int q = (j + (k && (v & 1) ? p / 2 : 0)) % p;
                if (v < 2) s = q < p / 2 ? 0 : 1;
                else { s = (double)(j % p) / (p - 1); if (k && v == 3) s = 1 - s; }
            } else if (shape <= 4 * G_PERIODS + 24) s = (r >> 8) / 16777216.0;
            else s = r >> 31;
            g->hist[k * n + j] = k && g->metric2 == 0xFF ? G_NONE : g_enc(s);
        }
    g->head = 0; g->tick = 0; g->gen++;
}

/* A plausible history for previews and the pinned frame (run --once --graphs
 * SEED): a seeded random walk per series, the second one lower. */
static void graph_demo(struct bundle *b, uint32_t seed) {
    uint32_t r = seed ? seed : 1;
    for (int i = 0; i < b->ngr; i++) {
        struct graph *g = &b->gr[i];
        for (int k = 0; k < 2; k++) {
            double s = k ? 0.12 : 0.35;
            for (int j = 0; j < g->n; j++) {
                r ^= r << 13; r ^= r >> 17; r ^= r << 5;
                s += ((r >> 8) / 16777216.0 - 0.5) * (k ? 0.05 : 0.12);
                s = s < 0.02 ? 0.02 : s > (k ? 0.4 : 0.9) ? (k ? 0.4 : 0.9) : s;
                g->hist[k * g->n + j] = k && g->metric2 == 0xFF ? G_NONE : g_enc(s);
            }
        }
        g->head = 0; g->tick = 0; g->gen++;
    }
}

/* The ink of a glyph: its alpha summed (the size check's measure of a string). */
static uint32_t glyph_ink(const struct glyph *g) {
    unsigned char a[GLYPH_W_MAX];
    const unsigned char *q = g->rle, *end = q + g->rle_len;
    uint32_t ink = 0;
    for (int y = 0; y < g->h; y++) {
        q = rle_row(q, end, g->w, a);
        for (int x = 0; x < g->w; x++) ink += a[x];
    }
    return ink;
}

static void widget_text(const struct widget *w, const struct metrics *m, char *out, size_t n);

/* The domain of the built-in metrics (sources declare theirs): cpu, ram and disk
 * 0..100 %, temp -50..150, net 0..100000 Mb/s, uptime 0..1e6 h. */
static const double METRIC_LO[M_COUNT] = {0, -50, 0, 0, 0, 0, 0, 0, 0};
static const double METRIC_HI[M_COUNT] = {100, 150, 100, 100, 100000, 100000, 1e6, 0, 0};

/* Candidates for the most ink a metric's widgets can show, for check, by class so
 * that every metric takes the same class in one vector: 0 unavailable (the missing
 * text), 1 the top of the domain, 2 the bottom, 3 a full ring or bar (100), then for
 * each text widget the value whose text has the most ink, found the way tests/inv
 * (panel_props text) finds it: every printable value of the domain at the format's
 * precision, sampled when there are more than 4 million. Ink is not bytes, so the
 * ends of the domain are candidates too. mi: a metric other than clock and date. */
#define METRIC_CANDS (4 + MAX_WIDGETS)
static int metric_candidates(const struct bundle *b, int mi, double *c) {
    double dlo = mi < M_COUNT ? METRIC_LO[mi] : b->src[mi - M_COUNT].lo, dhi = mi < M_COUNT ? METRIC_HI[mi] : b->src[mi - M_COUNT].hi;
    int n = 0;
    c[n++] = NAN; c[n++] = dhi; c[n++] = dlo; c[n++] = clamp_to(100, dlo, dhi);
    for (int i = 0; i < b->nwid; i++) {
        const struct widget *w = &b->wid[i];
        if (w->metric != mi || w->type != W_TEXT) continue;
        int p = 0;
        if (w->conv == 'f') {
            const char *q = strchr(w->fmt, '%');
            while (q && q[1] == '%') q = strchr(q + 2, '%');
            struct tf_spec sp;
            if (q && tf_spec_parse(q + 1, &sp)) p = sp.prec < 0 ? 6 : sp.prec;
        }
        const struct font *f = &b->fonts[w->ref];
        uint32_t ink[128] = {0}; /* ASCII glyph inks: numbers print only ASCII besides the format's literals */
        for (int k = 0; k < f->n; k++) if (f->g[k].cp < 128) ink[f->g[k].cp] = glyph_ink(&f->g[k]);
        double scale = 1;
        for (int k = 0; k < p; k++) scale *= 10; /* exact: 10^p, p <= 9 */
        long lo = (long)ceil(dlo * scale), hi = (long)floor(dhi * scale), steps = hi - lo + 1;
        long stride = steps > 4000000 ? steps / 4000000 + 1 : 1, best_ink = -1;
        double best = dhi;
        struct metrics m = {0};
        for (long k = lo; k <= hi; k += stride) {
            char t[48];
            m.v[mi] = k / scale;
            widget_text(w, &m, t, sizeof t);
            long sum = 0;
            for (const char *q = t; *q;) { uint32_t cp = utf8_next(&q); if (cp < 128) sum += ink[cp]; else { const struct glyph *g = find_glyph(f, cp); if (g) sum += glyph_ink(g); } }
            if (sum > best_ink) { best_ink = sum; best = k / scale; }
        }
        c[n++] = best;
    }
    return n;
}

/* Worst cases for the size check: candidates for the most ink a widget can show over the
 * metric domain (cpu/ram/disk 0..100, temp -50..150, net 0..100000, uptime 0..1e6 h).
 * Which digits carry the most ink depends on the font and the format, so no single
 * vector fits every theme; check keeps the largest stats strip over N_WORST of them:
 * 0: widest numbers (8-digit net, temp 108) on Wed 28 May 2031 08:08;
 * 1: eights (temp 128, net 88888.8) on Wed 28 May 2098 08:28 (for a format with %Y).
 * tests/invariants.sh (panel_props size) compares them with an exhaustive sweep. */
#define N_WORST 2
static void sample_worst(struct metrics *m, int k) {
    static const double w[N_WORST][M_COUNT] = {{100, 108, 100, 100, 100000, 100000, 888888, 0, 0},
                                               {100, 128, 100, 100, 88888.8, 88888.8, 888888, 0, 0}};
    static const time_t at[N_WORST] = {1937740080, 4052122080}; /* the times above, in Bogota */
    memcpy(m->v, w[k], sizeof w[k]);
    m->now = at[k];
}

/* ------------------------------- rendering -------------------------------- */

static void widget_text(const struct widget *w, const struct metrics *m, char *out, size_t n) {
    if (w->metric == M_CLOCK || w->metric == M_DATE) {
        struct tm tm; localtime_r(&m->now, &tm);
        tf_time(out, n, w->fmt, &tm);
        return;
    }
    double v = m->v[w->metric];
    if (isnan(v)) { join(out, n, w->missing, NULL); return; }
    tf_number(out, n, w->fmt, v, w->conv == 'd' ? (int)lround(v) : 0);
}

static int widget_pct(const struct widget *w, const struct metrics *m) {
    double v = m->v[w->metric];
    if (isnan(v)) return 0;
    long p = lround(v);
    return p < 0 ? 0 : p > 100 ? 100 : (int)p;
}

static void ramp(const struct widget *w, int pct, unsigned char col[3]) {
    double t = w->hi > w->lo ? (pct - w->lo) / (double)(w->hi - w->lo) : 1;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    for (int c = 0; c < 3; c++) col[c] = (unsigned char)(w->a[c] + (w->b[c] - w->a[c]) * t);
}

/* A stats region is drawn and encoded one MCU row (16 framebuffer rows, fewer
 * in a framebuffer's partial last one) at a time. Its background is stored in
 * framebuffer orientation, so a band is one pread; widgets are placed in
 * landscape coordinates (px, py), region-local. Band k covers the landscape
 * columns xa..xb: k*16.. at 90 degrees, counted back from the region's end at
 * 270. Pixel (px, py) lands at band row px - xa, column fb_w-1-py (90), or row
 * xb-1-px, column py (270). Each pixel gets the same writes, in the same order,
 * as drawing the whole landscape image first would give it. */

/* A widget resolved once per render: text laid out, value and colour fixed. */
struct placed {
    int pct, lo, hi;              /* lo..hi: landscape x range it can touch */
    int clo, chi;                 /* the part of it that depends on the value (marks: around the head; else lo..hi) */
    double top;                   /* graph: the scale's top (graph_top) */
    unsigned char col[3];
    int base, n;                  /* text: baseline and glyph count */
    const struct glyph *g[47];
    int16_t pen[47], peny[47];    /* text: each glyph's origin (peny: base, but for a turned font) */
    int hx, hy;                   /* ring with a head: the head's top-left */
};
static struct placed placed[MAX_WIDGETS];

static ptrdiff_t at_base, at_dx, at_dy; /* set per band by band_cols() */
static inline unsigned char *at(int px, int py) {
    /* at_base alone may lie outside the band. Form only the final pointer. */
    return band + (at_base + px * at_dx + py * at_dy);
}

/* Band k of region r: its landscape columns [*xa, *xb) and framebuffer rows
 * (the difference); points at() at it. */
static int band_cols(const struct bundle *b, const struct region *r, int k, int *xa, int *xb) {
    int n = r->w - k * BAND < BAND ? r->w - k * BAND : BAND;
    ptrdiff_t row = (ptrdiff_t)b->dev.fb_w * 3;
    if (b->dev.rot270) {
        *xb = r->w - k * BAND; *xa = *xb - n;
        at_base = (*xb - 1) * row; at_dx = -row; at_dy = 3;
    } else {
        *xa = k * BAND; *xb = *xa + n;
        at_base = -*xa * row + (b->dev.fb_w - 1) * 3; at_dx = row; at_dy = -3;
    }
    return n;
}

/* The bands of region r that landscape columns [lo, hi) meet: [*k0, *k1). */
static void bands_of(const struct bundle *b, const struct region *r, int lo, int hi, int *k0, int *k1) {
    if (lo < 0) lo = 0;
    if (hi > r->w) hi = r->w;
    if (lo >= hi) { *k0 = *k1 = 0; return; }
    if (b->dev.rot270) { *k0 = (r->w - hi) / BAND; *k1 = (r->w - lo - 1) / BAND + 1; }
    else { *k0 = lo / BAND; *k1 = (hi - 1) / BAND + 1; }
}

/* A bar drawn as marks, at pct: places k = 0..n-1 have centres c2 (doubled
 * landscape x) lastc2 - 2 (n - 1 - k) pitch, so that the last sprite (or the
 * mark) ends at the box's right edge and the first mark starts in it; the head's
 * left edge travels X .. X + W - its width. A place shows its sprite while its
 * centre is right of the head's (of X + W pct / 100 without a head); the head is
 * drawn over the marks; a reached place shows the reached sprite, if any. Sprites
 * are centred vertically (a place's with the stagger: the places' sprite and the
 * stagger centred, every second place moved by it), at left (c2 - width) / 2.
 * reach: the widest place sprite, so a value change touches only hx - reach ..
 * hx + hw + reach at the old and new value and what lies between. */
struct mgeom { int n, lastc2, hx, hw, hc2, reach; };
static void marks_geom(const struct bundle *b, const struct widget *w, int pct, struct mgeom *g) {
    const struct marks *k = &b->mk[w->marks];
    int mw = b->spr[k->mark].w, e = k->last != 0xFF ? b->spr[k->last].w : mw;
    g->hw = k->head != 0xFF ? b->spr[k->head].w : 0;
    g->n = (2 * w->w - e - mw) / (2 * k->pitch) + 1;
    g->lastc2 = 2 * (w->x + w->w) - e;
    g->hx = w->x + (w->w - g->hw) * pct / 100;
    g->hc2 = 2 * g->hx + g->hw;
    g->reach = mw > e ? mw : e;
    if (k->reached != 0xFF && b->spr[k->reached].w > g->reach) g->reach = b->spr[k->reached].w;
}

/* Text s laid out from the anchor (x, y) with horizontal alignment ha: each
 * glyph's origin and the landscape x range of its ink. A turned font's pen runs
 * along u = (cos, -sin) from the anchor's point on the baseline, v (the distance
 * from the anchor down to the baseline) along n = (sin, cos), in Q14, rounded
 * half up; an upright font keeps integer pens and one baseline. */
static void lay_text(const struct bundle *b, const struct widget *w, const char *s, int x, int y, int ha, struct placed *p) {
    const struct font *f = &b->fonts[w->ref];
    int width = 0;
    for (const char *q = s; *q;) { const struct glyph *g = find_glyph(f, utf8_next(&q)); if (g) width += g->adv; }
    int s0 = ha == A_LEFT ? 0 : ha == A_MID ? -(width / 2) : -width;
    int v = w->valign == V_ASC ? f->ascent : w->valign == V_MID ? (f->ascent - f->descent) / 2 : 0;
    p->base = y + v;
    p->n = 0; p->lo = INT32_MAX; p->hi = INT32_MIN;
    for (const char *q = s; *q;) {
        const struct glyph *g = find_glyph(f, utf8_next(&q));
        if (!g) continue;
        int ox = x + s0, oy = p->base;
        if (f->turned) {
            ox = x + (int)(((int64_t)v * f->sn + (int64_t)s0 * f->cs + 8192) >> 14);
            oy = y + (int)(((int64_t)v * f->cs - (int64_t)s0 * f->sn + 8192) >> 14);
        }
        p->g[p->n] = g; p->pen[p->n] = (int16_t)ox; p->peny[p->n++] = (int16_t)oy;
        if (ox + g->x0 < p->lo) p->lo = ox + g->x0;
        if (ox + g->x0 + g->w > p->hi) p->hi = ox + g->x0 + g->w;
        s0 += g->adv;
    }
}

/* The texts that follow ring ri are mirrored together: when any of them, at its
 * offset from the head's centre, would cross the region's left or right edge. */
static int follow_mirror(const struct bundle *b, int ri, const struct metrics *m) {
    const struct widget *t = &b->wid[ri];
    const int16_t *c = b->hd[t->head].c[widget_pct(t, m)];
    for (int j = 0; j < b->nwid; j++) {
        const struct widget *f = &b->wid[j];
        if (f->type != W_TEXT || f->follow != ri) continue;
        char s[48];
        struct placed q;
        widget_text(f, m, s, sizeof s);
        lay_text(b, f, s, c[0] + f->x, c[1] + f->y, f->halign, &q);
        if (q.n && (q.lo < 0 || q.hi > b->reg[f->region].w)) return 1;
    }
    return 0;
}

/* A text stays inside its region: ink past the right or bottom edge moves the
 * whole text back in, then past the left or top edge, onto that edge (followers
 * after their mirroring). */
static void keep_inside(const struct bundle *b, const struct widget *w, struct placed *p) {
    int ix0 = INT32_MAX, ix1 = INT32_MIN, iy0 = INT32_MAX, iy1 = INT32_MIN; /* the ink's box */
    for (int k = 0; k < p->n; k++) {
        const struct glyph *g = p->g[k];
        if (!g->w || !g->h) continue;
        if (p->pen[k] + g->x0 < ix0) ix0 = p->pen[k] + g->x0;
        if (p->pen[k] + g->x0 + g->w > ix1) ix1 = p->pen[k] + g->x0 + g->w;
        if (p->peny[k] + g->y0 < iy0) iy0 = p->peny[k] + g->y0;
        if (p->peny[k] + g->y0 + g->h > iy1) iy1 = p->peny[k] + g->y0 + g->h;
    }
    if (ix1 <= ix0) return;
    int rw = b->reg[w->region].w, dx = 0, dy = 0;
    if (ix1 > rw) dx = rw - ix1;
    if (ix0 + dx < 0) dx = -ix0;
    if (iy1 > b->lh) dy = b->lh - iy1;
    if (iy0 + dy < 0) dy = -iy0;
    for (int k = 0; k < p->n; k++) { p->pen[k] = (int16_t)(p->pen[k] + dx); p->peny[k] = (int16_t)(p->peny[k] + dy); }
    p->lo += dx; p->hi += dx; p->base += dy;
}

static void place(struct bundle *b, const struct widget *w, const struct metrics *m, struct placed *p) {
    if (w->type == W_TEXT) {
        char s[48];
        widget_text(w, m, s, sizeof s);
        if (w->follow == 0xFF) {
            int tx = w->x, ty = w->y;
            if (w->w || w->h) { int pc = widget_pct(w, m); tx += w->w * pc / 100; ty += w->h * pc / 100; } /* travel */
            lay_text(b, w, s, tx, ty, w->halign, p);
        } else {
            /* following a ring's head: at is an offset from the head's centre, mirrored
             * (the offset and the alignment) with the ring's other followers */
            const int16_t *c = b->hd[b->wid[w->follow].head].c[widget_pct(&b->wid[w->follow], m)];
            if (follow_mirror(b, w->follow, m)) lay_text(b, w, s, c[0] - w->x, c[1] + w->y, 2 - w->halign, p);
            else lay_text(b, w, s, c[0] + w->x, c[1] + w->y, w->halign, p);
        }
        keep_inside(b, w, p);
    } else if (w->type == W_RING) {
        p->pct = widget_pct(w, m);
        ramp(w, p->pct, p->col);
        int r = b->rings[w->ref].r;
        p->lo = p->pct > 0 ? w->x - r : 0; p->hi = p->pct > 0 ? w->x + r + 1 : 0;
        if (w->head != 0xFF) { /* the head is drawn at every value, 0 too */
            const struct head *h = &b->hd[w->head];
            const struct sprite *sp = &b->spr[h->spr];
            p->hx = h->c[p->pct][0] - sp->w / 2; p->hy = h->c[p->pct][1] - sp->h / 2;
            if (p->pct == 0 || p->hx < p->lo) p->lo = p->hx;
            if (p->pct == 0 || p->hx + sp->w > p->hi) p->hi = p->hx + sp->w;
            p->clo = p->hx; p->chi = p->hx + sp->w;
        } else p->clo = p->chi = 0;
        return; /* clo..chi: the head; the arc's change is the thresholds between the old and the new value */
    } else if (w->type == W_BAR && w->marks != 0xFF) {
        struct mgeom g;
        p->pct = widget_pct(w, m);
        marks_geom(b, w, p->pct, &g);
        p->lo = w->x; p->hi = w->x + w->w;
        p->clo = g.hx - g.reach; p->chi = g.hx + g.hw + g.reach;
        return;
    } else if (w->type == W_BAR && w->valign == BAR_UP) { /* rows base..y+h, every column while any row is filled */
        p->pct = widget_pct(w, m);
        ramp(w, p->pct, p->col);
        int fh = w->h * p->pct / 100;
        p->base = w->y + w->h - fh;
        p->lo = fh ? w->x : 0; p->hi = fh ? w->x + w->w : 0;
    } else if (w->type == W_BAR) {
        p->pct = widget_pct(w, m);
        ramp(w, p->pct, p->col);
        p->lo = w->x; p->hi = w->x + w->w * p->pct / 100;
    } else {
        p->top = graph_top(&b->gr[w->ref]);
        p->lo = w->x; p->hi = w->x + w->w;
    }
    p->clo = p->lo; p->chi = p->hi;
}

static void draw_text(struct bundle *b, int xa, int xb, const struct widget *w, const struct placed *p) {
    for (int k = 0; k < p->n; k++) {
        const struct glyph *g = p->g[k];
        int gx0 = p->pen[k] + g->x0;
        int lo = gx0 > xa ? gx0 : xa, hi = gx0 + g->w < xb ? gx0 + g->w : xb;
        if (lo >= hi) continue;
        unsigned char a[GLYPH_W_MAX];
        const unsigned char *q = g->rle, *qend = q + g->rle_len;
        for (int gy = 0; gy < g->h; gy++) {
            int py = p->peny[k] + g->y0 + gy, in = py >= 0 && py < b->lh;
            q = rle_row(q, qend, g->w, in ? a : NULL); /* checked at load: never NULL */
            if (!in) continue;
            for (int px = lo; px < hi; px++) {
                unsigned v = a[px - gx0];
                if (!v) continue;
                unsigned char *d = at(px, py);
                for (int c = 0; c < 3; c++) d[c] = d[c] + ((int)(w->a[c] - d[c]) * (int)v + 127) / 255;
            }
        }
    }
}

static void blit(const struct sprite *s, int x, int y, int xa, int xb);
static void draw_ring(struct bundle *b, int xa, int xb, const struct widget *w, const struct placed *p) {
    const struct ringmap *rm = &b->rings[w->ref];
    int side = 2 * rm->r + 1, x0 = w->x - rm->r;
    int lo = xa > x0 ? xa : x0, hi = xb < x0 + side ? xb : x0 + side;
    const unsigned char *q = rm->spans;
    const unsigned char c0 = p->col[0], c1 = p->col[1], c2 = p->col[2], pct = (unsigned char)p->pct; /* locals, as in draw_bar */
    for (int y = 0; lo < hi && y < side; y++) {
        int py = w->y - rm->r + y, ns = *q++;
        for (int k = 0; k < ns; k++) {
            uint16_t sx, sn;
            RD(sx, q, 2); RD(sn, q, 2);
            int s0 = x0 + sx, a = lo > s0 ? lo : s0, z = hi < s0 + sn ? hi : s0 + sn;
            for (int px = a; px < z; px++)
                if (q[px - s0] <= pct) { unsigned char *d = at(px, py); d[0] = c0; d[1] = c1; d[2] = c2; }
            q += sn;
        }
    }
    if (w->head != 0xFF) { /* over the arc */
        const struct sprite *sp = &b->spr[b->hd[w->head].spr];
        if (p->hx < xb && p->hx + sp->w > xa) blit(sp, p->hx, p->hy, xa, xb);
    }
}

/* Sprite s with its top-left at (x, y), in the band's columns [xa, xb): straight
 * alpha over the pixel, rounded as text is. */
static void blit(const struct sprite *s, int x, int y, int xa, int xb) {
    int lo = xa > x ? xa : x, hi = xb < x + s->w ? xb : x + s->w;
    for (int sy = 0; sy < s->h; sy++) {
        const unsigned char *q = s->px + ((size_t)sy * s->w + (size_t)(lo - x)) * 4;
        for (int px = lo; px < hi; px++, q += 4) {
            if (!q[3]) continue;
            unsigned char *d = at(px, y + sy);
            if (q[3] == 255) { d[0] = q[0]; d[1] = q[1]; d[2] = q[2]; continue; }
            for (int c = 0; c < 3; c++) d[c] = d[c] + ((int)(q[c] - d[c]) * (int)q[3] + 127) / 255;
        }
    }
}

static void draw_marks(const struct bundle *b, int xa, int xb, const struct widget *w, const struct placed *p) {
    const struct marks *k = &b->mk[w->marks];
    struct mgeom g;
    marks_geom(b, w, p->pct, &g);
    int st = k->stagger < 0 ? -k->stagger : k->stagger;
    for (int j = 0; j < g.n; j++) {
        int c2 = g.lastc2 - 2 * (g.n - 1 - j) * k->pitch;
        const struct sprite *s;
        if (c2 <= g.hc2) { /* reached */
            if (k->reached == 0xFF) continue;
            s = &b->spr[k->reached];
        } else s = &b->spr[j == g.n - 1 && k->last != 0xFF ? k->last : k->mark];
        int x = (c2 - s->w) / 2;
        if (x >= xb || x + s->w <= xa) continue;
        blit(s, x, w->y + (w->h - s->h - st) / 2 + (k->stagger < 0 ? st : 0) + (j & 1 ? k->stagger : 0), xa, xb);
    }
    if (k->head != 0xFF) {
        const struct sprite *s = &b->spr[k->head];
        if (g.hx < xb && g.hx + s->w > xa) blit(s, g.hx, w->y + (w->h - s->h) / 2, xa, xb);
    }
}

static void draw_bar(int xa, int xb, const struct widget *w, const struct placed *p) {
    int lo = xa > p->lo ? xa : p->lo, hi = xb < p->hi ? xb : p->hi;
    const unsigned char c0 = p->col[0], c1 = p->col[1], c2 = p->col[2]; /* locals: a char store may alias p->col, so GCC reloaded it per pixel */
    for (int py = w->valign == BAR_UP ? p->base : w->y; py < w->y + w->h; py++)
        for (int px = lo; px < hi; px++) { unsigned char *d = at(px, py); d[0] = c0; d[1] = c1; d[2] = c2; }
}

/* Graph series k: colour c over the pixel by alpha a (0..255), rounded as text is. */
static inline void blend(unsigned char *d, const unsigned char *c, int a) {
    for (int k = 0; k < 3; k++) d[k] = d[k] + ((int)(c[k] - d[k]) * a + 127) / 255;
}

/* A graph, in the band's columns [xa, xb): each series' fill (its colour at its
 * alpha from the line down to the box's bottom, the top pixel by coverage),
 * then each series' line (an antialiased stroke of width L with round ends,
 * coverage = L/2 + 1/2 - the distance from the pixel's centre). Sample j of n
 * is at x = X + 1/2 + j (W - 1) / (n - 1), its line's centre at
 * y = Y + L/2 + (H - L)(1 - s/top), so the stroke stays in the box. Segments
 * join samples that both have a value; a lone sample is a dot. Every pixel's
 * value depends only on its own position, so bands drawn apart join exactly. */
#define G_LOCAL 64
static void graph_cols(struct bundle *b, int xa, int xb, const struct widget *w, const struct placed *p) {
    const struct graph *g = &b->gr[w->ref];
    int X = w->x, Y = w->y, Yb = w->y + w->h, n = g->n;
    int c0 = xa > X ? xa : X, c1 = xb < X + w->w ? xb : X + w->w;
    if (c0 >= c1) return;
    double L = g->lw4 / 4.0, R = L / 2 + 0.5, dx = (double)(w->w - 1) / (n - 1), span = w->h - L;
    /* the samples the columns and a stroke's reach need, with a neighbour on each side */
    int j0 = (int)floor((c0 - X - R) / dx) - 1, j1 = (int)floor((c1 - X + R) / dx) + 2;
    if (j0 < 0) j0 = 0;
    if (j1 > n - 1) j1 = n - 1;
    if (j1 - j0 >= G_LOCAL) j1 = j0 + G_LOCAL - 1; /* not reached: 16 columns, dx >= 1 and L <= 16 need at most 40 */
    double sy[2][G_LOCAL];
    for (int k = 0; k < 2; k++)
        for (int j = j0; j <= j1; j++) {
            uint16_t c = g->hist[k * n + (g->head + j) % n];
            double f = c == G_NONE ? 0 : g_dec(c) / p->top;
            sy[k][j - j0] = c == G_NONE ? NAN : Y + L / 2 + span * (1 - (f > 1 ? 1 : f));
        }
#define SY(k, j) ((j) < j0 || (j) > j1 ? NAN : sy[k][(j) - j0])
    for (int k = 0; k < 2; k++) {
        if (!g->alpha[k]) continue;
        const unsigned char *col = k ? g->b2 : w->b;
        for (int px = c0; px < c1; px++) {
            double u = (px - X) / dx;
            int j = (int)u;
            if (j > n - 2) j = n - 2;
            double ya = SY(k, j), yb = SY(k, j + 1);
            if (isnan(ya) || isnan(yb)) continue;
            double yl = ya + (yb - ya) * (u - j);
            int full = g->alpha[k];
            unsigned char in[3] = {0, 0, 0}, out[3] = {0, 0, 0};
            int have = 0;
            for (int py = (int)yl; py < Yb; py++) {
                double cov = py + 1 - yl;
                unsigned char *d = at(px, py);
                if (cov < 1) { int a = (int)(cov * full + 0.5); if (a) blend(d, col, a); continue; }
                /* the fill over a background that repeats down the column: reuse the last result */
                if (have && d[0] == in[0] && d[1] == in[1] && d[2] == in[2]) { d[0] = out[0]; d[1] = out[1]; d[2] = out[2]; continue; }
                in[0] = d[0]; in[1] = d[1]; in[2] = d[2];
                blend(d, col, full);
                out[0] = d[0]; out[1] = d[1]; out[2] = d[2]; have = 1;
            }
        }
    }
    for (int k = 0; k < 2; k++) {
        if (k && g->metric2 == 0xFF) break;
        const unsigned char *col = k ? g->a2 : w->a;
        for (int px = c0; px < c1; px++) {
            double cx = px + 0.5, sx[2 * G_LOCAL][4];
            int ns = 0, ja = (int)floor((cx - R - X - 0.5) / dx), jb = (int)floor((cx + R - X - 0.5) / dx);
            if (ja < 0) ja = 0;
            if (jb > n - 1) jb = n - 1;
            double ylo = Yb, yhi = Y;
            for (int j = ja; j <= jb; j++) {
                double y = SY(k, j), yn = SY(k, j + 1);
                if (isnan(y)) continue;
                double x = X + 0.5 + j * dx;
                if (!isnan(yn) && j + 1 < n) { sx[ns][0] = x; sx[ns][1] = y; sx[ns][2] = X + 0.5 + (j + 1) * dx; sx[ns][3] = yn; }
                else if (isnan(SY(k, j - 1))) { sx[ns][0] = sx[ns][2] = x; sx[ns][1] = sx[ns][3] = y; }
                else continue;
                if (sx[ns][1] < ylo) ylo = sx[ns][1];
                if (sx[ns][3] < ylo) ylo = sx[ns][3];
                if (sx[ns][1] > yhi) yhi = sx[ns][1];
                if (sx[ns][3] > yhi) yhi = sx[ns][3];
                ns++;
            }
            if (!ns) continue;
            int r0 = (int)floor(ylo - R), r1 = (int)ceil(yhi + R);
            if (r0 < Y) r0 = Y;
            if (r1 > Yb) r1 = Yb;
            double in2 = R > 1 ? (R - 1) * (R - 1) : -1, out2 = R * R;
            for (int py = r0; py < r1; py++) {
                double cy = py + 0.5, d2 = out2;
                for (int s = 0; s < ns; s++) {
                    double vx = sx[s][2] - sx[s][0], vy = sx[s][3] - sx[s][1], ex = cx - sx[s][0], ey = cy - sx[s][1];
                    double ll = vx * vx + vy * vy, t = ll > 0 ? (ex * vx + ey * vy) / ll : 0;
                    t = t < 0 ? 0 : t > 1 ? 1 : t;
                    double qx = ex - t * vx, qy = ey - t * vy, e2 = qx * qx + qy * qy;
                    if (e2 < d2) d2 = e2;
                }
                if (d2 >= out2) continue;
                int a = d2 <= in2 ? 255 : (int)((R - sqrt(d2)) * 255 + 0.5);
                if (a > 255) a = 255;
                if (a > 0) blend(at(px, py), col, a);
            }
        }
    }
#undef SY
}

static void draw_graph(struct bundle *b, int xa, int xb, const struct widget *w, const struct placed *p) {
    for (int a = xa; a < xb; a += BAND) graph_cols(b, a, a + BAND < xb ? a + BAND : xb, w, p);
}

static void draw_widget(struct bundle *b, int xa, int xb, const struct widget *w, const struct placed *p) {
    if (w->type == W_TEXT) draw_text(b, xa, xb, w, p);
    else if (w->type == W_RING) draw_ring(b, xa, xb, w, p);
    else if (w->type == W_BAR && w->marks != 0xFF) draw_marks(b, xa, xb, w, p);
    else if (w->type == W_BAR) draw_bar(xa, xb, w, p);
    else draw_graph(b, xa, xb, w, p);
}

/* What a widget shows, as text: its string (and a travelling text's percentage),
 * its percentage, or a graph's generation (every change of its history). Equal
 * keys draw equal pixels. */
static void widget_key(const struct bundle *b, const struct widget *w, const struct metrics *m, char *t, size_t n) {
    char d[24];
    if (w->type == W_TEXT) {
        char s[48];
        widget_text(w, m, s, sizeof s);
        if (w->w || w->h) join(t, n, tf_u64(d, (unsigned)widget_pct(w, m)), "@", s, NULL); /* travel: where it is */
        else if (w->follow != 0xFF) /* where it is: the value of the ring it follows, and whether its texts are mirrored */
            join(t, n, tf_u64(d, (unsigned)widget_pct(&b->wid[w->follow], m)), follow_mirror(b, w->follow, m) ? "m" : "", "@", s, NULL);
        else join(t, n, s, NULL);
    } else if (w->type == W_GRAPH) join(t, n, "g", tf_u64(d, b->gr[w->ref].gen), NULL);
    else join(t, n, tf_u64(d, (unsigned)widget_pct(w, m)), NULL);
}

/* Mark regions whose widgets would show something different. */
static void detect_changes(struct bundle *b, const struct metrics *m) {
    char t[KEY_MAX];
    for (int i = 0; i < b->nwid; i++) {
        struct widget *w = &b->wid[i];
        widget_key(b, w, m, t, sizeof t);
        if (strcmp(t, w->shown)) { memcpy(w->shown, t, sizeof w->shown); b->reg[w->region].dirty = 1; }
    }
}

/* Draw and encode the bands of a stats region whose pixels change, straight into
 * its scan. With one restart interval per MCU row every band is an independent
 * entropy-coded segment, so unchanged bands keep their bytes: a band's pixels are
 * its background plus the widgets whose x range meets it, so it is redrawn when a
 * widget whose shown key changed touched it before or touches it now. Band k is
 * framebuffer MCU row start_row + k; the marker after it is RST((start_row + k) mod 8).
 * At 270 degrees band 0 holds the region's last landscape columns.
 *
 * Splice in place: the bytes from the first changed band on move up by a gap,
 * then each band is copied back or re-encoded in order. The write position w
 * never passes the start of the next band still to be copied: a band is encoded
 * with room up to there minus the marker and the encoder's slack. A band that
 * does not fit pushes the rest of the scan to the end of the buffer and is
 * encoded again; the buffer is the budget plus that slack, so a scan that fits
 * the budget never fails for lack of room (one that does not is refused, as
 * before). The gap keeps the pages touched to about the scan's own size. */
static size_t splice_gap = 8192;   /* the tests also run it at 0, which takes the move-to-the-end path */
static unsigned long splice_moves; /* times that path was taken */
static unsigned long bands_encoded; /* for the tests and the benchmark */

/* n RGB888 pixels as RGB565 (5 bits red, 6 green, 5 blue, red in the top bits),
 * big- or little-endian: what a raw-pixel screen takes (the 428x142 strip:
 * little-endian, seen on arc). */
static void pack565(unsigned char *out, const unsigned char *rgb, size_t n, int le) {
    for (size_t i = 0; i < n; i++, rgb += 3, out += 2) {
        unsigned v = (unsigned)(rgb[0] >> 3) << 11 | (unsigned)(rgb[1] >> 2) << 5 | rgb[2] >> 3;
        out[!le] = (unsigned char)(v & 0xFF);
        out[le] = (unsigned char)(v >> 8);
    }
}

/* Both encodings draw the same RGB rows before packing or compression. */
static int draw_band(struct bundle *b, int ri, int k) {
    struct region *r = &b->reg[ri];
    int xa, xb, rows = band_cols(b, r, k, &xa, &xb);
    size_t bytes = (size_t)rows * b->dev.fb_w * 3;
    if (pread(r->fd, band, bytes, (off_t)k * BAND * b->dev.fb_w * 3) != (ssize_t)bytes) return fail("background read", NULL);
    for (int i = 0; i < b->nwid; i++) {
        const struct widget *wd = &b->wid[i];
        const struct placed *p = &placed[i];
        if (wd->region == ri && p->hi > xa && p->lo < xb) draw_widget(b, xa, xb, wd, p);
    }
    return rows;
}

static int render_region(struct bundle *b, int ri, const struct metrics *m) {
    struct region *r = &b->reg[ri];
    int nb = r->rows, fbw = b->dev.fb_w;
    uint8_t dirty[(FB_MAX + BAND - 1) / BAND];
    memset(dirty, !r->cached, (size_t)nb);
    char t[KEY_MAX];
    for (int i = 0; i < b->nwid; i++) {
        struct widget *w = &b->wid[i];
        if (w->region != ri) continue;
        place(b, w, m, &placed[i]);
        widget_key(b, w, m, t, sizeof t);
        if (r->cached && !strcmp(t, w->drawn)) continue;
        int lo[2] = {w->dlo, placed[i].clo}, hi[2] = {w->dhi, placed[i].chi};
        if (w->marks != 0xFF && r->cached) { /* marks: what lies between the old and the new head changes too */
            lo[0] = lo[0] < lo[1] ? lo[0] : lo[1]; hi[0] = hi[0] > hi[1] ? hi[0] : hi[1];
            lo[1] = hi[1] = 0;
        }
        if (w->type == W_RING && r->cached) { /* the arc: the pixels whose threshold lies between the values, or all of it when its colour changed */
            const struct ringmap *rm = &b->rings[w->ref];
            int a = w->dpct < placed[i].pct ? w->dpct : placed[i].pct, z = w->dpct < placed[i].pct ? placed[i].pct : w->dpct;
            int x0 = w->x - rm->r, alo = INT32_MAX, ahi = INT32_MIN, k0, k1;
            unsigned char ca[3], cz[3];
            ramp(w, w->dpct, ca); ramp(w, placed[i].pct, cz);
            if (a > 0 && memcmp(ca, cz, 3)) { alo = x0; ahi = x0 + 2 * rm->r + 1; }
            else for (int t = a + 1; t <= z; t++)
                if (rm->ext[t - 1][0] < rm->ext[t - 1][1]) {
                    if (x0 + rm->ext[t - 1][0] < alo) alo = x0 + rm->ext[t - 1][0];
                    if (x0 + rm->ext[t - 1][1] > ahi) ahi = x0 + rm->ext[t - 1][1];
                }
            if (alo < ahi) { bands_of(b, r, alo, ahi, &k0, &k1); memset(dirty + k0, 1, (size_t)(k1 - k0)); }
        }
        for (int k = 0; k < 2; k++) {
            int k0, k1;
            bands_of(b, r, lo[k], hi[k], &k0, &k1);
            memset(dirty + k0, 1, (size_t)(k1 - k0));
        }
        memcpy(w->drawn, t, sizeof w->drawn);
        w->dlo = placed[i].clo; w->dhi = placed[i].chi; w->dpct = (int16_t)placed[i].pct;
    }
    int k0 = 0;
    while (k0 < nb && !dirty[k0]) k0++;
    if (k0 == nb) { r->dirty = 0; return 0; }
    if (b->dev.pixels != PX_JPEG) { /* raw: each dirty band drawn and packed in place, no encoding */
        for (int k = k0; k < nb; k++) {
            if (!dirty[k]) continue;
            int rows = draw_band(b, ri, k);
            if (rows < 0) return -1;
            size_t px = (size_t)rows * fbw;
            pack565(r->scan + (size_t)k * BAND * fbw * 2, band, px, b->dev.pixels == PX_RGB565LE);
            bands_encoded++;
        }
        r->scan_len = (size_t)r->w * fbw * 2;
        r->cached = 1;
        r->dirty = 0;
        return 0;
    }
    je_setup(&enc, b->quality);
    /* old band j now sits at bands[j].off + delta; nextc[k]: the first band after k still to be copied */
    size_t old_len = r->cached ? r->scan_len : 0, start = r->cached ? r->bands[k0].off : 0;
    size_t delta = SCAN_CAP - old_len < splice_gap ? SCAN_CAP - old_len : splice_gap;
    if (r->cached) memmove(r->scan + start + delta, r->scan + start, old_len - start);
    r->cached = 0; /* until every band is back in place */
    int nextc[(FB_MAX + BAND - 1) / BAND], next = nb;
    for (int k = nb - 1; k >= k0; k--) { nextc[k] = next; if (!dirty[k]) next = k; }
    size_t w = start;
    for (int k = k0; k < nb; k++) {
        if (!dirty[k]) {
            memmove(r->scan + w, r->scan + r->bands[k].off + delta, r->bands[k].len);
        } else {
            int rows = draw_band(b, ri, k);
            if (rows < 0) return -1;
            size_t n = 0;
            for (;;) {
                int c = nextc[k];
                size_t room_end = c < nb ? r->bands[c].off + delta : SCAN_CAP;
                if (room_end >= w + JE_SLACK + 2) n = je_band(&enc, band, (unsigned)fbw, rows, r->scan + w, room_end - w - JE_SLACK - 2);
                if (n || c == nb || delta == SCAN_CAP - old_len) break;
                /* no room before the next band to keep: move the rest to the end and retry */
                size_t from = r->bands[c].off, nd = SCAN_CAP - old_len;
                memmove(r->scan + from + nd, r->scan + from + delta, old_len - from);
                delta = nd;
                splice_moves++;
            }
            if (!n) return fail("stats encode", "over the frame budget");
            r->bands[k].len = (uint32_t)n;
            bands_encoded++;
        }
        r->bands[k].off = (uint32_t)w;
        w += r->bands[k].len;
        if (k + 1 < nb) {
            r->scan[w++] = 0xFF;
            r->scan[w++] = 0xD0 + ((r->start_row + k) & 7);
        }
    }
    r->scan_len = w;
    r->scan_sum = bsum(r->scan, w);
    r->cached = 1;
    r->dirty = 0;
    return 0;
}

static int render_dirty(struct bundle *b, const struct metrics *m) {
    for (int i = 0; i < b->nreg; i++)
        if (b->reg[i].kind == R_STATS && b->reg[i].dirty && render_region(b, i, m)) return -1;
    return 0;
}

/* Finish a bundle after load: the header stats strips need (strips must carry the
 * same tables), first render, frame header with the full height. */
static int prime(struct bundle *b, const struct metrics *m) {
    if (b->dev.pixels != PX_JPEG) { /* raw: no header to set up */
        for (int i = 0; i < b->nwid; i++) b->wid[i].shown[0] = 0;
        detect_changes(b, m);
        for (int i = 0; i < b->nreg; i++) b->reg[i].dirty |= b->reg[i].kind == R_STATS;
        return render_dirty(b, m) ? -1 : 0;
    }
    int stats = 0;
    for (int i = 0; i < b->nreg; i++) stats |= b->reg[i].kind == R_STATS;
    if (stats) {
        unsigned char h[HDR_CAP];
        je_setup(&enc, b->quality);
        size_t hl = je_header(&enc, h, b->dev.fb_w, 16);
        if (!b->hdr_len) { memcpy(b->hdr, h, hl); b->hdr_len = hl; }
        else if (hl != b->hdr_len || !same_tables(b->hdr, h, hl)) return fail("stats tables differ from strips", NULL);
    }
    for (int i = 0; i < b->nwid; i++) b->wid[i].shown[0] = 0;
    detect_changes(b, m);
    for (int i = 0; i < b->nreg; i++) b->reg[i].dirty |= b->reg[i].kind == R_STATS;
    if (render_dirty(b, m)) return -1;
    int s = sof_offset(b->hdr, b->hdr_len);
    if (s < 0) return fail("no SOF", NULL);
    unsigned total = 0;
    for (int i = 0; i < b->nreg; i++) total += b->reg[i].w;
    b->hdr[s] = total >> 8; b->hdr[s + 1] = total & 0xFF;
    b->hdr_sum = bsum(b->hdr, b->hdr_len);
    return 0;
}

/* A frame is a list of pieces: bytes in memory, or a range of an animation
 * strips file that goes to the panel by sendfile without passing through here. */
struct piece { const unsigned char *p; size_t len; int fd; off_t off; }; /* p NULL: len bytes of fd at off */
#define MAX_PIECES (2 * MAX_REGIONS + 4)

/* Assemble one frame; returns the JPEG length (0 on error). */
static unsigned char sep[MAX_REGIONS][2];
static unsigned char eoi[2] = {0xFF, 0xD9};

static size_t assemble(struct bundle *b, struct piece *pc, int *cnt, uint32_t *sum) {
    if (b->dev.pixels != PX_JPEG) { /* raw: the stats regions' pixels in framebuffer order, nothing between */
        size_t len = 0;
        int k = 0;
        for (int i = 0; i < b->nreg; i++) {
            struct region *r = &b->reg[b->order[i]];
            pc[k++] = (struct piece){r->scan, r->scan_len, -1, 0};
            len += r->scan_len;
        }
        *cnt = k; *sum = 0;
        return len;
    }
    size_t len = b->hdr_len;
    uint32_t s = b->hdr_sum;
    int k = 0;
    pc[k++] = (struct piece){b->hdr, b->hdr_len, -1, 0};
    for (int i = 0; i < b->nreg; i++) {
        struct region *r = &b->reg[b->order[i]];
        if (r->kind == R_ANIM) {
            uint32_t n = r->offs[r->cur + 1] - r->offs[r->cur];
            pc[k++] = (struct piece){NULL, n, r->fd, r->offs[r->cur]};
            s += r->sums[r->cur];
            len += n;
        } else {
            pc[k++] = (struct piece){r->scan, r->scan_len, -1, 0};
            s += r->scan_sum;
            len += r->scan_len;
        }
        if (i + 1 < b->nreg) {
            unsigned idx = (r->start_row + r->rows - 1) & 7;
            sep[i][0] = 0xFF; sep[i][1] = 0xD0 + idx;
            pc[k++] = (struct piece){sep[i], 2, -1, 0};
            s += 0xFF + sep[i][1];
            len += 2;
        }
    }
    pc[k++] = (struct piece){eoi, 2, -1, 0};
    s += 0xFF + 0xD9;
    len += 2;
    *cnt = k; *sum = s;
    return len;
}

static void advance(struct bundle *b) {
    for (int i = 0; i < b->nreg; i++)
        if (b->reg[i].kind == R_ANIM) b->reg[i].cur = (b->reg[i].cur + 1) % b->reg[i].count;
}

/* ---------------------------------- panel ---------------------------------- */

static int tty = -1, fake_port; /* fake_port: --port names a regular file (tests) */
static int soft_io, io_failed, io_errno; /* soft_io: a write error marks io_failed (errno in io_errno) instead of ending the player (another screen) */

static void write_all(const void *p, size_t n) {
    const unsigned char *c = p;
    while (n && !io_failed) {
        ssize_t w = write(tty, c, n);
        if (w < 0) { if (errno == EINTR) continue; if (soft_io) { io_failed = 1; io_errno = errno; return; } die("write"); }
        c += w; n -= w;
    }
}

static void writev_all(int out, struct iovec *iov, int cnt) {
    while (cnt) {
        ssize_t w = writev(out, iov, cnt);
        if (w < 0) { if (errno == EINTR) continue; die("writev"); }
        while (cnt && (size_t)w >= iov->iov_len) { w -= iov->iov_len; iov++; cnt--; }
        if (cnt) { iov->iov_base = (char *)iov->iov_base + w; iov->iov_len -= w; }
    }
}

/* len bytes of fd at off to out: sendfile (tty splice_write, Linux >= 5.10), or,
 * where the kernel refuses that, through a small buffer. */
static int no_sendfile;
static void send_range(int out, int fd, off_t off, size_t len) {
    while (len && !no_sendfile) {
        ssize_t w = sendfile(out, fd, &off, len);
        if (w > 0) { len -= (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EINVAL || errno == ENOSYS)) { no_sendfile = 1; break; }
        die("sendfile");
    }
    unsigned char *chunk = band; /* between renders the band buffer is free */
    while (len) {
        ssize_t n = pread(fd, chunk, len < band_cap ? len : band_cap, off);
        if (n <= 0) die("strips read");
        struct iovec v = {chunk, (size_t)n};
        writev_all(out, &v, 1);
        off += n; len -= (size_t)n;
    }
}

/* Write pieces in order: runs of memory pieces with one writev, file pieces by send_range. */
static void emit(int out, const struct piece *pc, int cnt) {
    struct iovec iov[MAX_PIECES + 2];
    int n = 0;
    for (int i = 0; i <= cnt; i++) {
        if (i < cnt && pc[i].p) { iov[n++] = (struct iovec){(void *)pc[i].p, pc[i].len}; continue; }
        if (n) { writev_all(out, iov, n); n = 0; }
        if (i < cnt) send_range(out, pc[i].fd, pc[i].off, pc[i].len);
    }
}

static void control(unsigned key, const unsigned char *payload, unsigned plen) {
    unsigned char f[64];
    unsigned len = plen + 7, s = 0;
    f[0] = 0x55; f[1] = 0xAA; f[2] = len & 0xFF; f[3] = len >> 8; f[4] = key;
    if (plen) memcpy(f + 5, payload, plen);
    for (unsigned i = 0; i < 5 + plen; i++) s += f[i];
    f[5 + plen] = s & 0xFF; f[6 + plen] = (s >> 8) & 0xFF;
    write_all(f, len);
}

static size_t drain_input(int wait_ms) {
    if (fake_port) return 0;
    unsigned char junk[4096];
    size_t got = 0;
    struct pollfd pfd = {tty, POLLIN, 0};
    for (;;) {
        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0 && errno == EINTR && !stopping) continue; /* SIGHUP: keep waiting */
        if (pr <= 0 || !(pfd.revents & POLLIN)) break;
        ssize_t n = read(tty, junk, sizeof junk);
        if (n <= 0) break;
        got += (size_t)n;
        wait_ms = 50;
    }
    return got;
}

static const unsigned char CLEAR[] = {0xFF, 0xD9, 0xFF, 0xD9, 0, 0, 0, 0};
static const unsigned char ABORT[] = {0xFF, 0xD9, 0xFF, 0xD9};

/* Screen off, as the vendor app does on Windows shutdown: abort the frame
 * stream, pause (the firmware ignores the two when they arrive merged), then
 * opcode 0x14 [0,0]. The panel stays dark while USB standby power lasts and
 * answers nothing until opcode 0x01 restarts it. */
static void screen_off(void) {
    write_all(ABORT, sizeof ABORT);
    usleep(20000);
    static const unsigned char off[2] = {0, 0};
    control(0x14, off, 2);
}

/* Several HONGTAI screens can share one USB serial number (arc has the 6.67"
 * panel and a 428x142 strip), so /dev/serial/by-id names only one of them. A
 * screen is chosen by what it reports: device info (0x06) answers JSON with its
 * width, height and whether the display is on. */
struct panel_info { int answered, w, h, on, known; }; /* known: the answer names the display state */

static int json_int(const char *j, const char *key) {
    const char *p = strstr(j, key);
    return p ? (int)parse_int(p + strlen(key), NULL) : -1;
}

/* Why the last claim_port failed ("open: Permission denied"), for the off step's report. */
static char claim_err[128];
static int claim_fail(const char *what) { join(claim_err, sizeof claim_err, what, ": ", strerror(errno), NULL); return -1; }

static int raw_tty(int fd) {
    struct termios t;
    if (tcgetattr(fd, &t) < 0) return claim_fail("tcgetattr");
    cfmakeraw(&t);
    t.c_cflag |= CLOCAL | CREAD;
    cfsetspeed(&t, B115200); /* ignored by CDC-ACM */
    if (tcsetattr(fd, TCSANOW, &t) < 0) return claim_fail("tcsetattr");
    return 0;
}

/* Give a port back: drop exclusive mode first, or it outlives this close.
 * Closing the last descriptor also drops the flock. */
static void close_tty(void) {
    ioctl(tty, TIOCNXCL);
    close(tty);
    tty = -1;
}

/* Open a port and hold it: flock(2) LOCK_EX, the mark that a player drives it
 * (root honours it too), then TIOCEXCL. -2 when another process holds it (a
 * driven screen), -1 when it cannot be opened. */
#define PORT_BUSY (-2)
static int claim_port(const char *port) {
    claim_err[0] = 0;
    int fd = open(port, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) return errno == EBUSY ? PORT_BUSY : claim_fail("open"); /* EBUSY: TIOCEXCL held elsewhere */
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        int busy = errno == EWOULDBLOCK;
        if (!busy) claim_fail("flock");
        close(fd);
        return busy ? PORT_BUSY : -1;
    }
    if (isatty(fd) && (ioctl(fd, TIOCEXCL) < 0 ? claim_fail("TIOCEXCL") : raw_tty(fd)) < 0) { close(fd); return -1; }
    return fd;
}

/* Read what the screen sends: up to first_ms for the first byte, then until it
 * has been quiet for quiet_ms (or buf is full). Bytes read; *first: ms to the first. */
static size_t read_reply(unsigned char *buf, size_t cap, int first_ms, int quiet_ms, long *first) {
    size_t got = 0;
    struct pollfd pfd = {tty, POLLIN, 0};
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (first) *first = -1;
    for (int wait = first_ms; got < cap;) {
        int pr = poll(&pfd, 1, wait);
        if (pr < 0 && errno == EINTR && !stopping) continue;
        if (pr <= 0 || !(pfd.revents & POLLIN)) break;
        ssize_t n = read(tty, buf + got, cap - got);
        if (n <= 0) break;
        if (!got && first) { clock_gettime(CLOCK_MONOTONIC, &t1); *first = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000; }
        got += (size_t)n;
        wait = quiet_ms;
    }
    return got;
}

/* The last device-info answer, as it came (the off step reports it). */
static unsigned char info_rep[2048];
static size_t info_len;

/* Ask the screen open on tty for device info (0x06) and read the reply. */
static struct panel_info ask_info(void) {
    struct panel_info in = {0, -1, -1, 0, 0};
    control(0x06, NULL, 0); /* device info, as the vendor app does before live mode */
    info_len = read_reply(info_rep, sizeof info_rep - 1, 1000, 50, NULL);
    char rep[sizeof info_rep];
    memcpy(rep, info_rep, info_len);
    rep[info_len] = 0;
    for (size_t i = 0; i < info_len; i++) if (!rep[i]) rep[i] = ' '; /* binary frame header */
    in.answered = info_len > 0;
    in.w = json_int(rep, "\"width\":");
    in.h = json_int(rep, "\"height\":");
    int off = strstr(rep, "\"diplay_on\":false") || strstr(rep, "\"display_on\":false");
    in.known = off || strstr(rep, "\"diplay_on\":true") || strstr(rep, "\"display_on\":true");
    in.on = !off;
    return in;
}

/* n bytes as text: printable ASCII as is, the rest as \xNN; cut to fit cap. */
static char *shown(char *out, size_t cap, const unsigned char *b, size_t n) {
    size_t k = 0;
    for (size_t i = 0; i < n && k + 8 < cap; i++) {
        if (b[i] >= 0x20 && b[i] < 0x7f && b[i] != '\\') out[k++] = (char)b[i];
        else { out[k++] = '\\'; out[k++] = 'x'; out[k++] = "0123456789abcdef"[b[i] >> 4]; out[k++] = "0123456789abcdef"[b[i] & 15]; }
        if (k + 8 >= cap && i + 1 < n) { out[k++] = '.'; out[k++] = '.'; out[k++] = '.'; break; }
    }
    out[k] = 0;
    return out;
}

/* Open a port as the panel and ask for device info; tty stays open (and held). */
static struct panel_info query(const char *port) {
    struct panel_info in = {0, -1, -1, 0, 0};
    tty = claim_port(port);
    if (tty < 0) { tty = -1; return in; }
    write_all(CLEAR, sizeof CLEAR);
    usleep(300000);
    drain_input(0);
    return ask_info();
}

/* A USB id as sysfs writes it: four lowercase hex digits. */
static char *hex4(char out[5], unsigned v) {
    for (int i = 3; i >= 0; i--, v >>= 4) out[i] = "0123456789abcdef"[v & 15];
    out[4] = 0;
    return out;
}

/* Every CDC-ACM port of a USB device vid:pid (HONGTAI screens are 33c3:7792). */
static int usb_ports(const struct device *d, char ports[][32], int max) {
    char tty[MAX_NAMES][32], p[PATH_MAX], id[2][8], want[2][5];
    hex4(want[0], d->vid); hex4(want[1], d->pid);
    int n = 0, nt = list_names("/dev", "ttyACM", tty);
    for (int i = 0; i < nt && n < max; i++) {
        read_small(join(p, sizeof p, "/sys/class/tty/", tty[i], "/device/../idVendor", NULL), id[0], sizeof id[0]);
        read_small(join(p, sizeof p, "/sys/class/tty/", tty[i], "/device/../idProduct", NULL), id[1], sizeof id[1]);
        if (!strncmp(id[0], want[0], 4) && !strncmp(id[1], want[1], 4)) join(ports[n++], 32, "/dev/", tty[i], NULL);
    }
    return n;
}

/* Restart (0x01) the screen open on tty: it re-enumerates in about 6 s with
 * its display on. The only proven way back from screen_off() on fw 3.4. */
static void restart_open_screen(void) {
    control(0x01, NULL, 0);
    close_tty();
    for (int i = 0; i < 20 && !stopping; i++) usleep(500000); /* 10 s: gone, then back */
}

/* Find and open the screen the bundle names: its USB id and the size it
 * reports (device info), turning it on if it is off. Sets driven to its port.
 * cand: explicit ports to try instead of every port of the USB id (one regular
 * file: a test port); ncand 0 to search. A port another process holds is skipped. */
#define MAX_SCREENS 16
static char driven[PATH_MAX];
static void hongtai_open(const struct device *d, char cand[][32], int ncand) {
    int w = d->rep_w, h = d->rep_h;
    struct stat st;
    if (ncand == 1 && stat(cand[0], &st) == 0 && S_ISREG(st.st_mode)) {
        fake_port = 1;
        tty = open(cand[0], O_WRONLY | O_TRUNC | O_CLOEXEC);
        if (tty < 0) die(cand[0]);
        join(driven, sizeof driven, cand[0], NULL);
        tf_say(2, "test port ", cand[0], "\n", NULL);
        return;
    }
    for (int attempt = 0; attempt < 2 && !stopping; attempt++) {
        char ports[MAX_SCREENS][32];
        int n = ncand ? ncand : usb_ports(d, ports, MAX_SCREENS), restarted = 0;
        if (ncand) memcpy(ports, cand, sizeof ports[0] * (size_t)ncand);
        for (int i = 0; i < n; i++) {
            struct panel_info in = query(ports[i]);
            if (tty < 0) { if (claim_err[0]) tf_say(2, ports[i], ": ", claim_err, "\n", NULL); continue; }
            if (in.answered && in.w == w && in.h == h) {
                char a[24], c[24];
                if (in.on) {
                    join(driven, sizeof driven, ports[i], NULL);
                    tf_say(2, "panel ", ports[i], " (", tf_u64(a, w), "x", tf_u64(c, h), ")\n", NULL);
                    return;
                }
                if (attempt == 0) { tf_say(2, "panel ", ports[i], " is off; restarting it\n", NULL); restart_open_screen(); restarted = 1; break; }
            }
            if (!in.answered && attempt == 0) { /* older firmware: a blanked screen answers nothing */
                tf_say(2, ports[i], " silent; restarting it\n", NULL);
                restart_open_screen();
                restarted = 1;
                continue;
            }
            close_tty();
        }
        if (!restarted) break;
    }
    char a[24], c[24], v[5], pi[5];
    tf_say(2, "no ", tf_u64(a, w), "x", tf_u64(c, h), " HONGTAI screen (USB ", hex4(v, d->vid), ":", hex4(pi, d->pid), ") found\n", NULL);
    exit(1);
}

static void hongtai_brightness(int v) {
    unsigned char c = v < 0 ? 0 : v > 100 ? 100 : v;
    control(0x03, &c, 1);
}

/* Live mode (0x11, also the keepalive), then brightness. */
static void hongtai_start(int brightness) {
    control(0x11, NULL, 0);
    hongtai_brightness(brightness);
}

/* A frame: 4-byte little-endian JPEG length, the JPEG, a 16-bit sum of every byte before it. */
static int frame_raw; /* the bundle being played sends bare raw frames (set in run) */
static void hongtai_frame(struct piece *pc, int cnt, size_t jlen, uint32_t sum) {
    if (frame_raw) { emit(tty, pc + 1, cnt); return; } /* RGB565: no length, no checksum */
    static unsigned char lenb[4], ck[2];
    uint32_t jl = (uint32_t)jlen;
    memcpy(lenb, &jl, 4);
    sum += lenb[0] + lenb[1] + lenb[2] + lenb[3];
    ck[0] = sum & 0xFF; ck[1] = (sum >> 8) & 0xFF;
    pc[0] = (struct piece){lenb, 4, -1, 0};
    pc[cnt + 1] = (struct piece){ck, 2, -1, 0};
    emit(tty, pc, cnt + 2);
}

static void hongtai_keepalive(void) {
    control(0x11, NULL, 0);
    drain_input(0);
}

static void hongtai_off(int keep_image) {
    if (keep_image) write_all(CLEAR, sizeof CLEAR);
    else screen_off();
}

/* A black w x h frame for a screen with no bundle (the off step): the JPEG is
 * the encoder's header and one flat band per MCU row with restart markers, as
 * frames are assembled; then the frame: length, JPEG, 16-bit sum. 0 when it
 * does not fit. */
static size_t black_frame(unsigned char *out, size_t cap, unsigned w, unsigned h) {
    static struct je e;
    unsigned char *rgb = calloc((size_t)w * 16, 3);
    if (!rgb || cap < 4 + HDR_CAP + 4 + JE_SLACK) { free(rgb); return 0; }
    je_setup(&e, 50);
    size_t k = 4 + je_header(&e, out + 4, w, h);
    for (unsigned r = 0, rows = (h + 15) / 16; r < rows; r++) {
        size_t room = cap - k - JE_SLACK - 4, n = je_band(&e, rgb, w, h - 16 * r < 16 ? (int)(h - 16 * r) : 16, out + k, room);
        if (!n) { free(rgb); return 0; }
        k += n;
        if (r + 1 < rows) { out[k++] = 0xFF; out[k++] = (unsigned char)(0xD0 + (r & 7)); }
    }
    free(rgb);
    out[k++] = 0xFF; out[k++] = 0xD9;
    uint32_t jl = (uint32_t)(k - 4), sum = 0;
    memcpy(out, &jl, 4);
    for (size_t i = 0; i < k; i++) sum += out[i];
    out[k++] = sum & 0xFF; out[k++] = (sum >> 8) & 0xFF;
    return k;
}

/* Sizes (as device info reports them) of the screens that may get live mode and
 * black frames before 0x14: `off --frames WxH`, for a screen proven to go off
 * only after them (arc's 6.67" panel just after it enumerates: 2400x1080).
 * Empty for the idle step at start. */
#define MAX_FRAME_SIZES 4
static int frame_sizes[MAX_FRAME_SIZES][2], nframe_sizes;
static int frames_for(int w, int h) {
    for (int i = 0; i < nframe_sizes; i++) if (frame_sizes[i][0] == w && frame_sizes[i][1] == h) return 1;
    return 0;
}

/* Turn off the screen on port unless a player holds it: the clear sequence,
 * then 0x14 alone (abort, pause, 0x14 [0,0]), then device info. 0x14 is
 * proven at the end of a live stream (the player's stop: frames, abort, 0x14);
 * a screen that has just enumerated may ignore it alone. Only a screen that
 * reports a --frames size then gets live mode (0x11), three black frames of the
 * size it reports, 0x14 and device info again: on any other screen nothing is
 * drawn, so a screen that ignores 0x14 (the 428x142 strip on arc, fw 3.4,
 * after every step tried) is never left showing black as a fake off. None of
 * these writes a setting.
 * 0: off; 1: driven by another process, left alone; -1: cannot open, a write
 * failed, or it still answers display on (or an answer without the display state).
 * off_why says which, with the errno or the last answer as it came.
 * The descriptor of a driven screen, if any, is kept aside and restored. */
static char off_why[700];
static int hongtai_off_port(const char *port) {
    int keep = tty, keep_fake = fake_port, fd = claim_port(port);
    if (fd == PORT_BUSY) { join(off_why, sizeof off_why, "driven by a player; left alone", NULL); return 1; }
    if (fd < 0) { join(off_why, sizeof off_why, "not turned off: cannot open it (", claim_err, ")", NULL); return -1; }
    tty = fd; fake_port = !isatty(fd); soft_io = 1; io_failed = 0;
    static const char *steps[] = {"0x14 alone", "live mode and black frames, then 0x14"};
    int off = 0, step = 0, last = -1, tries = 0, framed = 0;
    char size[64] = "";
    struct panel_info in = {0, -1, -1, 0, 0};
    for (; step < 2 && !off && !io_failed && !stopping; step++) {
        if (step == 0) { write_all(CLEAR, sizeof CLEAR); usleep(300000); drain_input(0); }
        else {
            if (in.w <= 0 || in.h <= 0 || !frames_for(in.w, in.h)) break; /* not a --frames screen: nothing drawn */
            unsigned w = (unsigned)in.w, h = (unsigned)in.h;
            size_t cap = 4 + HDR_CAP + 4 + JE_SLACK + (size_t)w * h / 8, n;
            unsigned char *f = malloc(cap);
            if (!f || !(n = black_frame(f, cap, w, h))) { free(f); break; }
            control(0x11, NULL, 0);
            for (int k = 0; k < 3 && !io_failed; k++) { write_all(f, n); usleep(100000); control(0x11, NULL, 0); drain_input(0); }
            free(f);
            drain_input(0);
            framed = 1;
        }
        screen_off();
        usleep(300000);
        drain_input(0);
        in = ask_info();
        last = step; tries++;
        off = !in.answered || (in.known && !in.on);
    }
    char ans[400], n[24], t[24], a[24], c[24];
    if (in.w > 0 && in.h > 0) join(size, sizeof size, tf_u64(a, (uint64_t)in.w), "x", tf_u64(c, (uint64_t)in.h), NULL);
    shown(ans, sizeof ans, info_rep, info_len);
    const char *nb = tf_u64(n, info_len), *nt = tf_u64(t, (uint64_t)tries);
    const char *how = last >= 0 ? steps[last] : "", *sz = framed ? " (" : "", *sz2 = framed ? ")" : "";
    /* why no frames were drawn, when they were not */
    char nofr[128] = "";
    if (!framed && size[0]) join(nofr, sizeof nofr, "; no frames drawn: it reports ", size, ", not a --frames size", NULL);
    if (io_failed) { join(off_why, sizeof off_why, "not turned off: write failed (", strerror(io_errno), ")", NULL); off = 0; }
    else if (off) join(off_why, sizeof off_why, "screen off (", in.answered ? "answers display off" : "no answer to device info", " after ", how, sz, framed ? size : "", sz2, ")", NULL);
    else if (stopping) join(off_why, sizeof off_why, "not turned off: stopped", NULL);
    else if (!in.known) join(off_why, sizeof off_why, "not turned off: device info after 0x14 names no display state (", nt, tries == 1 ? " step, " : " steps, the last ", how, sz, framed ? size : "", sz2, nofr, "); last answer, ", nb, " B: ", ans, NULL);
    else join(off_why, sizeof off_why, "not turned off: still answers display on (", nt, tries == 1 ? " step, " : " steps, the last ", how, sz, framed ? size : "", sz2, nofr, "); last answer, ", nb, " B: ", ans, NULL);
    close_tty();
    tty = keep; fake_port = keep_fake; soft_io = 0; io_failed = 0;
    return off ? 0 : -1;
}

/* A display port drives one kind of screen; the bundle names the port and the
 * device (identity, framebuffer, rotation), so the player keeps no device
 * constants. Ports are compiled in: the player stays one static binary. */
struct display_port {
    const char *name;
    void (*open)(const struct device *d, char cand[][32], int ncand); /* find the screen by identity, or exit; cand: explicit ports (a regular file for tests), ncand 0 to search */
    void (*start)(int brightness);
    void (*brightness)(int v);
    void (*frame)(struct piece *pc, int cnt, size_t jlen, uint32_t sum); /* the JPEG is pc[1..cnt] (byte sum `sum`); pc[0] and pc[cnt+1] are the port's */
    void (*keepalive)(void); /* at least once a second */
    void (*off)(int keep_image);
    int (*off_port)(const char *port); /* another screen off unless driven: 0 off, 1 driven, -1 failed */
    int (*ports)(const struct device *d, char ports[][32], int max); /* its screens with d's USB id */
};

static const struct display_port display_ports[N_DISPLAY_PORTS] = {
    {"hongtai-cdc", hongtai_open, hongtai_start, hongtai_brightness, hongtai_frame, hongtai_keepalive, hongtai_off, hongtai_off_port, usb_ports},
};

/* ----------------------------------- run ----------------------------------- */

static double since(const struct timespec *a, const struct timespec *b) {
    return (b->tv_sec - a->tv_sec) + (b->tv_nsec - a->tv_nsec) / 1e9;
}

static int write_once(struct bundle *b, const char *out) {
    struct piece pc[MAX_PIECES];
    int cnt; uint32_t s;
    size_t len = assemble(b, pc, &cnt, &s);
    if (!len) return 1;
    int fd = open(out, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) die(out);
    emit(fd, pc, cnt);
    close(fd);
    char d[24];
    tf_say(1, "{\"bytes\":", tf_u64(d, len), "}\n", NULL);
    return 0;
}


/* The metric vectors check sizes the stats strips with: each of sample_worst's,
 * first with every source at each candidate class in turn (a metric with fewer
 * classes keeps its last), then with the built-in metrics also at that class.
 * tests/inv (panel_props size) compares the largest with an adversarial sweep. */
#define MAX_WORST (2 * N_WORST * METRIC_CANDS)
static int worst_vectors(const struct bundle *b, struct metrics *c) {
    double (*cand)[METRIC_CANDS] = malloc(sizeof(double[M_ALL][METRIC_CANDS])); /* check only: not in the player's static data */
    int ncand[M_ALL] = {0}, classes = 1, n = 0;
    if (!cand) return 0;
    for (int i = 0; i < M_COUNT + b->nsrc; i++) {
        if (i == M_CLOCK || i == M_DATE) continue;
        if ((ncand[i] = metric_candidates(b, i, cand[i])) > classes) classes = ncand[i];
    }
    for (int all = 0; all < 2; all++)
        for (int k = 0; k < N_WORST; k++)
            for (int j = 0; j < classes; j++, n++) {
                memset(&c[n], 0, sizeof c[n]);
                sample_worst(&c[n], k);
                for (int i = all ? 0 : M_COUNT; i < M_COUNT + b->nsrc; i++)
                    if (ncand[i]) c[n].v[i] = cand[i][j < ncand[i] ? j : ncand[i] - 1];
            }
    free(cand);
    return n;
}

static size_t stats_bytes(const struct bundle *b) {
    size_t s = 0;
    for (int i = 0; i < b->nreg; i++) if (b->reg[i].kind == R_STATS) s += b->reg[i].scan_len;
    return s;
}

/* The time whose clock and date texts encode largest with metrics m (already
 * rendered in b), by bytes, not ink: every minute of m's day, then every day of
 * the year from there, then the same day in each of the next 100 years, each
 * keeping the best so far. Only the bands those widgets touch are re-encoded.
 * Sets m->now; returns the stats bytes there, or 0 on a render error. */
static size_t sweep_time(struct bundle *b, struct metrics *m) {
    int timed = 0;
    for (int i = 0; i < b->nwid; i++) timed |= b->wid[i].type == W_TEXT && (b->wid[i].metric == M_CLOCK || b->wid[i].metric == M_DATE);
    size_t best = stats_bytes(b);
    if (!timed) return best;
    struct tm tm; localtime_r(&m->now, &tm);
    time_t t0 = m->now - (tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec), best_t = m->now;
    for (int pass = 0; pass < 3; pass++) {
        int n = pass == 0 ? 1440 : pass == 1 ? 366 : 100;
        time_t base = pass == 0 ? t0 : best_t;
        for (int k = 0; k < n; k++) {
            m->now = base + (pass == 0 ? (time_t)k * 60 : pass == 1 ? (time_t)k * 86400 : (time_t)k * 31556952); /* 31556952 s: a mean Gregorian year */
            detect_changes(b, m);
            if (render_dirty(b, m)) return 0;
            size_t s = stats_bytes(b);
            if (s > best) { best = s; best_t = m->now; }
        }
    }
    m->now = best_t;
    detect_changes(b, m);
    return render_dirty(b, m) ? 0 : best;
}

/* What check sizes the stats strips at: the largest over worst_vectors(), then
 * the time swept (sweep_time) for the largest, then every vector again at that
 * time. Build time only: run and reload never call it. Returns 0 on an error. */
static size_t check_stats_over(struct bundle *b, struct metrics *c, int nc) {
    int top = 0;
    size_t stats = 0;
    if (!nc) return 0;
    for (int k = 0; k < nc; k++) {
        struct metrics m = c[k];
        if (prime(b, &m)) return 0;
        size_t s = stats_bytes(b);
        if (s > stats) { stats = s; top = k; }
    }
    struct metrics m = c[top];
    if (prime(b, &m)) return 0;
    size_t s = sweep_time(b, &m);
    if (!s) return 0;
    if (s > stats) stats = s;
    struct metrics peak = m;
    for (int k = 0; k < nc; k++) {
        struct metrics v = c[k];
        v.now = m.now;
        if (prime(b, &v)) return 0;
        if ((s = stats_bytes(b)) > stats) { stats = s; peak = v; }
    }
    /* A graph can share JPEG blocks with the clock or other widgets. Refine
     * the chosen shape at the largest measured vector, keeping only growth.
     * Bound the search independently of the history length. Check only. */
    if (b->ngr && prime(b, &peak)) return 0;
    for (int i = 0; i < b->ngr; i++) {
        struct graph *g = &b->gr[i];
        int step = (g->n + 31) / 32;
        for (int j = 0; j < g->n; j += step) {
            uint16_t best = g->hist[j];
            for (int level = 0; level <= 2; level++) {
                g->hist[j] = g_enc(level * 0.5);
                g->gen++;
                detect_changes(b, &peak);
                if (render_dirty(b, &peak)) return 0;
                s = stats_bytes(b);
                if (s > stats) { stats = s; best = g->hist[j]; }
            }
            g->hist[j] = best;
            g->gen++;
        }
    }
    return stats;
}

/* Each graph's history for check: graph by graph, the shape (graph_shape)
 * whose stats strip is largest with the others kept, under the first worst
 * vector. A graph's pixels touch only its own box, so the bytes of one graph's
 * blocks do not depend on another's history. Returns 0 on a render error. */
static int graph_worst(struct bundle *b, const struct metrics *m) {
    for (int i = 0; i < b->ngr; i++) graph_shape(&b->gr[i], 0);
    for (int i = 0; i < b->ngr; i++) {
        int best = 0;
        size_t most = 0;
        for (int sh = 0; sh < G_SHAPES; sh++) {
            struct metrics v = *m;
            graph_shape(&b->gr[i], sh);
            if (prime(b, &v)) return 0;
            if (stats_bytes(b) > most) { most = stats_bytes(b); best = sh; }
        }
        graph_shape(&b->gr[i], best);
    }
    return 1;
}

static size_t check_stats(struct bundle *b) {
    struct metrics *c = malloc(MAX_WORST * sizeof *c); /* check only: not in the player's static data */
    if (!c) return 0;
    int nc = worst_vectors(b, c);
    size_t stats = nc && graph_worst(b, &c[0]) ? check_stats_over(b, c, nc) : 0;
    free(c);
    return stats;
}

static int check(const char *dir) {
    static struct bundle b;
    if (load_bundle(dir, &b)) return 1;
    if (b.dev.pixels != PX_JPEG) { /* raw: every frame is the framebuffer, 2 bytes a pixel (checked against the budget at load) */
        char d1[24], d2[24];
        tf_say(1, "{\"worst_frame\":", tf_u64(d1, (uint64_t)b.dev.fb_w * b.dev.fb_h * 2), ",\"budget\":", tf_u64(d2, MAX_FRAME), ",\"ok\":true}\n", NULL);
        return 0;
    }
    size_t stats = check_stats(&b); /* the largest stats strip over the worst-case candidates */
    if (!stats) return 1;
    size_t worst = 0, fixed = b.hdr_len + 2 + stats;
    for (int i = 0; i < b.nreg; i++) {
        struct region *r = &b.reg[i];
        if (i + 1 < b.nreg) fixed += 2;
        if (r->kind != R_STATS) {
            uint32_t mx = 0;
            for (uint32_t k = 0; k < r->count; k++) if (r->offs[k + 1] - r->offs[k] > mx) mx = r->offs[k + 1] - r->offs[k];
            fixed += mx;
        }
    }
    worst = fixed;
    char d1[24], d2[24];
    tf_say(1, "{\"worst_frame\":", tf_u64(d1, worst), ",\"budget\":", tf_u64(d2, MAX_FRAME), ",\"ok\":", worst <= MAX_FRAME ? "true" : "false", "}\n", NULL);
    return worst <= MAX_FRAME ? 0 : 1;
}

/* ------------------------------- idle screens ------------------------------- */

/* The lock that serialises finding and claiming screens (run's open and idle
 * step, off). Waits up to 60 s, then goes on without it; -1 then. */
static int screens_lock(const char *path) {
    char def[PATH_MAX];
    if (!path) {
        const char *home = getenv("HOME");
        if (!home) return -1;
        path = join(def, sizeof def, home, "/.local/share/arc/screens.lock", NULL);
    }
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) { tf_say(2, "screens lock ", path, ": ", strerror(errno), "; going on without it\n", NULL); return -1; }
    for (int i = 0; i < 600 && !stopping; i++) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
        if (errno != EWOULDBLOCK && errno != EINTR) break;
        if (i == 0) tf_say(2, "waiting while another arc-panel finds its screen\n", NULL);
        usleep(100000);
    }
    tf_say(2, "screens lock ", path, " not taken; going on without it\n", NULL);
    close(fd);
    return -1;
}

static void screens_unlock(int fd) { if (fd >= 0) close(fd); }

/* Each port off unless a player drives it, saying what happened; skip: the
 * port this process drives. Returns how many failed. */
static int screens_off(const struct display_port *dp, char ports[][32], int n, const char *skip) {
    int failed = 0;
    for (int i = 0; i < n && !stopping; i++) {
        if (skip && !strcmp(ports[i], skip)) continue;
        int r = dp->off_port(ports[i]);
        tf_say(2, ports[i], ": ", off_why, "\n", NULL);
        failed += r < 0;
    }
    return failed;
}

static int add_port(char ports[][32], int n, const char *p) {
    if (n >= MAX_SCREENS) { tf_say(2, "too many screens; ignoring ", p, "\n", NULL); return n; }
    if (strlen(p) >= 32) { tf_say(2, "port name too long: ", p, "\n", NULL); return n; }
    join(ports[n], 32, p, NULL);
    return n + 1;
}

/* "vvvv:pppp", four hex digits each. */
static int parse_usb(const char *s, struct device *d) {
    unsigned v[2] = {0, 0};
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < 4; i++, s++) {
            int c = *s | 32, x = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (x < 0) return -1;
            v[k] = v[k] << 4 | (unsigned)x;
        }
        if (*s++ != (k ? 0 : ':')) return -1;
    }
    d->vid = (uint16_t)v[0]; d->pid = (uint16_t)v[1];
    return 0;
}

#define MAX_USB 4

/* arc-panel info: what a screen is and what it answers, read only. Per port:
 * its USB attributes from sysfs, the modem lines, anything it sends unasked
 * (1 s), then device info (0x06) alone, then the player's own sequence (the
 * clear sequence, 300 ms, 0x06). Nothing else is sent: no 0x14, no restart,
 * no write opcode. A port a player holds is left alone. 0: every port answered. */
static void say_answer(const char *what, const unsigned char *b, size_t n, long first) {
    char txt[1000], a[24], f[24];
    tf_say(2, "  ", what, ": ", tf_u64(a, n), " B", n ? " (first byte after " : "", n ? tf_u64(f, (uint64_t)first) : "", n ? " ms)" : "", "\n", NULL);
    for (size_t k = 0; k < n; k += 600) tf_say(2, "    ", shown(txt, sizeof txt, b + k, n - k < 600 ? n - k : 600), "\n", NULL);
}

static int info_port(const char *port) {
    static const char *attr[] = {"idVendor", "idProduct", "bcdDevice", "manufacturer", "product", "serial", "speed", "devpath"};
    char p[PATH_MAX], v[128], *nm = strrchr(port, '/');
    tf_say(2, port, "\n", NULL);
    nm = nm ? nm + 1 : (char *)port;
    for (unsigned k = 0; k < sizeof attr / sizeof *attr; k++) {
        if (read_small(join(p, sizeof p, "/sys/class/tty/", nm, "/device/../", attr[k], NULL), v, sizeof v) <= 0) continue;
        v[strcspn(v, "\n")] = 0;
        tf_say(2, "  ", attr[k], ": ", v, "\n", NULL);
    }
    if (read_small(join(p, sizeof p, "/sys/class/tty/", nm, "/device/bInterfaceNumber", NULL), v, sizeof v) > 0) { v[strcspn(v, "\n")] = 0; tf_say(2, "  interface: ", v, "\n", NULL); }
    int fd = claim_port(port);
    if (fd == PORT_BUSY) { tf_say(2, "  driven by a player; left alone\n", NULL); return 0; }
    if (fd < 0) { tf_say(2, "  cannot open it: ", claim_err, "\n", NULL); return 1; }
    int keep = tty, keep_fake = fake_port;
    tty = fd; fake_port = !isatty(fd); soft_io = 1; io_failed = 0;
    int m = 0;
    if (!fake_port && ioctl(tty, TIOCMGET, &m) == 0)
        tf_say(2, "  modem lines:", m & TIOCM_DTR ? " DTR" : "", m & TIOCM_RTS ? " RTS" : "", m & TIOCM_CTS ? " CTS" : "", m & TIOCM_DSR ? " DSR" : "", m & TIOCM_CAR ? " CD" : "", "\n", NULL);
    static unsigned char b[4096];
    long first;
    size_t n = read_reply(b, sizeof b, 1000, 200, &first);
    say_answer("sent unasked (1 s)", b, n, first);
    control(0x06, NULL, 0);
    n = read_reply(b, sizeof b, 3000, 300, &first);
    say_answer("device info (0x06 alone, 3 s)", b, n, first);
    size_t answered = n;
    write_all(CLEAR, sizeof CLEAR);
    n = read_reply(b, sizeof b, 300, 100, &first);
    say_answer("after the clear sequence (300 ms)", b, n, first);
    control(0x06, NULL, 0);
    n = read_reply(b, sizeof b, 3000, 300, &first);
    say_answer("device info after clear (3 s)", b, n, first);
    answered += n;
    if (io_failed) tf_say(2, "  write failed: ", strerror(io_errno), "\n", NULL);
    int bad = io_failed || !answered;
    close_tty();
    tty = keep; fake_port = keep_fake; soft_io = 0; io_failed = 0;
    return bad;
}

static int info_cmd(int argc, char **argv) {
    struct device d[MAX_USB] = {{0}};
    char ports[MAX_SCREENS][32];
    int n = 0, usb = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--usb") && i + 1 < argc) {
            if (usb == MAX_USB || parse_usb(argv[++i], &d[usb])) { tf_say(2, "--usb wants vvvv:pppp (hex), at most 4 times\n", NULL); return 2; }
            usb++;
        } else if (!strcmp(argv[i], "--screen") && i + 1 < argc) n = add_port(ports, n, argv[++i]);
        else { tf_say(2, "info: unknown argument ", argv[i], "\n", NULL); return 2; }
    }
    if (!usb && !n) { tf_say(2, "info: name screens with --usb VID:PID or --screen PORT\n", NULL); return 2; }
    for (int k = 0; k < usb; k++) n += usb_ports(&d[k], ports + n, MAX_SCREENS - n);
    int bad = 0;
    for (int i = 0; i < n && !stopping; i++) bad |= info_port(ports[i]);
    if (!n) tf_say(2, "info: no screen found\n", NULL);
    return bad || !n;
}

/* arc-panel off: the system step at boot (per port, from udev) and at shutdown
 * (every screen of a USB id). A screen a player drives is left to the player,
 * which turns it off itself when it stops. --frames WxH: screens that report
 * WxH may get live mode and black frames when 0x14 alone does not take.
 * --retry S (the boot step): a screen not turned off is tried again, the same
 * sequence, after 2, 4, 8, 15, 15... s while fewer than S s have passed, with the
 * screens lock released in between, so a player that starts meanwhile takes the
 * screen and the step ends with it driven, not failed. The 6.67" panel just after
 * it enumerates can still answer display on at +2.8 s and go off at +3.6 s (arc's
 * boot journals). Without it, one round (the shutdown step). */
static int off_cmd(int argc, char **argv) {
    struct device d[MAX_USB] = {{0}};
    char ports[MAX_SCREENS][32];
    int n = 0, usb = 0;
    long retry = 0;
    const char *lock = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--usb") && i + 1 < argc) {
            if (usb == MAX_USB || parse_usb(argv[++i], &d[usb])) { tf_say(2, "--usb wants vvvv:pppp (hex), at most 4 times\n", NULL); return 2; }
            usb++;
        } else if (!strcmp(argv[i], "--screen") && i + 1 < argc) n = add_port(ports, n, argv[++i]);
        else if (!strcmp(argv[i], "--lock") && i + 1 < argc) lock = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            const char *e = argv[++i];
            long w = parse_int(e, &e), h = *e == 'x' ? parse_int(e + 1, &e) : 0;
            if (nframe_sizes == MAX_FRAME_SIZES || *e || w < 1 || w > 65535 || h < 1 || h > 65535) { tf_say(2, "--frames wants WxH (the size the screen reports), at most 4 times\n", NULL); return 2; }
            frame_sizes[nframe_sizes][0] = (int)w; frame_sizes[nframe_sizes][1] = (int)h; nframe_sizes++;
        }
        else if (!strcmp(argv[i], "--retry") && i + 1 < argc) {
            const char *e = argv[++i];
            retry = (long)parse_int(e, &e);
            if (*e || retry < 1 || retry > 600) { tf_say(2, "--retry wants seconds, 1..600\n", NULL); return 2; }
        }
        else { tf_say(2, "off: unknown argument ", argv[i], "\n", NULL); return 2; }
    }
    if (!usb && !n) { tf_say(2, "off: name screens with --usb VID:PID or --screen PORT\n", NULL); return 2; }
    const struct display_port *dp = &display_ports[0];
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int lk = screens_lock(lock);
    for (int k = 0; k < usb; k++) n += dp->ports(&d[k], ports + n, MAX_SCREENS - n);
    if (!n) tf_say(2, "off: no screen found\n", NULL);
    for (int wait = 2;; wait = wait < 8 ? wait * 2 : 15) {
        int left = 0; /* the ports not turned off this round, kept at the front */
        clock_gettime(CLOCK_MONOTONIC, &now);
        int again = retry && since(&t0, &now) + wait < retry;
        for (int i = 0; i < n && !stopping; i++) {
            int r = dp->off_port(ports[i]);
            char w[24];
            tf_say(2, ports[i], ": ", off_why, r < 0 && again ? "; trying again in " : "", r < 0 && again ? tf_u64(w, (uint64_t)wait) : "",
                   r < 0 && again ? " s" : "", "\n", NULL);
            if (r < 0 && left++ != i) memcpy(ports[left - 1], ports[i], sizeof ports[i]);
        }
        screens_unlock(lk);
        n = left;
        if (!n || stopping || !again) break;
        for (int t = 0; t < wait * 10 && !stopping; t++) usleep(100000);
        if (stopping) break;
        lk = screens_lock(lock);
    }
    return n ? 1 : 0;
}

static int keep_on_exit; /* default: screen off when the player stops (shutdown) */

/* --optional: a bundle may be absent (a profile without a strip design). */
static int bundle_present(const char *dir) {
    char p[PATH_MAX];
    return access(join(p, sizeof p, dir, "/panel.bin", NULL), F_OK) == 0;
}

/* No bundle at dir: drive no screen and wait, asleep, for a SIGHUP that brings
 * one (0) or for a stop (1). Signals are blocked between the look and the
 * sleep, so a switch made in between is not lost. */
static int wait_for_bundle(const char *dir) {
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGHUP); sigaddset(&block, SIGTERM); sigaddset(&block, SIGINT);
    for (int said = 0;;) {
        sigprocmask(SIG_BLOCK, &block, &old);
        reload = 0;
        int have = bundle_present(dir);
        if (!have && !stopping) {
            if (!said++) tf_say(2, "no bundle at ", dir, ": no screen driven; waiting for a profile with one (SIGHUP)\n", NULL);
            while (!reload && !stopping) sigsuspend(&old);
        }
        sigprocmask(SIG_SETMASK, &old, NULL);
        if (stopping) return 1;
        if (have) return 0;
    }
}

static int run(int argc, char **argv) {
    const char *dir = NULL, *once = NULL, *fixed = NULL; /* --metrics v,v,...,epoch: fixed values for --once */
    long demo = -1; /* --graphs SEED: graphs start with a seeded history (previews, the pin) */
    const char *lock = NULL;
    char def[PATH_MAX], others[MAX_SCREENS][32], cand[MAX_SCREENS][32];
    int nothers = 0, ncand = 0, keep_others = 0, optional = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--bundle") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) ncand = add_port(cand, ncand, argv[++i]);
        else if (!strcmp(argv[i], "--once") && i + 1 < argc) once = argv[++i];
        else if (!strcmp(argv[i], "--keep-on-exit")) keep_on_exit = 1;
        else if (!strcmp(argv[i], "--keep-others")) keep_others = 1;
        else if (!strcmp(argv[i], "--optional")) optional = 1;
        else if (!strcmp(argv[i], "--other") && i + 1 < argc) nothers = add_port(others, nothers, argv[++i]);
        else if (!strcmp(argv[i], "--lock") && i + 1 < argc) lock = argv[++i];
        else if (!strcmp(argv[i], "--metrics") && i + 1 < argc) fixed = argv[++i];
        else if (!strcmp(argv[i], "--graphs") && i + 1 < argc) demo = parse_int(argv[++i], NULL);
    }
    if (!dir) {
        const char *home = getenv("HOME");
        join(def, sizeof def, home ? home : ".", "/.local/share/arc/current/panel", NULL);
        dir = def;
    }
    if (once) optional = 0;
    if (!once) sd_ready(); /* handlers are in place (main): from here a SIGHUP reloads */

    static struct bundle bundles[2];
    struct bundle *b = &bundles[0], *spare = &bundles[1];
    open_sources();
    struct metrics m = {0};
    /* With --optional, a reload onto a profile without a bundle gives the screen
     * back (the player's stop) and goes back to waiting: once round per bundle. */
    for (;;) {
        if (optional && wait_for_bundle(dir)) return 0;
        reload = 0; /* a profile switched before this load is read by it */
        if (load_bundle(dir, b)) return 1;
        if (fixed) { /* V,..(9),EPOCH[,S1,..]: a source without a value is unavailable */
            const char *e = fixed;
            for (int k = 0; k < M_COUNT; k++) m.v[k] = parse_dec(e, &e), e += *e == ',';
            m.now = (time_t)parse_int(e, &e);
            for (int i = 0; i < b->nsrc; i++) {
                if (*e == ',') m.v[M_COUNT + i] = clamp_to(parse_dec(e + 1, &e), b->src[i].lo, b->src[i].hi);
                else m.v[M_COUNT + i] = NAN;
            }
        } else { sample(&m); sample_sources(b, &m); usleep(200000); sample(&m); sample_sources(b, &m); }
        if (demo >= 0) graph_demo(b, (uint32_t)demo);
        if (prime(b, &m)) return 1;
        if (once) return write_once(b, once);

        const struct display_port *dp = &display_ports[b->dev.port];
        frame_raw = b->dev.pixels != PX_JPEG; /* a reload keeps the device, so the format too */
        int lk = screens_lock(lock);
        dp->open(&b->dev, cand, ncand);
        /* idle screens: every other screen of this USB id that no player drives (with
         * --port: the --other ports) goes off, before live mode starts on this one */
        if (!keep_others) {
            if (!ncand) nothers = dp->ports(&b->dev, others, MAX_SCREENS);
            screens_off(dp, others, nothers, driven);
        }
        screens_unlock(lk);
        dp->start(b->brightness);

        struct timespec next, last_ka, last_sample, now;
        clock_gettime(CLOCK_MONOTONIC, &next);
        last_ka = last_sample = next;
        unsigned long long frames = 0;
        struct piece pc[MAX_PIECES + 2];
        int released = 0;

        while (!stopping) {
            if (reload) {
                reload = 0;
                if (optional && !bundle_present(dir)) { released = 1; break; }
                int loaded = load_bundle(dir, spare) == 0;
                if (loaded && memcmp(&spare->dev, &b->dev, sizeof b->dev)) {
                    bundle_free(spare);
                    tf_say(2, "reload refused: the bundle is for another device (restart the player); keeping ", b->dir, "\n", NULL);
                } else if (loaded && (sample_sources(spare, &m), graph_carry(spare, b), prime(spare, &m) == 0)) {
                    struct bundle *old = b; b = spare; spare = old;
                    bundle_free(spare);
                    dp->brightness(b->brightness);
                    tf_say(2, "reloaded ", b->dir, "\n", NULL);
                } else {
                    bundle_free(spare);
                    tf_say(2, "reload refused; keeping ", b->dir, "\n", NULL);
                }
            }
            int cnt; uint32_t s;
            size_t jlen = assemble(b, pc + 1, &cnt, &s);
            if (!jlen || jlen > MAX_FRAME) { char d[24]; tf_say(2, "frame error (", tf_u64(d, jlen), " bytes)\n", NULL); return 1; }
            dp->frame(pc, cnt, jlen, s);
            frames++;
            advance(b);

            clock_gettime(CLOCK_MONOTONIC, &now);
            /* keepalive: send now if waiting one more frame could pass 1 s; gaps stay under 1 s + one iteration's overrun */
            if (since(&last_ka, &now) + 1.0 / b->fps >= 1.0) { dp->keepalive(); last_ka = now; }
            if (since(&last_sample, &now) >= 1.0) {
                last_sample = now;
                sample(&m);
                sample_sources(b, &m);
                graph_sample(b, &m);
                detect_changes(b, &m);
                if (render_dirty(b, &m)) return 1;
            }
            long step = 1000000000L / b->fps;
            next.tv_nsec += step;
            while (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
            if (now.tv_sec > next.tv_sec + 1) next = now;
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        }
        dp->off(keep_on_exit);
        close_tty(); /* give the port back (TIOCNXCL, flock), so the shutdown step can reach the screen */
        char d[24];
        if (!released) {
            tf_say(2, "stopping after ", tf_u64(d, frames), " frames", keep_on_exit ? "" : "; screen off", "\n", NULL);
            return 0;
        }
        tf_say(2, "no bundle at ", dir, ": screen released after ", tf_u64(d, frames), " frames", keep_on_exit ? "" : "; screen off", "\n", NULL);
        bundle_free(b);
    }
}

int main(int argc, char **argv) {
    /* first: SIGHUP's default action would end the player during start-up */
    struct sigaction sa = {0};
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_hup;
    sigaction(SIGHUP, &sa, NULL);
    if (argc >= 3 && !strcmp(argv[1], "check")) return check(argv[2]);
    if (argc >= 2 && !strcmp(argv[1], "run")) return run(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "off")) return off_cmd(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "info")) return info_cmd(argc, argv);
    tf_say(2, "usage: arc-panel run [--bundle DIR] [--port P]... [--once OUT.jpg [--metrics V,..,EPOCH] [--graphs SEED]]\n"
              "                     [--keep-on-exit] [--keep-others] [--other P]... [--lock FILE] [--optional]\n"
              "       arc-panel check DIR\n"
              "       arc-panel off [--usb VID:PID]... [--screen P]... [--lock FILE] [--frames WxH]... [--retry S]\n"
              "       arc-panel info [--usb VID:PID]... [--screen P]...\n", NULL);
    return 2;
}
