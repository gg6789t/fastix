/* ldisc.c - POSIX terminal line discipline (see ldisc.h). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <fastix/errno.h>
#include <fastix/signal_abi.h>
#include <libos/mem.h>

#include "ldisc.h"

static bool ring_push(struct ldisc_ring *r, uint8_t b)
{
    if (r->len >= LDISC_BUF_SZ) {
        return false;
    }
    r->buf[r->head] = b;
    r->head = (uint16_t)((r->head + 1u) % LDISC_BUF_SZ);
    r->len++;
    return true;
}

static size_t ring_pop(struct ldisc_ring *r, uint8_t *dst, size_t cap)
{
    size_t n = r->len < cap ? r->len : cap;
    for (size_t i = 0; i < n; i++) {
        dst[i] = r->buf[r->tail];
        r->tail = (uint16_t)((r->tail + 1u) % LDISC_BUF_SZ);
    }
    r->len = (uint16_t)(r->len - n);
    return n;
}

static void ring_clear(struct ldisc_ring *r)
{
    r->head = 0;
    r->tail = 0;
    r->len = 0;
}

void ldisc_init(struct ldisc *ld)
{
    memset(ld, 0, sizeof(*ld));
    ld->tio.c_iflag = FASTIX_ICRNL | FASTIX_IXON | FASTIX_IUTF8;
    ld->tio.c_oflag = FASTIX_OPOST | FASTIX_ONLCR;
    ld->tio.c_cflag = FASTIX_B38400 | FASTIX_CS8 | FASTIX_CREAD | FASTIX_HUPCL;
    ld->tio.c_lflag = FASTIX_ISIG | FASTIX_ICANON | FASTIX_ECHO | FASTIX_ECHOE | FASTIX_ECHOK |
                      FASTIX_ECHOCTL | FASTIX_ECHOKE | FASTIX_IEXTEN;
    ld->tio.c_ispeed = FASTIX_B38400;
    ld->tio.c_ospeed = FASTIX_B38400;
    ld->tio.c_cc[FASTIX_VINTR] = 0x03u;  /* ^C */
    ld->tio.c_cc[FASTIX_VQUIT] = 0x1Cu;  /* ^\ */
    ld->tio.c_cc[FASTIX_VERASE] = 0x7Fu; /* DEL */
    ld->tio.c_cc[FASTIX_VKILL] = 0x15u;  /* ^U */
    ld->tio.c_cc[FASTIX_VEOF] = 0x04u;   /* ^D */
    ld->tio.c_cc[FASTIX_VTIME] = 0u;
    ld->tio.c_cc[FASTIX_VMIN] = 1u;
    ld->tio.c_cc[FASTIX_VSTART] = 0x11u;   /* ^Q */
    ld->tio.c_cc[FASTIX_VSTOP] = 0x13u;    /* ^S */
    ld->tio.c_cc[FASTIX_VSUSP] = 0x1Au;    /* ^Z */
    ld->tio.c_cc[FASTIX_VREPRINT] = 0x12u; /* ^R */
    ld->tio.c_cc[FASTIX_VDISCARD] = 0x0Fu; /* ^O */
    ld->tio.c_cc[FASTIX_VWERASE] = 0x17u;  /* ^W */
    ld->tio.c_cc[FASTIX_VLNEXT] = 0x16u;   /* ^V */
    ld->ws.ws_row = FASTIX_VT_ROWS;
    ld->ws.ws_col = FASTIX_VT_COLS;
}

static bool out_emit_tab(struct ldisc *ld, uint32_t of)
{
    if ((of & FASTIX_TABDLY) == FASTIX_TAB3) {
        uint32_t n = 8u - (ld->col & 7u);
        if (LDISC_BUF_SZ - ld->out.len < n) {
            return false;
        }
        for (uint32_t i = 0; i < n; i++) {
            ring_push(&ld->out, ' ');
        }
        ld->col += n;
        return true;
    }
    if (!ring_push(&ld->out, '\t')) {
        return false;
    }
    ld->col = (ld->col + 8u) & ~7u;
    return true;
}

static bool out_emit_nl(struct ldisc *ld, uint32_t of)
{
    if ((of & FASTIX_ONLCR) != 0) {
        if (LDISC_BUF_SZ - ld->out.len < 2u) {
            return false;
        }
        ring_push(&ld->out, '\r');
        ring_push(&ld->out, '\n');
        ld->col = 0;
        return true;
    }
    if (!ring_push(&ld->out, '\n')) {
        return false;
    }
    if ((of & FASTIX_ONLRET) != 0) {
        ld->col = 0;
    }
    return true;
}

