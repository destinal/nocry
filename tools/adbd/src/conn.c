// SPDX-License-Identifier: MIT
/* nocry-adbd: one host's connection - messages in, messages out, its streams. */
#define _GNU_SOURCE
#include "adbd.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* how long a stream the host has closed waits for its service to take the host's last write */
#define LINGER_SECONDS 10

/* what is read from a service for one WRTE, at most */
#define SERVICE_CHUNK (256u * 1024u)

static const char *cmd_name(uint32_t c)
{
    switch (c) {
    case A_SYNC: return "SYNC";
    case A_CNXN: return "CNXN";
    case A_AUTH: return "AUTH";
    case A_OPEN: return "OPEN";
    case A_OKAY: return "OKAY";
    case A_CLSE: return "CLSE";
    case A_WRTE: return "WRTE";
    case A_STLS: return "STLS";
    }
    return "?";
}

struct conn *conn_new(int fd, int is_usb, const char *name)
{
    struct conn *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->fd = fd;
    c->is_usb = is_usb;
    snprintf(c->name, sizeof(c->name), "%s", name);
    c->version = A_VERSION_MIN;
    c->max_payload = MAX_PAYLOAD_V1;
    c->pi = -1;
    st_init(&c->st);
    return c;
}

static void stream_close(struct conn *c, struct stream *s, int tell_host);

static void close_all_streams(struct conn *c)
{
    for (int i = 0; i < MAX_STREAMS; i++)
        if (c->st.s[i].local_id)
            stream_close(c, &c->st.s[i], 0);
}

void conn_free(struct conn *c)
{
    close_all_streams(c);
    while (c->out_head) {
        struct outbuf *o = c->out_head;
        c->out_head = o->next;
        free(o);
    }
    free(c->payload);
    if (c->fd >= 0)
        close(c->fd);
    free(c);
}

static void conn_send(struct conn *c, uint32_t cmd, uint32_t arg0, uint32_t arg1, const void *data, size_t len)
{
    struct amessage m = { cmd, arg0, arg1, (uint32_t)len, 0, cmd ^ 0xffffffffu };
    struct outbuf *o = malloc(sizeof(*o) + MSG_HEADER + len);

    if (!o) {
        c->dead = 1;
        return;
    }
    o->next = NULL;
    o->len = MSG_HEADER + len;
    o->off = 0;
    if (len)
        memcpy(o->data + MSG_HEADER, data, len);
    /* the answer to CNXN always carries one: the host may not have settled on a version yet */
    if (c->version < A_VERSION_SKIP_CHECKSUM || cmd == A_CNXN)
        m.data_check = msg_checksum(o->data + MSG_HEADER, len);
    msg_encode(o->data, &m);
    if (c->out_tail)
        c->out_tail->next = o;
    else
        c->out_head = o;
    c->out_tail = o;
    c->out_bytes += o->len;
    logmsg(LOG_TRACE, "%s: > %s %u %u [%zu]", c->name, cmd_name(cmd), arg0, arg1, len);
}

static void stream_close(struct conn *c, struct stream *s, int tell_host)
{
    logmsg(LOG_DEBUG, "%s: stream %u closed%s", c->name, s->local_id, tell_host ? "" : " by the host");
    if (s->fd >= 0)
        close(s->fd);
    /* a command without a terminal does not notice that nobody listens any more.  Its group,
     * or the process alone when it is so new that it has not made its group yet. */
    if (s->pid > 0 && child_alive(s->pid) && kill(-s->pid, SIGHUP) < 0)
        kill(s->pid, SIGHUP);
    free(s->wbuf);
    if (tell_host)
        conn_send(c, A_CLSE, s->connecting ? 0 : s->local_id, s->remote_id, NULL, 0);
    st_free(&c->st, s);
}

void conn_reset(struct conn *c);

static size_t banner_for(uint32_t version, char *banner, size_t cap)
{
    size_t n = (size_t)snprintf(banner, cap, "%s", cfg.banner);
    /* Hosts of the first protocol version take the banner for a C string.  The ';' keeps that
     * zero byte out of the last property for the ones in between, which do not. */
    if (version < A_VERSION_SKIP_CHECKSUM) {
        banner[n++] = ';';
        banner[n++] = 0;
    }
    return n;
}

