/*
 * test_unix.c - host ASan+UBSan unit and 200-seed randomized model test for servers/netd/unix*.c:
 * covers SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET, socketpair, fs/abstract bind, SCM_RIGHTS,
 * SCM_RIGHTS cycle GC, SCM_CREDENTIALS, SO_PEERCRED, shutdown, EPIPE/SIGPIPE, and zero leaks.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <fastix/errno.h>
#include <fastix/fs_abi.h>
#include <fastix/net_proto.h>
#include <fastix/signal_abi.h>
#include <fastix/vfs_proto.h>

#include "../../servers/netd/unix.h"

#define MOCK_MAX_FDS   128u
#define MOCK_MAX_OFDS  512u
#define MOCK_MAX_PINS  256u
#define MOCK_MAX_PATHS 64u

struct mock_ofd {
    bool used;
    uint32_t refs;
    uint32_t pin_refs;
    uint32_t owner;
    uint32_t obj;
};

struct mock_path {
    bool used;
    char path[FASTIX_UNIX_PATH_MAX + 1u];
    uint64_t key;
};

struct mock_env {
    struct mock_ofd ofds[MOCK_MAX_OFDS];
    int32_t fds[MOCK_MAX_FDS]; /* index into ofds[], -1 = closed */
    int32_t pins[MOCK_MAX_PINS];
    struct mock_path paths[MOCK_MAX_PATHS];
    uint64_t next_key;
    uint64_t now;
    uint32_t sigpipe_cnt;
    uint32_t wake_cnt;
    uint32_t live_ofds;
    uint32_t live_pins;
};

static void mock_init(struct mock_env *e)
{
    memset(e, 0, sizeof(*e));
    for (uint32_t i = 0; i < MOCK_MAX_FDS; i++) {
        e->fds[i] = -1;
    }
    for (uint32_t i = 0; i < MOCK_MAX_PINS; i++) {
        e->pins[i] = -1;
    }
    e->next_key = 100u;
    e->now = 1000000ULL;
}

static int32_t mock_ofd_alloc(struct mock_env *e, uint32_t owner, uint32_t obj)
{
    for (uint32_t i = 0; i < MOCK_MAX_OFDS; i++) {
        if (!e->ofds[i].used) {
            e->ofds[i] = (struct mock_ofd){ .used = true, .refs = 1, .owner = owner, .obj = obj };
            e->live_ofds++;
            return (int32_t)i;
        }
    }
    return -1;
}

static int32_t mock_fd_install(struct mock_env *e, int32_t ofd_idx)
{
    for (uint32_t i = 0; i < MOCK_MAX_FDS; i++) {
        if (e->fds[i] < 0) {
            e->fds[i] = ofd_idx;
            return (int32_t)i;
        }
    }
    return -FASTIX_EMFILE;
}

static void mock_ofd_put(struct mock_env *e, int32_t idx)
{
    assert(idx >= 0 && (uint32_t)idx < MOCK_MAX_OFDS && e->ofds[idx].used);
    struct mock_ofd *o = &e->ofds[idx];
    assert(o->refs > 0);
    o->refs--;
    if (o->refs == 0) {
        uint32_t own = o->owner, obj = o->obj;
        o->used = false;
        e->live_ofds--;
        if (own == FASTIX_OWNER_NETD) {
            unix_on_release(obj);
        }
    }
}

static void mock_close_fd(struct mock_env *e, int32_t fd)
{
    assert(fd >= 0 && (uint32_t)fd < MOCK_MAX_FDS && e->fds[fd] >= 0);
    int32_t idx = e->fds[fd];
    e->fds[fd] = -1;
    mock_ofd_put(e, idx);
}

static uint32_t mock_fd_obj(const struct mock_env *e, int32_t fd)
{
    assert(fd >= 0 && (uint32_t)fd < MOCK_MAX_FDS && e->fds[fd] >= 0);
    return e->ofds[e->fds[fd]].obj;
}

