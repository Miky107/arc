/*
 * arc-lights: plays a baked looping colour table through a lights port: the
 * ASUS Aura USB mainboard controller (0b05:1aa6) on its hidraw node is the one
 * compiled in (lights_ports[]). Every effect is computed on
 * the Mac by `arctl build`; this program only reads frame i (one pread) and
 * sends the 20-LED windows whose colours changed, plus each changed strip's
 * last window, which carries the apply flag. Every REFRESH_NS it sends every
 * window once, so a controller that lost its colours gets them back. An "off"
 * bundle blanks the LEDs once and then sleeps until a signal.
 *
 * Protocol follows OpenRGB's AuraUSBController / AuraMainboardController
 * (GPL-2.0-or-later), re-expressed:
 *   EC B0               read config table (reply byte 1 = 0x30, table at 4..63)
 *   EC 52 53 00 01      setup sent once by OpenRGB at init
 *   EC 35 ch 00 00 FF   put effect channel ch in Direct mode
 *   EC 40 cmd off n RGB*n   direct colours, <=20 LEDs per packet, cmd |= 0x80 on the
 *                       strip's last window (offset + n = LEDs: the only place OpenRGB applies)
 *
 *   arc-lights [--bundle DIR] [--hidraw PATH] [--frames N]
 * With --hidraw pointing at a regular file, packets are appended to it (test mode).
 * SIGHUP reloads the bundle (normally ~/.local/share/arc/current/lights).
 *
 * The player links no stdio: messages are joined strings written with
 * write(2) (arctl bin fails the build if printf or FILE code comes back).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../panel/sdnotify.h"

#define MAXCH 8
#define MAXLEDS 120
#define HDR 16
#define REFRESH_NS 5000000000ULL /* every window resent at least this often */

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

/* The strings up to NULL, to stderr in one write. */
#define say(...) say_(2, __VA_ARGS__, NULL)
static void say_(int fd, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fd);
    size_t k = 0;
    for (const char *s; (s = va_arg(ap, const char *));)
        while (*s && k < 1024) buf[k++] = *s++;
    va_end(ap);
    if (write(fd, buf, k) < 0) { /* nothing to do about a closed stderr */ }
}

/* Decimal digits of x into the end of buf[24]. */
static char *num(char *buf, unsigned long long x) {
    char *p = buf + 23;
    *p = 0;
    do *--p = (char)('0' + x % 10); while (x /= 10);
    return p;
}

static volatile sig_atomic_t stopping, reload;
static void on_term(int s) { (void)s; stopping = 1; }
static void on_hup(int s) { (void)s; reload = 1; }

static int dev = -1, test_mode;
static unsigned long long packets;

static void send_report(const unsigned char *b) {
    for (;;) {
        ssize_t w = write(dev, b, 65);
        if (w == 65) { packets++; return; }
        if (w < 0 && errno == EINTR) continue;
        say("hidraw write: ", strerror(errno), "\n");
        exit(1);
    }
}

/* lights.bin: "ARCL", u16 version, u16 rate, u8 zones, u8 off, u16 leds, u32 frames, then the
 * table. Version 1: rate is whole frames per second (1..100); version 2: hundredths of a frame
 * per second (100..10000, so 12.5 fps is 1250). The builder writes version 1 when fps is whole. */
struct bundle { int fd; uint16_t leds; uint8_t zones, off; uint32_t frames, refresh; uint64_t period_ns; char dir[PATH_MAX]; };

static int load(const char *path, struct bundle *b) {
    memset(b, 0, sizeof *b);
    b->fd = -1;
    if (!realpath(path, b->dir)) { say("bundle: cannot resolve ", path, "\n"); return -1; }
    char p[PATH_MAX];
    join(p, sizeof p, b->dir, "/lights.bin", NULL);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    unsigned char h[HDR];
    if (fd < 0 || pread(fd, h, HDR, 0) != HDR || memcmp(h, "ARCL", 4)) { say("bundle: bad ", p, "\n"); if (fd >= 0) close(fd); return -1; }
    uint16_t ver, rate;
    memcpy(&ver, h + 4, 2); memcpy(&rate, h + 6, 2); b->zones = h[8]; b->off = h[9];
    memcpy(&b->leds, h + 10, 2); memcpy(&b->frames, h + 12, 4);
    if (ver != 1 && ver != 2) {
        char d[24];
        say("bundle: ", p, " has version ", num(d, ver), "; this player reads 1 and 2\n"); close(fd); return -1;
    }
    uint32_t hundredths = ver == 1 ? rate * 100u : rate;
    off_t want = HDR + (off_t)b->frames * b->zones * b->leds * 3;
    if (b->zones < 1 || b->zones > MAXCH || b->leds < 1 || b->leds > MAXLEDS ||
        (!b->off && (!b->frames || hundredths < 100 || hundredths > 10000)) || lseek(fd, 0, SEEK_END) != want) {
        say("bundle: inconsistent ", p, "\n"); close(fd); return -1;
    }
    if (!b->off) {
        b->period_ns = 100000000000ULL / hundredths; /* version 1: exactly 1e9 / fps, as before */
        b->refresh = (uint32_t)((REFRESH_NS + b->period_ns - 1) / b->period_ns);
    }
    b->fd = fd;
    return 0;
}