static void handle_cnxn(struct conn *c)
{
    const struct amessage *m = &c->msg;
    char banner[sizeof(cfg.banner) + 2];
    size_t n;

    uint32_t ours = c->force_checksum ? A_VERSION_MIN : A_VERSION;

    if (m->arg0 < A_VERSION_MIN || m->arg1 < MAX_PAYLOAD_V1) {
        logmsg(LOG_ERR, "%s: CNXN with version %#x, payload %u: not served", c->name, m->arg0, m->arg1);
        c->dead = 1;
        return;
    }
    if (c->is_tty)
        conn_reset(c); /* a host on a serial line starts over like this, with or without a session */
    else if (c->online)
        close_all_streams(c); /* the host started over */
    c->version = m->arg0 < ours ? m->arg0 : ours;
    c->max_payload = m->arg1 < MAX_PAYLOAD ? m->arg1 : MAX_PAYLOAD;
    if (c->is_tty && c->max_payload > MAX_PAYLOAD_TTY)
        c->max_payload = MAX_PAYLOAD_TTY;
    c->online = 1;
    logmsg(LOG_INFO, "%s: connected (version %#x, payload %u)", c->name, c->version, c->max_payload);
    n = banner_for(c->version, banner, sizeof(banner));
    conn_send(c, A_CNXN, c->version, c->max_payload, banner, n);
}

void conn_announce(struct conn *c)
{
    char banner[sizeof(cfg.banner) + 2];
    uint32_t v = c->force_checksum ? A_VERSION_MIN : A_VERSION;
    size_t n = banner_for(v, banner, sizeof(banner));

    conn_send(c, A_CNXN, v, MAX_PAYLOAD_TTY, banner, n);
    c->announce_at = now_seconds() + 2;
}

void conn_reset(struct conn *c)
{
    struct outbuf *o, *keep = NULL;

    close_all_streams(c);
    /* a message that is half written is finished (the host could not find the next one
     * otherwise); what waits behind it belongs to the session that is over */
    if (c->out_head && c->out_head->off) {
        keep = c->out_head;
        c->out_head = keep->next;
        keep->next = NULL;
    }
    while ((o = c->out_head)) {
        c->out_head = o->next;
        free(o);
    }
    c->out_head = c->out_tail = keep;
    c->out_bytes = keep ? keep->len - keep->off : 0;
    free(c->payload);
    c->payload = NULL;
    c->have_hdr = 0;
    c->hdr_got = 0;
    c->payload_got = 0;
    if (c->online)
        logmsg(LOG_INFO, "%s: session over", c->name);
    c->online = 0;
    c->version = A_VERSION_MIN;
    c->max_payload = MAX_PAYLOAD_V1;
    c->announce_at = 0; /* say CNXN again at once: a host that was in a session learns it is over */
}

static void handle_open(struct conn *c)
{
    const struct amessage *m = &c->msg;
    struct service svc = { -1, 0, 0 };
    struct stream *s;
    char *name;

    if (m->arg0 == 0)
        return;
    /* c->payload has room for a terminating zero (see conn_feed) */
    name = (char *)c->payload;
    name[m->data_length] = 0;
    if (strlen(name) != m->data_length && strlen(name) + 1 != m->data_length) {
        logmsg(LOG_INFO, "%s: OPEN with a zero byte in the name: refused", c->name);
        conn_send(c, A_CLSE, 0, m->arg0, NULL, 0);
        return;
    }
    s = st_alloc(&c->st, m->arg0);
    if (!s) {
        logmsg(LOG_INFO, "%s: OPEN %u '%.60s': no stream to give (%d open)", c->name, m->arg0, name, c->st.count);
        conn_send(c, A_CLSE, 0, m->arg0, NULL, 0);
        return;
    }
    if ((service_open_hook ? service_open_hook : service_open)(name, &svc) < 0) {
        st_free(&c->st, s);
        conn_send(c, A_CLSE, 0, m->arg0, NULL, 0);
        return;
    }
    set_nonblock(svc.fd);
    s->fd = svc.fd;
    s->pid = svc.pid;
    s->connecting = svc.connecting ? 1 : 0;
    logmsg(LOG_DEBUG, "%s: stream %u (host's %u): '%.200s'", c->name, s->local_id, s->remote_id, name);
    if (!s->connecting) {
        s->can_send = 1;
        conn_send(c, A_OKAY, s->local_id, s->remote_id, NULL, 0);
    }
}

static struct stream *find_stream(struct conn *c, uint32_t local_id, uint32_t remote_id)
{
    struct stream *s = st_find(&c->st, local_id);
    if (s && s->remote_id == remote_id && !s->connecting)
        return s;
    return NULL;
}

