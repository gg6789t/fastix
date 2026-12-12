/*
 * start.S - netd entry. procd starts netd like a program (System V stack at sp);
 * netd ignores argc/argv and enters netd_main.
 */
    .section .text._start, "ax"
    .global _start
    .type _start, %function
_start:
    mov     x29, xzr
    mov     x30, xzr
    bl      netd_main
1:  b       1b
    .size _start, . - _start