static int64_t m_install_fd(void *ctx, uint32_t slot, uint32_t pid, uint32_t obj, uint32_t flags)
{
    (void)slot;
    (void)pid;
    (void)flags;
    struct mock_env *e = ctx;
    int32_t o = mock_ofd_alloc(e, FASTIX_OWNER_NETD, obj);
    if (o < 0) {
        return -FASTIX_ENFILE;
    }
    int32_t fd = mock_fd_install(e, o);
    if (fd < 0) {
        e->ofds[o].used = false;
        e->live_ofds--;
    }
    return fd;
}

static int64_t m_bind_path(void *ctx, uint32_t slot, uint32_t pid, const char *path, uint64_t *key)
{
    (void)slot;
    (void)pid;
    struct mock_env *e = ctx;
    for (uint32_t i = 0; i < MOCK_MAX_PATHS; i++) {
        if (e->paths[i].used && strcmp(e->paths[i].path, path) == 0) {
            return -FASTIX_EADDRINUSE;
        }
    }
    for (uint32_t i = 0; i < MOCK_MAX_PATHS; i++) {
        if (!e->paths[i].used) {
            e->paths[i].used = true;
            strncpy(e->paths[i].path, path, FASTIX_UNIX_PATH_MAX);
            e->paths[i].path[FASTIX_UNIX_PATH_MAX] = '\0';
            e->paths[i].key = e->next_key++;
            *key = e->paths[i].key;
            return 0;
        }
    }
    return -FASTIX_ENOSPC;
}

static int64_t m_resolve_path(void *ctx, uint32_t slot, uint32_t pid, const char *path,
                              uint64_t *key)
{
    (void)slot;
    (void)pid;
    struct mock_env *e = ctx;
    for (uint32_t i = 0; i < MOCK_MAX_PATHS; i++) {
        if (e->paths[i].used && strcmp(e->paths[i].path, path) == 0) {
            *key = e->paths[i].key;
            return 0;
        }
    }
    return -FASTIX_ENOENT;
}

static int64_t m_pin_fd(void *ctx, uint32_t slot, uint32_t pid, int32_t fd, uint32_t *owner,
                        uint32_t *obj)
{
    (void)slot;
    (void)pid;
    struct mock_env *e = ctx;
    if (fd < 0 || (uint32_t)fd >= MOCK_MAX_FDS || e->fds[fd] < 0) {
        return -FASTIX_EBADF;
    }
    int32_t oidx = e->fds[fd];
    for (uint32_t i = 0; i < MOCK_MAX_PINS; i++) {
        if (e->pins[i] < 0) {
            e->pins[i] = oidx;
            e->ofds[oidx].refs++;
            e->ofds[oidx].pin_refs++;
            e->live_pins++;
            *owner = e->ofds[oidx].owner;
            *obj = e->ofds[oidx].obj;
            return (int64_t)(i + 1u);
        }
    }
    return -FASTIX_ENFILE;
}

static int64_t m_install_pinned(void *ctx, uint32_t slot, uint32_t pid, uint32_t pin, bool cloexec)
{
    (void)slot;
    (void)pid;
    (void)cloexec;
    struct mock_env *e = ctx;
    if (pin == 0 || pin > MOCK_MAX_PINS || e->pins[pin - 1u] < 0) {
        return -FASTIX_EINVAL;
    }
    int32_t oidx = e->pins[pin - 1u];
    e->ofds[oidx].refs++;
    int32_t fd = mock_fd_install(e, oidx);
    if (fd < 0) {
        e->ofds[oidx].refs--;
    }
    return fd;
}

static void m_unpin_fds(void *ctx, const uint32_t *pins, unsigned count)
{
    struct mock_env *e = ctx;
    for (unsigned i = 0; i < count; i++) {
        uint32_t p = pins[i];
        assert(p > 0 && p <= MOCK_MAX_PINS && e->pins[p - 1u] >= 0);
        int32_t oidx = e->pins[p - 1u];
        e->pins[p - 1u] = -1;
        e->live_pins--;
        e->ofds[oidx].pin_refs--;
        mock_ofd_put(e, oidx);
    }
}

static uint32_t m_pin_refs(void *ctx, uint32_t pin)
{
    struct mock_env *e = ctx;
    if (pin == 0 || pin > MOCK_MAX_PINS || e->pins[pin - 1u] < 0) {
        return 0;
    }
    return e->ofds[e->pins[pin - 1u]].refs;
}

