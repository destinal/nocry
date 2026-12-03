// SPDX-License-Identifier: MIT
/* nocry-adbd, a small adb daemon: what its parts share. */
#ifndef NOCRY_ADBD_H
#define NOCRY_ADBD_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <poll.h>

#define ADBD_VERSION "0.2.0"

/* ---- the transport protocol (protocol.txt) ---- */

#define A_SYNC 0x434e5953u
#define A_CNXN 0x4e584e43u
#define A_AUTH 0x48545541u
#define A_OPEN 0x4e45504fu
#define A_OKAY 0x59414b4fu
#define A_CLSE 0x45534c43u
#define A_WRTE 0x45545257u
#define A_STLS 0x534c5453u

#define A_VERSION_MIN 0x01000000u           /* every payload carries a checksum */
#define A_VERSION_SKIP_CHECKSUM 0x01000001u /* checksums are neither sent nor checked */
#define A_VERSION A_VERSION_SKIP_CHECKSUM

#define MAX_PAYLOAD_V1 4096u         /* what clients of the 2013 era use, and the least we accept */
#define MAX_PAYLOAD (1024u * 1024u)  /* what current clients offer */
/* On a serial line: a megabyte in one message overruns the receive buffers of some boards' UART
 * drivers (seen: a push that died after the first one), and one lost byte costs the whole message */
#define MAX_PAYLOAD_TTY (16u * 1024u)
#define MSG_HEADER 24

struct amessage {
    uint32_t command, arg0, arg1, data_length, data_check, magic;
};

static inline uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline void put_le64(uint8_t *p, uint64_t v)
{
    put_le32(p, (uint32_t)v); put_le32(p + 4, (uint32_t)(v >> 32));
}

void msg_encode(uint8_t out[MSG_HEADER], const struct amessage *m);
void msg_decode(struct amessage *m, const uint8_t in[MSG_HEADER]);
/* 0: a header one can act on; -1: the magic is wrong or the command unknown; -2: the payload is too long */
int msg_check(const struct amessage *m, uint32_t max_payload);
uint32_t msg_checksum(const uint8_t *data, size_t len);

/* ---- streams of one connection ---- */

#define MAX_STREAMS 64

struct stream {
    uint32_t local_id;  /* ours; 0: the slot is free */
    uint32_t remote_id; /* the host's */
    int fd;             /* the service's end */
    pid_t pid;          /* a child to hang up when the stream closes, or 0 */
    int pi;             /* index in the poll set of this turn, or -1 */
    unsigned connecting : 1;  /* a forward whose connect() has not finished: no OKAY sent yet */
    unsigned can_send : 1;    /* the host has acknowledged our last WRTE */
    unsigned host_closed : 1; /* the host closed; what it wrote before is still being delivered */
    uint8_t *wbuf;            /* the host's WRTE not yet taken by the service */
    size_t wlen, woff;
    long close_by;            /* with host_closed: when to stop waiting for the service */
};

struct stream_table {
    struct stream s[MAX_STREAMS];
    uint32_t next_id;
    int count;
};

void st_init(struct stream_table *t);
/* NULL when the table is full, remote_id is 0 or the host already has a stream with that id */
struct stream *st_alloc(struct stream_table *t, uint32_t remote_id);
struct stream *st_find(struct stream_table *t, uint32_t local_id);
void st_free(struct stream_table *t, struct stream *s);

/* ---- a connection: one host on one transport ---- */

struct outbuf {
    struct outbuf *next;
    size_t len, off;
    uint8_t data[];
};

#define OUT_HIGH_WATER (4u * 1024u * 1024u) /* above this nothing more is read from the host or the services */

struct conn {
    struct conn *next;
    int fd;
    int is_usb;
    int is_tty;         /* a serial line: never closed, reset in place, resynchronised (tty.c) */
    int force_checksum; /* tty: answer with the first protocol version, whose payloads carry checksums */
    int io_gone;        /* tty: the line itself failed (not just what came over it) */
    long last_rx;       /* tty: when the host's last bytes came */
    long announce_at;   /* tty: when to say CNXN unasked again */
    int origin; /* the TCP listener it came in through */
    char name[64];
    int online;
    uint32_t version, max_payload;
    uint8_t hdr[MSG_HEADER];
    size_t hdr_got;
    int have_hdr;
    struct amessage msg;
    uint8_t *payload;
    size_t payload_got;
    struct outbuf *out_head, *out_tail;
    size_t out_bytes;
    struct stream_table st;
    int pi;
    int dead;
};

struct pollset {
    struct pollfd *p;
    int n, cap;
};
int ps_add(struct pollset *ps, int fd, short events);

struct conn *conn_new(int fd, int is_usb, const char *name);
/* a serial line's: CNXN without having been asked, so that a host knows it may write */
void conn_announce(struct conn *c);
/* a serial line's: every stream closed, what was queued dropped, as before the host's CNXN */
void conn_reset(struct conn *c);
void conn_free(struct conn *c);
/* Takes bytes from the host. -1: the connection is to be closed. */
int conn_feed(struct conn *c, const uint8_t *data, size_t len);
/* 1 when something of this connection waits for time to pass: the loop then looks again within a second */
int conn_prepare(struct conn *c, struct pollset *ps);
void conn_dispatch(struct conn *c, struct pollset *ps);