/* ---------------------------------------------------- port: ASUS Aura (USB HID) */

static int aura_find(char *out, size_t n) {
    DIR *d = opendir("/sys/class/hidraw");
    if (!d) return -1;
    struct dirent *e;
    int ok = -1;
    while ((e = readdir(d)) && ok < 0) {
        if (strncmp(e->d_name, "hidraw", 6)) continue;
        char p[PATH_MAX], buf[4096];
        join(p, sizeof p, "/sys/class/hidraw/", e->d_name, "/device/uevent", NULL);
        int f = open(p, O_RDONLY | O_CLOEXEC);
        if (f < 0) continue;
        ssize_t r = read(f, buf, sizeof buf - 1);
        close(f);
        if (r <= 0) continue;
        buf[r] = 0;
        if (strstr(buf, "HID_ID=0003:00000B05:00001AA6")) { join(out, n, "/dev/", e->d_name, NULL); ok = 0; }
    }
    closedir(d);
    return ok;
}

static int argb_headers = MAXCH, effect_base;

/* Returns the addressable headers the controller has. */
static int aura_setup(int zones) {
    unsigned char b[65];
    if (test_mode) argb_headers = zones; /* a regular file: no config table to read */
    else {
        memset(b, 0, sizeof b); b[0] = 0xEC; b[1] = 0xB0;
        send_report(b);
        struct pollfd pfd = {dev, POLLIN, 0};
        unsigned char cfg[65] = {0};
        int pr;
        while ((pr = poll(&pfd, 1, 1000)) < 0 && errno == EINTR && !stopping) {} /* SIGHUP: keep waiting */
        if (pr <= 0 || read(dev, cfg, sizeof cfg) < 5 || cfg[1] != 0x30) {
            say("no config table reply\n"); exit(1);
        }
        argb_headers = cfg[4 + 0x02];
        effect_base = cfg[4 + 0x1B] > 0 ? 1 : 0; /* a fixed mainboard zone takes effect channel 0 */
    }
    if (argb_headers > MAXCH) argb_headers = MAXCH;
    char d1[24], d2[24];
    say(num(d1, argb_headers), " addressable headers, bundle drives ", num(d2, zones), "\n");
    memset(b, 0, sizeof b); b[0] = 0xEC; b[1] = 0x52; b[2] = 0x53; b[4] = 0x01;
    send_report(b);
    for (int ch = 0; ch < argb_headers; ch++) {
        memset(b, 0, sizeof b); b[0] = 0xEC; b[1] = 0x35; b[2] = effect_base + ch; b[5] = 0xFF;
        send_report(b);
    }
    return argb_headers;
}

/* Zone z (leds LEDs) to `rgb`: direct-colour packets of at most 20 LEDs. With `was` (what the
 * controller holds), a window equal to it is skipped, except the last: it carries the apply
 * flag (0x80) that makes the controller show the strip, and OpenRGB only ever applies on a
 * strip's last window. Without `was`, every window. */
static void aura_update(int z, int leds, const unsigned char *rgb, const unsigned char *was) {
    unsigned char b[65];
    for (int off = 0; off < leds; off += 20) {
        int k = leds - off < 20 ? leds - off : 20, last = off + k >= leds;
        if (was && !last && !memcmp(rgb + off * 3, was + off * 3, (size_t)k * 3)) continue;
        memset(b, 0, sizeof b);
        b[0] = 0xEC; b[1] = 0x40;
        b[2] = z | (last ? 0x80 : 0);
        b[3] = off; b[4] = k;
        memcpy(b + 5, rgb + off * 3, (size_t)k * 3);
        send_report(b);
    }
}

/* Aura has no off command: every window of the zone dark. */
static void aura_blank(int z, int leds) {
    static const unsigned char dark[MAXLEDS * 3];
    aura_update(z, leds, dark, NULL);
}

/* ------------------------------------------------------------------- ports */

/* A lights port drives one kind of controller. Compiled in: the player stays
 * one static binary. */
struct lights_port {
    const char *name;
    int (*find)(char *out, size_t n);   /* the device node, found by identity */
    int (*setup)(int zones);            /* controller setup; returns the zones it can drive */
    void (*update)(int z, int leds, const unsigned char *rgb, const unsigned char *was); /* zone z to rgb; was: what it holds, or NULL */
    void (*blank)(int z, int leds);     /* zone z dark */
};
static const struct lights_port lights_ports[] = {
    {"aura-usb", aura_find, aura_setup, aura_update, aura_blank},
};
static const struct lights_port *lp = &lights_ports[0];
static int port_zones = MAXCH;

