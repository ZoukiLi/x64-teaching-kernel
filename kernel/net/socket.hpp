#pragma once

#include "kernel/fs/file.hpp"

namespace net {
// 固定大小的监听、连接与 UDP 端点，由打开文件说明持有。
struct Socket;
// 仅在内核的网络/文件层之间传递。用户空间使用 sockaddr_in 与单独的数据缓冲。
struct Datagram {
    uint32_t address;
    uint16_t port, size;
    unsigned char data[OS_UDP_PAYLOAD];
};
void init();
void tick();
void interrupt();
void receive_batch();
os_io_stats stats();
Socket* bind(uint16_t port, bool tcp);
files::Result accept(Socket& listener, Socket*& connected);
files::Result read(Socket& socket, void* data, size_t size);
files::Result write(Socket& socket, const void* data, size_t size);
void close(Socket& socket);
int read_events(Socket& socket);
}
