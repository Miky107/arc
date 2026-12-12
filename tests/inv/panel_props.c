/*
 * Property checks on arc-panel's own functions (the file is included, not copied).
 *
 *   panel_props jpeg DIR            jpegenc.h gives libjpeg's bytes: headers, random images, rendered stats
 *   panel_props splice              JPEG splice over region layouts (RST numbering, tables, decode)
 *   panel_props anim DIR            every sampled animation frame of a bundle splices and decodes
 *   panel_props text DIR            every string each text widget can print: glyphs and bounds
 *   panel_props size DIR            worst frame over adversarial metrics and a noise envelope
 *   panel_props sample              live sampler stays in the widget domain
 *   panel_props envelope            control frames: length and 16-bit checksum
 *   panel_props frame DIR OUT       deterministic frame (fixed metrics, time and graph history) for the pin
 *   panel_props fuzz DIR N SEED     malformed bundles are refused without memory errors (build with ASan)
 *   panel_props graph DIR DIR2 [LABEL]  graph samples, ring, period, carry-over, scale, bounds, band independence
 *   panel_props marks DIR           bars drawn as marks: bounds, band independence, eaten and kept, incremental = full
 *   panel_props rise DIR            bars that fill upwards and texts that travel with their value: contract, bands, incremental = full
 *   panel_props orbit DIR           ring heads, following texts, turned fonts: bounds, band independence, incremental = full
 *
 * Output: one line per property, "PASS name detail" or "FAIL name counterexample".
 */
#define ARC_BAKE_NO_MAIN
#include "../../panel/arc-bake.c" /* the player and libjpeg's encoder, the reference */
#include <setjmp.h>
/* The synthetic encoder and splice tests use the 6.67-inch panel's framebuffer;
 * the tests on a built bundle take its device geometry. */
#define FB_W 1080
#define LAND_H 1080

static int failures;
static const char *prop_suffix = ""; /* `pp size DIR LABEL`: names of a second fixture's run end in -LABEL */
#define PROP(name, ok, ...) do { int ok_ = (ok); printf("%s %s%s ", ok_ ? "PASS" : "FAIL", name, prop_suffix); \
    printf(__VA_ARGS__); printf("\n"); fflush(stdout); if (!ok_) failures++; } while (0)

static uint64_t rng = 88172645463325252ULL;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)rng; }

/* ------------------------------------------------------------- decoding */

struct derr { struct jpeg_error_mgr pub; jmp_buf jb; int warnings; };
static void d_exit(j_common_ptr c) { longjmp(((struct derr *)c->err)->jb, 1); }
static void d_emit(j_common_ptr c, int lvl) { if (lvl < 0) ((struct derr *)c->err)->warnings++; }

/* Decode without fancy upsampling (no dependency across MCU rows). Returns warnings, -1 on error. */
static int decode(const unsigned char *buf, size_t n, unsigned char **out, unsigned *w, unsigned *h) {
    static struct jpeg_decompress_struct d;
    static struct derr e;
    d.err = jpeg_std_error(&e.pub);
    e.pub.error_exit = d_exit; e.pub.emit_message = d_emit; e.warnings = 0;
    *out = NULL;
    jpeg_create_decompress(&d);
    if (setjmp(e.jb)) { jpeg_destroy_decompress(&d); free(*out); *out = NULL; return -1; }
    jpeg_mem_src(&d, buf, n);
    jpeg_read_header(&d, TRUE);
    d.out_color_space = JCS_RGB; d.do_fancy_upsampling = FALSE; d.dct_method = JDCT_ISLOW;
    jpeg_start_decompress(&d);
    *w = d.output_width; *h = d.output_height;
    *out = malloc((size_t)*w * *h * 3);
    while (d.output_scanline < d.output_height) {
        JSAMPROW r = *out + (size_t)d.output_scanline * *w * 3;
        jpeg_read_scanlines(&d, &r, 1);
    }
    jpeg_finish_decompress(&d);
    jpeg_destroy_decompress(&d);
    return e.warnings;
}

/* The k-th restart marker of the entropy data must be RST(k mod 8). Returns -1 or the count. */
static long rst_sequence(const unsigned char *s, size_t n) {
    long k = 0;
    for (size_t i = 0; i + 1 < n; i++) {
        if (s[i] != 0xFF) continue;
        unsigned char m = s[i + 1];
        if (m == 0x00) { i++; continue; }
        if (m == 0xD9) break;
        if (m < 0xD0 || m > 0xD7 || m != 0xD0 + (k & 7)) return -1;
        k++; i++;
    }
    return k;
}

/* The bytes a frame's pieces send: memory as is, file ranges read back. */
static unsigned char *flatten(const struct piece *pc, int cnt, size_t *n) {
    size_t t = 0;
    for (int i = 0; i < cnt; i++) t += pc[i].len;
    unsigned char *o = malloc(t ? t : 1), *p = o;
    for (int i = 0; i < cnt; i++) {
        if (pc[i].p) memcpy(p, pc[i].p, pc[i].len);
        else if (pread(pc[i].fd, p, pc[i].len, pc[i].off) != (ssize_t)pc[i].len) die("flatten");
        p += pc[i].len;
    }
    *n = t;
    return o;
}

/* The width of the test images and of encode_fb(): the framebuffer's, except in jpeg-scan. */
static unsigned tw = FB_W;

/* Encode `rows` framebuffer rows (tw RGB pixels each) as one JPEG. Returns bytes or 0 on overflow. */
static size_t encode_fb(const unsigned char *fb, int rows, unsigned char *out, size_t cap) {
    enc_dest.buf = out; enc_dest.cap = cap;
    lenc.image_width = tw;
    lenc.image_height = rows;
    jpeg_start_compress(&lenc, TRUE);
    while (lenc.next_scanline < (unsigned)rows) {
        JSAMPROW r = (JSAMPROW)(fb + (size_t)lenc.next_scanline * tw * 3);
        jpeg_write_scanlines(&lenc, &r, 1);
    }
    jpeg_finish_compress(&lenc);
    return enc_dest.len;
}

/* ------------------------------------------------------------------ jpeg */

static void fixed_metrics(struct metrics *m) {
    double v[M_COUNT] = {37.4, 54.2, 61.0, 48.3, 12.3, 4.5, 123.4, 0, 0};
    memcpy(m->v, v, sizeof v);
    m->now = 1796958000; /* 2026-12-10 06:00 UTC */
}


/* Test images for the encoder, rows of tw RGB pixels. */
static void image(unsigned char *fb, int rows, int kind) {
    size_t n = (size_t)rows * tw * 3;
    unsigned char c0[3] = {rnd(), rnd(), rnd()};
    for (size_t i = 0; i < n; i++) {
        size_t px = i / 3, x = px % tw, y = px / tw;
        int ch = i % 3, v;
        switch (kind) {
        case 0: v = rnd() & 255; break;                                   /* noise */
        case 1: v = (rnd() & 1) * 255; break;                             /* extremes: largest coefficients */
        case 2: v = ((x ^ y) & 1) * 255; break;                           /* checkerboard: highest frequency */
        case 3: v = c0[ch]; break;                                        /* flat */
        case 4: v = c0[ch] / 8 + (rnd() % 3); break;                      /* dark, nearly flat, like a background */
        case 5: v = (int)((x * 255 / tw + y * 3 + ch * 40) & 255); break; /* gradient */
        default: v = x >= tw - 9 ? (int)(rnd() & 255) : (int)(y * 7 + x / 16) & 255; /* busy right edge (padding) */
        }
        fb[i] = (unsigned char)v;
    }
    if (kind == 7) /* anti-aliased ink blobs on a dark field */
        for (int k = 0; k < 40; k++) {
            int cx = rnd() % tw, cy = rnd() % rows, r = 2 + rnd() % 20;
            for (int y = cy - r; y <= cy + r; y++)
                for (int x = cx - r; x <= cx + r; x++) {
                    if (x < 0 || y < 0 || x >= tw || y >= rows) continue;
                    int d = (x - cx) * (x - cx) + (y - cy) * (y - cy), a = d >= r * r ? 0 : 255 - 255 * d / (r * r);
                    unsigned char *p = fb + ((size_t)y * tw + x) * 3;
                    for (int c = 0; c < 3; c++) p[c] = p[c] + ((c0[c] - p[c]) * a + 127) / 255;
                }
        }
}

/* jpegenc's scan for `rows` rows of tw pixels: bands with RST(k mod 8) between
 * them, as render_region writes; a last band of fewer than 16 rows if rows asks. */
static size_t je_scan(const unsigned char *fb, int rows, unsigned char *out, size_t cap) {
    size_t len = 0;
    int nb = (rows + 15) / 16;
    for (int k = 0; k < nb; k++) {
        int n_rows = rows - 16 * k < 16 ? rows - 16 * k : 16;
        size_t n = je_band(&enc, fb + (size_t)k * 16 * tw * 3, tw, n_rows, out + len, cap - len);
        if (!n) return 0;
        len += n;
        if (k + 1 < nb) { out[len++] = 0xFF; out[len++] = 0xD0 + (k & 7); }
    }
    return len;
}

static int cmd_jpeg(const char *dir) {
    unsigned char *ref = malloc(4 * MAX_FRAME), *mine = malloc(4 * MAX_FRAME + JE_SLACK), *fb = malloc((size_t)400 * JE_W_MAX * 3);
    int bad = 0; char first[200] = "";
    /* headers: every quality, as the player compares them with the strips' */
    for (int q = 1; q <= 100; q++) {
        size_t hl, sl, n;
        image(fb, 16, 3);
        encoder_setup(q); je_setup(&enc, q);
        n = encode_fb(fb, 16, ref, 4 * MAX_FRAME);
        unsigned char h[HDR_CAP];
        size_t mh = je_header(&enc, h, FB_W, 16);
        if (!n || split_jpeg(ref, n, &hl, &sl) || hl != mh || memcmp(ref, h, hl)) {
            if (!bad++) snprintf(first, sizeof first, "header at quality %d (%zu vs %zu B)", q, mh, hl);
        }
    }
    PROP("jpeg-header", bad == 0, "quality 1..100: je_header() equals libjpeg's header byte for byte%s%s", bad ? "; first: " : "", first);
    /* scans: 8 kinds of image x 11 qualities x 3 sizes, random content each time */
    static const int qs[] = {1, 5, 10, 25, 50, 75, 85, 90, 95, 99, 100};
    long cases = 0, bytes = 0; bad = 0;
    for (int kind = 0; kind < 8; kind++)
        for (unsigned qi = 0; qi < sizeof qs / sizeof *qs; qi++)
            for (int t = 0; t < 3; t++) {
                int rows = 16 * (1 + (int)(rnd() % (t == 2 ? 25 : 4)));
                image(fb, rows, kind);
                encoder_setup(qs[qi]); je_setup(&enc, qs[qi]);
                size_t n = encode_fb(fb, rows, ref, 4 * MAX_FRAME), hl, sl;
                size_t m = je_scan(fb, rows, mine, 4 * MAX_FRAME);
                cases++;
                if (!n || split_jpeg(ref, n, &hl, &sl) || m != sl || memcmp(ref + hl, mine, sl)) {
                    size_t at = 0;
                    while (n && at < sl && at < m && ref[hl + at] == mine[at]) at++;
                    if (!bad++) snprintf(first, sizeof first, "kind %d quality %d rows %d: %zu vs %zu B, first difference at byte %zu", kind, qs[qi], rows, m, sl, at);
                } else bytes += sl;
            }
    PROP("jpeg-scan", bad == 0, "%ld random images (noise, 0/255 extremes, checkerboard, flat, near-flat dark, gradient, busy right edge, ink blobs; quality 1..100; 16..400 rows): jpegenc's entropy-coded scan equals libjpeg's (%ld B compared)%s%s",
         cases, bytes, bad ? "; first: " : "", first);
    /* any size: widths 1..JE_W_MAX (partial last MCU, dummy blocks at the right)
     * and heights 1..400 (a last band of 1..15 rows, dummy blocks at the bottom);
     * header (SOF size, DRI) and scan against libjpeg's whole file */
    cases = 0; bytes = 0; bad = 0;
    static const unsigned widths[] = {1, 2, 7, 8, 9, 15, 16, 17, 24, 142, 428, 1080, 2400};
    for (int kind = 0; kind < 8; kind++)
        for (unsigned qi = 0; qi < sizeof qs / sizeof *qs; qi++)
            for (int t = 0; t < 4; t++) {
                tw = t < 2 ? widths[rnd() % (sizeof widths / sizeof *widths)] : 1 + rnd() % JE_W_MAX;
                int rows = t == 0 ? 1 + (int)(rnd() % 16) : 1 + (int)(rnd() % (tw > 500 ? 200000 / tw : 400)); /* noise at quality 100 fits the buffer */
                image(fb, rows, kind);
                encoder_setup(qs[qi]); je_setup(&enc, qs[qi]);
                size_t n = encode_fb(fb, rows, ref, 4 * MAX_FRAME), hl, sl;
                unsigned char h[HDR_CAP];
                size_t mh = je_header(&enc, h, tw, (unsigned)rows);
                size_t m = je_scan(fb, rows, mine, 4 * MAX_FRAME);
                cases++;
                if (!n || split_jpeg(ref, n, &hl, &sl) || mh != hl || memcmp(ref, h, hl) || m != sl || memcmp(ref + hl, mine, sl)) {
                    size_t at = 0;
                    while (n && at < sl && at < m && ref[hl + at] == mine[at]) at++;
                    if (!bad++) snprintf(first, sizeof first, "kind %d quality %d %ux%d: header %zu vs %zu B, scan %zu vs %zu B, first difference at byte %zu", kind, qs[qi], tw, rows, mh, hl, m, sl, at);
                } else bytes += hl + sl;
            }
    tw = FB_W;
    PROP("jpeg-any-size", bad == 0, "%ld random images (the 8 kinds; quality 1..100; width 1..%d, height 1..400, so partial last MCUs and last bands of 1..15 rows): jpegenc's header and scan equal libjpeg's (%ld B compared)%s%s",
         cases, JE_W_MAX, bytes, bad ? "; first: " : "", first);
    /* rendered stats: the player's own strips against libjpeg on the same drawn pixels */
    for (int gap = 0; gap < 2; gap++) {
    static struct bundle b;
    bundle_free(&b);
    splice_gap = gap ? 8192 : 0; /* 0: every growing band takes the move-to-the-end path */
    unsigned long moves0 = splice_moves;
    struct metrics m; fixed_metrics(&m);
    if (load_bundle(dir, &b) || prime(&b, &m)) { PROP("jpeg-stats", 0, "bundle did not load"); return 0; }
    long renders = 0, bands_total = 0; bad = 0;
    unsigned long enc0 = bands_encoded;
    for (int k = 0; k < 300; k++) {
        /* every 3rd step moves every metric; the others one or two, so most bands keep their cached bytes */
        int all = k % 3 == 0, pick = rnd() % 8, pick2 = rnd() % 8;
#define MOVE(i, expr) do { if (all || pick == (i) || pick2 == (i)) m.v[i] = (expr); } while (0)
        MOVE(M_CPU, rnd() % 101); MOVE(M_RAM, (rnd() % 1001) / 10.0); MOVE(M_DISK, rnd() % 101);
        MOVE(M_TEMP, k % 7 == 0 ? NAN : -50 + (int)(rnd() % 2001) / 10.0);
        MOVE(M_NET_DOWN, (rnd() % 1000001) / 10.0); MOVE(M_NET_UP, (rnd() % 100001) / 10.0);
        MOVE(M_UPTIME_H, rnd() % 1000000);
        if (all || pick == 7) m.now = 1796958000 + (time_t)(rnd() % 3153600000u);
#undef MOVE
        /* graphs scroll every step (a sample each); now and then a whole new history */
        graph_sample(&b, &m);
        if (k % 50 == 25) for (int gi = 0; gi < b.ngr; gi++) graph_shape(&b.gr[gi], (int)(rnd() % G_SHAPES));
        if (k % 50 == 49) graph_demo(&b, (uint32_t)k);
        for (int ri = 0; ri < b.nreg; ri++) {
            struct region *r = &b.reg[ri];
            if (r->kind != R_STATS) continue;
            if (render_region(&b, ri, &m)) { if (!bad++) snprintf(first, sizeof first, "render failed"); continue; }
            bands_total += r->rows;
            /* the same drawing, whole region into fb, then libjpeg */
            size_t row = (size_t)b.dev.fb_w * 3;
            unsigned char *canvas = malloc((size_t)r->w * row);
            for (int k = 0; k < r->rows; k++) {
                int xa, xb, rows = band_cols(&b, r, k, &xa, &xb);
                if (pread(r->fd, band, rows * row, (off_t)k * BAND * row) != (ssize_t)(rows * row)) die("bg");
                for (int i = 0; i < b.nwid; i++) {
                    const struct widget *w = &b.wid[i];
                    const struct placed *p = &placed[i];
                    if (w->region != ri || p->hi <= xa || p->lo >= xb) continue;
                    draw_widget(&b, xa, xb, w, p);
                }
                memcpy(canvas + (size_t)k * BAND * row, band, rows * row);
            }
            encoder_setup(b.quality);
            tw = b.dev.fb_w;
            size_t n = encode_fb(canvas, r->w, ref, 4 * MAX_FRAME), hl, sl;
            tw = FB_W;
            free(canvas);
            renders++;
            if (!n || split_jpeg(ref, n, &hl, &sl)) { if (!bad++) snprintf(first, sizeof first, "libjpeg failed"); continue; }
            renumber(ref + hl, sl, r->start_row);
            if (sl != r->scan_len || memcmp(ref + hl, r->scan, sl))
                if (!bad++) snprintf(first, sizeof first, "vector %d region %d: %zu vs %zu B", k, ri, r->scan_len, sl);
        }
    }
    PROP(gap ? "jpeg-stats" : "jpeg-stats-no-gap", bad == 0, "splice gap %zu B, %lu moves to the end; %ld stats renders over random metric changes (all metrics every 3rd step, else one or two; temp unavailable every 7th): the player's strip, re-encoding only the bands a change touches (%lu of %ld), equals libjpeg's encoding of the whole drawn region%s%s",
         splice_gap, splice_moves - moves0, renders, bands_encoded - enc0, bands_total, bad ? "; first: " : "", first);
    }
    free(ref); free(mine); free(fb);
    return 0;
}