static unsigned char cur[MAXCH * MAXLEDS * 3], sent[MAXCH][MAXLEDS * 3];
static int have_sent[MAXCH];

/* Send each zone of `rgb` that differs from what the controller already holds; the port
 * skips the parts of it that are unchanged. */
static void show(const struct bundle *bd, const unsigned char *rgb) {
    size_t zb = (size_t)bd->leds * 3;
    for (int z = 0; z < bd->zones && z < port_zones; z++) {
        const unsigned char *c = rgb + z * zb;
        if (have_sent[z] && !memcmp(c, sent[z], zb)) continue;
        lp->update(z, bd->leds, c, have_sent[z] ? sent[z] : NULL);
        memcpy(sent[z], c, zb);
        have_sent[z] = 1;
    }
}

/* Every zone dark that is not known to be dark already. */
static void blank(const struct bundle *bd) {
    size_t zb = (size_t)bd->leds * 3;
    static const unsigned char dark[MAXLEDS * 3];
    for (int z = 0; z < bd->zones && z < port_zones; z++) {
        if (have_sent[z] && !memcmp(dark, sent[z], zb)) continue;
        memset(sent[z], 0, zb);
        have_sent[z] = 1;
        lp->blank(z, bd->leds);
    }
}

int main(int argc, char **argv) {
    struct sigaction sa = {0}; /* first: SIGHUP's default action would kill the player during start-up */
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_hup;
    sigaction(SIGHUP, &sa, NULL);
    sd_ready();  /* the unit is Type=notify: arctl signals it only from here on */
    const char *dir = NULL, *path = NULL;
    char def[PATH_MAX], found[64];
    unsigned long long max_frames = 0; /* test mode: stop after this many frames */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--bundle") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(argv[i], "--hidraw") && i + 1 < argc) path = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) for (const char *q = argv[++i]; *q >= '0' && *q <= '9'; q++) max_frames = max_frames * 10 + (*q - '0');
    }
    if (!dir) {
        const char *home = getenv("HOME");
        join(def, sizeof def, home ? home : ".", "/.local/share/arc/current/lights", NULL);
        dir = def;
    }
    struct bundle bd, nb;
    reload = 0;  /* a switch before this load is read by it */
    if (load(dir, &bd)) return 1;
    if (!path) {
        if (lp->find(found, sizeof found)) { say(lp->name, ": controller not found\n"); return 1; }
        path = found;
    }
    struct stat st;
    test_mode = stat(path, &st) == 0 && S_ISREG(st.st_mode);
    dev = open(path, (test_mode ? O_WRONLY | O_APPEND : O_RDWR) | O_CLOEXEC);
    if (dev < 0) { say(path, ": ", strerror(errno), "\n"); return 1; }
    port_zones = lp->setup(bd.zones);

    uint32_t i = 0;
    unsigned long long frames = 0;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    while (!stopping) {
        if (reload) {
            reload = 0;
            if (load(dir, &nb) == 0) {
                if (nb.zones < bd.zones || nb.leds < bd.leds) blank(&bd); /* what the new bundle will not drive */
                close(bd.fd); bd = nb; i = 0; say("reloaded ", bd.dir, "\n");
            }
            else say("reload refused; keeping ", bd.dir, "\n");
            clock_gettime(CLOCK_MONOTONIC, &next);
        }
        size_t fb = (size_t)bd.zones * bd.leds * 3;
        if (bd.off) {
            blank(&bd);
            /* idle: no timer, no wakeups. Block the signals while checking the flags so
             * one landing between the check and the sleep stays pending for sigsuspend. */
            sigset_t block, old;
            sigemptyset(&block);
            sigaddset(&block, SIGTERM); sigaddset(&block, SIGINT); sigaddset(&block, SIGHUP);
            sigprocmask(SIG_BLOCK, &block, &old);
            while (!stopping && !reload) sigsuspend(&old);
            sigprocmask(SIG_SETMASK, &old, NULL);
            continue;
        }
        if (pread(bd.fd, cur, fb, HDR + (off_t)i * fb) != (ssize_t)fb) { say("frame read failed\n"); return 1; }
        if (frames % bd.refresh == 0) memset(have_sent, 0, sizeof have_sent); /* every window again */
        show(&bd, cur);
        frames++;
        i = (i + 1) % bd.frames;
        next.tv_nsec += (long)bd.period_ns;
        while (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > next.tv_sec + 1) next = now;
        if (max_frames) { if (frames >= max_frames) break; continue; } /* --frames: unpaced test run */
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    char d1[24], d2[24];
    say("stopping after ", num(d1, frames), " frames, ", num(d2, packets), " packets\n");
    return 0;
}
