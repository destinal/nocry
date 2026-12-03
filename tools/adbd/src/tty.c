// SPDX-License-Identifier: MIT
/* nocry-adbd: serial lines.  --tty DEV[,BAUD|max][,checksum]
 *
 * adb where there is no network and no USB device port: a UART of the board, on the other end a
 * USB-serial cable or an emulator's socket.  The protocol and the services are those of the
 * other transports; what differs is what a serial line lacks:
 *
 * - It never closes.  A host that starts over just sends CNXN again, at any time, and the
 *   connection is reset in place (conn.c).  What is not a message - a kernel's console noise, the
 *   middle of something a host that just attached missed the start of - is skipped byte by byte
 *   until a header is there; a message that stops half way is given up after a few seconds.
 * - The daemon speaks first.  Some kernels of these boards oops on input that arrives on a
 *   UART nobody has open, so a host must not write until it has seen the daemon: once the line
 *   is open and raw, the daemon sends its CNXN unasked, and again every two seconds until a host
 *   answers with its own, and after every reset.  The line is never closed again while it works.
 * - Nobody else may be on it.  A line that is the kernel's console, or that another process
 *   has open (a getty), is refused; the daemon's parent may hold it open, to keep it open
 *   while the daemon is restarted.
 * - Messages are small: at most 16 KiB of payload, whatever the host offers.
 * - Bytes can get lost on a real cable.  With ",checksum" the daemon answers with the first
 *   protocol version, in which every payload carries a checksum; a wrong one resets the
 *   connection.  Without it (an emulated UART, which loses nothing) nothing is added.
 *
 * The line is set up here with termios: raw, 8N1, no flow control, modem lines ignored. */
#define _GNU_SOURCE
#include "adbd.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define MAX_TTYS 4
#define ANNOUNCE_SECONDS 2 /* between two unasked CNXN while no host has answered */
#define STALL_SECONDS 3    /* a message that stopped half way is given up after this */

static struct tty {
    char dev[160];
    long baud; /* 0: as the line is; -1: the fastest the driver takes */
    int checksum;
    struct conn *c;
    long retry_at;
    int complained;
} ttys[MAX_TTYS];
static int ntty;

static const struct { long baud; speed_t speed; } speeds[] = {
#ifdef B4000000
    { 4000000, B4000000 },
#endif
#ifdef B3000000
    { 3000000, B3000000 },
#endif
#ifdef B2000000
    { 2000000, B2000000 },
#endif
#ifdef B1500000
    { 1500000, B1500000 },
#endif
#ifdef B1000000
    { 1000000, B1000000 },
#endif
#ifdef B921600
    { 921600, B921600 },
#endif
#ifdef B460800
    { 460800, B460800 },
#endif
#ifdef B230400
    { 230400, B230400 },
#endif
    { 115200, B115200 }, { 57600, B57600 }, { 38400, B38400 }, { 19200, B19200 }, { 9600, B9600 },
};
#define NSPEEDS (sizeof(speeds) / sizeof(speeds[0]))

static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

/* is `name` (ttyS2) in a list of words like "tty0 ttyS2", or the X of a "console=X,115200"? */
static int names_console(const char *text, const char *name, int cmdline)
{
    size_t n = strlen(name);
    for (const char *p = text; (p = strstr(p, name)); p += n) {
        char after = p[n];
        const char *before = p;
        if (after && after != ' ' && after != '\n' && after != ',')
            continue;
        if (!cmdline) {
            if (before == text || before[-1] == ' ' || before[-1] == '\n')
                return 1;
        } else {
            if (before - text >= 5 && !strncmp(before - 5, "/dev/", 5))
                before -= 5;
            if (before - text >= 8 && !strncmp(before - 8, "console=", 8))
                return 1;
        }
    }
    return 0;
}

static size_t slurp(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "re");
    size_t n = 0;
    if (f) {
        n = fread(buf, 1, cap - 1, f);
        fclose(f);
    }
    buf[n] = 0;
    return n;
}

/* The kernel's console must not get a second user: its messages would land in the protocol,
 * and the host's bytes in whatever reads the console. */
