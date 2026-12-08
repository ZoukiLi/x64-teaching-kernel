#include "lib.h"

static int copy(long fd) {
    char buffer[512];
    for (;;) {
        const long count = read(fd, buffer, sizeof(buffer));
        if (count <= 0) return count < 0;
        if (write_all(1, buffer, (size_t)count)) return 1;
    }
}

int main(int argc, char** argv) {
    if (argc <= 1) return copy(0);
    for (int i = 1; i < argc; ++i) {
        const long fd = open(argv[i], O_RDONLY);
        if (fd < 0) { print(2, "cat: cannot open input\n"); return 1; }
        const int result = copy(fd);
        close(fd);
        if (result) return result;
    }
    return 0;
}
