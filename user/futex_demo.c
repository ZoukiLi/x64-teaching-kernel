#include "lib.h"

#include "pthread.h"

struct message {
    uint32_t ready;
    uint32_t value;
};

static void* consume(void* argument) {
    struct message* msg = argument;
    // ready 已经置位时直接从用户态读取。否则在内核再次比较，再决定是否睡眠。
    while (__atomic_load_n(&msg->ready, __ATOMIC_ACQUIRE) == 0) {
        if (futex_wait(&msg->ready, 0) < 0) return (void*)1;
    }
    return (void*)(intptr_t)(print(1, "consumer received ") || print_uint(1, msg->value) || print(1, "\n"));
}

int main(void) {
    struct message msg = {0, 0};
    pthread_t thread;
    if (pthread_create(&thread, NULL, consume, &msg)) return 1;

    // 先写数据，再发布状态，最后让等在这个地址上的线程变为可运行。
    msg.value = 42;
    __atomic_store_n(&msg.ready, 1, __ATOMIC_RELEASE);
    if (futex_wake(&msg.ready, 1) < 0) return 1;

    void* status;
    return pthread_join(thread, &status) || status;
}
