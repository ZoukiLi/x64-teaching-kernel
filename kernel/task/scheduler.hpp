#pragma once

#include "abi.h"
#include "am/am.hpp"
#include "kernel/sync.hpp"
#include "kernel/fs/file.hpp"

namespace kernel {

struct ThreadGroup;
struct Semaphore;

enum class State { parked, ready, running, waiting, dead };
enum class Request { none, wait, exit };
enum class WaitReason { none, child, sleep, io, futex };

struct Task {
    am::Context context;
    void* stack;
    void (*entry)(void*);
    void* argument;
    ThreadGroup* group; // 用户线程组；内核任务为空。
    files::Table files;
    unsigned tid;
    uintptr_t clear_child_tid, user_fs_base;
    State state;
    Request request;
    Semaphore* semaphore;
    Task* next_waiter;
    uint64_t weight, runtime, vruntime, ticket;
    int32_t last_cpu;
    unsigned id, slot;
    unsigned thread_index;
    WaitReason wait_reason;
    uintptr_t wait_address;
    const void* poll_channels[OS_FD_LIMIT];
    size_t poll_count;
    uint64_t poll_deadline, io_blocks, io_wakes;
    uint64_t wait_value;
};

struct Semaphore {
    unsigned permits;
    unsigned blocks;
    Task* first;
    Task* last;
};

// Scheduler mutations run on the trap path or under this IRQ-safe lock.
extern SpinLock schedule_lock;
Task* create_task(uint64_t weight = 1024);
void discard_task(Task& task);
Task* create_thread(void (*entry)(void*), void* argument, uint64_t weight = 1024);
uintptr_t stack_top(const Task& task);
Task* current_task();
void ready(Task& task, bool waking = true);
void save_context(const am::Context& context);
am::Context* select_next();
void stop(Task& task);
void finish_request(Task& task);
void down_or_block(Semaphore& semaphore, Task& task);
void up(Semaphore& semaphore);
void down(Semaphore& semaphore);
void wake_channel(const void* channel);
void wake(Task& task);
os_task_state task_status(const Task& task);
[[noreturn]] void thread_exit();
[[noreturn]] void run_cpu();

} // namespace kernel