static int is_console(const char *dev)
{
    char real[PATH_MAX], text[4096];
    const char *name = base_name(realpath(dev, real) ? real : dev);

    if (slurp("/sys/class/tty/console/active", text, sizeof(text)) && names_console(text, name, 0))
        return 1;
    if (slurp("/proc/cmdline", text, sizeof(text)) && names_console(text, name, 1))
        return 1;
    return 0;
}

/* Has another process the line open (a getty, a shell)?  Its pid, or 0.  The daemon's own
 * parent does not count: a service loop that keeps the line open across restarts of the daemon
 * (exec 3<>/dev/ttyS3; while :; do nocry-adbd --tty /dev/ttyS3; done) is the way to make sure
 * the line is never closed while a host may still write to it. */
static pid_t other_user(const char *dev)
{
    char real[PATH_MAX], path[64], link[PATH_MAX];
    DIR *proc, *fds;
    struct dirent *p, *f;
    pid_t found = 0;

    if (!realpath(dev, real) || !(proc = opendir("/proc")))
        return 0;
    while (!found && (p = readdir(proc))) {
        pid_t pid = (pid_t)atol(p->d_name);
        if (pid <= 0 || pid == getpid() || pid == getppid())
            continue;
        snprintf(path, sizeof(path), "/proc/%ld/fd", (long)pid);
        if (!(fds = opendir(path)))
            continue;
        while ((f = readdir(fds))) {
            char one[96];
            ssize_t n;
            if (f->d_name[0] == '.')
                continue;
            snprintf(one, sizeof(one), "%s/%.20s", path, f->d_name);
            n = readlink(one, link, sizeof(link) - 1);
            if (n > 0 && (link[n] = 0, !strcmp(link, real))) {
                found = pid;
                break;
            }
        }
        closedir(fds);
    }
    closedir(proc);
    return found;
}

/* "DEV[,BAUD|max][,checksum]".  -1: not understood; -2: the line is the kernel's console. */
int tty_add(const char *spec)
{
    struct tty *t;
    char *opt, *save = NULL, buf[200];

    if (ntty == MAX_TTYS || strlen(spec) >= sizeof(buf))
        return -1;
    snprintf(buf, sizeof(buf), "%s", spec);
    opt = strtok_r(buf, ",", &save);
    if (!opt || opt[0] != '/' || strlen(opt) >= sizeof(t->dev))
        return -1;
    t = &ttys[ntty];
    memset(t, 0, sizeof(*t));
    snprintf(t->dev, sizeof(t->dev), "%s", opt);
    while ((opt = strtok_r(NULL, ",", &save))) {
        char *end;
        long b = strtol(opt, &end, 10);
        size_t i;
        if (!strcmp(opt, "checksum")) {
            t->checksum = 1;
        } else if (!strcmp(opt, "max")) {
            t->baud = -1;
        } else if (*opt && !*end) {
            for (i = 0; i < NSPEEDS && speeds[i].baud != b; i++)
                ;
            if (i == NSPEEDS)
                return -1;
            t->baud = b;
        } else {
            return -1;
        }
    }
    if (is_console(t->dev))
        return -2;
    ntty++;
    return 0;
}

int tty_wanted(void)
{
    return ntty;
}

static int set_speed(int fd, struct termios *tio, speed_t speed)
{
    struct termios got;
    cfsetispeed(tio, speed);
    cfsetospeed(tio, speed);
    if (tcsetattr(fd, TCSANOW, tio) < 0 || tcgetattr(fd, &got) < 0)
        return -1;
    return cfgetospeed(&got) == speed ? 0 : -1;
}

/* raw, 8N1, no flow control, the modem lines ignored and left alone at close */
static int make_raw(struct tty *t, int fd, long *baud_out)
{
    struct termios tio;
    size_t i;

    if (tcgetattr(fd, &tio) < 0)
        return -1;
    cfmakeraw(&tio);
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cflag &= ~(tcflag_t)(CRTSCTS | CSTOPB | PARENB | HUPCL);
    tio.c_iflag &= ~(tcflag_t)(IXON | IXOFF | IXANY);
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    *baud_out = 0;
    if (t->baud > 0) {
        for (i = 0; speeds[i].baud != t->baud; i++)
            ;
        if (set_speed(fd, &tio, speeds[i].speed) < 0)
            return -1;
        *baud_out = t->baud;
    } else if (t->baud < 0) {
        for (i = 0; i < NSPEEDS && set_speed(fd, &tio, speeds[i].speed) < 0; i++)
            ;
        if (i == NSPEEDS)
            return -1;
        *baud_out = speeds[i].baud;
    } else if (tcsetattr(fd, TCSANOW, &tio) < 0) {
        return -1;
    }
    tcflush(fd, TCIOFLUSH);
    return 0;
}