/* ---------------------------------------------------------------- splice */

static void content(unsigned char *land, int lw, unsigned seed) {
    for (int y = 0; y < LAND_H; y++)
        for (int x = 0; x < lw; x++) {
            unsigned char *p = land + ((size_t)y * lw + x) * 3;
            unsigned blk = ((x >> 4) * 131 + (y >> 4) * 71 + seed * 977) & 255;
            p[0] = (unsigned char)(x * 255 / lw);
            p[1] = (unsigned char)(y * 255 / LAND_H) ^ (blk & 0x3F);
            p[2] = (unsigned char)blk;
            if (((x ^ y) & 31) == 0) p[0] ^= 0xFF;
        }
}

static struct bundle SB;

/* Build every region as an independently encoded strip, splice with assemble(), decode. */
static int splice_layout(const int *wd, int n, unsigned seed, char *why, size_t whyn) {
    struct bundle *b = &SB;
    memset(b, 0, sizeof *b);
    b->nreg = n;
    unsigned x = 0;
    unsigned char *jp = malloc(MAX_FRAME * 4), *full[MAX_REGIONS];
    size_t fulln[MAX_REGIONS];
    int ok = 1;
    encoder_setup(85);
    for (int i = 0; i < n; i++) {
        struct region *r = &b->reg[i];
        r->kind = R_STATS; r->x = x; r->w = wd[i]; r->start_row = x / 16; r->rows = wd[i] / 16; r->fd = -1;
        b->order[i] = (uint8_t)i;
        x += wd[i];
        unsigned char *land = malloc((size_t)wd[i] * LAND_H * 3);
        content(land, wd[i], seed + i);
        size_t jn = encode_strip(land, wd[i], LAND_H, 0, jp, MAX_FRAME * 4), hl, sl;
        free(land);
        if (!jn || split_jpeg(jp, jn, &hl, &sl)) { snprintf(why, whyn, "encode/split failed region %d", i); ok = 0; n = i; break; }
        if (!b->hdr_len) { memcpy(b->hdr, jp, hl); b->hdr_len = hl; }
        else if (hl != b->hdr_len || !same_tables(b->hdr, jp, hl)) { snprintf(why, whyn, "tables differ at region %d (w=%d)", i, wd[i]); ok = 0; }
        full[i] = malloc(jn); memcpy(full[i], jp, jn); fulln[i] = jn;
        r->scan = malloc(sl); memcpy(r->scan, jp + hl, sl); r->scan_len = sl;
        renumber(r->scan, sl, r->start_row);
        r->scan_sum = bsum(r->scan, sl);
    }
    free(jp);
    if (ok) {
        int s = sof_offset(b->hdr, b->hdr_len);
        b->hdr[s] = x >> 8; b->hdr[s + 1] = x & 0xFF;
        b->hdr_sum = bsum(b->hdr, b->hdr_len);
        struct piece pc[MAX_PIECES];
        int cnt; uint32_t sum;
        size_t len = assemble(b, pc, &cnt, &sum), fn;
        unsigned char *f = flatten(pc, cnt, &fn);
        long k = rst_sequence(f + b->hdr_len, fn - b->hdr_len);
        if (len != fn || bsum(f, fn) != sum) { snprintf(why, whyn, "length/sum mismatch"); ok = 0; }
        else if (k != (long)x / 16 - 1) { snprintf(why, whyn, "restart markers: got %ld, want %u in sequence", k, x / 16 - 1); ok = 0; }
        else {
            unsigned char *img; unsigned w, h;
            int warn = decode(f, fn, &img, &w, &h);
            if (warn != 0 || w != FB_W || h != x) { snprintf(why, whyn, "decode warnings=%d size %ux%u", warn, w, h); ok = 0; }
            for (int i = 0; ok && i < n; i++) {
                unsigned char *ref; unsigned rw, rh;
                if (decode(full[i], fulln[i], &ref, &rw, &rh) != 0) { snprintf(why, whyn, "reference decode %d", i); ok = 0; break; }
                if (memcmp(ref, img + (size_t)b->reg[i].x * FB_W * 3, (size_t)rh * FB_W * 3)) {
                    snprintf(why, whyn, "pixels of region %d differ from its own strip", i); ok = 0;
                }
                free(ref);
            }
            free(img);
        }
        free(f);
    }
    for (int i = 0; i < n; i++) { free(full[i]); free(b->reg[i].scan); }
    return ok;
}

/* Check the coordinate model in bands.smt2 on the player's functions. */
static void check_band_addresses(void) {
    static struct bundle b;
    struct region *r = &b.reg[0];
    int bad = 0;
    if (band_reserve(BAND * FB_MAX * 3)) die("band allocation");
    for (int rev = 0; rev < 2; rev++) {
        b.dev.rot270 = rev;
        for (int w = 1; w <= FB_MAX; w++) {
            r->w = w;
            int h = b.dev.fb_w = FB_MAX + 1 - w;
            for (int x = 0; x < w; x++) {
                int row = rev ? w - 1 - x : x, k = row / BAND;
                int xa, xb, lo, hi;
                int n = band_cols(&b, r, k, &xa, &xb);
                bands_of(&b, r, x, x + 1, &lo, &hi);
                if (lo != k || hi != k + 1 || xa > x || xb <= x || n != xb - xa) bad++;
                for (int y = 0; y < h; y += h > 1 ? h - 1 : 1) {
                    int col = rev ? y : h - 1 - y;
                    if (at(x, y) != band + 3 * ((row % BAND) * h + col)) bad++;
                }
            }
        }
    }
    PROP("band-address", !bad, "both rotations, every width and column, first and last pixel, %d errors", bad);
}

static int cmd_splice(void) {
    check_band_addresses();
    char why[160] = "";
    int layouts = 0, bad = 0;
    char first_bad[400] = "";
    /* one region of every width that can still sit in a layout, two regions at every split, then random 3..8 */
    int wd[MAX_REGIONS];
    for (int a = 16; a <= 2400; a += 16) {
        int ok;
        if (a == 2400) { wd[0] = 2400; ok = splice_layout(wd, 1, a, why, sizeof why); }
        else { wd[0] = a; wd[1] = 2400 - a; ok = splice_layout(wd, 2, a, why, sizeof why); }
        layouts++;
        if (!ok && !bad++) snprintf(first_bad, sizeof first_bad, "split at %d: %s", a, why);
    }
    for (int n = 3; n <= MAX_REGIONS; n++)
        for (int t = 0; t < 12; t++) {
            /* random composition of 150 MCU rows into n positive parts */
            int cuts[MAX_REGIONS + 1], m = 0;
            cuts[m++] = 0;
            while (m < n) {
                int c = 1 + rnd() % 149, dup = 0;
                for (int j = 0; j < m; j++) if (cuts[j] == c) dup = 1;
                if (!dup) cuts[m++] = c;
            }
            for (int i = 1; i < m; i++) for (int j = i; j > 0 && cuts[j] < cuts[j - 1]; j--) { int s = cuts[j]; cuts[j] = cuts[j - 1]; cuts[j - 1] = s; }
            cuts[m] = 150;
            for (int i = 0; i < n; i++) wd[i] = (cuts[i + 1] - cuts[i]) * 16;
            layouts++;
            if (!splice_layout(wd, n, n * 100 + t, why, sizeof why) && !bad++) {
                int o = snprintf(first_bad, sizeof first_bad, "widths");
                for (int i = 0; i < n; i++) o += snprintf(first_bad + o, sizeof first_bad - o, " %d", wd[i]);
                snprintf(first_bad + o, sizeof first_bad - o, ": %s", why);
            }
        }
    PROP("splice-rst-and-tables", bad == 0, "%d layouts (every 1- and 2-region split, 72 random 3..8-region), %d bad%s%s",
         layouts, bad, bad ? "; first: " : "", first_bad);
    return 0;
}

/* ------------------------------------------------------- bundle helpers */


static int cmd_anim(const char *dir) {
    static struct bundle b;
    struct metrics m; fixed_metrics(&m);
    if (load_bundle(dir, &b) || prime(&b, &m)) { PROP("anim-splice", 0, "bundle did not load"); return 0; }
    int anim = -1;
    for (int i = 0; i < b.nreg; i++) if (b.reg[i].kind == R_ANIM) anim = i;
    if (anim < 0) { PROP("anim-splice", 1, "no animation region"); return 0; }
    struct region *r = &b.reg[anim];
    /* every frame up to 3000, else first, second, last and random ones */
    uint32_t ni = r->count <= 3000 ? r->count : 3000, *idx = malloc(ni * sizeof *idx);
    for (uint32_t k = 0; k < ni; k++) idx[k] = r->count <= 3000 ? k : k == 0 ? 0 : k == 1 ? 1 : k == 2 ? r->count - 1 : rnd() % r->count;
    int bad = 0; char first[160] = "";
    size_t maxlen = 0;
    for (uint32_t t = 0; t < ni; t++) {
        r->cur = idx[t];
        struct piece pc[MAX_PIECES]; int cnt; uint32_t sum;
        size_t len = assemble(&b, pc, &cnt, &sum), fn;
        unsigned char *f = flatten(pc, cnt, &fn);
        unsigned char *img; unsigned w, h;
        long k = rst_sequence(f + b.hdr_len, fn - b.hdr_len);
        int warn = decode(f, fn, &img, &w, &h);
        if (len > maxlen) maxlen = len;
        if (len != fn || bsum(f, fn) != sum || k != (b.lw + 15) / 16 - 1 || warn != 0 || h != b.lw || w != b.dev.fb_w) {
            if (!bad++) snprintf(first, sizeof first, "frame %u: len %zu/%zu rst %ld warnings %d size %ux%u", idx[t], len, fn, k, warn, w, h);
        }
        free(img); free(f);
    }
    PROP("anim-splice", bad == 0, "%u of %u frames: restart markers 0..%d in sequence, %ux%u, no decoder warnings, largest %zu B%s%s",
         ni, r->count, (b.lw + 15) / 16 - 2, b.dev.fb_w, b.lw, maxlen, bad ? "; first bad: " : "", first);
    return 0;
}

/* --------------------------------------------------------- text sweep */

struct box { int x0, x1, y0, y1; long ink; uint32_t miss; };

/* Same geometry as draw_text(), without drawing, from the README's contract
 * rather than the player's lay_text: anchored at (x, y) with alignment ha; a
 * turned font's pen runs from the anchor's point on the baseline along
 * (cos, -sin), that point being v (ascent, half of ascent - descent, or 0 for
 * a, m, s) along (sin, cos), cos and sin in Q14 rounded half up. ext: the
 * x extent of every glyph's box, empty ones included (what a following text
 * is mirrored on). */
static struct box text_box_at(const struct bundle *b, const struct widget *w, const char *s, int x, int y, int ha, int *ext0, int *ext1) {
    const struct font *f = &b->fonts[w->ref];
    struct box bx = {INT_MAX, INT_MIN, INT_MAX, INT_MIN, 0, 0};
    int width = 0;
    for (const char *p = s; *p;) { const struct glyph *g = find_glyph(f, utf8_next(&p)); if (g) width += g->adv; }
    int pen = ha == A_LEFT ? 0 : ha == A_MID ? -(width / 2) : -width;
    int v = w->valign == V_ASC ? f->ascent : w->valign == V_MID ? (f->ascent - f->descent) / 2 : 0;
    double cs = f->turned ? f->cs : 16384, sn = f->turned ? f->sn : 0;
    if (ext0) { *ext0 = INT_MAX; *ext1 = INT_MIN; }
    for (const char *p = s; *p;) {
        uint32_t cp = utf8_next(&p);
        const struct glyph *g = find_glyph(f, cp);
        if (!g) { if (!bx.miss) bx.miss = cp; continue; }
        int ox = x + (int)floor((v * sn + pen * cs) / 16384 + 0.5), oy = y + (int)floor((v * cs - pen * sn) / 16384 + 0.5);
        if (ext0) {
            if (ox + g->x0 < *ext0) *ext0 = ox + g->x0;
            if (ox + g->x0 + g->w > *ext1) *ext1 = ox + g->x0 + g->w;
        }
        if (g->w && g->h) {
            int gx0 = ox + g->x0, gy0 = oy + g->y0;
            if (gx0 < bx.x0) bx.x0 = gx0;
            if (gx0 + g->w > bx.x1) bx.x1 = gx0 + g->w;
            if (gy0 < bx.y0) bx.y0 = gy0;
            if (gy0 + g->h > bx.y1) bx.y1 = gy0 + g->h;
            unsigned char a[GLYPH_W_MAX];
            const unsigned char *q = g->rle;
            for (int yy = 0; yy < g->h; yy++) {
                q = rle_row(q, g->rle + g->rle_len, g->w, a);
                for (int xx = 0; xx < g->w; xx++) bx.ink += a[xx];
            }
        }
        pen += g->adv;
    }
    return bx;
}

/* The README's move back inside: ink past the region's right (bottom) edge moves
 * the whole text back in, and then past its left (top) edge, onto that edge. */
static struct box inside(const struct bundle *b, const struct widget *w, struct box bx) {
    if (bx.x1 <= bx.x0) return bx;
    int cw = b->reg[w->region].w, dx = 0, dy = 0;
    if (bx.x1 > cw) dx = cw - bx.x1;
    if (bx.x0 + dx < 0) dx = -bx.x0;
    if (bx.y1 > b->lh) dy = b->lh - bx.y1;
    if (bx.y0 + dy < 0) dy = -bx.y0;
    bx.x0 += dx; bx.x1 += dx; bx.y0 += dy; bx.y1 += dy;
    return bx;
}

/* A text that does not follow, its anchor moved by (ox, oy), moved back inside
 * the region (in = 0: not moved back). */
static struct box text_box_off(const struct bundle *b, const struct widget *w, const char *s, int ox, int oy, int in) {
    struct box bx = text_box_at(b, w, s, w->x + ox, w->y + oy, w->halign, NULL, NULL);
    return in ? inside(b, w, bx) : bx;
}

/* A following text at the followed ring's value pct (README: at is an offset
 * from the head's centre; offset and alignment mirrored, for every text that
 * follows the ring, when any of their extents would cross the region's edge).
 * rel/mir: its boxes anchored at the offset and at the mirrored offset from
 * (0, 0), with their extents. */
struct fbox { struct box rel, mir; int e0, e1, m0, m1; };
static void follow_boxes(const struct bundle *b, const struct widget *w, const char *s, struct fbox *f) {
    f->rel = text_box_at(b, w, s, w->x, w->y, w->halign, &f->e0, &f->e1);
    f->mir = text_box_at(b, w, s, -w->x, w->y, 2 - w->halign, &f->m0, &f->m1);
}
/* Whether its own extent at the offset crosses an edge at pct. */
static int follow_crosses(const struct bundle *b, const struct widget *w, const struct fbox *f, int pct) {
    int cx = b->hd[b->wid[w->follow].head].c[pct][0];
    return f->e1 > f->e0 && (f->e0 + cx < 0 || f->e1 + cx > b->reg[w->region].w);
}
/* The mirror flag of ring ri's followers at metrics m. */
static int follow_mirror_t(const struct bundle *b, int ri, const struct metrics *m) {
    int pct = widget_pct(&b->wid[ri], m);
    for (int j = 0; j < b->nwid; j++) {
        const struct widget *f = &b->wid[j];
        if (f->type != W_TEXT || f->follow != ri) continue;
        char s[48]; widget_text(f, m, s, sizeof s);
        struct fbox fb; follow_boxes(b, f, s, &fb);
        if (follow_crosses(b, f, &fb, pct)) return 1;
    }
    return 0;
}
static struct box follow_at(const struct bundle *b, const struct widget *w, const struct fbox *f, int pct, int mir) {
    const struct widget *t = &b->wid[w->follow];
    int cx = b->hd[t->head].c[pct][0], cy = b->hd[t->head].c[pct][1];
    struct box bx = mir ? f->mir : f->rel;
    if (bx.x1 > bx.x0) { bx.x0 += cx; bx.x1 += cx; bx.y0 += cy; bx.y1 += cy; }
    return inside(b, w, bx); /* mirrored first, then moved back inside */
}

