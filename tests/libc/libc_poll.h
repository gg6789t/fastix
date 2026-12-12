/* libc_poll.h - shared by libc_poll.c and libc_epoll.c, the two halves of the libc_poll test. */
#ifndef LIBC_POLL_H
#define LIBC_POLL_H

/* Counts one check and prints `what` if it failed. */
void check(int cond, const char *what);

/* The hard cases (libc_epoll.c). */
void run_epoll_tests(void);

#endif /* LIBC_POLL_H */
