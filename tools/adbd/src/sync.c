// SPDX-License-Identifier: MIT
/* nocry-adbd: the file service "sync:".  Runs in a process of its own with plain blocking i/o:
 * when the host goes away the socket ends and so does the process. */
#define _GNU_SOURCE
#include "adbd.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define ID_STAT SYNC_ID('S', 'T', 'A', 'T')
#define ID_STA2 SYNC_ID('S', 'T', 'A', '2')
#define ID_LST2 SYNC_ID('L', 'S', 'T', '2')
#define ID_LIST SYNC_ID('L', 'I', 'S', 'T')
#define ID_LIS2 SYNC_ID('L', 'I', 'S', '2')
#define ID_DENT SYNC_ID('D', 'E', 'N', 'T')
#define ID_DNT2 SYNC_ID('D', 'N', 'T', '2')
#define ID_SEND SYNC_ID('S', 'E', 'N', 'D')
#define ID_SND2 SYNC_ID('S', 'N', 'D', '2')
#define ID_RECV SYNC_ID('R', 'E', 'C', 'V')
#define ID_RCV2 SYNC_ID('R', 'C', 'V', '2')
#define ID_DONE SYNC_ID('D', 'O', 'N', 'E')
#define ID_DATA SYNC_ID('D', 'A', 'T', 'A')
#define ID_OKAY SYNC_ID('O', 'K', 'A', 'Y')
#define ID_FAIL SYNC_ID('F', 'A', 'I', 'L')
#define ID_QUIT SYNC_ID('Q', 'U', 'I', 'T')

#define FLAG_COMPRESSION 7u /* brotli, lz4, zstd: none of them here, and none is advertised */
#define FLAG_DRY_RUN 0x80000000u

/* ---- encodings ---- */

void sync_encode_stat_v1(uint8_t out[SYNC_STAT_V1_SIZE], uint32_t id, const struct stat *st)
{
    put_le32(out, id);
    put_le32(out + 4, st ? (uint32_t)st->st_mode : 0);
    put_le32(out + 8, st ? (uint32_t)st->st_size : 0); /* the first version has 32 bits for it */
    put_le32(out + 12, st ? (uint32_t)st->st_mtime : 0);
}

/* The numbers on the wire are those of Linux on most machines; MIPS has its own for some. */
uint32_t sync_wire_errno(int err)
{
    switch (err) {
    case 0: return 0;
    case EPERM: return 1;
    case ENOENT: return 2;
    case EINTR: return 4;
    case EIO: return 5;
    case ENOMEM: return 12;
    case EACCES: return 13;
    case EFAULT: return 14;
    case EEXIST: return 17;
    case ENOTDIR: return 20;
    case EISDIR: return 21;
    case EINVAL: return 22;
    case ENFILE: return 23;
    case EMFILE: return 24;
    case ETXTBSY: return 26;
    case EFBIG: return 27;
    case ENOSPC: return 28;
    case EROFS: return 30;
    case ENAMETOOLONG: return 36;
    case ELOOP: return 40;
    case EOVERFLOW: return 75;
    }
    return 5;
}

void sync_encode_stat_v2(uint8_t out[SYNC_STAT_V2_SIZE], uint32_t id, int err, const struct stat *st)
{
    memset(out, 0, SYNC_STAT_V2_SIZE);
    put_le32(out, id);
    put_le32(out + 4, sync_wire_errno(err));
    if (err || !st)
        return;
    put_le64(out + 8, (uint64_t)st->st_dev);
    put_le64(out + 16, (uint64_t)st->st_ino);
    put_le32(out + 24, (uint32_t)st->st_mode);
    put_le32(out + 28, (uint32_t)st->st_nlink);
    put_le32(out + 32, (uint32_t)st->st_uid);
    put_le32(out + 36, (uint32_t)st->st_gid);
    put_le64(out + 40, (uint64_t)st->st_size);
    put_le64(out + 48, (uint64_t)(int64_t)st->st_atime);
    put_le64(out + 56, (uint64_t)(int64_t)st->st_mtime);
    put_le64(out + 64, (uint64_t)(int64_t)st->st_ctime);
}

