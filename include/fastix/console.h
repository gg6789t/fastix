/* console.h - native text display geometry and keyboard/console interface. */
#ifndef FASTIX_CONSOLE_H
#define FASTIX_CONSOLE_H

#define FASTIX_VT_COUNT 6
#define FASTIX_VT_ROWS  24
#define FASTIX_VT_COLS  80
#define FASTIX_GLYPH_W  8
#define FASTIX_GLYPH_H  16
#define FASTIX_SCREEN_W (FASTIX_VT_COLS * FASTIX_GLYPH_W)
#define FASTIX_SCREEN_H (FASTIX_VT_ROWS * FASTIX_GLYPH_H)

#endif
