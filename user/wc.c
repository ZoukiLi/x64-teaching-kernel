#include "lib.h"

static volatile size_t total;

int main(int argc, char** argv) {
    const long fd = argc == 2 ? open(argv[1], O_RDONLY) : 0;
    if (fd < 0 || argc > 2) return 1;
    char buffer[512];
    for (;;) {
        const long count = read(fd, buffer, sizeof(buffer));
        if (count < 0) return 1;
        if (!count) break;
        total += (size_t)count;
    }
    char digits[32];
    size_t index = sizeof(digits);
    digits[--index] = '\n';
    do {
        digits[--index] = (char)('0' + total % 10);
        total /= 10;
    } while (total);
    return write_all(1, digits + index, sizeof(digits) - index) != 0;
}
