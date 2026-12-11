/*
 * arc-lights: plays a baked looping colour table on the ASUS Aura USB mainboard
 * controller (0b05:1aa6) through its hidraw node. Every effect is computed on
 * the Mac by `arctl build`; this program only reads frame i (one pread) and
 * sends the strips whose colours changed. An "off" bundle blanks the LEDs once
 * and then sleeps until a signal.
 *
 * Protocol follows OpenRGB's AuraUSBController / AuraMainboardController
 * (GPL-2.0-or-later), re-expressed:
 *   EC B0               read config table (reply byte 1 = 0x30, table at 4..63)
 *   EC 52 53 00 01      setup sent once by OpenRGB at init
 *   EC 35 ch 00 00 FF   put effect channel ch in Direct mode
 *   EC 40 cmd off n RGB*n   direct colours, <=20 LEDs per packet, cmd |= 0x80 on the last
 *
 *   arc-lights [--bundle DIR] [--hidraw PATH] [--frames N]
 * With --hidraw pointing at a regular file, packets are appended to it (test mode).
 * SIGHUP reloads the bundle (normally ~/.local/share/arc/current/lights).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAXCH 8
#define MAXLEDS 120
#define HDR 16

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
        perror("hidraw write");
        exit(1);
    }
}

struct bundle { int fd; uint16_t fps, leds; uint8_t zones, off; uint32_t frames; char dir[PATH_MAX]; };

static int load(const char *path, struct bundle *b) {
    memset(b, 0, sizeof *b);
    b->fd = -1;
    if (!realpath(path, b->dir)) { fprintf(stderr, "bundle: cannot resolve %s\n", path); return -1; }
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s/lights.bin", b->dir);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    unsigned char h[HDR];
    if (fd < 0 || pread(fd, h, HDR, 0) != HDR || memcmp(h, "ARCL", 4)) { fprintf(stderr, "bundle: bad %s\n", p); if (fd >= 0) close(fd); return -1; }
    uint16_t ver;
    memcpy(&ver, h + 4, 2); memcpy(&b->fps, h + 6, 2); b->zones = h[8]; b->off = h[9];
    memcpy(&b->leds, h + 10, 2); memcpy(&b->frames, h + 12, 4);
    off_t want = HDR + (off_t)b->frames * b->zones * b->leds * 3;
    if (ver != 1 || b->zones < 1 || b->zones > MAXCH || b->leds < 1 || b->leds > MAXLEDS ||
        (!b->off && (!b->frames || !b->fps || b->fps > 100)) || lseek(fd, 0, SEEK_END) != want) {
        fprintf(stderr, "bundle: inconsistent %s\n", p); close(fd); return -1;
    }
    b->fd = fd;
    return 0;
}

static int find_hidraw(char *out, size_t n) {
    DIR *d = opendir("/sys/class/hidraw");
    if (!d) return -1;
    struct dirent *e;
    int ok = -1;
    while ((e = readdir(d)) && ok < 0) {
        if (strncmp(e->d_name, "hidraw", 6)) continue;
        char p[PATH_MAX], buf[4096];
        snprintf(p, sizeof p, "/sys/class/hidraw/%s/device/uevent", e->d_name);
        int f = open(p, O_RDONLY | O_CLOEXEC);
        if (f < 0) continue;
        ssize_t r = read(f, buf, sizeof buf - 1);
        close(f);
        if (r <= 0) continue;
        buf[r] = 0;
        if (strstr(buf, "HID_ID=0003:00000B05:00001AA6")) { snprintf(out, n, "/dev/%s", e->d_name); ok = 0; }
    }
    closedir(d);
    return ok;
}

static int argb_headers = MAXCH, effect_base;

static void init_controller(int zones) {
    unsigned char b[65];
    if (!test_mode) {
        memset(b, 0, sizeof b); b[0] = 0xEC; b[1] = 0xB0;
        send_report(b);
        struct pollfd pfd = {dev, POLLIN, 0};
        unsigned char cfg[65] = {0};
        int pr;
        while ((pr = poll(&pfd, 1, 1000)) < 0 && errno == EINTR && !stopping) {} /* SIGHUP: keep waiting */
        if (pr <= 0 || read(dev, cfg, sizeof cfg) < 5 || cfg[1] != 0x30) {
            fprintf(stderr, "no config table reply\n"); exit(1);
        }
        argb_headers = cfg[4 + 0x02];
        effect_base = cfg[4 + 0x1B] > 0 ? 1 : 0; /* a fixed mainboard zone takes effect channel 0 */
    }
    if (argb_headers > MAXCH) argb_headers = MAXCH;
    fprintf(stderr, "%d addressable headers, bundle drives %d\n", argb_headers, zones);
    memset(b, 0, sizeof b); b[0] = 0xEC; b[1] = 0x52; b[2] = 0x53; b[4] = 0x01;
    send_report(b);
    for (int ch = 0; ch < argb_headers; ch++) {
        memset(b, 0, sizeof b); b[0] = 0xEC; b[1] = 0x35; b[2] = effect_base + ch; b[5] = 0xFF;
        send_report(b);
    }
}

