/*
 * textfmt.h: the printf and strftime subset that widget text uses, without
 * stdio. The static player then links no printf, scanf or FILE code, which
 * is about a third of its text, and with fault-around a static binary's
 * file RSS is close to its size.
 *
 * Numbers: literal text, %% and exactly one %[-+ #0]*[width][.prec](d|f),
 * width <= 99, precision <= 9. Output equals snprintf's, including %f
 * rounding: the exact binary value, ties to even (glibc and musl both).
 *
 * Time: the conversions musl's strftime knows in the C locale
 * (aAbBcCdDeFgGhHIjmMnprRsStTuUVwWxXyYzZ%), with the pad flags - _ 0 on
 * the numeric ones. Field widths, the + flag, E/O modifiers and pad flags on
 * names or composites (where glibc and musl differ) are refused at load.
 *
 * tests/inv/panel_props.c (textfmt) compares both against the C library
 * over random formats, values and times, in glibc and in musl.
 */
#ifndef TEXTFMT_H
#define TEXTFMT_H

#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* -------------------------------- output -------------------------------- */

/* Decimal digits of x into the end of buf[24]; returns the first digit. */
static char *tf_u64(char *buf, unsigned long long x) {
    char *p = buf + 23;
    *p = 0;
    do *--p = (char)('0' + x % 10); while (x /= 10);
    return p;
}

/* The strings up to NULL, written to fd in one write. */
static void tf_say(int fd, ...) {
    char out[1024];
    size_t k = 0;
    va_list ap;
    va_start(ap, fd);
    for (const char *s; (s = va_arg(ap, const char *));)
        while (*s && k < sizeof out) out[k++] = *s++;
    va_end(ap);
    if (write(fd, out, k) < 0) { /* nothing to do about a closed stderr */ }
}

/* -------------------------------- numbers ------------------------------- */

struct tf_spec { int minus, plus, space, alt, zero, width, prec; char conv; };

/* Parse a conversion after its '%'; NULL unless it is one this formatter does. */
static const char *tf_spec_parse(const char *p, struct tf_spec *s) {
    memset(s, 0, sizeof *s);
    s->prec = -1;
    for (;; p++) {
        if (*p == '-') s->minus = 1;
        else if (*p == '+') s->plus = 1;
        else if (*p == ' ') s->space = 1;
        else if (*p == '#') s->alt = 1;
        else if (*p == '0') s->zero = 1;
        else break;
    }
    for (; *p >= '0' && *p <= '9'; p++) if ((s->width = s->width * 10 + (*p - '0')) > 99) return NULL;
    if (*p == '.') {
        s->prec = 0;
        for (p++; *p >= '0' && *p <= '9'; p++) if ((s->prec = s->prec * 10 + (*p - '0')) > 9) return NULL;
    }
    if (*p != 'd' && *p != 'f') return NULL;
    s->conv = *p;
    return p + 1;
}

/* 1 when fmt is literal text and %% only (a label: printed as it is, %% as %). */
static int tf_literal(const char *fmt) {
    for (const char *p = fmt; *p; p++)
        if (*p == '%') { if (p[1] != '%') return 0; p++; }
    return 1;
}

/* 'd' or 'f' when fmt is literal text, %% and exactly one supported conversion; else -1. */
static int tf_num_conv(const char *fmt) {
    int conv = -1;
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') continue;
        if (p[1] == '%') { p++; continue; }
        struct tf_spec s;
        const char *q = tf_spec_parse(p + 1, &s);
        if (!q || conv >= 0) return -1;
        conv = s.conv;
        p = q - 1;
    }
    return conv;
}

/* The decimal digits of |v| * 10^prec rounded to an integer the way printf
 * rounds %f: the exact binary value, ties to even. Written to the end of
 * buf[cap]; returns the first digit. */
