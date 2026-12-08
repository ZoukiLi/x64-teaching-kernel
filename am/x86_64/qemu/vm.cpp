#include "am/am.hpp"

extern "C" uint64_t am_boot_pml4[];

namespace am {
namespace {

constexpr uint64_t present = 1;
constexpr uint64_t writable = 2;
constexpr uint64_t user = 4;
constexpr uint64_t no_execute = uint64_t{1} << 63;
constexpr uint64_t physical_mask = 0x000ffffffffff000;
constexpr unsigned levels[] = {39, 30, 21};
constexpr size_t user_slot = user_begin >> 39;
AllocatePage alloc_page;
ReleasePage free_page;

uint64_t* table(uintptr_t physical) {
    return reinterpret_cast<uint64_t*>(physical & physical_mask);
}

uint64_t* new_table() {
    auto* page = static_cast<uint64_t*>(alloc_page());
    if (page) for (size_t index = 0; index < 512; ++index) page[index] = 0;
    return page;
}

// 内核决定分配和权限。AM 只负责 x86-64 四级页表的硬件格式。
uint64_t* walk(AddressSpace space, uintptr_t address, bool create) {
    if (!space.root || address < user_begin || address >= user_end) return nullptr;
    auto* entries = table(space.root);
    for (const auto shift : levels) {
        auto& slot = entries[(address >> shift) & 511];
        if (!(slot & present)) {
            if (!create) return nullptr;
            auto* next = new_table();
            if (!next) return nullptr;
            slot = reinterpret_cast<uintptr_t>(next) | present | writable | user;
        }
        entries = table(slot);
    }
    return &entries[(address >> 12) & 511];
}

void local_invalidate(AddressSpace space, uintptr_t address) {
    uintptr_t active;
    asm volatile("mov %%cr3, %0" : "=r"(active));
    if (active == space.root) asm volatile("invlpg (%0)" : : "r"(address) : "memory");
}

void free_tables(uint64_t* entries, unsigned depth) {
    if (depth > 1) {
        for (unsigned index = 0; index < 512; ++index) {
            if (entries[index] & present) free_tables(table(entries[index]), depth - 1);
        }
    }
    free_page(entries);
}

} // namespace

void init_vm(AllocatePage allocate, ReleasePage release) {
    alloc_page = allocate;
    free_page = release;
}

AddressSpace create_space() {
    auto* root = new_table();
    if (!root) return {};
    root[0] = am_boot_pml4[0]; // 共享 supervisor 映射，用户态仍不能访问。
    return {reinterpret_cast<uintptr_t>(root)};
}

void destroy_space(AddressSpace& space) {
    if (!space.root) return;
    auto* root = table(space.root);
    if (root[user_slot] & present) free_tables(table(root[user_slot]), 3);
    free_page(root);
    space.root = 0;
}

bool map(AddressSpace space, uintptr_t address, void* page, Access access) {
    if (access == Access::none) return false; // 保护区只存在于 VMA，不能安装用户页表项。
    const auto physical = reinterpret_cast<uintptr_t>(page);
    if (!physical || ((address | physical) & (page_size - 1))) return false;
    auto* entry = walk(space, address, true);
    if (!entry) return false;
    *entry = physical | present | user | (access == Access::write ? writable : 0) |
             (access != Access::execute ? no_execute : 0);
    local_invalidate(space, address);
    return true;
}

bool unmap(AddressSpace space, uintptr_t address) {
    if (address & (page_size - 1)) return false;
    auto* entry = walk(space, address, false);
    if (!entry || !(*entry & present)) return false;
    *entry = 0;
    local_invalidate(space, address);
    return true;
}

bool lookup(AddressSpace space, uintptr_t address, Mapping& result) {
    const auto* entry = walk(space, address, false);
    if (!entry || !(*entry & present)) return false;
    result = {(*entry & physical_mask) | (address & (page_size - 1)),
              bool(*entry & writable), !(*entry & no_execute)};
    return true;
}

uintptr_t kernel_root() { return reinterpret_cast<uintptr_t>(am_boot_pml4); }

void leave_user_space() {
    const auto root = kernel_root();
    asm volatile("mov %0, %%cr3" : : "r"(root) : "memory");
}

} // namespace am
