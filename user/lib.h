#pragma once

#include "../abi.h"
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

static inline long call6(long number, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("int $0x80" : "+a"(number) : "D"(a), "S"(b), "d"(c),
                     "r"(r10), "r"(r8), "r"(r9) : "memory", "cc");
    return number;
}
static inline long call4(long n, long a, long b, long c, long d) { return call6(n, a, b, c, d, 0, 0); }
static inline long call1(long n, long a) { return call4(n, a, 0, 0, 0); }
static inline long open(const char* path, long flags, ...) {
    int mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, int);
        va_end(args);
    }
    return call4(SYS_OPENAT, AT_FDCWD, (uintptr_t)path, flags, mode);
}
static inline long close(long fd) { return call1(SYS_CLOSE, fd); }
static inline long read(long fd, void* data, size_t size) { return call4(SYS_READ, fd, (uintptr_t)data, size, 0); }
static inline long write(long fd, const void* data, size_t size) { return call4(SYS_WRITE, fd, (uintptr_t)data, size, 0); }
static inline int fstat(int fd, struct stat* out) { return (int)call4(SYS_FSTAT, fd, (uintptr_t)out, 0, 0); }
static inline int mkdir(const char* p, unsigned mode) { return (int)call4(SYS_MKDIR, (uintptr_t)p, mode, 0, 0); }
static inline int chdir(const char* p) { return (int)call1(SYS_CHDIR, (uintptr_t)p); }
static inline int unlink(const char* p) { return (int)call1(SYS_UNLINK, (uintptr_t)p); }
static inline int link(const char* old, const char* p) { return (int)call4(SYS_LINK, (uintptr_t)old, (uintptr_t)p, 0, 0); }
static inline int getpid(void) { return (int)call1(SYS_GETPID, 0); }
static inline int gettid(void) { return (int)call1(SYS_GETTID, 0); }
static inline int kill(int pid, int sig) { return (int)call4(SYS_KILL, pid, sig, 0, 0); }
static inline long dup(long fd) { return call1(SYS_DUP, fd); }
static inline long poll(struct os_pollfd* fds, size_t n, int milliseconds) {
    return call4(SYS_POLL, (uintptr_t)fds, n, milliseconds, 0);
}
static inline long io_stats(struct os_io_stats* out) { return call1(SYS_OS_IO_STATS, (uintptr_t)out); }
static inline long task_io(struct os_task_io* rows, size_t cap) {
    return call4(SYS_OS_TASK_IO_SNAPSHOT, (uintptr_t)rows, cap, 0, 0);
}
static inline long fork(void) { return call6(SYS_CLONE, SIGCHLD, 0, 0, 0, 0, 0); }
static inline long waitpid(long pid, int* status, int options) {
    return call4(SYS_WAIT4, pid, (uintptr_t)status, options, 0);
}
static inline long wait(int* status) { return waitpid(-1, status, 0); }
#define WIFEXITED(s) (((s) & 127) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 255)
#define WTERMSIG(s) ((s) & 127)
static inline long pipe(int ends[2]) { return call1(SYS_PIPE, (uintptr_t)ends); }
static inline long socketpair(int family, int type, int protocol, int ends[2]) {
    return call4(SYS_SOCKETPAIR, family, type, protocol, (uintptr_t)ends);
}
static inline long socket(int family, int type, int protocol) { return call4(SYS_SOCKET, family, type, protocol, 0); }
static inline long bind(int fd, const struct os_sockaddr_in* addr, unsigned len) {
    return call4(SYS_BIND, fd, (uintptr_t)addr, len, 0);
}
static inline long listen(int fd, int backlog) { return call4(SYS_LISTEN, fd, backlog, 0, 0); }
static inline long accept(int fd, struct os_sockaddr_in* addr, unsigned* len) {
    return call4(SYS_ACCEPT, fd, (uintptr_t)addr, (uintptr_t)len, 0);
}
static inline long recvfrom(int fd, void* data, size_t size, int flags, struct os_sockaddr_in* addr, unsigned* len) {
    return call6(SYS_RECVFROM, fd, (uintptr_t)data, size, flags, (uintptr_t)addr, (uintptr_t)len);
}
static inline long sendto(int fd, const void* data, size_t size, int flags, const struct os_sockaddr_in* addr, unsigned len) {
    return call6(SYS_SENDTO, fd, (uintptr_t)data, size, flags, (uintptr_t)addr, len);
}
// 演示程序的便捷封装。fd 的建立、绑定和开始监听仍各自走独立的系统调用。
static inline int bound_socket(int type, unsigned port) {
    if (!port || port > 65535) return -1;
    int fd = (int)socket(AF_INET, type, 0);
    if (fd < 0) return -1;
    struct os_sockaddr_in addr = {AF_INET, __builtin_bswap16((uint16_t)port), 0, {0}};
    if (bind(fd, &addr, sizeof(addr)) || (type == SOCK_STREAM && listen(fd, 1))) {
        close(fd);
        return -1;
    }
    return fd;
}
static inline void* mmap(void* addr, size_t len, int prot, int flags, int fd, long off) {
    return (void*)call6(SYS_MMAP, (uintptr_t)addr, len, prot, flags, fd, off);
}
static inline int munmap(void* addr, size_t len) { return (int)call4(SYS_MUNMAP, (uintptr_t)addr, len, 0, 0); }
static inline int brk(void* address) {
    return call1(SYS_BRK, (uintptr_t)address) == (long)address ? 0 : -1;
}
static inline void* sbrk(long increment) {
    long old = call1(SYS_BRK, 0), next;
    if (__builtin_add_overflow(old, increment, &next) || call1(SYS_BRK, next) != next) return (void*)-1;
    return (void*)old;
}
static inline long futex_wait(uint32_t* word, uint32_t expected) {
    long result = call4(SYS_FUTEX, (uintptr_t)word, FUTEX_WAIT_PRIVATE, expected, 0);
    return result == -11 ? 1 : result;
}
static inline long futex_wake(uint32_t* word, uint32_t limit) {
    return call4(SYS_FUTEX, (uintptr_t)word, FUTEX_WAKE_PRIVATE, limit, 0);
}
static inline long execve(const char* path, char* const argv[], char* const envp[]) {
    return call4(SYS_EXECVE, (uintptr_t)path, (uintptr_t)argv, (uintptr_t)envp, 0);
}
static inline long nanosleep(const struct os_timespec* req, struct os_timespec* rem) {
    return call4(SYS_NANOSLEEP, (uintptr_t)req, (uintptr_t)rem, 0, 0);
}
static inline long clock_gettime(int clock, struct os_timespec* ts) {
    return call4(SYS_CLOCK_GETTIME, clock, (uintptr_t)ts, 0, 0);
}
static inline long sleep_ticks(unsigned ticks) {
    uint64_t ns = (uint64_t)ticks * OS_TICK_NS;
    struct os_timespec ts = {(int64_t)(ns / 1000000000), (int64_t)(ns % 1000000000)};
    return nanosleep(&ts, NULL);
}
static inline long uptime_ticks(void) {
    struct os_timespec ts;
    return clock_gettime(CLOCK_MONOTONIC, &ts) ? -1 : (ts.tv_sec * 1000000000 + ts.tv_nsec) / OS_TICK_NS;
}
static inline _Noreturn void _exit(int status) {
    call1(SYS_EXIT_GROUP, status);
    __builtin_unreachable();
}

static inline _Noreturn void exit(int status) { _exit(status); }

static inline size_t length(const char* text) {
    size_t size = 0;
    while (text[size]) ++size;
    return size;
}

static inline int same(const char* left, const char* right) {
    while (*left && *left == *right) { ++left; ++right; }
    return *left == *right;
}

static inline int write_all(long fd, const void* data, size_t size) {
    const char* bytes = data;
    while (size) {
        const long n = write(fd, bytes, size);
        if (n <= 0) return -1;
        bytes += n;
        size -= (size_t)n;
    }
    return 0;
}

static inline int print(long fd, const char* text) { return write_all(fd, text, length(text)); }

static inline int print_uint(long fd, uint64_t value) {
    char data[20];
    size_t i = sizeof(data);
    do {
        data[--i] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    return write_all(fd, data + i, sizeof(data) - i);
}