static bool out_emit_one(struct ldisc *ld, uint8_t ch)
{
    uint32_t of = ld->tio.c_oflag;
    if ((of & FASTIX_OPOST) == 0) {
        return ring_push(&ld->out, ch);
    }
    if (ch == '\n') {
        return out_emit_nl(ld, of);
    }
    if (ch == '\r') {
        if ((of & FASTIX_ONOCR) != 0 && ld->col == 0) {
            return true;
        }
        if (!ring_push(&ld->out, (of & FASTIX_OCRNL) != 0 ? '\n' : '\r')) {
            return false;
        }
        ld->col = 0;
        return true;
    }
    if (ch == '\t') {
        return out_emit_tab(ld, of);
    }
    if (!ring_push(&ld->out, ch)) {
        return false;
    }
    if (ch == '\b') {
        if (ld->col > 0) {
            ld->col--;
        }
    } else if (ch >= 0x20u && ch != 0x7Fu) {
        ld->col++;
    }
    return true;
}

static bool is_ctrl_echo(const struct ldisc *ld, uint8_t ch)
{
    if ((ld->tio.c_lflag & FASTIX_ECHOCTL) == 0) {
        return false;
    }
    return (ch < 0x20u && ch != '\t' && ch != '\n') || ch == 0x7Fu;
}

static void echo_byte(struct ldisc *ld, uint8_t ch)
{
    if (is_ctrl_echo(ld, ch)) {
        (void)out_emit_one(ld, '^');
        (void)out_emit_one(ld, ch == 0x7Fu ? '?' : (uint8_t)(ch + '@'));
        return;
    }
    (void)out_emit_one(ld, ch);
}

static void echo_erase_cols(struct ldisc *ld, uint32_t cols)
{
    for (uint32_t i = 0; i < cols; i++) {
        (void)out_emit_one(ld, '\b');
        (void)out_emit_one(ld, ' ');
        (void)out_emit_one(ld, '\b');
    }
}

static void commit_line(struct ldisc *ld)
{
    if (ld->lq_count >= LDISC_MAX_LINES) {
        return;
    }
    uint16_t pushed = 0;
    for (uint16_t i = 0; i < ld->line_len; i++) {
        if (!ring_push(&ld->in, ld->line[i])) {
            break;
        }
        pushed++;
    }
    ld->line_lens[ld->lq_head] = pushed;
    ld->lq_head = (uint8_t)((ld->lq_head + 1u) % LDISC_MAX_LINES);
    ld->lq_count++;
    ld->line_len = 0;
}

static void erase_one_char(struct ldisc *ld, bool do_echo)
{
    if (ld->line_len == 0) {
        return;
    }
    uint8_t last = ld->line[--ld->line_len];
    if ((ld->tio.c_iflag & FASTIX_IUTF8) != 0) {
        while (ld->line_len > 0 && (last & 0xC0u) == 0x80u) {
            last = ld->line[--ld->line_len];
        }
    }
    if (!do_echo) {
        return;
    }
    if ((ld->tio.c_lflag & FASTIX_ECHOE) != 0) {
        echo_erase_cols(ld, is_ctrl_echo(ld, last) ? 2u : 1u);
    } else {
        echo_byte(ld, ld->tio.c_cc[FASTIX_VERASE]);
    }
}

static void erase_word(struct ldisc *ld)
{
    bool echo = (ld->tio.c_lflag & FASTIX_ECHO) != 0;
    while (ld->line_len > 0 &&
           (ld->line[ld->line_len - 1] == ' ' || ld->line[ld->line_len - 1] == '\t')) {
        erase_one_char(ld, echo);
    }
    while (ld->line_len > 0 && ld->line[ld->line_len - 1] != ' ' &&
           ld->line[ld->line_len - 1] != '\t') {
        erase_one_char(ld, echo);
    }
}

static void kill_line(struct ldisc *ld)
{
    bool echo = (ld->tio.c_lflag & FASTIX_ECHO) != 0;
    if (echo &&
        (ld->tio.c_lflag & (FASTIX_ECHOE | FASTIX_ECHOKE)) == (FASTIX_ECHOE | FASTIX_ECHOKE)) {
        while (ld->line_len > 0) {
            erase_one_char(ld, true);
        }
        return;
    }
    ld->line_len = 0;
    if (echo) {
        echo_byte(ld, ld->tio.c_cc[FASTIX_VKILL]);
        if ((ld->tio.c_lflag & FASTIX_ECHOK) != 0) {
            (void)out_emit_one(ld, '\n');
        }
    }
}

void ldisc_flush(struct ldisc *ld, uint32_t selector)
{
    if (selector == FASTIX_TCIFLUSH || selector == FASTIX_TCIOFLUSH) {
        ring_clear(&ld->in);
        ld->line_len = 0;
        ld->lq_head = 0;
        ld->lq_tail = 0;
        ld->lq_count = 0;
        ld->lnext = false;
    }
    if (selector == FASTIX_TCOFLUSH || selector == FASTIX_TCIOFLUSH) {
        ring_clear(&ld->out);
    }
}

