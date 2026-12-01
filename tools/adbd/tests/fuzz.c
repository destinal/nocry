// SPDX-License-Identifier: MIT
/* nocry-adbd: a fuzz-ish run over the message handling.  Many short lives of a connection, each
 * fed a mix of sound, slightly wrong and random messages cut at random places, with services
 * that are socket pairs talking and closing at random.  What is checked: nothing crashes (run it
 * under a sanitizer for more: make clean check CFLAGS="-O1 -g -fsanitize=address,undefined"),
 * a bad header always closes, streams and queued output stay within their bounds.
 *
 * The run is the same every time; FUZZ_SEED and FUZZ_ROUNDS in the environment change it. */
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

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return (uint32_t)(rng_state >> 16);
}
static uint32_t below(uint32_t n) { return rnd() % n; }

#define MAX_PEERS 256
static int peers[MAX_PEERS];
static int n_peers;

static int fake_service(const char *name, struct service *out)
{
    int sv[2];
    (void)name;
    if (below(8) == 0 || n_peers == MAX_PEERS)
        return -1;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) < 0)
        return -1;
    out->fd = sv[0];
    out->pid = 0;
    out->connecting = 0;
    peers[n_peers++] = sv[1];
    return 0;
}

static void turn(struct conn *c)
{
    struct pollfd p[2 + MAX_STREAMS];
    struct pollset ps = { p, 0, 2 + MAX_STREAMS };
    (void)conn_prepare(c, &ps);
    poll(p, (nfds_t)ps.n, 0);
    conn_dispatch(c, &ps);
}

static uint32_t known_local[8];
static uint8_t msgbuf[MSG_HEADER + 70000];

static size_t random_message(int *is_bad)
{
    static const uint32_t cmds[] = { A_CNXN, A_OPEN, A_OKAY, A_WRTE, A_CLSE, A_SYNC, A_AUTH, A_STLS };
    struct amessage m;
    uint32_t len = 0;
    uint32_t kind = below(100);

    m.command = cmds[below(8)];
    m.arg0 = below(4) ? 1 + below(12) : rnd();
    m.arg1 = below(4) ? known_local[below(8)] : rnd();
    if (m.command == A_CNXN && below(16)) {
        m.arg0 = below(2) ? 0x01000000 : 0x01000001;
        m.arg1 = below(2) ? 4096 : 1 << 20;
    }
    if (m.command == A_OPEN || m.command == A_WRTE || m.command == A_CNXN || below(8) == 0)
        len = below(3) ? below(64) : below(5000);
    for (uint32_t i = 0; i < len; i++)
        msgbuf[MSG_HEADER + i] = (uint8_t)(below(3) ? 'a' + below(26) : rnd());
    if (m.command == A_OPEN && len && below(4))
        msgbuf[MSG_HEADER + len - 1] = 0;
    m.data_length = len;
    m.data_check = below(50) ? msg_checksum(msgbuf + MSG_HEADER, len) : rnd();
    m.magic = m.command ^ 0xffffffffu;
    *is_bad = 0;
    if (kind == 0) {
        m.magic ^= 1u << below(32);
        *is_bad = 1;
    } else if (kind == 1) {
        m.data_length = MAX_PAYLOAD + 1 + below(1000);
        *is_bad = 1;
    } else if (kind == 2) {
        m.command = rnd() | 1u << 31; /* no command has that bit */
        m.magic = m.command ^ 0xffffffffu;
        *is_bad = 1;
    } else if (kind == 3) {
        for (int i = 0; i < MSG_HEADER; i++)
            msgbuf[i] = (uint8_t)rnd();
        struct amessage r;
        msg_decode(&r, msgbuf);
        *is_bad = msg_check(&r, MAX_PAYLOAD) != 0;
        return MSG_HEADER;
    }
    msg_encode(msgbuf, &m);
    return MSG_HEADER + (*is_bad ? 0 : len);
}

