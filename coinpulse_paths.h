#ifndef COINPULSE_PATHS_H
#define COINPULSE_PATHS_H

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

/*
 * Persistent transaction data shared by koin, paymentd and statusd.
 * /etc is backed by the OpenWrt writable overlay; do not put volatile
 * transaction records under /tmp.
 */
#define COINPULSE_DATA_DIR "/etc/coinpulse/data"

#ifndef EVENT_FILE
#define EVENT_FILE COINPULSE_DATA_DIR "/coin-events.log"
#endif
#ifndef PENDING_FILE
#define PENDING_FILE COINPULSE_DATA_DIR "/coin-events.pending"
#endif
#ifndef INTENT_FILE
#define INTENT_FILE COINPULSE_DATA_DIR "/coin-event.intent"
#endif
#ifndef INTENT_TEMP_FILE
#define INTENT_TEMP_FILE COINPULSE_DATA_DIR "/coin-event.intent.tmp"
#endif
#ifndef BAD_FILE
#define BAD_FILE COINPULSE_DATA_DIR "/coin-events.bad"
#endif
#ifndef LOCK_FILE
#define LOCK_FILE COINPULSE_DATA_DIR "/coin-events.lock"
#endif
#ifndef SEQ_FILE
#define SEQ_FILE COINPULSE_DATA_DIR "/coin-event-seq"
#endif
#ifndef STATE_FILE
#define STATE_FILE COINPULSE_DATA_DIR "/payment-session.json"
#endif
#ifndef STATE_LOCK_FILE
#define STATE_LOCK_FILE COINPULSE_DATA_DIR "/payment-state.lock"
#endif
#ifndef STATE_GUARD_FILE
#define STATE_GUARD_FILE COINPULSE_DATA_DIR "/payment-state.guard"
#endif
#ifndef PAYMENTD_READY_LOCK_FILE
#define PAYMENTD_READY_LOCK_FILE "/var/run/paymentd-ready.lock"
#endif


/*
 * Persist directory-entry changes after rename/unlink. A successful file
 * fsync alone does not make the directory operation durable across power loss.
 */
static inline int coinpulse_sync_parent(const char *path)
{
    char parent[512];
    char *slash;
    int fd, result, saved_errno = 0;

    if (!path || !*path || strlen(path) >= sizeof(parent)) {
        errno = EINVAL;
        return -1;
    }

    strcpy(parent, path);
    slash = strrchr(parent, '/');

    if (!slash) {
        strcpy(parent, ".");
    } else if (slash == parent) {
        slash[1] = '\0';
    } else {
        *slash = '\0';
    }

    fd = open(parent, O_RDONLY);
    if (fd < 0)
        return -1;

    result = fsync(fd);
    if (result < 0)
        saved_errno = errno;

    if (close(fd) < 0 && result == 0) {
        result = -1;
        saved_errno = errno;
    }

    if (result < 0)
        errno = saved_errno;

    return result;
}

#endif