static char *tf_fixed_digits(double v, int prec, char *buf, size_t cap) {
    uint64_t bits;
    memcpy(&bits, &v, 8);
    int ex = (int)(bits >> 52 & 0x7FF);
    uint64_t m = bits & ((1ULL << 52) - 1);
    if (ex) m |= 1ULL << 52; else ex = 1;
    int e = ex - 1075; /* |v| = m * 2^e */
    char *p = buf + cap;
    if (e >= 0) { /* an integer: m << e in 32-bit limbs, then 9 digits at a time; prec zeros after */
        uint32_t l[34] = {0};
        int nl = 0;
        unsigned __int128 x = (unsigned __int128)m << (e % 32);
        for (int k = e / 32; x; k++, x >>= 32) { l[k] = (uint32_t)x; nl = k + 1; }
        for (int i = 0; i < prec; i++) *--p = '0';
        while (nl) {
            uint64_t r = 0;
            for (int k = nl - 1; k >= 0; k--) { uint64_t c = r << 32 | l[k]; l[k] = (uint32_t)(c / 1000000000); r = c % 1000000000; }
            while (nl && !l[nl - 1]) nl--;
            for (int i = 0; i < 9 && (nl || r); i++) { *--p = (char)('0' + r % 10); r /= 10; }
        }
        if (p == buf + cap - prec) *--p = '0';
        return p;
    }
    unsigned __int128 p10 = 1, q, prod;
    for (int i = 0; i < prec; i++) p10 *= 10;
    prod = (unsigned __int128)m * p10; /* < 2^83 */
    int s = -e;
    if (s >= 128) q = 0; /* < 2^-44 after scaling: rounds to 0 */
    else {
        unsigned __int128 half = (unsigned __int128)1 << (s - 1), r = prod & ((half << 1) - 1);
        q = prod >> s;
        if (r > half || (r == half && (q & 1))) q++;
    }
    uint64_t hi = (uint64_t)(q / 10000000000000000000ULL), lo = (uint64_t)(q % 10000000000000000000ULL);
    if (hi) {
        for (int i = 0; i < 19; i++) { *--p = (char)('0' + lo % 10); lo /= 10; }
        do *--p = (char)('0' + hi % 10); while (hi /= 10);
    } else
        do *--p = (char)('0' + lo % 10); while (lo /= 10);
    return p;
}

/* snprintf(out, n, fmt, iv) for a 'd' format, snprintf(out, n, fmt, v) for an 'f' one. */
static void tf_number(char *out, size_t n, const char *fmt, double v, int iv) {
    char tmp[512], dig[400];
    size_t k = 0;
    for (const char *p = fmt; *p;) {
        if (*p != '%') { tmp[k++] = *p++; continue; }
        if (p[1] == '%') { tmp[k++] = '%'; p += 2; continue; }
        struct tf_spec s;
        p = tf_spec_parse(p + 1, &s);
        int neg;
        const char *body;
        size_t blen;
        char *d;
        if (s.conv == 'd') {
            neg = iv < 0;
            unsigned long long a = neg ? 0ULL - (unsigned long long)(long long)iv : (unsigned long long)iv;
            d = tf_u64(dig + sizeof dig - 24, a);
            if (s.prec == 0 && a == 0) d = dig + sizeof dig - 1; /* "%.0d" of 0 prints no digit */
            while ((size_t)(dig + sizeof dig - 1 - d) < (size_t)(s.prec > 0 ? s.prec : 0)) *--d = '0';
            body = d; blen = strlen(d);
            if (s.prec >= 0) s.zero = 0;
        } else {
            int prec = s.prec < 0 ? 6 : s.prec;
            uint64_t bits;
            memcpy(&bits, &v, 8);
            neg = (int)(bits >> 63);
            if ((bits >> 52 & 0x7FF) == 0x7FF) {
                body = bits & ((1ULL << 52) - 1) ? "nan" : "inf"; blen = 3; s.zero = 0;
            } else {
                /* digits, then the point inserted prec from the end, keeping one integer digit */
                char *f = tf_fixed_digits(v, prec, dig, sizeof dig - 2);
                size_t L = (size_t)(dig + sizeof dig - 2 - f);
                while (L < (size_t)prec + 1) { *--f = '0'; L++; }
                memmove(f - 1, f, L - prec);
                f--;
                f[L - prec] = '.';
                blen = L + 1;
                if (!prec && !s.alt) blen--;
                body = f;
            }
        }
        char sign = neg ? '-' : s.plus ? '+' : s.space ? ' ' : 0;
        size_t len = blen + (sign != 0), pad = (size_t)s.width > len ? (size_t)s.width - len : 0;
        if (!s.minus && !s.zero) while (pad) tmp[k++] = ' ', pad--;
        if (sign) tmp[k++] = sign;
        if (!s.minus) while (pad) tmp[k++] = '0', pad--;
        memcpy(tmp + k, body, blen); k += blen;
        while (pad) tmp[k++] = ' ', pad--;
    }
    if (!n) return;
    if (k > n - 1) k = n - 1;
    memcpy(out, tmp, k);
    out[k] = 0;
}

