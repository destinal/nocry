// SPDX-License-Identifier: MIT
/* nocry-adbd: logging, i/o helpers, the children. */
#define _GNU_SOURCE
#include "adbd.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int max_fd = 1024;

void logmsg(int level, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    int n;

    if (level > cfg.verbose)
        return;
    n = snprintf(line, sizeof(line), "nocry-adbd: ");
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(line) - 2)
        n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    /* one write for one line: the lines of several processes do not mix */
    while (write(2, line, (size_t)n) < 0 && errno == EINTR)
        ;
}

long now_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec;
}

int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

int set_cloexec(int fd)
{
    int fl = fcntl(fd, F_GETFD);
    return fl < 0 ? -1 : fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

int read_full(int fd, void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN) {
                struct pollfd pf = { fd, POLLIN, 0 };
                poll(&pf, 1, -1);
                continue;
            }
            return -1;
        }
        if (n == 0) {
            errno = 0;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int write_full(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN) {
                struct pollfd pf = { fd, POLLOUT, 0 };
                poll(&pf, 1, -1);
                continue;
            }
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int ps_add(struct pollset *ps, int fd, short events)
{
    if (ps->n == ps->cap)
        return -1;
    ps->p[ps->n].fd = fd;
    ps->p[ps->n].events = events;
    ps->p[ps->n].revents = 0;
    return ps->n++;
}

/* The daemon's children that have not been waited for.  A process id cannot be given to another
 * process before that, so a signal to one of these reaches whom it was meant for. */
#define MAX_CHILDREN 256
static pid_t children[MAX_CHILDREN];

void child_add(pid_t pid)
{
    for (int i = 0; i < MAX_CHILDREN; i++)
        if (children[i] == 0) {
            children[i] = pid;
            return;
        }
}

void child_remove(pid_t pid)
{
    for (int i = 0; i < MAX_CHILDREN; i++)
        if (children[i] == pid)
            children[i] = 0;
}

int child_alive(pid_t pid)
{
    if (pid <= 0)
        return 0;
    for (int i = 0; i < MAX_CHILDREN; i++)
        if (children[i] == pid)
            return 1;
    return 0;
}

pid_t fork_child(const int *keep, int nkeep)
{
    sigset_t all, old, none;
    pid_t pid;

    /* no handler of the daemon runs in the child between fork() and the reset below */
    sigfillset(&all);
    sigprocmask(SIG_BLOCK, &all, &old);
    pid = fork();
    if (pid != 0) {
        if (pid > 0)
            child_add(pid);
        sigprocmask(SIG_SETMASK, &old, NULL);
        return pid;
    }
    signal(SIGCHLD, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    /* SIGPIPE and SIGHUP are ignored in the daemon's helpers (a helper sees EPIPE, and a SIGHUP
     * sent to everything called nocry-adbd is for the daemon alone); what is exec'ed gets the
     * defaults back */
    signal(SIGHUP, SIG_IGN);
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    for (int fd = 3; fd < max_fd; fd++) {
        int kept = 0;
        for (int i = 0; i < nkeep; i++)
            if (keep[i] == fd)
                kept = 1;
        if (!kept)
            close(fd);
    }
    return 0;
}
