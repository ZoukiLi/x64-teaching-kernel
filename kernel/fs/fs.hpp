#pragma once

#include <stddef.h>
#include <stdint.h>

namespace fs {

using Inode = uint32_t;
inline constexpr Inode root = 1;
inline constexpr uint32_t regular = 1, directory = 2;
inline constexpr size_t name_capacity = 28, io_limit = 1024;
struct Entry { Inode inode; char name[name_capacity]; };
struct Info { Inode inode; uint32_t type, bytes, links; };
static_assert(sizeof(Entry) == 32);

bool mount();
Inode lookup(Inode cwd, const char* path);
bool stat(Inode inode, Info& info);
Inode create(Inode cwd, const char* path, uint32_t type);
bool link(Inode cwd, const char* old_path, const char* new_path);
bool unlink(Inode cwd, const char* path, Inode& removed);
bool truncate(Inode inode);
bool reap(Inode inode);
int read(Inode inode, size_t offset, void* buffer, size_t bytes);
int write(Inode inode, size_t offset, const void* buffer, size_t bytes);
void crash_after_commit();
uint64_t cache_hits();
void* acquire_mapping_page(Inode inode, size_t offset);
void release_mapping_page(Inode inode, size_t offset, void* frame);
uint64_t mapping_fills();
uint64_t mapping_hits();

} // namespace fs
