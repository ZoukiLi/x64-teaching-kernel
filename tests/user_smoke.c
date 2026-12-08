#include "../user/pthread.h"

static void say(const char* msg) { print(1, msg); }

static void* counter_thread(void* p) {
    volatile long* private = p;
    volatile long* shared = private + 512;
    __atomic_store_n(shared + 1, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(shared + 2, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(private + 1, 1, __ATOMIC_RELAXED);
    }
    return (void*)19;
}

static long futex_call(long operation, uint32_t* word, uint32_t value) {
    return call4(SYS_FUTEX, (uintptr_t)word, operation, value, 0);
}

static void* futex_consumer(void* p) {
    uint32_t* word = p;
    while (__atomic_load_n(word, __ATOMIC_ACQUIRE) == 0) {
        if (futex_call(FUTEX_WAIT_PRIVATE, word, 0) < 0) return (void*)73;
    }
    return (void*)71;
}

static pthread_t start_consumer(uint32_t* word) {
    pthread_t thread;
    return pthread_create(&thread, NULL, futex_consumer, word) ? NULL : thread;
}

static int join_with_status(pthread_t thread, int expected) {
    void* status = NULL;
    return pthread_join(thread, &status) == 0 && (intptr_t)status == expected;
}

static int see_futex_waiters(pthread_t first, pthread_t second) {
    struct os_task_info rows[OS_TASK_LIMIT];
    for (int attempt = 0; attempt < 20; ++attempt) {
        const long count = call4(SYS_OS_TASK_SNAPSHOT, (uintptr_t)rows, OS_TASK_LIMIT, 0, 0);
        if (count < 0 || count > OS_TASK_LIMIT) return 0;
        int found_first = 0, found_second = second == 0;
        for (long i = 0; i < count; ++i) {
            if (rows[i].pid != 1 || rows[i].state != OS_TASK_WAIT_FUTEX ||
                rows[i].cpu < 0 || rows[i].cycles == 0 || rows[i].name[0] != 'k') continue;
            if (rows[i].tid == (unsigned)os_thread_tid(first)) found_first = 1;
            if (second && rows[i].tid == (unsigned)os_thread_tid(second)) found_second = 1;
        }
        if (found_first && found_second) return 1;
        sleep_ticks(1);
    }
    return 0;
}

static int futex_and_snapshot(void) {
    const uintptr_t address = 0x100000200000;
    uint32_t* word = (uint32_t*)(long)mmap((void*)(address), 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if ((uintptr_t)word != address ||
        futex_call(FUTEX_WAIT_PRIVATE, word, 1) != -11 ||
        futex_call(FUTEX_WAIT_PRIVATE, (uint32_t*)(address + 1), 0) != -1 ||
        futex_call(FUTEX_WAKE_PRIVATE, (uint32_t*)1, 1) != -1 ||
        call4(SYS_OS_TASK_SNAPSHOT, 1, 1, 0, 0) != -1 ||
        call4(SYS_OS_TASK_SNAPSHOT, 0, OS_TASK_LIMIT + 1, 0, 0) != -1) return 50;

    pthread_t first = start_consumer(word);
    pthread_t second = start_consumer(word);
    if (!first || !second || !see_futex_waiters(first, second)) return 51;
    const long pid = fork();
    // 即使父子进程里的虚拟地址和物理页都相同，私有 futex 的等待键也不同。
    if (pid == 0) {
        exit(futex_call(FUTEX_WAKE_PRIVATE, word, 2) == 0 ? 0 : 54);
        __builtin_unreachable();
    }
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status || !see_futex_waiters(first, second) ||
        futex_call(FUTEX_WAKE_PRIVATE, word, 0) != 0) return 52;
    __atomic_store_n(word, 1, __ATOMIC_RELEASE);
    if (futex_call(FUTEX_WAKE_PRIVATE, word, 1) != 1 || futex_call(FUTEX_WAKE_PRIVATE, word, 2) != 1 ||
        !join_with_status(first, 71) || !join_with_status(second, 71) ||
        futex_call(FUTEX_WAKE_PRIVATE, word, 2) != 0) return 53;

    __atomic_store_n(word, 0, __ATOMIC_RELAXED);
    pthread_t cancelled = start_consumer(word);
    if (!cancelled || !see_futex_waiters(cancelled, 0) ||
        call4(SYS_MUNMAP, address, 4096, 0, 0) != 0 || !join_with_status(cancelled, 73)) return 55;
    say("futex wait, bounded wake, address-space isolation and snapshot ok\n");
    return 0;
}

static long fd_io(long operation, long fd, const void* data, long count) {
    return call4(operation, fd, (uintptr_t)data, count, 0);
}

static int child_waits_for_io(long pid) {
    static struct os_task_info rows[OS_TASK_LIMIT];
    for (int attempt = 0; attempt < 40; ++attempt) {
        long count = call4(SYS_OS_TASK_SNAPSHOT, (uintptr_t)rows, OS_TASK_LIMIT, 0, 0);
        for (long i = 0; i < count; ++i)
            if (rows[i].pid == pid && rows[i].state == OS_TASK_WAIT_IO) return 1;
        sleep_ticks(1);
    }
    return 0;
}

static int socketpair_blocking(void) {
    static char buffer[512];
    for (int full = 0; full <= 1; ++full) {
        int fd[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd)) return 81;
        if (full && fd_io(SYS_WRITE, fd[1], buffer, sizeof(buffer)) != sizeof(buffer)) return 82;
        long pid = fork();
        if (!pid) {
            char c = 'Z';
            call1(SYS_CLOSE, fd[0]);
            long n = fd_io(full ? SYS_WRITE : SYS_READ, fd[1], &c, 1);
            static struct os_task_io rows[OS_TASK_LIMIT];
            long count = call4(SYS_OS_TASK_IO_SNAPSHOT, (uintptr_t)rows, OS_TASK_LIMIT, 0, 0);
            long self = call1(SYS_GETPID, 0);
            int counted = 0;
            for (long i = 0; i < count; ++i)
                if (rows[i].task.pid == self && rows[i].blocks && rows[i].wakes == rows[i].blocks)
                    counted = 1;
            exit(n == 1 && c == 'Z' && counted ? 0 : 83);
            __builtin_unreachable();
        }
        call1(SYS_CLOSE, fd[1]);
        if (pid < 0 || !child_waits_for_io(pid)) return 84;
        // 先从快照确认子进程已睡眠，再制造可读 / 可写条件。
        if (full) {
            if (fd_io(SYS_READ, fd[0], buffer, sizeof(buffer)) != sizeof(buffer)) return 85;
        } else if (fd_io(SYS_WRITE, fd[0], "Z", 1) != 1) return 86;
        int status = -1;
        if (waitpid(pid, &status, 0) != pid || status) return 87;
        char c = '\0';
        if (full && (fd_io(SYS_READ, fd[0], &c, 1) != 1 || c != 'Z')) return 88;
        if (fd_io(SYS_READ, fd[0], &c, 1) != 0 || call1(SYS_CLOSE, fd[0])) return 89;
    }
    say("socketpair blocked reader and writer wakeups ok\n");
    return 0;
}

