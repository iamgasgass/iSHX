//
//  rsw_runtime.c
//  iSHX
//
//  See rsw_runtime.h. Layout of this file:
//    1. state, fd tables, errno mapping
//    2. sandboxed paths
//    3. WASI Preview 1 (wasi_snapshot_preview1)
//    4. rootshell_socket_* (with the mDNS announcement bridge)
//    5. rootshell_terminal_*
//    6. stdout filter for OSC 777 / OSC 52
//    7. loading and running
//

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "rsw_runtime.h"

#include "wasm3/wasm3.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <stdlib.h> // arc4random_buf
#else
#include <sys/random.h>
#endif

// ============================================================================
// 1. State
// ============================================================================

#define RSW_MAX_FDS      128
#define RSW_MAX_SOCKETS  128
#define RSW_MAX_ADVERTS  8
#define RSW_POLL_MS      250

static const char *const rsw_err_stopped = "[rsw] stopped";

enum rsw_fd_kind { FD_FREE = 0, FD_STDIN, FD_STDOUT, FD_STDERR, FD_DIR, FD_FILE };

typedef struct rsw_fd {
    enum rsw_fd_kind kind;
    int host_fd;
    char *rel;          // path from the sandbox root ("" = the root)
    char *preopen_name; // non-NULL for preopens
} rsw_fd;

typedef struct rsw_socket {
    int used;
    int host_fd;
    int type;          // SOCK_STREAM / SOCK_DGRAM
    int recv_timeout_ms;
    uint16_t bound_port;
} rsw_socket;

typedef struct rsw_advert {
    char instance[256];
    char type[128];
    void *handle;
} rsw_advert;

typedef struct rsw_state {
    const rsw_options *o;
    rsw_fd fds[RSW_MAX_FDS];
    rsw_socket socks[RSW_MAX_SOCKETS];
    rsw_advert adverts[RSW_MAX_ADVERTS];
    int exit_code;
    int stopped_on_port;

    // stdout filter (section 6)
    int osc_state;      // 0 text, 1 saw ESC, 2 in OSC, 3 ESC inside OSC
    char osc_buf[8192];
    size_t osc_len;
} rsw_state;

static bool rsw_aborted(rsw_state *st) {
    return st->o->abort_flag && *st->o->abort_flag;
}

// WASI errno values (wasi_snapshot_preview1).
enum {
    W_SUCCESS = 0, W_2BIG = 1, W_ACCES = 2, W_ADDRINUSE = 3, W_ADDRNOTAVAIL = 4,
    W_AGAIN = 6, W_BADF = 8, W_BUSY = 10, W_CONNREFUSED = 14, W_CONNRESET = 15,
    W_EXIST = 20, W_FAULT = 21, W_FBIG = 22, W_INTR = 27, W_INVAL = 28, W_IO = 29,
    W_ISDIR = 31, W_LOOP = 32, W_MFILE = 33, W_NAMETOOLONG = 37, W_NOENT = 44,
    W_NOMEM = 48, W_NOSPC = 51, W_NOSYS = 52, W_NOTDIR = 54, W_NOTEMPTY = 55,
    W_NOTSUP = 58, W_PERM = 63, W_PIPE = 64, W_ROFS = 69, W_SPIPE = 70,
    W_NOTCAPABLE = 76,
};

static int wasi_errno(int e) {
    switch (e) {
    case 0: return W_SUCCESS;
    case E2BIG: return W_2BIG;
    case EACCES: return W_ACCES;
    case EAGAIN: return W_AGAIN;
    case EBADF: return W_BADF;
    case EBUSY: return W_BUSY;
    case EEXIST: return W_EXIST;
    case EFAULT: return W_FAULT;
    case EFBIG: return W_FBIG;
    case EINTR: return W_INTR;
    case EINVAL: return W_INVAL;
    case EISDIR: return W_ISDIR;
    case ELOOP: return W_LOOP;
    case EMFILE: return W_MFILE;
    case ENAMETOOLONG: return W_NAMETOOLONG;
    case ENOENT: return W_NOENT;
    case ENOMEM: return W_NOMEM;
    case ENOSPC: return W_NOSPC;
    case ENOSYS: return W_NOSYS;
    case ENOTDIR: return W_NOTDIR;
    case ENOTEMPTY: return W_NOTEMPTY;
    case EPERM: return W_PERM;
    case EPIPE: return W_PIPE;
    case EROFS: return W_ROFS;
    case ESPIPE: return W_SPIPE;
    default: return W_IO;
    }
}

// rootshell_socket's errno values: WASI's names, rootshell's numbers
// (wasm/README.md, "Host ABI").
enum {
    RS_OK = 0, R_EADDRINUSE = 1, R_EACCES = 2, R_EAGAIN = 6, R_EBADF = 8,
    R_ECONNREFUSED = 14, R_EINTR = 27, R_EINVAL = 28, R_EIO = 29, R_EISCONN = 30,
    R_EMSGSIZE = 35, R_ENOBUFS = 42, R_ENOENT = 44, R_ENETUNREACH = 50,
    R_ENOSYS = 52, R_EPIPE = 64, R_ETIMEDOUT = 73,
};

static int rs_errno(int e) {
    switch (e) {
    case 0: return RS_OK;
    case EADDRINUSE: return R_EADDRINUSE;
    case EACCES: case EPERM: return R_EACCES;
    case EAGAIN:
#if EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK:
#endif
        return R_EAGAIN;
    case EBADF: case ENOTSOCK: return R_EBADF;
    case ECONNREFUSED: return R_ECONNREFUSED;
    case EINTR: return R_EINTR;
    case EINVAL: case EAFNOSUPPORT: case EADDRNOTAVAIL: return R_EINVAL;
    case EISCONN: return R_EISCONN;
    case EMSGSIZE: return R_EMSGSIZE;
    case ENOBUFS: case ENOMEM: return R_ENOBUFS;
    case ENOENT: return R_ENOENT;
    case ENETUNREACH: case EHOSTUNREACH: case ENETDOWN: case EHOSTDOWN: return R_ENETUNREACH;
    case ENOSYS: case EOPNOTSUPP: return R_ENOSYS;
    case EPIPE: case ECONNRESET: return R_EPIPE;
    case ETIMEDOUT: return R_ETIMEDOUT;
    default: return R_EIO;
    }
}

static void put_err(char *err, size_t len, const char *fmt, ...) {
    if (!err || !len) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, len, fmt, ap);
    va_end(ap);
}

static void write_all_fd(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len > 0 && fd >= 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        p += n;
        len -= (size_t)n;
    }
}

static void fs_note(rsw_state *st, char kind, const char *a, const char *b, int is_dir) {
    const rsw_host *h = st->o->host;
    if (h && h->fs_changed) h->fs_changed(h->ctx, kind, a, b, is_dir);
}

static int fd_alloc(rsw_state *st) {
    for (int i = 3; i < RSW_MAX_FDS; i++)
        if (st->fds[i].kind == FD_FREE) return i;
    return -1;
}

static rsw_fd *fd_get(rsw_state *st, int32_t fd) {
    if (fd < 0 || fd >= RSW_MAX_FDS || st->fds[fd].kind == FD_FREE) return NULL;
    return &st->fds[fd];
}

static void fd_release(rsw_fd *f) {
    if (f->kind == FD_DIR || f->kind == FD_FILE) {
        if (f->host_fd >= 0) close(f->host_fd);
    }
    free(f->rel);
    free(f->preopen_name);
    memset(f, 0, sizeof(*f));
    f->host_fd = -1;
}

// ============================================================================
// 2. Sandboxed paths
// ============================================================================
//
// Every path resolves to one relative to the sandbox root, then opens with
// openat(root, …). Rootshell's rules: a leading "/" or "~" means the root,
// and nothing may climb above it ("../../etc/passwd" → EACCES/NOTCAPABLE).

static int sandbox_join(const char *base, const char *path, size_t path_len,
                        char *out, size_t out_len) {
    if (memchr(path, '\0', path_len)) return W_INVAL;
    char *tmp = malloc(strlen(base) + path_len + 3);
    if (!tmp) return W_NOMEM;
    size_t off = 0;
    // "~", "~/x": the root. "/x": the root.
    size_t skip = 0;
    if (path_len >= 1 && path[0] == '~' && (path_len == 1 || path[1] == '/')) skip = 1;
    bool absolute = (path_len > skip && path[skip] == '/') || skip == 1;
    if (!absolute && base[0]) {
        off = (size_t)sprintf(tmp, "%s/", base);
    }
    memcpy(tmp + off, path + skip, path_len - skip);
    tmp[off + path_len - skip] = '\0';

    // Normalise component by component.
    const char *parts[256];
    size_t lens[256];
    int depth = 0;
    char *save = NULL;
    for (char *c = strtok_r(tmp, "/", &save); c; c = strtok_r(NULL, "/", &save)) {
        if (strcmp(c, ".") == 0) continue;
        if (strcmp(c, "..") == 0) {
            if (depth == 0) { free(tmp); return W_ACCES; } // rootshell: EACCES
            depth--;
            continue;
        }
        if (depth == 256) { free(tmp); return W_NAMETOOLONG; }
        parts[depth] = c;
        lens[depth] = strlen(c);
        depth++;
    }
    size_t pos = 0;
    for (int i = 0; i < depth; i++) {
        if (pos + lens[i] + 2 > out_len) { free(tmp); return W_NAMETOOLONG; }
        if (i) out[pos++] = '/';
        memcpy(out + pos, parts[i], lens[i]);
        pos += lens[i];
    }
    out[pos] = '\0';
    free(tmp);
    return W_SUCCESS;
}

static int sandbox_path(rsw_state *st, int32_t dirfd, const char *path, size_t len,
                        char *out, size_t out_len) {
    rsw_fd *d = fd_get(st, dirfd);
    if (!d) return W_BADF;
    if (d->kind != FD_DIR) return W_NOTDIR;
    return sandbox_join(d->rel ? d->rel : "", path, len, out, out_len);
}

// openat-style helpers on a path relative to the root; "" is the root itself.
#define REL(p) ((p)[0] ? (p) : ".")

// ============================================================================
// 3. WASI Preview 1
// ============================================================================

#define CTX ((rsw_state *)(_ctx->userdata))
#define CHECK(ptr, len) m3ApiCheckMem((ptr), (len))

static uint8_t wasi_filetype(mode_t m) {
    if (S_ISREG(m)) return 4;
    if (S_ISDIR(m)) return 3;
    if (S_ISCHR(m)) return 2;
    if (S_ISBLK(m)) return 1;
    if (S_ISLNK(m)) return 7;
    if (S_ISSOCK(m)) return 6;
    return 0;
}

static uint64_t ts_ns(struct timespec t) {
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void write_filestat(uint8_t *buf, const struct stat *s) {
    memset(buf, 0, 64);
    m3ApiWriteMem64(buf + 0, (uint64_t)s->st_dev);
    m3ApiWriteMem64(buf + 8, (uint64_t)s->st_ino);
    m3ApiWriteMem8(buf + 16, wasi_filetype(s->st_mode));
    m3ApiWriteMem64(buf + 24, (uint64_t)s->st_nlink);
    m3ApiWriteMem64(buf + 32, (uint64_t)s->st_size);
#if defined(__APPLE__)
    m3ApiWriteMem64(buf + 40, ts_ns(s->st_atimespec));
    m3ApiWriteMem64(buf + 48, ts_ns(s->st_mtimespec));
    m3ApiWriteMem64(buf + 56, ts_ns(s->st_ctimespec));
#else
    m3ApiWriteMem64(buf + 40, ts_ns(s->st_atim));
    m3ApiWriteMem64(buf + 48, ts_ns(s->st_mtim));
    m3ApiWriteMem64(buf + 56, ts_ns(s->st_ctim));
#endif
}

static int list_sizes(int n, const char *const *items, uint32_t *count, uint32_t *bytes) {
    *count = (uint32_t)n;
    *bytes = 0;
    for (int i = 0; i < n; i++) *bytes += (uint32_t)strlen(items[i]) + 1;
    return 0;
}

m3ApiRawFunction(w_args_sizes_get) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArgMem(uint32_t *, argc)
    m3ApiGetArgMem(uint32_t *, buf_size)
    CHECK(argc, 4); CHECK(buf_size, 4);
    uint32_t c, b;
    list_sizes(CTX->o->argc, CTX->o->argv, &c, &b);
    m3ApiWriteMem32(argc, c);
    m3ApiWriteMem32(buf_size, b);
    m3ApiReturn(W_SUCCESS);
}

