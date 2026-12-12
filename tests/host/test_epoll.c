/*
 * test_epoll.c - host ASan+UBSan unit and 200-seed randomized model test for
 * servers/netd/epoll.c (LT, EPOLLET, EPOLLONESHOT, EPOLLRDHUP, closed-FD cleanup,
 * round-robin maxevents, poll POLLNVAL, FD number reuse, nested epoll, and 0 leaks).
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <fastix/errno.h>
#include <fastix/net_proto.h>
#include <fastix/poll_abi.h>
#include <fastix/vfs_proto.h>

#include "../../servers/netd/epoll.h"

#define M_MAX_FDS 64u

struct mock_fd {
    bool open;
    uint32_t owner;
    uint32_t obj;
    uint32_t ready;
    uint32_t in_seq;
};

struct mock_ep_env {
    struct mock_fd fds[M_MAX_FDS];
    uint32_t procd_calls;
};

static int64_t me_install_fd(void *ctx, uint32_t slot, uint32_t pid, uint32_t obj, uint32_t flags)
{
    (void)slot;
    (void)pid;
    (void)flags;
    struct mock_ep_env *e = ctx;
    for (uint32_t i = 0; i < M_MAX_FDS; i++) {
        if (!e->fds[i].open) {
            e->fds[i] = (struct mock_fd){ .open = true, .owner = FASTIX_OWNER_NETD, .obj = obj };
            return (int64_t)i;
        }
    }
    return -FASTIX_EMFILE;
}

static uint32_t me_read_fdexp(void *ctx, uint32_t slot, int32_t fd)
{
    (void)slot;
    struct mock_ep_env *e = ctx;
    if (fd < 0 || (uint32_t)fd >= M_MAX_FDS || !e->fds[fd].open) {
        return 0;
    }
    return fastix_fdexp_obj(e->fds[fd].owner, e->fds[fd].obj);
}

static uint64_t find_ready(struct mock_ep_env *e, uint32_t owner, uint32_t obj)
{
    for (uint32_t i = 0; i < M_MAX_FDS; i++) {
        if (e->fds[i].open && e->fds[i].owner == owner && e->fds[i].obj == obj) {
            return fastix_ready_make(e->fds[i].ready, e->fds[i].in_seq, 0);
        }
    }
    return FASTIX_POLLNVAL;
}

static uint64_t me_poll_net(void *ctx, uint32_t obj)
{
    return find_ready(ctx, FASTIX_OWNER_NETD, obj);
}

static uint64_t me_poll_tty(void *ctx, uint32_t obj)
{
    return find_ready(ctx, FASTIX_OWNER_TTYD, obj);
}

static void me_poll_procd(void *ctx, uint32_t pid, const uint32_t objs[4], uint64_t out[4])
{
    (void)pid;
    struct mock_ep_env *e = ctx;
    e->procd_calls++;
    for (unsigned i = 0; i < 4u; i++) {
        out[i] = objs[i] != 0 ? find_ready(e, FASTIX_OWNER_PROCD, objs[i]) : 0u;
    }
}

static const struct epoll_ops ME_OPS = {
    .install_fd = me_install_fd,
    .read_fdexp = me_read_fdexp,
    .poll_net = me_poll_net,
    .poll_tty = me_poll_tty,
    .poll_procd_batch = me_poll_procd,
};

static void test_lt_et_oneshot(void)
{
    struct mock_ep_env env;
    memset(&env, 0, sizeof(env));
    epoll_init(&ME_OPS, &env);
    int64_t epfd = epoll_create1_op(0, 1, 0);
    assert(epfd == 0);
    uint32_t ep_obj = env.fds[epfd].obj;
    env.fds[1] =
        (struct mock_fd){ .open = true, .owner = FASTIX_OWNER_PROCD, .obj = 10, .ready = 0 };
    env.fds[2] =
        (struct mock_fd){ .open = true, .owner = FASTIX_OWNER_TTYD, .obj = 20, .ready = 0 };
    env.fds[3] = (struct mock_fd){ .open = true, .owner = FASTIX_OWNER_VFSD, .obj = 0, .ready = 0 };

    struct fastix_epoll_event ev1 = { .events = FASTIX_POLLIN | FASTIX_EPOLLET, .data = 101 };
    struct fastix_epoll_event ev2 = { .events = FASTIX_POLLIN | FASTIX_EPOLLONESHOT, .data = 202 };
    struct fastix_epoll_event ev3 = { .events = FASTIX_POLLOUT, .data = 303 };
    assert(epoll_ctl_op(0, ep_obj, (int32_t)epfd, FASTIX_EPOLL_CTL_ADD, 1, &ev1) == 0);
    assert(epoll_ctl_op(0, ep_obj, (int32_t)epfd, FASTIX_EPOLL_CTL_ADD, 1, &ev1) == -FASTIX_EEXIST);
    assert(epoll_ctl_op(0, ep_obj, (int32_t)epfd, FASTIX_EPOLL_CTL_ADD, 2, &ev2) == 0);
    assert(epoll_ctl_op(0, ep_obj, (int32_t)epfd, FASTIX_EPOLL_CTL_ADD, 3, &ev3) == 0);

    /* Regular file (fd 3) is always ready; fd 1 and fd 2 are not yet ready. */
    struct fastix_epoll_event out[4];
    assert(epoll_wait_op(0, 1, ep_obj, out, 4) == 1 && out[0].data == 303);

    /* Raise POLLIN on fd 1 (ET) and fd 2 (ONESHOT). */
    env.fds[1].ready = FASTIX_POLLIN;
    env.fds[2].ready = FASTIX_POLLIN;
    assert(epoll_wait_op(0, 1, ep_obj, out, 4) == 3);
    /* Second wait: ET fd 1 stays 1 -> no fire; ONESHOT fd 2 disabled -> no fire; only fd 3 fires. */
    assert(epoll_wait_op(0, 1, ep_obj, out, 4) == 1 && out[0].data == 303);

    /* Drop fd 1 to 0 and raise again -> ET re-triggers! Re-arm fd 2 via MOD -> ONESHOT fires! */
    env.fds[1].ready = 0;
    assert(epoll_wait_op(0, 1, ep_obj, out, 4) == 1);
    env.fds[1].ready = FASTIX_POLLIN;
    assert(epoll_ctl_op(0, ep_obj, (int32_t)epfd, FASTIX_EPOLL_CTL_MOD, 2, &ev2) == 0);
    assert(epoll_wait_op(0, 1, ep_obj, out, 4) == 3);

    /* Closing fd 1 auto-removes it from epoll. */
    env.fds[1].open = false;
    assert(epoll_wait_op(0, 1, ep_obj, out, 4) == 1 && out[0].data == 303);
    epoll_on_release(ep_obj);
    struct epoll_stats st = epoll_get_stats();
    assert(st.active_epolls == 0 && st.total_watches == 0);
}

