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
#define main arc_panel_main
#include "arc-panel.c"
#undef main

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