/* The box a text's ink can take for string s. A text that does not follow: at
 * 0 %, and for a travelling text also at 100 % (the move back inside is monotone
 * in the offset, so the two bound every position between). */
static struct box text_box(const struct bundle *b, const struct widget *w, const char *s) {
    if (w->follow == 0xFF) {
        struct box bx = text_box_off(b, w, s, 0, 0, 1);
        if ((w->w || w->h) && bx.x1 > bx.x0) {
            struct box e = text_box_off(b, w, s, w->w, w->h, 1);
            if (e.x0 < bx.x0) bx.x0 = e.x0;
            if (e.x1 > bx.x1) bx.x1 = e.x1;
            if (e.y0 < bx.y0) bx.y0 = e.y0;
            if (e.y1 > bx.y1) bx.y1 = e.y1;
        }
        return bx;
    }
    /* a following text: the union of its boxes at every value of the ring it follows,
     * mirrored (a sibling may force it) and, where its own extent does not cross an
     * edge, at the offset */
    struct fbox f;
    follow_boxes(b, w, s, &f);
    struct box u = f.rel;
    u.x0 = u.y0 = INT_MAX; u.x1 = u.y1 = INT_MIN;
    for (int pct = 0; pct <= 100; pct++)
        for (int mir = follow_crosses(b, w, &f, pct); mir < 2; mir++) {
            struct box bx = follow_at(b, w, &f, pct, mir);
            if (bx.x1 <= bx.x0) continue;
            if (bx.x0 < u.x0) u.x0 = bx.x0;
            if (bx.x1 > u.x1) u.x1 = bx.x1;
            if (bx.y0 < u.y0) u.y0 = bx.y0;
            if (bx.y1 > u.y1) u.y1 = bx.y1;
        }
    return u;
}

static const double DOM_LO[M_COUNT] = {0, -50, 0, 0, 0, 0, 0, 0, 0};
static const double DOM_HI[M_COUNT] = {100, 150, 100, 100, 100000, 100000, 1e6, 0, 0};
static const char *MNAME[M_COUNT] = {"cpu", "temp", "ram", "disk", "net_down", "net_up", "uptime_h", "clock", "date"};
/* The domain of metric m: a built-in's, or a source's declared range. */
static double dom_lo(const struct bundle *b, int m) { return m < M_COUNT ? DOM_LO[m] : b->src[m - M_COUNT].lo; }
static double dom_hi(const struct bundle *b, int m) { return m < M_COUNT ? DOM_HI[m] : b->src[m - M_COUNT].hi; }
static const char *mname(int m) {
    static const char *const src[MAX_SOURCES] = {"source0", "source1", "source2", "source3", "source4", "source5", "source6", "source7"};
    return m < M_COUNT ? MNAME[m] : src[m - M_COUNT];
}

static int fmt_prec(const char *fmt) {
    const char *p = fmt;
    while ((p = strchr(p, '%')) && p[1] == '%') p += 2;
    if (!p) return 0;
    p++;
    while (*p && strchr("-+ #0", *p)) p++;
    while (*p >= '0' && *p <= '9') p++;
    int prec = -1;
    if (*p == '.') { prec = 0; p++; while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0'); }
    if (*p == 'd') return 0;
    return prec < 0 ? 6 : prec;
}

/* Worst (most ink) value per metric and time, found by the sweep; used by the size check. */
static double ink_worst_v[M_ALL];
static long ink_worst[M_ALL];
static time_t ink_worst_day, ink_worst_min;
static long ink_worst_day_ink = -1, ink_worst_min_ink = -1;

struct sweep { long strings; int bad; char first[200]; struct box ext; int truncated; };

static void consider(const struct bundle *b, const struct widget *w, const char *t, struct sweep *s) {
    int cw = b->reg[w->region].w;
    struct box bx = text_box(b, w, t);
    s->strings++;
    if (strlen(t) >= 47) s->truncated++;
    if (bx.x0 < s->ext.x0) s->ext.x0 = bx.x0;
    if (bx.x1 > s->ext.x1) s->ext.x1 = bx.x1;
    if (bx.y0 < s->ext.y0) s->ext.y0 = bx.y0;
    if (bx.y1 > s->ext.y1) s->ext.y1 = bx.y1;
    int out = bx.x1 > bx.x0 && (bx.x0 < 0 || bx.x1 > cw || bx.y0 < 0 || bx.y1 > b->lh);
    if ((bx.miss || out || strlen(t) >= 47) && !s->bad++)
        snprintf(s->first, sizeof s->first, "\"%s\" %s (ink x %d..%d y %d..%d, region %dx%d)", t,
                 bx.miss ? "has a character without a glyph" : out ? "is drawn outside its region" : "is truncated",
                 bx.x0, bx.x1, bx.y0, bx.y1, cw, b->lh);
}

static int cmd_text(const char *dir) {
    static struct bundle b;
    if (load_bundle(dir, &b)) { PROP("text-glyphs-and-bounds", 0, "bundle did not load"); return 0; }
    for (int i = 0; i < M_ALL; i++) ink_worst[i] = -1;
    long total = 0; int bad = 0;
    for (int i = 0; i < b.nwid; i++) {
        struct widget *w = &b.wid[i];
        if (w->type != W_TEXT) continue;
        struct sweep s = {0}; s.ext = (struct box){INT_MAX, INT_MIN, INT_MAX, INT_MIN, 0, 0};
        struct metrics m = {0};
        char t[48];
        const char *how;
        if (w->metric == M_CLOCK || w->metric == M_DATE) {
            /* every day for 100 years at noon, every minute of a day, every second of a minute */
            struct tm tm0 = {.tm_year = 126, .tm_mon = 0, .tm_mday = 1, .tm_hour = 12};
            for (int d = 0; d < 36525; d++) {
                struct tm tm = tm0; tm.tm_mday += d; tm.tm_isdst = -1;
                m.now = mktime(&tm);
                widget_text(w, &m, t, sizeof t); consider(&b, w, t, &s);
                long ink = text_box(&b, w, t).ink;
                if (w->metric == M_DATE && ink > ink_worst_day_ink) { ink_worst_day_ink = ink; ink_worst_day = m.now; }
            }
            for (int k = 0; k < 24 * 3600; k += (k < 60 ? 1 : 60)) {
                struct tm tm = tm0; tm.tm_hour = 0; tm.tm_sec = k; tm.tm_isdst = -1;
                m.now = mktime(&tm);
                widget_text(w, &m, t, sizeof t); consider(&b, w, t, &s);
                long ink = text_box(&b, w, t).ink;
                if (w->metric == M_CLOCK && ink > ink_worst_min_ink) { ink_worst_min_ink = ink; ink_worst_min = k; }
            }
            how = "36525 days, 1440 minutes, 60 seconds";
        } else {
            int p = fmt_prec(w->fmt);
            double scale = pow(10, p);
            long lo = (long)ceil(dom_lo(&b, w->metric) * scale), hi = (long)floor(dom_hi(&b, w->metric) * scale);
            long steps = hi - lo + 1;
            m.v[w->metric] = NAN;
            widget_text(w, &m, t, sizeof t); consider(&b, w, t, &s); /* unavailable */
            long stride = steps > 4000000 ? steps / 4000000 + 1 : 1;
            for (long k = lo; k <= hi; k += stride) {
                m.v[w->metric] = k / scale;
                widget_text(w, &m, t, sizeof t); consider(&b, w, t, &s);
                long ink = text_box(&b, w, t).ink;
                if (ink > ink_worst[w->metric]) { ink_worst[w->metric] = ink; ink_worst_v[w->metric] = k / scale; }
            }
            how = stride == 1 ? "every printable value" : "sampled (precision too fine to enumerate)";
        }
        total += s.strings;
        if (s.bad) bad++;
        printf("  widget %d %-8s \"%s\": %ld strings (%s), ink x %d..%d y %d..%d of %dx%d%s%s\n", i, mname(w->metric), w->fmt,
               s.strings, how, s.ext.x0, s.ext.x1, s.ext.y0, s.ext.y1, b.reg[w->region].w, b.lh,
               s.bad ? "  COUNTEREXAMPLE: " : "", s.bad ? s.first : "");
    }
    PROP("text-glyphs-and-bounds", bad == 0, "%ld strings over the metric domain (cpu/ram/disk 0..100, temp unavailable or -50..150, net 0..100000, uptime 0..1e6 h, dates 2026..2125): every character has a glyph, ink inside the region, no truncation; %d widgets with counterexamples", total, bad);
    return 0;
}

/* ------------------------------------------------------- graph helpers */

static double urand(void) { return (rnd() >> 8) / 16777216.0; }

/* A random value for a graph's metric: inside and around its scale, now and then none. */
static double graph_value(const struct graph *g) {
    uint32_t k = rnd() % 16;
    double span = g->hi - g->lo;
    if (k == 0) return NAN;
    if (k == 1) return g->lo - urand() * span;           /* below the scale */
    if (k == 2) return g->hi + urand() * span * 3000;    /* far above it */
    if (k == 3) return g->lo + span * ldexp(urand(), -(int)(rnd() % 20)); /* tiny */
    return g->lo + urand() * span * (k == 4 ? 4 : 1);
}

/* Landscape drawing for the tests: at() into a region-sized canvas, rows of cw pixels. */
static unsigned char *land_canvas(const struct bundle *b, const struct region *r) {
    int cw = r->w, lh = b->lh;
    size_t bytes = (size_t)cw * lh * 3;
    unsigned char *fbb = malloc(bytes), *canvas = malloc(bytes);
    if (pread(r->fd, fbb, bytes, 0) != (ssize_t)bytes) die("background");
    for (int x = 0; x < cw; x++)
        for (int y = 0; y < lh; y++)
            memcpy(canvas + ((size_t)y * cw + x) * 3,
                   fbb + (b->dev.rot270 ? (size_t)(cw - 1 - x) * lh + y : (size_t)x * lh + (lh - 1 - y)) * 3, 3);
    free(fbb);
    return canvas;
}

static void draw_into(struct bundle *b, unsigned char *canvas, int cw, const struct widget *w, int xa, int xb) {
    unsigned char *keep = band;
    ptrdiff_t k0 = at_base, k1 = at_dx, k2 = at_dy;
    struct placed p;
    struct metrics m = {0};
    place(b, w, &m, &p);
    band = canvas; at_base = 0; at_dx = 3; at_dy = (ptrdiff_t)cw * 3;
    draw_widget(b, xa, xb, w, &p);
    band = keep; at_base = k0; at_dx = k1; at_dy = k2;
}

/* A random history for graph gi, of one of G_KINDS kinds, each with random
 * parameters (wider than check's graph_shape family): 0 uniform noise, 1 noise
 * at 0 or 1, 2 noise with gaps, 3 square wave (period 2..16, random phase,
 * levels low 0..0.3 and high 0.7..1, the second series at its own phase),
 * 4 sawtooth (random period and phase, the second series either way),
 * 5 triangle wave, 6 random walk with large steps, 7 lone samples between
 * gaps, 8 half empty then noise, 9 one of check's own shapes. */
#define G_KINDS 10
static void graph_history(struct bundle *b, int gi, int kind) {
    struct graph *g = &b->gr[gi];
    if (kind == 9) { graph_shape(g, (int)(rnd() % G_SHAPES)); g->head = rnd() % g->n; return; }
    int per = 2 + rnd() % 15, ph[2] = {(int)(rnd() % per), (int)(rnd() % per)}, down = rnd() & 1;
    double lo = urand() * 0.3, hi = 0.7 + urand() * 0.3, walk[2] = {urand(), urand()};
    for (int k = 0; k < 2; k++)
        for (int j = 0; j < g->n; j++) {
            double v, q = (double)((j + ph[k]) % per) / (per - 1);
            switch (kind) {
            case 0: v = urand(); break;
            case 1: v = rnd() & 1; break;
            case 2: v = rnd() % 3 ? urand() : NAN; break;
            case 3: v = (j + ph[k]) % per < per / 2 ? lo : hi; break;
            case 4: v = k && down ? 1 - q : q; break;
            case 5: v = q < 0.5 ? 2 * q : 2 - 2 * q; break;
            case 6: walk[k] += (urand() - 0.5) * 1.6; walk[k] = walk[k] < 0 ? -walk[k] : walk[k] > 1 ? 2 - walk[k] : walk[k]; v = walk[k]; break;
            case 7: v = j % 2 ? NAN : urand(); break;
            default: v = j < g->n / 2 ? NAN : urand(); break;
            }
            g->hist[k * g->n + j] = k && g->metric2 == 0xFF ? G_NONE : g_enc(v);
        }
    g->head = rnd() % g->n; g->gen++;
}

/* ---------------------------------------------------------------- size */

static size_t stats_scan_for(struct bundle *b, const struct metrics *m) {
    for (int i = 0; i < b->nwid; i++) b->wid[i].shown[0] = 0;
    for (int i = 0; i < b->nreg; i++) b->reg[i].dirty = b->reg[i].kind == R_STATS;
    if (render_dirty(b, m)) return 0;
    size_t t = 0;
    for (int i = 0; i < b->nreg; i++) if (b->reg[i].kind == R_STATS) t += b->reg[i].scan_len;
    return t;
}

static int cmd_size(const char *dir) {
    static struct bundle b;
    cmd_text(dir); /* fills the most-ink values; its own PASS/FAIL line is repeated here on purpose */
    struct metrics m; fixed_metrics(&m);
    if (load_bundle(dir, &b) || prime(&b, &m)) { PROP("frame-budget", 0, "bundle did not load"); return 0; }
    size_t fixed = b.hdr_len + 2, anim = 0;
    for (int i = 0; i < b.nreg; i++) {
        struct region *r = &b.reg[i];
        if (i + 1 < b.nreg) fixed += 2;
        if (r->kind == R_ANIM) {
            uint32_t mx = 0;
            for (uint32_t k = 0; k < r->count; k++) if (r->offs[k + 1] - r->offs[k] > mx) mx = r->offs[k + 1] - r->offs[k];
            anim += mx;
        }
    }
    /* candidate metric vectors */
    struct metrics c[MAX_WORST + 4];
    int nc = worst_vectors(&b, c), nworst = nc; /* what arc-panel check sizes */
    struct metrics hi = {0}, lo = {0}, ink = {0};
    for (int i = 0; i < M_COUNT + b.nsrc; i++) {
        hi.v[i] = dom_hi(&b, i); lo.v[i] = dom_lo(&b, i);
        ink.v[i] = ink_worst[i] >= 0 ? ink_worst_v[i] : dom_hi(&b, i);
    }
    hi.now = lo.now = 1796958000;
    struct tm tm; time_t day = ink_worst_day_ink >= 0 ? ink_worst_day : 1796958000;
    localtime_r(&day, &tm); tm.tm_hour = 0; tm.tm_min = 0; tm.tm_sec = (int)ink_worst_min; tm.tm_isdst = -1;
    ink.now = mktime(&tm);
    c[nc++] = hi; c[nc++] = lo; c[nc++] = ink;
    struct metrics nan_ = ink; nan_.v[M_TEMP] = NAN; /* unavailable: the missing texts */
    for (int i = 0; i < b.nsrc; i++) nan_.v[M_COUNT + i] = NAN;
    c[nc++] = nan_;
    {
        char when[64]; struct tm wt; localtime_r(&ink.now, &wt); strftime(when, sizeof when, "%a %d %b %Y %H:%M:%S", &wt);
        printf("  most-ink vector:");
        for (int i = 0; i < M_COUNT + b.nsrc; i++) if (i != M_CLOCK && i != M_DATE) printf(" %s=%g", mname(i), ink.v[i]);
        printf(" time=%s\n", when);
    }
    size_t worst_stats = 0, at_worst_vec = 0, sw = check_stats(&b); /* what arc-panel check sizes */
    (void)nworst;
    /* graphs: an adversarial search over histories (each graph its own random kind and
     * parameters, graph_history) with the most-ink vector; the 3 largest are then
     * tried with every candidate vector */
    static struct gset { uint16_t hist[MAX_GRAPHS][4800], head[MAX_GRAPHS]; size_t bytes; } top[3], cur;
    int ntop = 0, trials = b.ngr ? 200 : 0;
    for (int t = 0; t < trials; t++) {
        for (int gi = 0; gi < b.ngr; gi++) graph_history(&b, gi, t < G_KINDS ? t : (int)(rnd() % G_KINDS));
        cur.bytes = stats_scan_for(&b, &ink);
        for (int gi = 0; gi < b.ngr; gi++) { memcpy(cur.hist[gi], b.gr[gi].hist, (size_t)b.gr[gi].n * 4); cur.head[gi] = b.gr[gi].head; }
        int at = ntop < 3 ? ntop++ : 2;
        if (at == 2 && ntop == 3 && cur.bytes <= top[2].bytes) continue;
        top[at] = cur;
        for (int q = at; q > 0 && top[q].bytes > top[q - 1].bytes; q--) { struct gset x = top[q]; top[q] = top[q - 1]; top[q - 1] = x; }
    }
    for (int h = 0; h < (ntop ? ntop : 1); h++) {
        for (int gi = 0; gi < b.ngr; gi++) { memcpy(b.gr[gi].hist, top[h].hist[gi], (size_t)b.gr[gi].n * 4); b.gr[gi].head = top[h].head[gi]; b.gr[gi].gen++; }
        for (int k = 0; k < nc; k++) {
            size_t s = stats_scan_for(&b, &c[k]);
            if (s > worst_stats) { worst_stats = s; at_worst_vec = k; }
        }
    }
    if (ntop) {
        printf("  graphs: %d adversarial histories with the most-ink vector, largest %zu, %zu, %zu B of stats\n", trials, top[0].bytes, ntop > 1 ? top[1].bytes : 0, ntop > 2 ? top[2].bytes : 0);
        for (int gi = 0; gi < b.ngr; gi++) { memcpy(b.gr[gi].hist, top[0].hist[gi], (size_t)b.gr[gi].n * 4); b.gr[gi].head = top[0].head[gi]; b.gr[gi].gen++; }
    }
    /* noise envelope: every text widget's widest ink box filled with random pixels, rings and bars full */
    size_t envelope = 0;
    for (int ri = 0; ri < b.nreg; ri++) {
        struct region *r = &b.reg[ri];
        if (r->kind != R_STATS) continue;
        int cw = r->w;
        int lh = b.lh;
        size_t bytes = (size_t)cw * lh * 3;
        /* landscape canvas from the framebuffer-oriented background: land (x, y) =
         * fb row x, column lh-1-y (90 degrees), or fb row cw-1-x, column y (270) */
        unsigned char *fbb = malloc(bytes), *canvas = malloc(bytes);
        if (pread(r->fd, fbb, bytes, 0) != (ssize_t)bytes) die("background");
        for (int x = 0; x < cw; x++)
            for (int y = 0; y < lh; y++)
                memcpy(canvas + ((size_t)y * cw + x) * 3,
                       fbb + (b.dev.rot270 ? (size_t)(cw - 1 - x) * lh + y : (size_t)x * lh + (lh - 1 - y)) * 3, 3);
        free(fbb);
        for (int i = 0; i < b.nwid; i++) {
            struct widget *w = &b.wid[i];
            if (w->region != ri) continue;
            if (w->type == W_GRAPH) { /* the largest history the search found, drawn by the player's code */
                draw_into(&b, canvas, cw, w, 0, cw);
                continue;
            }
            if (w->type == W_BAR && w->marks != 0xFF) { /* marks: noise over the box, where every sprite lies */
                for (int y = w->y; y < w->y + w->h; y++)
                    for (int x = w->x; x < w->x + w->w; x++) {
                        unsigned char *d = canvas + ((size_t)y * cw + x) * 3;
                        uint32_t v = rnd();
                        d[0] = v; d[1] = v >> 8; d[2] = v >> 16;
                    }
                continue;
            }
            if (w->type == W_RING || w->type == W_BAR) { /* full: every pixel the widget can paint */
                unsigned char col[3]; ramp(w, 100, col);
                int rr = w->type == W_RING ? b.rings[w->ref].r : 0;
                int X0 = w->type == W_RING ? w->x - rr : w->x, Y0 = w->type == W_RING ? w->y - rr : w->y;
                int W = w->type == W_RING ? 2 * rr + 1 : w->w, H = w->type == W_RING ? 2 * rr + 1 : w->h;
                const unsigned char *q = w->type == W_RING ? b.rings[w->ref].spans : NULL;
                for (int y = 0; y < H; y++) {
                    if (w->type == W_BAR) {
                        for (int x = 0; x < W; x++) memcpy(canvas + ((size_t)(Y0 + y) * cw + X0 + x) * 3, col, 3);
                        continue;
                    }
                    for (int k = 0, ns = *q++; k < ns; k++) {
                        uint16_t sx, sn; memcpy(&sx, q, 2); memcpy(&sn, q + 2, 2); q += 4;
                        for (int x = sx; x < sx + sn; x++)
                            if (q[x - sx] <= 100) memcpy(canvas + ((size_t)(Y0 + y) * cw + X0 + x) * 3, col, 3);
                        q += sn;
                    }
                }
                if (w->type == W_RING && w->head != 0xFF) { /* its head: noise over its box at every value */
                    const struct head *h = &b.hd[w->head];
                    const struct sprite *sp = &b.spr[h->spr];
                    for (int pc = 0; pc <= 100; pc++)
                        for (int y = 0; y < sp->h; y++)
                            for (int x = 0; x < sp->w; x++) {
                                unsigned char *d = canvas + ((size_t)(h->c[pc][1] - sp->h / 2 + y) * cw + h->c[pc][0] - sp->w / 2 + x) * 3;
                                uint32_t v = rnd();
                                d[0] = v; d[1] = v >> 8; d[2] = v >> 16;
                            }
                }
                continue;
            }
            if (w->follow != 0xFF) { /* a following text: noise over its box at each candidate and every value */
                for (int k = 0; k < nc; k++) {
                    char t[48]; widget_text(w, &c[k], t, sizeof t);
                    struct fbox f; follow_boxes(&b, w, t, &f);
                    for (int pc = 0; pc <= 100; pc++)
                      for (int mir = follow_crosses(&b, w, &f, pc); mir < 2; mir++) {
                        struct box bx = follow_at(&b, w, &f, pc, mir);
                        for (int y = bx.y0 < 0 ? 0 : bx.y0; y < (bx.y1 > lh ? lh : bx.y1); y++)
                            for (int x = bx.x0 < 0 ? 0 : bx.x0; x < (bx.x1 > cw ? cw : bx.x1); x++) {
                                unsigned char *d = canvas + ((size_t)y * cw + x) * 3;
                                uint32_t v = rnd();
                                d[0] = v; d[1] = v >> 8; d[2] = v >> 16;
                            }
                    }
                }
                continue;
            }
            /* box = union over the candidates */
            int x0 = INT_MAX, x1 = INT_MIN, y0 = INT_MAX, y1 = INT_MIN;
            for (int k = 0; k < nc; k++) {
                char t[48]; widget_text(w, &c[k], t, sizeof t);
                struct box bx = text_box(&b, w, t);
                if (bx.x1 <= bx.x0) continue;
                if (bx.x0 < x0) x0 = bx.x0;
                if (bx.x1 > x1) x1 = bx.x1;
                if (bx.y0 < y0) y0 = bx.y0;
                if (bx.y1 > y1) y1 = bx.y1;
            }
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > cw) x1 = cw;
            if (y1 > lh) y1 = lh;
            for (int y = y0; y < y1; y++)
                for (int x = x0; x < x1; x++) {
                    unsigned char *d = canvas + ((size_t)y * cw + x) * 3;
                    uint32_t v = rnd();
                    d[0] = v; d[1] = v >> 8; d[2] = v >> 16;
                }
        }
        encoder_setup(b.quality);
        unsigned char *jp = malloc(MAX_FRAME);
        size_t n = encode_strip(canvas, cw, lh, b.dev.rot270, jp, MAX_FRAME), hl, sl;
        free(canvas);
        int split_bad = !n || split_jpeg(jp, n, &hl, &sl);
        free(jp);
        if (split_bad) { envelope = MAX_FRAME; break; }
        envelope += sl;
    }
    size_t worst = fixed + anim + worst_stats, env = fixed + anim + envelope;
    PROP("frame-budget", worst <= MAX_FRAME && env <= MAX_FRAME,
         "header+markers %zu + largest animation strip %zu + stats: arc-panel check %zu, worst candidate %zu (vector %zu), noise envelope %zu%s -> worst frame %zu, envelope frame %zu of %d B (margin %.0f%%)",
         fixed, anim, sw, worst_stats, at_worst_vec, envelope, b.ngr ? " (graphs at the searched worst, not noise)" : "", worst, env, MAX_FRAME, 100.0 * (MAX_FRAME - (double)env) / MAX_FRAME);
    PROP("check-covers-worst", worst_stats <= sw,
         "arc-panel check (sample_worst and the metric classes, then the time swept by bytes) gives %zu B of stats, the adversarial candidates %zu B (an estimate: the noise envelope is the bound)", sw, worst_stats);
    return 0;
}