static M3Result fill_list(IM3ImportContext _ctx, void *_mem, int n, const char *const *items,
                          uint32_t *ptrs, char *buf, uint32_t *ret) {
    uint32_t total = 0;
    for (int i = 0; i < n; i++) total += (uint32_t)strlen(items[i]) + 1;
    (void)_ctx;
    size_t mem = m3_GetMemorySizeAt(_mem);
    if ((uint8_t *)ptrs < (uint8_t *)_mem || (uint8_t *)ptrs + 4ull * (uint32_t)n > (uint8_t *)_mem + mem
        || (uint8_t *)buf < (uint8_t *)_mem || (uint8_t *)buf + total > (uint8_t *)_mem + mem)
        return m3Err_trapOutOfBoundsMemoryAccess;
    for (int i = 0; i < n; i++) {
        size_t l = strlen(items[i]) + 1;
        memcpy(buf, items[i], l);
        m3ApiWriteMem32(&ptrs[i], m3ApiPtrToOffset(buf));
        buf += l;
    }
    *ret = W_SUCCESS;
    return m3Err_none;
}

m3ApiRawFunction(w_args_get) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArgMem(uint32_t *, ptrs)
    m3ApiGetArgMem(char *, buf)
    return fill_list(_ctx, _mem, CTX->o->argc, CTX->o->argv, ptrs, buf, raw_return);
}

m3ApiRawFunction(w_environ_sizes_get) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArgMem(uint32_t *, count)
    m3ApiGetArgMem(uint32_t *, buf_size)
    CHECK(count, 4); CHECK(buf_size, 4);
    uint32_t c, b;
    list_sizes(CTX->o->envc, CTX->o->envp, &c, &b);
    m3ApiWriteMem32(count, c);
    m3ApiWriteMem32(buf_size, b);
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_environ_get) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArgMem(uint32_t *, ptrs)
    m3ApiGetArgMem(char *, buf)
    return fill_list(_ctx, _mem, CTX->o->envc, CTX->o->envp, ptrs, buf, raw_return);
}

m3ApiRawFunction(w_clock_res_get) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(uint32_t, id)
    m3ApiGetArgMem(uint64_t *, res)
    CHECK(res, 8);
    if (id > 3) m3ApiReturn(W_INVAL);
    m3ApiWriteMem64(res, 1000);
    m3ApiReturn(W_SUCCESS);
}

static uint64_t now_ns(uint32_t id) {
    struct timespec t;
    clock_gettime(id == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC, &t);
    return ts_ns(t);
}

m3ApiRawFunction(w_clock_time_get) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(uint32_t, id)
    m3ApiGetArg(uint64_t, precision)
    m3ApiGetArgMem(uint64_t *, out)
    (void)precision;
    CHECK(out, 8);
    if (id > 3) m3ApiReturn(W_INVAL);
    m3ApiWriteMem64(out, now_ns(id));
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_random_get) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArgMem(uint8_t *, buf)
    m3ApiGetArg(uint32_t, len)
    CHECK(buf, len);
#if defined(__APPLE__)
    arc4random_buf(buf, len);
#else
    size_t got = 0;
    while (got < len) {
        ssize_t n = getrandom(buf + got, len - got, 0);
        if (n < 0) { if (errno == EINTR) continue; m3ApiReturn(W_IO); }
        got += (size_t)n;
    }
#endif
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_sched_yield) {
    m3ApiReturnType(uint32_t)
    sched_yield();
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_proc_exit) {
    m3ApiGetArg(uint32_t, code)
    CTX->exit_code = (int)code;
    m3ApiTrap(m3Err_trapExit);
}

m3ApiRawFunction(w_proc_raise) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(uint32_t, sig)
    (void)sig;
    m3ApiReturn(W_NOSYS);
}

// --- stdio, files ---

static void stdout_filtered(rsw_state *st, const uint8_t *p, size_t n);

static int do_write(rsw_state *st, rsw_fd *f, const uint8_t *p, size_t n, size_t *done) {
    *done = 0;
    if (f->kind == FD_STDOUT) {
        stdout_filtered(st, p, n);
        *done = n;
        return W_SUCCESS;
    }
    if (f->kind == FD_STDERR) {
        write_all_fd(st->o->err_fd, p, n);
        *done = n;
        return W_SUCCESS;
    }
    if (f->kind != FD_FILE) return W_BADF;
    ssize_t w = write(f->host_fd, p, n);
    if (w < 0) return wasi_errno(errno);
    *done = (size_t)w;
    return W_SUCCESS;
}

// Reads stdin without blocking the abort: polls in short steps.
static int read_stdin(rsw_state *st, uint8_t *p, size_t n, size_t *done) {
    *done = 0;
    int fd = st->o->in_fd;
    if (fd < 0) return W_SUCCESS; // end of file
    for (;;) {
        if (rsw_aborted(st)) return W_INTR;
        struct pollfd pf = { .fd = fd, .events = POLLIN };
        int r = poll(&pf, 1, RSW_POLL_MS);
        if (r < 0 && errno != EINTR) return wasi_errno(errno);
        if (r > 0) break;
    }
    ssize_t got = read(fd, p, n);
    if (got < 0) return wasi_errno(errno);
    *done = (size_t)got;
    return W_SUCCESS;
}

typedef struct { uint32_t buf; uint32_t len; } wasi_iovec;

m3ApiRawFunction(w_fd_write) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(wasi_iovec *, iovs)
    m3ApiGetArg(uint32_t, iovs_len)
    m3ApiGetArgMem(uint32_t *, nwritten)
    CHECK(iovs, (uint64_t)iovs_len * sizeof(wasi_iovec));
    CHECK(nwritten, 4);
    rsw_fd *f = fd_get(CTX, fd);
    if (!f) m3ApiReturn(W_BADF);
    uint32_t total = 0;
    for (uint32_t i = 0; i < iovs_len; i++) {
        uint32_t off = m3ApiReadMem32(&iovs[i].buf), len = m3ApiReadMem32(&iovs[i].len);
        uint8_t *p = m3ApiOffsetToPtr(off);
        CHECK(p, len);
        size_t done;
        int e = do_write(CTX, f, p, len, &done);
        if (e) { if (total) break; m3ApiReturn(e); }
        total += (uint32_t)done;
        if (done < len) break;
    }
    m3ApiWriteMem32(nwritten, total);
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_fd_read) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(wasi_iovec *, iovs)
    m3ApiGetArg(uint32_t, iovs_len)
    m3ApiGetArgMem(uint32_t *, nread)
    CHECK(iovs, (uint64_t)iovs_len * sizeof(wasi_iovec));
    CHECK(nread, 4);
    rsw_fd *f = fd_get(CTX, fd);
    if (!f) m3ApiReturn(W_BADF);
    uint32_t total = 0;
    for (uint32_t i = 0; i < iovs_len; i++) {
        uint32_t off = m3ApiReadMem32(&iovs[i].buf), len = m3ApiReadMem32(&iovs[i].len);
        uint8_t *p = m3ApiOffsetToPtr(off);
        CHECK(p, len);
        if (!len) continue;
        size_t done = 0;
        int e;
        if (f->kind == FD_STDIN) {
            e = read_stdin(CTX, p, len, &done);
        } else if (f->kind == FD_FILE) {
            ssize_t r = read(f->host_fd, p, len);
            e = r < 0 ? wasi_errno(errno) : W_SUCCESS;
            done = r < 0 ? 0 : (size_t)r;
        } else {
            e = f->kind == FD_DIR ? W_ISDIR : W_BADF;
        }
        if (e) { if (total) break; m3ApiReturn(e); }
        total += (uint32_t)done;
        if (done < len || f->kind == FD_STDIN) break; // a short read ends it
    }
    m3ApiWriteMem32(nread, total);
    m3ApiReturn(W_SUCCESS);
}

static int pread_pwrite(rsw_state *st, int32_t fd, wasi_iovec *iovs, uint32_t n, uint64_t offset,
                        bool writing, void *_mem, uint32_t *out) {
    rsw_fd *f = fd_get(st, fd);
    if (!f) return W_BADF;
    if (f->kind != FD_FILE) return W_SPIPE;
    uint32_t total = 0;
    size_t mem = m3_GetMemorySizeAt(_mem);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t off = m3ApiReadMem32(&iovs[i].buf), len = m3ApiReadMem32(&iovs[i].len);
        if ((uint64_t)off + len > mem) return W_FAULT;
        uint8_t *p = (uint8_t *)_mem + off;
        ssize_t r = writing ? pwrite(f->host_fd, p, len, (off_t)(offset + total))
                            : pread(f->host_fd, p, len, (off_t)(offset + total));
        if (r < 0) { if (total) break; return wasi_errno(errno); }
        total += (uint32_t)r;
        if ((uint32_t)r < len) break;
    }
    *out = total;
    return W_SUCCESS;
}

m3ApiRawFunction(w_fd_pread) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(wasi_iovec *, iovs)
    m3ApiGetArg(uint32_t, n)
    m3ApiGetArg(uint64_t, offset)
    m3ApiGetArgMem(uint32_t *, nread)
    CHECK(iovs, (uint64_t)n * sizeof(wasi_iovec)); CHECK(nread, 4);
    uint32_t total = 0;
    int e = pread_pwrite(CTX, fd, iovs, n, offset, false, _mem, &total);
    if (!e) m3ApiWriteMem32(nread, total);
    m3ApiReturn(e);
}

m3ApiRawFunction(w_fd_pwrite) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(wasi_iovec *, iovs)
    m3ApiGetArg(uint32_t, n)
    m3ApiGetArg(uint64_t, offset)
    m3ApiGetArgMem(uint32_t *, nwritten)
    CHECK(iovs, (uint64_t)n * sizeof(wasi_iovec)); CHECK(nwritten, 4);
    uint32_t total = 0;
    int e = pread_pwrite(CTX, fd, iovs, n, offset, true, _mem, &total);
    if (!e) m3ApiWriteMem32(nwritten, total);
    m3ApiReturn(e);
}

