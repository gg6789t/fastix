/*
 * ldisc.h - host-testable POSIX terminal line discipline (termios, canonical editing,
 * OPOST output processing, ISIG signals, IXON flow control, and VMIN/VTIME rules).
 */
#ifndef TTYD_LDISC_H
#define TTYD_LDISC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/tty_proto.h>

#define LDISC_BUF_SZ    4096u
#define LDISC_LINE_SZ   1024u
#define LDISC_MAX_LINES 64u

struct ldisc_ring {
    uint8_t buf[LDISC_BUF_SZ];
    uint16_t head; /* next write index */
    uint16_t tail; /* next read index */
    uint16_t len;
};

struct ldisc {
    struct fastix_termios tio;
    struct fastix_winsize ws;
    struct ldisc_ring in;  /* ready input bytes waiting for slave read() */
    struct ldisc_ring out; /* processed output + echo bytes waiting for UART/master */
    uint8_t line[LDISC_LINE_SZ];
    uint16_t line_len;
    uint16_t line_lens[LDISC_MAX_LINES]; /* queued canonical line lengths (0 = VEOF) */
    uint8_t lq_head, lq_tail, lq_count;
    uint32_t col; /* current output column for TAB3 and ONOCR */
    bool stopped; /* output paused by IXON VSTOP or TCOOFF */
    bool lnext;   /* VLNEXT armed for next input byte */
};

void ldisc_init(struct ldisc *ld);
void ldisc_flush(struct ldisc *ld, uint32_t selector);
void ldisc_flow(struct ldisc *ld, uint32_t action);
void ldisc_set_termios(struct ldisc *ld, const struct fastix_termios *tio, bool flush_in);

/* Feeds one raw input byte (from UART RX or PTY master write). Sets *sig_out to a
 * FASTIX_SIG* number (SIGINT/SIGQUIT/SIGTSTP) if ISIG matched, else 0. */
void ldisc_input_byte(struct ldisc *ld, uint8_t ch, int *sig_out);

/* Feeds a buffer of raw input bytes; stops early and returns bytes consumed if ISIG triggers. */
size_t ldisc_input(struct ldisc *ld, const uint8_t *src, size_t len, int *sig_out);

/* Processes slave write() bytes into ld->out. Returns bytes consumed (>0) or -FASTIX_EAGAIN. */
int64_t ldisc_write(struct ldisc *ld, const uint8_t *src, size_t len);

/* True if slave read() can complete now. For non-canonical VTIME>0, `timed_out` indicates the
 * reader's VTIME timer expired (inter-byte for VMIN>0, initial for VMIN==0). */
bool ldisc_read_ready(const struct ldisc *ld, bool timed_out);

/* Reads from slave input into dst[cap]. Returns >= 0 bytes (0 on canonical empty-line VEOF or
 * VMIN==0 timeout/empty), or -FASTIX_EAGAIN if not ready. */
int64_t ldisc_read(struct ldisc *ld, uint8_t *dst, size_t cap, bool timed_out);

/* Number of immediately readable input bytes (FIONREAD). */
uint32_t ldisc_in_avail(const struct ldisc *ld);

/* Number of queued output bytes (TIOCOUTQ). */
uint32_t ldisc_out_avail(const struct ldisc *ld);

/* Drains processed output bytes (honoring ld->stopped). Returns bytes copied (0 if empty/stopped). */
size_t ldisc_out_drain(struct ldisc *ld, uint8_t *dst, size_t cap);

/* Free space in output ring (for PTY master/slave write flow control). */
uint32_t ldisc_out_space(const struct ldisc *ld);

#endif /* TTYD_LDISC_H */
