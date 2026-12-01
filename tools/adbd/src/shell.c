// SPDX-License-Identifier: MIT
/* nocry-adbd: shells and commands, with and without a terminal, and the shell protocol. */
#define _GNU_SOURCE
#include "adbd.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

/* the shell protocol: one byte of id, four of length, the data */
enum { SH_STDIN, SH_STDOUT, SH_STDERR, SH_EXIT, SH_CLOSE_STDIN, SH_WINSIZE };
#define SH_HEADER 5
#define RELAY_BUF 32768

int shell_parse_winsize(const char *text, size_t len, unsigned short out[4])
{
    char buf[64];
    unsigned v[4];
    char tail;

    if (len >= sizeof(buf))
        return -1;
    memcpy(buf, text, len);
    buf[len] = 0;
    if (sscanf(buf, "%ux%u,%ux%u%c", &v[0], &v[1], &v[2], &v[3], &tail) != 4)
        return -1;
    for (int i = 0; i < 4; i++) {
        if (v[i] > 0xffff)
            return -1;
        out[i] = (unsigned short)v[i];
    }
    return 0;
}

static void set_env(const char *term, int pty)
{
    const char *home = getenv("HOME");

    if (!home || !*home) {
        home = (getuid() == 0 && access("/root", X_OK) == 0) ? "/root" : "/";
        setenv("HOME", home, 1);
    }
    if (!getenv("PATH"))
        setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
    setenv("SHELL", cfg.shell, 1);
    if (term)
        setenv("TERM", term, 1);
    else
        setenv("TERM", pty ? cfg.term : "dumb", 1);
    if (chdir(home) < 0 && chdir("/") < 0) {
        /* stays where the daemon is */
    }
}

/* in the child, with 0, 1 and 2 in place */
static void exec_shell(const char *command, const char *term, int pty)
{
    const char *sh = cfg.shell;
    const char *base = strrchr(sh, '/');
    char arg0[64];

    base = base ? base + 1 : sh;
    signal(SIGPIPE, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    set_env(term, pty);
    if (command && *command) {
        execl(sh, base, "-c", command, (char *)NULL);
    } else {
        /* a login shell: it reads the system's profile, where a small system sets its PATH */
        snprintf(arg0, sizeof(arg0), "-%s", base);
        execl(sh, arg0, (char *)NULL);
    }
    dprintf(2, "nocry-adbd: %s: %s\n", sh, strerror(errno));
    _exit(127);
}

static int open_pty(char *slave, size_t len)
{
    struct winsize ws = { 24, 80, 0, 0 };
    int m = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);

    if (m < 0)
        return -1;
    if (grantpt(m) < 0 || unlockpt(m) < 0 || ptsname_r(m, slave, len) != 0) {
        int e = errno;
        close(m);
        errno = e;
        return -1;
    }
    ioctl(m, TIOCSWINSZ, &ws);
    return m;
}

/* in the child: a session of its own with the pty as its terminal, so that Ctrl+C reaches what runs in it */
static void become_pty_session(const char *slave)
{
    int s;

    setsid();
    s = open(slave, O_RDWR);
    if (s < 0) {
        dprintf(2, "nocry-adbd: %s: %s\n", slave, strerror(errno));
        _exit(126);
    }
    ioctl(s, TIOCSCTTY, 0);
    dup2(s, 0);
    dup2(s, 1);
    dup2(s, 2);
    if (s > 2)
        close(s);
}

/* ---- the shell protocol: runs in a process of its own, between the daemon's socket and the command ---- */

struct relay {
    int sock;
    int in_fd, out_fd, err_fd; /* the command's stdin, stdout, stderr; with a pty all the master, err_fd -1 */
    int pty;
    pid_t child;
    uint8_t hdr[SH_HEADER];
    size_t hdr_got;
    uint8_t pkt_id;
    uint32_t pkt_left;
    char ctl[64];
    size_t ctl_len;
    uint8_t cbuf[RELAY_BUF]; /* for the command's stdin */
    size_t clen, coff;
    int close_stdin;
    uint8_t sbuf[SH_HEADER + RELAY_BUF]; /* for the host */
    size_t slen, soff;
};

static void relay_close_in(struct relay *r)
{
    if (r->in_fd < 0)
        return;
    if (!r->pty)
        close(r->in_fd);
    /* a terminal's input cannot be closed apart from its output; the end of input there is Ctrl+D */
    if (!r->pty)
        r->in_fd = -1;
    r->close_stdin = 0;
}

static void relay_control(struct relay *r)
{
    unsigned short v[4];

    if (r->pkt_id == SH_CLOSE_STDIN) {
        r->close_stdin = 1;
    } else if (r->pkt_id == SH_WINSIZE && r->pty && r->out_fd >= 0 &&
               shell_parse_winsize(r->ctl, r->ctl_len, v) == 0) {
        struct winsize ws = { v[0], v[1], v[2], v[3] };
        ioctl(r->out_fd, TIOCSWINSZ, &ws);
    }
}

