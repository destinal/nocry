// SPDX-License-Identifier: MIT
/* nocry-adbd: the USB transport, through the kernel's FunctionFS.
 *
 * ep0 takes the descriptors and gives the events; it stays open for the daemon's whole life, as
 * closing it takes the function away from the gadget.  The two bulk endpoints cannot be polled,
 * so each direction has a small process that reads from one side and writes to the other, with
 * a socket to the daemon in between: to the daemon a USB host looks like a TCP one. */
#define _GNU_SOURCE
#include "adbd.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define FFS_DESCRIPTORS_MAGIC 1u
#define FFS_STRINGS_MAGIC 2u
#define FFS_DESCRIPTORS_MAGIC_V2 3u
#define FFS_HAS_FS_DESC 1u
#define FFS_HAS_HS_DESC 2u
#define FFS_HAS_SS_DESC 4u

#define ADB_CLASS 0xff
#define ADB_SUBCLASS 0x42
#define ADB_PROTOCOL 0x01
#define INTERFACE_NAME "ADB Interface"

/* One read or write on an endpoint.  A multiple of every bulk packet size (64, 512, 1024), so a
 * payload cut into such pieces still is one transfer to the host; small enough for the kernel
 * to find the memory. */
#define USB_CHUNK 16384u

static struct {
    const char *dir;
    int given_fds;
    int ep0, ep_out, ep_in;
    int ready;   /* descriptors written, endpoints open */
    int enabled; /* the host has configured the interface */
    time_t retry_at;
    pid_t pump_out, pump_in;
    struct conn *conn;
    int pi;
    int logged_wait;
} usb = { .ep0 = -1, .ep_out = -1, .ep_in = -1, .pi = -1 };

static time_t now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

/* Every line about USB carries the time since boot, as the kernel's own log does: on a board the
 * question is what came in which order around a bind. */
