// SPDX-License-Identifier: MIT
/* nocry-adbd: unit tests - framing, the stream table, sync's encodings, the USB descriptors,
 * and the connection's handling of messages with services replaced by socket pairs. */
#define _GNU_SOURCE
#include "adbd.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct config cfg = { .shell = "/bin/sh", .term = "xterm", .verbose = -1, .banner = "device::features=" FEATURES };

void conn_register(struct conn *c) { (void)c; }
int conn_count(int is_usb) { (void)is_usb; return 0; }
void conn_close_origin(int origin) { (void)origin; }

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

/* ---- framing ---- */

static void test_framing(void)
{
    struct amessage m = { A_WRTE, 0x11223344, 5, 3, 0x61 + 0x62 + 0x63, A_WRTE ^ 0xffffffffu }, d;
    uint8_t h[MSG_HEADER];
    static const uint8_t want[MSG_HEADER] = {
        'W', 'R', 'T', 'E', 0x44, 0x33, 0x22, 0x11, 5, 0, 0, 0, 3, 0, 0, 0, 0x26, 1, 0, 0, 0xa8, 0xad, 0xab, 0xba,
    };

    msg_encode(h, &m);
    CHECK(memcmp(h, want, MSG_HEADER) == 0);
    msg_decode(&d, h);
    CHECK(memcmp(&d, &m, sizeof(m)) == 0);
    CHECK(msg_check(&d, 4096) == 0);
    CHECK(msg_checksum((const uint8_t *)"abc", 3) == 0x126);
    CHECK(msg_checksum(NULL, 0) == 0);
    d.magic ^= 1;
    CHECK(msg_check(&d, 4096) == -1);
    d = m;
    d.data_length = 4097;
    CHECK(msg_check(&d, 4096) == -2);
    d.data_length = 0xffffffffu;
    CHECK(msg_check(&d, MAX_PAYLOAD) == -2);
    d = m;
    d.command = 0x12345678;
    d.magic = d.command ^ 0xffffffffu;
    CHECK(msg_check(&d, 4096) == -1); /* a magic that fits, a command that is none */
    CHECK(A_CNXN == SYNC_ID('C', 'N', 'X', 'N') && A_OPEN == SYNC_ID('O', 'P', 'E', 'N') &&
          A_OKAY == SYNC_ID('O', 'K', 'A', 'Y') && A_CLSE == SYNC_ID('C', 'L', 'S', 'E') &&
          A_WRTE == SYNC_ID('W', 'R', 'T', 'E') && A_AUTH == SYNC_ID('A', 'U', 'T', 'H') &&
          A_STLS == SYNC_ID('S', 'T', 'L', 'S') && A_SYNC == SYNC_ID('S', 'Y', 'N', 'C'));
}

/* ---- the stream table ---- */

static void test_streams(void)
{
    struct stream_table t;
    struct stream *s, *first;
    uint32_t last = 0;

    st_init(&t);
    CHECK(st_alloc(&t, 0) == NULL);
    CHECK(st_find(&t, 0) == NULL);
    CHECK(st_find(&t, 1) == NULL);
    first = st_alloc(&t, 100);
    CHECK(first && first->local_id != 0 && first->remote_id == 100 && first->fd == -1);
    CHECK(st_alloc(&t, 100) == NULL); /* the host has that one already */
    CHECK(t.count == 1);
    last = first->local_id;
    for (int i = 1; i < MAX_STREAMS; i++) {
        s = st_alloc(&t, 100 + (uint32_t)i);
        CHECK(s && s->local_id > last);
        if (s)
            last = s->local_id;
    }
    CHECK(t.count == MAX_STREAMS);
    CHECK(st_alloc(&t, 5000) == NULL); /* full */
    CHECK(st_find(&t, first->local_id) == first);
    uint32_t old = first->local_id;
    st_free(&t, first);
    CHECK(t.count == MAX_STREAMS - 1);
    CHECK(st_find(&t, old) == NULL);
    s = st_alloc(&t, 100); /* the slot again, under a new id */
    CHECK(s == first && s->local_id > last);
    CHECK(st_find(&t, old) == NULL);
    st_free(&t, s);
    st_free(&t, s); /* twice does nothing */
    CHECK(t.count == MAX_STREAMS - 1);
}

