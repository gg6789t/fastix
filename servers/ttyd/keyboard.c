/* keyboard.c - translate VirtIO EV_KEY events on a US keyboard to terminal input. */
#include <fastix/console.h>
#include "keyboard.h"

static const char plain[] =
    "\0\0331234567890-=\177\tqwertyuiop[]\r\0asdfghjkl;'\x60\0\\zxcvbnm,./\0*\0 ";
static const char shifted[] =
    "\0\033!@#$%^&*()_+\177\tQWERTYUIOP{}\r\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0*\0 ";

static bool modifier(unsigned *bits, unsigned code, unsigned value, unsigned left, unsigned right)
{
    if (code != left && code != right) {
        return false;
    }
    unsigned mask = code == left ? 1u : 2u;
    *bits = value ? *bits | mask : *bits & ~mask;
    return true;
}

static uint8_t translate(const struct keyboard *k, unsigned code)
{
    bool upper = k->shift != 0;
    if (k->caps && plain[code] >= 'a' && plain[code] <= 'z') {
        upper = !upper;
    }
    uint8_t ch = (uint8_t)(upper ? shifted[code] : plain[code]);
    if (k->ctrl && ((ch >= '@' && ch <= '_') || (ch >= 'a' && ch <= 'z') || ch == ' ')) {
        ch &= 31u;
    }
    return ch;
}

struct key_action keyboard_event(struct keyboard *k, unsigned code, unsigned value)
{
    struct key_action a = { 0 };
    if (value > 2 || modifier(&k->shift, code, value, 42, 54) ||
        modifier(&k->ctrl, code, value, 29, 97) || modifier(&k->alt, code, value, 56, 100) ||
        !value) {
        return a;
    }
    if (code == 58 && value == 1) {
        k->caps = !k->caps;
    } else if (k->ctrl && k->alt && code >= 59 && code < 59 + FASTIX_VT_COUNT) {
        a.switch_to = code - 59 + 1;
    } else if (code < sizeof(plain) - 1 && plain[code]) {
        if (k->alt) {
            a.bytes[a.len++] = 27;
        }
        a.bytes[a.len++] = translate(k, code);
    } else if (code == 103 || code == 108 || code == 106 || code == 105) {
        a.bytes[0] = 27;
        a.bytes[1] = '[';
        a.bytes[2] = code == 103 ? 'A' : code == 108 ? 'B' : code == 106 ? 'C' : 'D';
        a.len = 3;
    }
    return a;
}