/* -------------------------------------------------------------- sampler */

static int tmpfd(void) { char p[] = "/tmp/procXXXXXX"; int fd = mkstemp(p); unlink(p); return fd; }
static void put(int fd, const char *s) { if (ftruncate(fd, 0) || pwrite(fd, s, strlen(s), 0) < 0) die("put"); }

static int cmd_sample(void) {
    fd_stat = tmpfd(); fd_net = tmpfd(); fd_mem = -1; fd_up = -1; fd_temp = -1;
    const char *hdr = "Inter-|   Receive                                                |  Transmit\n"
                      " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n";
    char net[512];
    struct metrics m = {0};
    /* iowait is documented to go backwards (proc(5)); busy grows while total grows less */
    put(fd_stat, "cpu  1000 0 1000 5000 1000 0 0 0 0 0\n");
    snprintf(net, sizeof net, "%s  eth0: 5000000 10 0 0 0 0 0 0 4000000 10 0 0 0 0 0 0\n tailscale0: 900000000 10 0 0 0 0 0 0 800000000 10 0 0 0 0 0 0\n", hdr);
    put(fd_net, net);
    sample(&m);
    usleep(100000);
    put(fd_stat, "cpu  1100 0 1100 5000 900 0 0 0 0 0\n");
    /* an interface goes away (tailscale down, a container's veth): the byte totals drop */
    snprintf(net, sizeof net, "%s  eth0: 5001000 11 0 0 0 0 0 0 4001000 11 0 0 0 0 0 0\n", hdr);
    put(fd_net, net);
    sample(&m);
    double cpu = m.v[M_CPU], dn = m.v[M_NET_DOWN], up = m.v[M_NET_UP];
    PROP("sample-in-domain", cpu >= 0 && cpu <= 100 && dn >= 0 && dn <= DOM_HI[M_NET_DOWN] && up >= 0 && up <= DOM_HI[M_NET_UP],
         "iowait going back and an interface disappearing give cpu %.1f %%, net down %.1f Mb/s, up %.1f Mb/s (domain cpu 0..100, net 0..100000)",
         cpu, dn, up);
    return 0;
}

/* ------------------------------------------------------------- envelope */

static int cmd_envelope(void) {
    tty = tmpfd();
    int bad = 0; char first[120] = "";
    long frames = 0;
    for (unsigned key = 0; key < 256; key++)
        for (unsigned plen = 0; plen <= 57; plen++) {
            unsigned char pl[64], got[64];
            for (unsigned i = 0; i < plen; i++) pl[i] = rnd();
            if (ftruncate(tty, 0) || lseek(tty, 0, SEEK_SET)) die("trunc");
            control(key, pl, plen);
            ssize_t n = pread(tty, got, sizeof got, 0);
            unsigned want_len = plen + 7, s = 0;
            for (unsigned i = 0; i < plen + 5; i++) s += got[i];
            int ok = n == (ssize_t)want_len && got[0] == 0x55 && got[1] == 0xAA && (unsigned)(got[2] | got[3] << 8) == want_len &&
                     got[4] == key && !memcmp(got + 5, pl, plen) && (unsigned)(got[5 + plen] | got[6 + plen] << 8) == (s & 0xFFFF);
            frames++;
            if (!ok && !bad++) snprintf(first, sizeof first, "key %u payload %u", key, plen);
        }
    PROP("control-envelope", bad == 0, "%ld control frames (every key, payloads 0..57 B): 55 AA, length = payload+7, checksum = sum mod 65536%s%s",
         frames, bad ? "; first bad " : "", first);
    /* image frames: the checksum accumulator cannot wrap below 16 bits of meaning */
    PROP("image-checksum-no-overflow", (uint64_t)(MAX_FRAME + 4) * 255 < UINT32_MAX,
         "largest sum (%d+4 bytes x 255 = %llu) fits the 32-bit accumulator, so ck16 = (sum of len bytes + JPEG bytes) mod 65536",
         MAX_FRAME, (unsigned long long)(MAX_FRAME + 4) * 255);
    return 0;
}

/* ----------------------------------------------------------- the pin */

static int cmd_frame(const char *dir, const char *out) {
    static struct bundle b;
    struct metrics m; fixed_metrics(&m);
    if (load_bundle(dir, &b)) return 1;
    graph_demo(&b, 3); /* as run --graphs 3 */
    if (prime(&b, &m)) return 1;
    return write_once(&b, out);
}

/* ---------------------------------------------------------------- orient */

/* The frame the player sends for a bundle, decoded by libjpeg, is the device's
 * framebuffer (fb_w x fb_h), and the theme's landscape points land where the
 * declared rotation puts them: at 90 degrees landscape (x, y) is framebuffer
 * row x, column fb_w-1-y; at 270, row fb_h-1-x, column y. Each landmark is a
 * point in landscape coordinates and the colour the theme gives it there; its
 * three mirror images (x, y or both flipped) must not show that colour. */
static int cmd_orient(const char *dir, int nl, char **marks) {
    static struct bundle b;
    struct metrics m; fixed_metrics(&m);
    if (load_bundle(dir, &b) || prime(&b, &m)) { PROP("rotation-landmarks", 0, "bundle did not load"); return 0; }
    struct piece pc[MAX_PIECES]; int cnt; uint32_t sum;
    size_t fn; assemble(&b, pc, &cnt, &sum);
    unsigned char *f = flatten(pc, cnt, &fn), *img; unsigned w, h;
    int warn = decode(f, fn, &img, &w, &h), ok = warn == 0 && w == b.dev.fb_w && h == b.dev.fb_h;
    char why[300] = "";
    if (!ok) snprintf(why, sizeof why, "decoded %ux%u with %d warnings, want %ux%u", w, h, warn, b.dev.fb_w, b.dev.fb_h);
    int lw = b.lw, lh = b.lh, r270 = b.dev.rot270;
#define PX(x, y) (img + ((size_t)(r270 ? lw - 1 - (x) : (x)) * w + (r270 ? (y) : lh - 1 - (y))) * 3)
    for (int i = 0; ok && i < nl; i++) {
        int x, y; unsigned rgb;
        if (sscanf(marks[i], "%d,%d,%x", &x, &y, &rgb) != 3 || x < 0 || y < 0 || x >= lw || y >= lh) die(marks[i]);
        int want[3] = {(int)(rgb >> 16), (int)(rgb >> 8 & 255), (int)(rgb & 255)};
        int pts[4][2] = {{x, y}, {lw - 1 - x, y}, {x, lh - 1 - y}, {lw - 1 - x, lh - 1 - y}};
        for (int k = 0; ok && k < 4; k++) {
            const unsigned char *p = PX(pts[k][0], pts[k][1]);
            int d = 0;
            for (int c = 0; c < 3; c++) { int e = abs(p[c] - want[c]); if (e > d) d = e; }
            if ((k == 0) != (d <= 40)) {
                ok = 0;
                snprintf(why, sizeof why, "landmark %s: landscape (%d,%d) shows #%02x%02x%02x%s", marks[i], pts[k][0], pts[k][1], p[0], p[1], p[2],
                         k ? " (a mirror image matches)" : "");
            }
        }
    }
#undef PX
    PROP("rotation-landmarks", ok, "%s: the --once frame decodes as the %ux%u framebuffer and %d landmark(s) sit where rotation %d puts them, their mirror images not%s%s",
         dir, b.dev.fb_w, b.dev.fb_h, nl, r270 ? 270 : 90, ok ? "" : "; ", why);
    free(f); if (warn >= 0) free(img);
    return 0;
}

/* ---------------------------------------------------------------- fuzz */

static unsigned char *readf(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb"); if (!f) die(p);
    fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc(*n ? *n : 1);
    if (fread(b, 1, *n, f) != *n) die(p);
    fclose(f);
    return b;
}
static void writef(const char *p, const unsigned char *b, size_t n) {
    FILE *f = fopen(p, "wb"); if (!f) die(p);
    fwrite(b, 1, n, f); fclose(f);
}

