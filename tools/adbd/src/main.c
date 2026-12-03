// SPDX-License-Identifier: MIT
/* nocry-adbd: a small adb daemon without authentication, for recovery and development systems.
 * This file: its options and the main loop.
 *
 *   nocry-adbd [--usb[=DIR]] [--tcp ADDR:PORT]... [--listen-file FILE] [--tty DEV[,OPTIONS]]...
 *              [--shell PATH] [--reboot-cmd CMD] [--prop NAME=VALUE]... [--term NAME] [-v] [-q]
 *
 * At least one of --usb, --tcp, --listen-file and --tty; --help says what each is.  It stays in the
 * foreground and logs to stderr.  SIGHUP reads the listeners file again; SIGTERM ends it. */
#define _GNU_SOURCE
#include "adbd.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_FFS "/dev/usb-ffs/adb"

struct config cfg = { .shell = "/bin/sh", .term = "xterm", .verbose = LOG_INFO };

static struct conn *conns;
static int sig_pipe[2] = { -1, -1 };
static volatile sig_atomic_t quit_signal;

void conn_register(struct conn *c)
{
    c->next = conns;
    conns = c;
}

int conn_count(int is_usb)
{
    int n = 0;
    for (struct conn *c = conns; c; c = c->next)
        if (!c->dead && !c->is_tty && !c->is_usb == !is_usb)
            n++;
    return n;
}

void conn_close_origin(int origin)
{
    for (struct conn *c = conns; c; c = c->next)
        if (c->origin == origin && !c->is_usb)
            c->dead = 1;
}

static volatile sig_atomic_t reload_signal;

static void on_signal(int sig)
{
    int e = errno;
    char b = (char)sig;
    if (sig == SIGHUP)
        reload_signal = 1;
    else if (sig != SIGCHLD)
        quit_signal = sig;
    if (write(sig_pipe[1], &b, 1) < 0) {
        /* full: the loop is about to look anyway */
    }
    errno = e;
}

static void usage(FILE *f)
{
    fprintf(f,
        "nocry-adbd " ADBD_VERSION " - a small adb daemon WITHOUT AUTHENTICATION: whoever reaches it is\n"
        "the user it runs as.  For recovery and development; never on a network you do not trust.\n"
        "\n"
        "usage: nocry-adbd [options]     at least one of --usb, --tcp, --listen-file and --tty\n"
        "  --usb[=DIR]        serve USB through the FunctionFS mounted at DIR (" DEFAULT_FFS ")\n"
        "  --tcp ADDR:PORT    listen there, e.g. 127.0.0.1:5554, 0.0.0.0:5555, [::1]:5555;\n"
        "                     may be given several times.  Nothing listens unless asked.\n"
        "  --listen-file FILE more addresses to listen on, one ADDR:PORT a line, read at the start\n"
        "                     and again at SIGHUP: a way to open and close a port while running.\n"
        "                     An address taken out of the file is closed with its connections.\n"
        "  --tty DEV[,BAUD|max][,checksum]\n"
        "                     serve a serial line, e.g. /dev/ttyS3 or /dev/ttyS3,921600,checksum: set\n"
        "                     raw (8N1, no flow control) at BAUD, at the fastest speed the driver\n"
        "                     takes (max), or at the speed it has.  The daemon sends its CNXN first\n"
        "                     and a host answers; checksum: every payload carries one (a real\n"
        "                     cable can lose bytes).  Never the kernel's console or a line a getty\n"
        "                     has: those are refused (the daemon's parent may hold the line open,\n"
        "                     to keep it open across restarts).  May be given several times.\n"
        "  --shell PATH       the shell for shell: and exec: (/bin/sh)\n"
        "  --reboot-cmd CMD   what 'adb reboot [TARGET]' runs: sh -c CMD with TARGET as $1.\n"
        "                     Without it reboot: answers that there is none.\n"
        "  --prop NAME=VALUE  a property for the connection banner, e.g. ro.product.model=X\n"
        "                     (shown by 'adb devices -l').  None by default.\n"
        "  --term NAME        TERM of a shell with a terminal when the client names none (xterm)\n"
        "  -v, --verbose      more on stderr: every stream; twice: every message\n"
        "  -q, --quiet        errors only\n"
        "  --version, --help\n"
#ifdef DEFAULT_ARGS
        "\nThis build, when started without arguments, runs as if with: " DEFAULT_ARGS "\n"
#endif
    );
}

