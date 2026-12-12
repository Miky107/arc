// Count direct calls in player objects between the first and 41st frame.
// The linker wraps undefined symbols, so libc internals are outside this test.
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
static unsigned frames, calls;
void *__real_malloc(size_t);
void *__real_realloc(void *, size_t);
void *__real_calloc(size_t, size_t);
void *__wrap_malloc(size_t n) { calls++; return __real_malloc(n); }
void *__wrap_calloc(size_t n, size_t m) { calls++; return __real_calloc(n, m); }
void *__wrap_realloc(void *p, size_t n) { calls++; return __real_realloc(p, n); }
int __real_clock_nanosleep(clockid_t, int, const struct timespec *, struct timespec *);
int __wrap_clock_nanosleep(clockid_t c, int flags, const struct timespec *t, struct timespec *rem) {
    if (++frames == 1) calls = 0;
    if (frames == 41) _exit(calls ? 1 : 0);
    return __real_clock_nanosleep(c, flags, t, rem);
}
