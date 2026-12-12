/* keyboard.h - state of the physical keyboard, shared across VT switches. */
#ifndef TTYD_KEYBOARD_H
#define TTYD_KEYBOARD_H
#include <stdbool.h>
#include <stdint.h>

struct keyboard {
    unsigned shift, ctrl, alt;
    bool caps;
};

struct key_action {
    unsigned switch_to; /* one based, zero for ordinary keys */
    unsigned len;
    uint8_t bytes[3];
};

struct key_action keyboard_event(struct keyboard *k, unsigned code, unsigned value);
#endif