int sync_split_send(char *spec, uint32_t *mode)
{
    char *comma = strrchr(spec, ',');
    char *end;
    unsigned long v;

    if (!comma || comma == spec || comma[1] < '0' || comma[1] > '9')
        return -1;
    errno = 0;
    v = strtoul(comma + 1, &end, 10);
    if (*end || errno || v > 0xffffffffu)
        return -1;
    *comma = 0;
    *mode = (uint32_t)v;
    return 0;
}

/* ---- i/o ---- */

static int sfd;
static uint8_t rbuf[2 * SYNC_DATA_MAX];
static size_t rpos, rlen;
static uint8_t chunk[8 + SYNC_DATA_MAX];

static const char *partial; /* a new file that is being received */

/* The host went away, or sent what cannot be followed. */
static void quit(void)
{
    if (partial)
        unlink(partial); /* half a file is worse than none */
    _exit(0);
}

/* the host's bytes, or the end of this process */
static void get(void *out, size_t len)
{
    uint8_t *p = out;

    while (len) {
        if (rpos == rlen) {
            ssize_t n = read(sfd, rbuf, sizeof(rbuf));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                quit();
            rpos = 0;
            rlen = (size_t)n;
        }
        size_t take = rlen - rpos < len ? rlen - rpos : len;
        memcpy(p, rbuf + rpos, take);
        rpos += take;
        p += take;
        len -= take;
    }
}

static void put(const void *data, size_t len)
{
    if (write_full(sfd, data, len) < 0)
        quit();
}

static void put_status(uint32_t id, uint32_t value)
{
    uint8_t b[8];
    put_le32(b, id);
    put_le32(b + 4, value);
    put(b, 8);
}

static void fail(const char *what, int err)
{
    char msg[256];
    int n = err ? snprintf(msg, sizeof(msg), "%s: %s", what, strerror(err)) : snprintf(msg, sizeof(msg), "%s", what);
    if (n >= (int)sizeof(msg))
        n = sizeof(msg) - 1;
    logmsg(LOG_DEBUG, "sync: %s", msg);
    put_status(ID_FAIL, (uint32_t)n);
    put(msg, (size_t)n);
}

/* ---- the requests ---- */

static void do_stat(uint32_t id, const char *path)
{
    struct stat st;

    if (id == ID_STAT) {
        uint8_t b[SYNC_STAT_V1_SIZE];
        sync_encode_stat_v1(b, ID_STAT, lstat(path, &st) == 0 ? &st : NULL);
        put(b, sizeof(b));
    } else {
        uint8_t b[SYNC_STAT_V2_SIZE];
        int r = id == ID_STA2 ? stat(path, &st) : lstat(path, &st);
        sync_encode_stat_v2(b, id, r == 0 ? 0 : errno, &st);
        put(b, sizeof(b));
    }
}

static void do_list(uint32_t id, const char *path)
{
    DIR *d = opendir(path);
    struct dirent *de;
    uint8_t b[SYNC_DENT_V2_SIZE];
    int v2 = id == ID_LIS2;
    size_t size = v2 ? SYNC_DENT_V2_SIZE : SYNC_DENT_V1_SIZE;

    while (d && (de = readdir(d))) {
        struct stat st;
        size_t n = strlen(de->d_name);
        int r = fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW);
        if (v2) {
            sync_encode_stat_v2(b, ID_DNT2, r == 0 ? 0 : errno, &st);
        } else {
            if (r < 0)
                continue; /* the first version has no way to say so */
            sync_encode_stat_v1(b, ID_DENT, &st);
        }
        put_le32(b + size - 4, (uint32_t)n);
        put(b, size);
        put(de->d_name, n);
    }
    if (d)
        closedir(d);
    /* a directory that cannot be read looks empty: neither version has an error for the listing itself */
    memset(b, 0, sizeof(b));
    put_le32(b, ID_DONE);
    put(b, size);
}