static void reap(void)
{
    pid_t pid;
    int st;
    while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
        child_remove(pid);
        usb_child_reaped(pid);
    }
}

static int valid_prop(const char *p)
{
    const char *eq = strchr(p, '=');
    if (!eq || eq == p)
        return 0;
    for (; *p; p++)
        if (*p == ';' || *p == ':' || (unsigned char)*p < 0x20)
            return 0;
    return 1;
}

static int parse_args(int argc, char **argv)
{
    enum { O_USB = 256, O_TCP, O_LISTEN_FILE, O_SHELL, O_REBOOT, O_PROP, O_TERM, O_VERSION, O_HELP, O_USB_FDS, O_TTY };
    static const struct option opts[] = {
        { "usb", optional_argument, 0, O_USB },
        { "tcp", required_argument, 0, O_TCP },
        { "listen-file", required_argument, 0, O_LISTEN_FILE },
        { "tty", required_argument, 0, O_TTY },
        { "shell", required_argument, 0, O_SHELL },
        { "reboot-cmd", required_argument, 0, O_REBOOT },
        { "prop", required_argument, 0, O_PROP },
        { "term", required_argument, 0, O_TERM },
        { "verbose", no_argument, 0, 'v' },
        { "quiet", no_argument, 0, 'q' },
        { "version", no_argument, 0, O_VERSION },
        { "help", no_argument, 0, O_HELP },
        { "usb-fds", required_argument, 0, O_USB_FDS }, /* for tests: "EP0,OUT,IN", open already */
        { 0, 0, 0, 0 },
    };
    size_t blen = (size_t)snprintf(cfg.banner, sizeof(cfg.banner), "device::");
    int o, transports = 0;

    /* Which daemon this is, the same on every transport and new at every start: a host that
     * reaches it two ways (a serial line and the network) can tell that it is one daemon. */
    {
        uint8_t id[16] = { 0 };
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd < 0 || read(fd, id, sizeof(id)) != (ssize_t)sizeof(id)) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            put_le64(id, (uint64_t)ts.tv_sec << 30 ^ (uint64_t)ts.tv_nsec);
            put_le64(id + 8, (uint64_t)getpid());
        }
        if (fd >= 0)
            close(fd);
        blen += (size_t)snprintf(cfg.banner + blen, sizeof(cfg.banner) - blen, "nocry.instance=");
        for (size_t i = 0; i < sizeof(id); i++)
            blen += (size_t)snprintf(cfg.banner + blen, sizeof(cfg.banner) - blen, "%02x", id[i]);
        blen += (size_t)snprintf(cfg.banner + blen, sizeof(cfg.banner) - blen, ";");
    }

    while ((o = getopt_long(argc, argv, "vqh", opts, NULL)) != -1) {
        switch (o) {
        case O_USB:
            usb_use_dir(optarg ? optarg : DEFAULT_FFS);
            transports++;
            break;
        case O_USB_FDS:
            if (usb_use_fds(optarg) < 0) {
                fprintf(stderr, "nocry-adbd: --usb-fds %s: three descriptor numbers are wanted\n", optarg);
                return 2;
            }
            transports++;
            break;
        case O_TCP:
            if (tcp_add_listener(optarg) < 0) {
                fprintf(stderr, "nocry-adbd: --tcp %s: wanted is ADDR:PORT with a numeric address, e.g. 127.0.0.1:5554\n", optarg);
                return 2;
            }
            transports++;
            break;
        case O_LISTEN_FILE:
            tcp_use_file(optarg);
            transports++;
            break;
        case O_TTY:
            switch (tty_add(optarg)) {
            case -1:
                fprintf(stderr, "nocry-adbd: --tty %s: wanted is DEV[,BAUD|max][,checksum], e.g. /dev/ttyS3,921600\n", optarg);
                return 2;
            case -2:
                fprintf(stderr, "nocry-adbd: --tty %s: that line is the kernel's console; adb cannot share it\n", optarg);
                return 2;
            }
            transports++;
            break;
        case O_SHELL:
            cfg.shell = optarg;
            break;
        case O_REBOOT:
            cfg.reboot_cmd = optarg;
            break;
        case O_TERM:
            cfg.term = optarg;
            break;
        case O_PROP:
            if (!valid_prop(optarg) || blen + strlen(optarg) + 1 + sizeof("features=" FEATURES) >= sizeof(cfg.banner)) {
                fprintf(stderr, "nocry-adbd: --prop %s: wanted is NAME=VALUE without ';' or ':'\n", optarg);
                return 2;
            }
            blen += (size_t)snprintf(cfg.banner + blen, sizeof(cfg.banner) - blen, "%s;", optarg);
            break;
        case 'v':
            cfg.verbose++;
            break;
        case 'q':
            cfg.verbose = LOG_ERR;
            break;
        case O_VERSION:
            printf("nocry-adbd " ADBD_VERSION "\nfeatures: " FEATURES "\n"
#ifdef DEFAULT_ARGS
                   "without arguments: " DEFAULT_ARGS "\n"
#endif
            );
            exit(0);
        case O_HELP: case 'h':
            usage(stdout);
            exit(0);
        default:
            return 2;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "nocry-adbd: %s: not an option\n", argv[optind]);
        return 2;
    }
    if (!transports) {
        fprintf(stderr, "nocry-adbd: nothing to serve: give --usb, --tcp ADDR:PORT, --listen-file FILE or --tty DEV (--help)\n");
        return 2;
    }
    snprintf(cfg.banner + blen, sizeof(cfg.banner) - blen, "features=" FEATURES);
    return 0;
}

