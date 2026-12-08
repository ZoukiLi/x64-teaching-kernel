#include "process.hpp"
#include "abi.h"
#include "elf.hpp"
#include "kernel/mm/vma.hpp"
#include "kernel/fs/file.hpp"
#include "kernel/net/socket.hpp"
#include "kernel/mm/pmm.hpp"

extern "C" void* memcpy(void*, const void*, size_t);

namespace kernel {
namespace {

constexpr size_t page_limit = 256; // 已经取得页框的页，包含 ELF 与栈。
static_assert(elf::max_pages <= page_limit);
constexpr size_t process_limit = 16;
constexpr unsigned thread_limit = 8;
constexpr uintptr_t heap_start = am::user_begin + 0x100000;
constexpr uintptr_t map_start = am::user_begin + 0x200000;
constexpr uintptr_t map_end = am::user_end - 0x100000;
constexpr uint64_t error = static_cast<uint64_t>(-1);

struct Page {
    uintptr_t address;
    void* physical;
    bool cow;
};

struct Mm {
    unsigned references, active;
    am::AddressSpace space;
    vm::Areas areas;
    Page pages[page_limit];
    size_t page_count;
    uintptr_t program_break;
};

} // namespace

// 一个线程组共享 TGID 和退出状态；CLONE_VM 也允许不同线程组使用同一个 Mm。
struct ThreadGroup {
    Mm* mm;
    Task* threads[thread_limit];
    unsigned pid, parent, thread_count;
    bool terminating, exited, signaled;
    int status;
    char command[sizeof(os_task_info::name)];
};

namespace process {
namespace {

ThreadGroup processes[process_limit];
unsigned next_tid, live_processes;
uint64_t ticks;
unsigned copied;
size_t free_baseline;
int init_status = -1;

Page* find_page(ThreadGroup& process, uintptr_t address) {
    address &= ~(am::page_size - 1);
    for (size_t i = 0; i < process.mm->page_count; ++i) {
        if (process.mm->pages[i].address == address) return &process.mm->pages[i];
    }
    return nullptr;
}

void quiesce(ThreadGroup& process) {
    // Linux 类比：用 mm 的 CPU mask 只通知仍在运行它的 CPU。远核 IPI 进入内核后
    // 先切 CR3、再确认离开。教学实现用调度锁阻止该 mm 重新派发，随后才改页表。
    const auto mask = __atomic_load_n(&process.mm->active, __ATOMIC_ACQUIRE);
    if (mask & (1u << am::cpu_id())) am::halt(1);
    for (unsigned cpu = 0; cpu < am::cpu_count(); ++cpu) {
        if (mask & (1u << cpu)) am::kick_cpu(cpu);
    }
    while (__atomic_load_n(&process.mm->active, __ATOMIC_ACQUIRE) != 0) asm volatile("pause");
}

void release_frame(const Page& page, const vm::Area& area) {
    if (area.file)
        fs::release_mapping_page(files::mapping_inode(*area.file), area.offset_at(page.address), page.physical);
    else pmm::release(page.physical);
}

void release_memory(ThreadGroup& process) {
    quiesce(process);
    am::destroy_space(process.mm->space);
    for (size_t i = 0; i < process.mm->page_count; ++i) {
        const auto& page = process.mm->pages[i];
        release_frame(page, *process.mm->areas.find(page.address));
    }
    process.mm->page_count = 0;
    process.mm->areas.clear();
}

Mm* new_mm() {
    static Mm objects[process_limit + 1]; // exec 可以先构造新映像再归还旧 mm。
    for (auto& mm : objects) if (!mm.references) {
        mm.space = am::create_space();
        if (!mm.space.root) return nullptr;
        mm.references = 1;
        mm.program_break = heap_start;
        return &mm;
    }
    return nullptr;
}

void put_mm(ThreadGroup& group) {
    if (group.mm && !--group.mm->references) release_memory(group);
    group.mm = nullptr;
}

ThreadGroup* new_group(unsigned parent, unsigned id) {
    for (auto& group : processes) if (!group.pid) {
        group = {};
        group.pid = id;
        group.parent = parent;
        return &group;
    }
    return nullptr;
}

bool install(ThreadGroup& process, const Page& page, am::Access access) {
    return am::map(process.mm->space, page.address, page.physical, page.cow ? am::Access::read : access);
}

void copy_page(void* to, const void* from) {
    auto* dst = static_cast<uint64_t*>(to);
    const auto* src = static_cast<const uint64_t*>(from);
    for (size_t i = 0; i < am::page_size / sizeof(*dst); ++i) dst[i] = src[i];
}

bool resolve(ThreadGroup& process, uintptr_t address, bool write, bool execute, bool present) {
    const auto* area = process.mm->areas.find(address);
    if (!area || area->access == am::Access::none || (write && area->access != am::Access::write) ||
        (execute && area->access != am::Access::execute)) return false;
    quiesce(process);
    auto* resident = find_page(process, address);
    if (!resident) {
        if (present || process.mm->page_count == page_limit) return false;
        address &= ~(am::page_size - 1);
        void* frame = area->file
            ? fs::acquire_mapping_page(files::mapping_inode(*area->file), area->offset_at(address))
            : pmm::zero_page();
        if (!frame) return false;
        const Page page{address, frame, false};
        if (!install(process, page, area->access)) {
            release_frame(page, *area);
            return false;
        }
        process.mm->pages[process.mm->page_count++] = page;
        return true;
    }
    auto& page = *resident;
    if (write && page.cow) {
        // Linux 写时复制：共享的只读 PTE 上发生写故障。独占页可直接恢复写权限。
        if (pmm::references(page.physical) != 1) {
            auto* copy = pmm::allocate(0);
            if (!copy) return false;
            copy_page(copy, page.physical);
            pmm::release(page.physical);
            page.physical = copy;
            ++copied;
        }
        page.cow = false;
        return install(process, page, area->access);
    }
    if (!present) return install(process, page, area->access);
    // 同一地址空间的另一个 CPU 可能刚处理了同一条 COW 故障。
    am::Mapping mapping{};
    return am::lookup(process.mm->space, page.address, mapping) && (!write || mapping.writable) &&
           (!execute || mapping.executable);
}

// 内核替用户读写时同样遵从 VMA 权限、按需分配和 COW。
Page* user_page(ThreadGroup& process, uintptr_t address, bool write) {
    const auto* area = process.mm->areas.find(address);
    if (!area || area->access == am::Access::none || (write && area->access != am::Access::write)) return nullptr;
    auto* page = find_page(process, address);
    if (page && (!write || !page->cow)) return page;
    return resolve(process, address, write, false, false) ? find_page(process, address) : nullptr;
}

struct UserBuffer {
    struct Segment { unsigned char* start; size_t size; };
    Segment parts[2];
    unsigned count{};

