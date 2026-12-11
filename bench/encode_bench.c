/*
 * Stats-strip work of arc-panel without the device: N simulated seconds of
 * metrics that move the way they do on arc (cpu and net every second, ram and
 * temp now and then, the clock every minute), each followed by detect_changes
 * and render_dirty, as run() does once a second.
 *
 *   encode_bench DIR N [P] prints CPU time per simulated second, the number of
 *                          strip encodes, and an FNV-1a hash over every encoded
 *                          stats scan: equal hashes = byte-identical output.
 *                          Graphs (bundle v6) take a sample each second as in
 *                          run(), every P seconds when P is given (else the
 *                          bundle's period).
 *
 * Built against whichever arc-panel.c is on the include path (bench/local.sh
 * compiles it once per side).
 */
#include <stdio.h> /* the player links no stdio; the bench prints */
#define main arc_panel_main
#include "arc-panel.c"
#undef main

static uint64_t rng = 0x9E3779B97F4A7C15ULL;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)rng; }

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: encode_bench DIR N [GRAPH_PERIOD]\n"); return 2; }
    static struct bundle b;
    long n = atol(argv[2]);
    struct metrics m = {{20, 45, 38, 61, 0.4, 0.1, 1234.0, 0, 0}, 1796958000};
    if (load_bundle(argv[1], &b) || prime(&b, &m)) return 1;
#ifdef G_NONE /* a player with graphs */
    for (int i = 0; argc > 3 && i < b.ngr; i++) b.gr[i].period = (uint16_t)atoi(argv[3]);
#endif
    uint64_t h = 1469598103934665603ULL;
    long encodes = 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t0);
    for (long s = 0; s < n; s++) {
        m.now++;
        double c = m.v[M_CPU] + (int)(rnd() % 9) - 4;
        m.v[M_CPU] = c < 0 ? 0 : c > 100 ? 100 : c;
        if (rnd() % 10 == 0) m.v[M_RAM] += (rnd() & 1) ? 0.6 : -0.6;
        if (rnd() % 5 == 0) m.v[M_TEMP] += (int)(rnd() % 3) - 1;
        m.v[M_NET_DOWN] = (rnd() % 4 == 0) ? (rnd() % 100000) / 100.0 : (rnd() % 30) / 10.0;
        m.v[M_NET_UP] = (rnd() % 4 == 0) ? (rnd() % 20000) / 100.0 : (rnd() % 10) / 10.0;
        m.v[M_UPTIME_H] += 1 / 3600.0;
        int before[MAX_REGIONS];
#ifdef G_NONE
        graph_sample(&b, &m);
#endif
        detect_changes(&b, &m);
        for (int i = 0; i < b.nreg; i++) before[i] = b.reg[i].kind == R_STATS && b.reg[i].dirty;
        if (render_dirty(&b, &m)) return 1;
        for (int i = 0; i < b.nreg; i++) {
            if (!before[i]) continue;
            encodes++;
            const unsigned char *p = b.reg[i].scan;
            for (size_t k = 0; k < b.reg[i].scan_len; k++) h = (h ^ p[k]) * 1099511628211ULL;
        }
    }
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t1);
    double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    printf("{\"seconds\":%ld,\"encodes\":%ld,\"cpu_ms\":%.1f,\"ms_per_s\":%.3f,\"hash\":\"%016llx\"}\n",
           n, encodes, ms, ms / n, (unsigned long long)h);
    return 0;
}
