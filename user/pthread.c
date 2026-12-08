#include "pthread.h"

struct os_thread {
    struct os_thread* self;
    int live_tid, joining;
    void* mapping;
    size_t size;
    void* (*fn)(void*);
    void* arg;
    void* result;
    int tid;
};

_Noreturn void pthread_exit(void* result) {
    struct os_thread* self = NULL;
    call4(SYS_ARCH_PRCTL, 0x1003, (uintptr_t)&self, 0, 0);
    if (self) __atomic_store_n(&self->result, result, __ATOMIC_RELEASE);
    call1(SYS_EXIT, 0);
    __builtin_unreachable();
}

static void* run(void* p) {
    struct os_thread* self = p;
    pthread_exit(self->fn(self->arg));
}

int pthread_create(pthread_t* out, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
    if (!out || !fn) return 22;
    size_t stack = attr ? attr->stack_size : 16384;
    if (stack < 4096 || stack > SIZE_MAX - 12288) return 22;
    stack = (stack + 4095) & ~(size_t)4095;
    const size_t size = stack + 8192; // 最低一页作 guard，最高一页保存控制块。
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    char* mapping = mmap(NULL, size, PROT_NONE, flags, -1, 0);
    if (mapping == (void*)-1) return 11;
    char* base = mapping + 4096;
    if (munmap(base, size - 4096)) { munmap(mapping, size); return 11; }
    // 其他线程可能抢先占据刚腾出的区间。NOREPLACE 使失败路径只回收自己持有的 guard。
    if (mmap(base, size - 4096, PROT_READ | PROT_WRITE, flags | MAP_FIXED_NOREPLACE, -1, 0) == (void*)-1) {
        munmap(mapping, 4096);
        return 11;
    }
    struct os_thread* t = (void*)(base + stack);
    *t = (struct os_thread){.self=t, .mapping=mapping, .size=size, .fn=fn, .arg=arg};
    const unsigned clone_flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
                           CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
    struct os_start start = {run, t};
    long tid = os_clone_start(clone_flags, t, &t->live_tid, &t->live_tid, t, &start);
    if (tid < 0) { munmap(mapping, size); return 11; }
    t->tid = (int)tid;
    *out = t;
    return 0;
}

int os_thread_tid(pthread_t t) { return t->tid; }

int pthread_join(pthread_t t, void** result) {
    if (!t) return 22;
    if (call1(SYS_GETTID, 0) == t->tid) return 35;
    if (__atomic_exchange_n(&t->joining, 1, __ATOMIC_ACQ_REL)) return 22;
    for (;;) {
        int tid = __atomic_load_n(&t->live_tid, __ATOMIC_ACQUIRE);
        if (!tid) break;
        if (futex_wait((uint32_t*)&t->live_tid, tid) < 0) {
            __atomic_store_n(&t->joining, 0, __ATOMIC_RELEASE);
            return 22;
        }
    }
    if (result) *result = __atomic_load_n(&t->result, __ATOMIC_ACQUIRE);
    if (munmap(t->mapping, t->size)) {
        __atomic_store_n(&t->joining, 0, __ATOMIC_RELEASE);
        return 12;
    }
    return 0;
}