/* ---- sync ---- */

static void test_sync(void)
{
    struct stat st;
    uint8_t b[SYNC_STAT_V2_SIZE];
    char spec[64];
    uint32_t mode = 0;

    memset(&st, 0, sizeof(st));
    st.st_mode = 0100644;
    st.st_size = (off_t)0x123456789aLL; /* past 4 GiB */
    st.st_mtime = 0x65000000;
    st.st_atime = 1;
    st.st_ctime = 2;
    st.st_dev = 0x1122;
    st.st_ino = 0x3344556677LL;
    st.st_nlink = 3;
    st.st_uid = 1000;
    st.st_gid = 1001;
    sync_encode_stat_v1(b, SYNC_ID('S', 'T', 'A', 'T'), &st);
    CHECK(memcmp(b, "STAT", 4) == 0 && get_le32(b + 4) == 0100644 && get_le32(b + 8) == 0x3456789a && get_le32(b + 12) == 0x65000000);
    sync_encode_stat_v1(b, SYNC_ID('S', 'T', 'A', 'T'), NULL);
    CHECK(get_le32(b + 4) == 0 && get_le32(b + 8) == 0 && get_le32(b + 12) == 0);
    sync_encode_stat_v2(b, SYNC_ID('S', 'T', 'A', '2'), 0, &st);
    CHECK(memcmp(b, "STA2", 4) == 0 && get_le32(b + 4) == 0);
    CHECK(get_le32(b + 8) == 0x1122 && get_le32(b + 12) == 0);
    CHECK(get_le32(b + 16) == 0x44556677 && get_le32(b + 20) == 0x33);
    CHECK(get_le32(b + 24) == 0100644 && get_le32(b + 28) == 3 && get_le32(b + 32) == 1000 && get_le32(b + 36) == 1001);
    CHECK(get_le32(b + 40) == 0x3456789a && get_le32(b + 44) == 0x12);
    CHECK(get_le32(b + 48) == 1 && get_le32(b + 56) == 0x65000000 && get_le32(b + 60) == 0 && get_le32(b + 64) == 2);
    sync_encode_stat_v2(b, SYNC_ID('L', 'S', 'T', '2'), ENOENT, &st);
    CHECK(memcmp(b, "LST2", 4) == 0 && get_le32(b + 4) == 2);
    for (int i = 8; i < SYNC_STAT_V2_SIZE; i++)
        CHECK(b[i] == 0);
    /* the wire has one set of numbers, whatever this machine's are */
    CHECK(sync_wire_errno(0) == 0 && sync_wire_errno(ENOENT) == 2 && sync_wire_errno(EACCES) == 13);
    CHECK(sync_wire_errno(ENAMETOOLONG) == 36 && sync_wire_errno(ELOOP) == 40 && sync_wire_errno(EOVERFLOW) == 75);
    CHECK(sync_wire_errno(ENOTDIR) == 20 && sync_wire_errno(EISDIR) == 21 && sync_wire_errno(ENOSPC) == 28);
    CHECK(sync_wire_errno(999999) == 5);

    strcpy(spec, "/tmp/a file,with,commas,33188");
    CHECK(sync_split_send(spec, &mode) == 0 && strcmp(spec, "/tmp/a file,with,commas") == 0 && mode == 33188);
    strcpy(spec, "/tmp/nomode");
    CHECK(sync_split_send(spec, &mode) == -1);
    strcpy(spec, "/tmp/x,");
    CHECK(sync_split_send(spec, &mode) == -1);
    strcpy(spec, "/tmp/x,12a");
    CHECK(sync_split_send(spec, &mode) == -1);
    strcpy(spec, ",420");
    CHECK(sync_split_send(spec, &mode) == -1);
    strcpy(spec, "/x,99999999999999999999");
    CHECK(sync_split_send(spec, &mode) == -1);
}

