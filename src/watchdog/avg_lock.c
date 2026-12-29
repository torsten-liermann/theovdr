// SPDX-License-Identifier: GPL-2.0-only
// Prozessgebundene Sperrdatei (flock) für den alleinigen VDR-Supervisor (vdr-run).
//
// Aufruf:
//   avg-lock --is-locked <datei>                 (Exit 0 = belegt, 1 = frei)
//   avg-lock --fd <N> <datei> <cmd> [args...]    (hält flock auf FD N, execvp cmd; Exit 75 = belegt)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "--is-locked") == 0) {
        int fd = open(argv[2], O_RDONLY | O_CLOEXEC);
        if (fd < 0) return 1;
        int r = flock(fd, LOCK_EX | LOCK_NB);
        if (r == 0) {
            (void)flock(fd, LOCK_UN);
            close(fd);
            return 1; /* free */
        }
        int locked = (errno == EWOULDBLOCK || errno == EAGAIN);
        close(fd);
        return locked ? 0 : 1;
    }

    if (argc >= 5 && strcmp(argv[1], "--fd") == 0) {
        int target_fd = atoi(argv[2]);
        const char *path = argv[3];
        if (target_fd < 3 || target_fd > 64) {
            fprintf(stderr, "avg-lock: ungueltiger FD %d\n", target_fd);
            return 64;
        }
        int fd = open(path, O_CREAT | O_RDWR, 0644);
        if (fd < 0) {
            perror("avg-lock: open");
            return 71;
        }
        if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
            close(fd);
            return 75;
        }
        if (fd != target_fd) {
            if (dup2(fd, target_fd) < 0) {
                perror("avg-lock: dup2");
                close(fd);
                return 71;
            }
            close(fd);
        }
        /* Ensure target_fd stays open across exec so the lock remains bound to the process */
        int flags = fcntl(target_fd, F_GETFD);
        if (flags >= 0) {
            (void)fcntl(target_fd, F_SETFD, flags & ~FD_CLOEXEC);
        }
        if (ftruncate(target_fd, 0) == 0) {
            char buf[32];
            int n = snprintf(buf, sizeof(buf), "%ld\n", (long)getpid());
            if (n > 0) {
                (void)lseek(target_fd, 0, SEEK_SET);
                ssize_t w = write(target_fd, buf, (size_t)n);
                (void)w;
            }
        }
        execvp(argv[4], &argv[4]);
        perror("avg-lock: execvp");
        return 127;
    }

    fprintf(stderr, "Aufruf:\n  avg-lock --is-locked <datei>\n  avg-lock --fd <N> <datei> <cmd> [args...]\n");
    return 64;
}