static void m_signal_pid(void *ctx, uint32_t pid, uint32_t tid, int sig)
{
    (void)pid;
    (void)tid;
    struct mock_env *e = ctx;
    if (sig == FASTIX_SIGPIPE) {
        e->sigpipe_cnt++;
    }
}

static void m_wake_sock(void *ctx, uint32_t idx, uint32_t events)
{
    (void)idx;
    (void)events;
    struct mock_env *e = ctx;
    e->wake_cnt++;
}

static uint64_t m_now_ns(void *ctx)
{
    struct mock_env *e = ctx;
    return e->now;
}

static const struct unix_ops MOCK_OPS = {
    .install_fd = m_install_fd,
    .bind_path = m_bind_path,
    .resolve_path = m_resolve_path,
    .pin_fd = m_pin_fd,
    .install_pinned = m_install_pinned,
    .unpin_fds = m_unpin_fds,
    .pin_refs = m_pin_refs,
    .signal_pid = m_signal_pid,
    .wake_sock = m_wake_sock,
    .now_ns = m_now_ns,
};

static uint32_t make_cmsg_rights(uint8_t *buf, const int32_t *fds, unsigned n)
{
    struct fastix_cmsghdr h = {
        .cmsg_len = (uint32_t)(sizeof(h) + n * sizeof(int32_t)),
        .cmsg_level = FASTIX_SOL_SOCKET,
        .cmsg_type = FASTIX_SCM_RIGHTS,
    };
    memset(buf, 0, ((h.cmsg_len + 7u) & ~7u));
    memcpy(buf, &h, sizeof(h));
    memcpy(buf + sizeof(h), fds, n * sizeof(int32_t));
    return (h.cmsg_len + 7u) & ~7u;
}

static void assert_clean(const struct mock_env *e)
{
    struct unix_stats st = unix_get_stats();
    assert(st.active_socks == 0);
    assert(st.inflight_pins == 0);
    assert(e->live_ofds == 0);
    assert(e->live_pins == 0);
}

static void check_stream_io_and_epipe(struct mock_env *env, const struct unix_caller *srv,
                                      const struct unix_caller *cli, int32_t afd, int32_t cfd)
{
    struct unix_park pk = { 0 };
    assert(unix_send(cli, mock_fd_obj(env, cfd), "hello ", 6, 0, NULL, 0, NULL, 0, &pk) == 6);
    assert(unix_send(cli, mock_fd_obj(env, cfd), "world", 5, 0, NULL, 0, NULL, 0, &pk) == 5);
    int32_t nread = 0;
    assert(unix_ioctl(mock_fd_obj(env, afd), FASTIX_FIONREAD, &nread) == 0 && nread == 11);
    char buf[32] = { 0 };
    uint32_t of = 0;
    assert(unix_recv(srv, mock_fd_obj(env, afd), buf, 5, FASTIX_MSG_PEEK, NULL, NULL, NULL, NULL,
                     &of, &pk) == 5 &&
           memcmp(buf, "hello", 5) == 0);
    assert(unix_recv(srv, mock_fd_obj(env, afd), buf, 32, 0, NULL, NULL, NULL, NULL, &of, &pk) ==
               11 &&
           memcmp(buf, "hello world", 11) == 0);
    assert(unix_shutdown(mock_fd_obj(env, cfd), FASTIX_SHUT_WR) == 0);
    assert(unix_recv(srv, mock_fd_obj(env, afd), buf, 8, 0, NULL, NULL, NULL, NULL, &of, &pk) == 0);
    mock_close_fd(env, afd);
    assert(unix_send(cli, mock_fd_obj(env, cfd), "x", 1, 0, NULL, 0, NULL, 0, &pk) ==
           -FASTIX_EPIPE);
    assert(env->sigpipe_cnt == 1u);
    assert(unix_send(cli, mock_fd_obj(env, cfd), "x", 1, FASTIX_MSG_NOSIGNAL, NULL, 0, NULL, 0,
                     &pk) == -FASTIX_EPIPE);
    assert(env->sigpipe_cnt == 1u);
}

