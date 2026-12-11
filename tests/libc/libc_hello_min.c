/*
 * libc_hello_min.c - Phase 5F minimal static C program for the <= 24 KB binary size budget
 * (AGENTS.md 1.4). Built with fastix-cc -Os and checked by tools/check_rules.py.
 */
#include <stdio.h>

int main(void)
{
    puts("hello, fastix");
    return 0;
}
