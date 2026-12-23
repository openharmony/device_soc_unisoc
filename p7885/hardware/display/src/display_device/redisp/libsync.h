/*
 * Minimal sync_wait() shim replacing the libdrm/Android libsync.h.
 * Used by Wukong100 Redisp composition before importing the client target.
 */

#ifndef LIBSYNC_SHIM_H
#define LIBSYNC_SHIM_H

#include <poll.h>
#include <errno.h>
#include <unistd.h>

static inline int sync_wait(int fd, int timeout_ms)
{
    struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
    int ret;

    if (fd < 0) {
        errno = EINVAL;
        return -1;
    }
    do {
        ret = poll(&pfd, 1, timeout_ms);
    } while (ret == -1 && errno == EINTR);

    if (ret > 0) {
        /* A hangup alone wakes poll without signalling readiness. */
        if ((pfd.revents & (POLLERR | POLLNVAL)) || !(pfd.revents & POLLIN)) {
            errno = EINVAL;
            return -1;
        }
        return 0;
    } else if (ret == 0) {
        errno = ETIME;
        return -1;
    }
    return -1;
}

#endif /* LIBSYNC_SHIM_H */