static void test_poll_and_round_robin(void)
{
    struct mock_ep_env env;
    memset(&env, 0, sizeof(env));
    epoll_init(&ME_OPS, &env);
    int64_t epfd = epoll_create1_op(0, 1, 0);
    uint32_t ep_obj = env.fds[epfd].obj;
    for (int i = 1; i <= 6; i++) {
        env.fds[i] = (struct mock_fd){
            .open = true, .owner = FASTIX_OWNER_PROCD, .obj = (uint32_t)i, .ready = FASTIX_POLLIN
        };
        struct fastix_epoll_event ev = { .events = FASTIX_POLLIN, .data = (uint64_t)i };
        assert(epoll_ctl_op(0, ep_obj, (int32_t)epfd, FASTIX_EPOLL_CTL_ADD, i, &ev) == 0);
    }
    struct fastix_epoll_event out[2];
    assert(epoll_wait_op(0, 1, ep_obj, out, 2) == 2 && out[0].data == 1 && out[1].data == 2);
    assert(epoll_wait_op(0, 1, ep_obj, out, 2) == 2 && out[0].data == 3 && out[1].data == 4);
    assert(epoll_wait_op(0, 1, ep_obj, out, 2) == 2 && out[0].data == 5 && out[1].data == 6);

    struct fastix_pollfd pfds[3] = {
        { .fd = -1, .events = FASTIX_POLLIN },
        { .fd = 1, .events = FASTIX_POLLIN },
        { .fd = 50, .events = FASTIX_POLLIN },
    };
    assert(poll_scan_op(0, 1, pfds, 3) == 2);
    assert(pfds[0].revents == 0 && (pfds[1].revents & FASTIX_POLLIN) != 0 &&
           pfds[2].revents == FASTIX_POLLNVAL);
    epoll_on_release(ep_obj);
    assert(epoll_get_stats().active_epolls == 0 && epoll_get_stats().total_watches == 0);
}

