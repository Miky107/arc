/*
 * jpegenc.h: the baseline JPEG encoder arc-panel uses for its stats strips,
 * written to give byte for byte what libjpeg-turbo gives for arc-panel's one
 * setting, so strips it encodes splice with strips baked by libjpeg:
 *
 *   RGB rows of any width up to JE_W_MAX, YCbCr 4:2:0 (h2v2), ISLOW integer DCT, quality Q
 *   tables (jpeg_set_quality(Q, force_baseline)), the standard Huffman tables,
 *   restart_in_rows = 1 (one restart interval per MCU row), JFIF APP0.
 *
 * Each step copies libjpeg-turbo 2.1.5's arithmetic (file and function named at
 * each step); its SIMD paths are bit-exact with those C functions. A band is
 * one MCU row (16 rows, fewer in the last band when the height is not a
 * multiple of 16): with one restart interval per MCU row every band is an
 * independent entropy-coded segment, so the caller can encode, cache and
 * splice bands one at a time. The right and bottom edges follow libjpeg:
 * replicated samples, and dummy blocks that repeat a DC with no AC. tests/inv/panel_props.c (`jpeg`) checks the
 * bytes against libjpeg on random and adversarial images.
 */
#ifndef ARC_JPEGENC_H
#define ARC_JPEGENC_H
#include <stdint.h>
#include <string.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#define JE_W_MAX 2400                        /* samples per row, at most */
#define JE_MCUS(w) (((unsigned)(w) + 15) / 16) /* MCUs per row: the last may be partly outside */

struct je_huff { uint16_t code[256]; uint8_t size[256]; };

struct je {
    int quality;
    uint8_t qval[2][64];                    /* natural order, baseline-limited */
    uint16_t recip[2][64], corr[2][64];     /* jcdctmgr.c compute_reciprocal() */
    uint16_t scale[2][64];                  /* 2^(32 - r): the shift by r as a second high multiply */
    uint8_t shift[2][64];                   /* r: product >> r */
    struct je_huff dc[2], ac[2];
};