m3ApiRawFunction(w_fd_close) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    rsw_fd *f = fd_get(CTX, fd);
    if (!f) m3ApiReturn(W_BADF);
    if (f->preopen_name) m3ApiReturn(W_NOTSUP); // keep the sandbox root
    if (f->kind == FD_STDIN || f->kind == FD_STDOUT || f->kind == FD_STDERR) {
        // The terminal stays the app's; the program just loses its handle.
        memset(f, 0, sizeof(*f));
        f->host_fd = -1;
        m3ApiReturn(W_SUCCESS);
    }
    fd_release(f);
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_fd_seek) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArg(int64_t, offset)
    m3ApiGetArg(uint32_t, whence)
    m3ApiGetArgMem(uint64_t *, result)
    CHECK(result, 8);
    rsw_fd *f = fd_get(CTX, fd);
    if (!f) m3ApiReturn(W_BADF);
    if (f->kind != FD_FILE) m3ApiReturn(W_SPIPE);
    int w = whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : whence == 2 ? SEEK_END : -1;
    if (w < 0) m3ApiReturn(W_INVAL);
    off_t r = lseek(f->host_fd, (off_t)offset, w);
    if (r < 0) m3ApiReturn(wasi_errno(errno));
    m3ApiWriteMem64(result, (uint64_t)r);
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_fd_tell) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(uint64_t *, result)
    CHECK(result, 8);
    rsw_fd *f = fd_get(CTX, fd);
    if (!f) m3ApiReturn(W_BADF);
    if (f->kind != FD_FILE) m3ApiReturn(W_SPIPE);
    off_t r = lseek(f->host_fd, 0, SEEK_CUR);
    if (r < 0) m3ApiReturn(wasi_errno(errno));
    m3ApiWriteMem64(result, (uint64_t)r);
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_fd_sync) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    rsw_fd *f = fd_get(CTX, fd);
    if (!f) m3ApiReturn(W_BADF);
    if (f->kind == FD_FILE && fsync(f->host_fd) != 0) m3ApiReturn(wasi_errno(errno));
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_fd_noop_advise) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArg(uint64_t, a)
    m3ApiGetArg(uint64_t, b)
    m3ApiGetArg(uint32_t, c)
    (void)a; (void)b; (void)c;
    m3ApiReturn(fd_get(CTX, fd) ? W_SUCCESS : W_BADF);
}

m3ApiRawFunction(w_fd_allocate) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArg(uint64_t, offset)
    m3ApiGetArg(uint64_t, len)
    rsw_fd *f = fd_get(CTX, fd);
    if (!f) m3ApiReturn(W_BADF);
    if (f->kind != FD_FILE) m3ApiReturn(W_BADF);
    struct stat s;
    if (fstat(f->host_fd, &s) != 0) m3ApiReturn(wasi_errno(errno));
    if ((uint64_t)s.st_size < offset + len && ftruncate(f->host_fd, (off_t)(offset + len)) != 0)
        m3ApiReturn(wasi_errno(errno));
    m3ApiReturn(W_SUCCESS);
}

static void write_fdstat(uint8_t *buf, uint8_t filetype, uint16_t flags) {
    memset(buf, 0, 24);
    m3ApiWriteMem8(buf + 0, filetype);
    m3ApiWriteMem16(buf + 2, flags);
    m3ApiWriteMem64(buf + 8, ~0ull);
    m3ApiWriteMem64(buf + 16, ~0ull);
}

m3ApiRawFunction(w_fd_fdstat_get) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(uint8_t *, buf)
    CHECK(buf, 24);
    rsw_fd *f = fd_get(CTX, fd);
    if (!f) m3ApiReturn(W_BADF);
    uint8_t type = 2;
    uint16_t flags = 0;
    if (f->kind == FD_DIR) type = 3;
    if (f->kind == FD_FILE) {
        struct stat s;
        type = fstat(f->host_fd, &s) == 0 ? wasi_filetype(s.st_mode) : 4;
        int fl = fcntl(f->host_fd, F_GETFL);
        if (fl >= 0 && (fl & O_APPEND)) flags |= 1;
        if (fl >= 0 && (fl & O_NONBLOCK)) flags |= 4;
    }
    if (f->kind == FD_STDOUT || f->kind == FD_STDERR) flags |= 1; // append
    write_fdstat(buf, type, flags);
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_fd_fdstat_set_flags) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArg(uint32_t, flags)
    rsw_fd *f = fd_get(CTX, fd);
    if (!f) m3ApiReturn(W_BADF);
    if (f->kind == FD_FILE) {
        int fl = fcntl(f->host_fd, F_GETFL);
        if (fl < 0) m3ApiReturn(wasi_errno(errno));
        fl = (flags & 1) ? (fl | O_APPEND) : (fl & ~O_APPEND);
        fl = (flags & 4) ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
        if (fcntl(f->host_fd, F_SETFL, fl) != 0) m3ApiReturn(wasi_errno(errno));
    }
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_fd_filestat_get) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(uint8_t *, buf)
    CHECK(buf, 64);
    rsw_fd *f = fd_get(CTX, fd);
    if (!f) m3ApiReturn(W_BADF);
    struct stat s;
    memset(&s, 0, sizeof(s));
    if (f->kind == FD_FILE || f->kind == FD_DIR) {
        int hfd = f->host_fd >= 0 ? f->host_fd : CTX->o->root_dirfd;
        if (fstat(hfd, &s) != 0) m3ApiReturn(wasi_errno(errno));
    } else {
        s.st_mode = S_IFCHR | 0600;
        s.st_nlink = 1;
    }
    write_filestat(buf, &s);
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_fd_filestat_set_size) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArg(uint64_t, size)
    rsw_fd *f = fd_get(CTX, fd);
    if (!f) m3ApiReturn(W_BADF);
    if (f->kind != FD_FILE) m3ApiReturn(W_BADF);
    if (ftruncate(f->host_fd, (off_t)size) != 0) m3ApiReturn(wasi_errno(errno));
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_fd_filestat_set_times) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArg(uint64_t, atim)
    m3ApiGetArg(uint64_t, mtim)
    m3ApiGetArg(uint32_t, flags)
    (void)atim; (void)mtim; (void)flags;
    m3ApiReturn(fd_get(CTX, fd) ? W_SUCCESS : W_BADF);
}

m3ApiRawFunction(w_fd_prestat_get) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(uint8_t *, buf)
    CHECK(buf, 8);
    rsw_fd *f = fd_get(CTX, fd);
    if (!f || !f->preopen_name) m3ApiReturn(W_BADF);
    m3ApiWriteMem8(buf, 0);
    m3ApiWriteMem32(buf + 4, (uint32_t)strlen(f->preopen_name));
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_fd_prestat_dir_name) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(char *, path)
    m3ApiGetArg(uint32_t, len)
    CHECK(path, len);
    rsw_fd *f = fd_get(CTX, fd);
    if (!f || !f->preopen_name) m3ApiReturn(W_BADF);
    size_t n = strlen(f->preopen_name);
    if (len < n) m3ApiReturn(W_NAMETOOLONG);
    memcpy(path, f->preopen_name, n);
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_fd_readdir) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(uint8_t *, buf)
    m3ApiGetArg(uint32_t, buf_len)
    m3ApiGetArg(uint64_t, cookie)
    m3ApiGetArgMem(uint32_t *, bufused)
    CHECK(buf, buf_len); CHECK(bufused, 4);
    rsw_fd *f = fd_get(CTX, fd);
    if (!f) m3ApiReturn(W_BADF);
    if (f->kind != FD_DIR) m3ApiReturn(W_NOTDIR);
    int dup_fd = openat(CTX->o->root_dirfd, REL(f->rel), O_RDONLY | O_DIRECTORY);
    if (dup_fd < 0) m3ApiReturn(wasi_errno(errno));
    DIR *d = fdopendir(dup_fd);
    if (!d) { close(dup_fd); m3ApiReturn(wasi_errno(errno)); }
    uint32_t used = 0;
    uint64_t index = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (index++ < cookie) continue;
        size_t nl = strlen(e->d_name);
        uint8_t hdr[24];
        memset(hdr, 0, sizeof(hdr));
        uint8_t type = 0;
        switch (e->d_type) {
        case DT_REG: type = 4; break;
        case DT_DIR: type = 3; break;
        case DT_LNK: type = 7; break;
        case DT_CHR: type = 2; break;
        case DT_BLK: type = 1; break;
        case DT_SOCK: type = 6; break;
        default: type = 0;
        }
        m3ApiWriteMem64(hdr + 0, index);
        m3ApiWriteMem64(hdr + 8, (uint64_t)e->d_ino);
        m3ApiWriteMem32(hdr + 16, (uint32_t)nl);
        m3ApiWriteMem8(hdr + 20, type);
        // Partial entries are allowed: the caller sees bufused == buf_len and
        // asks again with a bigger buffer.
        uint32_t room = buf_len - used;
        uint32_t take = room < 24 ? room : 24;
        memcpy(buf + used, hdr, take);
        used += take;
        if (take < 24) break;
        room = buf_len - used;
        take = room < nl ? room : (uint32_t)nl;
        memcpy(buf + used, e->d_name, take);
        used += take;
        if (used == buf_len) break;
    }
    closedir(d);
    m3ApiWriteMem32(bufused, used);
    m3ApiReturn(W_SUCCESS);
}

// WASI rights bits that matter for the open mode.
#define RIGHT_FD_READ  (1ull << 1)
#define RIGHT_FD_WRITE (1ull << 6)

m3ApiRawFunction(w_path_open) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, dirfd)
    m3ApiGetArg(uint32_t, dirflags)
    m3ApiGetArgMem(const char *, path)
    m3ApiGetArg(uint32_t, path_len)
    m3ApiGetArg(uint32_t, oflags)
    m3ApiGetArg(uint64_t, rights)
    m3ApiGetArg(uint64_t, rights_inh)
    m3ApiGetArg(uint32_t, fdflags)
    m3ApiGetArgMem(uint32_t *, fd_out)
    (void)rights_inh;
    CHECK(path, path_len); CHECK(fd_out, 4);
    char rel[4096];
    int e = sandbox_path(CTX, dirfd, path, path_len, rel, sizeof(rel));
    if (e) m3ApiReturn(e == W_NOTCAPABLE ? W_NOTCAPABLE : e);

    int flags = O_CLOEXEC;
    bool want_dir = oflags & 2;
    bool r = rights & RIGHT_FD_READ, w = rights & RIGHT_FD_WRITE;
    if (oflags & (1 | 8)) w = true; // create / truncate need writing
    if (want_dir) flags |= O_RDONLY | O_DIRECTORY;
    else if (r && w) flags |= O_RDWR;
    else if (w) flags |= O_WRONLY;
    else flags |= O_RDONLY;
    if (oflags & 1) flags |= O_CREAT;
    if (oflags & 4) flags |= O_EXCL;
    if (oflags & 8) flags |= O_TRUNC;
    if (fdflags & 1) flags |= O_APPEND;
    if (fdflags & 4) flags |= O_NONBLOCK;
    if (!(dirflags & 1)) flags |= O_NOFOLLOW; // lookupflags.symlink_follow

    bool existed = true;
    if (flags & O_CREAT) {
        struct stat pre;
        existed = fstatat(CTX->o->root_dirfd, REL(rel), &pre, AT_SYMLINK_NOFOLLOW) == 0;
    }
    int hfd = openat(CTX->o->root_dirfd, REL(rel), flags, 0644);
    if (hfd < 0 && errno == EISDIR && !want_dir && !w) {
        hfd = openat(CTX->o->root_dirfd, REL(rel), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    }
    if (hfd < 0) m3ApiReturn(wasi_errno(errno));
    if (!existed) fs_note(CTX, 'c', rel, NULL, 0);
    struct stat s;
    if (fstat(hfd, &s) != 0) { int er = errno; close(hfd); m3ApiReturn(wasi_errno(er)); }
    int slot = fd_alloc(CTX);
    if (slot < 0) { close(hfd); m3ApiReturn(W_MFILE); }
    rsw_fd *f = &CTX->fds[slot];
    f->kind = S_ISDIR(s.st_mode) ? FD_DIR : FD_FILE;
    f->host_fd = hfd;
    f->rel = strdup(rel);
    m3ApiWriteMem32(fd_out, (uint32_t)slot);
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_path_filestat_get) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, dirfd)
    m3ApiGetArg(uint32_t, flags)
    m3ApiGetArgMem(const char *, path)
    m3ApiGetArg(uint32_t, path_len)
    m3ApiGetArgMem(uint8_t *, buf)
    CHECK(path, path_len); CHECK(buf, 64);
    char rel[4096];
    int e = sandbox_path(CTX, dirfd, path, path_len, rel, sizeof(rel));
    if (e) m3ApiReturn(e);
    struct stat s;
    if (fstatat(CTX->o->root_dirfd, REL(rel), &s, (flags & 1) ? 0 : AT_SYMLINK_NOFOLLOW) != 0)
        m3ApiReturn(wasi_errno(errno));
    write_filestat(buf, &s);
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_path_filestat_set_times) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, dirfd)
    m3ApiGetArg(uint32_t, flags)
    m3ApiGetArgMem(const char *, path)
    m3ApiGetArg(uint32_t, path_len)
    m3ApiGetArg(uint64_t, atim)
    m3ApiGetArg(uint64_t, mtim)
    m3ApiGetArg(uint32_t, fst_flags)
    (void)flags; (void)atim; (void)mtim; (void)fst_flags;
    CHECK(path, path_len);
    char rel[4096];
    int e = sandbox_path(CTX, dirfd, path, path_len, rel, sizeof(rel));
    m3ApiReturn(e);
}

