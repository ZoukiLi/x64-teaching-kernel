#pragma once

#include <stdint.h>

namespace kernel {

inline void irq_restore(bool enabled) {
    if (enabled) asm volatile("sti" : : : "memory");
}

inline bool irq_save() {
    uint64_t flags;
    asm volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    return (flags & 0x200) != 0;
}

// 从选择当前 CPU 到用完它的本地缓存，避免时钟中断迁走执行流。
class IrqScope {
public:
    IrqScope() : enabled_(irq_save()) {}
    ~IrqScope() { irq_restore(enabled_); }
    IrqScope(const IrqScope&) = delete;
private:
    bool enabled_;
};

class SpinLock {
public:
    void lock() {
        // TTAS：争用时先普通读，看到空闲才用原子交换请求缓存行的写所有权。
        for (;;) {
            if (!__atomic_exchange_n(&locked_, true, __ATOMIC_ACQUIRE)) return;
            while (__atomic_load_n(&locked_, __ATOMIC_RELAXED)) asm volatile("pause");
        }
    }

    void unlock() { __atomic_store_n(&locked_, false, __ATOMIC_RELEASE); }

private:
    bool locked_{};
};

class IrqGuard {
public:
    // 对应 Linux spin_lock_irqsave：阻止本核中断在临界区内再次取同一把锁。
    explicit IrqGuard(SpinLock& lock) : lock_(lock), enabled_(irq_save()) { lock_.lock(); }
    ~IrqGuard() { lock_.unlock(); irq_restore(enabled_); }
    IrqGuard(const IrqGuard&) = delete;

private:
    SpinLock& lock_;
    bool enabled_;
};

} // namespace kernel
