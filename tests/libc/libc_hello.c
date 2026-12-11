/*
 * libc_hello.c - first program built with fastix-cc against musl (Phase 5A).
 * Uses printf with a 128-bit long double, malloc and strtod, so the link needs musl's stdio,
 * malloc and number parsing plus compiler-rt's soft-float helpers (__multf3, __floatsitf...).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    long double third = (long double)argc / 3;
    char *buf = malloc(64);
    if (buf == NULL) {
        return 1;
    }
    snprintf(buf, 64, "%.3Lf", third * 3);
    double back = strtod(buf, NULL);
    printf("hello from musl: %s argc=%d third=%.6Lf back=%g\n", argv[0], argc, third, back);
    int ok = strcmp(buf, "1.000") == 0 || argc != 1;
    free(buf);
    return ok ? 0 : 1;
}