static int files_and_pipe(void) {
    if (call1(SYS_MKDIR, (uintptr_t)"/sandbox") || call1(SYS_CHDIR, (uintptr_t)"/sandbox")) return 20;
    long fd = open("sample", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || fd_io(SYS_WRITE, fd, "ABC", 3) != 3 || call1(SYS_CLOSE, fd)) return 21;
    fd = open("sample", O_RDONLY);
    if (fd < 0 || fd_io(SYS_READ, fd, (const void*)1, 1) != -1) return 22;
    char character = '\0';
    long pid = fork();
    if (!pid) _exit(fd_io(SYS_READ, fd, &character, 1) == 1 && character == 'A' ? 0 : 23);
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0 ||
        fd_io(SYS_READ, fd, &character, 1) != 1 || character != 'B') return 24;
    const long alias = call1(SYS_DUP, fd);
    if (alias < 0 || call1(SYS_UNLINK, (uintptr_t)"sample") || call1(SYS_CLOSE, fd) ||
        fd_io(SYS_READ, alias, &character, 1) != 1 || character != 'C' || call1(SYS_CLOSE, alias)) return 25;
    if (call1(SYS_CHDIR, (uintptr_t)"/") || call1(SYS_UNLINK, (uintptr_t)"sandbox")) return 26;

    int ends[2];
    if (call1(SYS_PIPE, (uintptr_t)ends)) return 27;
    pid = fork();
    if (!pid) {
        if (call1(SYS_CLOSE, ends[0]) || sleep_ticks(2) ||
            fd_io(SYS_WRITE, ends[1], "Z", 1) != 1 || call1(SYS_CLOSE, ends[1])) return 28;
        return 0;
    }
    if (pid < 0 || call1(SYS_CLOSE, ends[1]) || fd_io(SYS_READ, ends[0], &character, 1) != 1 ||
        character != 'Z' || fd_io(SYS_READ, ends[0], &character, 1) != 0 || call1(SYS_CLOSE, ends[0]) ||
        waitpid(pid, &status, 0) != pid || status != 0) return 29;
    say("shared file offsets and blocking pipe ok\n");
    return socketpair_blocking();
}

