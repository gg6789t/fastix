/* screen.c - printable ASCII, scrolling and bounded ANSI escape sequences across writes. */
#include <libos/mem.h>
#include "screen.h"

enum parser { TEXT, ESCAPE, CSI, SKIP, TITLE, TITLE_ESC };

static void reset_style(struct screen *s)
{
    s->fg = 7;
    s->bg = 0;
    s->bright = false;
    s->inverse = false;
}

static struct cell styled(const struct screen *s, uint8_t ch)
{
    uint8_t fg = s->bright ? s->fg | 8u : s->fg;
    return s->inverse ? (struct cell){ ch, s->bg, fg } : (struct cell){ ch, fg, s->bg };
}

static void erase(struct screen *s, unsigned start, unsigned end)
{
    for (unsigned i = start; i < end; i++) {
        unsigned row = i / FASTIX_VT_COLS;
        s->cells[row][i % FASTIX_VT_COLS] = styled(s, ' ');
        s->dirty |= 1u << row;
    }
}

void screen_init(struct screen *s)
{
    memset(s, 0, sizeof(*s));
    reset_style(s);
    erase(s, 0, FASTIX_VT_ROWS * FASTIX_VT_COLS);
}

static void newline(struct screen *s)
{
    s->wrap = false;
    if (s->y + 1 < FASTIX_VT_ROWS) {
        s->y++;
        return;
    }
    memmove(s->cells[0], s->cells[1], sizeof(s->cells) - sizeof(s->cells[0]));
    erase(s, s->y * FASTIX_VT_COLS, FASTIX_VT_ROWS * FASTIX_VT_COLS);
    s->dirty = (1u << FASTIX_VT_ROWS) - 1u;
}

static void style(struct screen *s, unsigned p)
{
    if (p == 0) {
        reset_style(s);
    } else if (p == 1 || p == 22) {
        s->bright = p == 1;
    } else if (p == 7 || p == 27) {
        s->inverse = p == 7;
    } else if (p >= 30 && p <= 37) {
        s->fg = (uint8_t)(p - 30);
    } else if (p >= 40 && p <= 47) {
        s->bg = (uint8_t)(p - 40);
    } else if (p >= 90 && p <= 97) {
        s->fg = (uint8_t)(p - 90 + 8);
    } else if (p >= 100 && p <= 107) {
        s->bg = (uint8_t)(p - 100 + 8);
    } else if (p == 39) {
        s->fg = 7;
    } else if (p == 49) {
        s->bg = 0;
    }
}

static unsigned clamp(unsigned v, unsigned count)
{
    return v < count ? v : count - 1;
}

static void execute(struct screen *s, uint8_t cmd)
{
    unsigned p = s->params[0], n = p ? p : 1;
    unsigned at = s->y * FASTIX_VT_COLS + s->x;
    if (s->private_mode) {
        if (p == 25 && (cmd == 'h' || cmd == 'l')) {
            s->hidden = cmd == 'l';
        }
        return;
    }
    if (cmd == 'm') {
        for (unsigned i = 0; i <= s->param; i++) {
            style(s, s->params[i]);
        }
        return;
    }
    s->wrap = false;
    if (cmd == 'H' || cmd == 'f') {
        s->y = clamp(n - 1, FASTIX_VT_ROWS);
        s->x = clamp(s->params[1] ? s->params[1] - 1 : 0, FASTIX_VT_COLS);
    } else if (cmd == 'A') {
        s->y = n < s->y ? s->y - n : 0;
    } else if (cmd == 'B') {
        s->y = clamp(s->y + n, FASTIX_VT_ROWS);
    } else if (cmd == 'C') {
        s->x = clamp(s->x + n, FASTIX_VT_COLS);
    } else if (cmd == 'D') {
        s->x = n < s->x ? s->x - n : 0;
    } else if (cmd == 'G') {
        s->x = clamp(n - 1, FASTIX_VT_COLS);
    } else if ((cmd == 'J' || cmd == 'K') && p <= 2) {
        unsigned first = cmd == 'J' ? 0 : at - s->x;
        unsigned end = cmd == 'J' ? FASTIX_VT_ROWS * FASTIX_VT_COLS : first + FASTIX_VT_COLS;
        erase(s, p == 0 ? at : first, p == 1 ? at + 1 : end);
    } else if (cmd == 's') {
        s->saved_x = s->x;
        s->saved_y = s->y;
    } else if (cmd == 'u') {
        s->x = s->saved_x;
        s->y = s->saved_y;
    }
}

static void escape(struct screen *s, uint8_t c)
{
    if (s->state == TITLE || s->state == TITLE_ESC) {
        if (c == 7 || (s->state == TITLE_ESC && c == '\\')) {
            s->state = TEXT;
        } else {
            s->state = c == 27 ? TITLE_ESC : TITLE;
        }
    } else if (s->state == ESCAPE) {
        s->state = TEXT;
        s->private_mode = false;
        s->param = 0;
        memset(s->params, 0, sizeof(s->params));
        if (c == '[') {
            s->state = CSI;
        } else if (c == ']') {
            s->state = TITLE;
        } else if (c == 'c') {
            screen_init(s);
        } else if (c == '7' || c == '8') {
            execute(s, c == '7' ? 's' : 'u');
        }
    } else if (c >= 0x40 && c <= 0x7e) {
        if (s->state == CSI) {
            execute(s, c);
        }
        s->state = TEXT;
    } else if (s->state == CSI) {
        unsigned *value = &s->params[s->param];
        if (c == '?') {
            s->private_mode = true;
        } else if (c >= '0' && c <= '9') {
            if (*value < 10000) {
                *value = *value * 10 + c - '0';
            }
        } else if (c == ';' && s->param + 1 < sizeof(s->params) / sizeof(s->params[0])) {
            s->param++;
        } else {
            s->state = SKIP;
        }
    }
}

static void put(struct screen *s, uint8_t c)
{
    if (c == 27 && s->state != TITLE && s->state != TITLE_ESC) {
        s->state = ESCAPE;
    } else if (s->state != TEXT) {
        escape(s, c);
    } else if (c == '\n' || c == '\v' || c == '\f') {
        newline(s);
    } else if (c == '\r' || c == '\b' || c == '\t') {
        s->wrap = false;
        if (c == '\t') {
            s->x = clamp((s->x / 8 + 1) * 8, FASTIX_VT_COLS);
        } else {
            s->x = c == '\b' && s->x ? s->x - 1 : 0;
        }
    } else if (c >= ' ' && c != 127) {
        if (s->wrap) {
            s->x = 0;
            newline(s);
        }
        s->cells[s->y][s->x] = styled(s, c < 127 ? c : '?');
        s->wrap = s->x + 1 == FASTIX_VT_COLS;
        if (!s->wrap) {
            s->x++;
        }
    }
}

void screen_write(struct screen *s, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        s->dirty |= 1u << s->y;
        put(s, data[i]);
        s->dirty |= 1u << s->y;
    }
}