/* ---------------------------------- time --------------------------------- */

static const char *const tf_wday[7] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
static const char *const tf_mon[12] = {"January", "February", "March", "April", "May", "June", "July",
                                       "August", "September", "October", "November", "December"};

static int tf_leap(long long y) { return !(y % 4) && ((y % 100) || !(y % 400)); }

/* ISO 8601 week number, as musl's week_num. */
static int tf_week(const struct tm *tm) {
    int val = (tm->tm_yday + 7U - (tm->tm_wday + 6U) % 7) / 7;
    if ((tm->tm_wday + 371U - tm->tm_yday - 2) % 7 <= 2) val++;
    if (!val) {
        val = 52;
        int dec31 = (tm->tm_wday + 7U - tm->tm_yday - 1) % 7;
        if (dec31 == 4 || (dec31 == 5 && tf_leap(1900LL + tm->tm_year - 1))) val++;
    } else if (val == 53) {
        int jan1 = (tm->tm_wday + 371U - tm->tm_yday) % 7;
        if (jan1 != 4 && (jan1 != 3 || !tf_leap(1900LL + tm->tm_year))) val = 1;
    }
    return val;
}

/* Skip the pad flag of a time conversion; NULL unless supported: no width, +, E or O,
 * and a pad flag only on a number (glibc and musl differ on the others). */
static const char *tf_time_conv(const char *p, int *pad) {
    *pad = 0;
    if (*p == '-' || *p == '_' || *p == '0') *pad = *p++;
    if (!*p || !strchr("aAbBcCdDeFgGhHIjmMnprRsStTuUVwWxXyYzZ%", *p)) return NULL;
    if (*pad && !strchr("CdegGHIjmMsSuUVwWyY", *p)) return NULL;
    return p;
}

/* 1 when every conversion in fmt is supported. */
static int tf_time_ok(const char *fmt) {
    int pad;
    for (const char *p = fmt; *p; p++)
        if (*p == '%' && !(p = tf_time_conv(p + 1, &pad))) return 0;
    return 1;
}

struct tf_out { char *s; size_t n, k; int full; };

static void tf_put(struct tf_out *o, const char *s, size_t len) {
    if (o->k + len >= o->n) { o->full = 1; return; }
    memcpy(o->s + o->k, s, len);
    o->k += len;
}

static void tf_time_into(struct tf_out *o, const char *fmt, const struct tm *tm);

static void tf_time_num(struct tf_out *o, long long val, int width, int pad, int def) {
    char b[24];
    int neg = val < 0;
    char *d = tf_u64(b, neg ? 0ULL - (unsigned long long)val : (unsigned long long)val);
    int nd = (int)strlen(d) + neg, p = pad ? pad : def;
    if (p == '_') for (; nd < width; nd++) tf_put(o, " ", 1); /* "%*lld": spaces, then the sign */
    if (neg) tf_put(o, "-", 1);
    if (p == '0') for (; nd < width; nd++) tf_put(o, "0", 1); /* "%0*lld": the sign, then zeros */
    tf_put(o, d, strlen(d));
}

