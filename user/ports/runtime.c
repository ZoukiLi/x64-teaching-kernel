#include "runtime.h"

// Kilo 每按一次键就重建屏幕缓冲区。向 sbrk 成页申请空间后，
// 优先复用空闲块，并在释放时合并相邻块，避免反复刷新耗尽堆。
typedef struct Block {
    size_t size;
    struct Block *next;
    int available;
} __attribute__((aligned(16))) Block;
static Block *first;

static void join_next(Block *b) {
    Block *next = b->next;
    if (next && next->available) {
        b->size += sizeof(Block) + next->size;
        b->next = next->next;
    }
}

static void split(Block *b, size_t size) {
    if (b->size - size < sizeof(Block) + 16) return;
    Block *tail = (Block *)((char *)(b + 1) + size);
    *tail = (Block){b->size - size - sizeof(Block), b->next, 1};
    b->size = size;
    b->next = tail;
    join_next(tail);
}

static _Noreturn void out_of_memory(void) {
    print(2, "application: out of memory\n");
    exit(1);
}

static size_t rounded(size_t n) {
    if (n > SIZE_MAX / 2) out_of_memory();
    return n ? (n + 15) & ~(size_t)15 : 16;
}

void *malloc(size_t bytes) {
    size_t size = rounded(bytes);
    Block **slot = &first;
    while (*slot && (!(*slot)->available || (*slot)->size < size)) slot = &(*slot)->next;
    if (!*slot) {
        size_t chunk = (size + sizeof(Block) + 4095) & ~(size_t)4095;
        long address = (long)sbrk((long)chunk);
        if (address == -1) out_of_memory();
        *slot = (Block *)address;
        **slot = (Block){chunk - sizeof(Block), NULL, 1};
    }
    Block *b = *slot;
    split(b, size);
    b->available = 0;
    return b + 1;
}

void free(void *p) {
    if (!p) return;
    Block *b = (Block *)p - 1;
    b->available = 1;
    join_next(b);
    for (Block *prev = first; prev && prev != b; prev = prev->next) {
        if (prev->next == b && prev->available) { join_next(prev); break; }
    }
}

void *realloc(void *p, size_t bytes) {
    if (!p) return malloc(bytes);
    Block *b = (Block *)p - 1;
    size_t size = rounded(bytes);
    if (size > b->size) join_next(b);
    if (size <= b->size) { split(b, size); return p; }
    void *result = malloc(bytes);
    memcpy(result, p, b->size);
    free(p);
    return result;
}

size_t strlen(const char *s) { return length(s); }

int strncmp(const char *s, const char *t, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        int delta = (unsigned char)s[i] - (unsigned char)t[i];
        if (delta || !s[i]) return delta;
    }
    return 0;
}

char *strchr(const char *s, int c) {
    do { if (*s == (char)c) return (char *)s; } while (*s++);
    return NULL;
}

char *strstr(const char *s, const char *needle) {
    size_t n = strlen(needle);
    if (!n) return (char *)s;
    for (; *s; ++s) if (!strncmp(s, needle, n)) return (char *)s;
    return NULL;
}

void *memmove(void *to, const void *from, size_t n) {
    char *out = to;
    const char *in = from;
    if ((uintptr_t)to < (uintptr_t)from) {
        for (size_t i = 0; i < n; ++i) out[i] = in[i];
        return to;
    }
    while (n) { --n; out[n] = in[n]; }
    return to;
}

// Kilo 只用 %d、%s 和 %.Ns。即使缓冲区写满，也返回截断前的长度。
int vsnprintf(char *out, size_t cap, const char *fmt, va_list args) {
    size_t total = 0;
    while (*fmt) {
        const char *s = fmt++;
        size_t count = 1;
        char number[16];
        if (*s == '%') {
            size_t precision = SIZE_MAX;
            if (*fmt == '.') {
                precision = 0;
                for (++fmt; isdigit(*fmt); ++fmt) precision = precision * 10 + (*fmt - '0');
            }
            if (*fmt == 's') {
                s = va_arg(args, const char *);
                count = strlen(s);
                if (count > precision) count = precision;
            } else if (*fmt == 'd') {
                int value = va_arg(args, int);
                unsigned magnitude = value < 0 ? 0u - (unsigned)value : (unsigned)value;
                char *p = number + sizeof(number);
                do { *--p = (char)('0' + magnitude % 10); } while ((magnitude /= 10));
                if (value < 0) *--p = '-';
                s = p;
                count = number + sizeof(number) - p;
            }
            if (*fmt) ++fmt;
        }
        for (size_t i = 0; i < count; ++i, ++total)
            if (total + 1 < cap) out[total] = s[i];
    }
    if (cap) out[total < cap ? total : cap - 1] = 0;
    return (int)total;
}

int snprintf(char *buffer, size_t size, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buffer, size, fmt, args);
    va_end(args);
    return n;
}
