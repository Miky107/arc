/*
 * sd_notify(3)'s READY=1, without libsystemd: one datagram to $NOTIFY_SOCKET.
 *
 * The players run as Type=notify units and call this right after installing
 * their signal handlers, before loading a bundle. systemd counts the unit as
 * active only from then on, and `arctl use` signals only active players: a
 * SIGHUP can no longer reach a player that has no handler yet (with
 * Type=simple, `systemctl start` returned at fork, before exec, and a SIGHUP in
 * that window killed the player). A switch made before READY is read by the
 * first load, which comes after it. A signal during the send (the queue may be
 * full) interrupts it; it is sent again, or READY would be lost.
 */
#ifndef ARC_SDNOTIFY_H
#define ARC_SDNOTIFY_H
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void sd_ready(void) {
    const char *s = getenv("NOTIFY_SOCKET");
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    size_t n = s ? strlen(s) : 0;
    if (n < 2 || n >= sizeof a.sun_path || (s[0] != '/' && s[0] != '@')) return;
    memcpy(a.sun_path, s, n);
    if (s[0] == '@') a.sun_path[0] = 0; /* abstract namespace */
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    while (sendto(fd, "READY=1", 7, MSG_NOSIGNAL, (const struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n)) < 0 && errno == EINTR) {}
    close(fd);
}
#endif
