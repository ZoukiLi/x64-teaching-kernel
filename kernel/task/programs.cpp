#include "programs.hpp"

#include "kernel/fs/fs.hpp"

extern "C" const unsigned char smoke_image_start[], smoke_image_end[];
extern "C" const unsigned char programs_image_start[], programs_image_end[];

namespace kernel::programs {
namespace {

bool install_program(const char* name, const unsigned char* begin, size_t count) {
    auto inode = fs::lookup(fs::root, name);
    if (!inode) inode = fs::create(fs::root, name, fs::regular);
    fs::Info info;
    if (!fs::stat(inode, info) || info.type != fs::regular) return false;
    unsigned char block[fs::io_limit];
    bool current = info.bytes == count;
    for (size_t offset = 0; current && offset < count;) {
        const size_t length = count - offset <= sizeof(block) ? count - offset : sizeof(block);
        if (fs::read(inode, offset, block, length) != static_cast<int>(length)) return false;
        for (size_t i = 0; i < length; ++i) if (block[i] != begin[offset + i]) { current = false; break; }
        offset += length;
    }
    if (current) return true;
    if (!fs::truncate(inode)) return false;
    for (size_t offset = 0; offset < count;) {
        const size_t length = count - offset <= fs::io_limit ? count - offset : fs::io_limit;
        if (fs::write(inode, offset, begin + offset, length) != static_cast<int>(length)) return false;
        offset += length;
    }
    return true;
}

} // namespace

bool install_shell() {
    if (!fs::lookup(fs::root, "/bin") && !fs::create(fs::root, "/bin", fs::directory)) return false;
    constexpr size_t entry_size = fs::name_capacity + sizeof(uint32_t);
    auto current = reinterpret_cast<uintptr_t>(programs_image_start);
    const auto end = reinterpret_cast<uintptr_t>(programs_image_end);
    while (current < end) {
        if (end - current < entry_size) return false;
        const auto* header = reinterpret_cast<const unsigned char*>(current);
        char path[5 + fs::name_capacity] = "/bin/";
        size_t count = 0;
        for (size_t n = 0; n + 1 < fs::name_capacity && header[n]; ++n) {
            const auto c = header[n];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
            path[5 + n] = static_cast<char>(c);
        }
        for (unsigned i = 0; i < sizeof(uint32_t); ++i) count |= size_t{header[fs::name_capacity + i]} << (8 * i);
        current += entry_size;
        if (!header[0] || header[fs::name_capacity - 1] || !count || count > end - current ||
            !install_program(path, reinterpret_cast<const unsigned char*>(current), count)) return false;
        current += count;
    }
    return true;
}

bool install_smoke() {
    const auto bytes = reinterpret_cast<uintptr_t>(smoke_image_end) -
                       reinterpret_cast<uintptr_t>(smoke_image_start);
    return install_program(smoke_path, smoke_image_start, bytes);
}

} // namespace kernel::programs
