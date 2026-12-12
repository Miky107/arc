/* HONGTAI 6.67-inch start/sleep clip uploader. Only the explicit start
 * and sleep operations write video, after identifying the panel. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

static int port;
static void fail(const char *what) { perror(what); exit(1); }
static void send_all(const unsigned char *p, size_t n) {
    while (n) {
        ssize_t r = write(port, p, n);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) fail("write");
        n -= r; p += r;
    }
}
static void frame(unsigned key, const void *data, unsigned n) {
    unsigned char b[4096 + 11] = {0x55, 0xaa, n + 7, (n + 7) >> 8, key};
    if (n) memcpy(b + 5, data, n);
    unsigned sum = 0;
    for (unsigned i = 0; i < n + 5; i++) sum += b[i];
    b[n + 5] = sum; b[n + 6] = sum >> 8;
    send_all(b, n + 7);
}
static int reply(int ms) {
    struct pollfd p = {port, POLLIN, 0};
    char b[4096];
    size_t n = 0;
    while (n < sizeof b && poll(&p, 1, ms) > 0) {
        ssize_t r = read(port, b + n, sizeof b - n);
        if (r <= 0) break;
        n += r;
        ms = 150;
    }
    const char *text = memchr(b, '{', n);
    if (text) printf("%.*s\n", (int)(b + n - text), text);
    static const char width[] = "\"width\":2400";
    return memmem(b, n, width, sizeof width - 1) != NULL;
}
int main(int argc, char **argv) {
    int info = argc == 3 && !strcmp(argv[1], "info");
    if (!info && (argc != 4 || (strcmp(argv[1], "start") && strcmp(argv[1], "sleep")))) {
        fputs("usage: arc-boot info PORT | arc-boot start|sleep PORT FILE\n", stderr);
        return 2;
    }
    port = open(argv[2], O_RDWR | O_NOCTTY);
    if (port < 0 || flock(port, LOCK_EX | LOCK_NB)) fail("claim panel");
    struct termios t;
    if (tcgetattr(port, &t)) fail("tty");
    cfmakeraw(&t);
    if (tcsetattr(port, TCSANOW, &t)) fail("raw mode");
    send_all((unsigned char[]){255,217,255,217,0,0,0,0}, 8);
    usleep(300000); reply(200);
    frame(6, NULL, 0);
    if (!reply(3000)) { fputs("no 2400-wide panel reply\n", stderr); return 1; }
    if (info) return 0;
    FILE *f = fopen(argv[3], "rb");
    struct stat st;
    if (!f || fstat(fileno(f), &st)) fail("clip");
    if (st.st_size <= 0 || st.st_size > 65535 * 4096) { fputs("invalid clip size\n", stderr); return 1; }
    uint32_t left = st.st_size; /* Linux x86_64, little endian */
    frame(!strcmp(argv[1], "start") ? 0x12 : 0x13, &left, sizeof left);
    reply(2000);
    for (uint16_t seq = 1; left; seq++) {
        uint16_t n = left < 4096 ? left : 4096;
        unsigned char chunk[4100] = {seq, seq >> 8, n, n >> 8};
        if (fread(chunk + 4, 1, n, f) != n) fail("read clip");
        frame(10, chunk, n + 4);
        if (tcdrain(port)) fail("drain");
        reply(50); left -= n;
    }
    reply(3000);
    frame(6, NULL, 0);
    return !reply(3000);
}
