#include "fs.hpp"
#include "am/am.hpp"
#include "am/disk.hpp"
#include "kernel/mm/pmm.hpp"

extern "C" void* memcpy(void*, const void*, size_t);

namespace fs {
namespace {

constexpr unsigned block_size = am::disk::sector_size;
constexpr uint32_t volume_magic = 0x4f534c42;
constexpr uint32_t log_magic = 0x4f534c4a;
constexpr uint32_t inode_count = 64;
constexpr uint32_t bitmap_block = inode_count + 1;
constexpr uint32_t log_header = bitmap_block + 1;
constexpr uint32_t log_capacity = 16;
constexpr uint32_t data_begin = log_header + 1 + log_capacity;
constexpr uint32_t data_end = 4095; // last sector belongs to the ATA self-test
constexpr uint32_t direct_count = 125;

// 弱索引只指向仍被映射持有的页。按 inode 和页号查找，最后一次 unmap 即可还页。
constexpr size_t file_pages = (direct_count * block_size + am::page_size - 1) / am::page_size;
void* mapped_pages[inode_count + 1][file_pages];
uint64_t page_hits, page_fills;

struct Node {
    uint32_t type, links, size;
    uint32_t blocks[direct_count];
};
struct Superblock { uint32_t magic, version, data_start, data_stop; };
struct LogRecord {
    uint32_t magic, count, checksum;
    uint32_t blocks[log_capacity];
};
struct Block { alignas(8) unsigned char data[block_size]; };
static_assert(sizeof(Node) == block_size);

bool cut_power;

struct CacheEntry { uint32_t number; uint64_t age; Block data; };
CacheEntry cache[32];
uint64_t cache_clock, hits;

CacheEntry& cache_slot(uint32_t number) {
    auto* oldest = &cache[0];
    for (auto& entry : cache) {
        if (entry.age && entry.number == number) return entry;
        if (entry.age < oldest->age) oldest = &entry;
    }
    return *oldest;
}

// 类似 xv6 的 block cache。小系统用 32 槽 LRU 和写穿，日志仍负责提交顺序。
bool cached_read(uint32_t number, void* target) {
    auto& entry = cache_slot(number);
    if (entry.age && entry.number == number) {
        ++hits;
    } else {
        if (!am::disk::read(number, &entry.data)) { entry.age = 0; return false; }
        entry.number = number;
    }
    entry.age = ++cache_clock;
    memcpy(target, &entry.data, block_size);
    return true;
}

bool write_home(uint32_t number, const Block& block) {
    if (!am::disk::write(number, &block)) return false;
    auto& entry = cache_slot(number);
    entry = {number, ++cache_clock, block};
    return true;
}

uint32_t hash_byte(uint32_t hash, unsigned char byte) { return (hash ^ byte) * 16777619u; }

uint32_t checksum(uint32_t hash, uint32_t number, const Block& block) {
    for (unsigned i = 0; i < 4; ++i) hash = hash_byte(hash, static_cast<unsigned char>(number >> (8 * i)));
    for (const auto byte : block.data) hash = hash_byte(hash, byte);
    return hash;
}

bool journal_target(uint32_t block) {
    return (block >= 1 && block <= bitmap_block) || (block >= data_begin && block < data_end);
}

[[noreturn]] void io_error() {
    am::print("filesystem: device error during journal commit\n");
    am::halt(1);
}

bool recover() {
    Block header{};
    if (!am::disk::read(log_header, &header)) return false;
    LogRecord record{};
    memcpy(&record, &header, sizeof(record));
    if (!record.magic) return true;
    if (record.magic != log_magic || record.count == 0 || record.count > log_capacity) return false;

    uint32_t hash = 2166136261u;
    Block block;
    for (unsigned i = 0; i < record.count; ++i) {
        const auto target = record.blocks[i];
        if (!journal_target(target) || !am::disk::read(log_header + 1 + i, &block)) return false;
        hash = checksum(hash, target, block);
    }
    if (hash != record.checksum) return false;
    for (unsigned i = 0; i < record.count; ++i) {
        if (!am::disk::read(log_header + 1 + i, &block) || !write_home(record.blocks[i], block)) return false;
    }
    Block empty{};
    if (!am::disk::flush() || !am::disk::write(log_header, &empty) || !am::disk::flush()) return false;
    am::print("filesystem journal replay ok\n");
    return true;
}

struct Change { uint32_t number; Block block; };
Change changes[log_capacity];

// 与 xv6 redo log 类似，先写数据副本，再持久化提交头。提交头留在盘上时
// 恢复可幂等地重放。调度锁串行化当前教学实现的文件系统事务和 PIO 通道。
class Transaction {
public:
    bool get(uint32_t number, void* target) const {
        for (unsigned i = 0; i < size_; ++i) {
            if (changes[i].number != number) continue;
            memcpy(target, &changes[i].block, block_size);
            return true;
        }
        return cached_read(number, target);
    }