static void complain(struct tty *t, const char *why)
{
    if (t->complained)
        return;
    logmsg(LOG_ERR, "tty: %s: %s; trying again every second", t->dev, why);
    t->complained = 1;
}

static void try_open(struct tty *t)
{
    char name[64];
    long baud = 0;
    pid_t other;
    int fd;

    t->retry_at = now_seconds() + 1;
    /* nothing is opened that is not there yet, and nothing that somebody else is using */
    if (access(t->dev, F_OK) < 0) {
        complain(t, strerror(errno));
        return;
    }
    if (is_console(t->dev)) {
        complain(t, "it is the kernel's console");
        return;
    }
    if ((other = other_user(t->dev))) {
        char why[80];
        snprintf(why, sizeof(why), "process %ld has it open (a getty?)", (long)other);
        complain(t, why);
        return;
    }
    fd = open(t->dev, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        complain(t, strerror(errno));
        return;
    }
    if (!isatty(fd)) {
        complain(t, "not a serial line");
        close(fd);
        return;
    }
    if (make_raw(t, fd, &baud) < 0) {
        complain(t, "the line cannot be set up (raw mode, or that speed)");
        close(fd);
        return;
    }
    snprintf(name, sizeof(name), "tty %.50s", base_name(t->dev));
    t->c = conn_new(fd, 0, name);
    if (!t->c) {
        close(fd);
        return;
    }
    t->c->is_tty = 1;
    t->c->force_checksum = t->checksum;
    t->complained = 0;
    if (baud)
        logmsg(LOG_INFO, "tty: %s open, %ld baud, raw%s", t->dev, baud, t->checksum ? ", payloads with checksums" : "");
    else
        logmsg(LOG_INFO, "tty: %s open, raw, speed as it was%s", t->dev, t->checksum ? ", payloads with checksums" : "");
    conn_register(t->c);
    conn_announce(t->c); /* the daemon speaks first */
}

/* 1 while something here waits for time to pass */
int tty_pending(void)
{
    for (int i = 0; i < ntty; i++) {
        struct conn *c = ttys[i].c;
        if (!c || !c->online || c->have_hdr || c->hdr_got)
            return 1;
    }
    return 0;
}

void tty_tick(void)
{
    long now = now_seconds();

    for (int i = 0; i < ntty; i++) {
        struct tty *t = &ttys[i];
        struct conn *c = t->c;
        if (!c) {
            if (now >= t->retry_at)
                try_open(t);
            continue;
        }
        if ((c->have_hdr || c->hdr_got) && now - c->last_rx >= STALL_SECONDS) {
            if (c->have_hdr || c->online) {
                logmsg(LOG_INFO, "%s: a message stopped half way; starting over", c->name);
                conn_reset(c);
            } else {
                c->hdr_got = 0; /* noise that happened to stop */
            }
        }
        if (!c->online && !c->out_head && now >= c->announce_at) {
            conn_announce(c);
            c->announce_at = now + ANNOUNCE_SECONDS;
        }
    }
}

/* The loop found the connection dead.  1: it was reset in place and stays (the line is never
 * closed while it works); 0: the line itself failed, the connection goes and the line is
 * opened again when it can be. */
int tty_conn_dead(struct conn *c)
{
    for (int i = 0; i < ntty; i++) {
        if (ttys[i].c != c)
            continue;
        if (!c->io_gone) {
            conn_reset(c);
            c->dead = 0;
            return 1;
        }
        ttys[i].c = NULL;
        ttys[i].retry_at = now_seconds() + 1;
        return 0;
    }
    return 0;
}
