/*
 * test_ldisc.c - ASan+UBSan host unit & 200-seed fuzz tests for servers/ttyd/ldisc.c:
 * canonical editing (VERASE, IUTF8, VKILL, VWERASE, VEOF, VLNEXT), OPOST/ONLCR/TAB3/ONOCR,
 * ISIG + NOFLSH, IXON/IXANY, all 4 VMIN/VTIME cases, and ring/line invariants.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <fastix/errno.h>
#include <fastix/signal_abi.h>

#include "../../servers/ttyd/ldisc.h"

static void feed_str(struct ldisc *ld, const char *s, int *sig)
{
    (void)ldisc_input(ld, (const uint8_t *)s, strlen(s), sig);
}

static void t_canon_editing(void)
{
    struct ldisc ld;
    ldisc_init(&ld);
    int sig = 0;
    uint8_t buf[128], out[256];

    /* ICRNL + VERASE + VWERASE + ECHOE + ONLCR */
    feed_str(&ld,
             "ab\x7f"
             "c def\x17"
             "gh\r",
             &sig);
    assert(sig == 0);
    int64_t n = ldisc_read(&ld, buf, sizeof(buf), false);
    assert(n == 6 && memcmp(buf, "ac gh\n", 6) == 0);
    size_t en = ldisc_out_drain(&ld, out, sizeof(out));
    assert(en >= 2 && out[en - 2] == '\r' && out[en - 1] == '\n');

    /* UTF-8 multi-byte erase (IUTF8): "a" + U+00E9 (C3 A9) + DEL -> "a" */
    feed_str(&ld, "a\xC3\xA9\x7f\n", &sig);
    n = ldisc_read(&ld, buf, sizeof(buf), false);
    assert(n == 2 && memcmp(buf, "a\n", 2) == 0);

    /* VKILL wipes current line */
    feed_str(&ld, "discard\x15ok\n", &sig);
    n = ldisc_read(&ld, buf, sizeof(buf), false);
    assert(n == 3 && memcmp(buf, "ok\n", 3) == 0);

    /* VEOF on non-empty line flushes line without EOF; VEOF on empty line returns 0 once */
    feed_str(&ld, "hi\x04\x04", &sig);
    assert(ldisc_read(&ld, buf, sizeof(buf), false) == 2 && memcmp(buf, "hi", 2) == 0);
    assert(ldisc_read(&ld, buf, sizeof(buf), false) == 0);
    assert(ldisc_read(&ld, buf, sizeof(buf), false) == -FASTIX_EAGAIN);

    /* VLNEXT (^V) inserts literal ^C without triggering ISIG */
    feed_str(&ld, "\x16\x03\n", &sig);
    assert(sig == 0);
    assert(ldisc_read(&ld, buf, sizeof(buf), false) == 2 && buf[0] == 0x03 && buf[1] == '\n');
}

static void t_isig_and_ixon(void)
{
    struct ldisc ld;
    ldisc_init(&ld);
    int sig = 0;
    uint8_t buf[64];

    /* ^C triggers SIGINT and flushes buffered input when NOFLSH is clear */
    feed_str(&ld, "abc", &sig);
    size_t consumed = ldisc_input(&ld, (const uint8_t *)"\x03xyz", 4, &sig);
    assert(consumed == 1 && sig == FASTIX_SIGINT);
    assert(ld.line_len == 0 && ldisc_in_avail(&ld) == 0);

    /* ^\ -> SIGQUIT, ^Z -> SIGTSTP; NOFLSH preserves queued line */
    ld.tio.c_lflag |= FASTIX_NOFLSH;
    feed_str(&ld, "keep\n", &sig);
    ldisc_input_byte(&ld, 0x1Cu, &sig);
    assert(sig == FASTIX_SIGQUIT && ldisc_in_avail(&ld) == 5);
    ldisc_input_byte(&ld, 0x1Au, &sig);
    assert(sig == FASTIX_SIGTSTP);
    assert(ldisc_read(&ld, buf, sizeof(buf), false) == 5);

    /* IXON: ^S pauses output drain, ^Q resumes; IXANY resumes on any key */
    assert(ldisc_write(&ld, (const uint8_t *)"hello", 5) == 5);
    ldisc_input_byte(&ld, 0x13u, &sig); /* ^S */
    assert(ld.stopped && ldisc_out_drain(&ld, buf, sizeof(buf)) == 0);
    ldisc_input_byte(&ld, 0x11u, &sig); /* ^Q */
    assert(!ld.stopped && ldisc_out_drain(&ld, buf, sizeof(buf)) >= 5);

    ld.tio.c_iflag |= FASTIX_IXANY;
    assert(ldisc_write(&ld, (const uint8_t *)"hi", 2) == 2);
    ldisc_input_byte(&ld, 0x13u, &sig);
    assert(ld.stopped);
    ldisc_input_byte(&ld, 'a', &sig);
    assert(!ld.stopped && ld.line_len == 1 && ld.line[0] == 'a');
}

