#include "boot.hpp"

#include "am/disk.hpp"
#include "kernel/fs/fs.hpp"
#include "kernel/mm/pmm.hpp"

namespace boot_tests {
namespace {

kernel::Task* init_task;
kernel::Semaphore test_sem;
unsigned workers_started, tests_remaining = 3, test_done, timer_events;
bool test_fairness;
uint64_t fair_runtime[2];

constexpr unsigned batch = 24;
struct alignas(64) AllocationBatch { void* pages[batch]; };
AllocationBatch batches[am::max_cpus];
unsigned arrived, generation;

void barrier() {
    const auto old = __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
    if (__atomic_add_fetch(&arrived, 1, __ATOMIC_ACQ_REL) == am::cpu_count()) {
        __atomic_store_n(&arrived, 0, __ATOMIC_RELAXED);
        __atomic_add_fetch(&generation, 1, __ATOMIC_RELEASE);
        return;
    }
    while (__atomic_load_n(&generation, __ATOMIC_ACQUIRE) == old) asm volatile("pause");
}

void test_allocator_on_cpu() {
    const auto cpu = am::cpu_id();
    const auto neighbor = (cpu + 1) % am::cpu_count();
    // 各核先拿一个 128 字节槽，交给邻核释放，再观察本地链与 slab 共享链的顺序。
    auto* first = pmm::allocate_object(128, 8);
    if (!first) am::halt(1);
    batches[cpu].pages[0] = first;
    barrier();
    pmm::release_object(batches[neighbor].pages[0], 128, 8);
    barrier();
    void* slots[32];
    unsigned used = 0;
    do {
        if (used == 32) am::halt(1);
        slots[used] = pmm::allocate_object(128, 8);
        if (!slots[used]) am::halt(1);
        ++used;
    } while (slots[used - 1] != first);
    if ((used == 1) != (cpu == neighbor)) am::halt(1);
    while (used) pmm::release_object(slots[--used], 128, 8);
    barrier();
    if (cpu == 0) am::print("slub local and returned freelist reuse ok\n");
    for (unsigned round = 0; round < 16; ++round) {
        for (unsigned i = 0; i < batch; ++i) {
            auto* page = static_cast<uint64_t*>(pmm::allocate(i % 3));
            if (!page) am::halt(1);
            batches[cpu].pages[i] = page;
            *page = (uint64_t{round} << 32) | (cpu << 16) | i;
        }
        barrier();
        for (unsigned i = 0; i < batch; ++i) {
            auto* page = static_cast<const uint64_t*>(batches[neighbor].pages[i]);
            if (*page != ((uint64_t{round} << 32) | (neighbor << 16) | i)) am::halt(1);
        }
        barrier();
        for (auto* page : batches[neighbor].pages) pmm::release(page);
        barrier();
    }
    constexpr size_t sizes[] = {24, 48, 96, 200, 500, 1000, 2000, 7000};
    for (unsigned round = 0; round < 8; ++round) {
        for (unsigned i = 0; i < batch; ++i) {
            const auto size = sizes[(round + i) % 8];
            auto* object = static_cast<uint64_t*>(pmm::allocate_object(size, 32));
            if (!object || reinterpret_cast<uintptr_t>(object) % 32) am::halt(1);
            batches[cpu].pages[i] = object;
            *object = (uint64_t{round} << 32) | (cpu << 16) | i;
        }
        barrier();
        for (unsigned i = 0; i < batch; ++i) {
            auto* object = static_cast<const uint64_t*>(batches[neighbor].pages[i]);
            if (*object != ((uint64_t{round} << 32) | (neighbor << 16) | i)) am::halt(1);
        }
        barrier();
        for (unsigned i = 0; i < batch; ++i) {
            pmm::release_object(batches[neighbor].pages[i], sizes[(round + i) % 8], 32);
        }
        barrier();
    }
}

void start_secondary() {
    test_allocator_on_cpu();
    while (!__atomic_load_n(&workers_started, __ATOMIC_ACQUIRE)) asm volatile("pause");
    kernel::run_cpu();
}

void busy_thread(void*) {
    // 故意不 yield。同一核要等硬件时钟中断才有机会切到其它线程。
    while (!__atomic_load_n(&test_done, __ATOMIC_ACQUIRE)) asm volatile("pause");
}

void consumer(void*) {
    kernel::down(test_sem);
    __atomic_store_n(&test_done, 1, __ATOMIC_RELEASE);
}

void producer(void*) {
    while (!__atomic_load_n(&test_sem.blocks, __ATOMIC_ACQUIRE)) asm volatile("pause");
    kernel::up(test_sem);
}

void weighted_loop(void*) {
    while (__atomic_load_n(&timer_events, __ATOMIC_ACQUIRE) < 96) asm volatile("pause");
}

void check_fairness() {
    const auto low = fair_runtime[0];
    const auto high = fair_runtime[1];
    am::print("weighted runtime low="); am::hex(low);
    am::print(" high="); am::hex(high); am::print("\n");
    if (!low || high * 2 < low * 3 || high * 2 > low * 5) am::halt(1);
    am::print("weighted CPU share ok\n");
}

void test_disk() {
    constexpr unsigned sector = 4095;
    unsigned char saved[am::disk::sector_size];
    unsigned char data[am::disk::sector_size];
    unsigned char output[am::disk::sector_size];
    for (unsigned i = 0; i < sizeof(data); ++i) data[i] = static_cast<unsigned char>(i * 7 + 3);
    if (!am::disk::read(sector, saved) || !am::disk::write(sector, data) || !am::disk::flush() ||
        !am::disk::read(sector, output)) am::halt(1);
    for (unsigned i = 0; i < sizeof(data); ++i) if (data[i] != output[i]) am::halt(1);
    if (!am::disk::write(sector, saved) || !am::disk::flush()) am::halt(1);
    am::print("ATA sector read/write/flush ok\n");
}

void test_filesystem() {
    const auto dir = fs::create(fs::root, "/.boot-test", fs::directory);
    const auto file = fs::create(dir, "original", fs::regular);
    if (!dir || !file || fs::lookup(dir, "../.boot-test/.") != dir) am::halt(1);
    unsigned char input[fs::io_limit];
    unsigned char output[fs::io_limit];
    for (unsigned i = 0; i < sizeof(input); ++i) input[i] = static_cast<unsigned char>(i ^ (i >> 8));
    if (fs::write(file, 0, input, sizeof(input)) != sizeof(input) ||
        !fs::link(dir, "original", "alias")) am::halt(1);
    fs::Inode removed;
    if (!fs::unlink(dir, "original", removed) || removed != file || fs::lookup(dir, "alias") != file ||
        fs::read(file, 0, output, sizeof(output)) != sizeof(output)) am::halt(1);
    for (unsigned i = 0; i < sizeof(input); ++i) if (input[i] != output[i]) am::halt(1);
    const auto hits = fs::cache_hits();
    if (fs::read(file, 0, output, sizeof(output)) != sizeof(output) || fs::cache_hits() <= hits) am::halt(1);
    if (!fs::unlink(dir, "alias", removed) || removed != file || !fs::reap(file) ||
        !fs::unlink(fs::root, "/.boot-test", removed) || removed != dir || !fs::reap(dir)) am::halt(1);
    am::print("filesystem directories, hard links and blocks ok\n");
}

} // namespace

void journal_mode() {
    if (am::boot_option("journal-crash")) {
        fs::crash_after_commit();
        fs::create(fs::root, "/recovered", fs::regular);
        am::halt(1);
    }
    if (am::boot_option("journal-recover")) {
        if (!fs::lookup(fs::root, "/recovered")) am::halt(1);
        am::print("filesystem recovery visible after reboot\n");
        am::halt(0);
    }
}

void check_storage() {
    test_disk();
    test_filesystem();
}

void check_memory(size_t baseline) {
    pmm::selftest();
    am::start_cpus(start_secondary);
    test_allocator_on_cpu();
    pmm::reclaim_empty_slabs();
    if (pmm::free_pages() != baseline) am::halt(1);
    am::print("pmm cross-cpu allocation/free ok; cpus=");
    am::put(static_cast<char>('0' + am::cpu_count()));
    am::put('\n');
}

void start_scheduler(kernel::Task& init, bool fairness) {
    init_task = &init;
    test_fairness = fairness;
    if (!kernel::create_thread(busy_thread, nullptr) || !kernel::create_thread(consumer, nullptr) ||
        !kernel::create_thread(producer, nullptr)) am::halt(1);
    if (test_fairness) {
        if (am::cpu_count() != 1 || !kernel::create_thread(weighted_loop, nullptr, 1024) ||
            !kernel::create_thread(weighted_loop, reinterpret_cast<void*>(1), 2048)) am::halt(1);
        tests_remaining += 2;
    }
    __atomic_store_n(&workers_started, 1, __ATOMIC_RELEASE);
}

void tick() {
    if (init_task) __atomic_add_fetch(&timer_events, 1, __ATOMIC_RELEASE);
}

void on_thread_exit(const kernel::Task& task) {
    if (!init_task) return;
    if (task.entry == weighted_loop) {
        fair_runtime[reinterpret_cast<uintptr_t>(task.argument)] = task.runtime;
    }
    if (--tests_remaining != 0) return;
    if (!test_done || test_sem.blocks != 1 ||
        (am::cpu_count() == 1 && !__atomic_load_n(&timer_events, __ATOMIC_RELAXED))) am::halt(1);
    if (test_fairness) check_fairness();
    am::print("scheduler preemption and semaphore handoff ok\n");
    kernel::ready(*init_task);
    init_task = nullptr;
}

} // namespace boot_tests
