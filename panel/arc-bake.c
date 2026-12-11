/*
 * arc-bake: build-machine tool that turns decoded video frames into an
 * animation strips file (ARCS) for one arc-panel region.
 *
 *   arc-bake OUT --start-row N [--quality Q] FRAME.jpg...
 *
 * Each landscape frame (width x 1080, width a multiple of 16) is encoded as a
 * framebuffer strip with libjpeg (ISLOW, Q, 4:2:0, one restart interval per
 * MCU row), its restart markers renumbered for the region's position, and the
 * scans concatenated behind a table of offsets and one shared JPEG header.
 * It shares the strip helpers with the player (the file is included); only
 * this tool links the JPEG decoder.
 */
#include <stdio.h> /* the player itself links no stdio; this tool does */
#define main arc_panel_main
#include "arc-panel.c"
#undef main
#include <jpeglib.h>

/* Header = SOI..end of SOS; scan = entropy data up to (not including) EOI. */
static int split_jpeg(const unsigned char *j, size_t n, size_t *hl, size_t *sl) {
    size_t i = 2;
    while (i + 4 <= n) {
        if (j[i] != 0xFF) return -1;
        unsigned m = j[i + 1], len = (j[i + 2] << 8) | j[i + 3];
        i += 2 + len;
        if (m == 0xDA) {
            if (n < 2 || j[n - 2] != 0xFF || j[n - 1] != 0xD9 || i > n - 2) return -1;
            *hl = i; *sl = n - 2 - i;
            return 0;
        }
    }
    return -1;
}

/* Give the k-th restart marker of a scan the global index first+k (mod 8). */
static void renumber(unsigned char *s, size_t n, unsigned first) {
    unsigned k = first;
    for (size_t i = 0; i + 1 < n; i++) {
        if (s[i] != 0xFF) continue;
        unsigned char m = s[i + 1];
        if (m >= 0xD0 && m <= 0xD7) { s[i + 1] = 0xD0 + (k++ & 7); i++; }
        else if (m == 0x00) i++;
    }
}

/* libjpeg's encoder: bakes the strips, and is the reference the tests hold
 * jpegenc.h to (tests/inv/panel_props.c includes this file). */
struct fixed_dest { struct jpeg_destination_mgr pub; unsigned char *buf; size_t cap, len; int overflow; };
static unsigned char spill[4096];
static void d_init(j_compress_ptr c) {
    struct fixed_dest *d = (struct fixed_dest *)c->dest;
    d->pub.next_output_byte = d->buf; d->pub.free_in_buffer = d->cap; d->overflow = 0;
}
static boolean d_empty(j_compress_ptr c) {
    struct fixed_dest *d = (struct fixed_dest *)c->dest;
    d->overflow = 1; /* keep libjpeg going into a scratch area; caller rejects the result */
    d->pub.next_output_byte = spill; d->pub.free_in_buffer = sizeof spill;
    return TRUE;
}
static void d_term(j_compress_ptr c) {
    struct fixed_dest *d = (struct fixed_dest *)c->dest;
    d->len = d->overflow ? 0 : d->cap - d->pub.free_in_buffer;
}

static struct jpeg_compress_struct lenc;
static struct jpeg_error_mgr enc_err;
static struct fixed_dest enc_dest;
static unsigned char row[FB_W * 3];
static int enc_quality = -1;

static void encoder_setup(int quality) {
    if (enc_quality < 0) {
        lenc.err = jpeg_std_error(&enc_err);
        jpeg_create_compress(&lenc);
        enc_dest.pub.init_destination = d_init;
        enc_dest.pub.empty_output_buffer = d_empty;
        enc_dest.pub.term_destination = d_term;
        lenc.dest = &enc_dest.pub;
        lenc.image_width = FB_W;
        lenc.image_height = 16;
        lenc.input_components = 3;
        lenc.in_color_space = JCS_RGB;
        jpeg_set_defaults(&lenc);
    }
    if (quality != enc_quality) {
        jpeg_set_quality(&lenc, quality, TRUE);
        lenc.restart_in_rows = 1;
        lenc.optimize_coding = FALSE;
        lenc.dct_method = JDCT_ISLOW;
        enc_quality = quality;
    }
}

/* Encode a landscape (lw x LAND_H) RGB image as a strip of lw framebuffer rows:
 * framebuffer (x', y') = landscape (y', LAND_H-1-x'). Returns bytes or 0 on overflow. */
