/* Install a staged profile on arc. The live name must survive even SIGKILL.
 * On replacement the old directory ends up at the staging name. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2
#endif

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    if (syscall(SYS_renameat2, AT_FDCWD, argv[1], AT_FDCWD, argv[2], RENAME_EXCHANGE) == 0) return 0;
    if (errno == ENOENT && rename(argv[1], argv[2]) == 0) return 0; /* first deploy */
    perror("arc-swap");
    return 1;
}