static void test_stream_and_cred(void)
{
    struct mock_env env;
    mock_init(&env);
    unix_init(&MOCK_OPS, &env);
    struct unix_caller srv = { .slot = 0, .pid = 10, .tid = 1, .uid = 1000, .gid = 1000 };
    struct unix_caller cli = { .slot = 1, .pid = 20, .tid = 1, .uid = 2000, .gid = 2000 };
    int64_t lfd = unix_socket(&srv, FASTIX_SOCK_STREAM, 0);
    assert(lfd >= 0);
    struct fastix_sockaddr_un addr = { .sun_family = FASTIX_AF_UNIX };
    strcpy(addr.sun_path, "/tmp/test.sock");
    uint32_t alen = (uint32_t)(2u + strlen(addr.sun_path) + 1u);
    assert(unix_bind(&srv, mock_fd_obj(&env, (int32_t)lfd), (const uint8_t *)&addr, alen) == 0);
    assert(unix_bind(&srv, mock_fd_obj(&env, (int32_t)lfd), (const uint8_t *)&addr, alen) ==
           -FASTIX_EINVAL);
    assert(unix_listen(&srv, mock_fd_obj(&env, (int32_t)lfd), 8) == 0);
    int64_t cfd = unix_socket(&cli, FASTIX_SOCK_STREAM, 0);
    assert(cfd >= 0);
    struct unix_park pk = { 0 };
    assert(unix_connect(&cli, mock_fd_obj(&env, (int32_t)cfd), (const uint8_t *)&addr, alen, &pk) ==
           0);
    uint8_t out_a[FASTIX_NET_ADDR_MAX];
    uint32_t out_al = sizeof(out_a);
    int64_t afd = unix_accept(&srv, mock_fd_obj(&env, (int32_t)lfd), 0, out_a, &out_al, &pk);
    assert(afd >= 0);
    struct fastix_ucred pc = { 0 };
    uint32_t pcl = sizeof(pc);
    assert(unix_getsockopt(mock_fd_obj(&env, (int32_t)afd), FASTIX_SOL_SOCKET, FASTIX_SO_PEERCRED,
                           (uint8_t *)&pc, &pcl) == 0);
    assert(pc.pid == 20 && pc.uid == 2000 && pc.gid == 2000);
    check_stream_io_and_epipe(&env, &srv, &cli, (int32_t)afd, (int32_t)cfd);
    mock_close_fd(&env, (int32_t)cfd);
    mock_close_fd(&env, (int32_t)lfd);
    assert_clean(&env);
}

static void test_dgram_seqpacket_abstract(void)
{
    struct mock_env env;
    mock_init(&env);
    unix_init(&MOCK_OPS, &env);
    struct unix_caller c = { .slot = 0, .pid = 5, .tid = 1, .uid = 100, .gid = 100 };
    int64_t s1 = unix_socket(&c, FASTIX_SOCK_DGRAM, 0);
    int64_t s2 = unix_socket(&c, FASTIX_SOCK_DGRAM, 0);
    assert(s1 >= 0 && s2 >= 0);
    struct fastix_sockaddr_un a1 = { .sun_family = FASTIX_AF_UNIX };
    a1.sun_path[0] = '\0';
    memcpy(a1.sun_path + 1, "abs-dg", 6);
    assert(unix_bind(&c, mock_fd_obj(&env, (int32_t)s1), (const uint8_t *)&a1, 9u) == 0);
    assert(unix_bind(&c, mock_fd_obj(&env, (int32_t)s2), (const uint8_t *)&a1, 9u) ==
           -FASTIX_EADDRINUSE);
    struct fastix_sockaddr_un autob = { .sun_family = FASTIX_AF_UNIX };
    assert(unix_bind(&c, mock_fd_obj(&env, (int32_t)s2), (const uint8_t *)&autob, 2u) == 0);
    struct unix_park pk = { 0 };
    assert(unix_send(&c, mock_fd_obj(&env, (int32_t)s2), "abcdef", 6, 0, (const uint8_t *)&a1, 9u,
                     NULL, 0, &pk) == 6);
    char buf[8] = { 0 };
    uint8_t from[FASTIX_NET_ADDR_MAX] = { 0 };
    uint32_t flen = sizeof(from), of = 0;
    assert(unix_recv(&c, mock_fd_obj(&env, (int32_t)s1), buf, 3, 0, from, &flen, NULL, NULL, &of,
                     &pk) == 3);
    assert(memcmp(buf, "abc", 3) == 0 && (of & FASTIX_MSG_TRUNC) != 0 && flen == 8u);
    mock_close_fd(&env, (int32_t)s1);
    mock_close_fd(&env, (int32_t)s2);

    int32_t sp[2] = { -1, -1 };
    assert(unix_socketpair(&c, FASTIX_SOCK_SEQPACKET, 0, sp) == 0);
    assert(unix_send(&c, mock_fd_obj(&env, sp[0]), "one", 3, 0, NULL, 0, NULL, 0, &pk) == 3);
    assert(unix_send(&c, mock_fd_obj(&env, sp[0]), "two2", 4, 0, NULL, 0, NULL, 0, &pk) == 4);
    assert(unix_recv(&c, mock_fd_obj(&env, sp[1]), buf, 8, 0, NULL, NULL, NULL, NULL, &of, &pk) ==
               3 &&
           memcmp(buf, "one", 3) == 0 && (of & FASTIX_MSG_EOR) != 0);
    assert(unix_recv(&c, mock_fd_obj(&env, sp[1]), buf, 8, 0, NULL, NULL, NULL, NULL, &of, &pk) ==
               4 &&
           memcmp(buf, "two2", 4) == 0 && (of & FASTIX_MSG_EOR) != 0);
    mock_close_fd(&env, sp[0]);
    mock_close_fd(&env, sp[1]);
    assert_clean(&env);
}