void ldisc_flow(struct ldisc *ld, uint32_t action)
{
    if (action == FASTIX_TCOOFF) {
        ld->stopped = true;
    } else if (action == FASTIX_TCOON) {
        ld->stopped = false;
    }
}

void ldisc_set_termios(struct ldisc *ld, const struct fastix_termios *tio, bool flush_in)
{
    bool was_canon = (ld->tio.c_lflag & FASTIX_ICANON) != 0;
    bool now_canon = (tio->c_lflag & FASTIX_ICANON) != 0;
    ld->tio = *tio;
    if (flush_in) {
        ldisc_flush(ld, FASTIX_TCIFLUSH);
        return;
    }
    if (was_canon && !now_canon) {
        for (uint16_t i = 0; i < ld->line_len; i++) {
            (void)ring_push(&ld->in, ld->line[i]);
        }
        ld->line_len = 0;
        ld->lq_head = 0;
        ld->lq_tail = 0;
        ld->lq_count = 0;
    }
}

static bool handle_isig(struct ldisc *ld, uint8_t ch, int *sig_out)
{
    if ((ld->tio.c_lflag & FASTIX_ISIG) == 0 || ch == 0) {
        return false;
    }
    int sig = 0;
    if (ch == ld->tio.c_cc[FASTIX_VINTR]) {
        sig = FASTIX_SIGINT;
    } else if (ch == ld->tio.c_cc[FASTIX_VQUIT]) {
        sig = FASTIX_SIGQUIT;
    } else if (ch == ld->tio.c_cc[FASTIX_VSUSP]) {
        sig = FASTIX_SIGTSTP;
    } else {
        return false;
    }
    if ((ld->tio.c_lflag & FASTIX_NOFLSH) == 0) {
        ldisc_flush(ld, FASTIX_TCIOFLUSH);
    }
    if ((ld->tio.c_lflag & FASTIX_ECHO) != 0) {
        echo_byte(ld, ch);
    }
    *sig_out = sig;
    return true;
}

static bool handle_canon_special(struct ldisc *ld, uint8_t ch)
{
    uint32_t lf = ld->tio.c_lflag;
    if (ch == 0) {
        return false;
    }
    if ((lf & FASTIX_IEXTEN) != 0 && ch == ld->tio.c_cc[FASTIX_VLNEXT]) {
        ld->lnext = true;
        if ((lf & (FASTIX_ECHO | FASTIX_ECHOCTL)) == (FASTIX_ECHO | FASTIX_ECHOCTL)) {
            (void)out_emit_one(ld, '^');
            (void)out_emit_one(ld, '\b');
        }
        return true;
    }
    if (ch == ld->tio.c_cc[FASTIX_VERASE]) {
        erase_one_char(ld, (lf & FASTIX_ECHO) != 0);
        return true;
    }
    if (ch == ld->tio.c_cc[FASTIX_VKILL]) {
        kill_line(ld);
        return true;
    }
    if ((lf & FASTIX_IEXTEN) != 0 && ch == ld->tio.c_cc[FASTIX_VWERASE]) {
        erase_word(ld);
        return true;
    }
    if (ch == ld->tio.c_cc[FASTIX_VEOF]) {
        commit_line(ld);
        return true;
    }
    return false;
}

static void canon_append(struct ldisc *ld, uint8_t ch)
{
    uint32_t lf = ld->tio.c_lflag;
    bool eol = ch == '\n' ||
               (ch != 0 && (ch == ld->tio.c_cc[FASTIX_VEOL] ||
                            ((lf & FASTIX_IEXTEN) != 0 && ch == ld->tio.c_cc[FASTIX_VEOL2])));
    if (ld->line_len >= LDISC_LINE_SZ) {
        commit_line(ld);
    }
    ld->line[ld->line_len++] = ch;
    if (eol) {
        commit_line(ld);
    }
    if ((lf & FASTIX_ECHO) != 0 || (ch == '\n' && (lf & FASTIX_ECHONL) != 0)) {
        echo_byte(ld, ch);
    }
}

static bool handle_ixon(struct ldisc *ld, uint8_t ch)
{
    uint32_t inf = ld->tio.c_iflag;
    if ((inf & FASTIX_IXON) == 0 || ch == 0) {
        return false;
    }
    if (ld->stopped) {
        if (ch == ld->tio.c_cc[FASTIX_VSTART]) {
            ld->stopped = false;
            return true;
        }
        if ((inf & FASTIX_IXANY) != 0) {
            ld->stopped = false;
            return false;
        }
        return ch == ld->tio.c_cc[FASTIX_VSTOP];
    }
    if (ch == ld->tio.c_cc[FASTIX_VSTOP]) {
        ld->stopped = true;
        return true;
    }
    return ch == ld->tio.c_cc[FASTIX_VSTART];
}

