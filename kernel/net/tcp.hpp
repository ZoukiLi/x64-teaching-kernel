#pragma once
#include "socket.hpp"
#include "wire.hpp"

namespace net::tcp {
void configure(bool drop_data);
bool ready();
int read_events();
void abandon_listener();
void take();
void close();
files::Result read(void* data, size_t size);
files::Result write(const void* data, size_t size);
void input(Peer peer, const Byte* segment, size_t size, uint16_t listening);
void timer();
}
namespace net {
extern Socket stream, listener;
}