static int cmd_fuzz(const char *src, long iters, unsigned seed) {
    rng ^= seed * 0x9E3779B97F4A7C15ULL;
    char dir[] = "/tmp/fuzzXXXXXX";
    if (!mkdtemp(dir)) die("mkdtemp");
    const char *names[] = {"panel.bin", "glyphs.bin", "rings.bin", "strips0.bin", "sprites.bin"};
    unsigned char *orig[5]; size_t olen[5];
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s/sprites.bin", src);
    int nf = access(p, R_OK) ? 4 : 5; /* a bundle with marks: its sprites too */
    for (int i = 0; i < nf; i++) {
        snprintf(p, sizeof p, "%s/%s", src, names[i]);
        orig[i] = readf(p, &olen[i]);
    }
    /* keep 3 animation frames so a copy is cheap */
    {
        uint32_t count; memcpy(&count, orig[3] + 4, 4);
        uint32_t keep = count < 3 ? count : 3, *offs = (uint32_t *)(orig[3] + 12);
        size_t hpos = 12 + (size_t)(count + 1) * 4, newh = 12 + (size_t)(keep + 1) * 4;
        uint32_t delta = (uint32_t)(hpos - newh);
        size_t datan = offs[keep] - offs[0];
        unsigned char *s = malloc(newh + 4 + HDR_CAP + datan);
        memcpy(s, orig[3], 12); memcpy(s + 4, &keep, 4);
        for (uint32_t k = 0; k <= keep; k++) { uint32_t o = offs[k] - delta; memcpy(s + 12 + 4 * k, &o, 4); }
        memcpy(s + newh, orig[3] + hpos, 4 + HDR_CAP);
        memcpy(s + newh + 4 + HDR_CAP, orig[3] + offs[0], datan);
        olen[3] = newh + 4 + HDR_CAP + datan; free(orig[3]); orig[3] = s;
    }
    snprintf(p, sizeof p, "cp %s/bg1.rgb %s/", src, dir);
    if (system(p)) die("cp");
    for (int i = 0; i < nf; i++) { snprintf(p, sizeof p, "%s/%s", dir, names[i]); writef(p, orig[i], olen[i]); }
    static struct bundle b;
    struct metrics m; fixed_metrics(&m);
    int accepted = 0;
    if (load_bundle(dir, &b) || prime(&b, &m)) { PROP("load-refuses-malformed", 0, "unmutated copy does not load"); return 0; }
    bundle_free(&b);
    for (long it = 0; it < iters; it++) {
        int fi = rnd() % nf;
        size_t n = olen[fi];
        unsigned char *mut = malloc(n + 8);
        memcpy(mut, orig[fi], n);
        int kind = rnd() % 4;
        size_t lim = fi == 3 ? 12 + 16 + 4 + 64 : n; /* strips: the header, table and JPEG header */
        if (rnd() & 1) lim = 64; /* half the time aim at the headers */
        if (lim > n) lim = n;
        size_t at = rnd() % lim;
        if (kind == 0) { for (int k = 0, c = 1 + rnd() % 4; k < c; k++) mut[rnd() % lim] ^= 1 << (rnd() % 8); }
        else if (kind == 1) { n = rnd() % ((rnd() & 1) && n > 64 ? 64 : n); } /* truncate: never past the file (a theme without rings has a 5-byte rings.bin) */
        else if (kind == 2) { uint32_t v[] = {0, 1, 0x7F, 0x80, 0xFF, 0xFFFF, 0x7FFFFFFF, 0xFFFFFFFF}; uint32_t x = v[rnd() % 8]; size_t w = 1 << (rnd() % 3); if (at + w <= n) memcpy(mut + at, &x, w); }
        else { mut[at] = rnd(); }
        fprintf(stderr, "CASE iter=%ld seed=%u file=%s kind=%d at=%zu len=%zu/%zu\n", it, seed, names[fi], kind, at, n, olen[fi]);
        snprintf(p, sizeof p, "%s/%s", dir, names[fi]);
        writef(p, mut, n);
        if (load_bundle(dir, &b) == 0) {
            for (int gi = 0; gi < b.ngr; gi++) graph_shape(&b.gr[gi], (int)(it % G_SHAPES)); /* draw what the mutated graph records say */
            if (prime(&b, &m) == 0) accepted++;
        }
        bundle_free(&b);
        writef(p, orig[fi], olen[fi]);
        free(mut);
    }
    PROP("load-refuses-malformed", 1, "%ld mutated bundles (bit flips, truncation, extreme fields) loaded under AddressSanitizer+UBSan without a memory error; %d accepted", iters, accepted);
    snprintf(p, sizeof p, "rm -rf %s", dir);
    if (system(p)) {}
    return 0;
}

/* ---------------------------------------------------------------- graph */

static int cmd_graph(const char *dir, const char *srcdir) {
    /* every code decodes to a value that encodes back to it, in increasing order */
    int bad = 0; char first[200] = "";
    double prev = -1;
    for (unsigned c = 0; c < G_NONE; c = c ? c + 1 : 2048) { /* 0, then E >= 1: the codes g_enc makes */
        double v = g_dec((uint16_t)c);
        if (!(v > prev) || g_enc(v) != c) { if (!bad++) snprintf(first, sizeof first, "code %u -> %.17g -> %u", c, v, g_enc(v)); }
        prev = v;
    }
    PROP("graph-code-exhaustive", bad == 0 && g_enc(NAN) == G_NONE, "every code g_enc makes (0, 2048..65534) decodes to an increasing value that encodes back to the same code; NAN is %u%s%s", G_NONE, bad ? "; first: " : "", bad ? first : "");
    /* error of a value kept in 16 bits: at most 2^-12 below 1, 2^-12 relative above, saturating at 2^19 */
    bad = 0; double worst_abs = 0, worst_rel = 0;
    long n_enc = 0;
    for (long k = 0; k < 2000000; k++) {
        double v = k < 64 ? ldexp(1, (int)k - 30) : k < 128 ? ldexp(1, (int)k - 94) * (1 - 0x1p-40) : ldexp(urand(), (int)(rnd() % 36) - 16);
        double d = g_dec(g_enc(v)), e = fabs(d - v);
        n_enc++;
        double big = g_dec(G_NONE - 1); /* 524032: from there on, the largest code */
        int ok = v >= big ? d == big : v < 1 ? e <= 0x1p-12 : e <= v * 0x1p-12;
        if (v < 1 && e > worst_abs) worst_abs = e;
        if (v >= 1 && v < big && e / v > worst_rel) worst_rel = e / v;
        if (!ok && !bad++) snprintf(first, sizeof first, "%.17g -> %.17g", v, d);
    }
    PROP("graph-code-error", bad == 0, "%ld values 2^-30..2^20: kept within 2^-12 below 1 (worst %.3g) and 2^-12 relative above (worst %.3g), the largest code (524032) from there on, so a graph's line is within 2^-12 of its height (0.26 px at 1080)%s%s",
         n_enc, worst_abs, worst_rel, bad ? "; first: " : "", bad ? first : "");

    static struct bundle b, o;
    struct metrics m; fixed_metrics(&m);
    if (load_bundle(dir, &b) || load_bundle(srcdir, &o) || !b.ngr || !o.ngr) { PROP("graph-ring", 0, "bundles did not load or have no graph"); return 0; }
    /* ring and period: after any number of samples, sample j (oldest first) is the mean of
     * the available values of period number (pushes - n + j), or none */
    bad = 0;
    long pushes_total = 0;
    struct bundle *bs[2] = {&b, &o};
    for (int t = 0; t < 400; t++) {
        struct bundle *B = bs[t & 1];
        struct graph *g = &B->gr[0];
        uint16_t n0 = g->n, p0 = g->period;
        g->n = 2 + rnd() % (n0 - 1); g->period = 1 + rnd() % 5;
        for (int k = 0; k < 2 * n0; k++) g->hist[k] = G_NONE;
        g->head = 0; g->tick = 0; g->acc[0] = g->acc[1] = 0; g->nacc[0] = g->nacc[1] = 0;
        int samples = rnd() % (3 * g->n * g->period + 3), np = samples / g->period;
        uint16_t *want = malloc(((size_t)np + 1) * 2 * sizeof *want);
        double sum[2] = {0, 0}; int cnt[2] = {0, 0};
        int mi[2] = {B->wid[g->wid].metric, g->metric2};
        for (int k = 0, p = 0; k < samples; k++) {
            for (int s = 0; s < 2; s++) if (mi[s] != 0xFF) m.v[mi[s]] = graph_value(g);
            for (int s = 0; s < 2; s++) { double v = mi[s] == 0xFF ? NAN : m.v[mi[s]]; if (!isnan(v)) { sum[s] += v; cnt[s]++; } }
            graph_sample(B, &m);
            if ((k + 1) % g->period == 0) {
                for (int s = 0; s < 2; s++) { want[2 * p + s] = graph_code(g, cnt[s] ? sum[s] / cnt[s] : NAN); sum[s] = 0; cnt[s] = 0; }
                p++;
            }
        }
        pushes_total += np;
        for (int j = 0; j < g->n; j++)
            for (int s = 0; s < 2; s++) {
                int src = np - g->n + j;
                uint16_t w = src < 0 ? G_NONE : want[2 * src + s], got = g->hist[s * g->n + (g->head + j) % g->n];
                if (got != w && !bad++) snprintf(first, sizeof first, "n %d period %d after %d samples: sample %d series %d is %u, not %u", g->n, g->period, samples, j, s, got, w);
            }
        free(want);
        g->n = n0; g->period = p0;
    }
    PROP("graph-ring", bad == 0, "400 runs (random n and period 1..5, random values: none, below, far above, tiny): after k samples sample j is the mean of the available values of period k/period - n + j, none before the first; %ld periods%s%s",
         pushes_total, bad ? "; first: " : "", bad ? first : "");
    /* carry-over on reload: the newest min(n_old, n_new) samples in order; nothing for another metric */
    bad = 0;
    for (int t = 0; t < 200; t++) {
        static struct bundle nb;
        bundle_free(&nb);
        if (load_bundle(dir, &nb)) { bad++; break; }
        struct graph *g = &b.gr[0], *h = &nb.gr[0];
        for (int k = 0; k < 2 * g->n; k++) g->hist[k] = (uint16_t)(rnd() % G_NONE);
        g->head = rnd() % g->n;
        uint16_t hn = h->n;
        h->n = 2 + rnd() % (hn - 1);
        int other = t % 5 == 4;
        if (other) h->metric2 = h->metric2 == 0xFF ? M_CPU : 0xFF;
        graph_carry(&nb, &b);
        int k = g->n < h->n ? g->n : h->n;
        for (int j = 0; j < h->n; j++)
            for (int s = 0; s < 2; s++) {
                int src = j - (h->n - k);
                uint16_t w = other || src < 0 ? G_NONE : g->hist[s * g->n + (g->head + g->n - k + src) % g->n];
                if (h->hist[s * h->n + (h->head + j) % h->n] != w && !bad++)
                    snprintf(first, sizeof first, "old n %d new n %d%s: sample %d series %d differs", g->n, h->n, other ? " (other metric)" : "", j, s);
            }
        h->n = hn;
    }
    PROP("graph-carry", bad == 0, "200 reloads onto a graph of the same metrics and scale (random sizes) keep the newest samples in order; onto another metric, none%s%s", bad ? "; first: " : "", bad ? first : "");
    /* scale: the top is 1 on a fixed scale, else the smallest power of two >= every sample */
    bad = 0;
    for (int t = 0; t < 2000; t++) {
        struct bundle *B = bs[t & 1];
        struct graph *g = &B->gr[0];
        uint8_t a0 = g->autoscale;
        g->autoscale = t % 3 != 0;
        double mx = 0;
        for (int k = 0; k < 2 * g->n; k++) {
            double v = rnd() % 4 ? ldexp(urand(), (int)(rnd() % 24) - 4) : NAN;
            g->hist[k] = g_enc(v);
            if (g->hist[k] != G_NONE && g_dec(g->hist[k]) > mx) mx = g_dec(g->hist[k]);
        }
        double top = graph_top(g), want = 1;
        if (g->autoscale) while (want < mx) want *= 2;
        if (top != want && !bad++) snprintf(first, sizeof first, "%s scale, largest sample %.17g: top %.17g, not %.17g", g->autoscale ? "auto" : "fixed", mx, top, want);
        /* a fixed scale clamps the values it keeps to 0..1 */
        if (!g->autoscale) {
            double v = graph_value(g), s = g_dec(graph_code(g, v));
            if (!isnan(v) && (s < 0 || s > 1) && !bad++) snprintf(first, sizeof first, "fixed scale keeps %.17g as %.17g", v, s);
        }
        g->autoscale = a0;
    }
    PROP("graph-scale", bad == 0, "2000 histories (auto and fixed): the top is 1 on a fixed scale (values clamped to lo..hi), the smallest power of two holding every sample on an auto scale%s%s", bad ? "; first: " : "", bad ? first : "");
    /* bounds and band independence: random boxes, line widths, sample counts and histories;
     * nothing outside the box changes, and drawing in random column chunks equals one pass */
    bad = 0;
    long px_checked = 0;
    for (int t = 0; t < 300; t++) {
        struct bundle *B = bs[t & 1];
        struct graph *g = &B->gr[0];
        struct widget *w = &B->wid[g->wid], w0 = *w;
        struct graph g0 = *g;
        const struct region *r = &B->reg[w->region];
        int cw = r->w;
        w->w = 2 + rnd() % (cw < 400 ? cw - 1 : 399); w->h = 2 + rnd() % 300;
        if (w->h > B->lh) w->h = B->lh;
        w->x = rnd() % (cw - w->w + 1); w->y = rnd() % (B->lh - w->h + 1);
        g->lw4 = 1 + rnd() % (2 * w->h < 64 ? 2 * w->h : 64);
        uint16_t n = 2 + rnd() % (w->w - 1 < g0.n - 1 ? w->w - 1 : g0.n - 1);
        g->n = n;
        g->autoscale = rnd() & 1;
        graph_history(B, 0, rnd() % G_KINDS);
        unsigned char *bg = land_canvas(B, r), *one = malloc((size_t)cw * B->lh * 3), *parts = malloc((size_t)cw * B->lh * 3);
        memcpy(one, bg, (size_t)cw * B->lh * 3); memcpy(parts, bg, (size_t)cw * B->lh * 3);
        draw_into(B, one, cw, w, 0, cw);
        for (int a = 0; a < cw;) { int e = a + 1 + rnd() % 16; if (e > cw) e = cw; draw_into(B, parts, cw, w, a, e); a = e; }
        for (int y = 0; y < B->lh; y++)
            for (int x = 0; x < cw; x++) {
                size_t o = ((size_t)y * cw + x) * 3;
                int inside = x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h;
                px_checked++;
                if (!inside && memcmp(one + o, bg + o, 3) && !bad++)
                    snprintf(first, sizeof first, "box %d,%d %dx%d line %.2f: pixel %d,%d outside changed", w->x, w->y, w->w, w->h, g->lw4 / 4.0, x, y);
                if (memcmp(one + o, parts + o, 3) && !bad++)
                    snprintf(first, sizeof first, "box %d,%d %dx%d line %.2f n %d: pixel %d,%d differs drawn in chunks", w->x, w->y, w->w, w->h, g->lw4 / 4.0, n, x, y);
            }
        free(bg); free(one); free(parts);
        *w = w0; g->n = g0.n; g->lw4 = g0.lw4; g->autoscale = g0.autoscale;
    }
    PROP("graph-bounds", bad == 0, "300 random graphs (box up to 400x300, line 0.25..16 px, 2..width samples, %d kinds of history): no pixel outside the box changes, and drawing in random chunks of 1..16 columns equals one pass (%ld pixels)%s%s",
         G_KINDS, px_checked, bad ? "; first: " : "", bad ? first : "");
    bundle_free(&b); bundle_free(&o);
    return 0;
}

/* ---------------------------------------------------------------- marks */

/* Widget w drawn into a landscape canvas over columns [xa, xb) at metrics m. */
static void draw_at(struct bundle *b, unsigned char *canvas, int cw, const struct widget *w, const struct metrics *m, int xa, int xb) {
    unsigned char *keep = band;
    ptrdiff_t k0 = at_base, k1 = at_dx, k2 = at_dy;
    struct placed p;
    place(b, w, m, &p);
    band = canvas; at_base = 0; at_dx = 3; at_dy = (ptrdiff_t)cw * 3;
    draw_widget(b, xa, xb, w, &p);
    band = keep; at_base = k0; at_dx = k1; at_dy = k2;
}

static int is_marks(const struct widget *w) { return w->marks != 0xFF; }