static void handle_message(struct conn *c)
{
    const struct amessage *m = &c->msg;
    struct stream *s;

    logmsg(LOG_TRACE, "%s: < %s %u %u [%u]", c->name, cmd_name(m->command), m->arg0, m->arg1, m->data_length);
    if (m->command == A_CNXN) {
        handle_cnxn(c);
        return;
    }
    if (!c->online)
        return; /* "any messages received before a CONNECT message MUST be ignored" */
    switch (m->command) {
    case A_OPEN:
        handle_open(c);
        break;
    case A_OKAY:
        if ((s = find_stream(c, m->arg1, m->arg0)))
            s->can_send = 1;
        break;
    case A_WRTE:
        s = find_stream(c, m->arg1, m->arg0);
        if (!s || s->host_closed)
            break; /* closed while this was on its way */
        if (s->wbuf) {
            logmsg(LOG_ERR, "%s: stream %u: WRTE before the last one was acknowledged", c->name, s->local_id);
            c->dead = 1;
            break;
        }
        if (m->data_length == 0) {
            conn_send(c, A_OKAY, s->local_id, s->remote_id, NULL, 0);
            break;
        }
        s->wbuf = c->payload; /* the stream owns it now */
        s->wlen = m->data_length;
        s->woff = 0;
        c->payload = NULL;
        break;
    case A_CLSE:
        s = st_find(&c->st, m->arg1);
        if (!s || (m->arg0 != 0 && s->remote_id != m->arg0))
            break;
        if (s->wbuf && !s->connecting) {
            /* closed once the service has taken what the host wrote - if it does so soon */
            s->host_closed = 1;
            s->close_by = now_seconds() + LINGER_SECONDS;
        } else {
            stream_close(c, s, 0);
        }
        break;
    default:
        /* SYNC is obsolete; AUTH and STLS have no meaning here: nobody was asked to authenticate */
        break;
    }
}

int conn_feed(struct conn *c, const uint8_t *data, size_t len)
{
    while (len && !c->dead) {
        if (!c->have_hdr) {
            size_t take = MSG_HEADER - c->hdr_got;
            if (take > len)
                take = len;
            memcpy(c->hdr + c->hdr_got, data, take);
            c->hdr_got += take;
            data += take;
            len -= take;
            if (c->hdr_got < MSG_HEADER)
                break;
            msg_decode(&c->msg, c->hdr);
            /* CNXN comes before the sizes are agreed: an old host's fits in 4096, as the
             * protocol asks, and nothing larger is taken from a host that has not said hello */
            int bad = msg_check(&c->msg, c->online ? c->max_payload : MAX_PAYLOAD_V1);
            /* A serial line carries what is not a message too (a console's noise, the tail of
             * something whose start was missed), and no session yet means only a host's CNXN
             * counts: anything else is passed over a byte at a time until a header is there.
             * In a session, a header that is none ends the session first. */
            if (c->is_tty && (bad || (!c->online && (c->msg.command != A_CNXN || c->msg.arg0 >> 8 != A_VERSION_MIN >> 8)))) {
                if (c->online) {
                    logmsg(LOG_ERR, "%s: not a message header (command %#x, length %u); starting over", c->name,
                           c->msg.command, c->msg.data_length);
                    conn_reset(c);
                }
                memmove(c->hdr, c->hdr + 1, MSG_HEADER - 1);
                c->hdr_got = MSG_HEADER - 1;
                continue;
            }
            c->hdr_got = 0;
            if (bad) {
                logmsg(LOG_ERR, "%s: %s (command %#x, length %u)", c->name,
                       bad == -1 ? "not a message header" : "payload too long", c->msg.command, c->msg.data_length);
                return -1;
            }
            c->have_hdr = 1;
            c->payload_got = 0;
            if (c->msg.data_length) {
                c->payload = malloc((size_t)c->msg.data_length + 1);
                if (!c->payload) {
                    logmsg(LOG_ERR, "%s: no memory for %u bytes", c->name, c->msg.data_length);
                    return -1;
                }
            }
        }
        if (c->payload_got < c->msg.data_length) {
            size_t take = c->msg.data_length - c->payload_got;
            if (take > len)
                take = len;
            memcpy(c->payload + c->payload_got, data, take);
            c->payload_got += take;
            data += take;
            len -= take;
            if (c->payload_got < c->msg.data_length)
                break;
        }
        c->have_hdr = 0;
        if (c->msg.data_length && c->version < A_VERSION_SKIP_CHECKSUM && c->msg.command != A_CNXN &&
            msg_checksum(c->payload, c->msg.data_length) != c->msg.data_check) {
            logmsg(LOG_ERR, "%s: payload checksum wrong", c->name);
            if (c->is_tty) { /* bytes were lost on the way: the session is over, the line stays */
                conn_reset(c);
                continue;
            }
            return -1;
        }
        if (c->msg.data_length == 0 && c->msg.command == A_OPEN) {
            /* handle_open wants a buffer for the name, even an empty one */
            c->payload = calloc(1, 1);
            if (!c->payload)
                return -1;
        }
        handle_message(c);
        free(c->payload);
        c->payload = NULL;
    }
    return c->dead ? -1 : 0;
}