static void t_opost_and_vmin_vtime(void)
{
    struct ldisc ld;
    ldisc_init(&ld);
    uint8_t buf[64];

    /* TAB3 expands tab to column 8; ONOCR drops CR at col 0 */
    ld.tio.c_oflag = FASTIX_OPOST | FASTIX_ONLCR | FASTIX_TAB3 | FASTIX_ONOCR;
    assert(ldisc_write(&ld, (const uint8_t *)"\rhi\tx\n", 6) == 6);
    size_t n = ldisc_out_drain(&ld, buf, sizeof(buf));
    assert(n == 11 && memcmp(buf, "hi      x\r\n", 11) == 0);

    /* All 4 non-canonical VMIN/VTIME combinations */
    struct fastix_termios raw = ld.tio;
    raw.c_lflag &= ~(FASTIX_ICANON | FASTIX_ECHO | FASTIX_ISIG);
    int sig = 0;

    /* Case 1: VMIN=0, VTIME=0 -> returns 0 immediately when empty */
    raw.c_cc[FASTIX_VMIN] = 0;
    raw.c_cc[FASTIX_VTIME] = 0;
    ldisc_set_termios(&ld, &raw, true);
    assert(ldisc_read_ready(&ld, false) && ldisc_read(&ld, buf, sizeof(buf), false) == 0);

    /* Case 2: VMIN=3, VTIME=0 -> blocks until 3 bytes arrive */
    raw.c_cc[FASTIX_VMIN] = 3;
    raw.c_cc[FASTIX_VTIME] = 0;
    ldisc_set_termios(&ld, &raw, true);
    feed_str(&ld, "ab", &sig);
    assert(!ldisc_read_ready(&ld, false) &&
           ldisc_read(&ld, buf, sizeof(buf), false) == -FASTIX_EAGAIN);
    ldisc_input_byte(&ld, 'c', &sig);
    assert(ldisc_read(&ld, buf, sizeof(buf), false) == 3 && memcmp(buf, "abc", 3) == 0);

    /* Case 3: VMIN=0, VTIME=5 -> ready on >=1 byte OR timeout (returns 0) */
    raw.c_cc[FASTIX_VMIN] = 0;
    raw.c_cc[FASTIX_VTIME] = 5;
    ldisc_set_termios(&ld, &raw, true);
    assert(!ldisc_read_ready(&ld, false) && ldisc_read_ready(&ld, true));
    assert(ldisc_read(&ld, buf, sizeof(buf), true) == 0);

    /* Case 4: VMIN=4, VTIME=5 -> not ready on timeout with 0 bytes; ready on timeout with >=1 */
    raw.c_cc[FASTIX_VMIN] = 4;
    raw.c_cc[FASTIX_VTIME] = 5;
    ldisc_set_termios(&ld, &raw, true);
    assert(!ldisc_read_ready(&ld, true));
    ldisc_input_byte(&ld, 'Z', &sig);
    assert(!ldisc_read_ready(&ld, false) && ldisc_read_ready(&ld, true));
    assert(ldisc_read(&ld, buf, sizeof(buf), true) == 1 && buf[0] == 'Z');
}

static uint32_t xorshift(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return *s = x;
}

static void t_fuzz_invariants(void)
{
    for (uint32_t seed = 1; seed <= 200u; seed++) {
        uint32_t st = seed * 2654435761u + 1u;
        struct ldisc ld;
        ldisc_init(&ld);
        uint8_t buf[64];
        for (int step = 0; step < 300; step++) {
            uint32_t op = xorshift(&st) % 6u;
            int sig = 0;
            if (op < 2u) {
                ldisc_input_byte(&ld, (uint8_t)(xorshift(&st) & 0xFFu), &sig);
            } else if (op == 2u) {
                uint8_t tmp[8];
                for (int i = 0; i < 8; i++) {
                    tmp[i] = (uint8_t)(xorshift(&st) & 0x7Fu);
                }
                (void)ldisc_write(&ld, tmp, 1u + (xorshift(&st) % 8u));
            } else if (op == 3u) {
                (void)ldisc_read(&ld, buf, 1u + (xorshift(&st) % 32u), (xorshift(&st) & 1u) != 0);
            } else if (op == 4u) {
                (void)ldisc_out_drain(&ld, buf, 1u + (xorshift(&st) % 64u));
            } else {
                struct fastix_termios t = ld.tio;
                t.c_lflag ^= FASTIX_ICANON;
                t.c_oflag ^= FASTIX_OPOST;
                ldisc_set_termios(&ld, &t, (xorshift(&st) & 3u) == 0);
            }
            assert(ld.in.len <= LDISC_BUF_SZ && ld.out.len <= LDISC_BUF_SZ);
            assert(ld.line_len <= LDISC_LINE_SZ && ld.lq_count <= LDISC_MAX_LINES);
        }
    }
}

int main(void)
{
    t_canon_editing();
    t_isig_and_ixon();
    t_opost_and_vmin_vtime();
    t_fuzz_invariants();
    puts("test_ldisc: PASS (200 fuzz seeds)");
    return 0;
}
