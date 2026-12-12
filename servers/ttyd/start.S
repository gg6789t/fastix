/*
 * start.S - ttyd entry. procd starts ttyd like a program (System V stack at sp);
 * ttyd ignores argc/argv and enters ttyd_main.
 */
    .section .text._start, "ax"
    .global _start
    .type _start, %function
_start:
    mov     x29, xzr
    mov     x30, xzr
    bl      ttyd_main
1:  b       1b
    .size _start, . - _start