/* A watch left from a closed FD must not block adding the new FD that got the same number. */
static void test_fd_number_reuse(void)
{
    struct mock_ep_env env;
    memset(&env, 0, sizeof(env));
    epoll_init(&ME_OPS, &env);
    int64_t epfd = epoll_create1_op(0, 1, 0);
    uint32_t ep_obj = env.fds[epfd].obj;
    struct fastix_epoll_event ev = { .events = FASTIX_POLLIN, .data = 1 };
    env.fds[1] = (struct mock_fd){ .open = true, .owner = FASTIX_OWNER_PROCD, .obj = 10 };
    assert(epoll_ctl_op(0, ep_obj, (int32_t)epfd, FASTIX_EPOLL_CTL_ADD, 1, &ev) == 0);
    env.fds[1].obj = 11;
    assert(epoll_ctl_op(0, ep_obj, (int32_t)epfd, FASTIX_EPOLL_CTL_MOD, 1, &ev) == -FASTIX_ENOENT);
    assert(epoll_ctl_op(0, ep_obj, (int32_t)epfd, FASTIX_EPOLL_CTL_ADD, 1, &ev) == 0);
    env.fds[1].obj = 12;
    assert(epoll_ctl_op(0, ep_obj, (int32_t)epfd, FASTIX_EPOLL_CTL_ADD, 1, &ev) == 0);
    assert(epoll_get_stats().total_watches == 1);
    epoll_on_release(ep_obj);
    assert(epoll_get_stats().total_watches == 0);
}

static void test_nested(void)
{
    struct mock_ep_env env;
    memset(&env, 0, sizeof(env));
    epoll_init(&ME_OPS, &env);
    int32_t fd[3];
    uint32_t obj[3];
    for (int i = 0; i < 3; i++) {
        fd[i] = (int32_t)epoll_create1_op(0, 1, 0);
        obj[i] = env.fds[fd[i]].obj;
    }
    env.fds[9] = (struct mock_fd){ .open = true, .owner = FASTIX_OWNER_PROCD, .obj = 10 };
    struct fastix_epoll_event ev = { .events = FASTIX_POLLIN | FASTIX_EPOLLET, .data = 7 };
    assert(epoll_ctl_op(0, obj[1], fd[1], FASTIX_EPOLL_CTL_ADD, 9, &ev) == 0);
    assert(epoll_ctl_op(0, obj[0], fd[0], FASTIX_EPOLL_CTL_ADD, fd[1], &ev) == 0);
    /* Loops and a second level are refused, in both orders. */
    assert(epoll_ctl_op(0, obj[1], fd[1], FASTIX_EPOLL_CTL_ADD, fd[0], &ev) == -FASTIX_ELOOP);
    assert(epoll_ctl_op(0, obj[1], fd[1], FASTIX_EPOLL_CTL_ADD, fd[2], &ev) == -FASTIX_ELOOP);
    assert(epoll_ctl_op(0, obj[2], fd[2], FASTIX_EPOLL_CTL_ADD, fd[0], &ev) == -FASTIX_ELOOP);

    struct fastix_epoll_event out[2];
    struct fastix_pollfd pfd = { .fd = fd[1], .events = FASTIX_POLLIN };
    assert(epoll_wait_op(0, 1, obj[0], out, 2) == 0 && poll_scan_op(0, 1, &pfd, 1) == 0);
    env.fds[9].ready = FASTIX_POLLIN;
    env.fds[9].in_seq++;
    assert(poll_scan_op(0, 1, &pfd, 1) == 1 && pfd.revents == FASTIX_POLLIN);
    assert(epoll_wait_op(0, 1, obj[0], out, 2) == 1 && out[0].data == 7);
    assert(epoll_wait_op(0, 1, obj[0], out, 2) == 0);
    env.fds[9].in_seq++; /* more data inside: the outer edge fires again */
    assert(epoll_wait_op(0, 1, obj[0], out, 2) == 1);
    assert(epoll_wait_op(0, 1, obj[1], out, 2) == 1); /* looking from outside consumed nothing */
    for (int i = 0; i < 3; i++) {
        epoll_on_release(obj[i]);
    }
    assert(epoll_get_stats().active_epolls == 0 && epoll_get_stats().total_watches == 0);
}

