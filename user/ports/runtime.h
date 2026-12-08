#pragma once

#include "../lib.h"
#include <stdarg.h>

// Only the libc operations used by the two imported applications.
#include <string.h>
void *malloc(size_t bytes);
void *realloc(void *memory, size_t bytes);
void free(void *memory);
int snprintf(char *buffer, size_t size, const char *fmt, ...);
int vsnprintf(char *buffer, size_t size, const char *fmt, va_list args);
static inline int isdigit(int c) { return c >= '0' && c <= '9'; }
static inline int isprint(int c) { return c >= 32 && c < 127; }
static inline int isspace(int c) { return c == ' ' || (c >= 9 && c <= 13); }
static inline int atoi(const char *s) {
    int n = 0;
    while (isdigit(*s)) n = 10 * n + (*s++ - '0');
    return n;
}