static const uint8_t je_zigzag[64] = { /* jpeg_natural_order: zigzag index -> natural index */
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

static const uint8_t je_std_q[2][64] = { /* jcparam.c std_{luminance,chrominance}_quant_tbl, natural order */
    {16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
     18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99},
    {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
     99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99}};

/* jstdhuff.c: bits[1..16] then values, for DC luma, AC luma, DC chroma, AC chroma */
static const uint8_t je_bits[4][16] = {
    {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0},
    {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d},
    {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0},
    {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77}};
static const uint8_t je_dc_vals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t je_ac_vals[2][162] = {
    {0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81,
     0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18,
     0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
     0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75,
     0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
     0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
     0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5,
     0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa},
    {0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08,
     0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25,
     0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47,
     0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74,
     0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
     0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba,
     0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4,
     0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa}};

static const uint8_t *je_vals(int t) { return t == 0 || t == 2 ? je_dc_vals : je_ac_vals[t == 3]; }

/* jchuff.c jpeg_make_c_derived_tbl(), figures C.1-C.3 */
static void je_derive(struct je_huff *h, const uint8_t *bits, const uint8_t *vals) {
    memset(h, 0, sizeof *h);
    unsigned code = 0, p = 0;
    for (int l = 1; l <= 16; l++) {
        for (int i = 0; i < bits[l - 1]; i++, p++) { h->code[vals[p]] = (uint16_t)code++; h->size[vals[p]] = (uint8_t)l; }
        code <<= 1;
    }
}

/* jcparam.c jpeg_set_quality(q, TRUE) and jcdctmgr.c compute_reciprocal(quantval << 3) */
static void je_setup(struct je *e, int quality) {
    if (e->quality == quality) return;
    int q = quality <= 0 ? 1 : quality > 100 ? 100 : quality;
    int scale = q < 50 ? 5000 / q : 200 - q * 2;
    for (int t = 0; t < 2; t++)
        for (int i = 0; i < 64; i++) {
            long v = ((long)je_std_q[t][i] * scale + 50) / 100;
            v = v <= 0 ? 1 : v > 255 ? 255 : v;
            e->qval[t][i] = (uint8_t)v;
            unsigned d = (unsigned)v << 3, b = 31 - (unsigned)__builtin_clz(d), r = 16 + b;
            uint32_t fq = (uint32_t)((1u << r) / d), fr = (1u << r) % d, c = d / 2;
            if (fr == 0) { fq >>= 1; r--; }
            else if (fr <= d / 2) c++;
            else fq++;
            e->recip[t][i] = (uint16_t)fq; e->corr[t][i] = (uint16_t)c; e->shift[t][i] = (uint8_t)r;
            e->scale[t][i] = (uint16_t)(1u << (32 - r)); /* r >= 18 (d >= 8), so it fits */
        }
    for (int t = 0; t < 2; t++) {
        je_derive(&e->dc[t], je_bits[2 * t], je_vals(2 * t));
        je_derive(&e->ac[t], je_bits[2 * t + 1], je_vals(2 * t + 1));
    }
    e->quality = quality;
}

/* jcmarker.c: SOI, JFIF APP0, DQT 0 and 1, SOF0, DHT (DC0 AC0 DC1 AC1), DRI, SOS.
 * Returns the header length. */
static size_t je_header(const struct je *e, unsigned char *o, unsigned width, unsigned height) {
    unsigned char *p = o;
    static const unsigned char soi_app0[] = {0xFF, 0xD8, 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0};
    memcpy(p, soi_app0, sizeof soi_app0); p += sizeof soi_app0;
    for (int t = 0; t < 2; t++) {
        *p++ = 0xFF; *p++ = 0xDB; *p++ = 0; *p++ = 67; *p++ = (unsigned char)t;
        for (int k = 0; k < 64; k++) *p++ = e->qval[t][je_zigzag[k]];
    }
    const unsigned char sof[] = {0xFF, 0xC0, 0, 17, 8, height >> 8, height & 0xFF, width >> 8, width & 0xFF, 3,
                                 1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1};
    memcpy(p, sof, sizeof sof); p += sizeof sof;
    for (int t = 0; t < 4; t++) {
        int n = 0;
        for (int l = 0; l < 16; l++) n += je_bits[t][l];
        unsigned len = 2 + 1 + 16 + n;
        *p++ = 0xFF; *p++ = 0xC4; *p++ = len >> 8; *p++ = len & 0xFF;
        *p++ = (unsigned char)((t & 1) << 4 | t >> 1);
        memcpy(p, je_bits[t], 16); p += 16;
        memcpy(p, je_vals(t), n); p += n;
    }
    const unsigned char dri_sos[] = {0xFF, 0xDD, 0, 4, JE_MCUS(width) >> 8, JE_MCUS(width) & 0xFF,
                                     0xFF, 0xDA, 0, 12, 3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0};
    memcpy(p, dri_sos, sizeof dri_sos); p += sizeof dri_sos;
    return (size_t)(p - o);
}

/* ---------------------------------------------------------------- per block */

/* jfdctint.c jpeg_fdct_islow(): CONST_BITS 13, PASS1_BITS 2, input = sample - 128 */
#define JE_DESCALE(x, n) (((x) + (1 << ((n) - 1))) >> (n))
static void je_fdct(int32_t *d) {
    for (int i = 0; i < 64; i += 8) {
        int32_t *p = d + i;
        int32_t t0 = p[0] + p[7], t7 = p[0] - p[7], t1 = p[1] + p[6], t6 = p[1] - p[6];
        int32_t t2 = p[2] + p[5], t5 = p[2] - p[5], t3 = p[3] + p[4], t4 = p[3] - p[4];
        int32_t t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;
        p[0] = (t10 + t11) * 4;
        p[4] = (t10 - t11) * 4;
        int32_t z1 = (t12 + t13) * 4433;
        p[2] = JE_DESCALE(z1 + t13 * 6270, 11);
        p[6] = JE_DESCALE(z1 - t12 * 15137, 11);
        z1 = t4 + t7; int32_t z2 = t5 + t6, z3 = t4 + t6, z4 = t5 + t7, z5 = (z3 + z4) * 9633;
        t4 *= 2446; t5 *= 16819; t6 *= 25172; t7 *= 12299;
        z1 *= -7373; z2 *= -20995; z3 *= -16069; z4 *= -3196;
        z3 += z5; z4 += z5;
        p[7] = JE_DESCALE(t4 + z1 + z3, 11);
        p[5] = JE_DESCALE(t5 + z2 + z4, 11);
        p[3] = JE_DESCALE(t6 + z2 + z3, 11);
        p[1] = JE_DESCALE(t7 + z1 + z4, 11);
    }
    for (int i = 0; i < 8; i++) {
        int32_t *p = d + i;
        int32_t t0 = p[0] + p[56], t7 = p[0] - p[56], t1 = p[8] + p[48], t6 = p[8] - p[48];
        int32_t t2 = p[16] + p[40], t5 = p[16] - p[40], t3 = p[24] + p[32], t4 = p[24] - p[32];
        int32_t t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;
        p[0] = JE_DESCALE(t10 + t11, 2);
        p[32] = JE_DESCALE(t10 - t11, 2);
        int32_t z1 = (t12 + t13) * 4433;
        p[16] = JE_DESCALE(z1 + t13 * 6270, 15);
        p[48] = JE_DESCALE(z1 - t12 * 15137, 15);
        z1 = t4 + t7; int32_t z2 = t5 + t6, z3 = t4 + t6, z4 = t5 + t7, z5 = (z3 + z4) * 9633;
        t4 *= 2446; t5 *= 16819; t6 *= 25172; t7 *= 12299;
        z1 *= -7373; z2 *= -20995; z3 *= -16069; z4 *= -3196;
        z3 += z5; z4 += z5;
        p[56] = JE_DESCALE(t4 + z1 + z3, 15);
        p[40] = JE_DESCALE(t5 + z2 + z4, 15);
        p[24] = JE_DESCALE(t6 + z2 + z3, 15);
        p[8] = JE_DESCALE(t7 + z1 + z4, 15);
    }
}

/* jcdctmgr.c quantize() in the form of jsimd_quantize (jquanti-sse2.asm):
 * |x| + corr, high 16 bits of the product with recip, high 16 bits of that times
 * 2^(32-r), sign restored. floor(floor(P / 2^16) * 2^(32-r) / 2^16) = floor(P / 2^r),
 * so this equals the C quantize()'s P >> r; |x| + corr < 2^16 and every DCT output
 * fits 16 bits (|x| <= 8192), so packssdw does not saturate.
 * The C form's per-coefficient variable shift kept GCC's loop scalar, and with
 * 16-bit lanes GCC still widened the second multiply to pmuludq plus shuffles
 * (objdump, see docs/players-small.md): SSE2 intrinsics give the 2 x pmulhuw. */
#if defined(__SSE2__)
static void je_quant(const struct je *e, int t, const int32_t *restrict d, int16_t *restrict q) {
    for (int i = 0; i < 64; i += 8) {
        __m128i x = _mm_packs_epi32(_mm_loadu_si128((const __m128i *)(d + i)), _mm_loadu_si128((const __m128i *)(d + i + 4)));
        __m128i sg = _mm_srai_epi16(x, 15);
        __m128i a = _mm_sub_epi16(_mm_xor_si128(x, sg), sg);
        a = _mm_add_epi16(a, _mm_loadu_si128((const __m128i *)(e->corr[t] + i)));
        a = _mm_mulhi_epu16(a, _mm_loadu_si128((const __m128i *)(e->recip[t] + i)));
        a = _mm_mulhi_epu16(a, _mm_loadu_si128((const __m128i *)(e->scale[t] + i)));
        _mm_storeu_si128((__m128i *)(q + i), _mm_sub_epi16(_mm_xor_si128(a, sg), sg));
    }
}
#else
static void je_quant(const struct je *e, int t, const int32_t *restrict d, int16_t *restrict q) {
    for (int i = 0; i < 64; i++) {
        int32_t x = d[i], a = x < 0 ? -x : x;
        int32_t v = (int32_t)(((uint32_t)(a + e->corr[t][i]) * e->recip[t][i]) >> e->shift[t][i]);
        q[i] = (int16_t)(x < 0 ? -v : v);
    }
}
#endif

/* ------------------------------------------------------------- entropy */

struct je_bits { uint64_t acc; int n; unsigned char *p, *end; };

/* Append `size` bits; bytes leave once 32 are pending (a call adds at most 16 + 11 = 27).
 * 0xFF bytes are stuffed with 0x00. Room is the caller's (JE_SLACK). */
static inline void je_put(struct je_bits *w, uint32_t bits, int size) {
    w->acc = (w->acc << size) | bits;
    w->n += size;
    if (w->n >= 32) {
        for (int k = 0; k < 4; k++) {
            w->n -= 8;
            unsigned char c = (unsigned char)(w->acc >> w->n);
            *w->p++ = c;
            if (c == 0xFF) *w->p++ = 0;
        }
    }
}

/* jchuff.c flush_bits(): whole bytes, then the partial byte padded with ones. */
static void je_flush(struct je_bits *w) {
    while (w->n >= 8) {
        w->n -= 8;
        unsigned char c = (unsigned char)(w->acc >> w->n);
        *w->p++ = c;
        if (c == 0xFF) *w->p++ = 0;
    }
    if (w->n) {
        unsigned char c = (unsigned char)((w->acc << (8 - w->n)) | (0xFF >> w->n));
        *w->p++ = c;
        if (c == 0xFF) *w->p++ = 0;
    }
    w->n = 0; w->acc = 0;
}

static inline int je_nbits(int32_t a) { return a ? 32 - __builtin_clz((uint32_t)a) : 0; }

/* jchuff.c encode_one_block(): DC difference, then AC run lengths in zigzag order. */
static void je_block(struct je_bits *w, const int16_t *q, int *last_dc, const struct je_huff *dc, const struct je_huff *ac) {
    int32_t t = q[0] - *last_dc, a = t < 0 ? -t : t;
    int nb = je_nbits(a);
    *last_dc = q[0];
    je_put(w, dc->code[nb], dc->size[nb]);
    if (nb) je_put(w, (uint32_t)(t < 0 ? t - 1 : t) & ((1u << nb) - 1), nb);
    int r = 0;
    for (int k = 1; k < 64; k++) {
        int32_t v = q[je_zigzag[k]];
        if (!v) { r++; continue; }
        int32_t m = v < 0 ? -v : v;
        int n = je_nbits(m);
        while (r > 15) { je_put(w, ac->code[0xF0], ac->size[0xF0]); r -= 16; }
        int s = (r << 4) | n;
        je_put(w, ac->code[s], ac->size[s]);
        je_put(w, (uint32_t)(v < 0 ? v - 1 : v) & ((1u << n) - 1), n);
        r = 0;
    }
    if (r) je_put(w, ac->code[0], ac->size[0]);
}

/* ---------------------------------------------------------------- bands */

/* jccolor.c rgb_ycc_convert(): SCALEBITS 16, FIX(x) = (int)(x * 65536 + 0.5) */
#define JE_FIX(x) ((int32_t)((x) * 65536 + 0.5))

/* An MCU is 6 blocks; a block emits at most 9 + 11 + 63 x (16 + 10) bits < 210
 * bytes, twice that with 0xFF stuffing: out must have JE_SLACK bytes beyond cap. */
#define JE_SLACK (6 * 420 + 16)

/* A block whose 64 samples are all v: ISLOW gives 64 (v - 128) for DC and exactly 0
 * for every AC term (each DESCALE adds half its divisor to 0 and shifts it out),
 * and quantize() maps 0 to 0 (corr * recip < 2^r). So the DCT is skipped and the
 * block coded as its DC and an end-of-block: the bytes are the same. */
static inline int16_t je_qdc(const struct je *e, int t, int v) {
    int32_t x = 64 * (v - 128), a = x < 0 ? -x : x;
    int32_t q = (int32_t)(((uint32_t)(a + e->corr[t][0]) * e->recip[t][0]) >> e->shift[t][0]);
    return (int16_t)(x < 0 ? -q : q);
}

static inline void je_dc_block(struct je_bits *w, int16_t q0, int *last_dc, const struct je_huff *dc, const struct je_huff *ac) {
    int32_t t = q0 - *last_dc, a = t < 0 ? -t : t;
    int nb = je_nbits(a);
    *last_dc = q0;
    je_put(w, dc->code[nb], dc->size[nb]);
    if (nb) je_put(w, (uint32_t)(t < 0 ? t - 1 : t) & ((1u << nb) - 1), nb);
    je_put(w, ac->code[0], ac->size[0]);
}

static inline int je_y(int R, int G, int B) { return (JE_FIX(0.29900) * R + JE_FIX(0.58700) * G + JE_FIX(0.11400) * B + 32768) >> 16; }
static inline int je_cb(int R, int G, int B) { return (-JE_FIX(0.16874) * R - JE_FIX(0.33126) * G + JE_FIX(0.50000) * B + (128 << 16) + 32767) >> 16; }
static inline int je_cr(int R, int G, int B) { return (JE_FIX(0.50000) * R - JE_FIX(0.41869) * G - JE_FIX(0.08131) * B + (128 << 16) + 32767) >> 16; }

/* One row of an MCU, 16 pixels: Y, Cb, Cr as int32. Scalar, GCC keeps 7 imul and
 * ~25 instructions per pixel (no 32-bit vector multiply in SSE2). The SSE2 form
 * is jccolext-sse2's: pmaddwd on (R,G) and (B,G) pairs with 16-bit constants,
 * FIX(0.587) = 38470 split as 22086 + 16384, and x 0.5 = FIX(0.5) as a shift by
 * 15 (x 32768). Integer identities, so the same values as the scalar form. */
#if defined(__SSE2__)
static inline void je_conv(const unsigned char *px, int32_t *y, int32_t *cb, int32_t *cr) {
    int16_t R[16], G[16], B[16];
    for (int c = 0; c < 16; c++) { R[c] = px[c * 3]; G[c] = px[c * 3 + 1]; B[c] = px[c * 3 + 2]; }
    const __m128i kyrg = _mm_set1_epi32(19595 | 22086 << 16), kybg = _mm_set1_epi32(7471 | 16384 << 16);
    const __m128i kcb = _mm_set1_epi32((uint16_t)-11059 | (uint32_t)(uint16_t)-21709 << 16);
    const __m128i kcr = _mm_set1_epi32((uint16_t)-27439 | (uint32_t)(uint16_t)-5329 << 16);
    const __m128i half = _mm_set1_epi32(32768), off = _mm_set1_epi32((128 << 16) + 32767), z = _mm_setzero_si128();
    for (int c = 0; c < 16; c += 8) {
        __m128i r = _mm_loadu_si128((const __m128i *)(R + c)), g = _mm_loadu_si128((const __m128i *)(G + c)),
                b = _mm_loadu_si128((const __m128i *)(B + c));
        for (int h = 0; h < 2; h++) {
            __m128i rg = h ? _mm_unpackhi_epi16(r, g) : _mm_unpacklo_epi16(r, g);
            __m128i bg = h ? _mm_unpackhi_epi16(b, g) : _mm_unpacklo_epi16(b, g);
            __m128i gb = h ? _mm_unpackhi_epi16(g, b) : _mm_unpacklo_epi16(g, b);
            __m128i r32 = h ? _mm_unpackhi_epi16(r, z) : _mm_unpacklo_epi16(r, z);
            __m128i b32 = h ? _mm_unpackhi_epi16(b, z) : _mm_unpacklo_epi16(b, z);
            __m128i vy = _mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(rg, kyrg), _mm_madd_epi16(bg, kybg)), half);
            __m128i vb = _mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(rg, kcb), _mm_slli_epi32(b32, 15)), off);
            __m128i vr = _mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(gb, kcr), _mm_slli_epi32(r32, 15)), off);
            _mm_storeu_si128((__m128i *)(y + c + 4 * h), _mm_srai_epi32(vy, 16));
            _mm_storeu_si128((__m128i *)(cb + c + 4 * h), _mm_srai_epi32(vb, 16));
            _mm_storeu_si128((__m128i *)(cr + c + 4 * h), _mm_srai_epi32(vr, 16));
        }
    }
}
#else
static inline void je_conv(const unsigned char *px, int32_t *y, int32_t *cb, int32_t *cr) {
    for (int c = 0; c < 16; c++) {
        int R = px[c * 3], G = px[c * 3 + 1], B = px[c * 3 + 2];
        y[c] = je_y(R, G, B); cb[c] = je_cb(R, G, B); cr[c] = je_cr(R, G, B);
    }
}
#endif