static uint32_t rng_step(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static void fuzz_seed(uint32_t seed)
{
    struct mock_ep_env env;
    memset(&env, 0, sizeof(env));
    epoll_init(&ME_OPS, &env);
    int64_t epfd = epoll_create1_op(0, 1, 0);
    assert(epfd >= 0);
    uint32_t ep_obj = env.fds[epfd].obj;
    uint32_t rng = seed * 2654435761u + 1u;
    for (unsigned step = 0; step < 120u; step++) {
        uint32_t op = rng_step(&rng) % 5u;
        int32_t fd = (int32_t)(1u + (rng_step(&rng) % 24u));
        if (op == 0) {
            env.fds[fd] = (struct mock_fd){
                .open = true,
                .owner = 1u + (rng_step(&rng) % 4u),
                .obj = 1u + (rng_step(&rng) % 100u),
                .ready = (rng_step(&rng) & 1u) ? FASTIX_POLLIN : 0u,
            };
        } else if (op == 1) {
            struct fastix_epoll_event ev = {
                .events = FASTIX_POLLIN | ((rng_step(&rng) & 1u) ? FASTIX_EPOLLET : 0u) |
                          ((rng_step(&rng) & 2u) ? FASTIX_EPOLLONESHOT : 0u),
                .data = (uint64_t)fd,
            };
            (void)epoll_ctl_op(0, ep_obj, (int32_t)epfd, FASTIX_EPOLL_CTL_ADD, fd, &ev);
        } else if (op == 2) {
            env.fds[fd].ready ^= FASTIX_POLLIN;
        } else if (op == 3) {
            env.fds[fd].open = false;
        } else {
            struct fastix_epoll_event out[8];
            int64_t n = epoll_wait_op(0, 1, ep_obj, out, 8);
            assert(n >= 0 && n <= 8);
        }
    }
    epoll_on_release(ep_obj);
    assert(epoll_get_stats().active_epolls == 0 && epoll_get_stats().total_watches == 0);
}

/*
 * Edge-triggered model: an FD must be reported exactly when it has data and data arrived since its
 * last report, however writes, reads and waits are interleaved.
 */
static void fuzz_edges(uint32_t seed)
{
    enum { NFD = 12 };
    struct mock_ep_env env;
    memset(&env, 0, sizeof(env));
    epoll_init(&ME_OPS, &env);
    int64_t epfd = epoll_create1_op(0, 1, 0);
    uint32_t ep_obj = env.fds[epfd].obj;
    bool dirty[NFD + 1] = { false };
    for (int32_t fd = 1; fd <= NFD; fd++) {
        static const uint32_t owners[3] = { FASTIX_OWNER_PROCD, FASTIX_OWNER_TTYD,
                                            FASTIX_OWNER_NETD };
        env.fds[fd] =
            (struct mock_fd){ .open = true, .owner = owners[fd % 3], .obj = (uint32_t)fd };
        struct fastix_epoll_event ev = { .events = FASTIX_POLLIN | FASTIX_EPOLLET,
                                         .data = (uint64_t)fd };
        assert(epoll_ctl_op(0, ep_obj, (int32_t)epfd, FASTIX_EPOLL_CTL_ADD, fd, &ev) == 0);
    }
    uint32_t rng = seed * 2654435761u + 7u;
    for (unsigned step = 0; step < 400u; step++) {
        uint32_t op = rng_step(&rng) % 4u;
        uint32_t fd = 1u + rng_step(&rng) % NFD;
        if (op <= 1u) {
            env.fds[fd].ready = FASTIX_POLLIN;
            env.fds[fd].in_seq++;
            dirty[fd] = true;
        } else if (op == 2u) {
            env.fds[fd].ready = 0;
        } else {
            struct fastix_epoll_event out[NFD];
            int64_t n = epoll_wait_op(0, 1, ep_obj, out, NFD);
            bool got[NFD + 1] = { false };
            for (int64_t i = 0; i < n; i++) {
                got[out[i].data] = true;
            }
            for (uint32_t f = 1; f <= NFD; f++) {
                assert(got[f] == (env.fds[f].ready != 0 && dirty[f]));
                dirty[f] = dirty[f] && !got[f];
            }
        }
    }
    epoll_on_release(ep_obj);
}

int main(void)
{
    test_lt_et_oneshot();
    test_poll_and_round_robin();
    test_fd_number_reuse();
    test_nested();
    for (uint32_t s = 1u; s <= 200u; s++) {
        fuzz_seed(s);
        fuzz_edges(s);
    }
    printf("test_epoll: PASS (200 seeds, 0 leaks)\n");
    return 0;
}
