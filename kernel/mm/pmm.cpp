#include "pmm.hpp"
#include "kernel/sync.hpp"

namespace pmm {
namespace {

constexpr unsigned max_order = 15;  // 128 MiB 的演示机，页大小为 4 KiB。
constexpr unsigned max_frames = 1u << max_order;
constexpr int none = -1;
constexpr unsigned pcp_orders = 3; // 1、2、4 页块。
constexpr unsigned batch_pages = 8, high_pages = 32; // 均以基本页计。

struct Frame {
    uint32_t references;
    int next, previous;
    uint8_t order;
    int8_t buddy_order; // 仅 buddy 锁可访问；-1 表示不在共享空闲链上。
};

Frame frames[max_frames];
int heads[max_order + 1];
uintptr_t first_pfn;
struct alignas(64) PageCache {
    kernel::SpinLock lock;
    int heads[pcp_orders];
    unsigned pages;
};
PageCache caches[am::max_cpus];
unsigned total, buddy_pages;
kernel::SpinLock lock;

[[noreturn]] void invalid() { am::print("pmm invariant failed\n"); am::halt(1); }

void push(int index, unsigned order) {
    const auto old = heads[order];
    auto& frame = frames[index];
    frame.next = old;
    frame.previous = none;
    frame.buddy_order = static_cast<int8_t>(order);
    if (old != none) frames[old].previous = index;
    heads[order] = index;
}

void unlink(int index) {
    const auto& node = frames[index];
    if (node.previous == none) heads[node.buddy_order] = node.next;
    else frames[node.previous].next = node.next;
    if (node.next != none) frames[node.next].previous = node.previous;
    frames[index].buddy_order = none;
}

int index_of(void* page) {
    const auto address = reinterpret_cast<uintptr_t>(page);
    const auto pfn = address / am::page_size;
    if (address % am::page_size || pfn < first_pfn || pfn - first_pfn >= total) invalid();
    return static_cast<int>(pfn - first_pfn);
}

int take_buddy(unsigned order) {
    auto found = order;
    while (found <= max_order && heads[found] == none) ++found;
    if (found > max_order) return none;
    const auto index = heads[found];
    unlink(index);
    while (found > order) {
        --found;
        push(index + (1 << found), found);
    }
    buddy_pages -= 1u << order;
    return index;
}

void give_buddy(int index, unsigned order) {
    buddy_pages += 1u << order;
    while (order < max_order) {
        const auto pfn = (first_pfn + static_cast<unsigned>(index)) ^ (uintptr_t{1} << order);
        if (pfn < first_pfn || pfn - first_pfn >= total) break;
        const auto buddy = static_cast<int>(pfn - first_pfn);
        if (frames[buddy].buddy_order != static_cast<int>(order)) break;
        unlink(buddy);
        if (buddy < index) index = buddy;
        ++order;
    }
    push(index, order);
}

// PCP 的链表复用空闲块头的 next，只有本地缓存锁持有者能修改。
void cache_push(PageCache& cache, unsigned order, int index) {
    frames[index].next = cache.heads[order];
    cache.heads[order] = index;
    cache.pages += 1u << order;
}

int cache_pop(PageCache& cache, unsigned order) {
    const int index = cache.heads[order];
    cache.heads[order] = frames[index].next;
    cache.pages -= 1u << order;
    return index;
}

void drain_to(PageCache& cache, unsigned target) {
    for (unsigned order = 0; order < pcp_orders; ++order)
        while (cache.pages > target && cache.heads[order] != none)
            give_buddy(cache_pop(cache, order), order);
}

// 慢路径同时查看所有缓存。锁序固定为 PCP（按 CPU 号）→ buddy。
struct AllPageLocks {
    kernel::IrqScope irq;
    AllPageLocks() {
        for (auto& cache : caches) cache.lock.lock();
        lock.lock();
    }
    ~AllPageLocks() {
        lock.unlock();
        for (auto& cache : caches) cache.lock.unlock();
    }
};

int take_block(unsigned order) {
    if (order >= pcp_orders) {
        kernel::IrqGuard guard{lock};
        return take_buddy(order);
    }
    kernel::IrqScope irq;
    auto& cache = caches[am::cpu_id()];
    kernel::IrqGuard local{cache.lock};
    if (cache.heads[order] == none) {
        kernel::IrqGuard shared{lock};
        for (unsigned i = 0; i < (batch_pages >> order); ++i) {
            const auto index = take_buddy(order);
            if (index == none) break;
            cache_push(cache, order, index);
        }
    }
    return cache.heads[order] == none ? none : cache_pop(cache, order);
}

} // namespace

void init(am::Memory memory) {
    first_pfn = (memory.begin + am::page_size - 1) / am::page_size;
    const auto end = memory.end / am::page_size;
    if (end <= first_pfn || end - first_pfn > max_frames) invalid();
    buddy_pages = total = static_cast<unsigned>(end - first_pfn);
    for (auto& head : heads) head = none;

    for (auto& cache : caches)
        for (auto& head : cache.heads) head = none;
    for (unsigned i = 0; i < total; ++i) frames[i].buddy_order = none;

    // 和 Linux buddy 一样按物理页号对齐块。引导后剩余内存无需是 2 的幂。
    for (unsigned index = 0; index < total;) {
        unsigned order = max_order;
        while ((1u << order) > total - index || (first_pfn + index) % (1u << order)) --order;
        push(static_cast<int>(index), order);
        index += 1u << order;
    }
}

void* allocate(unsigned order) {
    if (order > max_order) return nullptr;
    auto index = take_block(order);
    if (index == none) {
        // 一对伙伴可能分散在两个 CPU 的 PCP，回流后再尝试合并分配。
        AllPageLocks guards;
        for (auto& cache : caches) drain_to(cache, 0);
        index = take_buddy(order);
        if (index == none) return nullptr;
    }
    frames[index].order = static_cast<uint8_t>(order);
    __atomic_store_n(&frames[index].references, 1, __ATOMIC_RELEASE);
    return reinterpret_cast<void*>((first_pfn + static_cast<unsigned>(index)) * am::page_size);
}

void release(void* page) {
    const auto index = index_of(page);
    auto& frame = frames[index];
    const auto previous = __atomic_fetch_sub(&frame.references, 1, __ATOMIC_ACQ_REL);
    if (!previous) invalid();
    if (previous != 1) return;
    const auto order = frame.order;
    if (order >= pcp_orders) {
        kernel::IrqGuard guard{lock};
        give_buddy(index, order);
        return;
    }
    kernel::IrqScope irq;
    auto& cache = caches[am::cpu_id()];
    kernel::IrqGuard local{cache.lock};
    cache_push(cache, order, index);
    if (cache.pages >= high_pages) {
        kernel::IrqGuard shared{lock};
        drain_to(cache, cache.pages - batch_pages);
    }
}

void retain(void* page) {
    auto& frame = frames[index_of(page)];
    if (frame.order != 0) invalid();
    const auto old = __atomic_fetch_add(&frame.references, 1, __ATOMIC_RELAXED);
    if (!old || old == UINT32_MAX) invalid();
}

unsigned references(void* page) {
    auto count = __atomic_load_n(&frames[index_of(page)].references, __ATOMIC_RELAXED);
    if (!count) invalid();
    return count;
}

size_t free_pages() {
    AllPageLocks guards;
    size_t count = buddy_pages;
    for (auto& cache : caches) count += cache.pages;
    return count;
}

void clear_page(void* page) {
    if (!page) invalid();
    auto* words = static_cast<uint64_t*>(page);
    for (size_t i = 0; i < am::page_size / sizeof(*words); ++i) words[i] = 0;
}

void* zero_page() {
    auto* page = allocate(0);
    if (page) clear_page(page);
    return page;
}

void selftest() {
    const auto before = free_pages();
    auto* block = allocate(4);
    auto* page = allocate(0);
    if (!block || !page || reinterpret_cast<uintptr_t>(block) % (16 * am::page_size)) invalid();
    retain(page);
    release(page);
    if (references(page) != 1 || free_pages() != before - 17) invalid();
    release(page);
    release(block);
    if (free_pages() != before) invalid();
    block = allocate(4);
    if (!block) invalid();
    release(block);

    // 启动自测时尚未启动其它核。耗尽剩余页，留一块可独立观察的连续八页。
    auto* island = allocate(3);
    if (!island) invalid();
    void* held = nullptr;
    for (int order = max_order; order >= 0; --order) {
        while (auto* chunk = allocate(static_cast<unsigned>(order))) {
            *static_cast<void**>(chunk) = held;
            held = chunk;
        }
    }
    if (free_pages() || allocate(0)) invalid();
    release(island);
    void* singles[batch_pages];
    for (auto& single : singles) {
        single = allocate(0);
        if (!single) invalid();
    }
    for (auto* single : singles) release(single);
    {
        AllPageLocks guards;
        if (buddy_pages || caches[am::cpu_id()].pages != batch_pages) invalid();
    }
    if (allocate(3) != island) invalid(); // 必须从 PCP 回流才能拼回原块。
    release(island);
    while (held) {
        auto* next = *static_cast<void**>(held);
        release(held);
        held = next;
    }
    if (free_pages() != before) invalid();
    am::print("pcp pressure drain and buddy coalescing ok\n");
}

} // namespace pmm
