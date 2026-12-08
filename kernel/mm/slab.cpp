#include "pmm.hpp"
#include "kernel/sync.hpp"

#include <new>

namespace pmm {
namespace {

constexpr unsigned classes = 7; // 槽宽 32、64、…、2048 字节。
constexpr uint64_t magic = 0x534c414250414745;

// 仅当槽空闲时，复用它的前一个指针宽度保存下一项。
struct Slot { Slot* next; };
struct Slab {
    uint64_t tag;
    unsigned size_class, capacity, shared_free;
    bool active;
    Slot* freelist;
    Slab *previous, *next;
    uint64_t live[2]; // 保留教学内核的重复释放检查；选槽只需弹出链表头。
};
struct alignas(64) CpuCache {
    kernel::SpinLock lock;
    Slab* active;
    Slot* freelist;
};
struct ClassCache {
    kernel::SpinLock lock;
    Slab* partial; // 仅含未被 CPU 持有、仍有可用槽的 slab。
};
CpuCache caches[am::max_cpus][classes];
ClassCache shared[classes];

[[noreturn]] void invalid() { am::print("slub invariant failed\n"); am::halt(1); }

size_t slot_width(unsigned cls) { return size_t{32} << cls; }
size_t slots_begin(size_t width) { return (sizeof(Slab) + width - 1) & ~(width - 1); }

size_t required(size_t bytes, size_t alignment) {
    return bytes > alignment ? bytes : alignment;
}

unsigned large_order(size_t bytes) {
    const auto pages = (bytes - 1) / am::page_size + 1;
    return pages == 1 ? 0 : static_cast<unsigned>(64 - __builtin_clzll(pages - 1));
}

void link_partial(ClassCache& cache, Slab& slab) {
    slab.previous = nullptr;
    slab.next = cache.partial;
    if (slab.next) slab.next->previous = &slab;
    cache.partial = &slab;
}

void unlink_partial(ClassCache& cache, Slab& slab) {
    if (slab.previous) slab.previous->next = slab.next;
    else cache.partial = slab.next;
    if (slab.next) slab.next->previous = slab.previous;
}

// 新 slab 从页分配器取得一页，页首保存描述符，余下位置串成空闲链。
Slab* new_slab(unsigned cls) {
    auto* storage = allocate(0);
    if (!storage) return nullptr;
    auto* slab = new (storage) Slab{};
    slab->tag = magic;
    slab->size_class = cls;
    auto* base = static_cast<unsigned char*>(storage);
    const auto width = slot_width(cls);
    for (size_t off = slots_begin(width); off + width <= am::page_size; off += width) {
        slab->freelist = new (base + off) Slot{slab->freelist};
        ++slab->capacity;
    }
    slab->shared_free = slab->capacity;
    return slab;
}

void discard(Slab* slab) {
    slab->~Slab();
    release(slab);
}

// 同时持有本核缓存锁与大小类锁。移交本地链后，空 slab 退页，半满 slab 可供别核接管。
void deactivate(CpuCache& cpu, ClassCache& cache) {
    auto* slab = cpu.active;
    while (cpu.freelist) {
        auto* slot = cpu.freelist;
        cpu.freelist = slot->next;
        slot->next = slab->freelist;
        slab->freelist = slot;
        ++slab->shared_free;
    }
    cpu.active = nullptr;
    slab->active = false;
    if (slab->shared_free == slab->capacity) discard(slab);
    else if (slab->shared_free) link_partial(cache, *slab);
}

// 本地链耗尽时先接回远端归还的槽，再尝试共享 partial，最后才分配新页。
bool refill(CpuCache& cpu, unsigned cls) {
    auto& cache = shared[cls];
    kernel::IrqGuard guard{cache.lock};
    if (cpu.active && !cpu.active->freelist) deactivate(cpu, cache);
    if (!cpu.active) {
        auto* slab = cache.partial;
        if (slab) unlink_partial(cache, *slab);
        else slab = new_slab(cls);
        if (!slab) return false;
        cpu.active = slab;
        slab->active = true;
    }
    cpu.freelist = cpu.active->freelist;
    cpu.active->freelist = nullptr;
    cpu.active->shared_free = 0;
    return true;
}

unsigned slot_index(const Slab& slab, const void* object) {
    const auto width = slot_width(slab.size_class);
    const auto begin = reinterpret_cast<uintptr_t>(&slab) + slots_begin(width);
    const auto offset = reinterpret_cast<uintptr_t>(object) - begin;
    if (offset % width || offset / width >= slab.capacity) invalid();
    return static_cast<unsigned>(offset / width);
}

void* take_slot(unsigned cls) {
    kernel::IrqScope irq;
    auto& cpu = caches[am::cpu_id()][cls];
    kernel::IrqGuard local{cpu.lock};
    if (!cpu.freelist && !refill(cpu, cls)) return nullptr;
    auto* slot = cpu.freelist;
    cpu.freelist = slot->next;
    const auto index = slot_index(*cpu.active, slot);
    const auto bit = uint64_t{1} << (index % 64);
    if (__atomic_fetch_or(&cpu.active->live[index / 64], bit, __ATOMIC_RELAXED) & bit) invalid();
    return slot;
}

} // namespace

void* allocate_object(size_t bytes, size_t alignment) {
    if (!bytes || !alignment || (alignment & (alignment - 1)) || alignment > am::page_size) return nullptr;
    const auto need = required(bytes, alignment);
    if (need > 2048) return allocate(large_order(need));
    unsigned cls = 0;
    while (slot_width(cls) < need) ++cls;
    if (auto* slot = take_slot(cls)) return slot;
    // 慢路径：别核当前 slab 可能占着整张空页或部分空槽，移交之后再试。
    reclaim_empty_slabs();
    return take_slot(cls);
}

void release_object(void* object, size_t bytes, size_t alignment) {
    if (required(bytes, alignment) > 2048) { release(object); return; }
    const auto base = reinterpret_cast<uintptr_t>(object) & ~(am::page_size - 1);
    auto& slab = *reinterpret_cast<Slab*>(base);
    const auto cls = slab.size_class;
    if (slab.tag != magic || cls >= classes || required(bytes, alignment) > slot_width(cls)) invalid();
    const auto index = slot_index(slab, object);
    const auto bit = uint64_t{1} << (index % 64);
    if (!(__atomic_fetch_and(&slab.live[index / 64], ~bit, __ATOMIC_RELAXED) & bit)) invalid();

    kernel::IrqScope irq;
    auto& cpu = caches[am::cpu_id()][cls];
    kernel::IrqGuard local{cpu.lock};
    if (cpu.active == &slab) {
        cpu.freelist = new (object) Slot{cpu.freelist};
        return;
    }
    // 远端释放只碰 slab 的共享链，不写归属 CPU 的本地链。
    auto& cache = shared[cls];
    kernel::IrqGuard guard{cache.lock};
    slab.freelist = new (object) Slot{slab.freelist};
    if (++slab.shared_free == 1 && !slab.active) link_partial(cache, slab);
    if (!slab.active && slab.shared_free == slab.capacity) {
        unlink_partial(cache, slab);
        discard(&slab);
    }
}

void reclaim_empty_slabs() {
    for (auto& local : caches) {
        for (unsigned cls = 0; cls < classes; ++cls) {
            auto& cpu = local[cls];
            kernel::IrqGuard guard{cpu.lock};
            if (!cpu.active) continue;
            kernel::IrqGuard shared_guard{shared[cls].lock};
            deactivate(cpu, shared[cls]);
        }
    }
}

} // namespace pmm