    bool put(uint32_t number, const void* source) {
        if (!journal_target(number)) return false;
        unsigned i = 0;
        while (i < size_ && changes[i].number != number) ++i;
        if (i == size_) {
            if (size_ == log_capacity) return false;
            ++size_;
            changes[i].number = number;
        }
        memcpy(&changes[i].block, source, block_size);
        return true;
    }

    void commit() const {
        if (!size_) return;
        LogRecord record{log_magic, size_, 2166136261u, {}};
        for (unsigned i = 0; i < size_; ++i) {
            const auto& change = changes[i];
            record.blocks[i] = change.number;
            record.checksum = checksum(record.checksum, change.number, change.block);
            if (!am::disk::write(log_header + 1 + i, &change.block)) io_error();
        }
        Block header{};
        memcpy(&header, &record, sizeof(record));
        if (!am::disk::flush() || !am::disk::write(log_header, &header) || !am::disk::flush()) io_error();
        if (cut_power) {
            am::print("filesystem stopped after journal commit\n");
            am::halt(42);
        }
        for (unsigned i = 0; i < size_; ++i) {
            if (!write_home(changes[i].number, changes[i].block)) io_error();
        }
        Block empty{};
        if (!am::disk::flush() || !am::disk::write(log_header, &empty) || !am::disk::flush()) io_error();
    }

private:
    unsigned size_{};
};

bool get_node(const Transaction& tx, Inode inode, Node& node) {
    return inode && inode <= inode_count && tx.get(inode, &node) &&
           node.type <= directory && node.size <= direct_count * block_size;
}

bool marked(const Block& bitmap, uint32_t block) {
    return bitmap.data[block / 8] & (1u << (block % 8));
}

void mark(Block& bitmap, uint32_t block, bool used) {
    const auto bit = static_cast<unsigned char>(1u << (block % 8));
    if (used) bitmap.data[block / 8] |= bit;
    else bitmap.data[block / 8] &= static_cast<unsigned char>(~bit);
}

uint32_t allocate_block(Transaction& tx) {
    Block bitmap;
    if (!tx.get(bitmap_block, &bitmap)) return 0;
    for (uint32_t block = data_begin; block < data_end; ++block) {
        if (marked(bitmap, block)) continue;
        mark(bitmap, block, true);
        return tx.put(bitmap_block, &bitmap) ? block : 0;
    }
    return 0;
}

bool free_blocks(Transaction& tx, Node& node) {
    Block bitmap;
    if (!tx.get(bitmap_block, &bitmap)) return false;
    for (auto& block : node.blocks) {
        if (!block) continue;
        if (block < data_begin || block >= data_end || !marked(bitmap, block)) return false;
        mark(bitmap, block, false);
        block = 0;
    }
    node.size = 0;
    return tx.put(bitmap_block, &bitmap);
}

int read_bytes(const Transaction& tx, const Node& node, size_t offset, void* output, size_t count) {
    if (offset >= node.size) return 0;
    if (count > node.size - offset) count = node.size - offset;
    auto* bytes = static_cast<unsigned char*>(output);
    for (size_t done = 0; done < count;) {
        const auto logical = offset + done;
        const auto block = node.blocks[logical / block_size];
        if (block < data_begin || block >= data_end) return -1;
        Block source;
        if (!tx.get(block, &source)) return -1;
        const auto begin = logical % block_size;
        auto amount = block_size - begin;
        if (amount > count - done) amount = count - done;
        memcpy(bytes + done, source.data + begin, amount);
        done += amount;
    }
    return static_cast<int>(count);
}

bool write_bytes(Transaction& tx, Node& node, size_t offset, const void* input, size_t count) {
    if (offset > node.size || count > direct_count * block_size - offset) return false;
    const auto* bytes = static_cast<const unsigned char*>(input);
    for (size_t done = 0; done < count;) {
        const auto logical = offset + done;
        auto& number = node.blocks[logical / block_size];
        Block block{};
        if (!number) number = allocate_block(tx);
        else if (number < data_begin || number >= data_end || !tx.get(number, &block)) return false;
        if (!number) return false;
        const auto begin = logical % block_size;
        auto amount = block_size - begin;
        if (amount > count - done) amount = count - done;
        memcpy(block.data + begin, bytes + done, amount);
        if (!tx.put(number, &block)) return false;
        done += amount;
    }
    if (offset + count > node.size) node.size = static_cast<uint32_t>(offset + count);
    return true;
}

bool equal(const char* left, const char* right) {
    for (size_t i = 0; i < name_capacity; ++i) {
        if (left[i] != right[i]) return false;
        if (!left[i]) return true;
    }
    return false;
}

void set_name(Entry& entry, const char* name) {
    for (size_t i = 0; name[i] && i + 1 < name_capacity; ++i) entry.name[i] = name[i];
}

Inode find(const Transaction& tx, const Node& dir, const char* name, size_t* position = nullptr) {
    if (dir.type != directory) return 0;
    for (size_t offset = 0; offset < dir.size; offset += sizeof(Entry)) {
        Entry entry;
        if (read_bytes(tx, dir, offset, &entry, sizeof(entry)) != sizeof(entry)) return 0;
        if (entry.inode && equal(entry.name, name)) {
            if (position) *position = offset;
            return entry.inode;
        }
    }
    return 0;
}

bool add_entry(Transaction& tx, Node& dir, Inode child, const char* name) {
    if (dir.type != directory || find(tx, dir, name)) return false;
    size_t offset = 0;
    for (; offset < dir.size; offset += sizeof(Entry)) {
        Entry entry;
        if (read_bytes(tx, dir, offset, &entry, sizeof(entry)) != sizeof(entry)) return false;
        if (!entry.inode) break;
    }
    Entry entry{child, {}};
    set_name(entry, name);
    return write_bytes(tx, dir, offset, &entry, sizeof(entry));
}

void skip_slash(const char*& path) { while (*path == '/') ++path; }

Inode resolve(const Transaction& tx, Inode cwd, const char* path, char* tail = nullptr) {
    if (!*path) return 0;
    Inode current = *path == '/' ? root : cwd;
    skip_slash(path);
    if (!*path) return tail ? 0 : current;
    for (;;) {
        char part[name_capacity]{};
        size_t length = 0;
        while (*path && *path != '/') {
            if (length + 1 == name_capacity) return 0;
            part[length++] = *path++;
        }
        skip_slash(path);
        if (tail && !*path) {
            if (equal(part, ".") || equal(part, "..")) return 0;
            memcpy(tail, part, sizeof(part));
            return current;
        }
        Node node;
        if (!get_node(tx, current, node)) return 0;
        current = find(tx, node, part);
        if (!current || !*path) return current;
    }
}

bool format() {
    Node empty{};
    for (Inode inode = 1; inode <= inode_count; ++inode) if (!am::disk::write(inode, &empty)) return false;
    Block bitmap{};
    for (uint32_t block = 0; block <= data_begin; ++block) mark(bitmap, block, true);
    mark(bitmap, data_end, true);
    Node dir{directory, 1, 2 * sizeof(Entry), {data_begin}};
    Block directory_block{};
    const Entry special[] = {{root, "."}, {root, ".."}};
    memcpy(&directory_block, special, sizeof(special));
    Block log{};
    if (!am::disk::write(bitmap_block, &bitmap) || !am::disk::write(log_header, &log) ||
        !am::disk::write(root, &dir) || !am::disk::write(data_begin, &directory_block) || !am::disk::flush()) return false;
    Block super{};
    const Superblock layout{volume_magic, 1, data_begin, data_end};
    memcpy(&super, &layout, sizeof(layout));
    return am::disk::write(0, &super) && am::disk::flush();
}

} // namespace

bool mount() {
    Block block;
    if (!am::disk::read(0, &block)) return false;
    Superblock super;
    memcpy(&super, &block, sizeof(super));
    if (!super.magic) {
        for (const auto byte : block.data) if (byte) return false;
        if (!format()) return false;
    } else if (super.magic != volume_magic || super.version != 1 || super.data_start != data_begin || super.data_stop != data_end) {
        return false;
    }
    if (!recover()) return false;
    for (Inode inode = root + 1; inode <= inode_count; ++inode) {
        Info info{};
        if (stat(inode, info) && info.links == 0 && !reap(inode)) return false;
    }
    Info info{};
    return stat(root, info) && info.type == directory;
}

Inode lookup(Inode cwd, const char* path) { return resolve(Transaction{}, cwd, path); }

bool stat(Inode inode, Info& info) {
    Node node;
    if (!get_node(Transaction{}, inode, node) || !node.type) return false;
    info = {inode, node.type, node.size, node.links};
    return true;
}

Inode create(Inode cwd, const char* path, uint32_t type) {
    if (type != directory && type != regular) return 0;
    Transaction tx;
    char name[name_capacity];
    const auto parent = resolve(tx, cwd, path, name);
    Node dir;
    if (!get_node(tx, parent, dir) || dir.type != directory || find(tx, dir, name)) return 0;
    Inode inode = root + 1;
    Node node;
    for (; inode <= inode_count; ++inode) {
        if (!get_node(tx, inode, node)) return 0;
        if (!node.type) break;
    }
    if (inode > inode_count) return 0;
    node = {type, 1, 0, {}};
    if (type == directory && (!add_entry(tx, node, inode, ".") || !add_entry(tx, node, parent, ".."))) return 0;
    if (!add_entry(tx, dir, inode, name) || !tx.put(parent, &dir) || !tx.put(inode, &node)) return 0;
    tx.commit();
    return inode;
}

bool link(Inode cwd, const char* old_path, const char* new_path) {
    Transaction tx;
    const auto inode = resolve(tx, cwd, old_path);
    char name[name_capacity];
    const auto parent = resolve(tx, cwd, new_path, name);
    Node node, dir;
    if (!get_node(tx, inode, node) || node.type != regular || node.links == UINT32_MAX ||
        !get_node(tx, parent, dir) || !add_entry(tx, dir, inode, name)) return false;
    ++node.links;
    if (!tx.put(inode, &node) || !tx.put(parent, &dir)) return false;
    tx.commit();
    return true;
}

bool unlink(Inode cwd, const char* path, Inode& removed) {
    Transaction tx;
    char name[name_capacity];
    const auto parent = resolve(tx, cwd, path, name);
    Node dir, node;
    size_t position = 0;
    if (!get_node(tx, parent, dir)) return false;
    const auto inode = find(tx, dir, name, &position);
    if (inode <= root || !get_node(tx, inode, node) || !node.links) return false;
    if (node.type == directory) {
        for (size_t offset = 2 * sizeof(Entry); offset < node.size; offset += sizeof(Entry)) {
            Entry entry;
            if (read_bytes(tx, node, offset, &entry, sizeof(entry)) != sizeof(entry) || entry.inode) return false;
        }
    }
    const Entry empty{};
    --node.links;
    if (!write_bytes(tx, dir, position, &empty, sizeof(empty)) || !tx.put(parent, &dir) || !tx.put(inode, &node)) return false;
    tx.commit();
    removed = inode;
    return true;
}

bool truncate(Inode inode) {
    Transaction tx;
    Node node;
    if (!get_node(tx, inode, node) || node.type != regular || !free_blocks(tx, node) || !tx.put(inode, &node)) return false;
    tx.commit();
    for (auto& page : mapped_pages[inode]) page = nullptr;
    return true;
}

bool reap(Inode inode) {
    Transaction tx;
    Node node;
    if (!get_node(tx, inode, node) || !node.type) return false;
    if (node.links) return true;
    if (!free_blocks(tx, node)) return false;
    node = {};
    if (!tx.put(inode, &node)) return false;
    tx.commit();
    return true;
}

int read(Inode inode, size_t offset, void* buffer, size_t bytes) {
    Transaction tx;
    Node node;
    if (!get_node(tx, inode, node) || !node.type || bytes > io_limit) return -1;
    return read_bytes(tx, node, offset, buffer, bytes);
}

int write(Inode inode, size_t offset, const void* buffer, size_t bytes) {
    Transaction tx;
    Node node;
    if (!get_node(tx, inode, node) || node.type != regular || bytes > io_limit ||
        !write_bytes(tx, node, offset, buffer, bytes) || !tx.put(inode, &node)) return -1;
    tx.commit();
    // 已装入的只读映射继续持有旧内容；以后的缺页从已提交的数据填充新页。
    if (bytes) {
        for (size_t page = offset / am::page_size; page <= (offset + bytes - 1) / am::page_size; ++page)
            mapped_pages[inode][page] = nullptr;
    }
    return static_cast<int>(bytes);
}

void* acquire_mapping_page(Inode inode, size_t offset) {
    size_t index = offset / am::page_size;
    if (inode > inode_count || index >= file_pages) return nullptr;
    auto& cached = mapped_pages[inode][index];
    if (cached) {
        pmm::retain(cached);
        ++page_hits;
        return cached;
    }
    void* frame = pmm::zero_page();
    if (!frame) return nullptr;
    static_assert(am::page_size % io_limit == 0);
    for (size_t done = 0; done < am::page_size; done += io_limit) {
        int n = read(inode, offset + done, static_cast<unsigned char*>(frame) + done, io_limit);
        if (n < 0 || (!n && !done)) { pmm::release(frame); return nullptr; }
        if (static_cast<size_t>(n) < io_limit) break;
    }
    ++page_fills;
    cached = frame;
    return frame;
}

void release_mapping_page(Inode inode, size_t offset, void* frame) {
    auto& cached = mapped_pages[inode][offset / am::page_size];
    if (cached == frame && pmm::references(frame) == 1) cached = nullptr;
    pmm::release(frame);
}

uint64_t mapping_fills() { return page_fills; }
uint64_t mapping_hits() { return page_hits; }

void crash_after_commit() { cut_power = true; }
uint64_t cache_hits() { return hits; }

} // namespace fs