static size_t encode_strip(const unsigned char *land, int lw, unsigned char *out, size_t cap) {
    enc_dest.buf = out; enc_dest.cap = cap;
    lenc.image_height = lw;
    jpeg_start_compress(&lenc, TRUE);
    while (lenc.next_scanline < (unsigned)lw) {
        unsigned y = lenc.next_scanline;
        for (unsigned x = 0; x < FB_W; x++) {
            const unsigned char *p = land + ((size_t)(LAND_H - 1 - x) * lw + y) * 3;
            row[x * 3] = p[0]; row[x * 3 + 1] = p[1]; row[x * 3 + 2] = p[2];
        }
        JSAMPROW r = row;
        jpeg_write_scanlines(&lenc, &r, 1);
    }
    jpeg_finish_compress(&lenc);
    return enc_dest.len;
}

#ifndef ARC_BAKE_NO_MAIN
static int bake(int argc, char **argv) {
    if (argc < 5 || strcmp(argv[2], "--start-row")) { fprintf(stderr, "usage: arc-bake OUT --start-row N [--quality Q] FRAME...\n"); return 2; }
    const char *out = argv[1];
    unsigned start_row = (unsigned)atoi(argv[3]);
    int quality = 85;
    int first = 4;
    if (argc > 6 && !strcmp(argv[4], "--quality")) { quality = atoi(argv[5]); first = 6; }
    int nframes = argc - first;
    char **paths = argv + first;
    encoder_setup(quality);

    struct jpeg_decompress_struct dec;
    struct jpeg_error_mgr derr;
    dec.err = jpeg_std_error(&derr);
    jpeg_create_decompress(&dec);

    unsigned char *land = NULL, *jbuf = malloc(MAX_FRAME);
    int lw = 0;
    uint32_t *offs = calloc(nframes + 1, 4);
    unsigned char hdr0[HDR_CAP];
    size_t hdr0_len = 0, max_scan = 0;
    FILE *f = fopen(out, "wb");
    if (!f) die(out);
    uint32_t count = nframes;
    uint16_t sr = start_row, rows = 0;
    long table_at = 4 + 4 + 2 + 2;
    long hdr_at = table_at + 4L * (nframes + 1);
    uint32_t pos = hdr_at + 4 + HDR_CAP;
    fseek(f, pos, SEEK_SET);

    for (int k = 0; k < nframes; k++) {
        FILE *in = fopen(paths[k], "rb");
        if (!in) die(paths[k]);
        jpeg_stdio_src(&dec, in);
        jpeg_read_header(&dec, TRUE);
        dec.out_color_space = JCS_RGB;
        jpeg_start_decompress(&dec);
        if (!land) {
            lw = dec.output_width;
            if (dec.output_height != LAND_H || lw % 16) { fprintf(stderr, "%s: need width%%16==0, height %d\n", paths[k], LAND_H); return 1; }
            land = malloc((size_t)lw * LAND_H * 3);
            rows = lw / 16;
        } else if ((int)dec.output_width != lw || dec.output_height != LAND_H) { fprintf(stderr, "%s: size differs\n", paths[k]); return 1; }
        while (dec.output_scanline < LAND_H) {
            JSAMPROW r = land + (size_t)dec.output_scanline * lw * 3;
            jpeg_read_scanlines(&dec, &r, 1);
        }
        jpeg_finish_decompress(&dec);
        fclose(in);
        size_t n = encode_strip(land, lw, jbuf, MAX_FRAME), hl, sl;
        if (!n || split_jpeg(jbuf, n, &hl, &sl) || hl > HDR_CAP) { fprintf(stderr, "bad strip %d\n", k); return 1; }
        if (!hdr0_len) { memcpy(hdr0, jbuf, hl); hdr0_len = hl; }
        else if (hl != hdr0_len || memcmp(hdr0, jbuf, hl)) { fprintf(stderr, "header differs at frame %d\n", k); return 1; }
        renumber(jbuf + hl, sl, start_row);
        offs[k] = pos;
        fwrite(jbuf + hl, 1, sl, f);
        pos += sl;
        if (sl > max_scan) max_scan = sl;
    }
    offs[nframes] = pos;
    fseek(f, 0, SEEK_SET);
    fwrite("ARCS", 1, 4, f);
    fwrite(&count, 4, 1, f);
    fwrite(&sr, 2, 1, f);
    fwrite(&rows, 2, 1, f);
    fwrite(offs, 4, nframes + 1, f);
    uint32_t hl32 = hdr0_len;
    fwrite(&hl32, 4, 1, f);
    unsigned char pad[HDR_CAP] = {0};
    memcpy(pad, hdr0, hdr0_len);
    fwrite(pad, 1, HDR_CAP, f);
    fclose(f);
    printf("{\"frames\":%d,\"rows\":%u,\"start_row\":%u,\"header\":%zu,\"max_scan\":%zu,\"bytes\":%u}\n",
           nframes, rows, start_row, hdr0_len, max_scan, pos);
    return 0;
}

int main(int argc, char **argv) { return bake(argc, argv); }
#endif