    void copy_in(void* target, size_t bytes) const {
        auto* output = static_cast<unsigned char*>(target);
        for (unsigned i = 0; i < count && bytes; ++i) {
            const auto amount = parts[i].size < bytes ? parts[i].size : bytes;
            memcpy(output, parts[i].start, amount);
            output += amount;
            bytes -= amount;
        }
    }
    void copy_out(const void* source, size_t bytes) const {
        auto* input = static_cast<const unsigned char*>(source);
        for (unsigned i = 0; i < count && bytes; ++i) {
            const auto amount = parts[i].size < bytes ? parts[i].size : bytes;
            memcpy(parts[i].start, input, amount);
            input += amount;
            bytes -= amount;
        }
    }
};

bool prepare_user_buffer(ThreadGroup& process, uintptr_t address, size_t bytes, bool write, UserBuffer& buffer) {
    if (!bytes) return true;
    if (bytes > am::page_size || address < am::user_begin || address > am::user_end - bytes) return false;
    quiesce(process);
    // Linux copy_{to,from}_user 类比。检查完整范围，处理按需分配，以及写入时的 COW。
    while (bytes) {
        auto* page = user_page(process, address, write);
        if (!page) return false;
        const auto offset = address - page->address;
        const size_t available = am::page_size - offset;
        const auto amount = bytes < available ? bytes : available;
        buffer.parts[buffer.count++] = {static_cast<unsigned char*>(page->physical) + offset, amount};
        address += amount;
        bytes -= amount;
    }
    return true;
}

bool copy_status(ThreadGroup& process, uintptr_t address, int status) {
    if (address == 0) return true;
    UserBuffer buffer{};
    if (!prepare_user_buffer(process, address, sizeof(status), true, buffer)) return false;
    buffer.copy_out(&status, sizeof(status));
    return true;
}

uint64_t task_snapshot(ThreadGroup& caller, uintptr_t address, size_t capacity, size_t stride) {
    if (capacity > OS_TASK_LIMIT) return error;
    if (!capacity) return 0;
    unsigned char rows[OS_TASK_LIMIT * sizeof(os_task_io)];
    static_assert(sizeof(rows) <= am::page_size);
    size_t count = 0;

    // 系统调用持有调度锁。像 /proc 的任务状态一样取样，再把一组记录拷回用户空间。
    for (const auto& process : processes) {
        if (!process.pid || process.exited) continue;
        for (const auto* task : process.threads) {
            if (!task || count == capacity) continue;
            os_task_io row{{task->runtime, process.pid, task->tid, task->last_cpu, task_status(*task), {}},
                           task->io_blocks, task->io_wakes};
            memcpy(row.task.name, process.command, sizeof(row.task.name));
            memcpy(rows + count++ * stride, &row, stride);
        }
    }
    UserBuffer buffer{};
    const auto bytes = count * stride;
    if (!prepare_user_buffer(caller, address, bytes, true, buffer)) return error;
    buffer.copy_out(rows, bytes);
    return count;
}

constexpr size_t path_capacity = elf::path_capacity;

bool user_string(ThreadGroup& process, uintptr_t address, char (&path)[path_capacity]) {
    if (address < am::user_begin || address >= am::user_end) return false;
    quiesce(process);
    for (auto& character : path) {
        auto* page = user_page(process, address, false);
        if (!page) return false;
        character = static_cast<const char*>(page->physical)[address++ - page->address];
        if (!character) return true;
    }
    return false;
}

bool copy_mm(ThreadGroup& parent, ThreadGroup& child) {
    quiesce(parent);
    child.mm->areas.copy_from(parent.mm->areas);
    for (size_t i = 0; i < parent.mm->page_count; ++i) {
        auto page = parent.mm->pages[i];
        const auto* area = parent.mm->areas.find(page.address);
        page.cow = area->access == am::Access::write && !area->shared;
        pmm::retain(page.physical);
        child.mm->pages[child.mm->page_count++] = page;
        if (!install(child, page, area->access)) return false;
    }
    for (size_t i = 0; i < parent.mm->page_count; ++i) {
        auto& page = parent.mm->pages[i];
        if (child.mm->pages[i].cow) {
            page.cow = true;
            if (!install(parent, page, am::Access::read)) am::halt(1);
        }
    }
    child.mm->program_break = parent.mm->program_break;
    return true;
}

uint64_t clone(Task& caller, uint64_t flags, uintptr_t sp, uintptr_t ptid, uintptr_t ctid, uintptr_t tls) {
    // 共享资源的选择与返回的 task 身份无关；首次派发前完成所有可失败操作。
    constexpr uint64_t supported = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
        CLONE_THREAD | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
    const bool thread = flags & CLONE_THREAD;
    const unsigned signal = flags & 255;
    if ((flags & ~(supported | 255ull)) || ((flags & CLONE_SETTLS) && tls >= am::user_end) || (thread ? signal != 0 : signal != SIGCHLD) ||
        (thread && !(flags & CLONE_SIGHAND)) || ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM))) return error;
    auto& parent = *caller.group;
    if (sp || (flags & CLONE_VM)) {
        const auto* stack = sp ? parent.mm->areas.find(sp - 1) : nullptr;
        if (!stack || stack->access != am::Access::write || (sp & 15)) return error;
    }
    if (((flags & CLONE_PARENT_SETTID) && ptid % alignof(int)) ||
        ((flags & CLONE_CHILD_CLEARTID) && ctid % alignof(int))) return error;
    UserBuffer parent_tid{}, child_tid{};
    if ((flags & CLONE_PARENT_SETTID) && !prepare_user_buffer(parent, ptid, sizeof(int), true, parent_tid)) return error;
    if ((flags & CLONE_CHILD_CLEARTID) && !prepare_user_buffer(parent, ctid, sizeof(int), true, child_tid)) return error;
    unsigned slot = 0;
    if (thread) {
        while (slot < thread_limit && parent.threads[slot]) ++slot;
        if (slot == thread_limit) return error;
    }
    auto* child = create_task();
    if (!child) return error;
    child->tid = ++next_tid;
    auto* group = thread ? &parent : new_group(parent.pid, child->tid);
    if (!group) { discard_task(*child); return error; }
    if (!thread) {
        if (flags & CLONE_VM) { group->mm = parent.mm; ++group->mm->references; }
        else {
            group->mm = new_mm();
            if (!group->mm || !copy_mm(parent, *group)) {
                put_mm(*group);
                group->pid = 0;
                discard_task(*child);
                return error;
            }
        }
        memcpy(group->command, parent.command, sizeof(group->command));
        ++live_processes;
    }
    files::inherit(child->files, caller.files, flags & CLONE_FILES, flags & CLONE_FS);
    child->group = group;
    child->thread_index = slot;
    group->threads[slot] = child;
    ++group->thread_count;
    child->context = caller.context;
    child->context.root = group->mm->space.root;
    child->context.kernel_stack = stack_top(*child);
    child->context.frame.rax = 0;
    if (sp) child->context.frame.rsp = sp;
    child->user_fs_base = flags & CLONE_SETTLS ? tls : caller.user_fs_base;
    child->clear_child_tid = flags & CLONE_CHILD_CLEARTID ? ctid : 0;
    if (flags & CLONE_PARENT_SETTID) {
        // copy_mm 可能刚把旧页标成 COW，须在父地址空间重新解析输出指针。
        if (!copy_status(parent, ptid, child->tid)) {
            group->threads[slot] = nullptr;
            --group->thread_count;
            files::close_all(child->files);
            if (!thread) { --live_processes; put_mm(*group); group->pid = 0; }
            discard_task(*child);
            return error;
        }
    }
    ready(*child);
    return child->tid;
}

bool valid_range(uintptr_t address, uint64_t size) {
    return address >= map_start && address < map_end && size && size <= map_end - address &&
           (address | size) % am::page_size == 0;
}

uint64_t mmap(Task& task, uintptr_t address, uint64_t size, uint64_t prot, uint64_t flags,
              uint64_t fd, uint64_t offset) {
    auto& process = *task.group;
    auto& mm = *process.mm;
    const bool anonymous = flags & MAP_ANONYMOUS, shared = flags & MAP_SHARED;
    if ((flags & ~(MAP_PRIVATE | MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE)) ||
        shared == bool(flags & MAP_PRIVATE) || (prot != PROT_NONE && prot != PROT_READ && prot != (PROT_READ | PROT_WRITE)) ||
        !size || size > map_end - map_start || offset % am::page_size || offset > INT64_MAX - size)
        return error;
    size = (size + am::page_size - 1) & ~(am::page_size - 1);
    if (!(flags & MAP_FIXED_NOREPLACE)) {
        address &= ~(am::page_size - 1);
        if (!valid_range(address, size) || mm.areas.gap(address, address + size, size) != address)
            address = mm.areas.gap(map_start, map_end, size);
    }
    if (!valid_range(address, size)) return error;
    auto* file = anonymous ? nullptr : files::mappable_file(task.files, fd);
    if (!anonymous && (!file || prot != PROT_READ)) return error;
    if ((anonymous && offset) || (prot == PROT_NONE && (!anonymous || shared))) return error;
    const auto old_count = mm.page_count;
    if (anonymous && shared) {
        if (size / am::page_size > page_limit - old_count) return error;
        for (uintptr_t pos = address; pos < address + size; pos += am::page_size) {
            auto* frame = pmm::zero_page();
            if (!frame) break;
            mm.pages[mm.page_count++] = {pos, frame, false};
        }
    }
    auto access = prot == PROT_NONE ? am::Access::none : prot & PROT_WRITE ? am::Access::write : am::Access::read;
    if ((!anonymous || !shared || mm.page_count - old_count == size / am::page_size) &&
        mm.areas.insert({address, address + size, access, shared, file, offset})) return address;
    while (mm.page_count > old_count) pmm::release(mm.pages[--mm.page_count].physical);
    return error;
}

const vm::Area* futex_area(ThreadGroup& process, uintptr_t address) {
    if (address < am::user_begin || address >= am::user_end || address % alignof(uint32_t)) return nullptr;
    const auto* area = process.mm->areas.find(address);
    return area && area->access != am::Access::none ? area : nullptr;
}

void futex_wait(Task& task, uintptr_t address, uint64_t expected) {
    auto& process = *task.group;
    auto& result = task.context.frame.rax;
    result = error;
    if (!futex_area(process, address) || expected > UINT32_MAX) return;
    auto* page = user_page(process, address, false);
    if (!page) return;

    const auto* bytes = static_cast<const unsigned char*>(page->physical);
    const auto* word = reinterpret_cast<const uint32_t*>(bytes + (address - page->address));
    // 调度锁把比较、登记等待和 WAKE 串行化。用户数据的发布由用户态的 release/acquire 完成。
    if (__atomic_load_n(word, __ATOMIC_RELAXED) != expected) {
        result = static_cast<uint64_t>(-11); // EAGAIN
        return;
    }
    result = 0;
    task.wait_address = address;
    task.wait_reason = WaitReason::futex;
    task.state = State::waiting;
}

uint64_t futex_wake(ThreadGroup& process, uintptr_t address, uint64_t limit) {
    if (!futex_area(process, address) || limit > UINT32_MAX) return error;
    uint64_t count = 0;
    // 私有 futex 的键是 (Mm, 虚拟地址)，跨线程组共享 Mm 的调用者也能唤醒。
    for (auto& peer : processes) {
        if (!peer.pid || peer.mm != process.mm) continue;
        for (auto* task : peer.threads) {
            if (count == limit) return count;
            if (!task || task->wait_reason != WaitReason::futex || task->wait_address != address) continue;
            wake(*task);
            ++count;
        }
    }
    return count;
}

void clear_pages(ThreadGroup& process, uintptr_t address, uintptr_t end) {
    quiesce(process);
    // 等待键记录虚拟地址。解映射时结束旧等待，避免同一地址重用后唤醒旧线程。
    for (auto& peer : processes) {
        if (!peer.pid || peer.mm != process.mm) continue;
        for (auto* task : peer.threads) {
            if (task && task->wait_reason == WaitReason::futex &&
                task->wait_address >= address && task->wait_address < end) {
                task->context.frame.rax = error;
                wake(*task);
            }
        }
    }
    for (size_t i = 0; i < process.mm->page_count;) {
        auto& page = process.mm->pages[i];
        if (page.address < address || page.address >= end) { ++i; continue; }
        am::unmap(process.mm->space, page.address);
        release_frame(page, *process.mm->areas.find(page.address));
        page = process.mm->pages[--process.mm->page_count];
    }
    process.mm->areas.cut(address, end);
}

uint64_t munmap(ThreadGroup& process, uintptr_t address, uint64_t size) {
    if (!size || size > map_end - map_start) return error;
    size = (size + am::page_size - 1) & ~(am::page_size - 1);
    if (!valid_range(address, size) || !process.mm->areas.can_cut(address, address + size)) return error;
    clear_pages(process, address, address + size);
    return 0;
}

uint64_t sbrk(ThreadGroup& process, int64_t increment) {
    const auto before = process.mm->program_break;
    const auto magnitude = static_cast<uint64_t>(increment);
    if ((increment < 0 && uint64_t{0} - magnitude > before - heap_start) ||
        (increment >= 0 && magnitude > map_start - before)) return error;
    const auto after = before + magnitude;
    const auto mask = am::page_size - 1;
    const auto old_end = (before + mask) & ~mask;
    const auto new_end = (after + mask) & ~mask;
    if (new_end < old_end) {
        if (!process.mm->areas.can_cut(new_end, old_end)) return error;
        clear_pages(process, new_end, old_end);
    }
    if (new_end > old_end && !process.mm->areas.insert({old_end, new_end, am::Access::write, false})) return error;
    process.mm->program_break = after;
    return before;
}

bool reap_or_wait(Task& waiter, uint64_t pid, uintptr_t status_pointer) {
    auto& parent = *waiter.group;
    bool has_child = false;
    for (auto& child : processes) {
        if (!child.pid || child.parent != parent.pid || (pid && pid != child.pid)) continue;
        has_child = true;
        if (!child.exited) continue;
        if (!copy_status(parent, status_pointer, child.signaled ? child.status - 128 : child.status << 8)) {
            waiter.context.frame.rax = error;
            return true;
        }
        waiter.context.frame.rax = child.pid;
        child.pid = 0;
        return true;
    }
    if (has_child) return false;
    waiter.context.frame.rax = error;
    return true;
}

void finish_process(ThreadGroup& process) {
    put_mm(process);
    --live_processes;
    if (process.pid == 1) init_status = process.status;
    process.exited = true;
    for (auto& child : processes) {
        if (child.pid && child.parent == process.pid) {
            child.parent = 0;
            if (child.exited) child.pid = 0;
        }
    }
    if (!process.parent) { process.pid = 0; return; }
    for (auto& parent : processes) {
        if (parent.pid != process.parent) continue;
        for (auto* task : parent.threads) {
            if (task && task->wait_reason == WaitReason::child &&
                reap_or_wait(*task, task->wait_value, task->wait_address)) wake(*task);
        }
        return;
    }
}

void end_thread(Task& task, int status) {
    auto& process = *task.group;
    if (task.clear_child_tid) {
        // 先发布退出，再唤醒 join。字必须按 32 位对齐，且不跨页。
        auto* page = user_page(process, task.clear_child_tid, true);
        if (page) {
            auto* byte = static_cast<unsigned char*>(page->physical) + (task.clear_child_tid - page->address);
            __atomic_store_n(reinterpret_cast<uint32_t*>(byte), 0, __ATOMIC_RELEASE);
            futex_wake(process, task.clear_child_tid, 1);
        }
    }
    process.threads[task.thread_index] = nullptr;
    files::close_all(task.files);
    stop(task);
    if (--process.thread_count == 0) {
        if (!process.terminating) process.status = status;
        finish_process(process);
    }
}

void kill_group(ThreadGroup& process, int status) {
    if (process.terminating) return;
    process.terminating = true;
    process.status = status;
    for (auto& thread : process.threads) {
        if (thread && thread->state == State::waiting) wake(*thread);
    }
}

void exit(Task& task, int status) {
    kill_group(*task.group, status);
    end_thread(task, status);
}

uint64_t kill(uint64_t pid) {
    for (auto& process : processes) {
        if (pid && process.pid == pid && !process.exited) {
            process.signaled = true;
            kill_group(process, 137);
            return 0;
        }
    }
    return error;
}

void retry_io(Task& task, const void* channel) {
    ++task.io_blocks;
    task.context.frame.rip -= 2; // 数据或关闭事件到达后，从 int 0x80 重试。
    task.state = State::waiting;
    task.wait_reason = WaitReason::io;
    task.wait_address = reinterpret_cast<uintptr_t>(channel);
}

void poll_fds(Task& task) {
    auto& frame = task.context.frame;
    auto& process = *task.group;
    size_t count = frame.rsi;
    auto timeout = static_cast<int32_t>(frame.rdx);
    UserBuffer buffer{};
    os_pollfd fds[OS_FD_LIMIT];
    const auto previous_deadline = task.poll_deadline;
    task.poll_deadline = 0;
    if (count > OS_FD_LIMIT || !prepare_user_buffer(process, frame.rdi, count * sizeof(*fds), true, buffer)) {
        frame.rax = error;
        return;
    }
    buffer.copy_in(fds, count * sizeof(*fds));
    size_t ready_count = 0;
    for (size_t i = 0; i < count; ++i) {
        fds[i].revents = files::poll_read(task.files, fds[i], task.poll_channels[i]);
        if (fds[i].revents) ++ready_count;
    }
    if (ready_count || !timeout || (previous_deadline && ticks >= previous_deadline)) {
        buffer.copy_out(fds, count * sizeof(*fds));
        frame.rax = ready_count;
        return;
    }
    // 检查就绪和登记等待共用调度锁。虚假唤醒后沿用首次调用的截止时间。
    if (timeout > 0) task.poll_deadline = previous_deadline ? previous_deadline : ticks + (static_cast<uint64_t>(timeout) * 1000000 + OS_TICK_NS - 1) / OS_TICK_NS;
    task.poll_count = count;
    retry_io(task, nullptr);
}

void datagram_io(Task& task, bool sending, bool addressed = true) {
    auto& frame = task.context.frame;
    auto& process = *task.group;
    net::Datagram msg{};
    os_sockaddr_in addr{};
    UserBuffer data{}, peer{}, addrlen{};
    unsigned length = sizeof(addr);
    const bool explicit_address = addressed && (sending || frame.r8);
    const size_t size = frame.rdx < OS_UDP_PAYLOAD ? frame.rdx : OS_UDP_PAYLOAD;
    if (!files::datagram(task.files, frame.rdi) || (addressed && frame.r10) || (sending && frame.rdx > size) ||
        !prepare_user_buffer(process, frame.rsi, size, !sending, data)) { frame.rax = error; return; }
    if (explicit_address) {
        if (!sending) {
            if (!prepare_user_buffer(process, frame.r9, sizeof(length), true, addrlen)) { frame.rax = error; return; }
            addrlen.copy_in(&length, sizeof(length));
            if (length > sizeof(addr)) length = sizeof(addr);
        } else if (frame.r9 != sizeof(addr)) { frame.rax = error; return; }
        if (!prepare_user_buffer(process, frame.r8, length, !sending, peer)) { frame.rax = error; return; }
    }
    files::Result result{};
    if (sending) {
        peer.copy_in(&addr, sizeof(addr));
        if (addr.family != AF_INET) { frame.rax = error; return; }
        msg.port = __builtin_bswap16(addr.port);
        msg.address = __builtin_bswap32(addr.addr);
        msg.size = size;
        data.copy_in(msg.data, size);
        result = files::write(task.files, frame.rdi, &msg, offsetof(net::Datagram, data) + size);
    } else result = files::read(task.files, frame.rdi, &msg, sizeof(msg));
    if (result.wait) { retry_io(task, result.wait); return; }
    if (result.bytes < 0) { frame.rax = error; return; }
    if (!sending) {
        if (explicit_address) {
            addr = {AF_INET, __builtin_bswap16(msg.port), __builtin_bswap32(msg.address), {}};
            peer.copy_out(&addr, length);
            length = sizeof(addr);
            addrlen.copy_out(&length, sizeof(length));
        }
        if (msg.size > size) msg.size = size;
        data.copy_out(msg.data, msg.size);
    }
    frame.rax = msg.size;
}

void file_transfer(Task& task, bool write) {
    auto& process = *task.group;
    auto& frame = task.context.frame;
    if (files::datagram(task.files, frame.rdi)) {
        if (write) frame.rax = error; // 未连接的 UDP 端点需要 sendto 的目的地址。
        else datagram_io(task, false, false);
        return;
    }
    const auto size = frame.rdx <= fs::io_limit ? frame.rdx : fs::io_limit;
    UserBuffer user{};
    if (!prepare_user_buffer(process, frame.rsi, size, !write, user)) { frame.rax = error; return; }
    unsigned char bytes[fs::io_limit];
    if (write) user.copy_in(bytes, size);
    const auto result = write ? files::write(task.files, frame.rdi, bytes, size)
                              : files::read(task.files, frame.rdi, bytes, size);
    if (result.wait) {
        // 数据就绪/对端关闭后重试同一个 int 0x80。还未消费文件偏移或管道数据。
        retry_io(task, result.wait);
        return;
    }
    if (!write && result.bytes > 0) user.copy_out(bytes, static_cast<unsigned>(result.bytes));
    frame.rax = static_cast<uint64_t>(result.bytes);
}

void path_call(Task& task, am::Frame& frame) {
    auto& process = *task.group;
    char path[path_capacity];
    if (!user_string(process, frame.rax == SYS_OPENAT ? frame.rsi : frame.rdi, path)) { frame.rax = error; return; }
    switch (frame.rax) {
    case SYS_OPENAT: frame.rax = (static_cast<int>(frame.rdi) == AT_FDCWD || path[0] == '/') ? static_cast<uint64_t>(files::open(task.files, path, frame.rdx)) : error; break;
    case SYS_MKDIR: frame.rax = fs::create(task.files.dir->cwd, path, fs::directory) ? 0 : error; break;
    case SYS_UNLINK: frame.rax = files::unlink(task.files, path) ? 0 : error; break;
    case SYS_LINK: {
        char new_path[path_capacity];
        frame.rax = user_string(process, frame.rsi, new_path) && fs::link(task.files.dir->cwd, path, new_path)
                        ? 0 : error;
        break;
    }
    case SYS_CHDIR: frame.rax = files::chdir(task.files, path) ? 0 : error; break;
    }
}

elf::Image prepared_image;
bool expect_cow;

bool replace_program(Task& task, const char* path, const elf::Arguments& args) {
    auto& process = *task.group;
    if (process.thread_count != 1) return false;
    const auto inode = fs::lookup(task.files.dir->cwd, path);
    if (!elf::load(inode, args, prepared_image)) { elf::destroy(prepared_image); return false; }
    // exec 先准备新区间索引，失败时旧映像仍完整可用；调度锁保护 staging。
    static vm::Areas prepared_areas;
    for (size_t i = 0; i < prepared_image.count; ++i) {
        const auto& page = prepared_image.pages[i];
        if (!prepared_areas.insert({page.address, page.address + am::page_size, page.access, false})) {
            prepared_areas.clear();
            elf::destroy(prepared_image);
            return false;
        }
    }
    if (process.mm->references > 1) {
        auto* replacement = new_mm();
        if (!replacement) { prepared_areas.clear(); elf::destroy(prepared_image); return false; }
        put_mm(process);
        process.mm = replacement;
    }
    release_memory(process);
    task.clear_child_tid = task.user_fs_base = 0;
    process.mm->areas.copy_from(prepared_areas);
    prepared_areas.clear();
    process.mm->space = prepared_image.space;
    for (size_t i = 0; i < prepared_image.count; ++i) {
        const auto& page = prepared_image.pages[i];
        process.mm->pages[process.mm->page_count++] = {page.address, page.physical, false};
    }
    task.context = am::user_context(process.mm->space, prepared_image.entry, prepared_image.stack, stack_top(task));
    files::unshare_fds(task.files);
    process.mm->program_break = heap_start;
    const char* basename = path;
    for (auto* character = path; *character; ++character) {
        if (*character == '/') basename = character + 1;
    }
    size_t length = 0;
    for (; length + 1 < sizeof(process.command) && basename[length]; ++length) {
        process.command[length] = basename[length];
    }
    for (; length < sizeof(process.command); ++length) process.command[length] = '\0';
    prepared_image.count = 0;
    prepared_image.space = {};
    return true; // pid、cwd 和描述符继承保留，旧页从这里开始不可见。
}

bool read_strings(ThreadGroup& process, uintptr_t vector, size_t& count, char (*items)[elf::path_capacity]) {
    if (!vector) return true;
    for (size_t i = 0; i <= elf::max_args; ++i) {
        uintptr_t address;
        UserBuffer user{};
        if (!prepare_user_buffer(process, vector + i * sizeof(address), sizeof(address), false, user)) return false;
        user.copy_in(&address, sizeof(address));
        if (!address) return true;
        if (i == elf::max_args || !user_string(process, address, items[count])) return false;
        ++count;
    }
    return false;
}

bool exec(Task& task, uintptr_t path_address, uintptr_t argv, uintptr_t envp) {
    char path[path_capacity];
    elf::Arguments args{};
    auto& process = *task.group;
    return user_string(process, path_address, path) && read_strings(process, argv, args.count, args.text) &&
           read_strings(process, envp, args.env_count, args.env) && replace_program(task, path, args);
}

} // namespace