typedef int (*path1_fn)(int root, const char *rel);
static int op_mkdir(int root, const char *rel) { return mkdirat(root, rel, 0755); }
static int op_rmdir(int root, const char *rel) { return unlinkat(root, rel, AT_REMOVEDIR); }
static int op_unlink(int root, const char *rel) { return unlinkat(root, rel, 0); }

static int path1(rsw_state *st, int32_t dirfd, const char *path, uint32_t len, path1_fn fn) {
    char rel[4096];
    int e = sandbox_path(st, dirfd, path, len, rel, sizeof(rel));
    if (e) return e;
    if (!rel[0]) return W_ACCES; // never the root itself
    if (fn(st->o->root_dirfd, rel) != 0) return wasi_errno(errno);
    if (fn == op_mkdir) fs_note(st, 'c', rel, NULL, 1);
    else fs_note(st, 'r', rel, NULL, fn == op_rmdir);
    return W_SUCCESS;
}

m3ApiRawFunction(w_path_create_directory) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, dirfd)
    m3ApiGetArgMem(const char *, path)
    m3ApiGetArg(uint32_t, len)
    CHECK(path, len);
    m3ApiReturn(path1(CTX, dirfd, path, len, op_mkdir));
}

m3ApiRawFunction(w_path_remove_directory) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, dirfd)
    m3ApiGetArgMem(const char *, path)
    m3ApiGetArg(uint32_t, len)
    CHECK(path, len);
    m3ApiReturn(path1(CTX, dirfd, path, len, op_rmdir));
}

m3ApiRawFunction(w_path_unlink_file) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, dirfd)
    m3ApiGetArgMem(const char *, path)
    m3ApiGetArg(uint32_t, len)
    CHECK(path, len);
    m3ApiReturn(path1(CTX, dirfd, path, len, op_unlink));
}

m3ApiRawFunction(w_path_rename) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, old_fd)
    m3ApiGetArgMem(const char *, old_path)
    m3ApiGetArg(uint32_t, old_len)
    m3ApiGetArg(int32_t, new_fd)
    m3ApiGetArgMem(const char *, new_path)
    m3ApiGetArg(uint32_t, new_len)
    CHECK(old_path, old_len); CHECK(new_path, new_len);
    char a[4096], b[4096];
    int e = sandbox_path(CTX, old_fd, old_path, old_len, a, sizeof(a));
    if (!e) e = sandbox_path(CTX, new_fd, new_path, new_len, b, sizeof(b));
    if (e) m3ApiReturn(e);
    if (!a[0] || !b[0]) m3ApiReturn(W_ACCES);
    if (renameat(CTX->o->root_dirfd, a, CTX->o->root_dirfd, b) != 0) m3ApiReturn(wasi_errno(errno));
    fs_note(CTX, 'm', a, b, 0);
    m3ApiReturn(W_SUCCESS);
}

m3ApiRawFunction(w_path_readlink) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArg(int32_t, dirfd)
    m3ApiGetArgMem(const char *, path)
    m3ApiGetArg(uint32_t, len)
    m3ApiGetArgMem(char *, buf)
    m3ApiGetArg(uint32_t, buf_len)
    m3ApiGetArgMem(uint32_t *, used)
    CHECK(path, len); CHECK(buf, buf_len); CHECK(used, 4);
    char rel[4096];
    int e = sandbox_path(CTX, dirfd, path, len, rel, sizeof(rel));
    if (e) m3ApiReturn(e);
    ssize_t n = readlinkat(CTX->o->root_dirfd, REL(rel), buf, buf_len);
    if (n < 0) m3ApiReturn(wasi_errno(errno));
    m3ApiWriteMem32(used, (uint32_t)n);
    m3ApiReturn(W_SUCCESS);
}

// Links could point out of the sandbox: not offered, as in rootshell.
m3ApiRawFunction(w_path_symlink) {
    m3ApiReturnType(uint32_t)
    m3ApiReturn(W_NOTSUP);
}

m3ApiRawFunction(w_path_link) {
    m3ApiReturnType(uint32_t)
    m3ApiReturn(W_NOTSUP);
}

// poll_oneoff: clocks, and stdin. Records are 48 bytes in, 32 out.
m3ApiRawFunction(w_poll_oneoff) {
    m3ApiReturnType(uint32_t)
    m3ApiGetArgMem(const uint8_t *, in)
    m3ApiGetArgMem(uint8_t *, out)
    m3ApiGetArg(uint32_t, nsubs)
    m3ApiGetArgMem(uint32_t *, nevents)
    CHECK(in, (uint64_t)nsubs * 48); CHECK(out, (uint64_t)nsubs * 32); CHECK(nevents, 4);
    if (nsubs == 0) m3ApiReturn(W_INVAL);
    rsw_state *st = CTX;

    uint64_t start = now_ns(1);
    int64_t wait_ns = -1; // -1: until an fd is ready
    for (uint32_t i = 0; i < nsubs; i++) {
        const uint8_t *s = in + i * 48;
        if (m3ApiReadMem8(s + 8) != 0) continue;
        uint32_t id = m3ApiReadMem32(s + 16);
        uint64_t timeout = m3ApiReadMem64(s + 24);
        uint16_t flags = m3ApiReadMem16(s + 40);
        int64_t rel;
        if (flags & 1) { // absolute
            uint64_t now = now_ns(id);
            rel = timeout > now ? (int64_t)(timeout - now) : 0;
        } else {
            rel = (int64_t)timeout;
        }
        if (wait_ns < 0 || rel < wait_ns) wait_ns = rel;
    }

    uint32_t count = 0;
    for (;;) {
        if (rsw_aborted(st)) m3ApiTrap(rsw_err_stopped);
        // fd subscriptions
        struct pollfd pfs[16];
        uint32_t map[16];
        int npf = 0;
        for (uint32_t i = 0; i < nsubs && npf < 16; i++) {
            const uint8_t *s = in + i * 48;
            uint8_t tag = m3ApiReadMem8(s + 8);
            if (tag == 0) continue;
            int32_t fd = (int32_t)m3ApiReadMem32(s + 16);
            rsw_fd *f = fd_get(st, fd);
            uint8_t *ev = out + count * 32;
            if (!f) {
                memset(ev, 0, 32);
                m3ApiWriteMem64(ev, m3ApiReadMem64(s));
                m3ApiWriteMem16(ev + 8, W_BADF);
                m3ApiWriteMem8(ev + 10, tag);
                count++;
                continue;
            }
            int hfd = f->kind == FD_STDIN ? st->o->in_fd
                    : f->kind == FD_STDOUT ? st->o->out_fd
                    : f->kind == FD_STDERR ? st->o->err_fd : f->host_fd;
            if (hfd < 0 || f->kind == FD_STDOUT || f->kind == FD_STDERR || f->kind == FD_DIR) {
                // Always ready (stdin without a terminal reads end of file).
                memset(ev, 0, 32);
                m3ApiWriteMem64(ev, m3ApiReadMem64(s));
                m3ApiWriteMem8(ev + 10, tag);
                if (hfd < 0 && tag == 1) m3ApiWriteMem16(ev + 24, 1); // hangup
                count++;
                continue;
            }
            pfs[npf].fd = hfd;
            pfs[npf].events = tag == 1 ? POLLIN : POLLOUT;
            pfs[npf].revents = 0;
            map[npf++] = i;
        }
        if (count) break;

        int64_t elapsed = (int64_t)(now_ns(1) - start);
        int64_t left = wait_ns < 0 ? -1 : (wait_ns > elapsed ? wait_ns - elapsed : 0);
        int step = RSW_POLL_MS;
        if (left >= 0 && left / 1000000 < step) step = (int)(left / 1000000);
        if (left > 0 && step == 0) step = 1;

        if (npf) {
            int r = poll(pfs, (nfds_t)npf, step);
            if (r > 0) {
                for (int k = 0; k < npf; k++) {
                    if (!pfs[k].revents) continue;
                    const uint8_t *s = in + map[k] * 48;
                    uint8_t *ev = out + count * 32;
                    memset(ev, 0, 32);
                    m3ApiWriteMem64(ev, m3ApiReadMem64(s));
                    m3ApiWriteMem8(ev + 10, m3ApiReadMem8(s + 8));
                    m3ApiWriteMem64(ev + 16, 1);
                    if (pfs[k].revents & POLLHUP) m3ApiWriteMem16(ev + 24, 1);
                    count++;
                }
                break;
            }
        } else if (step > 0) {
            struct timespec ts = { step / 1000, (long)(step % 1000) * 1000000L };
            nanosleep(&ts, NULL);
        }

        if (wait_ns >= 0 && (int64_t)(now_ns(1) - start) >= wait_ns) {
            for (uint32_t i = 0; i < nsubs; i++) {
                const uint8_t *s = in + i * 48;
                if (m3ApiReadMem8(s + 8) != 0) continue;
                uint8_t *ev = out + count * 32;
                memset(ev, 0, 32);
                m3ApiWriteMem64(ev, m3ApiReadMem64(s));
                m3ApiWriteMem8(ev + 10, 0);
                count++;
            }
            break;
        }
    }
    m3ApiWriteMem32(nevents, count);
    m3ApiReturn(W_SUCCESS);
}

// Not in Preview 1's socket story here: rootshell_socket is the ABI.
m3ApiRawFunction(w_sock_nosys) {
    m3ApiReturnType(uint32_t)
    m3ApiReturn(W_NOSYS);
}

// ============================================================================
// 4. rootshell_socket_*
// ============================================================================

static rsw_socket *sock_get(rsw_state *st, int32_t fd) {
    if (fd < 3 || fd >= RSW_MAX_SOCKETS || !st->socks[fd].used) return NULL;
    return &st->socks[fd];
}

// sockaddr blobs with the family in the first byte: AF_INET 2, AF_INET6 30.
static int blob_to_sockaddr(const uint8_t *a, uint32_t len, struct sockaddr_storage *ss, socklen_t *sl) {
    memset(ss, 0, sizeof(*ss));
    if (len < 8) return R_EINVAL;
    if (a[0] == 2) {
        struct sockaddr_in *in = (struct sockaddr_in *)ss;
        in->sin_family = AF_INET;
        memcpy(&in->sin_port, a + 2, 2);
        memcpy(&in->sin_addr, a + 4, 4);
#if defined(__APPLE__)
        in->sin_len = sizeof(*in);
#endif
        *sl = sizeof(*in);
        return RS_OK;
    }
    if (a[0] == 30) {
        if (len < 28) return R_EINVAL;
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)ss;
        in6->sin6_family = AF_INET6;
        memcpy(&in6->sin6_port, a + 2, 2);
        memcpy(&in6->sin6_flowinfo, a + 4, 4);
        memcpy(&in6->sin6_addr, a + 8, 16);
        uint32_t scope;
        memcpy(&scope, a + 24, 4);
        in6->sin6_scope_id = scope;
#if defined(__APPLE__)
        in6->sin6_len = sizeof(*in6);
#endif
        *sl = sizeof(*in6);
        return RS_OK;
    }
    return R_EINVAL;
}