static void test_winsize(void)
{
    unsigned short v[4];
    CHECK(shell_parse_winsize("24x80,0x0", 9, v) == 0 && v[0] == 24 && v[1] == 80 && v[2] == 0 && v[3] == 0);
    CHECK(shell_parse_winsize("50x132,1056x800", 15, v) == 0 && v[0] == 50 && v[1] == 132 && v[2] == 1056 && v[3] == 800);
    CHECK(shell_parse_winsize("50x132", 6, v) == -1);
    CHECK(shell_parse_winsize("", 0, v) == -1);
    CHECK(shell_parse_winsize("1x2,3x4junk", 11, v) == -1);
    CHECK(shell_parse_winsize("70000x2,3x4", 11, v) == -1);
}

/* ---- the USB descriptors, byte for byte ---- */

static void test_usb_blobs(void)
{
    static const uint8_t v2_ss[] = {
        3, 0, 0, 0, 105, 0, 0, 0, 7, 0, 0, 0, /* magic v2, length, flags: full, high, super */
        3, 0, 0, 0, 3, 0, 0, 0, 5, 0, 0, 0,   /* descriptors per speed */
        9, 4, 0, 0, 2, 0xff, 0x42, 0x01, 1,   /* interface: vendor class, adb, adb */
        7, 5, 0x01, 2, 64, 0, 0,              /* bulk out, 64 */
        7, 5, 0x82, 2, 64, 0, 0,              /* bulk in, 64 */
        9, 4, 0, 0, 2, 0xff, 0x42, 0x01, 1,
        7, 5, 0x01, 2, 0, 2, 0,               /* 512 */
        7, 5, 0x82, 2, 0, 2, 0,
        9, 4, 0, 0, 2, 0xff, 0x42, 0x01, 1,
        7, 5, 0x01, 2, 0, 4, 0, 6, 0x30, 0, 0, 0, 0, /* 1024, with its companion */
        7, 5, 0x82, 2, 0, 4, 0, 6, 0x30, 0, 0, 0, 0,
    };
    static const uint8_t strings[] = {
        2, 0, 0, 0, 32, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0x09, 0x04,
        'A', 'D', 'B', ' ', 'I', 'n', 't', 'e', 'r', 'f', 'a', 'c', 'e', 0,
    };
    uint8_t b[256];
    size_t n;

    n = usb_descriptors(b, sizeof(b), 1, 0);
    CHECK(n == sizeof(v2_ss) && memcmp(b, v2_ss, n) == 0);
    n = usb_descriptors(b, sizeof(b), 0, 0);
    CHECK(n == 66 && get_le32(b) == 3 && get_le32(b + 4) == 66 && get_le32(b + 8) == 3);
    CHECK(memcmp(b + 20, v2_ss + 24, 46) == 0);
    n = usb_descriptors(b, sizeof(b), 0, 1);
    CHECK(n == 62 && get_le32(b) == 1 && get_le32(b + 4) == 62 && get_le32(b + 8) == 3 && get_le32(b + 12) == 3);
    CHECK(memcmp(b + 16, v2_ss + 24, 46) == 0);
    n = usb_strings(b, sizeof(b));
    CHECK(n == sizeof(strings) && memcmp(b, strings, n) == 0);
    CHECK(usb_descriptors(b, 16, 1, 0) == 0);
}

/* ---- a connection, fed by hand ---- */

static int svc_peer = -1; /* the far end of the last service opened */
static int svc_refuse;

static int fake_service(const char *name, struct service *out)
{
    int sv[2];
    if (svc_refuse || strncmp(name, "ok", 2) != 0)
        return -1;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
        return -1;
    out->fd = sv[0];
    out->pid = 0;
    out->connecting = 0;
    svc_peer = sv[1];
    return 0;
}

