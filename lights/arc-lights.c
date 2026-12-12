/*
 * arc-lights: plays a baked looping colour table through a lights port: the
 * ASUS Aura USB mainboard controller (0b05:1aa6) on its hidraw node is the one
 * compiled in. Every effect is computed on
 * the build host by `arctl build`; this program only reads frame i (one pread) and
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
#include <stddef.h>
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

void send_report(const unsigned char *b) {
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
struct bundle { int fd; uint16_t leds; uint8_t zones, off; uint32_t frames, refresh; uint64_t period_ns; };

static int load(const char *path, struct bundle *b) {
    memset(b, 0, sizeof *b);
    b->fd = -1;
    int dir = open(path, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (dir < 0) { say("bundle: cannot open ", path, "\n"); return -1; }
    int fd = openat(dir, "lights.bin", O_RDONLY | O_CLOEXEC);
    close(dir);
    unsigned char h[HDR];
    if (fd < 0 || pread(fd, h, HDR, 0) != HDR || memcmp(h, "ARCL", 4)) { say("bundle: bad ", path, "\n"); if (fd >= 0) close(fd); return -1; }
    uint16_t ver, rate;
    memcpy(&ver, h + 4, 2); memcpy(&rate, h + 6, 2); b->zones = h[8]; b->off = h[9];
    memcpy(&b->leds, h + 10, 2); memcpy(&b->frames, h + 12, 4);
    if (ver != 1 && ver != 2) {
        char d[24];
        say("bundle: ", path, " has version ", num(d, ver), "; this player reads 1 and 2\n"); close(fd); return -1;
    }
    uint32_t hundredths = ver == 1 ? rate * 100u : rate;
    off_t want = HDR + (off_t)b->frames * b->zones * b->leds * 3;
    if (b->zones < 1 || b->zones > MAXCH || b->leds < 1 || b->leds > MAXLEDS ||
        (!b->off && (!b->frames || hundredths < 100 || hundredths > 10000)) || lseek(fd, 0, SEEK_END) != want) {
        say("bundle: inconsistent ", path, "\n"); close(fd); return -1;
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

/* Linux boundary for player.zig. Keep each signal check adjacent to the
 * system call that consumes it. */
_Static_assert(sizeof(struct bundle) == 24 && offsetof(struct bundle, period_ns) == 16, "player ABI");
extern int play(struct bundle *, uint8_t, uint64_t, uint64_t *);
static const char *bundle_path;

int change(struct bundle *next) {
    if (stopping) return -1;
    if (!reload) return 0;
    reload = 0;
    if (load(bundle_path, next)) {
        say("reload refused; keeping previous profile\n");
        return 2;
    }
    say("reloaded ", bundle_path, "\n");
    return 1;
}

void idle(void) {
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM); sigaddset(&block, SIGINT); sigaddset(&block, SIGHUP);
    sigprocmask(SIG_BLOCK, &block, &old);
    while (!stopping && !reload) sigsuspend(&old);
    sigprocmask(SIG_SETMASK, &old, NULL);
}

uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

void wait_until(uint64_t ns) {
    struct timespec ts = {ns / 1000000000, ns % 1000000000};
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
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
    bundle_path = dir;
    struct bundle bd;
    reload = 0;  /* a switch before this load is read by it */
    if (load(dir, &bd)) return 1;
    if (!path) {
        if (aura_find(found, sizeof found)) { say("aura-usb", ": controller not found\n"); return 1; }
        path = found;
    }
    struct stat st;
    test_mode = stat(path, &st) == 0 && S_ISREG(st.st_mode);
    dev = open(path, (test_mode ? O_WRONLY | O_APPEND : O_RDWR) | O_CLOEXEC);
    if (dev < 0) { say(path, ": ", strerror(errno), "\n"); return 1; }
    uint64_t frames = 0;
    if (play(&bd, aura_setup(bd.zones), max_frames, &frames)) { say("frame read failed\n"); return 1; }
    char d1[24], d2[24];
    say("stopping after ", num(d1, frames), " frames, ", num(d2, packets), " packets\n");
    return 0;
}