static uint32_t sockaddr_to_blob(const struct sockaddr *sa, uint8_t *out, uint32_t room) {
    uint8_t b[28];
    memset(b, 0, sizeof(b));
    uint32_t n = 0;
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)sa;
        b[0] = 2;
        memcpy(b + 2, &in->sin_port, 2);
        memcpy(b + 4, &in->sin_addr, 4);
        n = 16;
    } else if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)sa;
        b[0] = 30;
        memcpy(b + 2, &in6->sin6_port, 2);
        memcpy(b + 4, &in6->sin6_flowinfo, 4);
        memcpy(b + 8, &in6->sin6_addr, 16);
        uint32_t scope = in6->sin6_scope_id;
        memcpy(b + 24, &scope, 4);
        n = 28;
    }
    memcpy(out, b, n < room ? n : room);
    return n;
}

// Waits for `events` on `fd` in short steps, so a stop request is seen.
// Returns RS_OK when ready, R_ETIMEDOUT after timeout_ms (0: forever),
// R_EINTR when stopped.
static int wait_fd(rsw_state *st, int fd, short events, int timeout_ms) {
    uint64_t start = now_ns(1);
    for (;;) {
        if (rsw_aborted(st)) return R_EINTR;
        int step = RSW_POLL_MS;
        if (timeout_ms > 0) {
            int64_t left = (int64_t)timeout_ms - (int64_t)((now_ns(1) - start) / 1000000);
            if (left <= 0) return R_ETIMEDOUT;
            if (left < step) step = (int)left;
        }
        struct pollfd pf = { .fd = fd, .events = events };
        int r = poll(&pf, 1, step);
        if (r > 0) return RS_OK;
        if (r < 0 && errno != EINTR) return rs_errno(errno);
    }
}

static M3Result stop_trap(rsw_state *st) {
    return rsw_aborted(st) ? rsw_err_stopped : m3Err_none;
}

m3ApiRawFunction(r_socket) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, domain)
    m3ApiGetArg(int32_t, type)
    m3ApiGetArgMem(int32_t *, fd_out)
    CHECK(fd_out, 4);
    int af = domain == 2 ? AF_INET : domain == 30 ? AF_INET6 : -1;
    int ty = type == 1 ? SOCK_STREAM : type == 2 ? SOCK_DGRAM : -1;
    if (af < 0 || ty < 0) m3ApiReturn(R_EINVAL);
    int slot = -1;
    for (int i = 3; i < RSW_MAX_SOCKETS; i++) if (!CTX->socks[i].used) { slot = i; break; }
    if (slot < 0) m3ApiReturn(R_ENOBUFS);
    int s = socket(af, ty, 0);
    if (s < 0) m3ApiReturn(rs_errno(errno));
    fcntl(s, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
    if (ty == SOCK_DGRAM) setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
#ifdef SO_NOSIGPIPE
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (ty == SOCK_STREAM) setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    rsw_socket *k = &CTX->socks[slot];
    memset(k, 0, sizeof(*k));
    k->used = 1;
    k->host_fd = s;
    k->type = ty;
    m3ApiWriteMem32(fd_out, (uint32_t)slot);
    m3ApiReturn(RS_OK);
}

m3ApiRawFunction(r_bind) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(const uint8_t *, addr)
    m3ApiGetArg(int32_t, addrlen)
    CHECK(addr, (uint32_t)addrlen);
    rsw_socket *k = sock_get(CTX, fd);
    if (!k) m3ApiReturn(R_EBADF);
    struct sockaddr_storage ss;
    socklen_t sl;
    int e = blob_to_sockaddr(addr, (uint32_t)addrlen, &ss, &sl);
    if (e) m3ApiReturn(e);
    if (bind(k->host_fd, (struct sockaddr *)&ss, sl) != 0) m3ApiReturn(rs_errno(errno));
    k->bound_port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
    m3ApiReturn(RS_OK);
}

m3ApiRawFunction(r_listen) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArg(int32_t, backlog)
    rsw_socket *k = sock_get(CTX, fd);
    if (!k) m3ApiReturn(R_EBADF);
    rsw_state *st = CTX;
    if (st->o->stop_on_listen_port && k->type == SOCK_STREAM
        && k->bound_port == st->o->stop_on_listen_port) {
        if (st->o->stop_message) stdout_filtered(st, (const uint8_t *)st->o->stop_message,
                                                 strlen(st->o->stop_message));
        st->stopped_on_port = 1;
        st->exit_code = 0;
        m3ApiTrap(m3Err_trapExit);
    }
    if (listen(k->host_fd, backlog > 0 ? backlog : 4) != 0) m3ApiReturn(rs_errno(errno));
    m3ApiReturn(RS_OK);
}

m3ApiRawFunction(r_accept) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(int32_t *, fd_out)
    CHECK(fd_out, 4);
    rsw_state *st = CTX;
    rsw_socket *k = sock_get(st, fd);
    if (!k) m3ApiReturn(R_EBADF);
    int e = wait_fd(st, k->host_fd, POLLIN, 0);
    if (e == R_EINTR) { M3Result t = stop_trap(st); if (t) m3ApiTrap(t); }
    if (e) m3ApiReturn(e);
    int c = accept(k->host_fd, NULL, NULL);
    if (c < 0) m3ApiReturn(rs_errno(errno));
    fcntl(c, F_SETFD, FD_CLOEXEC);
    int one = 1;
#ifdef SO_NOSIGPIPE
    setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int slot = -1;
    for (int i = 3; i < RSW_MAX_SOCKETS; i++) if (!st->socks[i].used) { slot = i; break; }
    if (slot < 0) { close(c); m3ApiReturn(R_ENOBUFS); }
    rsw_socket *n = &st->socks[slot];
    memset(n, 0, sizeof(*n));
    n->used = 1;
    n->host_fd = c;
    n->type = SOCK_STREAM;
    m3ApiWriteMem32(fd_out, (uint32_t)slot);
    m3ApiReturn(RS_OK);
}

static int connect_sock(rsw_state *st, rsw_socket *k, const struct sockaddr *sa, socklen_t sl) {
    int fl = fcntl(k->host_fd, F_GETFL);
    fcntl(k->host_fd, F_SETFL, fl | O_NONBLOCK);
    int r = connect(k->host_fd, sa, sl);
    int e = RS_OK;
    if (r != 0) {
        if (errno == EINPROGRESS) {
            e = wait_fd(st, k->host_fd, POLLOUT, 30000);
            if (!e) {
                int so = 0;
                socklen_t l = sizeof(so);
                getsockopt(k->host_fd, SOL_SOCKET, SO_ERROR, &so, &l);
                e = so ? rs_errno(so) : RS_OK;
            }
        } else {
            e = rs_errno(errno);
        }
    }
    fcntl(k->host_fd, F_SETFL, fl);
    return e;
}

m3ApiRawFunction(r_connect) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(const uint8_t *, addr)
    m3ApiGetArg(int32_t, addrlen)
    CHECK(addr, (uint32_t)addrlen);
    rsw_state *st = CTX;
    rsw_socket *k = sock_get(st, fd);
    if (!k) m3ApiReturn(R_EBADF);
    struct sockaddr_storage ss;
    socklen_t sl;
    int e = blob_to_sockaddr(addr, (uint32_t)addrlen, &ss, &sl);
    if (e) m3ApiReturn(e);
    e = connect_sock(st, k, (struct sockaddr *)&ss, sl);
    if (e == R_EINTR) { M3Result t = stop_trap(st); if (t) m3ApiTrap(t); }
    m3ApiReturn(e);
}

static int connect_host(rsw_state *st, rsw_socket *k, const char *host, uint32_t host_len, uint16_t port) {
    char name[256];
    if (host_len == 0 || host_len >= sizeof(name)) return R_EINVAL;
    memcpy(name, host, host_len);
    name[host_len] = '\0';
    char portstr[8];
    snprintf(portstr, sizeof(portstr), "%u", port);
    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_socktype = k->type;
    if (getaddrinfo(name, portstr, &hints, &res) != 0 || !res) return R_ENOENT;
    int e = R_ENETUNREACH;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        // The socket's family was picked at creation; reopen it to match.
        int domain = ai->ai_family;
        int probe = socket(domain, k->type, 0);
        if (probe < 0) continue;
        int one = 1;
#ifdef SO_NOSIGPIPE
        setsockopt(probe, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        if (k->type == SOCK_STREAM) setsockopt(probe, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        int old = k->host_fd;
        k->host_fd = probe;
        e = connect_sock(st, k, ai->ai_addr, ai->ai_addrlen);
        if (e == RS_OK) { close(old); break; }
        close(probe);
        k->host_fd = old;
        if (e == R_EINTR) break;
    }
    freeaddrinfo(res);
    return e;
}

m3ApiRawFunction(r_connect_host) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(const char *, host)
    m3ApiGetArg(int32_t, host_len)
    m3ApiGetArg(int32_t, port)
    CHECK(host, (uint32_t)host_len);
    rsw_state *st = CTX;
    rsw_socket *k = sock_get(st, fd);
    if (!k) m3ApiReturn(R_EBADF);
    int e = connect_host(st, k, host, (uint32_t)host_len, (uint16_t)port);
    if (e == R_EINTR) { M3Result t = stop_trap(st); if (t) m3ApiTrap(t); }
    m3ApiReturn(e);
}

m3ApiRawFunction(r_send) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(const uint8_t *, buf)
    m3ApiGetArg(int32_t, len)
    m3ApiGetArgMem(uint32_t *, sent_out)
    CHECK(buf, (uint32_t)len); CHECK(sent_out, 4);
    rsw_state *st = CTX;
    rsw_socket *k = sock_get(st, fd);
    if (!k) m3ApiReturn(R_EBADF);
    int e = wait_fd(st, k->host_fd, POLLOUT, 0);
    if (e == R_EINTR) { M3Result t = stop_trap(st); if (t) m3ApiTrap(t); }
    if (e) m3ApiReturn(e);
#ifdef MSG_NOSIGNAL
    ssize_t n = send(k->host_fd, buf, (size_t)len, MSG_NOSIGNAL);
#else
    ssize_t n = send(k->host_fd, buf, (size_t)len, 0);
#endif
    if (n < 0) m3ApiReturn(rs_errno(errno));
    m3ApiWriteMem32(sent_out, (uint32_t)n);
    m3ApiReturn(RS_OK);
}

m3ApiRawFunction(r_recv) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(uint8_t *, buf)
    m3ApiGetArg(int32_t, len)
    m3ApiGetArgMem(uint32_t *, recv_out)
    CHECK(buf, (uint32_t)len); CHECK(recv_out, 4);
    rsw_state *st = CTX;
    rsw_socket *k = sock_get(st, fd);
    if (!k) m3ApiReturn(R_EBADF);
    int e = wait_fd(st, k->host_fd, POLLIN, k->recv_timeout_ms);
    if (e == R_ETIMEDOUT) m3ApiReturn(R_EAGAIN);
    if (e == R_EINTR) { M3Result t = stop_trap(st); if (t) m3ApiTrap(t); }
    if (e) m3ApiReturn(e);
    ssize_t n = recv(k->host_fd, buf, (size_t)len, 0);
    if (n < 0) m3ApiReturn(errno == ECONNRESET ? RS_OK : rs_errno(errno));
    m3ApiWriteMem32(recv_out, (uint32_t)n);
    m3ApiReturn(RS_OK);
}