static void make_parents(char *path)
{
    for (char *p = path + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = 0;
        mkdir(path, 0755);
        *p = '/';
    }
}

static int all_zero(const uint8_t *p, size_t len)
{
    return len && p[0] == 0 && memcmp(p, p + 1, len - 1) == 0;
}

static void set_mtime(int fd, const char *path, uint32_t mtime)
{
    struct timespec ts[2] = { { (time_t)mtime, 0 }, { (time_t)mtime, 0 } };
    if (fd >= 0)
        futimens(fd, ts);
    else
        utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW);
}

/* SEND: the host sends the whole file before it reads an answer, so an error is kept until DONE */
static void do_send(char *path, uint32_t mode, uint32_t flags)
{
    struct stat st;
    int fd = -1, err = 0, created = 0, is_reg = 0, hole_at_end = 0;
    static char tmp[SYNC_PATH_MAX + 16]; /* the name it is written under until it is whole */
    const char *what = path;
    char *target = NULL; /* a symbolic link's */
    size_t target_len = 0;
    off_t pos = 0;
    uint32_t mtime = 0;

    tmp[0] = 0;
    if (flags & FLAG_COMPRESSION) {
        what = "compressed transfers are not supported";
        err = -1;
    } else if (flags & FLAG_DRY_RUN) {
        /* everything is read and nothing written */
    } else if (S_ISLNK(mode)) {
        target = malloc(SYNC_DATA_MAX + 1);
        if (!target)
            err = ENOMEM;
    } else {
        created = lstat(path, &st) < 0;
        /* A file (new, or in the place of a file or a symbolic link) is written beside its
         * place under another name and moved there when all of it has come: a transfer that
         * breaks leaves what was there, and never half a file that looks whole.  A device, a
         * pipe and the like are written to as they are; so is a place where no second name
         * can be made. */
        if (created || S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) {
            const char *slash = strrchr(path, '/');
            int dirlen = slash ? (int)(slash - path) + 1 : 0;
            if (snprintf(tmp, sizeof(tmp), "%.*s.%s.XXXXXX", dirlen, path, path + dirlen) < (int)sizeof(tmp)) {
                fd = mkostemp(tmp, O_CLOEXEC);
                if (fd < 0 && errno == ENOENT) {
                    make_parents(path);
                    snprintf(tmp, sizeof(tmp), "%.*s.%s.XXXXXX", dirlen, path, path + dirlen);
                    fd = mkostemp(tmp, O_CLOEXEC);
                }
            }
            if (fd >= 0) {
                is_reg = 1;
                partial = tmp;
            } else {
                tmp[0] = 0;
            }
        }
        if (fd < 0) {
            fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode & 0777);
            if (fd < 0 && errno == ENOENT) {
                make_parents(path);
                fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode & 0777);
            }
            if (fd < 0)
                err = errno;
            else if (fstat(fd, &st) == 0)
                is_reg = S_ISREG(st.st_mode);
            if (fd >= 0 && is_reg && created)
                partial = path;
        }
    }
    for (;;) {
        uint8_t h[8];
        uint32_t id, len;
        get(h, 8);
        id = get_le32(h);
        len = get_le32(h + 4);
        if (id == ID_DONE) {
            mtime = len;
            break;
        }
        if (id != ID_DATA || len > SYNC_DATA_MAX) {
            /* no knowing where the next request starts */
            fail("sync: not a DATA request", 0);
            quit();
        }
        get(chunk, len);
        if (err)
            continue;
        if (target) {
            if (target_len + len > SYNC_DATA_MAX) {
                err = ENAMETOOLONG;
                continue;
            }
            memcpy(target + target_len, chunk, len);
            target_len += len;
        } else if (fd >= 0) {
            /* a block of zeros becomes a hole: an image with empty space costs neither time nor flash */
            if (is_reg && len >= 4096 && all_zero(chunk, len)) {
                if (lseek(fd, (off_t)len, SEEK_CUR) < 0)
                    err = errno;
                hole_at_end = 1;
            } else {
                if (write_full(fd, chunk, len) < 0)
                    err = errno;
                hole_at_end = 0;
            }
            pos += (off_t)len;
        }
    }
    if (!err && target) {
        int r;
        target[target_len] = 0;
        r = symlink(target, path);
        if (r < 0 && errno == ENOENT) {
            make_parents(path);
            r = symlink(target, path);
        }
        if (r < 0 && errno == EEXIST && lstat(path, &st) == 0 && !S_ISDIR(st.st_mode) && unlink(path) == 0)
            r = symlink(target, path);
        if (r < 0)
            err = errno;
        else
            set_mtime(-1, path, mtime);
    }
    free(target);
    if (fd >= 0) {
        if (!err && hole_at_end && ftruncate(fd, pos) < 0)
            err = errno;
        if (!err && is_reg) {
            fchmod(fd, mode & 07777);
            set_mtime(fd, NULL, mtime);
        }
        if (close(fd) < 0 && !err)
            err = errno;
        if (!err && tmp[0] && rename(tmp, path) < 0)
            err = errno;
        /* a file that was there before, or a device node written to, is not ours to remove */
        if (err && partial)
            unlink(partial);
        partial = NULL;
    }
    if (err)
        fail(what, err > 0 ? err : 0);
    else
        put_status(ID_OKAY, 0);
}