/* 600 steps of a random walk (steps of up to 3, jumps, none, -20 and 150) on the
 * metrics of the widgets sel picks: after each, the scan the player keeps by
 * re-encoding only the bands its change ranges mark must equal a full render,
 * byte for byte. Returns the failures (0 or 1); counts steps and bands. */
static int walk_incremental(struct bundle *b, struct metrics *m, int (*sel)(const struct widget *),
                            long *steps, long *bands_inc, long *bands_full, char *first, size_t nfirst) {
    int bad = 0;
    double val[M_ALL];
    for (int i = 0; i < M_ALL; i++) val[i] = m->v[i];
    unsigned char *keep = malloc(SCAN_CAP);
    for (int t = 0; t < 600 && !bad; t++, (*steps)++) {
        for (int i = 0; i < b->nwid; i++) {
            int mi = b->wid[i].metric;
            if (!sel(&b->wid[i]) || mi == M_CLOCK || mi == M_DATE) continue;
            uint32_t c = rnd() % 20;
            double x = isnan(val[mi]) ? 50 : val[mi];
            val[mi] = c < 12 ? x + (int)(rnd() % 7) - 3 : c < 17 ? (double)(rnd() % 101) : c < 18 ? NAN : c < 19 ? -20 : 150;
        }
        for (int i = 0; i < M_ALL; i++) m->v[i] = val[i];
        unsigned long e0 = bands_encoded;
        detect_changes(b, m);
        if (render_dirty(b, m)) { bad++; snprintf(first, nfirst, "step %d: render failed", t); break; }
        *bands_inc += bands_encoded - e0;
        for (int ri = 0; ri < b->nreg; ri++) {
            struct region *r = &b->reg[ri];
            if (r->kind != R_STATS) continue;
            size_t n = r->scan_len;
            memcpy(keep, r->scan, n);
            r->cached = 0; r->dirty = 1;
            e0 = bands_encoded;
            if (render_region(b, ri, m)) { bad++; break; }
            *bands_full += bands_encoded - e0;
            if ((n != r->scan_len || memcmp(keep, r->scan, n)) && !bad++)
                snprintf(first, nfirst, "step %d: region %d's incremental scan (%zu B) differs from a full render (%zu B)", t, ri, n, r->scan_len);
        }
    }
    free(keep);
    return bad;
}

/* Bars drawn as marks, at every value 0..100 and none (NAN draws as 0), from the
 * contract in the README rather than the player's geometry: with head width hw
 * (0 without a head) its left edge is at hx = X + (W - hw) pct / 100; reach is the
 * widest mark. Then: no pixel outside the box changes; drawing in random chunks of
 * 1..16 columns equals one pass; columns left of hx - reach show the background
 * (eaten), columns right of hx + hw + reach are as at 0 (kept); the head is drawn
 * (some pixel of its box differs from the background, where it has ink).
 * Incremental: over a random walk of values (small steps, jumps, none, out of
 * range), the stats scan the player keeps by re-encoding only the bands its change
 * ranges mark equals a full render, byte for byte. */
static int cmd_marks(const char *dir) {
    static struct bundle b;
    struct metrics m; fixed_metrics(&m);
    if (load_bundle(dir, &b) || prime(&b, &m) || !b.nmk) { PROP("marks-draw", 0, "bundle did not load or has no marks"); return 0; }
    int bad = 0; char first[300] = "";
    long px_checked = 0;
    for (int i = 0; i < b.nwid; i++) {
        struct widget *w = &b.wid[i];
        if (w->marks == 0xFF) continue;
        const struct marks *k = &b.mk[w->marks];
        const struct region *r = &b.reg[w->region];
        int cw = r->w, lh = b.lh, hw = k->head != 0xFF ? b.spr[k->head].w : 0;
        int reach = b.spr[k->mark].w;
        if (k->last != 0xFF && b.spr[k->last].w > reach) reach = b.spr[k->last].w;
        if (k->reached != 0xFF && b.spr[k->reached].w > reach) reach = b.spr[k->reached].w;
        size_t bytes = (size_t)cw * lh * 3;
        unsigned char *bg = land_canvas(&b, r), *zero = malloc(bytes), *one = malloc(bytes), *parts = malloc(bytes), *full = malloc(bytes);
        struct metrics v = m;
        v.v[w->metric] = 100;
        memcpy(full, bg, bytes);
        draw_at(&b, full, cw, w, &v, 0, cw);
        v.v[w->metric] = 0;
        memcpy(zero, bg, bytes);
        draw_at(&b, zero, cw, w, &v, 0, cw);
        if (k->stagger) { /* at 0 the first two places (pitch apart, the 2nd moved by the stagger) show the same sprite */
            const struct sprite *s0 = &b.spr[k->mark];
            int e = k->last != 0xFF ? b.spr[k->last].w : s0->w, n = (2 * w->w - e - s0->w) / (2 * k->pitch) + 1;
            int top[2] = {-1, -1};
            for (int j = 0; j < 2 && n > 2; j++) {
                int c2 = 2 * (w->x + w->w) - e - 2 * (n - 1 - j) * k->pitch, x0 = (c2 - s0->w) / 2;
                for (int y = 0; y < lh && top[j] < 0; y++)
                    for (int x = x0; x < x0 + s0->w; x++)
                        if (memcmp(zero + ((size_t)y * cw + x) * 3, bg + ((size_t)y * cw + x) * 3, 3)) { top[j] = y; break; }
            }
            if (top[0] < 0 || top[1] - top[0] != k->stagger) {
                if (!bad++) snprintf(first, sizeof first, "widget %d: the 2nd place's ink starts %d rows below the 1st's, not the stagger %d", i, top[1] - top[0], k->stagger);
            }
        }
        for (int pct = -1; pct <= 100; pct++) {
            v.v[w->metric] = pct < 0 ? NAN : pct;
            int pc = pct < 0 ? 0 : pct, hx = w->x + (w->w - hw) * pc / 100;
            memcpy(one, bg, bytes); memcpy(parts, bg, bytes);
            draw_at(&b, one, cw, w, &v, 0, cw);
            for (int a = 0; a < cw;) { int e = a + 1 + rnd() % 16; if (e > cw) e = cw; draw_at(&b, parts, cw, w, &v, a, e); a = e; }
            int head_ink = 0, head_seen = 0;
            for (int y = 0; y < lh; y++)
                for (int x = 0; x < cw; x++) {
                    size_t o = ((size_t)y * cw + x) * 3;
                    int inside = x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h;
                    px_checked++;
                    if (!inside && memcmp(one + o, bg + o, 3) && !bad++)
                        snprintf(first, sizeof first, "widget %d at %d%%: pixel %d,%d outside the box changed", i, pct, x, y);
                    if (memcmp(one + o, parts + o, 3) && !bad++)
                        snprintf(first, sizeof first, "widget %d at %d%%: pixel %d,%d differs drawn in chunks", i, pct, x, y);
                    if (x < hx - reach && (memcmp(one + o, full + o, 3) || (k->reached == 0xFF && memcmp(one + o, bg + o, 3))) && !bad++)
                        snprintf(first, sizeof first, "widget %d at %d%%: pixel %d,%d left of the head (%d) is not as at 100 (without reached: the background)", i, pct, x, y, hx);
                    if (x >= hx + hw + reach && memcmp(one + o, zero + o, 3) && !bad++)
                        snprintf(first, sizeof first, "widget %d at %d%%: pixel %d,%d right of the head (%d) is not as at 0", i, pct, x, y, hx);
                    if (hw && x >= hx && x < hx + hw && inside) {
                        const struct sprite *s = &b.spr[k->head];
                        int sy = y - (w->y + (w->h - s->h) / 2);
                        if (sy >= 0 && sy < s->h && s->px[((size_t)sy * s->w + (x - hx)) * 4 + 3] == 255) {
                            head_ink++;
                            head_seen += !memcmp(one + o, s->px + ((size_t)sy * s->w + (x - hx)) * 4, 3);
                        }
                    }
                }
            if (hw && head_seen != head_ink && !bad++)
                snprintf(first, sizeof first, "widget %d at %d%%: %d of the head's %d opaque pixels show it", i, pct, head_seen, head_ink);
        }
        free(bg); free(zero); free(one); free(parts); free(full);
    }
    PROP("marks-draw", bad == 0, "%d bars drawn as marks at 0..100 %% and none: nothing outside the box, chunks of 1..16 columns equal one pass, left of the head as at 100 (the background without a reached sprite), as at 0 right of it, the head's opaque pixels shown, a stagger moves every second place (%ld pixels)%s%s",
         b.nmk, px_checked, bad ? "; first: " : "", bad ? first : "");
    /* incremental re-encoding equals a full render */
    long steps = 0, bands_inc = 0, bands_full = 0;
    bad = walk_incremental(&b, &m, is_marks, &steps, &bands_inc, &bands_full, first, sizeof first);
    PROP("marks-incremental", bad == 0, "%ld steps of a random walk (steps of up to 3, jumps, none, out of range) on every marked metric: re-encoding only the bands the change ranges mark gives the scan a full render gives (%ld bands encoded against %ld for full renders)%s%s",
         steps, bands_inc, bands_full, bad ? "; first: " : "", bad ? first : "");
    bundle_free(&b);
    return 0;
}

/* ---------------------------------------------------------------- orbit */

static int is_orbit(const struct widget *w) { return w->type == W_RING || w->follow != 0xFF; }

/* Rings with a head and the texts that follow them, at every value 0..100 and
 * none, against the README: nothing is drawn outside the ring's box (when the
 * value is above 0) and the head's box (centred at c[pct]); chunks of 1..16
 * columns equal one pass; the head's opaque pixels show it; the head sits at the
 * arc's tip (within the ring's width plus 1.5 px of a pixel the value just
 * covered, the first one at 0). A following text draws inside its region and
 * inside the box the README's offset (or its mirror) gives, never nothing.
 * Turned fonts: chunks equal one pass, and a text in a turned font has the ink of
 * the same text in its upright twin (the widget after it, same face and size),
 * its centroid turned by the font's angle (within 1.5 px). Then incremental =
 * full over a random walk of those metrics. */
static int cmd_orbit(const char *dir) {
    static struct bundle b;
    struct metrics m; fixed_metrics(&m);
    if (load_bundle(dir, &b) || prime(&b, &m) || !b.nhd) { PROP("orbit-draw", 0, "bundle did not load or has no ring heads"); return 0; }
    int bad = 0, nfollow = 0, nturn = 0; char first[300] = "";
    long px_checked = 0;
    for (int i = 0; i < b.nwid; i++) {
        struct widget *w = &b.wid[i];
        const struct region *r = &b.reg[w->region];
        int cw = r->w, lh = b.lh;
        size_t bytes = (size_t)cw * lh * 3;
        if (w->type == W_RING && w->head != 0xFF) {
            const struct head *h = &b.hd[w->head];
            const struct sprite *sp = &b.spr[h->spr];
            const struct ringmap *rm = &b.rings[w->ref];
            int side = 2 * rm->r + 1, X0 = w->x - rm->r, Y0 = w->y - rm->r;
            unsigned char *th = malloc((size_t)side * side);
            memset(th, 255, (size_t)side * side);
            const unsigned char *q = rm->spans;
            for (int y = 0; y < side; y++)
                for (int k = 0, ns = *q++; k < ns; k++) {
                    uint16_t sx, sn; memcpy(&sx, q, 2); memcpy(&sn, q + 2, 2); q += 4;
                    memcpy(th + (size_t)y * side + sx, q, sn); q += sn;
                }
            /* the ring's width: thresholds along the row through the centre, from the right edge in */
            int width = 0;
            for (int x = side - 1; x >= 0 && (th[(size_t)rm->r * side + x] != 255 || !width); x--) width += th[(size_t)rm->r * side + x] != 255;
            unsigned char *bg = land_canvas(&b, r), *one = malloc(bytes), *parts = malloc(bytes);
            for (int pct = -1; pct <= 100; pct++) {
                struct metrics v = m;
                v.v[w->metric] = pct < 0 ? NAN : pct;
                int pc = pct < 0 ? 0 : pct, cx = h->c[pc][0], cy = h->c[pc][1], hx = cx - sp->w / 2, hy = cy - sp->h / 2;
                memcpy(one, bg, bytes); memcpy(parts, bg, bytes);
                draw_at(&b, one, cw, w, &v, 0, cw);
                for (int a = 0; a < cw;) { int e = a + 1 + rnd() % 16; if (e > cw) e = cw; draw_at(&b, parts, cw, w, &v, a, e); a = e; }
                int ink = 0, seen = 0;
                for (int y = 0; y < lh; y++)
                    for (int x = 0; x < cw; x++) {
                        size_t o = ((size_t)y * cw + x) * 3;
                        int in_ring = pc > 0 && x >= X0 && x < X0 + side && y >= Y0 && y < Y0 + side;
                        int in_head = x >= hx && x < hx + sp->w && y >= hy && y < hy + sp->h;
                        px_checked++;
                        if (!in_ring && !in_head && memcmp(one + o, bg + o, 3) && !bad++)
                            snprintf(first, sizeof first, "ring %d at %d%%: pixel %d,%d outside the ring and the head changed", i, pct, x, y);
                        if (memcmp(one + o, parts + o, 3) && !bad++)
                            snprintf(first, sizeof first, "ring %d at %d%%: pixel %d,%d differs drawn in chunks", i, pct, x, y);
                        if (in_head && sp->px[((size_t)(y - hy) * sp->w + (x - hx)) * 4 + 3] == 255) {
                            ink++;
                            seen += !memcmp(one + o, sp->px + ((size_t)(y - hy) * sp->w + (x - hx)) * 4, 3);
                        }
                    }
                if (ink != seen && !bad++)
                    snprintf(first, sizeof first, "ring %d at %d%%: %d of the head's %d opaque pixels show it", i, pct, seen, ink);
                double best = 1e9;
                int want = pc ? pc : 1;
                for (int y = 0; y < side; y++)
                    for (int x = 0; x < side; x++)
                        if (th[(size_t)y * side + x] == want) {
                            double d = hypot(X0 + x - cx, Y0 + y - cy);
                            if (d < best) best = d;
                        }
                if (best > width + 1.5 && !bad++)
                    snprintf(first, sizeof first, "ring %d at %d%%: the head's centre %d,%d is %.1f px from the arc's tip (width %d)", i, pct, cx, cy, best, width);
            }
            free(th); free(bg); free(one); free(parts);
        } else if (w->type == W_TEXT && (w->follow != 0xFF || b.fonts[w->ref].turned)) {
            unsigned char *bg = land_canvas(&b, r), *one = malloc(bytes), *parts = malloc(bytes);
            nfollow += w->follow != 0xFF; nturn += b.fonts[w->ref].turned;
            const struct widget *t = w->follow != 0xFF ? &b.wid[w->follow] : NULL;
            for (int pct = -1; pct <= 100; pct++) {
                struct metrics v = m;
                if (t) v.v[t->metric] = pct < 0 ? NAN : pct;
                if (w->metric != M_CLOCK && w->metric != M_DATE && (!t || w->metric != t->metric)) v.v[w->metric] = pct < 0 ? NAN : pct;
                char s[48]; widget_text(w, &v, s, sizeof s);
                struct box bx;
                if (t) { struct fbox f; follow_boxes(&b, w, s, &f); bx = follow_at(&b, w, &f, widget_pct(t, &v), follow_mirror_t(&b, w->follow, &v)); }
                else bx = text_box_off(&b, w, s, 0, 0, 1);
                memcpy(one, bg, bytes); memcpy(parts, bg, bytes);
                draw_at(&b, one, cw, w, &v, 0, cw);
                for (int a = 0; a < cw;) { int e = a + 1 + rnd() % 16; if (e > cw) e = cw; draw_at(&b, parts, cw, w, &v, a, e); a = e; }
                long changed = 0;
                for (int y = 0; y < lh; y++)
                    for (int x = 0; x < cw; x++) {
                        size_t o = ((size_t)y * cw + x) * 3;
                        px_checked++;
                        if (memcmp(one + o, parts + o, 3) && !bad++)
                            snprintf(first, sizeof first, "text %d at %d%%: pixel %d,%d differs drawn in chunks", i, pct, x, y);
                        if (!memcmp(one + o, bg + o, 3)) continue;
                        changed++;
                        if ((x < bx.x0 || x >= bx.x1 || y < bx.y0 || y >= bx.y1) && !bad++)
                            snprintf(first, sizeof first, "text %d \"%s\" at %d%%: pixel %d,%d outside the README's box x %d..%d y %d..%d", i, s, pct, x, y, bx.x0, bx.x1, bx.y0, bx.y1);
                    }
                if (bx.x1 > bx.x0 && (bx.x0 < 0 || bx.x1 > cw || bx.y0 < 0 || bx.y1 > lh) && !bad++)
                    snprintf(first, sizeof first, "text %d \"%s\" at %d%%: box x %d..%d y %d..%d leaves the region", i, s, pct, bx.x0, bx.x1, bx.y0, bx.y1);
                if (!changed && !bad++) snprintf(first, sizeof first, "text %d \"%s\" at %d%%: nothing drawn", i, s, pct);
            }
            if (b.fonts[w->ref].turned && i + 1 < b.nwid && b.wid[i + 1].type == W_TEXT && !b.fonts[b.wid[i + 1].ref].turned
                && !strcmp(b.wid[i + 1].fmt, w->fmt) && w->follow == 0xFF) {
                /* the upright twin: ink and centroid relative to each anchor, turned */
                const struct widget *u = &b.wid[i + 1];
                const struct font *f = &b.fonts[w->ref];
                double sx[2] = {0}, sy[2] = {0}, sw[2] = {0};
                for (int k = 0; k < 2; k++) {
                    const struct widget *ww = k ? u : w;
                    unsigned char *c = land_canvas(&b, &b.reg[ww->region]);
                    unsigned char *base = land_canvas(&b, &b.reg[ww->region]);
                    draw_at(&b, c, b.reg[ww->region].w, ww, &m, 0, b.reg[ww->region].w);
                    for (int y = 0; y < lh; y++)
                        for (int x = 0; x < b.reg[ww->region].w; x++) {
                            size_t o = ((size_t)y * b.reg[ww->region].w + x) * 3;
                            /* coverage: the change over the text colour's distance from the background */
                            int full = abs(ww->a[0] - base[o]) + abs(ww->a[1] - base[o + 1]) + abs(ww->a[2] - base[o + 2]);
                            double d = full ? (double)(abs(c[o] - base[o]) + abs(c[o + 1] - base[o + 1]) + abs(c[o + 2] - base[o + 2])) / full : 0;
                            sx[k] += d * (x - ww->x); sy[k] += d * (y - ww->y); sw[k] += d;
                        }
                    free(c); free(base);
                }
                double a = atan2(f->sn, f->cs), ux = sx[1] / sw[1], uy = sy[1] / sw[1];
                double ex = ux * cos(a) + uy * sin(a), ey = -ux * sin(a) + uy * cos(a), tx = sx[0] / sw[0], ty = sy[0] / sw[0];
                if ((hypot(ex - tx, ey - ty) > 1.5 || fabs(sw[0] / sw[1] - 1) > 0.05) && !bad++)
                    snprintf(first, sizeof first, "text %d: centroid %.1f,%.1f and ink %.0f; its upright twin's turned gives %.1f,%.1f and %.0f", i, tx, ty, sw[0], ex, ey, sw[1]);
                nturn += 100; /* marks that the twin was compared */
            }
            free(bg); free(one); free(parts);
        }
    }
    PROP("orbit-draw", bad == 0 && nfollow && nturn > 100, "%d rings with a head at 0..100 %% and none: nothing outside the ring and the head's box, chunks of 1..16 columns equal one pass, the head's opaque pixels shown, at the arc's tip; %d following texts inside the README's box and the region; %d texts in turned fonts, the twin's ink and centroid turned (%ld pixels)%s%s",
         b.nhd, nfollow, nturn % 100, px_checked, bad ? "; first: " : "", bad ? first : "");
    /* incremental re-encoding equals a full render */
    long steps = 0, bands_inc = 0, bands_full = 0;
    bad = walk_incremental(&b, &m, is_orbit, &steps, &bands_inc, &bands_full, first, sizeof first);
    PROP("orbit-incremental", bad == 0, "%ld steps of a random walk (steps of up to 3, jumps, none, out of range) on every metric a ring or a following text shows: re-encoding only the bands the change ranges mark gives the scan a full render gives (%ld bands encoded against %ld for full renders)%s%s",
         steps, bands_inc, bands_full, bad ? "; first: " : "", bad ? first : "");
    bundle_free(&b);
    return 0;
}

