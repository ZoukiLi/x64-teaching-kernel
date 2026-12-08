#include <stddef.h>

char** environ;

void* memset(void* destination, int value, size_t count) {
    volatile unsigned char* bytes = destination;
    for (size_t i = 0; i < count; ++i) bytes[i] = (unsigned char)value;
    return destination;
}

void* memcpy(void* destination, const void* source, size_t count) {
    volatile unsigned char* out = destination;
    const unsigned char* in = source;
    for (size_t i = 0; i < count; ++i) out[i] = in[i];
    return destination;
}
