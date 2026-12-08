#pragma once

// x86-64 Linux 调用号与参数顺序；教学内核保留 int 0x80 入口。
#define SYS_READ 0
#define SYS_WRITE 1
#define SYS_CLOSE 3
#define SYS_FSTAT 5
#define SYS_POLL 7
#define SYS_MMAP 9
#define SYS_MUNMAP 11
#define SYS_BRK 12
#define SYS_PIPE 22
#define SYS_DUP 32
#define SYS_NANOSLEEP 35
#define SYS_GETPID 39
#define SYS_SOCKET 41
#define SYS_ACCEPT 43
#define SYS_SENDTO 44
#define SYS_RECVFROM 45
#define SYS_BIND 49
#define SYS_LISTEN 50
#define SYS_SOCKETPAIR 53
#define SYS_CLONE 56
#define SYS_EXECVE 59
#define SYS_EXIT 60
#define SYS_WAIT4 61
#define SYS_KILL 62
#define SYS_CHDIR 80
#define SYS_MKDIR 83
#define SYS_LINK 86
#define SYS_UNLINK 87
#define SYS_ARCH_PRCTL 158
#define SYS_GETTID 186
#define SYS_FUTEX 202
#define SYS_CLOCK_GETTIME 228
#define SYS_EXIT_GROUP 231
#define SYS_OPENAT 257
#define SYS_OS_TASK_SNAPSHOT 1024
#define SYS_OS_IO_STATS 1025
#define SYS_OS_TASK_IO_SNAPSHOT 1026

#define SIGCHLD 17
#define SIGKILL 9
#define CLONE_VM 0x100
#define CLONE_FS 0x200
#define CLONE_FILES 0x400
#define CLONE_SIGHAND 0x800
#define CLONE_THREAD 0x10000
#define CLONE_SETTLS 0x80000
#define CLONE_PARENT_SETTID 0x100000
#define CLONE_CHILD_CLEARTID 0x200000
#define FUTEX_WAIT_PRIVATE 128
#define FUTEX_WAKE_PRIVATE 129
#define AT_FDCWD (-100)
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2
#define O_CREAT 64
#define O_TRUNC 512
#define O_APPEND 1024
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 32
#define MAP_FIXED_NOREPLACE 0x100000
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define AF_UNIX 1
#define AF_INET 2
#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define CLOCK_MONOTONIC 1
#define OS_TICK_NS 8000000

#ifndef __ASSEMBLER__
#include <stdint.h>

#define OS_TASK_LIMIT 64
#define OS_FD_LIMIT 16
#define OS_POLLIN 1
#define OS_POLLERR 8
#define OS_POLLHUP 16
#define OS_POLLNVAL 32
struct os_timespec { int64_t tv_sec, tv_nsec; };
struct os_sockaddr_in { uint16_t family, port; uint32_t addr; unsigned char zero[8]; };
struct os_pollfd { int fd; int16_t events, revents; };
// Linux x86-64 stat 布局。教学文件系统仅维护下列字段中的一部分。
struct stat {
    uint64_t st_dev, st_ino, st_nlink;
    uint32_t st_mode, st_uid, st_gid, pad;
    uint64_t st_rdev;
    int64_t st_size, st_blksize, st_blocks;
    struct os_timespec st_atim, st_mtim, st_ctim;
    int64_t reserved[3];
};
struct os_io_stats {
    uint64_t file_fills, file_hits;
    uint64_t rx_interrupts, rx_batches, rx_empty, rx_frames, rx_max_batch, rx_budget;
};

#define OS_UDP_PAYLOAD 512

enum os_task_state {
    OS_TASK_READY,
    OS_TASK_RUNNING,
    OS_TASK_WAIT_CHILD,
    OS_TASK_WAIT_SLEEP,
    OS_TASK_WAIT_IO,
    OS_TASK_WAIT_FUTEX,
    OS_TASK_WAITING,
};

struct os_task_info {
    uint64_t cycles;
    uint32_t pid, tid;
    int32_t cpu;  // 最近一次派发的 CPU，-1 表示还未运行。
    uint32_t state;
    char name[16];
};
struct os_task_io { struct os_task_info task; uint64_t blocks, wakes; };
#endif
