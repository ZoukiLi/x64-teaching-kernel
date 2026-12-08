#include "lib.h"

int main(int argc, char** argv) {
    if (argc != 2) {
        print(2, "usage: mmap_demo NONEMPTY_FILE\n");
        return 1;
    }
    const long fd = open(argv[1], O_RDONLY);
    if (fd < 0) return 1;

    const uintptr_t address = 0x100000200000;
    const size_t page_size = 4096;
    const long mapped = (long)mmap((void*)address, page_size, PROT_READ, MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd, 0);
    if (close(fd) || mapped < 0) return 1;

    // 这是关闭 fd 后的第一次访问。真正填充这一页的是这条 load 触发的缺页。
    const unsigned char first = *(const volatile unsigned char*)(uintptr_t)mapped;
    if (munmap((void*)address, page_size)) return 1;
    return print(1, "first byte after close: ") || print_uint(1, first) || print(1, "\n");
}