static size_t make(uint8_t *out, uint32_t cmd, uint32_t a0, uint32_t a1, const void *data, size_t len, int checksum)
{
    struct amessage m = { cmd, a0, a1, (uint32_t)len, checksum ? msg_checksum(data, len) : 0, cmd ^ 0xffffffffu };
    msg_encode(out, &m);
    if (len)
        memcpy(out + MSG_HEADER, data, len);
    return MSG_HEADER + len;
}

/* one turn of the loop for this connection alone */
static void turn(struct conn *c)
{
    struct pollfd p[2 + MAX_STREAMS];
    struct pollset ps = { p, 0, 2 + MAX_STREAMS };
    (void)conn_prepare(c, &ps);
    poll(p, (nfds_t)ps.n, 0);
    conn_dispatch(c, &ps);
}

/* the next message the daemon sent */
static int next_msg(int fd, struct amessage *m, uint8_t *data, size_t cap)
{
    uint8_t h[MSG_HEADER];
    struct pollfd p = { fd, POLLIN, 0 };
    if (poll(&p, 1, 0) <= 0)
        return 0;
    if (read_full(fd, h, MSG_HEADER) < 0)
        return 0;
    msg_decode(m, h);
    if (m->data_length > cap || (m->data_length && read_full(fd, data, m->data_length) < 0))
        return 0;
    return 1;
}

static struct conn *new_conn(int *host)
{
    int sv[2];
    struct conn *c;
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    set_nonblock(sv[0]);
    c = conn_new(sv[0], 0, "test");
    *host = sv[1];
    return c;
}

