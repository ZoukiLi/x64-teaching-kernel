#pragma once

#include "am/am.hpp"
#include "kernel/fs/file.hpp"

namespace vm {

struct Area {
    uintptr_t begin, end; // 半开区间；整个区间共用访问权限和后备对象。
    am::Access access;
    bool shared;
    files::Description* file = nullptr;
    size_t offset = 0; // begin 对应的文件字节偏移
    size_t offset_at(uintptr_t address) const { return offset + (address - begin); }
};

// 教学用两层 B+ 树。根按叶首地址排序，叶内按 begin 排序。
// 所有修改由调度锁串行化。每个文件 VMA 持有一个映射引用。
class Areas {
    static constexpr unsigned width = 16, limit = 256, leaves = limit / (width / 2);
    struct Leaf { unsigned size; Area items[width]; };
    struct Position { unsigned leaf, slot; };
    Leaf pool[leaves]{};
    unsigned root[leaves]{}, branches{}, count{};
    Leaf& leaf(unsigned i) { return pool[root[i]]; }
    const Leaf& leaf(unsigned i) const { return pool[root[i]]; }
    Position lower(uintptr_t address) const;
    void insert_raw(Area area);
    void remove(Position pos);
public:
    const Area* find(uintptr_t address) const;
    uintptr_t gap(uintptr_t begin, uintptr_t end, size_t size) const;
    bool insert(Area area);
    bool can_cut(uintptr_t begin, uintptr_t end) const;
    void cut(uintptr_t begin, uintptr_t end);
    void clear();
    void copy_from(const Areas& source); // 目标必须为空
};
}