// --- the mDNS announcement bridge ---
//
// Reads a DNS-SD announcement (PTR → SRV/TXT) out of a packet bound for
// 224.0.0.251:5353 and has the host publish it instead. Returns 1 when the
// packet was taken (published, withdrawn, or nothing to do), 0 when it isn't
// an announcement, and -1 with err set when publishing failed.

static int dns_name(const uint8_t *p, size_t len, size_t *pos, char *out, size_t out_len) {
    size_t i = *pos, o = 0;
    int jumps = 0;
    bool jumped = false;
    for (;;) {
        if (i >= len) return -1;
        uint8_t l = p[i];
        if (l == 0) { i++; break; }
        if ((l & 0xC0) == 0xC0) {
            if (i + 1 >= len || ++jumps > 16) return -1;
            size_t to = (size_t)((l & 0x3F) << 8 | p[i + 1]);
            if (!jumped) *pos = i + 2;
            jumped = true;
            i = to;
            continue;
        }
        if (i + 1 + l > len || o + l + 2 > out_len) return -1;
        if (o) out[o++] = '.';
        memcpy(out + o, p + i + 1, l);
        o += l;
        i += 1 + l;
    }
    out[o] = '\0';
    if (!jumped) *pos = i;
    return 0;
}

static void strip_local(char *name) {
    size_t n = strlen(name);
    if (n > 6 && strcmp(name + n - 6, ".local") == 0) name[n - 6] = '\0';
}

static int mdns_bridge(rsw_state *st, const uint8_t *p, size_t len, char *err, size_t err_len) {
    const rsw_host *h = st->o->host;
    if (len < 12) return 0;
    uint16_t flags = (uint16_t)(p[2] << 8 | p[3]);
    if (!(flags & 0x8000)) return 0; // queries: nothing to publish
    uint16_t qd = (uint16_t)(p[4] << 8 | p[5]);
    uint16_t an = (uint16_t)(p[6] << 8 | p[7]);
    uint16_t ns = (uint16_t)(p[8] << 8 | p[9]);
    uint16_t ar = (uint16_t)(p[10] << 8 | p[11]);
    size_t pos = 12;
    char name[256];
    for (uint16_t i = 0; i < qd; i++) {
        if (dns_name(p, len, &pos, name, sizeof(name)) || pos + 4 > len) return 0;
        pos += 4;
    }
    char service[256] = "", instance_full[256] = "";
    uint16_t port = 0;
    const uint8_t *txt = NULL;
    uint16_t txt_len = 0;
    uint32_t ttl = 0;
    bool have_srv = false;
    for (uint32_t i = 0; i < (uint32_t)an + ns + ar; i++) {
        char owner[256];
        if (dns_name(p, len, &pos, owner, sizeof(owner)) || pos + 10 > len) return 0;
        uint16_t type = (uint16_t)(p[pos] << 8 | p[pos + 1]);
        uint32_t rttl = (uint32_t)p[pos + 4] << 24 | (uint32_t)p[pos + 5] << 16
                      | (uint32_t)p[pos + 6] << 8 | p[pos + 7];
        uint16_t rdlen = (uint16_t)(p[pos + 8] << 8 | p[pos + 9]);
        pos += 10;
        if (pos + rdlen > len) return 0;
        size_t rd = pos;
        if (type == 12 && !service[0]) { // PTR: service → instance
            size_t q = rd;
            if (dns_name(p, len, &q, instance_full, sizeof(instance_full))) return 0;
            snprintf(service, sizeof(service), "%s", owner);
            ttl = rttl;
        } else if (type == 33 && rdlen >= 7) { // SRV
            port = (uint16_t)(p[rd + 4] << 8 | p[rd + 5]);
            if (!instance_full[0]) snprintf(instance_full, sizeof(instance_full), "%s", owner);
            have_srv = true;
            if (!service[0]) ttl = rttl;
        } else if (type == 16) { // TXT
            txt = p + rd;
            txt_len = rdlen;
        }
        pos += rdlen;
    }
    if (!service[0] && have_srv) {
        // No PTR: the service type is the SRV owner minus its first label.
        const char *dot = strchr(instance_full, '.');
        if (dot) snprintf(service, sizeof(service), "%s", dot + 1);
    }
    if (!service[0] || !instance_full[0]) return 0;

    // instance_full = "<instance>.<service>"
    size_t sl = strlen(service), il = strlen(instance_full);
    char instance[256];
    if (il > sl + 1 && strcmp(instance_full + il - sl, service) == 0 && instance_full[il - sl - 1] == '.') {
        memcpy(instance, instance_full, il - sl - 1);
        instance[il - sl - 1] = '\0';
    } else {
        snprintf(instance, sizeof(instance), "%s", instance_full);
    }
    char type[128];
    snprintf(type, sizeof(type), "%s", service);
    strip_local(type);

    // Already published under this name?
    rsw_advert *slot = NULL;
    for (int i = 0; i < RSW_MAX_ADVERTS; i++) {
        rsw_advert *a = &st->adverts[i];
        if (a->handle && strcmp(a->instance, instance) == 0 && strcmp(a->type, type) == 0) { slot = a; break; }
    }
    if (ttl == 0) { // goodbye
        if (slot) {
            if (h && h->withdraw) h->withdraw(h->ctx, slot->handle);
            memset(slot, 0, sizeof(*slot));
        }
        return 1;
    }
    if (slot) return 1; // a repeat of the burst
    if (!have_srv || !h || !h->advertise) {
        put_err(err, err_len, "this app can't publish Bonjour services");
        return -1;
    }
    for (int i = 0; i < RSW_MAX_ADVERTS; i++) if (!st->adverts[i].handle) { slot = &st->adverts[i]; break; }
    if (!slot) { put_err(err, err_len, "too many services published"); return -1; }
    void *handle = h->advertise(h->ctx, instance, type, port, txt, txt_len, err, err_len);
    if (!handle) return -1;
    snprintf(slot->instance, sizeof(slot->instance), "%s", instance);
    snprintf(slot->type, sizeof(slot->type), "%s", type);
    slot->handle = handle;
    return 1;
}

static int sendto_impl(rsw_state *st, rsw_socket *k, const uint8_t *buf, uint32_t len,
                       const struct sockaddr *sa, socklen_t sl, uint32_t *sent) {
    if (sa && sa->sa_family == AF_INET && k->type == SOCK_DGRAM) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)sa;
        if (ntohl(in->sin_addr.s_addr) == 0xE00000FB && ntohs(in->sin_port) == 5353) {
            char err[256] = "";
            int r = mdns_bridge(st, buf, len, err, sizeof(err));
            if (r == 1) { *sent = len; return RS_OK; }
            if (r < 0) {
                char line[400];
                int n = snprintf(line, sizeof(line), "iSHX: Bonjour: %s\n", err);
                write_all_fd(st->o->err_fd, line, (size_t)n);
                return R_EACCES;
            }
            // Not an announcement: try the network (it fails without the
            // multicast entitlement, as it would in any app without it).
        }
    }
    ssize_t n = sendto(k->host_fd, buf, len,
#ifdef MSG_NOSIGNAL
                       MSG_NOSIGNAL,
#else
                       0,
#endif
                       sa, sl);
    if (n < 0) return rs_errno(errno);
    *sent = (uint32_t)n;
    return RS_OK;
}

m3ApiRawFunction(r_sendto) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(const uint8_t *, buf)
    m3ApiGetArg(int32_t, len)
    m3ApiGetArgMem(const uint8_t *, addr)
    m3ApiGetArg(int32_t, addrlen)
    m3ApiGetArgMem(uint32_t *, sent_out)
    CHECK(buf, (uint32_t)len); CHECK(addr, (uint32_t)addrlen); CHECK(sent_out, 4);
    rsw_socket *k = sock_get(CTX, fd);
    if (!k) m3ApiReturn(R_EBADF);
    struct sockaddr_storage ss;
    socklen_t sl;
    int e = blob_to_sockaddr(addr, (uint32_t)addrlen, &ss, &sl);
    if (e) m3ApiReturn(e);
    uint32_t sent = 0;
    e = sendto_impl(CTX, k, buf, (uint32_t)len, (struct sockaddr *)&ss, sl, &sent);
    if (!e) m3ApiWriteMem32(sent_out, sent);
    m3ApiReturn(e);
}

m3ApiRawFunction(r_sendto_host) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(const uint8_t *, buf)
    m3ApiGetArg(int32_t, len)
    m3ApiGetArgMem(const char *, host)
    m3ApiGetArg(int32_t, host_len)
    m3ApiGetArg(int32_t, port)
    m3ApiGetArgMem(uint32_t *, sent_out)
    CHECK(buf, (uint32_t)len); CHECK(host, (uint32_t)host_len); CHECK(sent_out, 4);
    rsw_socket *k = sock_get(CTX, fd);
    if (!k) m3ApiReturn(R_EBADF);
    char name[256], portstr[8];
    if (host_len <= 0 || host_len >= (int32_t)sizeof(name)) m3ApiReturn(R_EINVAL);
    memcpy(name, host, (size_t)host_len);
    name[host_len] = '\0';
    snprintf(portstr, sizeof(portstr), "%d", port & 0xFFFF);
    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_family = AF_INET;
    if (getaddrinfo(name, portstr, &hints, &res) != 0 || !res) m3ApiReturn(R_ENOENT);
    uint32_t sent = 0;
    int e = sendto_impl(CTX, k, buf, (uint32_t)len, res->ai_addr, res->ai_addrlen, &sent);
    freeaddrinfo(res);
    if (!e) m3ApiWriteMem32(sent_out, sent);
    m3ApiReturn(e);
}

m3ApiRawFunction(r_recvfrom) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(uint8_t *, buf)
    m3ApiGetArg(int32_t, len)
    m3ApiGetArgMem(uint8_t *, addr_out)
    m3ApiGetArgMem(uint32_t *, addrlen_io)
    m3ApiGetArgMem(uint32_t *, recv_out)
    CHECK(buf, (uint32_t)len); CHECK(addrlen_io, 4); CHECK(recv_out, 4);
    uint32_t room = m3ApiReadMem32(addrlen_io);
    CHECK(addr_out, room);
    rsw_state *st = CTX;
    rsw_socket *k = sock_get(st, fd);
    if (!k) m3ApiReturn(R_EBADF);
    int e = wait_fd(st, k->host_fd, POLLIN, k->recv_timeout_ms);
    if (e == R_ETIMEDOUT) m3ApiReturn(R_EAGAIN);
    if (e == R_EINTR) { M3Result t = stop_trap(st); if (t) m3ApiTrap(t); }
    if (e) m3ApiReturn(e);
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    ssize_t n = recvfrom(k->host_fd, buf, (size_t)len, 0, (struct sockaddr *)&ss, &sl);
    if (n < 0) m3ApiReturn(rs_errno(errno));
    uint32_t alen = sockaddr_to_blob((struct sockaddr *)&ss, addr_out, room);
    m3ApiWriteMem32(addrlen_io, alen);
    m3ApiWriteMem32(recv_out, (uint32_t)n);
    m3ApiReturn(RS_OK);
}

m3ApiRawFunction(r_shutdown) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArg(int32_t, how)
    rsw_socket *k = sock_get(CTX, fd);
    if (!k) m3ApiReturn(R_EBADF);
    int h = how == 0 ? SHUT_RD : how == 1 ? SHUT_WR : SHUT_RDWR;
    if (shutdown(k->host_fd, h) != 0 && errno != ENOTCONN) m3ApiReturn(rs_errno(errno));
    m3ApiReturn(RS_OK);
}

m3ApiRawFunction(r_close) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    rsw_socket *k = sock_get(CTX, fd);
    if (!k) m3ApiReturn(R_EBADF);
    close(k->host_fd);
    memset(k, 0, sizeof(*k));
    m3ApiReturn(RS_OK);
}