static void do_recv(const char *path, uint32_t flags)
{
    struct stat st;
    int fd;

    if (flags & FLAG_COMPRESSION) {
        fail("compressed transfers are not supported", 0);
        return;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fail(path, errno);
        return;
    }
    if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
        close(fd);
        fail(path, EISDIR);
        return;
    }
    for (;;) {
        ssize_t n = read(fd, chunk + 8, SYNC_DATA_MAX);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            int e = errno;
            close(fd);
            fail(path, e);
            return;
        }
        if (n == 0)
            break;
        put_le32(chunk, ID_DATA);
        put_le32(chunk + 4, (uint32_t)n);
        put(chunk, 8 + (size_t)n);
    }
    close(fd);
    put_status(ID_DONE, 0);
}

void sync_serve(int fd)
{
    static char path[SYNC_PATH_MAX + 1];

    sfd = fd;
    umask(0);
    for (;;) {
        uint8_t h[12];
        uint32_t id, len, mode = 0;

        get(h, 8);
        id = get_le32(h);
        len = get_le32(h + 4);
        if (id == ID_QUIT)
            return;
        if (len > SYNC_PATH_MAX) {
            fail("sync: path too long", 0);
            return;
        }
        get(path, len);
        path[len] = 0;
        if (strlen(path) != len || len == 0) {
            fail("sync: not a path", 0);
            return;
        }
        switch (id) {
        case ID_STAT: case ID_STA2: case ID_LST2:
            do_stat(id, path);
            break;
        case ID_LIST: case ID_LIS2:
            do_list(id, path);
            break;
        case ID_SEND:
            if (sync_split_send(path, &mode) < 0) {
                fail("sync: SEND without a mode", 0);
                return;
            }
            do_send(path, mode, 0);
            break;
        case ID_SND2:
            /* the path alone, then a second request of the same name with mode and flags */
            get(h, 12);
            if (get_le32(h) != ID_SND2) {
                fail("sync: SND2 without its second part", 0);
                return;
            }
            do_send(path, get_le32(h + 4), get_le32(h + 8));
            break;
        case ID_RECV:
            do_recv(path, 0);
            break;
        case ID_RCV2:
            get(h, 8);
            if (get_le32(h) != ID_RCV2) {
                fail("sync: RCV2 without its second part", 0);
                return;
            }
            do_recv(path, get_le32(h + 4));
            break;
        default:
            fail("sync: unknown request", 0);
            return;
        }
    }
}

int sync_start(struct service *out)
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
        sync_serve(sv[1]);
        /* the answers still in the socket are the host's to read; closing does not drop them */
        _exit(0);
    }
    close(sv[1]);
    out->fd = sv[0];
    return 0;
}