static void tf_time_into(struct tf_out *o, const char *fmt, const struct tm *tm) {
    for (const char *p = fmt; *p && !o->full; p++) {
        if (*p != '%') { tf_put(o, p, 1); continue; }
        int pad;
        p = tf_time_conv(p + 1, &pad);
        long long y = 1900LL + tm->tm_year;
        const char *str = NULL;
        switch (*p) {
        case 'a': tf_put(o, tf_wday[tm->tm_wday % 7], 3); continue; /* tm from localtime_r: fields in range */
        case 'A': str = tf_wday[tm->tm_wday % 7]; break;
        case 'b': case 'h': tf_put(o, tf_mon[tm->tm_mon % 12], 3); continue;
        case 'B': str = tf_mon[tm->tm_mon % 12]; break;
        case 'c': tf_time_into(o, "%a %b %e %H:%M:%S %Y", tm); continue;
        case 'C': tf_time_num(o, y / 100, 2, pad, '0'); continue;
        case 'd': tf_time_num(o, tm->tm_mday, 2, pad, '0'); continue;
        case 'D': case 'x': tf_time_into(o, "%m/%d/%y", tm); continue;
        case 'e': tf_time_num(o, tm->tm_mday, 2, pad, '_'); continue;
        case 'F': tf_time_into(o, "%Y-%m-%d", tm); continue;
        case 'g': case 'G': {
            long long g = y;
            if (tm->tm_yday < 3 && tf_week(tm) != 1) g--;
            else if (tm->tm_yday > 360 && tf_week(tm) == 1) g++;
            if (*p == 'g') tf_time_num(o, g % 100, 2, pad, '0');
            else tf_time_num(o, g, 4, pad, '0');
            continue;
        }
        case 'H': tf_time_num(o, tm->tm_hour, 2, pad, '0'); continue;
        case 'I': tf_time_num(o, !tm->tm_hour ? 12 : tm->tm_hour > 12 ? tm->tm_hour - 12 : tm->tm_hour, 2, pad, '0'); continue;
        case 'j': tf_time_num(o, tm->tm_yday + 1, 3, pad, '0'); continue;
        case 'm': tf_time_num(o, tm->tm_mon + 1, 2, pad, '0'); continue;
        case 'M': tf_time_num(o, tm->tm_min, 2, pad, '0'); continue;
        case 'n': str = "\n"; break;
        case 't': str = "\t"; break;
        case 'p': str = tm->tm_hour >= 12 ? "PM" : "AM"; break;
        case 'r': tf_time_into(o, "%I:%M:%S %p", tm); continue;
        case 'R': tf_time_into(o, "%H:%M", tm); continue;
        case 's': { struct tm c = *tm; tf_time_num(o, (long long)timegm(&c) - tm->tm_gmtoff, 1, pad, '0'); continue; }
        case 'S': tf_time_num(o, tm->tm_sec, 2, pad, '0'); continue;
        case 'T': case 'X': tf_time_into(o, "%H:%M:%S", tm); continue;
        case 'u': tf_time_num(o, tm->tm_wday ? tm->tm_wday : 7, 1, pad, '0'); continue;
        case 'U': tf_time_num(o, (tm->tm_yday + 7U - tm->tm_wday) / 7, 2, pad, '0'); continue;
        case 'V': tf_time_num(o, tf_week(tm), 2, pad, '0'); continue;
        case 'w': tf_time_num(o, tm->tm_wday, 1, pad, '0'); continue;
        case 'W': tf_time_num(o, (tm->tm_yday + 7U - (tm->tm_wday + 6U) % 7) / 7, 2, pad, '0'); continue;
        case 'y': tf_time_num(o, y % 100 < 0 ? -(y % 100) : y % 100, 2, pad, '0'); continue;
        case 'Y': if (y >= 10000) { tf_put(o, "+", 1); tf_time_num(o, y, 0, '-', '0'); } else tf_time_num(o, y, 4, pad, '0'); continue;
        case 'z': {
            long off = tm->tm_gmtoff, v = off / 3600 * 100 + off % 3600 / 60;
            char b[24], *d = tf_u64(b, (unsigned long long)(v < 0 ? -v : v));
            tf_put(o, v < 0 ? "-" : "+", 1);
            for (size_t i = strlen(d); i < 4; i++) tf_put(o, "0", 1);
            tf_put(o, d, strlen(d));
            continue;
        }
        case 'Z': str = tm->tm_isdst < 0 ? "" : tm->tm_zone ? tm->tm_zone : ""; break;
        case '%': str = "%"; break;
        }
        tf_put(o, str, strlen(str));
    }
}

/* strftime(out, n, fmt, tm) for a format tf_time_ok accepted: 0 (and out "") when it does not fit. */
static size_t tf_time(char *out, size_t n, const char *fmt, const struct tm *tm) {
    struct tf_out o = {out, n, 0, 0};
    if (!n) return 0;
    tf_time_into(&o, fmt, tm);
    if (o.full) { out[0] = 0; return 0; }
    out[o.k] = 0;
    return o.k;
}

#endif