static void ulog(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void ulog(int level, const char *fmt, ...)
{
    char text[400];
    struct timespec ts;
    va_list ap;

    if (level > cfg.verbose)
        return;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    logmsg(level, "usb: [%ld.%03ld] %s", (long)ts.tv_sec, ts.tv_nsec / 1000000, text);
}

/* ---- descriptors ---- */

static uint8_t *put_interface(uint8_t *p)
{
    *p++ = 9;    /* bLength */
    *p++ = 4;    /* bDescriptorType: interface */
    *p++ = 0;    /* bInterfaceNumber: the kernel renumbers */
    *p++ = 0;    /* bAlternateSetting */
    *p++ = 2;    /* bNumEndpoints */
    *p++ = ADB_CLASS;
    *p++ = ADB_SUBCLASS;
    *p++ = ADB_PROTOCOL;
    *p++ = 1;    /* iInterface: the first string */
    return p;
}

static uint8_t *put_endpoint(uint8_t *p, uint8_t address, unsigned max_packet, int companion)
{
    *p++ = 7;    /* bLength */
    *p++ = 5;    /* bDescriptorType: endpoint */
    *p++ = address;
    *p++ = 2;    /* bmAttributes: bulk */
    *p++ = (uint8_t)max_packet;
    *p++ = (uint8_t)(max_packet >> 8);
    *p++ = 0;    /* bInterval */
    if (companion) {
        *p++ = 6;    /* bLength */
        *p++ = 0x30; /* bDescriptorType: SuperSpeed endpoint companion */
        *p++ = 0;    /* bMaxBurst */
        *p++ = 0;    /* bmAttributes */
        *p++ = 0;    /* wBytesPerInterval */
        *p++ = 0;
    }
    return p;
}

static uint8_t *put_speed(uint8_t *p, unsigned max_packet, int companion)
{
    p = put_interface(p);
    p = put_endpoint(p, 0x01, max_packet, companion); /* ep1: bulk OUT, host to device */
    p = put_endpoint(p, 0x82, max_packet, companion); /* ep2: bulk IN, device to host */
    return p;
}

size_t usb_descriptors(uint8_t *out, size_t cap, int with_super_speed, int legacy_v1)
{
    uint8_t *p = out;
    size_t len;

    if (cap < 128)
        return 0;
    if (legacy_v1) { /* kernels before 3.15: magic, length, two counts */
        put_le32(p, FFS_DESCRIPTORS_MAGIC);
        p += 8;
        put_le32(p, 3);
        put_le32(p + 4, 3);
        p += 8;
    } else {
        put_le32(p, FFS_DESCRIPTORS_MAGIC_V2);
        put_le32(p + 8, FFS_HAS_FS_DESC | FFS_HAS_HS_DESC | (with_super_speed ? FFS_HAS_SS_DESC : 0));
        p += 12;
        put_le32(p, 3); /* descriptors at full speed */
        put_le32(p + 4, 3); /* at high speed */
        p += 8;
        if (with_super_speed) {
            put_le32(p, 5);
            p += 4;
        }
    }
    p = put_speed(p, 64, 0);
    p = put_speed(p, 512, 0);
    if (with_super_speed && !legacy_v1)
        p = put_speed(p, 1024, 1);
    len = (size_t)(p - out);
    put_le32(out + 4, (uint32_t)len);
    return len;
}

size_t usb_strings(uint8_t *out, size_t cap)
{
    size_t len = 16 + 2 + sizeof(INTERFACE_NAME);

    if (cap < len)
        return 0;
    put_le32(out, FFS_STRINGS_MAGIC);
    put_le32(out + 4, (uint32_t)len);
    put_le32(out + 8, 1);  /* strings */
    put_le32(out + 12, 1); /* languages */
    out[16] = 0x09;        /* 0x0409: English (United States) */
    out[17] = 0x04;
    memcpy(out + 18, INTERFACE_NAME, sizeof(INTERFACE_NAME));
    return len;
}

/* ---- the two pumps ---- */

static int valid_header(const uint8_t *h)
{
    struct amessage m;
    msg_decode(&m, h);
    return msg_check(&m, MAX_PAYLOAD) == 0;
}

/* host to daemon.  The host sends a header as one transfer and a payload as the next; the reads
 * ask for exactly what the header announces, so nothing depends on where transfers end. */
static void pump_from_host(int ep, int sock)
{
    static uint8_t buf[USB_CHUNK];
    int lost = 0, idle = 0;

    for (;;) {
        ssize_t n = read(ep, buf, lost ? USB_CHUNK : MSG_HEADER);
        uint32_t left;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ulog(LOG_INFO, "ep1 (out): read failed: %s", strerror(errno));
            _exit(1);
        }
        if (n == 0) {
            /* a zero-length packet ends a transfer that is a multiple of the packet size */
            if (++idle > 64)
                usleep(10000);
            if (idle > 3000)
                _exit(1);
            continue;
        }
        idle = 0;
        if (n != MSG_HEADER || !valid_header(buf)) {
            /* out of step: transfers are dropped until one is a header and nothing else */
            if (!lost)
                ulog(LOG_ERR, "%zd bytes that are not a message header; looking for the next header", n);
            lost = 1;
            continue;
        }
        lost = 0;
        left = get_le32(buf + 12);
        if (write_full(sock, buf, MSG_HEADER) < 0)
            _exit(0);
        while (left) {
            n = read(ep, buf, left < USB_CHUNK ? left : USB_CHUNK);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                ulog(LOG_INFO, "ep1 (out): read failed: %s", strerror(errno));
                _exit(1);
            }
            if (n == 0) {
                if (++idle > 64)
                    usleep(10000);
                if (idle > 3000)
                    _exit(1);
                continue;
            }
            idle = 0;
            if (write_full(sock, buf, (size_t)n) < 0)
                _exit(0);
            left -= (uint32_t)n;
        }
    }
}

/* daemon to host: the header as one transfer, the payload as another, as hosts read them */
static void pump_to_host(int sock, int ep)
{
    static uint8_t buf[USB_CHUNK];

    for (;;) {
        uint32_t left;
        if (read_full(sock, buf, MSG_HEADER) < 0)
            _exit(0);
        left = get_le32(buf + 12);
        if (write_full(ep, buf, MSG_HEADER) < 0) {
            ulog(LOG_INFO, "ep2 (in): write failed: %s", strerror(errno));
            _exit(1);
        }
        while (left) {
            size_t n = left < USB_CHUNK ? left : USB_CHUNK;
            if (read_full(sock, buf, n) < 0)
                _exit(0);
            if (write_full(ep, buf, n) < 0) {
                ulog(LOG_INFO, "ep2 (in): write failed: %s", strerror(errno));
                _exit(1);
            }
            left -= (uint32_t)n;
        }
    }
}

static void stop_pump(pid_t *pid)
{
    if (*pid > 0 && child_alive(*pid))
        kill(*pid, SIGKILL);
    *pid = 0;
}

static void stop_connection(void)
{
    stop_pump(&usb.pump_out);
    stop_pump(&usb.pump_in);
    if (usb.conn) {
        usb.conn->dead = 1; /* the main loop frees it and tells usb_conn_gone() */
        usb.conn = NULL;
    }
}