void ldisc_input_byte(struct ldisc *ld, uint8_t ch, int *sig_out)
{
    *sig_out = 0;
    uint32_t inf = ld->tio.c_iflag;
    if ((inf & FASTIX_ISTRIP) != 0) {
        ch &= 0x7Fu;
    }
    bool literal = ld->lnext;
    ld->lnext = false;
    if (!literal && handle_ixon(ld, ch)) {
        return;
    }
    if (ch == '\r') {
        if ((inf & FASTIX_IGNCR) != 0) {
            return;
        }
        if ((inf & FASTIX_ICRNL) != 0) {
            ch = '\n';
        }
    } else if (ch == '\n' && (inf & FASTIX_INLCR) != 0) {
        ch = '\r';
    }
    if (!literal && handle_isig(ld, ch, sig_out)) {
        return;
    }
    if ((ld->tio.c_lflag & FASTIX_ICANON) == 0) {
        (void)ring_push(&ld->in, ch);
        if ((ld->tio.c_lflag & FASTIX_ECHO) != 0) {
            echo_byte(ld, ch);
        }
        return;
    }
    if (!literal && handle_canon_special(ld, ch)) {
        return;
    }
    canon_append(ld, ch);
}

size_t ldisc_input(struct ldisc *ld, const uint8_t *src, size_t len, int *sig_out)
{
    *sig_out = 0;
    for (size_t i = 0; i < len; i++) {
        ldisc_input_byte(ld, src[i], sig_out);
        if (*sig_out != 0) {
            return i + 1u;
        }
    }
    return len;
}

int64_t ldisc_write(struct ldisc *ld, const uint8_t *src, size_t len)
{
    if (len == 0) {
        return 0;
    }
    size_t done = 0;
    while (done < len && out_emit_one(ld, src[done])) {
        done++;
    }
    return done > 0 ? (int64_t)done : -FASTIX_EAGAIN;
}

bool ldisc_read_ready(const struct ldisc *ld, bool timed_out)
{
    if ((ld->tio.c_lflag & FASTIX_ICANON) != 0) {
        return ld->lq_count > 0;
    }
    uint8_t vmin = ld->tio.c_cc[FASTIX_VMIN];
    uint8_t vtime = ld->tio.c_cc[FASTIX_VTIME];
    if (vmin == 0 && vtime == 0) {
        return true;
    }
    if (vmin > 0 && vtime == 0) {
        return ld->in.len >= vmin;
    }
    if (vmin == 0) {
        return ld->in.len > 0 || timed_out;
    }
    return ld->in.len >= vmin || (ld->in.len > 0 && timed_out);
}

int64_t ldisc_read(struct ldisc *ld, uint8_t *dst, size_t cap, bool timed_out)
{
    if (!ldisc_read_ready(ld, timed_out)) {
        return -FASTIX_EAGAIN;
    }
    if (cap == 0) {
        return 0;
    }
    if ((ld->tio.c_lflag & FASTIX_ICANON) != 0) {
        uint16_t rem = ld->line_lens[ld->lq_tail];
        if (rem == 0) {
            ld->lq_tail = (uint8_t)((ld->lq_tail + 1u) % LDISC_MAX_LINES);
            ld->lq_count--;
            return 0; /* POSIX empty-line VEOF */
        }
        size_t want = rem < cap ? rem : cap;
        size_t got = ring_pop(&ld->in, dst, want);
        rem = (uint16_t)(rem - got);
        if (rem == 0) {
            ld->lq_tail = (uint8_t)((ld->lq_tail + 1u) % LDISC_MAX_LINES);
            ld->lq_count--;
        } else {
            ld->line_lens[ld->lq_tail] = rem;
        }
        return (int64_t)got;
    }
    return (int64_t)ring_pop(&ld->in, dst, cap);
}

uint32_t ldisc_in_avail(const struct ldisc *ld)
{
    if ((ld->tio.c_lflag & FASTIX_ICANON) != 0) {
        return ld->lq_count > 0 ? ld->in.len : 0u;
    }
    return ld->in.len;
}

uint32_t ldisc_out_avail(const struct ldisc *ld)
{
    return ld->out.len;
}

size_t ldisc_out_drain(struct ldisc *ld, uint8_t *dst, size_t cap)
{
    if (ld->stopped) {
        return 0;
    }
    return ring_pop(&ld->out, dst, cap);
}

uint32_t ldisc_out_space(const struct ldisc *ld)
{
    return (uint32_t)(LDISC_BUF_SZ - ld->out.len);
}