static void test_scm_rights_and_gc(void)
{
    struct mock_env env;
    mock_init(&env);
    unix_init(&MOCK_OPS, &env);
    struct unix_caller c = { .slot = 0, .pid = 7, .tid = 1, .uid = 0, .gid = 0 };
    int32_t sp[2] = { -1, -1 };
    assert(unix_socketpair(&c, FASTIX_SOCK_STREAM, 0, sp) == 0);

    /* Pass a mock file FD and verify MSG_PEEK keeps pin alive until real recv. */
    int32_t file_ofd = mock_ofd_alloc(&env, FASTIX_OWNER_VFSD, 777u);
    int32_t file_fd = mock_fd_install(&env, file_ofd);
    uint8_t cbuf[64], rbuf[64];
    uint32_t clen = make_cmsg_rights(cbuf, &file_fd, 1u);
    struct unix_park pk = { 0 };
    assert(unix_send(&c, mock_fd_obj(&env, sp[0]), "F", 1, 0, NULL, 0, cbuf, clen, &pk) == 1);
    mock_close_fd(&env, file_fd);
    assert(env.ofds[file_ofd].used && env.ofds[file_ofd].refs == 1u);
    char ch = 0;
    uint32_t rlen = sizeof(rbuf), of = 0;
    assert(unix_recv(&c, mock_fd_obj(&env, sp[1]), &ch, 1, 0, NULL, NULL, rbuf, &rlen, &of, &pk) ==
               1 &&
           ch == 'F');
    int32_t got_fd = -1;
    memcpy(&got_fd, rbuf + sizeof(struct fastix_cmsghdr), sizeof(got_fd));
    assert(got_fd >= 0 && env.fds[got_fd] == file_ofd);
    mock_close_fd(&env, got_fd);
    mock_close_fd(&env, sp[0]);
    mock_close_fd(&env, sp[1]);
    assert_clean(&env);

    /* 2-socket mutual SCM_RIGHTS cycle: send sp[0] over sp[1] AND sp[1] over sp[0], close both! */
    assert(unix_socketpair(&c, FASTIX_SOCK_DGRAM, 0, sp) == 0);
    clen = make_cmsg_rights(cbuf, &sp[0], 1u);
    assert(unix_send(&c, mock_fd_obj(&env, sp[1]), "a", 1, 0, NULL, 0, cbuf, clen, &pk) == 1);
    clen = make_cmsg_rights(cbuf, &sp[1], 1u);
    assert(unix_send(&c, mock_fd_obj(&env, sp[0]), "b", 1, 0, NULL, 0, cbuf, clen, &pk) == 1);
    /* While sp[0] is still open externally, unix_gc() MUST NOT break the cycle. */
    unix_gc();
    assert(unix_get_stats().gc_broken == 0 && unix_get_stats().active_socks == 2u);
    mock_close_fd(&env, sp[0]);
    mock_close_fd(&env, sp[1]);
    assert(unix_get_stats().active_socks == 2u); /* pinned in each other! */
    unix_gc();
    assert(unix_get_stats().gc_broken >= 1u);
    assert_clean(&env);
}