static int vma_ranges(void) {
    const uintptr_t start = 0x100000200000, page = 4096, size = 512 * page;
    const uintptr_t islands = start + size + page;
    const int rw = PROT_READ | PROT_WRITE;
    volatile unsigned char* data = (void*)start;
    if ((long)mmap((void*)(start), size, rw, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (long)start) return 100;
    data[0] = 11;
    data[size - 1] = 22;

    // 填满区间表，刻意保留页间空洞，避免相邻 VMA 自动合并。
    unsigned count = 0;
    for (; count < 300; ++count) {
        uintptr_t addr = islands + 2 * page * count;
        if ((long)mmap((void*)(addr), page, rw, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (long)addr) break;
    }
    if (count < 48 || count == 300) return 101;
    // 表满时补上前两个小区间之间的空洞：三段合一，腾出的名额可再建一个区间。
    const uintptr_t spare = islands + 2 * count * page;
    if ((long)mmap((void*)(islands + page), page, rw, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (long)(islands + page) ||
        (long)mmap((void*)(spare), page, rw, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (long)spare ||
        call4(SYS_MUNMAP, spare, page, 0, 0) || call4(SYS_MUNMAP, islands + page, page, 0, 0)) return 101;
    // 从中间打洞需要一个额外的 VMA。容量不足时连原页的内容也必须保留。
    data[page] = 33;
    if (call4(SYS_MUNMAP, start + page, page, 0, 0) != -1 || data[page] != 33) return 102;
    for (unsigned i = 0; i < count; i += 2) {
        if (call4(SYS_MUNMAP, islands + 2 * page * i, page, 0, 0)) return 103;
    }
    for (unsigned i = 1; i < count; i += 2) {
        volatile unsigned char* kept = (void*)(islands + 2 * page * i);
        *kept = (unsigned char)i;
        if (*kept != (unsigned char)i) return 104;
    }
    if (call4(SYS_MUNMAP, start + page, page, 0, 0) ||
        (long)mmap((void*)(start + page), 2 * page, rw, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != -1) return 105;
    long pid = fork();
    if (!pid) { exit(data[page]); __builtin_unreachable(); }
    int status = -1;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || WTERMSIG(status) != 11) return 106;
    if ((long)mmap((void*)(start + page), page, rw, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (long)(start + page) ||
        data[page] || data[0] != 11 || data[size - 1] != 22 ||
        call4(SYS_MUNMAP, start, size + (2 * count + 1) * page, 0, 0)) return 107;
    say("VMA sparse range, capacity, split and remap ok\n");
    return 0;
}

static int readonly_file_mapping(void) {
    const char* path = "/mapping-test";
    const uintptr_t address = 0x100000200000;
    const size_t page = 4096;
    volatile unsigned char* mapped = (void*)address;
    const long fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0 || (long)mmap((void*)(address), 4 * page, PROT_READ, MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd, 0) != (long)address ||
        (long)mmap((void*)(address), page, PROT_READ, MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd, 0) != -1) return 60;

    // 映射空文件，再写入三页：首字节依次为 A、Q、Z，第四页在 EOF 之后。
    static const char chunk[1024] = {'A'};
    for (size_t i = 0; i < page; i += sizeof(chunk)) {
        if (fd_io(SYS_WRITE, fd, chunk, sizeof(chunk)) != sizeof(chunk)) return 61;
    }
    static const char second_page[1024] = {'Q', 'R'};
    static const char zeros[1024] = {0};
    if (fd_io(SYS_WRITE, fd, second_page, sizeof(second_page)) != sizeof(second_page)) return 61;
    for (size_t i = sizeof(second_page); i < page; i += sizeof(zeros)) {
        if (fd_io(SYS_WRITE, fd, zeros, sizeof(zeros)) != sizeof(zeros)) return 61;
    }
    if (fd_io(SYS_WRITE, fd, "Z", 1) != 1 || call1(SYS_CLOSE, fd) ||
        call1(SYS_UNLINK, (uintptr_t)path)) return 62;
    // 重新使用原来的 fd 编号。旧映射仍然引用被删名的旧文件。
    const long other = open(path, O_CREAT | O_WRONLY, 0644);
    if (other != fd || fd_io(SYS_WRITE, other, "X", 1) != 1 ||
        (long)mmap((void*)(address + 4 * page), page, PROT_READ, MAP_PRIVATE | MAP_FIXED_NOREPLACE, other, 0) != -1) return 63;

    int status = -1;
    long pid = fork();
    if (!pid) _exit(mapped[page] == 'Q' && mapped[page + 1] == 'R' && mapped[page + 2] == 0 ? 0 : 64);
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status || mapped[0] != 'A') return 65;

    // 子进程挖掉第二页。右半段首次缺页须从文件偏移 8192 读到 Z。
    pid = fork();
    if (!pid) {
        const int ok = call4(SYS_MUNMAP, address + page, page, 0, 0) == 0 &&
                       mapped[2 * page] == 'Z' && mapped[2 * page + 1] == 0;
        exit(ok ? 0 : 109);
        __builtin_unreachable();
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status) return 109;

    pid = fork();
    if (!pid) { mapped[0] = 'Z'; return 66; }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || WTERMSIG(status) != 11 ||
        call4(SYS_MUNMAP, address, page, 0, 0) || mapped[page] != 'Q' || mapped[2 * page - 1] != 0) return 67;

    pid = fork();
    if (!pid) return mapped[3 * page];  // 整页位于 EOF 之后，现有缺页失败路径应终止子进程。
    if (pid < 0 || waitpid(pid, &status, 0) != pid || WTERMSIG(status) != 11 ||
        call4(SYS_MUNMAP, address + page, 3 * page, 0, 0) || call1(SYS_CLOSE, other) ||
        call1(SYS_UNLINK, (uintptr_t)path)) return 68;
    say("readonly file mmap after close, lazy fork and EOF ok\n");
    // 已装入的页仍持有旧版本。新缺页会看到 write/truncate 后的内容。
    long file = open(path, O_CREAT | O_RDWR, 0644);
    if (file < 0 || fd_io(SYS_WRITE, file, "A", 1) != 1 ||
        (long)mmap((void*)(address), page, PROT_READ, MAP_PRIVATE | MAP_FIXED_NOREPLACE, file, 0) != (long)address || mapped[0] != 'A') return 90;
    long writer = open(path, O_RDWR);
    if (writer < 0 || fd_io(SYS_WRITE, writer, "B", 1) != 1 ||
        (long)mmap((void*)(address + page), page, PROT_READ, MAP_PRIVATE | MAP_FIXED_NOREPLACE, file, 0) != (long)(address + page) ||
        mapped[page] != 'B' || mapped[0] != 'A' || call1(SYS_CLOSE, writer)) return 91;
    writer = open(path, O_RDWR | O_TRUNC);
    if (writer < 0 || fd_io(SYS_WRITE, writer, "C", 1) != 1 ||
        (long)mmap((void*)(address + 2 * page), page, PROT_READ, MAP_PRIVATE | MAP_FIXED_NOREPLACE, file, 0) != (long)(address + 2 * page) ||
        mapped[2 * page] != 'C' || mapped[page] != 'B' || mapped[0] != 'A') return 92;
    if (call1(SYS_CLOSE, writer) || call1(SYS_CLOSE, file) || call1(SYS_UNLINK, (uintptr_t)path) ||
        call4(SYS_MUNMAP, address, 3 * page, 0, 0)) return 93;
    say("file page index invalidation and mapping lifetime ok\n");
    return 0;
}

int clone_test(void);
int main(int argc, char** argv, char** envp) {
    if (argc == 2 && same(argv[0], "clone-exec"))
        return !envp || !envp[0] || !same(envp[0], "OS_TEST=exec") || envp[1] || close(argv[1][0] - '0');
    if (call1(SYS_GETPID, 0) != 1) return 1;
    say("hello from GCC user mode\n");
    const int cloned = clone_test();
    if (cloned) return cloned;
    const int vma_status = vma_ranges();
    if (vma_status) return vma_status;

    volatile unsigned char* heap = (unsigned char*)sbrk(12288);
    if (heap == (void*)-1 || heap[8192] != 0) return 30;
    heap[8192] = 17;
    if (sbrk(-12288) != (void*)(heap + 12288) ||
        sbrk(12288) != (void*)heap || heap[8192] != 0 ||
        sbrk(-12288) != (void*)(heap + 12288)) return 31;

    const uintptr_t low = 0x100000200000;
    volatile long* private = (long*)(long)mmap((void*)(low), 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    volatile long* shared = (long*)(long)mmap((void*)(low + 4096), 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if ((uintptr_t)private != low || (uintptr_t)shared != low + 4096 || *private != 0) return 2;
    *private = 17;

    long pid = fork();
    if (pid == 0) {
        if (*private != 17 || *shared != 0 || call1(SYS_GETPID, 0) == 1) return 3;
        *private = 23;
        *shared = 31;
        return 42;
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status != (42 << 8) || *private != 17 || *shared != 31) return 4;

    pid = fork();
    if (pid == 0) {
        if (call4(SYS_MUNMAP, low, 4096, 0, 0) != 0) return 5;
        *private = 99;  // 未映射写应只杀死子进程。
        return 6;
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || WTERMSIG(status) != 11 || *private != 17) return 7;

    pid = fork();
    if (pid == 0) {
        __atomic_store_n(shared, 77, __ATOMIC_RELEASE);
        sleep_ticks(30);
        return 8;
    }
    if (pid < 0) return 9;
    while (__atomic_load_n(shared, __ATOMIC_ACQUIRE) != 77) sleep_ticks(1);
    if (call4(SYS_KILL, pid, SIGKILL, 0, 0) != 0 || waitpid(pid, &status, 0) != pid || WTERMSIG(status) != SIGKILL) return 10;
    pthread_t worker;
    if (pthread_create(&worker, NULL, counter_thread, (void*)private)) return 12;
    while (!__atomic_load_n(shared + 1, __ATOMIC_ACQUIRE)) sleep_ticks(1);
    pid = fork();
    if (pid == 0) {
        const long snapshot = __atomic_load_n(private + 1, __ATOMIC_RELAXED);
        sleep_ticks(3);
        return __atomic_load_n(private + 1, __ATOMIC_RELAXED) == snapshot ? 43 : 13;
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status != (43 << 8)) return 14;
    __atomic_store_n(shared + 2, 1, __ATOMIC_RELEASE);
    if (!join_with_status(worker, 19) || private[1] <= 0) return 15;
    say("multithreaded fork snapshot and join ok\n");
    if (call4(SYS_MUNMAP, low, 8192, 0, 0) != 0 || wait(&status) != -1) return 11;
    say("fork, wait, private COW and shared mmap ok\n");
    const int futex_status = futex_and_snapshot();
    if (futex_status) return futex_status;
    const int mapping_status = readonly_file_mapping();
    if (mapping_status) return mapping_status;
    return files_and_pipe();
}