int conn_prepare(struct conn *c, struct pollset *ps)
{
    int roomy = c->out_bytes < OUT_HIGH_WATER;
    int waiting = 0;
    short ev = 0;

    if (roomy)
        ev |= POLLIN;
    if (c->out_head)
        ev |= POLLOUT;
    c->pi = ev ? ps_add(ps, c->fd, ev) : -1;
    for (int i = 0; i < MAX_STREAMS; i++) {
        struct stream *s = &c->st.s[i];
        if (!s->local_id)
            continue;
        if (s->host_closed) {
            if (now_seconds() >= s->close_by) {
                stream_close(c, s, 0); /* the service does not read: the rest is dropped */
                continue;
            }
            waiting = 1;
        }
        ev = 0;
        if (s->connecting || s->wbuf)
            ev |= POLLOUT;
        if (s->can_send && !s->host_closed && !s->connecting && roomy)
            ev |= POLLIN;
        /* a descriptor nothing is wanted from stays out: poll() reports its hang-up regardless */
        s->pi = ev ? ps_add(ps, s->fd, ev) : -1;
    }
    return waiting;
}

static void stream_dispatch(struct conn *c, struct stream *s, short re)
{
    if (s->connecting) {
        int err = 0;
        socklen_t el = sizeof(err);
        if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &err, &el) < 0)
            err = errno;
        if (err) {
            logmsg(LOG_INFO, "%s: stream %u: connect: %s", c->name, s->local_id, strerror(err));
            stream_close(c, s, 1);
            return;
        }
        s->connecting = 0;
        s->can_send = 1;
        conn_send(c, A_OKAY, s->local_id, s->remote_id, NULL, 0);
        return;
    }
    if (s->wbuf && (re & (POLLOUT | POLLERR | POLLHUP))) {
        ssize_t n = write(s->fd, s->wbuf + s->woff, s->wlen - s->woff);
        if (n < 0 && errno != EAGAIN && errno != EINTR) {
            /* the service is gone; what it left to read (a pty's last output) is still read below */
            free(s->wbuf);
            s->wbuf = NULL;
            if (s->host_closed) {
                stream_close(c, s, 0);
                return;
            }
        } else if (n > 0) {
            s->woff += (size_t)n;
            s->close_by = now_seconds() + LINGER_SECONDS;
            if (s->woff == s->wlen) {
                free(s->wbuf);
                s->wbuf = NULL;
                if (s->host_closed) {
                    stream_close(c, s, 0);
                    return;
                }
                conn_send(c, A_OKAY, s->local_id, s->remote_id, NULL, 0);
            }
        }
    }
    if (s->can_send && !s->host_closed && (re & (POLLIN | POLLERR | POLLHUP))) {
        static uint8_t buf[SERVICE_CHUNK];
        size_t want = c->max_payload < SERVICE_CHUNK ? c->max_payload : SERVICE_CHUNK;
        ssize_t n = read(s->fd, buf, want);
        if (n > 0) {
            conn_send(c, A_WRTE, s->local_id, s->remote_id, buf, (size_t)n);
            s->can_send = 0;
            return;
        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        /* the end, or an error: a pty whose last user is gone answers EIO */
        stream_close(c, s, 1);
    }
}

void conn_dispatch(struct conn *c, struct pollset *ps)
{
    short re;

    for (int i = 0; i < MAX_STREAMS && !c->dead; i++) {
        struct stream *s = &c->st.s[i];
        if (!s->local_id || s->pi < 0)
            continue;
        re = ps->p[s->pi].revents;
        s->pi = -1;
        if (re)
            stream_dispatch(c, s, re);
    }
    if (c->dead)
        return;
    re = c->pi >= 0 ? ps->p[c->pi].revents : 0;
    c->pi = -1;
    if (re & (POLLIN | POLLERR | POLLHUP)) {
        static uint8_t buf[64 * 1024];
        ssize_t n = read(c->fd, buf, sizeof(buf));
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            logmsg(LOG_INFO, "%s: gone%s%s", c->name, n < 0 ? ": " : "", n < 0 ? strerror(errno) : "");
            c->dead = 1;
            c->io_gone = 1;
            return;
        }
        if (n > 0)
            c->last_rx = now_seconds();
        if (n > 0 && conn_feed(c, buf, (size_t)n) < 0) {
            c->dead = 1;
            return;
        }
    }
    /* written at once, whatever poll() said: an answer does not wait for the next turn */
    while (c->out_head) {
        struct outbuf *o = c->out_head;
        ssize_t n = write(c->fd, o->data + o->off, o->len - o->off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN) {
                logmsg(LOG_INFO, "%s: gone: %s", c->name, strerror(errno));
                c->dead = 1;
                c->io_gone = 1;
            }
            break;
        }
        o->off += (size_t)n;
        c->out_bytes -= (size_t)n;
        if (o->off < o->len)
            break;
        c->out_head = o->next;
        if (!c->out_head)
            c->out_tail = NULL;
        free(o);
    }
}