static void start_connection(void)
{
    int sv[2], keep[2];

    stop_connection();
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
        ulog(LOG_ERR, "socketpair: %s", strerror(errno));
        usb.retry_at = now() + 1;
        return;
    }
    keep[0] = sv[1];
    keep[1] = usb.ep_out;
    usb.pump_out = fork_child(keep, 2);
    if (usb.pump_out == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL); /* a read on an endpoint may never return: not left behind */
        pump_from_host(usb.ep_out, sv[1]);
    }
    keep[1] = usb.ep_in;
    usb.pump_in = fork_child(keep, 2);
    if (usb.pump_in == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        pump_to_host(sv[1], usb.ep_in);
    }
    close(sv[1]);
    if (usb.pump_out < 0 || usb.pump_in < 0 || !(usb.conn = conn_new(sv[0], 1, "usb"))) {
        ulog(LOG_ERR, "cannot start: %s", strerror(errno));
        if (!usb.conn)
            close(sv[0]);
        stop_connection();
        usb.retry_at = now() + 1;
        return;
    }
    set_nonblock(sv[0]);
    conn_register(usb.conn);
    usb.retry_at = 0;
    ulog(LOG_DEBUG, "serving the endpoints (processes %d and %d)", (int)usb.pump_out, (int)usb.pump_in);
}

/* The main loop calls this for every connection it frees. */
void usb_conn_gone(struct conn *c)
{
    if (c != usb.conn)
        return;
    /* not our doing: a pump met an error.  Both go, and if the host is still there a new pair starts. */
    usb.conn = NULL;
    stop_pump(&usb.pump_out);
    stop_pump(&usb.pump_in);
    if (usb.enabled)
        usb.retry_at = now() + 1;
}

/* The main loop calls this for every child that ended.  A pump that ends by itself met an error
 * on its endpoint; its partner still holds the socket, so nothing else would tell. */
void usb_child_reaped(pid_t pid)
{
    if (pid <= 0 || (pid != usb.pump_out && pid != usb.pump_in))
        return;
    ulog(LOG_INFO, "an endpoint failed%s", usb.enabled ? "; starting over in a second" : "");
    stop_connection();
    if (usb.enabled)
        usb.retry_at = now() + 1;
}

/* ---- ep0 ---- */

static void close_all(void)
{
    stop_connection();
    if (usb.ep0 >= 0)
        ulog(LOG_INFO, "ep0%s closed", usb.ep_out >= 0 ? ", ep1 and ep2" : "");
    if (usb.ep_out >= 0)
        close(usb.ep_out);
    if (usb.ep_in >= 0)
        close(usb.ep_in);
    if (usb.ep0 >= 0)
        close(usb.ep0);
    usb.ep0 = usb.ep_out = usb.ep_in = -1;
    usb.ready = usb.enabled = 0;
}

static int write_once(int fd, const uint8_t *data, size_t len)
{
    ssize_t n;
    do
        n = write(fd, data, len);
    while (n < 0 && errno == EINTR);
    return n == (ssize_t)len ? 0 : -1;
}

static int open_ep(const char *name, int flags)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", usb.dir, name);
    return open(path, flags | O_CLOEXEC);
}

static void try_open(void)
{
    uint8_t blob[256];
    size_t len;

    if (!usb.given_fds) {
        usb.ep0 = open_ep("ep0", O_RDWR);
        if (usb.ep0 < 0) {
            if (!usb.logged_wait)
                ulog(LOG_INFO, "%s/ep0: %s; trying again every second", usb.dir, strerror(errno));
            usb.logged_wait = 1;
            usb.retry_at = now() + 1;
            return;
        }
    }
    /* each blob in one write, the descriptors first.  A kernel that does not know a format
     * answers EINVAL (ENOSYS for a flag) and is offered the one before: without SuperSpeed, then the first layout. */
    for (int i = 0;; i++) {
        len = usb_descriptors(blob, sizeof(blob), i == 0, i == 2);
        if (write_once(usb.ep0, blob, len) == 0) {
            ulog(LOG_INFO, "ep0: descriptors written (%zu bytes: %s)", len,
                 i == 0 ? "full, high and super speed" : i == 1 ? "full and high speed" : "full and high speed, first format");
            break;
        }
        if ((errno != EINVAL && errno != ENOSYS) || i == 2) {
            ulog(usb.logged_wait ? LOG_DEBUG : LOG_ERR, "ep0 did not take the descriptors: %s", strerror(errno));
            goto fail;
        }
    }
    len = usb_strings(blob, sizeof(blob));
    if (write_once(usb.ep0, blob, len) < 0) {
        ulog(usb.logged_wait ? LOG_DEBUG : LOG_ERR, "ep0 did not take the strings: %s", strerror(errno));
        goto fail;
    }
    ulog(LOG_INFO, "ep0: strings written (%zu bytes)", len);
    if (!usb.given_fds) {
        usb.ep_out = open_ep("ep1", O_RDONLY);
        usb.ep_in = open_ep("ep2", O_WRONLY);
        if (usb.ep_out < 0 || usb.ep_in < 0) {
            ulog(usb.logged_wait ? LOG_DEBUG : LOG_ERR, "%s/ep1, ep2: %s", usb.dir, strerror(errno));
            goto fail;
        }
    }
    set_nonblock(usb.ep0);
    usb.ready = 1;
    usb.retry_at = 0;
    usb.logged_wait = 0;
    ulog(LOG_INFO, "ep1 (out) and ep2 (in) open%s%s; waiting for the host", usb.given_fds ? "" : " in ", usb.given_fds ? "" : usb.dir);
    return;
fail:
    if (usb.given_fds)
        exit(1);
    usb.logged_wait = 1; /* said once; the tries that follow are quiet */
    close_all();
    usb.retry_at = now() + 1;
}