/* len <= RELAY_BUF and r->clen == 0: what is for stdin always fits */
static void relay_from_host(struct relay *r, const uint8_t *p, size_t len)
{
    while (len) {
        size_t take;
        if (r->hdr_got < SH_HEADER) {
            r->hdr[r->hdr_got++] = *p++;
            len--;
            if (r->hdr_got < SH_HEADER)
                continue;
            r->pkt_id = r->hdr[0];
            r->pkt_left = get_le32(r->hdr + 1);
            r->ctl_len = 0;
            if (r->pkt_left == 0) {
                relay_control(r);
                r->hdr_got = 0;
            }
            continue;
        }
        take = len < r->pkt_left ? len : r->pkt_left;
        if (r->pkt_id == SH_STDIN) {
            if (r->in_fd >= 0 && !r->close_stdin) {
                memcpy(r->cbuf + r->clen, p, take);
                r->clen += take;
            }
        } else {
            size_t room = sizeof(r->ctl) - 1 - r->ctl_len;
            size_t keep = take < room ? take : room;
            memcpy(r->ctl + r->ctl_len, p, keep);
            r->ctl_len += keep;
        }
        p += take;
        len -= take;
        r->pkt_left -= (uint32_t)take;
        if (r->pkt_left == 0) {
            if (r->pkt_id != SH_STDIN)
                relay_control(r);
            r->hdr_got = 0;
        }
    }
}

static void relay_host_gone(struct relay *r)
{
    if (r->child > 0 && kill(-r->child, SIGHUP) < 0)
        kill(r->child, SIGHUP); /* too new to have a group of its own yet */
    _exit(0);
}

static void relay_read_child(struct relay *r, int *fd, uint8_t id)
{
    ssize_t n = read(*fd, r->sbuf + SH_HEADER, RELAY_BUF);

    if (n > 0) {
        r->sbuf[0] = id;
        put_le32(r->sbuf + 1, (uint32_t)n);
        r->slen = SH_HEADER + (size_t)n;
        r->soff = 0;
        return;
    }
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    close(*fd);
    if (r->pty)
        r->in_fd = -1;
    *fd = -1;
}

static void relay_run(struct relay *r)
{
    static uint8_t tmp[RELAY_BUF];

    for (;;) {
        struct pollfd p[4];
        int timeout = -1;
        ssize_t n;

        if (r->out_fd < 0 && r->err_fd < 0 && r->slen == 0) {
            /* nothing more can come from the command: its end is all that is waited for */
            int st;
            pid_t w = waitpid(r->child, &st, WNOHANG);
            if (w == r->child || (w < 0 && errno != EINTR)) {
                uint8_t e[SH_HEADER + 1] = { SH_EXIT, 1, 0, 0, 0, 0 };
                if (w < 0)
                    e[5] = 255;
                else if (WIFEXITED(st))
                    e[5] = (uint8_t)WEXITSTATUS(st);
                else if (WIFSIGNALED(st))
                    e[5] = (uint8_t)(128 + WTERMSIG(st));
                write_full(r->sock, e, sizeof(e));
                return;
            }
            timeout = 20;
        }
        p[0].fd = r->sock;
        p[0].events = (short)((r->slen ? POLLOUT : 0) | (r->clen == 0 ? POLLIN : 0));
        p[1].fd = r->clen && r->in_fd >= 0 ? r->in_fd : -1;
        p[1].events = POLLOUT;
        p[2].fd = r->slen == 0 ? r->out_fd : -1;
        p[2].events = POLLIN;
        p[3].fd = r->slen == 0 ? r->err_fd : -1;
        p[3].events = POLLIN;
        for (int i = 0; i < 4; i++)
            p[i].revents = 0;
        if (poll(p, 4, timeout) < 0) {
            if (errno == EINTR)
                continue;
            relay_host_gone(r);
        }
        /* to the host */
        if (r->slen && (p[0].revents & (POLLOUT | POLLERR | POLLHUP))) {
            n = write(r->sock, r->sbuf + r->soff, r->slen - r->soff);
            if (n < 0 && errno != EAGAIN && errno != EINTR)
                relay_host_gone(r);
            if (n > 0) {
                r->soff += (size_t)n;
                if (r->soff == r->slen)
                    r->slen = 0;
            }
        } else if (p[0].revents & (POLLERR | POLLHUP) && !(p[0].revents & POLLIN)) {
            relay_host_gone(r);
        }
        /* from the host */
        if (r->clen == 0 && (p[0].revents & POLLIN)) {
            n = read(r->sock, tmp, sizeof(tmp));
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
                relay_host_gone(r);
            if (n > 0)
                relay_from_host(r, tmp, (size_t)n);
        }
        /* to the command */
        if (r->clen && r->in_fd >= 0 && (p[1].revents & (POLLOUT | POLLERR | POLLHUP))) {
            n = write(r->in_fd, r->cbuf + r->coff, r->clen - r->coff);
            if (n < 0 && errno != EAGAIN && errno != EINTR) {
                r->clen = r->coff = 0; /* it reads no more */
                r->close_stdin = 1;
            } else if (n > 0) {
                r->coff += (size_t)n;
                if (r->coff == r->clen)
                    r->clen = r->coff = 0;
            }
        }
        if (r->in_fd < 0)
            r->clen = r->coff = 0;
        if (r->close_stdin && r->clen == 0)
            relay_close_in(r);
        /* from the command */
        if (r->slen == 0 && r->out_fd >= 0 && (p[2].revents & (POLLIN | POLLERR | POLLHUP)))
            relay_read_child(r, &r->out_fd, SH_STDOUT);
        if (r->slen == 0 && r->err_fd >= 0 && (p[3].revents & (POLLIN | POLLERR | POLLHUP)))
            relay_read_child(r, &r->err_fd, SH_STDERR);
    }
}