int main(void)
{
    const char *e;
    long rounds = 3000;
    unsigned long messages = 0, closed_bad = 0, closed_other = 0, opened = 0;
    static uint8_t sink[1 << 16];

    if ((e = getenv("FUZZ_SEED")))
        rng_state = strtoull(e, NULL, 0) | 1;
    if ((e = getenv("FUZZ_ROUNDS")))
        rounds = atol(e);
    service_open_hook = fake_service;
    signal(SIGPIPE, SIG_IGN);

    for (long round = 0; round < rounds; round++) {
        int sv[2], alive = 1;
        struct conn *c;

        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) < 0) {
            perror("socketpair");
            return 1;
        }
        c = conn_new(sv[0], 0, "fuzz");
        n_peers = 0;
        memset(known_local, 0, sizeof(known_local));
        if (below(8)) { /* most lives start with a sound hello */
            struct amessage m = { A_CNXN, below(2) ? 0x01000000 : 0x01000001, below(2) ? 4096 : 1 << 20, 7, 0, A_CNXN ^ 0xffffffffu };
            m.data_check = msg_checksum((const uint8_t *)"host::", 7);
            msg_encode(msgbuf, &m);
            memcpy(msgbuf + MSG_HEADER, "host::", 7);
            alive = conn_feed(c, msgbuf, MSG_HEADER + 7) == 0;
        }
        for (int step = 0; alive && step < 200; step++) {
            int is_bad;
            size_t len = random_message(&is_bad), off = 0;
            int was_online = c->online;
            uint32_t was_max = c->max_payload;
            struct amessage sent;

            msg_decode(&sent, msgbuf);
            messages++;
            while (alive && off < len) {
                size_t piece = below(3) ? len - off : 1 + below((uint32_t)(len - off));
                if (conn_feed(c, msgbuf + off, piece) < 0)
                    alive = 0;
                off += piece;
            }
            if (is_bad && alive && off >= MSG_HEADER) {
                printf("fuzz: round %ld: a bad header (command %#x, length %u, magic %#x) did not close the connection\n",
                       round, sent.command, sent.data_length, sent.magic);
                return 1;
            }
            if (alive && sent.data_length > (was_online ? was_max : MAX_PAYLOAD_V1)) {
                printf("fuzz: round %ld: a payload of %u was taken where %u is the limit\n", round, sent.data_length, was_max);
                return 1;
            }
            if (!alive) {
                if (is_bad)
                    closed_bad++;
                else
                    closed_other++;
                break;
            }
            /* the services: say something, read something, or go */
            for (int i = 0; i < n_peers; i++) {
                uint32_t what = below(16);
                if (peers[i] < 0)
                    continue;
                if (what < 3) {
                    if (write(peers[i], sink, 1 + below(9000)) < 0) { /* full */ }
                } else if (what < 6) {
                    if (read(peers[i], sink, sizeof(sink)) < 0) { /* empty */ }
                } else if (what == 6) {
                    close(peers[i]);
                    peers[i] = -1;
                }
            }
            if (below(3))
                turn(c);
            /* what the daemon sent: read, and its stream ids remembered so that later messages hit */
            for (;;) {
                ssize_t n = read(sv[1], sink, below(4) ? sizeof(sink) : 1 + below(64));
                if (n <= 0)
                    break;
                if (n >= MSG_HEADER && get_le32(sink) == A_OKAY) {
                    known_local[below(8)] = get_le32(sink + 4);
                    opened++;
                }
            }
            if (c->st.count < 0 || c->st.count > MAX_STREAMS) {
                printf("fuzz: round %ld: %d streams\n", round, c->st.count);
                return 1;
            }
            if (c->out_bytes > OUT_HIGH_WATER + 2 * (MAX_PAYLOAD + MSG_HEADER)) {
                printf("fuzz: round %ld: %zu bytes queued for the host\n", round, c->out_bytes);
                return 1;
            }
            if (c->dead)
                alive = 0;
        }
        conn_free(c);
        close(sv[1]);
        for (int i = 0; i < n_peers; i++)
            if (peers[i] >= 0)
                close(peers[i]);
    }
    printf("fuzz: %ld connections, %lu messages (%lu streams opened), closed for a bad header %lu times, for another offence %lu times: nothing broke\n",
           rounds, messages, opened, closed_bad, closed_other);
    return 0;
}