static const char *event_name(unsigned t)
{
    static const char *const names[] = { "BIND", "UNBIND", "ENABLE", "DISABLE", "SETUP", "SUSPEND", "RESUME" };
    return t < 7 ? names[t] : "?";
}

static void handle_event(const struct usb_ffs_event *e)
{
    uint8_t none = 0;

    if (e->type == FFS_SETUP)
        ulog(LOG_INFO, "SETUP (bRequestType %#x, bRequest %#x, wValue %#x, wIndex %#x, wLength %u): refused", e->setup[0], e->setup[1],
             e->setup[2] | e->setup[3] << 8, e->setup[4] | e->setup[5] << 8, (unsigned)(e->setup[6] | e->setup[7] << 8));
    else
        ulog(LOG_INFO, "%s", event_name(e->type));
    switch (e->type) {
    case FFS_ENABLE:
        usb.enabled = 1;
        start_connection();
        break;
    case FFS_DISABLE: /* the cable, a reset, another configuration */
    case FFS_UNBIND:  /* the gadget left its controller: the board became a USB host, or is being set up anew */
        usb.enabled = 0;
        usb.retry_at = 0;
        stop_connection();
        break;
    case FFS_SETUP:
        /* adb has no control requests of its own.  A request is refused by transferring in the
         * direction it does not have: a read for one that wants data, a write for the others. */
        if (e->setup[0] & 0x80) {
            if (read(usb.ep0, &none, 0) < 0) {
                /* EL2HLT: stalled, as meant */
            }
        } else if (write(usb.ep0, &none, 0) < 0) {
            /* likewise */
        }
        break;
    case FFS_BIND:    /* waiting for ENABLE */
    case FFS_SUSPEND: /* the streams stay: the host resumes where it was */
    case FFS_RESUME:
    default:
        break;
    }
}

/* ---- for the main loop ---- */

void usb_use_dir(const char *dir)
{
    usb.dir = dir;
}

int usb_use_fds(const char *spec)
{
    char tail;
    if (sscanf(spec, "%d,%d,%d%c", &usb.ep0, &usb.ep_out, &usb.ep_in, &tail) != 3 || usb.ep0 < 0 || usb.ep_out < 0 || usb.ep_in < 0)
        return -1;
    usb.given_fds = 1;
    usb.dir = "(descriptors given)";
    set_cloexec(usb.ep0);
    set_cloexec(usb.ep_out);
    set_cloexec(usb.ep_in);
    return 0;
}

int usb_wanted(void)
{
    return usb.dir != NULL;
}

int usb_pending(void)
{
    return usb.dir && (!usb.ready || usb.retry_at);
}

void usb_tick(void)
{
    if (!usb.dir)
        return;
    if (!usb.ready) {
        if (now() >= usb.retry_at)
            try_open();
    } else if (usb.retry_at && now() >= usb.retry_at) {
        usb.retry_at = 0;
        if (usb.enabled && !usb.conn)
            start_connection();
    }
}

void usb_prepare(struct pollset *ps)
{
    usb.pi = usb.ready ? ps_add(ps, usb.ep0, POLLIN) : -1;
}

void usb_dispatch(struct pollset *ps)
{
    struct usb_ffs_event ev[4];
    ssize_t n;

    if (usb.pi < 0 || !ps->p[usb.pi].revents)
        return;
    n = read(usb.ep0, ev, sizeof(ev));
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n <= 0) {
        if (usb.given_fds) {
            ulog(LOG_INFO, "ep0 closed");
            usb_shutdown();
            exit(0);
        }
        /* the function was taken away under us (unmounted, the gadget removed): start from nothing */
        ulog(LOG_ERR, "ep0: %s; opening %s again", n < 0 ? strerror(errno) : "closed", usb.dir);
        close_all();
        usb.retry_at = now() + 1;
        return;
    }
    for (size_t i = 0; i < (size_t)n / sizeof(ev[0]); i++)
        handle_event(&ev[i]);
}

void usb_shutdown(void)
{
    stop_pump(&usb.pump_out);
    stop_pump(&usb.pump_in);
}
