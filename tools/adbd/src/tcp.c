// SPDX-License-Identifier: MIT
/* nocry-adbd: TCP listeners. */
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
#include <time.h>
#include <unistd.h>

#define MAX_LISTENERS 8

static struct listener {
    char spec[64];
    struct sockaddr_storage addr;
    socklen_t addr_len;
    int used;
    int from_file; /* comes and goes with the listeners file */
    int id;        /* what its connections remember it by */
    int fd;        /* -1: not bound yet */
    int pi;
    int complained;
} listeners[MAX_LISTENERS];
static int next_id = 1;
static const char *listen_file;
static time_t retry_at;

static time_t now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

/* Numbers only: no name is looked up, so nothing here waits for a resolver or a network. */
static int parse_spec(const char *spec, struct listener *l)
{
    char host[64];
    const char *colon = strrchr(spec, ':');
    char *end;
    unsigned long port;
    size_t n;

    if (!colon || colon == spec || strlen(spec) >= sizeof(l->spec))
        return -1;
    port = strtoul(colon + 1, &end, 10);
    if (*end || end == colon + 1 || port == 0 || port > 65535)
        return -1;
    memset(l, 0, sizeof(*l));
    n = (size_t)(colon - spec);
    if (spec[0] == '[' && n >= 2 && spec[n - 1] == ']') {
        struct sockaddr_in6 *a = (struct sockaddr_in6 *)&l->addr;
        memcpy(host, spec + 1, n - 2);
        host[n - 2] = 0;
        if (inet_pton(AF_INET6, host, &a->sin6_addr) != 1)
            return -1;
        a->sin6_family = AF_INET6;
        a->sin6_port = htons((uint16_t)port);
        l->addr_len = sizeof(*a);
    } else {
        struct sockaddr_in *a = (struct sockaddr_in *)&l->addr;
        memcpy(host, spec, n);
        host[n] = 0;
        if (inet_pton(AF_INET, host, &a->sin_addr) != 1)
            return -1;
        a->sin_family = AF_INET;
        a->sin_port = htons((uint16_t)port);
        l->addr_len = sizeof(*a);
    }
    snprintf(l->spec, sizeof(l->spec), "%s", spec);
    l->fd = -1;
    l->pi = -1;
    return 0;
}

static struct listener *find_spec(const char *spec)
{
    for (int i = 0; i < MAX_LISTENERS; i++)
        if (listeners[i].used && !strcmp(listeners[i].spec, spec))
            return &listeners[i];
    return NULL;
}

static int add(const char *spec, int from_file)
{
    struct listener parsed;

    if (parse_spec(spec, &parsed) < 0)
        return -1;
    if (find_spec(spec))
        return 0;
    for (int i = 0; i < MAX_LISTENERS; i++) {
        if (listeners[i].used)
            continue;
        listeners[i] = parsed;
        listeners[i].used = 1;
        listeners[i].from_file = from_file;
        listeners[i].id = next_id++;
        retry_at = 0;
        return 0;
    }
    return -1;
}

int tcp_add_listener(const char *spec)
{
    return add(spec, 0);
}

void tcp_use_file(const char *path)
{
    listen_file = path;
}

/* The listeners file: one ADDR:PORT a line, '#' starts a comment.  What it names is listened on
 * beside the --tcp addresses; what it named before and no longer names is closed, and so are the
 * hosts that came in through it.  No file means no line.  Read at the start and at SIGHUP. */
void tcp_reload(void)
{
    char line[128];
    int keep[MAX_LISTENERS] = { 0 };
    FILE *f;

    if (!listen_file)
        return;
    f = fopen(listen_file, "re");
    if (!f)
        logmsg(LOG_INFO, "tcp: %s: %s; no listeners from it", listen_file, strerror(errno));
    while (f && fgets(line, sizeof(line), f)) {
        struct listener *l;
        char *spec = line + strspn(line, " \t");
        spec[strcspn(spec, "# \t\r\n")] = 0;
        if (!*spec)
            continue;
        if (add(spec, 1) < 0) {
            logmsg(LOG_ERR, "tcp: %s: '%s' is not ADDR:PORT with a numeric address, or there are more than %d", listen_file, spec, MAX_LISTENERS);
            continue;
        }
        l = find_spec(spec);
        keep[l - listeners] = 1;
    }
    if (f)
        fclose(f);
    for (int i = 0; i < MAX_LISTENERS; i++) {
        struct listener *l = &listeners[i];
        if (!l->used || !l->from_file || keep[i])
            continue;
        logmsg(LOG_INFO, "tcp: no longer listening on %s", l->spec);
        if (l->fd >= 0)
            close(l->fd);
        conn_close_origin(l->id);
        l->used = 0;
    }
}