static unsigned char cur[MAXCH * MAXLEDS * 3], sent[MAXCH][MAXLEDS * 3];
static int have_sent[MAXCH];

static void send_strip(int z, const unsigned char *rgb, int leds) {
    unsigned char b[65];
    for (int off = 0; off < leds; off += 20) {
        int n = leds - off < 20 ? leds - off : 20;
        memset(b, 0, sizeof b);
        b[0] = 0xEC; b[1] = 0x40;
        b[2] = z | (off + n >= leds ? 0x80 : 0);
        b[3] = off; b[4] = n;
        memcpy(b + 5, rgb + off * 3, (size_t)n * 3);
        send_report(b);
    }
}

/* Send each zone of `rgb` that differs from what the controller already holds. */
static void show(const struct bundle *bd, const unsigned char *rgb) {
    size_t zb = (size_t)bd->leds * 3;
    for (int z = 0; z < bd->zones && z < argb_headers; z++) {
        const unsigned char *c = rgb + z * zb;
        if (have_sent[z] && !memcmp(c, sent[z], zb)) continue;
        memcpy(sent[z], c, zb);
        have_sent[z] = 1;
        send_strip(z, c, bd->leds);
    }
}

int main(int argc, char **argv) {
    const char *dir = NULL, *path = NULL;
    char def[PATH_MAX], found[64];
    unsigned long long max_frames = 0; /* test mode: stop after this many frames */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--bundle") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(argv[i], "--hidraw") && i + 1 < argc) path = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) max_frames = strtoull(argv[++i], NULL, 10);
    }
    if (!dir) {
        const char *home = getenv("HOME");
        snprintf(def, sizeof def, "%s/.local/share/arc/current/lights", home ? home : ".");
        dir = def;
    }
    struct sigaction sa = {0}; /* first: SIGHUP's default action would kill the player during start-up */
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_hup;
    sigaction(SIGHUP, &sa, NULL);

    struct bundle bd, nb;
    if (load(dir, &bd)) return 1;
    if (!path) {
        if (find_hidraw(found, sizeof found)) { fprintf(stderr, "Aura controller not found\n"); return 1; }
        path = found;
    }
    struct stat st;
    test_mode = stat(path, &st) == 0 && S_ISREG(st.st_mode);
    dev = open(path, (test_mode ? O_WRONLY | O_APPEND : O_RDWR) | O_CLOEXEC);
    if (dev < 0) { perror(path); return 1; }
    if (test_mode) argb_headers = bd.zones;
    init_controller(bd.zones);

    uint32_t i = 0;
    unsigned long long frames = 0;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    while (!stopping) {
        if (reload) {
            reload = 0;
            if (load(dir, &nb) == 0) {
                if (nb.zones < bd.zones || nb.leds < bd.leds) { /* blank what the new bundle will not drive */
                    memset(cur, 0, (size_t)bd.zones * bd.leds * 3);
                    show(&bd, cur);
                }
                close(bd.fd); bd = nb; i = 0; fprintf(stderr, "reloaded %s\n", bd.dir);
            }
            else fprintf(stderr, "reload refused; keeping %s\n", bd.dir);
            clock_gettime(CLOCK_MONOTONIC, &next);
        }
        size_t fb = (size_t)bd.zones * bd.leds * 3;
        if (bd.off) {
            memset(cur, 0, fb);
            show(&bd, cur);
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
        if (pread(bd.fd, cur, fb, HDR + (off_t)i * fb) != (ssize_t)fb) { fprintf(stderr, "frame read failed\n"); return 1; }
        show(&bd, cur);
        frames++;
        i = (i + 1) % bd.frames;
        next.tv_nsec += 1000000000L / bd.fps;
        while (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > next.tv_sec + 1) next = now;
        if (max_frames) { if (frames >= max_frames) break; continue; } /* --frames: unpaced test run */
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    fprintf(stderr, "stopping after %llu frames, %llu packets\n", frames, packets);
    return 0;
}