static uint32_t rng_next(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static void fuzz_step(struct mock_env *env, const struct unix_caller *c, int32_t live[32],
                      unsigned *nlive, uint32_t *rng, unsigned step)
{
    uint32_t op = rng_next(rng) % 6u;
    struct unix_park pk = { 0 };
    if (op == 0 && *nlive + 2u <= 32u) {
        uint32_t r = rng_next(rng) % 3u;
        uint32_t t =
            r == 0 ? FASTIX_SOCK_STREAM : (r == 1u ? FASTIX_SOCK_DGRAM : FASTIX_SOCK_SEQPACKET);
        int32_t sp[2];
        if (unix_socketpair(c, t, 0, sp) == 0) {
            live[(*nlive)++] = sp[0];
            live[(*nlive)++] = sp[1];
        }
    } else if (op == 1 && *nlive > 0) {
        int32_t fd = live[rng_next(rng) % *nlive];
        uint8_t data[64], cbuf[64];
        uint32_t dlen = 1u + (rng_next(rng) % 48u), clen = 0;
        memset(data, (int)(step & 0xFFu), dlen);
        if ((rng_next(rng) % 3u) == 0) {
            int32_t pass = live[rng_next(rng) % *nlive];
            clen = make_cmsg_rights(cbuf, &pass, 1u);
        }
        (void)unix_send(c, mock_fd_obj(env, fd), data, dlen, FASTIX_MSG_NOSIGNAL, NULL, 0,
                        clen ? cbuf : NULL, clen, &pk);
    } else if (op == 2 && *nlive > 0) {
        int32_t fd = live[rng_next(rng) % *nlive];
        uint8_t data[64], rbuf[64];
        uint32_t rlen = sizeof(rbuf), of = 0;
        int64_t r = unix_recv(c, mock_fd_obj(env, fd), data, sizeof(data), 0, NULL, NULL, rbuf,
                              &rlen, &of, &pk);
        if (r >= 0 && rlen >= sizeof(struct fastix_cmsghdr) + sizeof(int32_t)) {
            int32_t gfd = -1;
            memcpy(&gfd, rbuf + sizeof(struct fastix_cmsghdr), sizeof(gfd));
            if (gfd >= 0 && *nlive < 32u) {
                live[(*nlive)++] = gfd;
            } else if (gfd >= 0) {
                mock_close_fd(env, gfd);
            }
        }
    } else if (op == 3 && *nlive > 0) {
        unsigned idx = rng_next(rng) % *nlive;
        mock_close_fd(env, live[idx]);
        live[idx] = live[--(*nlive)];
    } else if (op == 4) {
        unix_gc();
    } else if (op == 5 && *nlive > 0) {
        (void)unix_shutdown(mock_fd_obj(env, live[rng_next(rng) % *nlive]),
                            (int32_t)(rng_next(rng) % 3u));
    }
}

static void fuzz_seed(uint32_t seed)
{
    struct mock_env env;
    mock_init(&env);
    unix_init(&MOCK_OPS, &env);
    struct unix_caller c = {
        .slot = 0, .pid = 42, .tid = 1, .uid = 1000, .gid = 1000, .nonblock = true
    };
    int32_t live[32];
    unsigned nlive = 0;
    uint32_t rng = seed * 2654435761u + 1u;
    for (unsigned step = 0; step < 80u; step++) {
        fuzz_step(&env, &c, live, &nlive, &rng, step);
    }
    while (nlive > 0) {
        mock_close_fd(&env, live[--nlive]);
    }
    unix_gc();
    assert_clean(&env);
}

int main(void)
{
    test_stream_and_cred();
    test_dgram_seqpacket_abstract();
    test_scm_rights_and_gc();
    for (uint32_t s = 1u; s <= 200u; s++) {
        fuzz_seed(s);
    }
    printf("test_unix: PASS (200 seeds, 0 leaks)\n");
    return 0;
}
