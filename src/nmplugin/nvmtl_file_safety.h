/*
 * nvmtl_file_safety.h -- symlink/hardlink-safe opens for the plugin's log,
 * cache and diagnostic files.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * A dylib loaded into a signed process can run with more privilege than the
 * user who can write /tmp. Opening a predictable path such as /tmp/nvmtl.log
 * with fopen(..., "a") follows a symlink and follows a pre-created hardlink, so
 * a local attacker can redirect an append into a file the victim can write
 * (or read the victim's log through a symlink). Every file open therefore:
 *
 *   1. passes O_NOFOLLOW (a symlink fails with ELOOP),
 *   2. is O_CLOEXEC (never leaks into a child), and
 *   3. is verified with fstat: S_ISREG, st_nlink == 1, and owned by the caller's
 *      effective uid or by root.
 *
 * Failures are closed: the caller gets NULL and errno, never a descriptor to an
 * unverified object.
 */
#ifndef NVMTL_FILE_SAFETY_H
#define NVMTL_FILE_SAFETY_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static inline int nvmtl_file_owner_ok(const struct stat *st) {
    const uid_t e = geteuid();
    return st->st_uid == e || (e != 0 && st->st_uid == 0);
}

/* Validate an already-open descriptor against the regular-file rule above.
 * Returns 0 when safe, -1 (errno set) otherwise. Never closes fd. */
static inline int nvmtl_fd_is_safe_regular(int fd) {
    struct stat st;
    if (fstat(fd, &st) != 0)
        return -1;
    if (!S_ISREG(st.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    if (st.st_nlink != 1) {
        errno = EMLINK;
        return -1;
    }
    if (!nvmtl_file_owner_ok(&st)) {
        errno = EPERM;
        return -1;
    }
    return 0;
}

/* fopen() replacement for log/state files. Only "r", "w" and "a" are accepted;
 * "r+" and friends are refused so the helper cannot be used to open a path it
 * did not validate for the requested access. */
static inline FILE *nvmtl_safe_fopen(const char *path, const char *mode) {
    if (!path || !path[0] || !mode || !mode[0] || mode[1]) {
        errno = EINVAL;
        return NULL;
    }
    int flags;
    switch (mode[0]) {
    case 'r': flags = O_RDONLY; break;
    case 'w': flags = O_WRONLY | O_CREAT | O_TRUNC; break;
    case 'a': flags = O_WRONLY | O_APPEND | O_CREAT; break;
    default: errno = EINVAL; return NULL;
    }
    flags |= O_CLOEXEC | O_NOFOLLOW;

    const int fd = open(path, flags, 0600);
    if (fd < 0)
        return NULL;
    if (nvmtl_fd_is_safe_regular(fd) != 0) {
        const int e = errno;
        close(fd);
        errno = e;
        return NULL;
    }
    FILE *f = fdopen(fd, mode);
    if (!f) {
        const int e = errno;
        close(fd);
        errno = e;
        return NULL;
    }
    return f;
}

#endif /* NVMTL_FILE_SAFETY_H */