Task* load_initial(const char* path, const char* name) {
    elf::Arguments args{1, {}};
    size_t length = 0;
    for (; name[length]; ++length) {
        if (length + 1 == elf::path_capacity) return nullptr;
        args.text[0][length] = name[length];
    }
    auto* initial = create_task();
    if (!initial) return nullptr;
    auto& task = *initial;
    task.tid = ++next_tid;
    auto* process = new_group(0, task.tid);
    if (!process || !(process->mm = new_mm())) {
        if (process) process->pid = 0;
        discard_task(task);
        return nullptr;
    }
    task.group = process;
    process->threads[0] = &task;
    process->thread_count = 1;
    files::init(task.files);
    if (!replace_program(task, path, args)) {
        files::close_all(task.files);
        put_mm(*process);
        process->pid = 0;
        discard_task(task);
        return nullptr;
    }
    ++live_processes;
    return &task;
}

void handle(Task& task, am::Event event) {
    auto& process = *task.group;
    auto& frame = task.context.frame;
    if (process.terminating) { end_thread(task, process.status); return; }
    if (event.kind == am::EventKind::page_fault) {
        if (!(event.error & 8) &&
            resolve(process, event.address, event.error & 2, event.error & 16, event.error & 1)) return;
        process.signaled = true;
        exit(task, 139);
        return;
    }
    if (event.kind == am::EventKind::exception) { process.signaled = true; exit(task, 132); return; }
    if (event.kind != am::EventKind::syscall) return;
    switch (frame.rax) {
    case SYS_GETPID: frame.rax = process.pid; break;
    case SYS_ARCH_PRCTL: {
        UserBuffer output{};
        if (frame.rdi == 0x1003 && prepare_user_buffer(process, frame.rsi, sizeof(uintptr_t), true, output)) {
            output.copy_out(&task.user_fs_base, sizeof(uintptr_t));
            frame.rax = 0;
        } else frame.rax = error;
        break;
    }
    case SYS_GETTID: frame.rax = task.tid; break;
    case SYS_EXIT: end_thread(task, static_cast<int>(frame.rdi & 255)); break;
    case SYS_EXIT_GROUP: exit(task, static_cast<int>(frame.rdi & 255)); break;
    case SYS_CLONE: frame.rax = clone(task, frame.rdi, frame.rsi, frame.rdx, frame.r10, frame.r8); break;
    case SYS_WAIT4: {
        const auto pid = static_cast<int64_t>(frame.rdi);
        if ((pid != -1 && pid <= 0) || frame.rdx || frame.r10) { frame.rax = error; break; }
        const auto child = pid == -1 ? 0 : frame.rdi;
        if (!reap_or_wait(task, child, frame.rsi)) {
            task.wait_reason = WaitReason::child;
            task.wait_value = child;
            task.wait_address = frame.rsi;
            task.state = State::waiting;
        }
        break;
    }
    case SYS_MMAP: frame.rax = mmap(task, frame.rdi, frame.rsi, frame.rdx, frame.r10, frame.r8, frame.r9); break;
    case SYS_MUNMAP: frame.rax = munmap(process, frame.rdi, frame.rsi); break;
    case SYS_KILL: frame.rax = frame.rsi == SIGKILL ? kill(frame.rdi) : error; break;
    case SYS_CLOCK_GETTIME: {
        UserBuffer buffer{};
        if (frame.rdi != CLOCK_MONOTONIC || !prepare_user_buffer(process, frame.rsi, sizeof(os_timespec), true, buffer)) {
            frame.rax = error; break;
        }
        uint64_t ns = ticks * OS_TICK_NS;
        os_timespec now{static_cast<int64_t>(ns / 1000000000), static_cast<int64_t>(ns % 1000000000)};
        buffer.copy_out(&now, sizeof(now));
        frame.rax = 0;
        break;
    }
    case SYS_NANOSLEEP: {
        os_timespec req{};
        UserBuffer buffer{};
        if (!prepare_user_buffer(process, frame.rdi, sizeof(req), false, buffer)) { frame.rax = error; break; }
        buffer.copy_in(&req, sizeof(req));
        if (req.tv_sec < 0 || req.tv_sec > INT32_MAX || req.tv_nsec < 0 || req.tv_nsec >= 1000000000) {
            frame.rax = error; break;
        }
        auto duration = (uint64_t(req.tv_sec) * 1000000000 + req.tv_nsec + OS_TICK_NS - 1) / OS_TICK_NS;
        frame.rax = 0;
        if (duration) {
            task.wait_reason = WaitReason::sleep;
            task.wait_value = ticks + duration;
            task.state = State::waiting;
        }
        break;
    }
    case SYS_OPENAT: case SYS_MKDIR: case SYS_LINK: case SYS_UNLINK: case SYS_CHDIR:
        path_call(task, frame);
        break;
    case SYS_CLOSE: frame.rax = static_cast<uint64_t>(files::close(task.files, frame.rdi)); break;
    case SYS_DUP: frame.rax = static_cast<uint64_t>(files::dup(task.files, frame.rdi)); break;
    case SYS_READ: file_transfer(task, false); break;
    case SYS_WRITE: file_transfer(task, true); break;
    case SYS_SOCKET:
        frame.rax = frame.rdi == AF_INET && !frame.rdx ? files::socket(task.files, frame.rsi) : error;
        break;
    case SYS_BIND: {
        os_sockaddr_in addr{};
        UserBuffer data{};
        if (frame.rdx != sizeof(addr) || !prepare_user_buffer(process, frame.rsi, sizeof(addr), false, data)) {
            frame.rax = error; break;
        }
        data.copy_in(&addr, sizeof(addr));
        frame.rax = addr.family == AF_INET && (!addr.addr || addr.addr == __builtin_bswap32(0x0a00020f))
            ? files::bind_socket(task.files, frame.rdi, __builtin_bswap16(addr.port)) : error;
        break;
    }
    case SYS_LISTEN: frame.rax = files::listen(task.files, frame.rdi); break;
    case SYS_SENDTO: case SYS_RECVFROM: datagram_io(task, frame.rax == SYS_SENDTO); break;
    case SYS_ACCEPT: {
        if (frame.rsi || frame.rdx) { frame.rax = error; break; }
        auto result = files::accept_socket(task.files, frame.rdi);
        if (result.wait) retry_io(task, result.wait);
        else frame.rax = result.bytes;
        break;
    }
    case SYS_PIPE: case SYS_SOCKETPAIR: {
        UserBuffer buffer{};
        int ends[2];
        bool pair = frame.rax == SYS_SOCKETPAIR;
        if ((pair && (frame.rdi != AF_UNIX || frame.rsi != SOCK_STREAM || frame.rdx)) ||
            !prepare_user_buffer(process, pair ? frame.r10 : frame.rdi, sizeof(ends), true, buffer) ||
            !files::pipe(task.files, ends, frame.rax == SYS_SOCKETPAIR)) { frame.rax = error; break; }
        buffer.copy_out(ends, sizeof(ends));
        frame.rax = 0;
        break;
    }
    case SYS_FSTAT: {
        UserBuffer buffer{};
        fs::Info info;
        struct stat out{};
        if (!files::stat(task.files, frame.rdi, info) ||
            !prepare_user_buffer(process, frame.rsi, sizeof(out), true, buffer)) { frame.rax = error; break; }
        out.st_ino = info.inode;
        out.st_nlink = info.links;
        out.st_size = info.bytes;
        out.st_mode = info.type == fs::directory ? 0040755 : 0100644;
        out.st_blksize = 512;
        out.st_blocks = (info.bytes + 511) / 512;
        buffer.copy_out(&out, sizeof(out));
        frame.rax = 0;
        break;
    }
    case SYS_EXECVE:
        if (!exec(task, frame.rdi, frame.rsi, frame.rdx)) frame.rax = error;
        break;
    case SYS_BRK:
        if (frame.rdi >= heap_start && frame.rdi <= map_start)
            sbrk(process, int64_t(frame.rdi) - int64_t(process.mm->program_break));
        frame.rax = process.mm->program_break;
        break;
    case SYS_OS_TASK_SNAPSHOT: case SYS_OS_TASK_IO_SNAPSHOT:
        frame.rax = task_snapshot(process, frame.rdi, frame.rsi,
                                  frame.rax == SYS_OS_TASK_SNAPSHOT ? sizeof(os_task_info) : sizeof(os_task_io));
        break;
    case SYS_POLL: poll_fds(task); break;
    case SYS_OS_IO_STATS: {
        UserBuffer buffer{};
        if (!prepare_user_buffer(process, frame.rdi, sizeof(os_io_stats), true, buffer)) {
            frame.rax = error;
            break;
        }
        auto stats = net::stats();
        stats.file_fills = fs::mapping_fills();
        stats.file_hits = fs::mapping_hits();
        buffer.copy_out(&stats, sizeof(stats));
        frame.rax = 0;
        break;
    }
    case SYS_FUTEX:
        if (frame.rsi == FUTEX_WAIT_PRIVATE && !frame.r10) futex_wait(task, frame.rdi, frame.rdx);
        else if (frame.rsi == FUTEX_WAKE_PRIVATE) frame.rax = futex_wake(process, frame.rdi, frame.rdx);
        else frame.rax = error;
        break;
    default: frame.rax = static_cast<uint64_t>(-38); break; // ENOSYS
    }
}