static int32_t name_call(rsw_state *st, int32_t fd, uint8_t *out, uint32_t *len_io, void *_mem, bool peer) {
    rsw_socket *k = sock_get(st, fd);
    if (!k) return R_EBADF;
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    int r = peer ? getpeername(k->host_fd, (struct sockaddr *)&ss, &sl)
                 : getsockname(k->host_fd, (struct sockaddr *)&ss, &sl);
    if (r != 0) return rs_errno(errno);
    uint32_t room = m3ApiReadMem32(len_io);
    size_t mem = m3_GetMemorySizeAt(_mem);
    if ((size_t)(out - (uint8_t *)_mem) + room > mem) return R_EINVAL;
    m3ApiWriteMem32(len_io, sockaddr_to_blob((struct sockaddr *)&ss, out, room));
    return RS_OK;
}

m3ApiRawFunction(r_getsockname) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(uint8_t *, out)
    m3ApiGetArgMem(uint32_t *, len_io)
    CHECK(len_io, 4);
    m3ApiReturn(name_call(CTX, fd, out, len_io, _mem, false));
}

m3ApiRawFunction(r_getpeername) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(uint8_t *, out)
    m3ApiGetArgMem(uint32_t *, len_io)
    CHECK(len_io, 4);
    m3ApiReturn(name_call(CTX, fd, out, len_io, _mem, true));
}

m3ApiRawFunction(r_set_recv_timeout) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArg(int32_t, ms)
    rsw_socket *k = sock_get(CTX, fd);
    if (!k) m3ApiReturn(R_EBADF);
    if (ms < 0) m3ApiReturn(R_EINVAL);
    k->recv_timeout_ms = ms;
    m3ApiReturn(RS_OK);
}

static int32_t resolve(const char *host, int32_t host_len, int family, uint8_t *out,
                       int32_t out_max, uint32_t *count_out, void *_mem) {
    char name[256];
    if (host_len <= 0 || host_len >= (int32_t)sizeof(name)) return R_EINVAL;
    memcpy(name, host, (size_t)host_len);
    name[host_len] = '\0';
    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_family = family;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(name, NULL, &hints, &res) != 0 || !res) return R_ENOENT;
    uint32_t count = 0;
    size_t step = family == AF_INET ? 4 : 16;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if ((count + 1) * step > (size_t)out_max) break;
        if (family == AF_INET)
            memcpy(out + count * step, &((struct sockaddr_in *)ai->ai_addr)->sin_addr, 4);
        else
            memcpy(out + count * step, &((struct sockaddr_in6 *)ai->ai_addr)->sin6_addr, 16);
        count++;
    }
    freeaddrinfo(res);
    (void)_mem;
    m3ApiWriteMem32(count_out, count);
    return count ? RS_OK : (out_max < (int32_t)step ? R_ENOBUFS : R_ENOENT);
}

m3ApiRawFunction(r_resolve_v4) {
    m3ApiReturnType(int32_t)
    m3ApiGetArgMem(const char *, host)
    m3ApiGetArg(int32_t, host_len)
    m3ApiGetArgMem(uint8_t *, out)
    m3ApiGetArg(int32_t, out_max)
    m3ApiGetArgMem(uint32_t *, count_out)
    CHECK(host, (uint32_t)host_len); CHECK(out, (uint32_t)out_max); CHECK(count_out, 4);
    m3ApiReturn(resolve(host, host_len, AF_INET, out, out_max, count_out, _mem));
}

m3ApiRawFunction(r_resolve_v6) {
    m3ApiReturnType(int32_t)
    m3ApiGetArgMem(const char *, host)
    m3ApiGetArg(int32_t, host_len)
    m3ApiGetArgMem(uint8_t *, out)
    m3ApiGetArg(int32_t, out_max)
    m3ApiGetArgMem(uint32_t *, count_out)
    CHECK(host, (uint32_t)host_len); CHECK(out, (uint32_t)out_max); CHECK(count_out, 4);
    m3ApiReturn(resolve(host, host_len, AF_INET6, out, out_max, count_out, _mem));
}

// TLS: the host opens the TLS connection (system trust store, SNI) and hands
// back a local socket carrying the plaintext; the program's fd then sends and
// receives on that, so send/recv/close need nothing new.
m3ApiRawFunction(r_tls_connect_host) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, fd)
    m3ApiGetArgMem(const char *, host)
    m3ApiGetArg(int32_t, host_len)
    m3ApiGetArg(int32_t, port)
    CHECK(host, (uint32_t)host_len);
    rsw_state *st = CTX;
    rsw_socket *k = sock_get(st, fd);
    if (!k) m3ApiReturn(R_EBADF);
    if (k->type != SOCK_STREAM) m3ApiReturn(R_EINVAL);
    const rsw_host *h = st->o->host;
    if (!h || !h->tls_connect) m3ApiReturn(R_ENOSYS);
    char name[256];
    if (host_len <= 0 || host_len >= (int32_t)sizeof(name)) m3ApiReturn(R_EINVAL);
    memcpy(name, host, (size_t)host_len);
    name[host_len] = '\0';
    int code = R_EIO;
    int nfd = h->tls_connect(h->ctx, name, (uint16_t)port, &code);
    if (rsw_aborted(st)) { if (nfd >= 0) close(nfd); m3ApiTrap(rsw_err_stopped); }
    if (nfd < 0) m3ApiReturn(code ? code : R_EIO);
    close(k->host_fd);
    k->host_fd = nfd;
    m3ApiReturn(RS_OK);
}

m3ApiRawFunction(r_bonjour_lookup) {
    m3ApiReturnType(int32_t)
    m3ApiGetArgMem(const char *, type)
    m3ApiGetArg(int32_t, type_len)
    m3ApiGetArg(uint32_t, timeout_ms)
    m3ApiGetArgMem(char *, out)
    m3ApiGetArg(int32_t, out_max)
    m3ApiGetArgMem(uint32_t *, out_len)
    CHECK(type, (uint32_t)type_len); CHECK(out, (uint32_t)out_max); CHECK(out_len, 4);
    const rsw_host *h = CTX->o->host;
    if (!h || !h->bonjour_lookup) m3ApiReturn(R_ENOSYS);
    char t[128];
    if (type_len <= 0 || type_len >= (int32_t)sizeof(t)) m3ApiReturn(R_EINVAL);
    memcpy(t, type, (size_t)type_len);
    t[type_len] = '\0';
    if (timeout_ms > 60000) timeout_ms = 60000;
    size_t len = 0;
    int e = h->bonjour_lookup(h->ctx, t, timeout_ms, out, (size_t)out_max, &len);
    m3ApiWriteMem32(out_len, (uint32_t)len);
    m3ApiReturn(e);
}

// Binding to an interface by name is a Network.framework extra rootshell
// has and this runtime doesn't.
m3ApiRawFunction(r_nosys) {
    m3ApiReturnType(int32_t)
    m3ApiReturn(R_ENOSYS);
}

// ============================================================================
// 5. rootshell_terminal_*
// ============================================================================

m3ApiRawFunction(t_is_tty) {
    m3ApiReturnType(int32_t)
    rsw_state *st = CTX;
    m3ApiReturn(st->o->in_fd >= 0 && isatty(st->o->in_fd) ? 1 : 0);
}

// The terminal belongs to the shell, which keeps its own line discipline:
// accepted, and nothing changes.
m3ApiRawFunction(t_set_raw) {
    m3ApiReturnType(int32_t)
    m3ApiGetArg(int32_t, raw)
    (void)raw;
    m3ApiReturn(0);
}

// ============================================================================
// 6. stdout filter: OSC 777 (notify) and OSC 52 (clipboard)
// ============================================================================

static int b64v(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static void osc_dispatch(rsw_state *st, char *s, size_t n) {
    const rsw_host *h = st->o->host;
    s[n] = '\0';
    if (strncmp(s, "777;notify;", 11) == 0) {
        char *title = s + 11;
        char *body = strchr(title, ';');
        if (body) *body++ = '\0';
        if (h && h->notify) h->notify(h->ctx, title, body ? body : "");
        return;
    }
    if (strncmp(s, "1337;OpenURL=", 13) == 0) {
        // iTerm2's form: OpenURL=:<base64 URL> (the part before ':' is options).
        char *data = strchr(s + 13, ':');
        data = data ? data + 1 : s + 13;
        size_t len = strlen(data);
        char *url = malloc(len * 3 / 4 + 4);
        if (!url) return;
        size_t o = 0;
        int acc = 0, bits = 0;
        for (size_t i = 0; i < len; i++) {
            int v = b64v(data[i]);
            if (v < 0) continue;
            acc = (acc << 6) | v;
            bits += 6;
            if (bits >= 8) { bits -= 8; url[o++] = (char)((acc >> bits) & 0xFF); }
        }
        url[o] = '\0';
        // As rootshell: http(s) only, nothing else is opened.
        if (h && h->open_url && (strncmp(url, "https://", 8) == 0 || strncmp(url, "http://", 7) == 0)
            && !memchr(url, '\0', o))
            h->open_url(h->ctx, url);
        free(url);
        return;
    }
    if (strncmp(s, "52;", 3) == 0) {
        char *data = strchr(s + 3, ';');
        if (!data || !h || !h->copy) return;
        data++;
        size_t len = strlen(data);
        char *out = malloc(len * 3 / 4 + 4);
        if (!out) return;
        size_t o = 0;
        int acc = 0, bits = 0;
        for (size_t i = 0; i < len; i++) {
            int v = b64v(data[i]);
            if (v < 0) continue;
            acc = (acc << 6) | v;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out[o++] = (char)((acc >> bits) & 0xFF);
            }
        }
        h->copy(h->ctx, out, o);
        free(out);
    }
}

static void stdout_filtered(rsw_state *st, const uint8_t *p, size_t n) {
    int out = st->o->out_fd;
    size_t run = 0; // first byte of plain text not yet written
    for (size_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        if (st->osc_state == 0) {
            if (c == 0x1b) {
                write_all_fd(out, p + run, i - run);
                st->osc_state = 1;
                run = i + 1;
            }
        } else if (st->osc_state == 1) {
            if (c == ']') {
                st->osc_state = 2;
                st->osc_len = 0;
                run = i + 1;
            } else {
                // Some other escape: the ESC and what follows are plain text.
                write_all_fd(out, "\x1b", 1);
                st->osc_state = 0;
                run = i;
                if (c == 0x1b) { st->osc_state = 1; run = i + 1; }
            }
        } else {
            run = i + 1;
            bool end = c == 0x07 || (st->osc_state == 3 && c == '\\');
            if (end) {
                bool ours = (st->osc_len >= 11 && strncmp(st->osc_buf, "777;notify;", 11) == 0)
                         || (st->osc_len >= 13 && strncmp(st->osc_buf, "1337;OpenURL=", 13) == 0)
                         || (st->osc_len >= 3 && strncmp(st->osc_buf, "52;", 3) == 0);
                if (ours) {
                    osc_dispatch(st, st->osc_buf, st->osc_len);
                } else {
                    // Every other OSC (titles, hyperlinks) goes to the terminal.
                    write_all_fd(out, "\x1b]", 2);
                    write_all_fd(out, st->osc_buf, st->osc_len);
                    if (c == 0x07) write_all_fd(out, "\x07", 1);
                    else write_all_fd(out, "\x1b\\", 2);
                }
                st->osc_state = 0;
                continue;
            }
            if (st->osc_state == 3) {
                // ESC not followed by '\' inside an OSC: keep it.
                if (st->osc_len < sizeof(st->osc_buf) - 1) st->osc_buf[st->osc_len++] = 0x1b;
                st->osc_state = 2;
            }
            if (c == 0x1b) { st->osc_state = 3; continue; }
            if (st->osc_len < sizeof(st->osc_buf) - 1) st->osc_buf[st->osc_len++] = (char)c;
        }
    }
    if (st->osc_state == 0 && run < n) write_all_fd(out, p + run, n - run);
}

