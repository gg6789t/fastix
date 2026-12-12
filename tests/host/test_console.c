/* test_console.c - terminal state, colour, wrap and arbitrary splits in escape sequences. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../drivers/virtio_gpu/screen.h"
#include "../../servers/ttyd/keyboard.h"
#include "rng.h"

static void send_text(struct screen *s, const char *text)
{
    screen_write(s, (const uint8_t *)text, strlen(text));
}

static void test_screen(void)
{
    struct screen s;
    screen_init(&s);
    send_text(&s, "hello\r\nabc\bX\033[");
    send_text(&s, "31;44mZ");
    assert(s.cells[1][2].ch == 'X' && s.cells[1][3].ch == 'Z');
    assert(s.cells[1][3].fg == 1 && s.cells[1][3].bg == 4);
    uint32_t line[FASTIX_SCREEN_W];
    screen_line(&s, FASTIX_GLYPH_H, line);
    assert(line[0] != line[3 * FASTIX_GLYPH_W]);
    send_text(&s, "\033[2J\033[H\033[0mA\033[?25l");
    assert(s.cells[1][2].ch == ' ' && s.hidden && s.cells[0][0].fg == 7);
    send_text(&s, "\033[99999999999999;999HX");
    assert(s.wrap && s.y == FASTIX_VT_ROWS - 1);
    send_text(&s, "Y");
    assert(s.cells[FASTIX_VT_ROWS - 2][FASTIX_VT_COLS - 1].ch == 'X');
    assert(s.cells[FASTIX_VT_ROWS - 1][0].ch == 'Y' && !s.wrap);
    send_text(&s, "\033[1;2;3;4;5;6;7;8;9H\033[?25h");
    assert(s.x == 1 && !s.hidden);
}

static void test_keyboard(void)
{
    struct keyboard k = { 0 };
    assert(keyboard_event(&k, 30, 1).bytes[0] == 'a');
    assert(keyboard_event(&k, 30, 0).len == 0);
    assert(keyboard_event(&k, 42, 1).len == 0);
    assert(keyboard_event(&k, 54, 1).len == 0);
    assert(keyboard_event(&k, 42, 0).len == 0);
    assert(keyboard_event(&k, 30, 2).bytes[0] == 'A');
    assert(keyboard_event(&k, 5, 1).bytes[0] == '$');
    assert(keyboard_event(&k, 54, 0).len == 0);
    assert(keyboard_event(&k, 58, 1).len == 0);
    assert(keyboard_event(&k, 30, 1).bytes[0] == 'A');
    assert(keyboard_event(&k, 28, 1).bytes[0] == '\r');
    assert(keyboard_event(&k, 14, 1).bytes[0] == 127);
    struct key_action up = keyboard_event(&k, 103, 1);
    assert(up.len == 3 && memcmp(up.bytes, "\033[A", 3) == 0);
    assert(keyboard_event(&k, 29, 1).len == 0);
    assert(keyboard_event(&k, 46, 1).bytes[0] == 3);
    assert(keyboard_event(&k, 44, 1).bytes[0] == 26);
    assert(keyboard_event(&k, 58, 1).len == 0);
    assert(keyboard_event(&k, 46, 1).bytes[0] == 3);
    assert(keyboard_event(&k, 44, 1).bytes[0] == 26);
    struct key_action nul = keyboard_event(&k, 57, 1);
    assert(nul.len == 1 && nul.bytes[0] == 0);
    assert(keyboard_event(&k, 60, 1).switch_to == 0);
    assert(keyboard_event(&k, 56, 1).len == 0);
    for (unsigned i = 0; i < FASTIX_VT_COUNT; i++) {
        assert(keyboard_event(&k, 59 + i, 1).switch_to == i + 1);
    }
    assert(keyboard_event(&k, 59 + FASTIX_VT_COUNT, 1).switch_to == 0);
    assert(keyboard_event(&k, 65535, 1).len == 0);
}

int main(void)
{
    test_screen();
    test_keyboard();
    for (uint64_t seed = 0; seed < 200; seed++) {
        uint64_t state = seed;
        struct screen a, b;
        screen_init(&a);
        screen_init(&b);
        for (unsigned i = 0; i < 128; i++) {
            uint8_t bytes[17] = { 27, '[' };
            for (unsigned j = 2; j < sizeof(bytes); j++) {
                bytes[j] = (uint8_t)rng_next(&state);
            }
            size_t cut = rng_range(&state, 0, sizeof(bytes));
            screen_write(&a, bytes, sizeof(bytes));
            screen_write(&b, bytes, cut);
            screen_write(&b, bytes + cut, sizeof(bytes) - cut);
            assert(a.x < FASTIX_VT_COLS && a.y < FASTIX_VT_ROWS);
            assert(memcmp(&a, &b, sizeof(a)) == 0);
            uint32_t line[FASTIX_SCREEN_W];
            screen_line(&a, a.y * FASTIX_GLYPH_H, line);
        }
    }
    puts("test_console: PASS (200 seeds)");
    return 0;
}