/* ----------------------------------------------------------------- rise */

static int is_rise(const struct widget *w) { return (w->type == W_BAR && w->valign == BAR_UP) || (w->type == W_TEXT && (w->w || w->h)); }
static int toward_zero(int d, int pc) { int q = (d < 0 ? -d : d) * pc / 100; return d < 0 ? -q : q; }

/* Bars that fill upwards (direction = "up") and texts that travel with their
 * value (travel = [dx, dy]), at every value 0..100 and none, against the README's
 * contract rather than the player's code: a rising bar of box X, Y, W, H at p fills
 * rows Y + H - floor(H p / 100) .. Y + H - 1 of every column in the ramp's colour
 * and changes nothing else; a travelling text at p is the same text drawn without
 * travel with its anchor moved by (dx p / 100, dy p / 100) rounded toward zero.
 * Both: drawing in random chunks of 1..16 columns equals one pass. Then the
 * incremental walk of walk_incremental on their metrics. */
static int cmd_rise(const char *dir) {
    static struct bundle b;
    struct metrics m; fixed_metrics(&m);
    int nb = 0, nt = 0;
    if (load_bundle(dir, &b) || prime(&b, &m)) { PROP("rise-draw", 0, "bundle did not load"); return 0; }
    for (int i = 0; i < b.nwid; i++) { nb += b.wid[i].type == W_BAR && b.wid[i].valign == BAR_UP; nt += b.wid[i].type == W_TEXT && (b.wid[i].w || b.wid[i].h); }
    if (!nb || !nt) { PROP("rise-draw", 0, "the bundle has no rising bar or no travelling text"); return 0; }
    int bad = 0; char first[300] = "";
    long px_checked = 0;
    for (int i = 0; i < b.nwid; i++) {
        struct widget *w = &b.wid[i];
        if (!is_rise(w)) continue;
        const struct region *r = &b.reg[w->region];
        int cw = r->w, lh = b.lh;
        size_t bytes = (size_t)cw * lh * 3;
        unsigned char *bg = land_canvas(&b, r), *one = malloc(bytes), *parts = malloc(bytes), *want = malloc(bytes);
        struct metrics v = m;
        for (int pct = -1; pct <= 100; pct++) {
            v.v[w->metric] = pct < 0 ? NAN : pct;
            int pc = pct < 0 ? 0 : pct;
            memcpy(one, bg, bytes); memcpy(parts, bg, bytes); memcpy(want, bg, bytes);
            draw_at(&b, one, cw, w, &v, 0, cw);
            for (int a = 0; a < cw;) { int e = a + 1 + rnd() % 16; if (e > cw) e = cw; draw_at(&b, parts, cw, w, &v, a, e); a = e; }
            if (w->type == W_BAR) {
                unsigned char col[3]; ramp(w, pc, col);
                for (int y = w->y + w->h - w->h * pc / 100; y < w->y + w->h; y++)
                    for (int x = w->x; x < w->x + w->w; x++) memcpy(want + ((size_t)y * cw + x) * 3, col, 3);
            } else {
                struct widget still = *w;
                still.x += toward_zero(w->w, pc); still.y += toward_zero(w->h, pc); still.w = still.h = 0;
                draw_at(&b, want, cw, &still, &v, 0, cw);
            }
            for (size_t o = 0; o < bytes; o += 3) {
                px_checked++;
                int x = (int)(o / 3 % (size_t)cw), y = (int)(o / 3 / (size_t)cw);
                if (memcmp(one + o, want + o, 3) && !bad++)
                    snprintf(first, sizeof first, "widget %d at %d%%: pixel %d,%d is not what the contract draws", i, pct, x, y);
                if (memcmp(one + o, parts + o, 3) && !bad++)
                    snprintf(first, sizeof first, "widget %d at %d%%: pixel %d,%d differs drawn in chunks", i, pct, x, y);
            }
        }
        free(bg); free(one); free(parts); free(want);
    }
    PROP("rise-draw", bad == 0, "%d rising bars and %d travelling texts at 0..100 %% and none: the bar fills the bottom H p / 100 rows of its box and nothing else, the text is drawn as without travel at its anchor moved by (dx, dy) p / 100, chunks of 1..16 columns equal one pass (%ld pixels)%s%s",
         nb, nt, px_checked, bad ? "; first: " : "", bad ? first : "");
    /* every text stays inside its region: the player's ink box is the contract's
     * (text_box_at at the travel's offset), and lies inside, over each metric's domain */
    bad = 0;
    long cases = 0, moved = 0;
    for (int i = 0; i < b.nwid; i++) {
        struct widget *w = &b.wid[i];
        if (w->type != W_TEXT) continue;
        int clock = w->metric == M_CLOCK || w->metric == M_DATE;
        double lo = clock ? 0 : dom_lo(&b, w->metric), hi = clock ? 0 : dom_hi(&b, w->metric);
        for (int k = -1; k <= 2000; k++) {
            struct metrics v = m;
            if (!clock) v.v[w->metric] = k < 0 ? NAN : lo + (hi - lo) * (k % 2 ? k : 2000 - k) / 2000.0;
            struct placed p; char t[48];
            place(&b, w, &v, &p);
            widget_text(w, &v, t, sizeof t);
            int pc = widget_pct(w, &v);
            struct box want = text_box_off(&b, w, t, toward_zero(w->w, pc), toward_zero(w->h, pc), 1);
            struct box raw = text_box_off(&b, w, t, toward_zero(w->w, pc), toward_zero(w->h, pc), 0); /* to count the moves */
            struct box got = {INT_MAX, INT_MIN, INT_MAX, INT_MIN, 0, 0};
            for (int g = 0; g < p.n; g++) {
                const struct glyph *gl = p.g[g];
                if (!gl->w || !gl->h) continue;
                int x0 = p.pen[g] + gl->x0, y0 = p.base + gl->y0;
                if (x0 < got.x0) got.x0 = x0;
                if (x0 + gl->w > got.x1) got.x1 = x0 + gl->w;
                if (y0 < got.y0) got.y0 = y0;
                if (y0 + gl->h > got.y1) got.y1 = y0 + gl->h;
            }
            cases++;
            if (got.x1 <= got.x0) continue;
            int cw = b.reg[w->region].w;
            int wide = want.x1 - want.x0 > cw || want.y1 - want.y0 > b.lh;
            if ((got.x0 != want.x0 || got.x1 != want.x1 || got.y0 != want.y0 || got.y1 != want.y1
                 || (!wide && (got.x0 < 0 || got.x1 > cw || got.y0 < 0 || got.y1 > b.lh))) && !bad++)
                snprintf(first, sizeof first, "widget %d \"%s\": ink %d..%d x %d..%d, want %d..%d x %d..%d inside %dx%d",
                         i, t, got.x0, got.x1, got.y0, got.y1, want.x0, want.x1, want.y0, want.y1, cw, b.lh);
            moved += raw.x0 != want.x0 || raw.y0 != want.y0;
        }
    }
    PROP("text-inside", bad == 0 && moved > 0, "%ld texts over each metric's domain (2 000 values and none; clock and date at one time): the player's ink box is the README's (anchor moved by the travel, then moved back inside the region past an edge) and lies inside it; %ld were moved back in%s%s",
         cases, moved, bad ? "; first: " : "", bad ? first : "");
    long steps = 0, bands_inc = 0, bands_full = 0;
    bad = walk_incremental(&b, &m, is_rise, &steps, &bands_inc, &bands_full, first, sizeof first);
    PROP("rise-incremental", bad == 0, "%ld steps of a random walk (steps of up to 3, jumps, none, out of range) on the metrics of every rising bar and travelling text: re-encoding only the bands the change ranges mark gives the scan a full render gives (%ld bands encoded against %ld for full renders)%s%s",
         steps, bands_inc, bands_full, bad ? "; first: " : "", bad ? first : "");
    bundle_free(&b);
    return 0;
}

/* -------------------------------------------------------------- sources */

static void write_file(const char *p, const char *text) {
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text)) die(p);
    close(fd);
}

static int widget_of(const struct bundle *b, int metric, int type) {
    for (int i = 0; i < b->nwid; i++) if (b->wid[i].metric == metric && b->wid[i].type == type) return i;
    return -1;
}

static int cmd_sources(const char *dir, const char *paths) {
    char first[256] = "";
    long cases = 0, bad = 0;
    /* 1. the path rule, from the list the builder test reads too */
    FILE *f = fopen(paths, "r");
    if (!f) die(paths);
    char line[512];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        line[strcspn(line, "\n")] = 0;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        int want = !strcmp(line, "ok"), got = source_path_ok(tab + 1);
        cases++;
        if (want != got && !bad++) snprintf(first, sizeof first, "\"%s\": player says %s, list says %s", tab + 1, got ? "ok" : "bad", line);
    }
    fclose(f);
    PROP("source-path-rule", bad == 0 && cases > 20, "%ld paths from tests/inv/source_paths.txt (relative, empty, '.', '..', '//', trailing '/', spaces, control, non-ASCII, 128 bytes): source_path_ok judges each as listed, as the builder does%s%s",
         cases, bad ? "; first: " : "", first);

    /* 2. the reader: texts built from known tokens, the expected number known by construction */
    cases = 0; bad = 0; first[0] = 0;
    static const char *const words[] = {"some", "total", "Inter", "face", "bytes", "x", "MemTotal", "kB", "=", "_", "|", "eth:x"}; /* no word contains a key */
    static const char *const keys[] = {"avg10=", "MemAvailable:", "lo:", "cpu ", "capacity"};
    static const char *const seps[] = {" ", "  ", "\t", "\n", ", ", "/", ":"};
    for (int it = 0; it < 100000; it++) {
        char text[2048], tok[64][32], *p = text;
        int nt = 1 + rnd() % 30, keyat = rnd() % 4 ? (int)(rnd() % nt) : -1, isnum[64];
        const char *key = rnd() % 5 ? keys[rnd() % 5] : "";
        for (int k = 0; k < nt; k++) {
            if (k == keyat && *key) { p += sprintf(p, "%s", key); if (rnd() % 2) p += sprintf(p, "%s", seps[rnd() % 2]); }
            if (rnd() % 2) { /* a number: [-+]digits[.digits], at most 15 digits */
                char *t = tok[k];
                if (rnd() % 6 == 0) *t++ = rnd() % 2 ? '-' : '+';
                int nd = 1 + rnd() % 12, dot = rnd() % 2 ? (int)(rnd() % nd) + 1 : 0;
                for (int d = 0; d < nd; d++) { if (d == dot && dot) *t++ = '.'; *t++ = (char)('0' + rnd() % 10); }
                *t = 0; isnum[k] = 1;
            } else { snprintf(tok[k], sizeof tok[k], "%s", words[rnd() % 12]); isnum[k] = 0; }
            p += sprintf(p, "%s%s", tok[k], seps[rnd() % 7]);
        }
        *p = 0;
        int field = rnd() % 4;
        /* expected: numbers after the key's first occurrence (the key is inserted before token keyat) */
        double want = NAN;
        if (!*key || keyat >= 0) {
            int from = *key ? keyat : 0, seen = 0;
            if (*key && strstr(text, key) != strstr(text, key)) from = 0; /* never */
            for (int k = from; k < nt; k++) if (isnum[k] && seen++ == field) { want = strtod(tok[k], NULL); break; }
        }
        if (*key && keyat < 0) want = NAN; /* the key is not in the text */
        double got = source_number(text, key, field);
        cases++;
        if (!((isnan(want) && isnan(got)) || (!isnan(got) && !memcmp(&want, &got, sizeof got))) && !bad++)
            snprintf(first, sizeof first, "key \"%s\" field %d in \"%.120s\": got %g, want %g", key, field, text, got, want);
    }
    PROP("source-read", bad == 0, "%ld texts of words, numbers and separators with a key placed at a known token (or absent): source_number returns the field-th number after the key's first occurrence, NAN without the key or the number%s%s",
         cases, bad ? "; first: " : "", first);

    /* 3. sampling the fixture's sources from files this test writes */
    static struct bundle b;
    struct metrics m; fixed_metrics(&m);
    if (load_bundle(dir, &b) || prime(&b, &m)) { PROP("source-sample", 0, "bundle did not load"); return 0; }
    char tmp[] = "/tmp/srcXXXXXX", pth[MAX_SOURCES][PATH_MAX];
    if (!mkdtemp(tmp)) die("mkdtemp");
    for (int i = 0; i < b.nsrc; i++) {
        if (b.src[i].fd >= 0) close(b.src[i].fd);
        b.src[i].fd = -1; b.src[i].have = 0;
        snprintf(pth[i], sizeof pth[i], "%s/s%d", tmp, i);
        snprintf(b.src[i].path, sizeof b.src[i].path, "%s", pth[i]);
    }
    /* fixture order: load, pressure, rx, battery, drift */
    enum { LOAD, PRESSURE, RX, BATTERY, DRIFT };
    char t[48], why[512] = ""; int ok = 1;
