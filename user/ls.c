#include "lib.h"

struct entry { uint32_t inode; char name[28]; };

int main(int argc, char** argv) {
    if (argc > 2) return 1;
    const char* path = argc == 2 ? argv[1] : ".";
    const long fd = open(path, O_RDONLY);
    struct stat status;
    if (fd < 0 || fstat(fd, &status)) return 1;
    if ((status.st_mode & 0170000) != 0040000) return print(1, path) || print(1, "\n");
    struct entry entry;
    while (read(fd, &entry, sizeof(entry)) == sizeof(entry)) {
        if (!entry.inode || same(entry.name, ".") || same(entry.name, "..")) continue;
        entry.name[sizeof(entry.name) - 1] = 0;
        if (print(1, entry.name) || print(1, "\n")) return 1;
    }
    return 0;
}