static void relay_main(int sock, const struct shell_request *q)
{
    static struct relay r;
    char slave[128];
    int in[2] = { -1, -1 }, out[2] = { -1, -1 }, err[2] = { -1, -1 };
    int master = -1;

    setsid();
    set_cloexec(sock);
    set_nonblock(sock);
    r.sock = sock;
    r.pty = q->pty;
    if (q->pty) {
        master = open_pty(slave, sizeof(slave));
        if (master < 0) {
            logmsg(LOG_ERR, "no terminal for a shell: %s", strerror(errno));
            _exit(1);
        }
    } else if (pipe2(in, O_CLOEXEC) < 0 || pipe2(out, O_CLOEXEC) < 0 || pipe2(err, O_CLOEXEC) < 0) {
        logmsg(LOG_ERR, "pipe: %s", strerror(errno));
        _exit(1);
    }
    r.child = fork();
    if (r.child < 0) {
        logmsg(LOG_ERR, "fork: %s", strerror(errno));
        _exit(1);
    }
    if (r.child == 0) {
        if (q->pty) {
            become_pty_session(slave);
        } else {
            setsid();
            dup2(in[0], 0);
            dup2(out[1], 1);
            dup2(err[1], 2);
        }
        exec_shell(q->command, q->term, q->pty);
    }
    if (q->pty) {
        r.in_fd = r.out_fd = master;
        r.err_fd = -1;
    } else {
        close(in[0]);
        close(out[1]);
        close(err[1]);
        r.in_fd = in[1];
        r.out_fd = out[0];
        r.err_fd = err[0];
        set_nonblock(r.in_fd);
        set_nonblock(r.err_fd);
    }
    set_nonblock(r.out_fd);
    relay_run(&r);
    _exit(0);
}

/* ---- what the daemon calls ---- */

int shell_start(const struct shell_request *q, struct service *out)
{
    int sv[2];
    pid_t pid;

    if (q->v2) {
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0)
            return -1;
        pid = fork_child(&sv[1], 1);
        if (pid < 0) {
            close(sv[0]);
            close(sv[1]);
            return -1;
        }
        if (pid == 0)
            relay_main(sv[1], q);
        close(sv[1]);
        out->fd = sv[0];
        return 0;
    }
    if (q->pty) {
        char slave[128];
        int master = open_pty(slave, sizeof(slave));
        if (master < 0)
            return -1;
        pid = fork_child(NULL, 0);
        if (pid < 0) {
            close(master);
            return -1;
        }
        if (pid == 0) {
            become_pty_session(slave);
            exec_shell(q->command, q->term, 1);
        }
        out->fd = master;
        return 0;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0)
        return -1;
    pid = fork_child(&sv[1], 1);
    if (pid < 0) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    if (pid == 0) {
        setsid();
        dup2(sv[1], 0);
        dup2(sv[1], 1);
        if (!q->stderr_to_log)
            dup2(sv[1], 2);
        close(sv[1]);
        exec_shell(q->command, q->term, 0);
    }
    close(sv[1]);
    out->fd = sv[0];
    out->pid = pid; /* hung up when the host closes the stream */
    return 0;
}

/* A command of the daemon's configuration (reboot): sh -c COMMAND with arg as its $1, its output
 * to the host.  It is not hung up when the host goes: a reboot is meant to finish. */
int command_start(const char *command, const char *arg, struct service *out)
{
    int sv[2];
    pid_t pid;

    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0)
        return -1;
    pid = fork_child(&sv[1], 1);
    if (pid < 0) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    if (pid == 0) {
        int null = open("/dev/null", O_RDONLY);
        setsid();
        if (null >= 0)
            dup2(null, 0);
        dup2(sv[1], 1);
        dup2(sv[1], 2);
        if (null > 2)
            close(null);
        close(sv[1]);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        execl("/bin/sh", "sh", "-c", command, "reboot", arg, (char *)NULL);
        dprintf(2, "nocry-adbd: /bin/sh: %s\n", strerror(errno));
        _exit(127);
    }
    close(sv[1]);
    out->fd = sv[0];
    return 0;
}

/* a stream that says one thing and ends */
int message_service(const char *text, struct service *out)
{
    int sv[2];

    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0)
        return -1;
    if (write(sv[1], text, strlen(text)) < 0) {
        /* an empty stream then */
    }
    close(sv[1]);
    out->fd = sv[0];
    return 0;
}
