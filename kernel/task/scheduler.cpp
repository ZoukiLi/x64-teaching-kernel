#include "scheduler.hpp"
#include "kernel/mm/pmm.hpp"
#include <new>

namespace kernel {
namespace {

constexpr unsigned max_tasks = OS_TASK_LIMIT;
constexpr unsigned stack_order = 2;
Task* tasks[max_tasks];
Task* heap[max_tasks];
unsigned queued, next_id;
uint64_t ticket, min_vruntime;

struct alignas(64) CpuRunState {
    am::Context idle;
    Task* active;
    Task* retired;
    uint64_t entered;
};
CpuRunState cores[am::max_cpus];

[[noreturn]] void invalid() { am::print("scheduler invariant failed\n"); am::halt(1); }

void destroy_task(Task& task) {
    pmm::release(task.stack);
    tasks[task.slot] = nullptr;
    task.~Task();
    pmm::release_object(&task, sizeof(Task), alignof(Task));
}

bool before(const Task* left, const Task* right) {
    return left->vruntime < right->vruntime ||
           (left->vruntime == right->vruntime && left->ticket < right->ticket);
}

void enqueue(Task* task) {
    auto index = queued++;
    while (index && before(task, heap[(index - 1) / 2])) {
        heap[index] = heap[(index - 1) / 2];
        index = (index - 1) / 2;
    }
    heap[index] = task;
}

Task* dequeue() {
    if (!queued) return nullptr;
    auto* first = heap[0];
    auto* tail = heap[--queued];
    unsigned index = 0;
    while (index * 2 + 1 < queued) {
        auto child = index * 2 + 1;
        if (child + 1 < queued && before(heap[child + 1], heap[child])) ++child;
        if (!before(heap[child], tail)) break;
        heap[index] = heap[child];
        index = child;
    }
    if (queued) heap[index] = tail;
    return first;
}

void entry_point(void* pointer) {
    auto& task = *static_cast<Task*>(pointer);
    task.entry(task.argument);
    thread_exit();
}

} // namespace

SpinLock schedule_lock;

uintptr_t stack_top(const Task& task) {
    return reinterpret_cast<uintptr_t>(task.stack) + (am::page_size << stack_order);
}

Task* create_task(uint64_t weight) {
    if (weight == 0 || weight > 4096) return nullptr;
    for (unsigned slot = 0; slot < max_tasks; ++slot) {
        if (tasks[slot]) continue;
        auto* stack = pmm::allocate(stack_order);
        if (!stack) return nullptr;
        auto* memory = pmm::allocate_object(sizeof(Task), alignof(Task));
        if (!memory) { pmm::release(stack); return nullptr; }
        auto* task = new (memory) Task{};
        task->stack = stack;
        task->id = ++next_id;
        task->slot = slot;
        task->weight = weight;
        task->last_cpu = -1;
        task->state = State::parked;
        tasks[slot] = task;
        return task;
    }
    return nullptr;
}

void discard_task(Task& task) {
    if (task.state != State::parked) invalid();
    destroy_task(task);
}

Task* create_thread(void (*entry)(void*), void* argument, uint64_t weight) {
    auto* task = create_task(weight);
    if (!task) return nullptr;
    task->entry = entry;
    task->argument = argument;
    task->context = am::kernel_context(entry_point, task, stack_top(*task));
    ready(*task);
    return task;
}

Task* current_task() { return cores[am::cpu_id()].active; }

void ready(Task& task, bool waking) {
    if (task.state == State::ready || task.state == State::dead || queued == max_tasks) invalid();
    if (waking && task.vruntime < min_vruntime) task.vruntime = min_vruntime;
    task.ticket = ticket++;
    task.state = State::ready;
    enqueue(&task);
}

void save_context(const am::Context& context) {
    auto& cpu = cores[am::cpu_id()];
    if (cpu.retired) {
        // 上一次 trap 还在旧线程的内核栈上运行。等本 CPU 再进一次 trap 才回收。
        if (cpu.retired == cpu.active) invalid();
        destroy_task(*cpu.retired);
        cpu.retired = nullptr;
    }
    auto* task = cpu.active;
    if (!task) { cpu.idle = context; return; }
    if (task->state != State::running) invalid();
    task->context = context;
    const auto used = am::cycles() - cpu.entered;
    task->runtime += used;
    // 经典 CFS 核心公式。权重越高，同样实际运行时间增加的 vruntime 越少。
    task->vruntime += used * 1024 / task->weight;
}

am::Context* select_next() {
    const auto id = am::cpu_id();
    auto& cpu = cores[id];
    if (cpu.active && cpu.active->state == State::running) ready(*cpu.active, false);
    auto* chosen = dequeue();
    cpu.active = chosen;
    if (!chosen) return &cpu.idle;
    if (chosen->state != State::ready) invalid();
    chosen->state = State::running;
    chosen->last_cpu = static_cast<int32_t>(id);
    cpu.entered = am::cycles();

    // 全局最小堆是便于证明的基线。Linux 每核队列还要处理迁移、负载均衡与唤醒。
    auto earliest = queued ? heap[0]->vruntime : chosen->vruntime;
    for (const auto& other : cores) {
        if (other.active && other.active->vruntime < earliest) earliest = other.active->vruntime;
    }
    if (earliest > min_vruntime) min_vruntime = earliest;
    return &chosen->context;
}

void stop(Task& task) {
    auto& cpu = cores[am::cpu_id()];
    if (cpu.active != &task || cpu.retired || task.state != State::running) invalid();
    task.state = State::dead;
    cpu.retired = &task;
}

void down_or_block(Semaphore& semaphore, Task& task) {
    if (semaphore.permits != 0) { --semaphore.permits; return; }
    // 计数判断、排队、变成等待态和选择下一任务都由同一把锁保护，避免丢失唤醒。
    task.state = State::waiting;
    task.next_waiter = nullptr;
    if (semaphore.last) semaphore.last->next_waiter = &task;
    else semaphore.first = &task;
    semaphore.last = &task;
    __atomic_add_fetch(&semaphore.blocks, 1, __ATOMIC_RELEASE);
}

void up(Semaphore& semaphore) {
    IrqGuard guard{schedule_lock};
    if (!semaphore.first) { ++semaphore.permits; return; }
    auto* waiter = semaphore.first;
    semaphore.first = waiter->next_waiter;
    if (!semaphore.first) semaphore.last = nullptr;
    waiter->next_waiter = nullptr;
    ready(*waiter);
}

void down(Semaphore& semaphore) {
    const auto enabled = irq_save();
    auto* task = current_task();
    if (!task) invalid();
    task->request = Request::wait;
    task->semaphore = &semaphore;
    am::yield();
    irq_restore(enabled);
}

void finish_request(Task& task) {
    const auto request = task.request;
    task.request = Request::none;
    if (request == Request::wait) down_or_block(*task.semaphore, task);
    if (request == Request::exit) stop(task);
}

void wake(Task& task) {
    if (task.wait_reason == WaitReason::io) ++task.io_wakes;
    task.wait_reason = WaitReason::none;
    task.poll_count = 0;
    ready(task);
}

void wake_channel(const void* channel) {
    const auto key = reinterpret_cast<uintptr_t>(channel);
    for (auto* task : tasks) {
        if (!task || task->wait_reason != WaitReason::io) continue;
        if (task->wait_address == key) { wake(*task); continue; }
        for (size_t i = 0; i < task->poll_count; ++i) {
            if (task->poll_channels[i] == channel) { wake(*task); break; }
        }
    }
}

os_task_state task_status(const Task& task) {
    if (task.state == State::ready) return OS_TASK_READY;
    if (task.state == State::running) return OS_TASK_RUNNING;
    switch (task.wait_reason) {
    case WaitReason::child: return OS_TASK_WAIT_CHILD;
    case WaitReason::sleep: return OS_TASK_WAIT_SLEEP;
    case WaitReason::io: return OS_TASK_WAIT_IO;
    case WaitReason::futex: return OS_TASK_WAIT_FUTEX;
    default: return OS_TASK_WAITING;
    }
}

[[noreturn]] void thread_exit() {
    irq_save();
    auto* task = current_task();
    if (!task) invalid();
    task->request = Request::exit;
    am::yield();
    invalid();
}

[[noreturn]] void run_cpu() {
    am::start_timer();
    am::yield();
    for (;;) am::idle();
}

} // namespace kernel