/* ---- services ---- */

struct service {
    int fd;
    pid_t pid;
    int connecting;
};
/* 0 and *out filled, or -1 (the reason has been logged) */
int service_open(const char *name, struct service *out);
/* tests put their own in here */
extern int (*service_open_hook)(const char *name, struct service *out);

struct shell_request {
    const char *command; /* NULL or "": an interactive shell */
    const char *term;    /* NULL: the default */
    int pty;
    int v2;              /* the shell protocol: separate stderr, exit status, window size */
    int stderr_to_log;   /* exec: only stdout goes to the host */
};
int shell_start(const struct shell_request *r, struct service *out);
/* the shell protocol's window size text "ROWSxCOLS,XPIXELSxYPIXELS" */
int shell_parse_winsize(const char *text, size_t len, unsigned short out[4]);
int command_start(const char *command, const char *arg, struct service *out);
int message_service(const char *text, struct service *out);

void sync_serve(int fd);
int sync_start(struct service *out);
/* the encodings, apart from the i/o so that tests can reach them */
#define SYNC_STAT_V1_SIZE 16
#define SYNC_STAT_V2_SIZE 72
#define SYNC_DENT_V1_SIZE 20
#define SYNC_DENT_V2_SIZE 76
#define SYNC_DATA_MAX (64u * 1024u)
#define SYNC_PATH_MAX 1024u
#define SYNC_ID(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
void sync_encode_stat_v1(uint8_t out[SYNC_STAT_V1_SIZE], uint32_t id, const struct stat *st);
void sync_encode_stat_v2(uint8_t out[SYNC_STAT_V2_SIZE], uint32_t id, int err, const struct stat *st);
uint32_t sync_wire_errno(int err);
/* "PATH,MODE" of SEND: cuts the string at the last comma; -1 when there is no decimal mode */
int sync_split_send(char *spec, uint32_t *mode);

/* ---- transports ---- */

int tcp_add_listener(const char *spec); /* "ADDR:PORT" or "[V6ADDR]:PORT"; -1: not an address */
void tcp_use_file(const char *path);
void tcp_reload(void);
int tcp_pending(void);
void tcp_tick(void);
void tcp_prepare(struct pollset *ps);
void tcp_dispatch(struct pollset *ps);

int tty_add(const char *spec); /* "DEV[,BAUD|max][,checksum]"; -1: not understood, -2: the kernel's console */
int tty_wanted(void);
int tty_pending(void);
void tty_tick(void);
int tty_conn_dead(struct conn *c); /* 1: reset in place, it stays */

void usb_use_dir(const char *dir);
int usb_use_fds(const char *spec); /* "EP0,OUT,IN": descriptors already open (tests, supervisors) */
int usb_wanted(void);
int usb_pending(void);
void usb_tick(void);
void usb_prepare(struct pollset *ps);
void usb_dispatch(struct pollset *ps);
void usb_conn_gone(struct conn *c);
void usb_child_reaped(pid_t pid);
void usb_shutdown(void);
/* the blobs written to ep0; returns the length */
size_t usb_descriptors(uint8_t *out, size_t cap, int with_super_speed, int legacy_v1);
size_t usb_strings(uint8_t *out, size_t cap);

struct usb_ffs_event { /* linux/usb/functionfs.h, struct usb_functionfs_event */
    uint8_t setup[8];
    uint8_t type;
    uint8_t pad[3];
};
enum { FFS_BIND, FFS_UNBIND, FFS_ENABLE, FFS_DISABLE, FFS_SETUP, FFS_SUSPEND, FFS_RESUME };

/* ---- the daemon ---- */

struct config {
    const char *shell;
    const char *reboot_cmd;
    const char *term;
    char banner[1024]; /* "device::[PROPS;]features=..." */
    int verbose;
};
extern struct config cfg;
#define FEATURES "shell_v2,stat_v2,ls_v2,fixed_push_mkdir,fixed_push_symlink_timestamp,sendrecv_v2"

void conn_register(struct conn *c);
int conn_count(int is_usb);
void conn_close_origin(int origin);
#define MAX_TCP_CLIENTS 16

/* ---- small things ---- */

void logmsg(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define LOG_ERR 0
#define LOG_INFO 1
#define LOG_DEBUG 2
#define LOG_TRACE 3

long now_seconds(void); /* a clock that only goes forward */
int set_nonblock(int fd);
int set_cloexec(int fd);
/* 0, or -1 with errno (0 for an early end) */
int read_full(int fd, void *buf, size_t len);
int write_full(int fd, const void *buf, size_t len);

void child_add(pid_t pid);
void child_remove(pid_t pid);
int child_alive(pid_t pid);
/* fork() for a helper or a command: in the child the daemon's signal handling is undone and
 * every descriptor above 2 is closed, except the ones in keep[] */
pid_t fork_child(const int *keep, int nkeep);
extern int max_fd;

#endif
