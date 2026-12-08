#include "lib.h"

static volatile const unsigned char* map_first(const char* path) {
    const uintptr_t address = 0x100000200000;
    long fd = open(path, O_RDONLY);
    unsigned char first;
    if (fd < 0 || read(fd, &first, 1) != 1) return NULL;
    long result = (long)mmap((void*)address, 4096, PROT_READ, MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd, 0);
    close(fd);
    return result == (long)address ? (const volatile unsigned char*)address : NULL;
}

int main(int argc, char** argv) {
    if (argc != 2) { print(2, "usage: cache_demo NONEMPTY_FILE\n"); return 1; }
    int fd[2];
    struct os_io_stats before, after;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd) || io_stats(&before)) return 2;
    long child = fork();
    if (child < 0) return 3;
    unsigned char value;
    if (!child) {
        close(fd[0]);
        volatile const unsigned char* page = map_first(argv[1]);
        if (!page) exit(4);
        value = page[0];
        if (write(fd[1], &value, 1) != 1 || read(fd[1], &value, 1) != 1) exit(5);
        exit(0);
    }
    // fork 时没有映射。等子进程先缺页，再独立 open、mmap 并首次读取。
    close(fd[1]);
    if (read(fd[0], &value, 1) != 1) return 6;
    volatile const unsigned char* page = map_first(argv[1]);
    if (!page || page[0] != value || io_stats(&after)) return 7;
    if (after.file_fills != before.file_fills + 1 || after.file_hits != before.file_hits + 1) return 8;
    int status;
    if (write(fd[0], &value, 1) != 1 || waitpid(child, &status, 0) != child || status) return 9;
    if (page[0] != value || munmap((void*)page, 4096)) return 10;
    print(1, "file mmap: two independent mappings, one fill, one hit; survives child exit\n");
    return 0;
}