void tick() {
    if (am::cpu_id() != 0) return;  // 全局时钟只按 BSP 的 LAPIC tick 加一。
    ++ticks;
    for (auto& process : processes) {
        if (!process.pid || process.exited) continue;
        for (auto* task : process.threads) {
            if (task && task->wait_reason == WaitReason::sleep && task->wait_value <= ticks) wake(*task);
            if (task && task->wait_reason == WaitReason::io && task->poll_deadline &&
                task->poll_deadline <= ticks) wake(*task);
        }
    }
}

void return_to_user(Task& task) {
    am::set_user_fs_base(task.user_fs_base);
    const auto bit = 1u << am::cpu_id();
    if (__atomic_fetch_or(&task.group->mm->active, bit, __ATOMIC_RELAXED) & bit) am::halt(1);
}

void leave_user(Task& task) {
    am::leave_user_space();
    const auto bit = 1u << am::cpu_id();
    if (!(__atomic_fetch_and(&task.group->mm->active, ~bit, __ATOMIC_RELEASE) & bit)) am::halt(1);
}

void set_baseline(size_t value, bool selftest) { free_baseline = value; expect_cow = selftest; }

void check_finished() {
    if (init_status < 0 || live_processes != 0) return;
    pmm::reclaim_empty_slabs();
    if (pmm::free_pages() != free_baseline) return;
    if (!init_status && (!expect_cow || copied != 0)) {
        if (expect_cow) am::print("COW and process page reclamation ok\n");
        am::print("user exit 0\n");
        am::halt(0);
    }
    am::print("user exit failed\n");
    am::halt(1);
}

} // namespace process
} // namespace kernel
