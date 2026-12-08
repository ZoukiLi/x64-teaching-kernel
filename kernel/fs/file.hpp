#pragma once

#include "fs.hpp"
#include "abi.h"

namespace files {

struct Description;
struct FdTable { unsigned refs; Description* descriptor[OS_FD_LIMIT]; };
struct Directory { unsigned refs; fs::Inode cwd; };
struct Table {
    FdTable* fds;
    Directory* dir;
};

struct Result { int bytes; const void* wait = nullptr; };

void init(Table& table);
void inherit(Table& child, const Table& parent, bool share_fds, bool share_dir);
void unshare_fds(Table& table);
void close_all(Table& table);
int open(Table& table, const char* path, uint64_t flags);
int close(Table& table, uint64_t fd);
int dup(Table& table, uint64_t fd);
int poll_read(Table& table, const os_pollfd& item, const void*& channel);
bool pipe(Table& table, int (&ends)[2], bool duplex = false);
int socket(Table& table, int type);
int bind_socket(Table& table, uint64_t fd, uint16_t port);
int listen(Table& table, uint64_t fd);
bool datagram(Table& table, uint64_t fd);
Result accept_socket(Table& table, uint64_t listener);
bool chdir(Table& table, const char* path);
bool unlink(Table& table, const char* path);
bool stat(Table& table, uint64_t fd, fs::Info& info);
Result read(Table& table, uint64_t fd, void* output, size_t size);
Result write(Table& table, uint64_t fd, const void* input, size_t size);
Description* mappable_file(Table& table, uint64_t fd);
void retain_mapping(Description& file);
void release_mapping(Description& file);
fs::Inode mapping_inode(const Description& file);
void receive_console();

} // namespace files
