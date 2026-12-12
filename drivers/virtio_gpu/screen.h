/* screen.h - text cells and persistent parser state for one virtual console. */
#ifndef GPU_SCREEN_H
#define GPU_SCREEN_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <fastix/console.h>

struct cell {
    uint8_t ch, fg, bg;
};

struct screen {
    struct cell cells[FASTIX_VT_ROWS][FASTIX_VT_COLS];
    unsigned x, y, saved_x, saved_y;
    bool wrap, hidden, bright, inverse, private_mode;
    uint8_t fg, bg, state;
    unsigned params[8], param;
    uint32_t dirty;
};

void screen_init(struct screen *s);
void screen_write(struct screen *s, const uint8_t *data, size_t len);
void screen_line(const struct screen *s, unsigned line, uint32_t pixels[FASTIX_SCREEN_W]);
#endif
