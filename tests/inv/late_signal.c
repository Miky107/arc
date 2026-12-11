/* LD_PRELOAD shim: the first sigsuspend() call first receives SIGTERM, as if the
 * signal landed between the caller's last check and the sleep. A caller that
 * leaves the signal unblocked across that window then sleeps forever. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <signal.h>

int sigsuspend(const sigset_t *mask) {
    static int (*real)(const sigset_t *);
    static int once;
    if (!real) real = (int (*)(const sigset_t *))dlsym(RTLD_NEXT, "sigsuspend");
    if (!once) { once = 1; raise(SIGTERM); }
    return real(mask);
}