/* All 64 values equal? */
static inline int je_flat(const int32_t *d) {
    int32_t v = d[0], x = 0;
    for (int i = 1; i < 64; i++) x |= d[i] ^ v;
    return !x;
}

/* Encode one band: `rows` (1..16) rows of `width` RGB pixels (row stride
 * width * 3) as one MCU row with fresh DC predictions, flushed (restart marker
 * left to the caller). Fewer than 16 rows is the image's last band. Returns the
 * bytes written to out, or 0 if they exceed cap (out has room for cap +
 * JE_SLACK, so the check is exact and nothing is written past it). */
static size_t je_band(const struct je *e, const unsigned char *rgb, unsigned width, int rows, unsigned char *out, size_t cap) {
    struct je_bits w = {0, 0, out, out + cap};
    int dc[3] = {0, 0, 0};
    const size_t stride = (size_t)width * 3;
    /* bottom edge (jcprepct.c): the colour rows are padded to a whole row group (2)
     * by repeating the last row, then each component to the MCU height by repeating
     * its last row; Y block rows past the image are dummies (jccoefct.c) */
    const int rows_c = rows + (rows & 1), crows = rows_c / 2, ydummy = rows <= 8;
    for (unsigned m = 0; m < JE_MCUS(width); m++) {
        if (w.p > w.end) return 0;
        unsigned x0 = m * 16, cols = width - x0 < 16 ? width - x0 : 16; /* fewer in a last, partial MCU */
        /* one colour over the whole MCU (most of a stats background): no conversion,
         * downsampling or DCT; the padding repeats edge samples and dummy blocks
         * repeat the DC before them, so they agree */
        const unsigned char *p0 = rgb + (size_t)x0 * 3;
        /* a row is one colour iff it equals itself shifted by a pixel; then every row
         * must equal the first. Constant lengths for a full MCU let GCC inline the
         * compares (16-byte loads and pcmpeqb) instead of calling musl's memcmp. */
        int flat;
        if (cols == 16) {
            flat = !memcmp(p0, p0 + 3, 45);
            for (int r = 1; r < rows && flat; r++) flat = !memcmp(p0 + r * stride, p0, 48);
        } else {
            flat = cols == 1 || !memcmp(p0, p0 + 3, (cols - 1) * 3);
            for (int r = 1; r < rows && flat; r++) flat = !memcmp(p0 + r * stride, p0, cols * 3);
        }
        if (flat) {
            int16_t qy = je_qdc(e, 0, je_y(p0[0], p0[1], p0[2]));
            for (int k = 0; k < 4; k++) je_dc_block(&w, qy, &dc[0], &e->dc[0], &e->ac[0]);
            je_dc_block(&w, je_qdc(e, 1, je_cb(p0[0], p0[1], p0[2])), &dc[1], &e->dc[1], &e->ac[1]);
            je_dc_block(&w, je_qdc(e, 1, je_cr(p0[0], p0[1], p0[2])), &dc[2], &e->dc[1], &e->ac[1]);
            continue;
        }
        int32_t y[16][16], cb[16][16], cr[16][16];
        unsigned char edge[16 * 3];
        for (int r = 0; r < rows; r++) {
            const unsigned char *row = rgb + r * stride + (size_t)x0 * 3;
            if (cols < 16) { /* jcsample.c expand_right_edge(): repeat the last column */
                memcpy(edge, row, (size_t)cols * 3);
                for (unsigned c = cols; c < 16; c++) memcpy(edge + c * 3, row + (cols - 1) * 3, 3);
                row = edge;
            }
            je_conv(row, y[r], cb[r], cr[r]);
        }
        for (int r = rows; r < 16; r++) memcpy(y[r], y[rows - 1], sizeof y[r]);
        if (rows < rows_c) { memcpy(cb[rows], cb[rows - 1], sizeof cb[0]); memcpy(cr[rows], cr[rows - 1], sizeof cr[0]); }
        int32_t d[64];
        int16_t q[64];
        int16_t last_y = 0;
        for (int by = 0; by < 2; by++)
            for (int bx = 0; bx < 2; bx++) {
                if (by && ydummy) { /* a dummy row below the image: the DC of the block before the row */
                    je_dc_block(&w, last_y, &dc[0], &e->dc[0], &e->ac[0]);
                    continue;
                }
                if (x0 + bx * 8 >= width) { /* jccoefct.c: a dummy block repeats the previous DC, no AC */
                    je_dc_block(&w, last_y, &dc[0], &e->dc[0], &e->ac[0]);
                    continue;
                }
                for (int r = 0; r < 8; r++)
                    for (int c = 0; c < 8; c++) d[r * 8 + c] = y[by * 8 + r][bx * 8 + c];
                if (je_flat(d)) { last_y = je_qdc(e, 0, d[0]); je_dc_block(&w, last_y, &dc[0], &e->dc[0], &e->ac[0]); continue; }
                for (int i = 0; i < 64; i++) d[i] -= 128;
                je_fdct(d);
                je_quant(e, 0, d, q);
                last_y = q[0];
                je_block(&w, q, &dc[0], &e->dc[0], &e->ac[0]);
            }
        for (int k = 0; k < 2; k++) { /* jcsample.c h2v2_downsample(): bias 1, 2, 1, 2 along the row */
            int32_t (*s)[16] = k ? cr : cb;
            for (int r = 0; r < 8; r++) {
                int rr = r < crows ? r : crows - 1; /* below the image: the last chroma row again */
                for (int c = 0; c < 8; c++)
                    d[r * 8 + c] = (s[2 * rr][2 * c] + s[2 * rr][2 * c + 1] + s[2 * rr + 1][2 * c] + s[2 * rr + 1][2 * c + 1] + 1 + (c & 1)) >> 2;
            }
            if (je_flat(d)) { je_dc_block(&w, je_qdc(e, 1, d[0]), &dc[1 + k], &e->dc[1], &e->ac[1]); continue; }
            for (int i = 0; i < 64; i++) d[i] -= 128;
            je_fdct(d);
            je_quant(e, 1, d, q);
            je_block(&w, q, &dc[1 + k], &e->dc[1], &e->ac[1]);
        }
    }
    je_flush(&w);
    return w.p > w.end ? 0 : (size_t)(w.p - out);
}
#endif
