#pragma once

#include "lib.h"

// 进程内普通非递归 mutex。零初始化即可使用；有线程使用期间须保持映射有效。
// 0：空闲；1：已锁；2：已锁且可能有等待者。状态 2 不是等待者数量。
typedef struct { uint32_t state; } os_mutex;
enum { OS_UNLOCKED, OS_LOCKED, OS_CONTENDED };

static inline int os_mutex_lock(os_mutex* mutex) {
    uint32_t expected = OS_UNLOCKED;
    if (__atomic_compare_exchange_n(&mutex->state, &expected, OS_LOCKED, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
    // 慢路径获得锁后仍保留 CONTENDED，让下次解锁继续叫醒可能剩下的等待者。
    while (__atomic_exchange_n(&mutex->state, OS_CONTENDED, __ATOMIC_ACQUIRE) != OS_UNLOCKED) {
        if (futex_wait(&mutex->state, OS_CONTENDED) < 0) return -1;
    }
    return 0;
}

static inline int os_mutex_unlock(os_mutex* mutex) {
    // 仅由持锁者调用。无竞争时，获取和释放都在用户态完成。
    const uint32_t old = __atomic_exchange_n(&mutex->state, OS_UNLOCKED, __ATOMIC_RELEASE);
    if (old == OS_CONTENDED && futex_wake(&mutex->state, 1) < 0) return -1;
    return 0;
}

// 同一条件变量的等待、通知和谓词检查都持同一把 mutex。零初始化为空链表。
// wait 在返回前重新持锁，调用者用 while 检查谓词。signal/broadcast 不保存通知。
struct os_waiter { struct os_waiter* next; uint32_t notified; };
typedef struct { struct os_waiter* first; } os_cond;

static inline int os_cond_wait(os_cond* cond, os_mutex* mutex) {
    // 持锁登记后才解锁。若通知恰在进入内核前发生，notified 已为 1，WAIT 不会睡过头。
    struct os_waiter self = {cond->first, 0};
    cond->first = &self;
    int result = os_mutex_unlock(mutex);
    while (!result && !__atomic_load_n(&self.notified, __ATOMIC_ACQUIRE)) {
        if (futex_wait(&self.notified, 0) < 0) result = -1;
    }
    // 重新取得谓词锁，确保通知者已经用完栈上的节点，调用者可在锁内重新检查条件。
    if (os_mutex_lock(mutex) < 0) __builtin_trap(); // mutex 存储失效，无法恢复持锁约定
    if (result && !__atomic_load_n(&self.notified, __ATOMIC_RELAXED)) {
        struct os_waiter** link = &cond->first;
        while (*link != &self) link = &(*link)->next;
        *link = self.next;
    }
    return result;
}

static inline int os_cond_signal_locked(os_cond* cond) {
    struct os_waiter* waiter = cond->first;
    if (!waiter) return 0;
    cond->first = waiter->next;
    __atomic_store_n(&waiter->notified, 1, __ATOMIC_RELEASE);
    return futex_wake(&waiter->notified, 1) < 0 ? -1 : 0;
}

static inline int os_cond_broadcast_locked(os_cond* cond) {
    while (cond->first) {
        if (os_cond_signal_locked(cond) < 0) return -1;
    }
    return 0;
}
