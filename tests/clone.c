#include "../user/pthread.h"

struct probe { int fd, parent; uint32_t word; int observed; };

static void* change_resources(void* arg) {
    struct probe* p = arg;
    long tid = call1(SYS_GETTID, 0);
    if (tid != call1(SYS_GETPID, 0) || tid == p->parent || close(p->fd) ||
        call1(SYS_CHDIR, (uintptr_t)"/clone-dir")) return (void*)1;
    p->observed = 42;
    return NULL;
}

static void* wait_in_peer_group(void* arg) {
    struct probe* p = arg;
    return (void*)(intptr_t)futex_wait(&p->word, 0);
}

static void* replace_image(void* arg) {
    struct probe* p = arg;
    char fd[] = {(char)('0' + p->fd), 0};
    char* argv[] = {"clone-exec", fd, NULL};
    char* env[] = {"OS_TEST=exec", NULL};
    execve("/kernel-smoke", argv, env);
    return (void*)1;
}

static void* explicit_exit(void* p) {
    uintptr_t self;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(self));
    pthread_exit(self && call1(SYS_GETTID, 0) != call1(SYS_GETPID, 0) ? p : NULL);
}

static void* hit_guard(void* unused) {
    (void)unused;
    uintptr_t top;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(top));
    *(volatile char*)(top - 16384 - 1) = 1;
    return NULL;
}

int clone_test(void) {
    const size_t size = 16384;
    char* stack = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == (void*)-1 || call4(SYS_MKDIR, (uintptr_t)"/clone-dir", 0755, 0, 0)) return 111;
    int marker = open("/clone-dir/marker", O_CREAT | O_RDWR, 0644);
    if (marker < 0 || close(marker)) return 112;
    struct probe p = {.parent=(int)call1(SYS_GETPID, 0)};
    struct os_start start = {change_resources, &p};
    int status;
    // 八种组合分别检查数据是否可见、close 是否传播、chdir 是否传播。
    for (unsigned mask = 0; mask < 8; ++mask) {
        unsigned flags = SIGCHLD | (mask & 1 ? CLONE_VM : 0) |
                         (mask & 2 ? CLONE_FILES : 0) | (mask & 4 ? CLONE_FS : 0);
        p.fd = open("/kernel-smoke", O_RDONLY);
        p.observed = 0;
        long child = os_clone_start(flags, stack + size, NULL, NULL, NULL, &start);
        if (child < 0 || waitpid(child, &status, 0) != child || status) return 113;
        if (p.observed != (mask & 1 ? 42 : 0) || (close(p.fd) < 0) != !!(mask & 2)) return 114;
        marker = open("marker", O_RDONLY);
        if ((marker >= 0) != !!(mask & 4)) return 115;
        if (marker >= 0) close(marker);
        if (call1(SYS_CHDIR, (uintptr_t)"/")) return 116;
    }
    start.fn = wait_in_peer_group;
    long child = os_clone_start(CLONE_VM | SIGCHLD, stack + size, NULL, NULL, NULL, &start);
    int woken = 0;
    for (int i = 0; child > 0 && i < 50 && !woken; ++i) {
        sleep_ticks(1);
        woken = (int)futex_wake(&p.word, 1);
    }
    if (woken != 1 || waitpid(child, &status, 0) != child || status) return 117;
    p.fd = open("/kernel-smoke", O_RDONLY);
    start.fn = replace_image;
    child = os_clone_start(CLONE_VM | CLONE_FILES | SIGCHLD, stack + size, NULL, NULL, NULL, &start);
    if (child < 0 || waitpid(child, &status, 0) != child || status || close(p.fd) ||
        munmap(stack, size)) return 118;
    if (call6(SYS_CLONE, CLONE_THREAD, 0, 0, 0, 0, 0) >= 0 ||
        call6(SYS_CLONE, CLONE_PARENT_SETTID | SIGCHLD, 0, 1, 0, 0, 0) >= 0) return 119;
    pthread_t th;
    void* result = NULL;
    if (pthread_create(&th, NULL, explicit_exit, &p) || pthread_join(th, &result) || result != &p) return 120;
    if (call1(SYS_UNLINK, (uintptr_t)"/clone-dir/marker") || call1(SYS_UNLINK, (uintptr_t)"/clone-dir")) return 121;
    child = fork();
    if (!child) {
        if (pthread_create(&th, NULL, hit_guard, NULL)) _exit(1);
        pthread_join(th, NULL);
        _exit(2);
    }
    if (child < 0 || waitpid(child, &status, 0) != child || WTERMSIG(status) != 11) return 122;
    print(1, "clone: 8 sharing combinations, cross-group futex, exec unshare, TLS and join ok\n");
    return 0;
}