static void try_listen(struct listener *l)
{
    int one = 1;
    int fd = socket(l->addr.ss_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);

    if (fd >= 0) {
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (l->addr.ss_family == AF_INET6)
            setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
        if (bind(fd, (struct sockaddr *)&l->addr, l->addr_len) == 0 && listen(fd, 8) == 0) {
            l->fd = fd;
            l->complained = 0;
            logmsg(LOG_INFO, "tcp: listening on %s", l->spec);
            return;
        }
    }
    /* the address may not be there yet (an interface still coming up): not a reason to give up */
    if (!l->complained)
        logmsg(LOG_ERR, "tcp: %s: %s; trying again every second", l->spec, strerror(errno));
    l->complained = 1;
    if (fd >= 0)
        close(fd);
}

int tcp_pending(void)
{
    for (int i = 0; i < MAX_LISTENERS; i++)
        if (listeners[i].used && listeners[i].fd < 0)
            return 1;
    return 0;
}

void tcp_tick(void)
{
    if (!tcp_pending() || now() < retry_at)
        return;
    for (int i = 0; i < MAX_LISTENERS; i++)
        if (listeners[i].used && listeners[i].fd < 0)
            try_listen(&listeners[i]);
    retry_at = now() + 1;
}

void tcp_prepare(struct pollset *ps)
{
    for (int i = 0; i < MAX_LISTENERS; i++)
        listeners[i].pi = listeners[i].used && listeners[i].fd >= 0 ? ps_add(ps, listeners[i].fd, POLLIN) : -1;
}

static void accept_one(struct listener *l)
{
    struct sockaddr_storage peer;
    socklen_t plen = sizeof(peer);
    char name[64], ip[INET6_ADDRSTRLEN] = "?";
    unsigned port = 0;
    int one = 1;
    struct conn *c;
    int fd = accept4(l->fd, (struct sockaddr *)&peer, &plen, SOCK_CLOEXEC | SOCK_NONBLOCK);

    if (fd < 0)
        return;
    if (peer.ss_family == AF_INET) {
        struct sockaddr_in *a = (struct sockaddr_in *)&peer;
        inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
        port = ntohs(a->sin_port);
    } else if (peer.ss_family == AF_INET6) {
        struct sockaddr_in6 *a = (struct sockaddr_in6 *)&peer;
        inet_ntop(AF_INET6, &a->sin6_addr, ip, sizeof(ip));
        port = ntohs(a->sin6_port);
    }
    snprintf(name, sizeof(name), "tcp %s:%u", ip, port);
    if (conn_count(0) >= MAX_TCP_CLIENTS) {
        logmsg(LOG_ERR, "%s: refused, %d hosts are connected already", name, MAX_TCP_CLIENTS);
        close(fd);
        return;
    }
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    c = conn_new(fd, 0, name);
    if (!c) {
        close(fd);
        return;
    }
    c->origin = l->id;
    logmsg(LOG_DEBUG, "%s: accepted on %s", name, l->spec);
    conn_register(c);
}

void tcp_dispatch(struct pollset *ps)
{
    for (int i = 0; i < MAX_LISTENERS; i++) {
        struct listener *l = &listeners[i];
        if (l->used && l->pi >= 0 && ps->p[l->pi].revents) {
            if (ps->p[l->pi].revents & (POLLERR | POLLNVAL)) {
                /* the address went away under the socket: bind again when it is back */
                close(l->fd);
                l->fd = -1;
            } else {
                accept_one(l);
            }
        }
        l->pi = -1;
    }
}
