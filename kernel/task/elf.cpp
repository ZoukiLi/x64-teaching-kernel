#include "elf.hpp"
#include "kernel/mm/pmm.hpp"

#include <elf.h>

extern "C" void* memcpy(void*, const void*, size_t);

namespace elf {
namespace {

bool read(fs::Inode inode, size_t offset, void* output, size_t count) {
    auto* bytes = static_cast<unsigned char*>(output);
    while (count) {
        const auto chunk = count <= fs::io_limit ? count : fs::io_limit;
        if (fs::read(inode, offset, bytes, chunk) != static_cast<int>(chunk)) return false;
        offset += chunk;
        bytes += chunk;
        count -= chunk;
    }
    return true;
}

bool in_file(uint64_t offset, uint64_t bytes, uint64_t length) {
    return offset <= length && bytes <= length - offset;
}

Page* add_page(Image& image, uintptr_t address, am::Access access) {
    if (image.count == max_pages) return nullptr;
    am::Mapping exists{};
    if (am::lookup(image.space, address, exists)) return nullptr;
    auto* physical = pmm::zero_page();
    if (!physical) return nullptr;
    if (!am::map(image.space, address, physical, access)) { pmm::release(physical); return nullptr; }
    auto& page = image.pages[image.count++];
    page = {address, physical, access};
    return &page;
}

bool load_segment(fs::Inode inode, const Elf64_Phdr& segment, uint32_t length, Image& image) {
    constexpr uintptr_t upper = am::user_begin + 0x100000;
    if (segment.p_filesz > segment.p_memsz || !in_file(segment.p_offset, segment.p_filesz, length) ||
        ((segment.p_vaddr ^ segment.p_offset) & (am::page_size - 1)) ||
        segment.p_vaddr < am::user_begin || segment.p_vaddr >= upper ||
        segment.p_memsz > upper - segment.p_vaddr ||
        (segment.p_flags & (PF_W | PF_X)) == (PF_W | PF_X)) return false;
    const auto access = segment.p_flags & PF_X ? am::Access::execute
                        : segment.p_flags & PF_W ? am::Access::write : am::Access::read;
    const auto va = segment.p_vaddr;
    const auto file_end = va + segment.p_filesz;
    const auto mem_end = va + segment.p_memsz;
    for (auto p = va & ~(am::page_size - 1); p < mem_end; p += am::page_size) {
        const auto* page = add_page(image, p, access);
        if (!page) return false;
        const auto begin = p > va ? p : va;
        const auto end = p + am::page_size < file_end ? p + am::page_size : file_end;
        if (begin < end && !read(inode, segment.p_offset + begin - va,
                                 static_cast<unsigned char*>(page->physical) + begin - p, end - begin)) return false;
    }
    return true; // BSS 与页尾天然为零。
}

bool fill_stack(const Arguments& args, Image& image) {
    const auto address = am::user_end - am::page_size;
    const auto* page = add_page(image, address, am::Access::write);
    if (!page || args.count > max_args || args.env_count > max_args) return false;
    uintptr_t words[1 + max_args + 1 + max_args + 1 + 2]{};
    words[0] = args.count;
    size_t next = 1;
    auto* output = static_cast<unsigned char*>(page->physical);
    size_t cursor = am::page_size;
    auto strings = [&](size_t count, const char (*items)[path_capacity]) {
        for (size_t i = 0; i < count; ++i) {
            size_t length = 0;
            while (length < path_capacity && items[i][length]) ++length;
            if (length == path_capacity || length + 1 > cursor) return false;
            cursor -= length + 1;
            memcpy(output + cursor, items[i], length + 1);
            words[next++] = address + cursor;
        }
        ++next; // argv / envp 以空指针结尾。
        return true;
    };
    if (!strings(args.count, args.text) || !strings(args.env_count, args.env)) return false;
    const size_t bytes = (next + 2) * sizeof(uintptr_t); // AT_NULL, 0
    if (cursor < bytes) return false;
    cursor = (cursor - bytes) & ~size_t{15};
    memcpy(output + cursor, words, bytes);
    image.stack = address + cursor;
    return true;
}

} // namespace

bool load(fs::Inode executable, const Arguments& args, Image& image) {
    // Linux exec 类比：先完整准备新的地址空间，成功后调用方才替换旧 mm。
    fs::Info info;
    Elf64_Ehdr header;
    if (!fs::stat(executable, info) || info.type != fs::regular ||
        !read(executable, 0, &header, sizeof(header)) ||
        header.e_ident[0] != ELFMAG0 || header.e_ident[1] != ELFMAG1 ||
        header.e_ident[2] != ELFMAG2 || header.e_ident[3] != ELFMAG3 ||
        header.e_ident[EI_CLASS] != ELFCLASS64 || header.e_ident[EI_DATA] != ELFDATA2LSB ||
        header.e_ident[EI_VERSION] != EV_CURRENT || header.e_version != EV_CURRENT ||
        header.e_type != ET_EXEC || header.e_machine != EM_X86_64 ||
        header.e_phentsize != sizeof(Elf64_Phdr) || header.e_phnum > 16 ||
        !in_file(header.e_phoff, header.e_phnum * sizeof(Elf64_Phdr), info.bytes)) return false;
    image.space = am::create_space();
    if (!image.space.root) return false;
    for (unsigned i = 0; i < header.e_phnum; ++i) {
        Elf64_Phdr segment;
        if (!read(executable, header.e_phoff + i * sizeof(segment), &segment, sizeof(segment))) return false;
        if (segment.p_type == PT_INTERP || segment.p_type == PT_DYNAMIC) return false;
        if (segment.p_type == PT_LOAD && segment.p_memsz && !load_segment(executable, segment, info.bytes, image)) {
            return false;
        }
    }
    am::Mapping entry{};
    if (!am::lookup(image.space, header.e_entry, entry) || !entry.executable || !fill_stack(args, image)) return false;
    image.entry = header.e_entry;
    return true;
}

void destroy(Image& image) {
    am::destroy_space(image.space);
    while (image.count) pmm::release(image.pages[--image.count].physical);
}

} // namespace elf
