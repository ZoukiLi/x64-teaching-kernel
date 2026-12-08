#pragma once

#include "am/am.hpp"
#include "kernel/fs/fs.hpp"

namespace elf {

inline constexpr size_t max_pages = 256;
inline constexpr size_t path_capacity = 128;
inline constexpr size_t max_args = 8;

struct Arguments {
    size_t count;
    char text[max_args][path_capacity];
    size_t env_count{};
    char env[max_args][path_capacity]{};
};

struct Page { uintptr_t address; void* physical; am::Access access; };
struct Image {
    am::AddressSpace space;
    Page pages[max_pages];
    size_t count;
    uintptr_t entry, stack;
};

bool load(fs::Inode executable, const Arguments& args, Image& image);
void destroy(Image& image);

} // namespace elf
