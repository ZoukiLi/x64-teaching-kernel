#include "vma.hpp"

namespace vm {
// 定位首个 end > address 的区间；空洞会定位到右邻，末尾用 branches 表示。
Areas::Position Areas::lower(uintptr_t address) const {
    if (!branches) return {0, 0};
    unsigned lo = 0, hi = branches;
    while (lo + 1 < hi) {
        unsigned mid = (lo + hi) / 2;
        if (leaf(mid).items[0].begin <= address) lo = mid;
        else hi = mid;
    }
    const auto& node = leaf(lo);
    unsigned first = 0, last = node.size;
    while (first < last) {
        unsigned mid = (first + last) / 2;
        if (node.items[mid].end <= address) first = mid + 1;
        else last = mid;
    }
    return first == node.size ? Position{lo + 1, 0} : Position{lo, first};
}

const Area* Areas::find(uintptr_t address) const {
    const auto p = lower(address);
    if (p.leaf == branches) return nullptr;
    const auto& a = leaf(p.leaf).items[p.slot];
    return a.begin <= address ? &a : nullptr;
}

uintptr_t Areas::gap(uintptr_t begin, uintptr_t end, size_t size) const {
    auto p = lower(begin);
    for (unsigned i = p.leaf; i < branches; ++i) {
        const auto& node = leaf(i);
        for (unsigned j = i == p.leaf ? p.slot : 0; j < node.size; ++j) {
            const auto& a = node.items[j];
            if (begin > end || size > end - begin) return 0;
            if (a.begin >= begin + size) return begin;
            begin = a.end;
        }
    }
    return begin <= end && size <= end - begin ? begin : 0;
}

void Areas::insert_raw(Area area) {
    auto p = lower(area.begin);
    if (!branches) root[branches++] = 0;
    if (p.leaf == branches) {
        --p.leaf;
        p.slot = leaf(p.leaf).size;
    }
    auto& left = leaf(p.leaf);
    if (left.size == width) {
        unsigned id = 0;
        while (pool[id].size) ++id; // 每个非根叶至少半满，count < limit 时一定有空叶。
        auto& right = pool[id];
        right.size = left.size = width / 2;
        for (unsigned i = 0; i < right.size; ++i) right.items[i] = left.items[left.size + i];
        for (unsigned i = branches++; i > p.leaf + 1; --i) root[i] = root[i - 1];
        root[p.leaf + 1] = id;
        if (p.slot >= left.size) { p.slot -= left.size; ++p.leaf; }
    }
    auto& node = leaf(p.leaf);
    for (unsigned i = node.size++; i > p.slot; --i) node.items[i] = node.items[i - 1];
    node.items[p.slot] = area;
    ++count;
    if (area.file) files::retain_mapping(*area.file);
}

void Areas::remove(Position p) {
    auto& node = leaf(p.leaf);
    if (auto* file = node.items[p.slot].file) files::release_mapping(*file);
    for (unsigned i = p.slot + 1; i < node.size; ++i) node.items[i - 1] = node.items[i];
    --node.size;
    --count;
    if (!count) { branches = 0; return; }
    if (branches == 1 || node.size >= width / 2) return;
    // 下溢时与相邻叶合并；相邻叶较满时只借一个条目。
    unsigned right_index = p.leaf ? p.leaf : 1;
    auto& left = leaf(right_index - 1);
    auto& right = leaf(right_index);
    if (left.size + right.size <= width) {
        for (unsigned i = 0; i < right.size; ++i) left.items[left.size++] = right.items[i];
        right.size = 0;
        for (unsigned i = right_index + 1; i < branches; ++i) root[i - 1] = root[i];
        --branches;
    } else if (&node == &left) {
        left.items[left.size++] = right.items[0];
        for (unsigned i = 1; i < right.size; ++i) right.items[i - 1] = right.items[i];
        --right.size;
    } else {
        for (unsigned i = right.size++; i; --i) right.items[i] = right.items[i - 1];
        right.items[0] = left.items[--left.size];
    }
}

static bool compatible(const Area& left, const Area& right) {
    return left.end == right.begin && left.access == right.access && left.shared == right.shared &&
           left.file == right.file && (!left.file || left.offset_at(left.end) == right.offset);
}

bool Areas::insert(Area area) {
    if (area.begin >= area.end) return false;
    auto p = lower(area.begin);
    Area* right = p.leaf < branches ? &leaf(p.leaf).items[p.slot] : nullptr;
    if (right && right->begin < area.end) return false;
    Area* left = nullptr;
    if (p.slot) left = &leaf(p.leaf).items[p.slot - 1];
    else if (p.leaf) left = &leaf(p.leaf - 1).items[leaf(p.leaf - 1).size - 1];
    if (left && compatible(*left, area)) {
        left->end = area.end;
        if (right && compatible(*left, *right)) { left->end = right->end; remove(p); }
    } else if (right && compatible(area, *right)) {
        right->begin = area.begin;
        right->offset = area.offset;
    } else {
        if (count == limit) return false;
        insert_raw(area);
    }
    return true;
}

bool Areas::can_cut(uintptr_t begin, uintptr_t end) const {
    const auto* a = find(begin);
    return count < limit || !a || a->begin == begin || a->end <= end;
}

void Areas::cut(uintptr_t begin, uintptr_t end) {
    while (begin < end) {
        auto p = lower(begin);
        if (p.leaf == branches) break;
        auto& a = leaf(p.leaf).items[p.slot];
        if (a.begin >= end) break;
        if (a.begin < begin) {
            Area right = a;
            a.end = begin;
            if (end < right.end) {
                if (right.file) right.offset = right.offset_at(end);
                right.begin = end;
                insert_raw(right);
                break;
            }
        } else if (a.end > end) {
            if (a.file) a.offset = a.offset_at(end);
            a.begin = end;
            break;
        } else remove(p);
    }
}

void Areas::clear() {
    while (branches) remove({branches - 1, leaf(branches - 1).size - 1});
}

void Areas::copy_from(const Areas& source) {
    // fork 只复制实际使用的条目。子进程独立持有每个文件区间的引用。
    branches = source.branches;
    count = source.count;
    for (unsigned i = 0; i < branches; ++i) {
        const auto& from = source.leaf(i);
        root[i] = i;
        auto& to = pool[i];
        to.size = from.size;
        for (unsigned j = 0; j < from.size; ++j) {
            to.items[j] = from.items[j];
            if (auto* file = to.items[j].file) files::retain_mapping(*file);
        }
    }
}
}