int main(int argc, char **argv)
{
    struct sigaction sa;
    struct rlimit rl;
    struct pollset ps = { NULL, 0, 0 };
    int r;

#ifdef DEFAULT_ARGS
    /* A build for a system whose start-up script cannot be changed to pass options. */
    static char defaults[] = DEFAULT_ARGS;
    static char *dargv[32];
    if (argc == 1) {
        int n = 0;
        dargv[n++] = argv[0];
        for (char *t = strtok(defaults, " "); t && n < 31; t = strtok(NULL, " "))
            dargv[n++] = t;
        dargv[n] = NULL;
        argc = n;
        argv = dargv;
    }
#endif
    r = parse_args(argc, argv);
    if (r)
        return r;

    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        if (rl.rlim_cur > 4096) {
            rl.rlim_cur = 4096;
            setrlimit(RLIMIT_NOFILE, &rl);
        }
        max_fd = (int)rl.rlim_cur;
    }
    if (pipe2(sig_pipe, O_CLOEXEC | O_NONBLOCK) < 0) {
        perror("nocry-adbd: pipe");
        return 1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    tcp_reload();

    logmsg(LOG_INFO, "version " ADBD_VERSION ", no authentication, shell %s", cfg.shell);
    for (;;) {
        struct conn *c, **pc;
        int n = 0, need = 16, sig_pi, timeout;

        tcp_tick();
        usb_tick();
        tty_tick();
        for (c = conns; c; c = c->next)
            need += 1 + MAX_STREAMS;
        if (need > ps.cap) {
            struct pollfd *np = realloc(ps.p, (size_t)need * sizeof(*np));
            if (!np) {
                logmsg(LOG_ERR, "no memory");
                return 1;
            }
            ps.p = np;
            ps.cap = need;
        }
        ps.n = 0;
        sig_pi = ps_add(&ps, sig_pipe[0], POLLIN);
        tcp_prepare(&ps);
        usb_prepare(&ps);
        timeout = tcp_pending() || usb_pending() || tty_pending() ? 1000 : -1;
        for (c = conns; c; c = c->next)
            if (conn_prepare(c, &ps))
                timeout = 1000;
        n = poll(ps.p, (nfds_t)ps.n, timeout);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            logmsg(LOG_ERR, "poll: %s", strerror(errno));
            return 1;
        }
        if (ps.p[sig_pi].revents) {
            char b[64];
            while (read(sig_pipe[0], b, sizeof(b)) > 0)
                ;
            reap();
        }
        if (quit_signal)
            break;
        if (reload_signal) {
            reload_signal = 0;
            tcp_reload();
        }
        tcp_dispatch(&ps);
        usb_dispatch(&ps);
        for (c = conns; c; c = c->next)
            conn_dispatch(c, &ps);
        for (pc = &conns; (c = *pc);) {
            if (!c->dead || (c->is_tty && tty_conn_dead(c))) {
                pc = &c->next;
                continue;
            }
            *pc = c->next;
            logmsg(LOG_INFO, "%s: closed", c->name);
            usb_conn_gone(c);
            conn_free(c);
        }
    }
    logmsg(LOG_INFO, "signal %d: leaving", (int)quit_signal);
    usb_shutdown();
    while (conns) {
        struct conn *c = conns;
        conns = c->next;
        conn_free(c);
    }
    return 0;
}