static void test_conn(void)
{
    static uint8_t in[70000], data[70000];
    struct amessage m;
    int host;
    struct conn *c;
    size_t n;
    uint32_t local;

    service_open_hook = fake_service;

    /* a host of today: version and payload are the smaller of the two sides, no checksums after */
    c = new_conn(&host);
    n = make(in, A_OPEN, 1, 0, "ok:", 4, 1);
    CHECK(conn_feed(c, in, n) == 0); /* before CNXN: ignored */
    turn(c);
    CHECK(!next_msg(host, &m, data, sizeof(data)));
    n = make(in, A_CNXN, 0x01000001, 1024 * 1024, "host::features=shell_v2", 23, 1);
    CHECK(conn_feed(c, in, n) == 0);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_CNXN && m.arg0 == 0x01000001 && m.arg1 == MAX_PAYLOAD);
    CHECK(m.data_length == strlen(cfg.banner) && memcmp(data, cfg.banner, m.data_length) == 0);
    CHECK(m.data_check == msg_checksum(data, m.data_length));
    CHECK(c->version == A_VERSION_SKIP_CHECKSUM && c->max_payload == MAX_PAYLOAD);

    /* OPEN of something unknown: CLSE(0, id) */
    n = make(in, A_OPEN, 7, 0, "nothing:", 9, 0);
    CHECK(conn_feed(c, in, n) == 0);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_CLSE && m.arg0 == 0 && m.arg1 == 7);
    CHECK(c->st.count == 0);

    /* OPEN, in three pieces: OKAY(local, remote) */
    n = make(in, A_OPEN, 8, 0, "ok:x", 5, 0);
    CHECK(conn_feed(c, in, 10) == 0 && conn_feed(c, in + 10, 15) == 0 && conn_feed(c, in + 25, n - 25) == 0);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_OKAY && m.arg1 == 8 && m.arg0 != 0);
    local = m.arg0;
    CHECK(c->st.count == 1);

    /* the host writes: OKAY once the service has it */
    n = make(in, A_WRTE, 8, local, "hello", 5, 0);
    CHECK(conn_feed(c, in, n) == 0);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_OKAY && m.arg0 == local && m.arg1 == 8);
    CHECK(read(svc_peer, data, 16) == 5 && memcmp(data, "hello", 5) == 0);

    /* the service writes: one WRTE, and no second before the host's OKAY */
    CHECK(write(svc_peer, "one", 3) == 3);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_WRTE && m.arg0 == local && m.arg1 == 8 &&
          m.data_length == 3 && m.data_check == 0 && memcmp(data, "one", 3) == 0);
    CHECK(write(svc_peer, "two", 3) == 3);
    turn(c);
    turn(c);
    CHECK(!next_msg(host, &m, data, sizeof(data)));
    n = make(in, A_OKAY, 8, local, NULL, 0, 0);
    CHECK(conn_feed(c, in, n) == 0);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_WRTE && memcmp(data, "two", 3) == 0);

    /* messages for streams that are not: ignored */
    n = make(in, A_WRTE, 8, local + 100, "zzz", 3, 0);
    n += make(in + n, A_OKAY, 99, local, NULL, 0, 0);     /* our id, not the host's */
    n += make(in + n, A_CLSE, 99, local, NULL, 0, 0);
    n += make(in + n, A_OKAY, 8, 0, NULL, 0, 0);
    n += make(in + n, A_OPEN, 0, 0, "ok:", 4, 0);         /* a stream id of 0 */
    n += make(in + n, A_OPEN, 8, 0, "ok:", 4, 0);         /* an id the host has in use */
    n += make(in + n, A_SYNC, 1, 2, NULL, 0, 0);
    n += make(in + n, A_AUTH, 2, 0, "sig", 3, 0);
    CHECK(conn_feed(c, in, n) == 0);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_CLSE && m.arg0 == 0 && m.arg1 == 8); /* for the second OPEN 8 */
    CHECK(!next_msg(host, &m, data, sizeof(data)));
    CHECK(c->st.count == 1);

    /* the service ends: CLSE(local, remote), the stream is gone */
    close(svc_peer);
    n = make(in, A_OKAY, 8, local, NULL, 0, 0);
    CHECK(conn_feed(c, in, n) == 0);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_CLSE && m.arg0 == local && m.arg1 == 8);
    CHECK(c->st.count == 0);

    /* the host closes: no answer, and what it wrote just before still reaches the service */
    n = make(in, A_OPEN, 9, 0, "ok:", 4, 0);
    CHECK(conn_feed(c, in, n) == 0);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_OKAY);
    local = m.arg0;
    n = make(in, A_WRTE, 9, local, "last words", 10, 0);
    n += make(in + n, A_CLSE, 9, local, NULL, 0, 0);
    CHECK(conn_feed(c, in, n) == 0);
    CHECK(c->st.count == 1);
    turn(c);
    CHECK(c->st.count == 0);
    CHECK(read(svc_peer, data, 32) == 10 && memcmp(data, "last words", 10) == 0);
    CHECK(read(svc_peer, data, 32) == 0);
    CHECK(!next_msg(host, &m, data, sizeof(data)));
    close(svc_peer);

    /* a second WRTE before the first was acknowledged: the connection is closed */
    n = make(in, A_OPEN, 10, 0, "ok:", 4, 0);
    CHECK(conn_feed(c, in, n) == 0);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_OKAY);
    local = m.arg0;
    n = make(in, A_WRTE, 10, local, "a", 1, 0);
    n += make(in + n, A_WRTE, 10, local, "b", 1, 0);
    CHECK(conn_feed(c, in, n) == -1);
    close(svc_peer);
    conn_free(c);
    close(host);

    /* a host of 2013: version 0x01000000, 4096, checksums both ways, the banner a C string */
    c = new_conn(&host);
    n = make(in, A_CNXN, 0x01000000, 4096, "host::", 7, 1);
    CHECK(conn_feed(c, in, n) == 0);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_CNXN && m.arg0 == 0x01000000 && m.arg1 == 4096);
    CHECK(m.data_length == strlen(cfg.banner) + 2 && data[m.data_length - 1] == 0 && data[m.data_length - 2] == ';');
    CHECK(strncmp((char *)data, "device::", 8) == 0 && m.data_check == msg_checksum(data, m.data_length));
    n = make(in, A_OPEN, 1, 0, "ok:", 4, 1);
    CHECK(conn_feed(c, in, n) == 0);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_OKAY);
    local = m.arg0;
    /* the service has 10000 bytes: they come 4096 at a time, each with its checksum */
    memset(in, 'x', 10000);
    CHECK(write(svc_peer, in, 10000) == 10000);
    for (int i = 0, got = 0; i < 3; i++) {
        turn(c);
        CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_WRTE && m.data_length <= 4096 &&
              m.data_check == msg_checksum(data, m.data_length));
        got += (int)m.data_length;
        CHECK(i < 2 || got == 10000);
        n = make(in, A_OKAY, 1, local, NULL, 0, 1);
        CHECK(conn_feed(c, in, n) == 0);
    }
    /* more than was agreed: closed */
    memset(data, 'y', 4097);
    n = make(in, A_WRTE, 1, local, data, 4097, 1);
    CHECK(conn_feed(c, in, n) == -1);
    close(svc_peer);
    conn_free(c);
    close(host);

    /* a wrong checksum from such a host: closed */
    c = new_conn(&host);
    n = make(in, A_CNXN, 0x01000000, 4096, "host::", 7, 1);
    CHECK(conn_feed(c, in, n) == 0);
    n = make(in, A_OPEN, 1, 0, "ok:", 4, 1);
    in[16] ^= 0x40;
    CHECK(conn_feed(c, in, n) == -1);
    conn_free(c);
    close(host);

    /* hello with too old a version, too small a payload, a wrong magic, an endless payload: closed */
    static const struct { uint32_t version, payload; } bad[] = { { 0x00ffffff, 4096 }, { 0x01000000, 4095 }, { 0, 0 } };
    for (int i = 0; i < 3; i++) {
        c = new_conn(&host);
        n = make(in, A_CNXN, bad[i].version, bad[i].payload, "host::", 7, 1);
        CHECK(conn_feed(c, in, n) == -1);
        conn_free(c);
        close(host);
    }
    c = new_conn(&host);
    n = make(in, A_CNXN, 0x01000001, 4096, "host::", 7, 1);
    in[20] ^= 1;
    CHECK(conn_feed(c, in, n) == -1);
    conn_free(c);
    close(host);
    c = new_conn(&host);
    n = make(in, A_CNXN, 0x01000001, 1 << 20, "host::", 7, 1);
    put_le32(in + 12, 4097); /* nothing above 4096 from a host that has not been greeted */
    CHECK(conn_feed(c, in, MSG_HEADER) == -1);
    conn_free(c);
    close(host);

    /* every stream there is, one more refused, and a new CNXN closes them all */
    c = new_conn(&host);
    n = make(in, A_CNXN, 0x01000001, 1 << 20, "host::", 7, 1);
    CHECK(conn_feed(c, in, n) == 0);
    int peers[MAX_STREAMS];
    for (uint32_t i = 0; i < MAX_STREAMS + 1; i++) {
        n = make(in, A_OPEN, 1000 + i, 0, "ok:", 4, 0);
        CHECK(conn_feed(c, in, n) == 0);
        if (i < MAX_STREAMS)
            peers[i] = svc_peer;
    }
    CHECK(c->st.count == MAX_STREAMS);
    turn(c);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_CNXN);
    for (uint32_t i = 0; i < MAX_STREAMS; i++)
        CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_OKAY && m.arg1 == 1000 + i);
    CHECK(next_msg(host, &m, data, sizeof(data)) && m.command == A_CLSE && m.arg0 == 0 && m.arg1 == 1000 + MAX_STREAMS);
    n = make(in, A_CNXN, 0x01000001, 1 << 20, "host::", 7, 1);
    CHECK(conn_feed(c, in, n) == 0);
    CHECK(c->st.count == 0);
    CHECK(read(peers[0], data, 1) == 0 && read(peers[MAX_STREAMS - 1], data, 1) == 0);
    for (int i = 0; i < MAX_STREAMS; i++)
        close(peers[i]);
    conn_free(c);
    close(host);
    service_open_hook = NULL;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    test_framing();
    test_streams();
    test_sync();
    test_winsize();
    test_usb_blobs();
    test_conn();
    printf("unit: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
