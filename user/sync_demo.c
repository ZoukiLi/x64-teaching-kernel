#include "sync.h"

#include "pthread.h"
enum { workers = 3, increments = 256 };
struct demo_state {
    os_mutex mutex;
    os_cond items_available;
    unsigned counter, waiting, items, consumed, empty_wakes;
};

static int join_all(pthread_t tids[]) {
    for (unsigned i = 0; i < workers; ++i) {
        void* status;
        if (pthread_join(tids[i], &status) || status) return -1;
    }
    return 0;
}

static void* increment(void* argument) {
    struct demo_state* state = argument;
    for (unsigned i = 0; i < increments; ++i) {
        if (os_mutex_lock(&state->mutex)) return (void*)1;
        ++state->counter; // 普通变量，由 state->mutex 串行保护。
        if (os_mutex_unlock(&state->mutex)) return (void*)1;
    }
    return 0;
}

static int all_blocked(pthread_t tids[]) {
    static struct os_task_info rows[OS_TASK_LIMIT];
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        long n = call4(SYS_OS_TASK_SNAPSHOT, (uintptr_t)rows, OS_TASK_LIMIT, 0, 0);
        if (n < 0) return 0;
        unsigned blocked = 0;
        for (long i = 0; i < n; ++i)
            for (unsigned j = 0; j < workers; ++j)
                if (rows[i].tid == (unsigned)os_thread_tid(tids[j]) && rows[i].state == OS_TASK_WAIT_FUTEX) ++blocked;
        if (blocked == workers) return 1;
        sleep_ticks(1);
    }
    return 0;
}

static void* consume(void* argument) {
    struct demo_state* state = argument;
    if (os_mutex_lock(&state->mutex)) return (void*)1;
    ++state->waiting;
    while (!state->items) {
        if (os_cond_wait(&state->items_available, &state->mutex)) {
            os_mutex_unlock(&state->mutex);
            return (void*)1;
        }
        if (!state->items) ++state->empty_wakes;
    }
    --state->waiting;
    --state->items;
    ++state->consumed;
    return (void*)(intptr_t)os_mutex_unlock(&state->mutex);
}

// 返回成功时仍持锁，生产者可以直接改谓词、发通知。
static int await_value(struct demo_state* state, unsigned* value, unsigned target) {
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        if (os_mutex_lock(&state->mutex)) return -1;
        if (*value == target) return 0;
        if (os_mutex_unlock(&state->mutex)) return -1;
        sleep_ticks(1);
    }
    return -1;
}

static int fail_at(unsigned line) {
    print(2, "sync_demo: check failed at line ");
    print_uint(2, line);
    print(2, "\n");
    return 1;
}

int main(void) {
    struct demo_state state = {0};
    pthread_t tids[workers];
    // 主线程先持锁，检查三个竞争者确实进了 futex 睡眠，再让它们轮流计数。
    if (os_mutex_lock(&state.mutex)) return fail_at(__LINE__);
    for (unsigned i = 0; i < workers; ++i)
        if (pthread_create(&tids[i], NULL, increment, &state)) return fail_at(__LINE__);
    if (!all_blocked(tids) || os_mutex_unlock(&state.mutex) || join_all(tids) ||
        state.counter != workers * increments) return fail_at(__LINE__);
    print(1, "mutex: 3 blocked, counter=768\n");

    for (unsigned i = 0; i < workers; ++i)
        if (pthread_create(&tids[i], NULL, consume, &state)) return fail_at(__LINE__);
    if (await_value(&state, &state.waiting, workers) || !all_blocked(tids)) return fail_at(__LINE__);
    // 先只通知、不生产。等待者应重新检查谓词并回到等待队列。
    if (os_cond_signal_locked(&state.items_available) || os_mutex_unlock(&state.mutex)) return fail_at(__LINE__);
    if (await_value(&state, &state.empty_wakes, 1)) return fail_at(__LINE__);
    state.items = 1;
    if (os_cond_signal_locked(&state.items_available) || os_mutex_unlock(&state.mutex)) return fail_at(__LINE__);

    if (await_value(&state, &state.consumed, 1)) return fail_at(__LINE__);
    if (state.items || state.waiting != workers - 1) return fail_at(__LINE__);
    state.items = workers - 1;
    if (os_cond_broadcast_locked(&state.items_available) || os_mutex_unlock(&state.mutex)) return fail_at(__LINE__);
    if (join_all(tids) || state.items || state.waiting || state.consumed != workers ||
        state.empty_wakes != 1) return fail_at(__LINE__);
    return print(1, "cond: predicate rechecked, signal=1, broadcast=2\n");
}
