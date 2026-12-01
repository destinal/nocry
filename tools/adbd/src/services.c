// SPDX-License-Identifier: MIT
/* nocry-adbd: what an OPEN names. */
#define _GNU_SOURCE
#include "adbd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int (*service_open_hook)(const char *name, struct service *out);

static int starts(const char *s, const char *prefix, const char **rest)
{
    size_t n = strlen(prefix);
    if (strncmp(s, prefix, n))
        return 0;
    *rest = s + n;
    return 1;
}

/* "shell[,ARG...]:[COMMAND]" - v2, raw, pty, TERM=NAME */
static int open_shell(const char *args, struct service *out)
{
    struct shell_request r = { 0 };
    const char *colon = strchr(args, ':');
    char term[64] = "";
    int type = 0; /* 1: raw, 2: pty */

    if (!colon)
        return -1;
    while (args < colon) {
        const char *end;
        size_t n;
        if (*args != ',')
            return -1;
        args++;
        end = memchr(args, ',', (size_t)(colon - args));
        if (!end)
            end = colon;
        n = (size_t)(end - args);
        if (n == 2 && !memcmp(args, "v2", 2))
            r.v2 = 1;
        else if (n == 3 && !memcmp(args, "raw", 3))
            type = 1;
        else if (n == 3 && !memcmp(args, "pty", 3))
            type = 2;
        else if (n > 5 && !memcmp(args, "TERM=", 5) && n - 5 < sizeof(term)) {
            memcpy(term, args + 5, n - 5);
            term[n - 5] = 0;
        }
        /* an argument of a later client that means nothing here is passed over, as the stock daemon does */
        args = end;
    }
    r.command = colon + 1;
    /* without a word about it: a terminal for a shell to type into, none for a command */
    r.pty = type ? type == 2 : r.command[0] == 0;
    r.term = term[0] ? term : NULL;
    return shell_start(&r, out);
}

static int connect_to(const struct sockaddr *sa, socklen_t len, struct service *out)
{
    int fd = socket(sa->sa_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -1;
    if (sa->sa_family == AF_INET) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
    if (connect(fd, sa, len) == 0) {
        out->fd = fd;
        return 0;
    }
    if (errno == EINPROGRESS) {
        out->fd = fd;
        out->connecting = 1;
        return 0;
    }
    close(fd);
    return -1;
}

static int open_tcp(const char *port_text, struct service *out)
{
    struct sockaddr_in sa = { 0 };
    char *end;
    unsigned long port = strtoul(port_text, &end, 10);
    /* only this machine: "tcp:PORT:HOST" would make the daemon a way into the board's network */
    if (*end || port == 0 || port > 65535)
        return -1;
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return connect_to((struct sockaddr *)&sa, sizeof(sa), out);
}

static int open_unix(const char *name, int abstract, struct service *out)
{
    struct sockaddr_un sa = { 0 };
    size_t n = strlen(name);
    if (n == 0 || n + 1 >= sizeof(sa.sun_path))
        return -1;
    sa.sun_family = AF_UNIX;
    memcpy(sa.sun_path + (abstract ? 1 : 0), name, n);
    return connect_to((struct sockaddr *)&sa, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n + 1), out);
}

int service_open(const char *name, struct service *out)
{
    const char *rest;
    int r = -1;

    out->fd = -1;
    out->pid = 0;
    out->connecting = 0;
    errno = 0;
    if (starts(name, "shell", &rest) && (*rest == ':' || *rest == ',')) {
        r = open_shell(rest, out);
    } else if (starts(name, "exec:", &rest)) {
        struct shell_request q = { .command = rest, .stderr_to_log = 1 };
        r = shell_start(&q, out);
    } else if (!strcmp(name, "sync:")) {
        r = sync_start(out);
    } else if (starts(name, "reboot:", &rest)) {
        if (cfg.reboot_cmd)
            r = command_start(cfg.reboot_cmd, rest, out);
        else
            r = message_service("reboot: this daemon was started without --reboot-cmd, so it has no command to run\n", out);
    } else if (starts(name, "tcp:", &rest)) {
        r = open_tcp(rest, out);
    } else if (starts(name, "localabstract:", &rest)) {
        r = open_unix(rest, 1, out);
    } else if (starts(name, "localreserved:", &rest) || starts(name, "localfilesystem:", &rest)) {
        r = open_unix(rest, 0, out);
    } else {
        logmsg(LOG_INFO, "service '%.60s': not one of this daemon's", name);
        return -1;
    }
    if (r < 0)
        logmsg(LOG_INFO, "service '%.60s': %s", name, errno ? strerror(errno) : "refused");
    return r;
}