// ============================================================================
// 7. Loading and running
// ============================================================================

int rsw_is_wasm(const uint8_t *d, size_t n) {
    return n >= 8 && d[0] == 0 && d[1] == 'a' && d[2] == 's' && d[3] == 'm';
}

typedef struct {
    const char *name;
    const char *sig;
    M3RawCall fn;
} rsw_import;

static const rsw_import wasi_imports[] = {
    { "args_get", "i(**)", &w_args_get },
    { "args_sizes_get", "i(**)", &w_args_sizes_get },
    { "environ_get", "i(**)", &w_environ_get },
    { "environ_sizes_get", "i(**)", &w_environ_sizes_get },
    { "clock_res_get", "i(i*)", &w_clock_res_get },
    { "clock_time_get", "i(iI*)", &w_clock_time_get },
    { "random_get", "i(*i)", &w_random_get },
    { "sched_yield", "i()", &w_sched_yield },
    { "proc_exit", "v(i)", &w_proc_exit },
    { "proc_raise", "i(i)", &w_proc_raise },
    { "fd_write", "i(i*i*)", &w_fd_write },
    { "fd_read", "i(i*i*)", &w_fd_read },
    { "fd_pread", "i(i*iI*)", &w_fd_pread },
    { "fd_pwrite", "i(i*iI*)", &w_fd_pwrite },
    { "fd_close", "i(i)", &w_fd_close },
    { "fd_seek", "i(iIi*)", &w_fd_seek },
    { "fd_tell", "i(i*)", &w_fd_tell },
    { "fd_sync", "i(i)", &w_fd_sync },
    { "fd_datasync", "i(i)", &w_fd_sync },
    { "fd_advise", "i(iIIi)", &w_fd_noop_advise },
    { "fd_allocate", "i(iII)", &w_fd_allocate },
    { "fd_fdstat_get", "i(i*)", &w_fd_fdstat_get },
    { "fd_fdstat_set_flags", "i(ii)", &w_fd_fdstat_set_flags },
    { "fd_filestat_get", "i(i*)", &w_fd_filestat_get },
    { "fd_filestat_set_size", "i(iI)", &w_fd_filestat_set_size },
    { "fd_filestat_set_times", "i(iIIi)", &w_fd_filestat_set_times },
    { "fd_prestat_get", "i(i*)", &w_fd_prestat_get },
    { "fd_prestat_dir_name", "i(i*i)", &w_fd_prestat_dir_name },
    { "fd_readdir", "i(i*iI*)", &w_fd_readdir },
    { "path_open", "i(ii*iiIIi*)", &w_path_open },
    { "path_filestat_get", "i(ii*i*)", &w_path_filestat_get },
    { "path_filestat_set_times", "i(ii*iIIi)", &w_path_filestat_set_times },
    { "path_create_directory", "i(i*i)", &w_path_create_directory },
    { "path_remove_directory", "i(i*i)", &w_path_remove_directory },
    { "path_unlink_file", "i(i*i)", &w_path_unlink_file },
    { "path_rename", "i(i*ii*i)", &w_path_rename },
    { "path_readlink", "i(i*i*i*)", &w_path_readlink },
    { "path_symlink", "i(*ii*i)", &w_path_symlink },
    { "path_link", "i(ii*ii*i)", &w_path_link },
    { "poll_oneoff", "i(**i*)", &w_poll_oneoff },
    { "sock_accept", "i(ii*)", &w_sock_nosys },
    { "sock_recv", "i(i*ii**)", &w_sock_nosys },
    { "sock_send", "i(i*ii*)", &w_sock_nosys },
    { "sock_shutdown", "i(ii)", &w_sock_nosys },
};

static const rsw_import socket_imports[] = {
    { "rootshell_socket_socket", "i(ii*)", &r_socket },
    { "rootshell_socket_bind", "i(i*i)", &r_bind },
    { "rootshell_socket_listen", "i(ii)", &r_listen },
    { "rootshell_socket_accept", "i(i*)", &r_accept },
    { "rootshell_socket_connect", "i(i*i)", &r_connect },
    { "rootshell_socket_send", "i(i*i*)", &r_send },
    { "rootshell_socket_recv", "i(i*i*)", &r_recv },
    { "rootshell_socket_shutdown", "i(ii)", &r_shutdown },
    { "rootshell_socket_close", "i(i)", &r_close },
    { "rootshell_socket_getsockname", "i(i**)", &r_getsockname },
    { "rootshell_socket_getpeername", "i(i**)", &r_getpeername },
    { "rootshell_socket_sendto", "i(i*i*i*)", &r_sendto },
    { "rootshell_socket_recvfrom", "i(i*i***)", &r_recvfrom },
    { "rootshell_socket_set_recv_timeout", "i(ii)", &r_set_recv_timeout },
    { "rootshell_socket_connect_host", "i(i*ii)", &r_connect_host },
    { "rootshell_socket_sendto_host", "i(i*i*ii*)", &r_sendto_host },
    { "rootshell_socket_resolve_v4", "i(*i*i*)", &r_resolve_v4 },
    { "rootshell_socket_resolve_v6", "i(*i*i*)", &r_resolve_v6 },
    { "rootshell_socket_tls_connect_host", "i(i*ii)", &r_tls_connect_host },
    { "rootshell_socket_bind_host", "i(i*ii)", &r_nosys },
    { "rootshell_socket_bonjour_lookup", "i(*ii*i*)", &r_bonjour_lookup },
};

static const rsw_import terminal_imports[] = {
    { "rootshell_terminal_is_tty", "i()", &t_is_tty },
    { "rootshell_terminal_set_raw", "i(i)", &t_set_raw },
};

static M3Result link_table(IM3Module m, const char *module, const rsw_import *t, size_t n, rsw_state *st) {
    for (size_t i = 0; i < n; i++) {
        M3Result r = m3_LinkRawFunctionEx(m, module, t[i].name, t[i].sig, t[i].fn, st);
        if (r && r != m3Err_functionLookupFailed) return r;
    }
    return m3Err_none;
}

typedef struct {
    rsw_state *st;
    char *err;
    size_t err_len;
    int result;
} rsw_job;

static void *rsw_thread(void *arg) {
    rsw_job *job = arg;
    rsw_state *st = job->st;
    const rsw_options *o = st->o;
    job->result = -1;

    IM3Environment env = m3_NewEnvironment();
    if (!env) { put_err(job->err, job->err_len, "out of memory"); return NULL; }
    IM3Runtime rt = m3_NewRuntime(env, 1024 * 1024, st);
    if (!rt) { m3_FreeEnvironment(env); put_err(job->err, job->err_len, "out of memory"); return NULL; }

    IM3Module module = NULL;
    M3Result r = m3_ParseModule(env, &module, o->wasm, (uint32_t)o->wasm_len);
    if (r) { put_err(job->err, job->err_len, "not a WASM program this runtime can read (%s)", r); goto done_rt; }
    r = m3_LoadModule(rt, module);
    if (r) { put_err(job->err, job->err_len, "couldn't load the program (%s)", r); goto done_rt; }

    if ((r = link_table(module, "wasi_snapshot_preview1", wasi_imports,
                        sizeof(wasi_imports) / sizeof(wasi_imports[0]), st))
        || (r = link_table(module, "wasi_unstable", wasi_imports,
                           sizeof(wasi_imports) / sizeof(wasi_imports[0]), st))
        || (r = link_table(module, "rootshell_socket", socket_imports,
                           sizeof(socket_imports) / sizeof(socket_imports[0]), st))
        || (r = link_table(module, "rootshell_terminal", terminal_imports,
                           sizeof(terminal_imports) / sizeof(terminal_imports[0]), st))
        // Rust's default import module is "env"; rootshell accepts it too.
        || (r = link_table(module, "env", socket_imports,
                           sizeof(socket_imports) / sizeof(socket_imports[0]), st))
        || (r = link_table(module, "env", terminal_imports,
                           sizeof(terminal_imports) / sizeof(terminal_imports[0]), st))) {
        put_err(job->err, job->err_len, "couldn't link the program (%s)", r);
        goto done_rt;
    }
    uint32_t mem_index = 0;
    if (m3_FindExportedMemory(module, "memory", &mem_index) == m3Err_none) {
        m3_BindImportMemory(module, "*", mem_index);
    }

    IM3Function start = NULL;
    r = m3_FindFunction(&start, rt, "_start");
    if (r) { put_err(job->err, job->err_len, "the program has no _start (%s)", r); goto done_rt; }

    r = m3_CallV(start);
    if (r == m3Err_none || r == m3Err_trapExit) {
        job->result = r == m3Err_none ? 0 : st->exit_code;
    } else if (r == rsw_err_stopped) {
        job->result = 130;
    } else {
        M3ErrorInfo info;
        m3_GetErrorInfo(rt, &info);
        put_err(job->err, job->err_len, "the program stopped on an error: %s%s%s", r,
                info.message ? " " : "", info.message ? info.message : "");
        job->result = -1;
    }

done_rt:
    for (int i = 0; i < RSW_MAX_ADVERTS; i++) {
        if (st->adverts[i].handle && o->host && o->host->withdraw)
            o->host->withdraw(o->host->ctx, st->adverts[i].handle);
        st->adverts[i].handle = NULL;
    }
    m3_FreeRuntime(rt);
    m3_FreeEnvironment(env);
    return NULL;
}

int rsw_run(const rsw_options *o, char *err, size_t err_len) {
    if (err && err_len) err[0] = '\0';
    if (!o || !o->wasm || !rsw_is_wasm(o->wasm, o->wasm_len)) {
        put_err(err, err_len, "not a WASM program");
        return -1;
    }
    rsw_state *st = calloc(1, sizeof(*st));
    if (!st) { put_err(err, err_len, "out of memory"); return -1; }
    st->o = o;
    for (int i = 0; i < RSW_MAX_FDS; i++) st->fds[i].host_fd = -1;
    st->fds[0].kind = FD_STDIN;
    st->fds[1].kind = FD_STDOUT;
    st->fds[2].kind = FD_STDERR;
    // fd 3: the sandbox root, as "/" (rootshell's virtual-absolute root).
    st->fds[3].kind = FD_DIR;
    st->fds[3].host_fd = -1; // operations go through root_dirfd
    st->fds[3].rel = strdup("");
    st->fds[3].preopen_name = strdup("/");

    rsw_job job = { st, err, err_len, -1 };
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    // The interpreter and the program's own recursion want room: run on a
    // thread of our own rather than on the caller's (an iSH guest thread).
    pthread_attr_setstacksize(&attr, 16 * 1024 * 1024);
    pthread_t th;
    if (pthread_create(&th, &attr, rsw_thread, &job) != 0) {
        pthread_attr_destroy(&attr);
        rsw_thread(&job);
    } else {
        pthread_attr_destroy(&attr);
        pthread_join(th, NULL);
    }

    // Flush a half-read escape sequence back as text.
    if (st->osc_state == 1) write_all_fd(o->out_fd, "\x1b", 1);

    for (int i = 4; i < RSW_MAX_FDS; i++)
        if (st->fds[i].kind == FD_DIR || st->fds[i].kind == FD_FILE) fd_release(&st->fds[i]);
    free(st->fds[3].rel);
    free(st->fds[3].preopen_name);
    for (int i = 3; i < RSW_MAX_SOCKETS; i++)
        if (st->socks[i].used) close(st->socks[i].host_fd);
    int result = job.result;
    free(st);
    return result;
}