#define EXPECT(metric, type, want) do { int wi_ = widget_of(&b, M_COUNT + (metric), type); widget_text(&b.wid[wi_], &m, t, sizeof t); \
        if (strcmp(t, want)) { ok = 0; if (!why[0]) snprintf(why, sizeof why, "%s: \"%s\", want \"%s\"", #metric, t, want); } } while (0)
    sample_sources(&b, &m); /* no file yet: every source unavailable */
    EXPECT(LOAD, W_TEXT, "--"); EXPECT(BATTERY, W_TEXT, "no bat"); EXPECT(RX, W_TEXT, "--");
    write_file(pth[LOAD], "99.5 0.58 0.59 1/389 12345\n");            /* clamped to the range [0, 64] */
    write_file(pth[PRESSURE], "some avg10=12.50 avg60=3.00 total=5\n");
    write_file(pth[RX], "Inter-|\n face |\n    lo: 1000 10 0 0 0 0 0 0 1000 10\n  eth0: 7 7\n");
    write_file(pth[BATTERY], "42\n");
    write_file(pth[DRIFT], "1000.5 3000.25\n");                       /* 1000.5 * -0.001 + 50 */
    sample_sources(&b, &m); /* files appear: opened again, read */
    EXPECT(LOAD, W_TEXT, "64.00 load"); EXPECT(PRESSURE, W_TEXT, "13%"); EXPECT(BATTERY, W_TEXT, "42% bat"); EXPECT(DRIFT, W_TEXT, "+49.0");
    EXPECT(RX, W_TEXT, "--"); /* a counter's first reading has no rate yet */
    struct timespec t0 = b.src[RX].prev_t;
    usleep(100000);
    write_file(pth[RX], "    lo: 126000 10 0 0 0 0 0 0 1000 10\n");
    sample_sources(&b, &m);
    struct timespec t1 = b.src[RX].prev_t;
    double dt = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9, want = (126000.0 - 1000.0) / dt * 8e-6;
    if (m.v[M_COUNT + RX] != want) { ok = 0; if (!why[0]) snprintf(why, sizeof why, "rx rate %g, want %g", m.v[M_COUNT + RX], want); }
    write_file(pth[RX], "    lo: 5 10\n"); /* the counter went back (interface reset): 0 */
    sample_sources(&b, &m);
    EXPECT(RX, W_TEXT, "    0.0 Mb/s");
    unlink(pth[BATTERY]); /* the file goes away: the open fd still reads; a new open after an error would not */
    write_file(pth[PRESSURE], "full avg60=1\n"); /* the key is gone */
    sample_sources(&b, &m);
    EXPECT(PRESSURE, W_TEXT, "--");
    for (int i = 0; i < b.nsrc; i++) unlink(pth[i]);
    rmdir(tmp);
    PROP("source-sample", ok, "the sources fixture over files this test writes: absent file -> the widget's missing text, the file appearing -> read on the next sample, key and field, clamp to range, scale and offset, a counter's rate per second (none on its first reading, 0 when it goes back), a key that disappears -> missing%s%s",
         ok ? "" : "; ", why);

    /* 4. a bundle of the previous version is refused, saying so */
    char old[] = "/tmp/oldXXXXXX", pb[PATH_MAX], msg[512] = "";
    if (!mkdtemp(old)) die("mkdtemp");
    size_t n; unsigned char *raw = slurp_at(dir, "panel.bin", &n);
    raw[4] = BUNDLE_VERSION - 1; raw[5] = 0;
    snprintf(pb, sizeof pb, "%s/panel.bin", old);
    int fd = open(pb, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, raw, n) != (ssize_t)n) die(pb);
    close(fd); free(raw);
    int err = tmpfd(), saved = dup(2);
    dup2(err, 2);
    static struct bundle ob;
    int refused = load_bundle(old, &ob) != 0;
    dup2(saved, 2); close(saved);
    ssize_t k = pread(err, msg, sizeof msg - 1, 0);
    msg[k > 0 ? k : 0] = 0; msg[strcspn(msg, "\n")] = 0;
    close(err); unlink(pb); rmdir(old);
    PROP("old-bundle-refused", refused && strstr(msg, "panel.bin has version 5 (this player reads 6; rebuild the theme)"),
         "a version-5 panel.bin is refused: \"%s\"", msg);
    return 0;
}

/* -------------------------------------------------------------- textfmt */

static const char *pick(const char *const *a, size_t n) { return a[rnd() % n]; }
#define PICK(a) pick(a, sizeof a / sizeof *a)

static void gen_numfmt(char *f) {
    static const char *const lit[] = {"x", " ", "%%", "Mb/s", "\xc2\xb0", "up ", "h", "-", "."};
    char *p = f;
    for (int i = rnd() % 3; i > 0; i--) p += sprintf(p, "%s", PICK(lit));
    *p++ = '%';
    for (int i = rnd() % 4; i > 0; i--) *p++ = "-+ #0"[rnd() % 5];
    if (rnd() % 3) { unsigned w = rnd() % (rnd() % 2 ? 10 : 100); if (w) p += sprintf(p, "%u", w); }
    if (rnd() % 3 == 0) { *p++ = '.'; if (rnd() % 4) p += sprintf(p, "%u", rnd() % 10); }
    *p++ = rnd() % 2 ? 'd' : 'f';
    for (int i = rnd() % 3; i > 0; i--) p += sprintf(p, "%s", PICK(lit));
    *p = 0;
}

static double gen_double(void) {
    static const double sp[] = {0.0, -0.0, 0.5, 1.5, 2.5, -2.5, 0.125, 0.375, 9.995, 99.95, 0.05, 1e22, 1e23,
                                9007199254740993.0, 1.7976931348623157e308, 2.2250738585072014e-308, 4.9e-324,
                                123456789.5, 0.0049999999999999999, 37.45, 54.25};
    double v; uint64_t b;
    switch (rnd() % 7) {
    case 0: return ((double)rnd() / 4294967296.0 * 2 - 1) * 1e6;
    case 1: return (rnd() % 2 ? -1 : 1) * (double)(rnd() % 100000) / (double)(1u << (rnd() % 12)); /* binary ties */
    case 2: { double d = 1; for (unsigned i = rnd() % 8; i; i--) d *= 10; return (rnd() % 2 ? -1 : 1) * (double)(rnd() % 10000000) / d; }
    case 3: do { b = (uint64_t)rnd() << 32 | rnd(); memcpy(&v, &b, 8); } while (!isfinite(v)); return v;
    case 4: return sp[rnd() % (sizeof sp / sizeof *sp)];
    case 5: return rnd() % 2 ? INFINITY : rnd() % 2 ? -INFINITY : rnd() % 2 ? NAN : -NAN;
    default: return (double)(int32_t)rnd();
    }
}

static int gen_int(void) {
    switch (rnd() % 4) {
    case 0: return (int32_t)rnd();
    case 1: return (int)(rnd() % 200) - 100;
    case 2: return rnd() % 2 ? INT_MIN : INT_MAX;
    default: return (int)(rnd() % 100000);
    }
}

static void gen_timefmt(char *f) {
    static const char *const lit[] = {" ", ":", "/", "-", "at ", "\xc2\xb0", "%%", "%n", "%t"};
    const char *conv = "aAbBcCdDeFgGhHIjmMprRsStTuUVwWxXyYzZ", *num = "CdegGHIjmMsSuUVwWyY";
    char *p = f;
    for (int i = 1 + rnd() % 4; i > 0; i--) {
        if (rnd() % 3 == 0) { p += sprintf(p, "%s", PICK(lit)); continue; }
        *p++ = '%';
        if (rnd() % 3 == 0) { *p++ = "-_0"[rnd() % 3]; *p++ = num[rnd() % strlen(num)]; }
        else *p++ = conv[rnd() % strlen(conv)];
    }
    *p = 0;
}

static int cmd_textfmt(const char *libc) {
    char name[64], first[256] = "";
    long cases = 0, bad = 0;
    /* 5b60492: a second conversion must never reach the formatter. */
    const char *spec[] = {"%d", "%+.2f", "%04d", "%.f"};
    const char *gap[] = {"", " ", "%%", "%%%%", "%%d"};
    for (size_t i = 0; i < sizeof spec / sizeof *spec; i++)
        for (size_t j = 0; j < sizeof gap / sizeof *gap; j++) {
            char f[64];
            snprintf(f, sizeof f, "%s%s%s", gap[j], spec[i], gap[j]);
            if (tf_num_conv(f) != spec[i][strlen(spec[i]) - 1]) bad++;
            for (size_t k = 0; k < sizeof spec / sizeof *spec; k++) {
                snprintf(f, sizeof f, "%s%s%s", spec[i], gap[j], spec[k]);
                if (tf_num_conv(f) >= 0) bad++;
            }
        }
    snprintf(name, sizeof name, "textfmt-single-conversion-%s", libc);
    PROP(name, !bad, "20 single and 80 double conversions with escaped percents, %ld errors", bad);
    bad = 0;
    /* numbers: tf_number against snprintf, every format the loader accepts */
    for (int i = 0; i < 200000; i++) {
        char f[64], a[128], b[128];
        gen_numfmt(f);
        int conv = tf_num_conv(f);
        if (conv < 0) continue;
        size_t n = rnd() % 4 ? 48 : 1 + rnd() % 64;
        double v = gen_double(); int iv = gen_int();
        memset(a, 'A', sizeof a); memset(b, 'B', sizeof b);
        tf_number(a, n, f, v, iv);
        if (conv == 'd') snprintf(b, n, f, iv); else snprintf(b, n, f, v);
        cases++;
        if (strcmp(a, b) && !bad++)
            snprintf(first, sizeof first, "\"%s\" n=%zu %s: \"%s\" vs \"%s\"", f, n, conv == 'd' ? "int" : "double", a, b);
    }
    snprintf(name, sizeof name, "textfmt-number-%s", libc);
    PROP(name, bad == 0 && cases > 100000, "%ld random widget number formats (flags -+ #0, width, precision, d|f, literals, %%%%) and values (binary and decimal ties, -0, subnormal, huge, inf, nan, INT_MIN): tf_number equals %s snprintf, truncation included%s%s",
         cases, libc, bad ? "; first: " : "", first);
    /* time: tf_time against strftime in several POSIX zones (no tzdata needed) */
    static const char *const zones[] = {"UTC0", "EST5EDT,M3.2.0,M11.1.0", "<-05>5", "IST-5:30", "<+1345>-13:45<+1445>,M9.5.0/2:45,M4.1.0/3:45", "CET-1CEST,M3.5.0,M10.5.0/3"};
    cases = 0; bad = 0; first[0] = 0;
    for (size_t z = 0; z < sizeof zones / sizeof *zones; z++) {
        setenv("TZ", zones[z], 1); tzset();
        for (int i = 0; i < 40000; i++) {
            char f[64], a[128], b[128];
            gen_timefmt(f);
            if (!tf_time_ok(f)) { if (!bad++) snprintf(first, sizeof first, "generated format \"%s\" refused", f); continue; }
            time_t t;
            if (rnd() % 2) t = (time_t)rnd() + (rnd() % 2 ? 0 : 0x80000000LL); /* 1970..2106 */
            else { /* around new year: ISO week edges */
                struct tm s = {0}; s.tm_year = 70 + rnd() % 130; s.tm_mon = rnd() % 2 ? 11 : 0; s.tm_mday = s.tm_mon ? 24 + rnd() % 8 : 1 + rnd() % 8; s.tm_hour = rnd() % 24;
                t = timegm(&s);
            }
            struct tm tm; localtime_r(&t, &tm);
            size_t n = rnd() % 4 ? 48 : 1 + rnd() % 64;
            size_t ra = tf_time(a, n, f, &tm), rb = strftime(b, n, f, &tm);
            cases++;
            if ((ra != rb || (rb && strcmp(a, b))) && !bad++)
                snprintf(first, sizeof first, "TZ=%s t=%lld \"%s\" n=%zu: %zu \"%s\" vs %zu \"%s\"", zones[z], (long long)t, f, n, ra, ra ? a : "", rb, rb ? b : "");
        }
    }
    snprintf(name, sizeof name, "textfmt-time-%s", libc);
    PROP(name, bad == 0, "%ld random clock/date formats (every supported conversion, pad flags - _ 0 on numbers, literals) over 1970..2106 and every new year's week in 1970..2099, in 6 POSIX zones (DST, half and 45-minute offsets): tf_time equals %s strftime (length and text, 0 when it does not fit)%s%s",
         cases, libc, bad ? "; first: " : "", first);
    /* parsing: scan_u64 / parse_int / parse_dec against sscanf %%llu / strtoll / strtod */
    cases = 0; bad = 0; first[0] = 0;
    for (int i = 0; i < 200000; i++) {
        char in[80], *p = in;
        for (int k = rnd() % 3; k > 0; k--) *p++ = " \t\n"[rnd() % 3];
        int kind = rnd() % 3, nd = 1 + rnd() % (kind == 2 ? 15 : 18);
        if (kind && rnd() % 3 == 0) *p++ = rnd() % 2 ? '-' : '+';
        int dot = kind == 2 && rnd() % 2 ? (int)(rnd() % (nd + 1)) : -1;
        for (int k = 0; k < nd; k++) { if (k == dot) *p++ = '.'; *p++ = (char)('0' + rnd() % 10); }
        if (kind == 2 && rnd() % 20 == 0) { p = in; p += sprintf(p, "%snan", rnd() % 2 ? "-" : ""); }
        p += sprintf(p, "%s", rnd() % 2 ? " 12" : rnd() % 2 ? ":x" : "");
        *p = 0;
        int ok = 1;
        if (kind == 0) {
            unsigned long long x = 0, y = 0;
            const char *e = scan_u64(in, &x);
            int r = sscanf(in, "%llu", &y);
            ok = (e != NULL) == (r == 1) && (!e || x == y);
        } else if (kind == 1) {
            const char *e; char *e2;
            long long x = parse_int(in, &e), y = strtoll(in, &e2, 10);
            ok = x == y && e == e2;
        } else {
            const char *e; char *e2;
            double x = parse_dec(in, &e), y = strtod(in, &e2);
            ok = e == e2 && ((isnan(x) && isnan(y)) || !memcmp(&x, &y, sizeof x));
        }
        cases++;
        if (!ok && !bad++) snprintf(first, sizeof first, "kind %d \"%s\"", kind, in);
    }
    snprintf(name, sizeof name, "parse-numbers-%s", libc);
    PROP(name, bad == 0, "%ld procfs-style numbers (whitespace, sign, up to 18 digits; decimals up to 15 digits, nan; trailing text): scan_u64, parse_int and parse_dec equal %s sscanf %%llu, strtoll and strtod (value, bits and end)%s%s",
         cases, libc, bad ? "; first: " : "", first);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc >= 3 && !strcmp(argv[1], "jpeg")) cmd_jpeg(argv[2]);
    else if (argc >= 2 && !strcmp(argv[1], "splice")) cmd_splice();
    else if (argc >= 3 && !strcmp(argv[1], "anim")) cmd_anim(argv[2]);
    else if (argc >= 3 && !strcmp(argv[1], "text")) cmd_text(argv[2]);
    else if (argc >= 3 && !strcmp(argv[1], "size")) { if (argc >= 4) prop_suffix = argv[3]; cmd_size(argv[2]); }
    else if (argc >= 2 && !strcmp(argv[1], "sample")) cmd_sample();
    else if (argc >= 2 && !strcmp(argv[1], "envelope")) cmd_envelope();
    else if (argc >= 3 && !strcmp(argv[1], "textfmt")) cmd_textfmt(argv[2]);
    else if (argc >= 4 && !strcmp(argv[1], "sources")) cmd_sources(argv[2], argv[3]);
    else if (argc >= 4 && !strcmp(argv[1], "frame")) return cmd_frame(argv[2], argv[3]);
    else if (argc >= 3 && !strcmp(argv[1], "decode")) { /* FILE: width height warnings, for panel_tty.py */
        size_t n; unsigned char *j = readf(argv[2], &n), *img; unsigned w = 0, h = 0;
        int warn = decode(j, n, &img, &w, &h);
        printf("%u %u %d\n", w, h, warn);
        free(j); free(img);
    }
    else if (argc >= 4 && !strcmp(argv[1], "orient")) { prop_suffix = argv[3]; cmd_orient(argv[2], argc - 4, argv + 4); }
    else if (argc >= 5 && !strcmp(argv[1], "fuzz")) cmd_fuzz(argv[2], atol(argv[3]), (unsigned)atoi(argv[4]));
    else if (argc >= 3 && !strcmp(argv[1], "marks")) cmd_marks(argv[2]);
    else if (argc >= 3 && !strcmp(argv[1], "rise")) cmd_rise(argv[2]);
    else if (argc >= 3 && !strcmp(argv[1], "orbit")) cmd_orbit(argv[2]);
    else if (argc >= 4 && !strcmp(argv[1], "graph")) { if (argc >= 5) prop_suffix = argv[4]; cmd_graph(argv[2], argv[3]); }
    else { fprintf(stderr, "usage: see the header\n"); return 2; }
    return failures ? 1 : 0;
}
