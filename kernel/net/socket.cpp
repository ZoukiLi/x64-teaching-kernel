#include "socket.hpp"
#include "tcp.hpp"
#include "abi.h"
#include "am/am.hpp"
#include "kernel/task/scheduler.hpp"

namespace net {
struct Socket { uint16_t port; };
Socket stream, listener;
namespace {
constexpr size_t envelope = offsetof(Datagram, data);
static_assert(envelope == 8 && sizeof(Datagram) <= fs::io_limit);
struct Udp {
    Socket socket;
    Datagram queue[4];
    unsigned first, used;
};
Udp datagrams[4];
bool online, repeat_input;
bool interrupt_mode, scheduled;
constexpr unsigned rx_budget = 4;
os_io_stats statistics{};
Udp* udp(Socket& socket) {
    for (auto& endpoint : datagrams) if (&endpoint.socket == &socket) return &endpoint;
    return nullptr;
}
}
void init() {
    interrupt_mode = !am::boot_option("netpoll");
    online = start_device(interrupt_mode);
    if (!online) { am::print("net: e1000 unavailable\n"); return; }
    tcp::configure(am::boot_option("netdrop"));
    repeat_input = am::boot_option("netdup");
    am::print("net: e1000 ready at 10.0.2.15\n");
}
void tick() {
    if (!online) return;
    if (!interrupt_mode) receive_batch();
    arp_timer();
    tcp::timer();
}

void interrupt() {
    if (!online || !interrupt_mode || !am::nic::take_rx_interrupt()) return;
    ++statistics.rx_interrupts;
    am::nic::enable_rx_interrupts(false);
    if (!scheduled) { scheduled = true; am::nic::schedule_poll(); }
}

void receive_batch() {
    if (!online || (interrupt_mode && !scheduled)) return;
    unsigned count = poll_device(rx_budget);
    ++statistics.rx_batches;
    if (!count) ++statistics.rx_empty;
    statistics.rx_frames += count;
    if (count > statistics.rx_max_batch) statistics.rx_max_batch = count;
    if (!interrupt_mode) return;
    // 一批结束即让出调度锁。队列仍有描述符时，由下一次软件中断续跑。
    if (am::nic::rx_ready()) { am::nic::schedule_poll(); return; }
    am::nic::take_rx_interrupt();
    scheduled = false;
    am::nic::enable_rx_interrupts(true);
    // 补上排空与重新开中断之间到达的包。随后到达的包由已开启的 IRQ 接手。
    if (am::nic::rx_ready()) {
        am::nic::enable_rx_interrupts(false);
        scheduled = true;
        am::nic::schedule_poll();
    }
}

os_io_stats stats() {
    auto result = statistics;
    result.rx_budget = rx_budget;
    return result;
}
void neighbor_changed() {
    for (auto& endpoint : datagrams) {
        if (endpoint.socket.port) kernel::wake_channel(&endpoint.socket);
    }
}
Socket* bind(uint16_t port, bool tcp_socket) {
    if (!online || !port) return nullptr;
    if (tcp_socket) {
        if (listener.port) return nullptr;
        listener.port = port;
        return &listener;
    }
    Udp* free = nullptr;
    for (auto& endpoint : datagrams) {
        if (endpoint.socket.port == port) return nullptr;
        if (!endpoint.socket.port) free = &endpoint;
    }
    if (!free) return nullptr;
    free->first = free->used = 0;
    free->socket.port = port;
    return &free->socket;
}
files::Result accept(Socket& socket, Socket*& connected) {
    if (&socket != &listener) return {-1};
    if (!tcp::ready()) return {0, &listener};
    tcp::take();
    connected = &stream;
    return {0};
}
int read_events(Socket& socket) {
    if (&socket == &listener) return tcp::ready() ? OS_POLLIN : 0;
    if (&socket == &stream) return tcp::read_events();
    auto* endpoint = udp(socket);
    return endpoint && endpoint->used ? OS_POLLIN : 0;
}

void close(Socket& socket) {
    if (&socket == &stream) tcp::close();
    if (&socket == &listener) tcp::abandon_listener();
    socket.port = 0;
    kernel::wake_channel(&socket);
}
void receive_segment(Peer peer, Byte protocol, const Byte* data, size_t size) {
    if (protocol == 6) {
        tcp::input(peer, data, size, listener.port);
        size_t header = (data[12] >> 4) * 4;
        if (repeat_input && header >= 20 && header < size) {
            repeat_input = false;
            tcp::input(peer, data, size, listener.port);
            am::print("net test: replayed incoming TCP data segment\n");
        }
        return;
    }
    size_t payload = size - 8;
    uint16_t port = u16(data + 2);
    if (!port || payload > OS_UDP_PAYLOAD) return;
    for (auto& endpoint : datagrams) {
        if (endpoint.socket.port != port || endpoint.used == 4) continue;
        auto& msg = endpoint.queue[(endpoint.first + endpoint.used++) % 4];
        msg.address = peer.ip;
        msg.port = peer.port;
        msg.size = payload;
        __builtin_memcpy(msg.data, data + 8, payload);
        kernel::wake_channel(&endpoint.socket);
        break;
    }
}
files::Result read(Socket& socket, void* data, size_t size) {
    if (&socket == &stream) return tcp::read(data, size);
    auto* endpoint = udp(socket);
    if (!endpoint || size < envelope) return {-1};
    if (!endpoint->used) return {0, &socket};
    auto& msg = endpoint->queue[endpoint->first];
    size_t n = envelope + msg.size;
    if (n > size) return {-1}; // 保留报文，允许调用方换一个足够大的缓冲。
    __builtin_memcpy(data, &msg, n);
    endpoint->first = (endpoint->first + 1) % 4;
    --endpoint->used;
    return {static_cast<int>(n)};
}
files::Result write(Socket& socket, const void* data, size_t size) {
    if (&socket == &stream) return tcp::write(data, size);
    if (!udp(socket) || size < envelope || size > sizeof(Datagram)) return {-1};
    Datagram msg;
    __builtin_memcpy(&msg, data, size);
    if (envelope + msg.size != size || !msg.port) return {-1};
    Peer peer{msg.address, msg.port, {}};
    auto resolution = next_hop(peer.ip, peer.mac);
    if (resolution == Resolution::waiting) return {0, &socket};
    if (resolution == Resolution::unreachable) return {-1};
    Byte packet[8 + OS_UDP_PAYLOAD]{};
    put16(packet, socket.port);
    put16(packet + 2, msg.port);
    put16(packet + 4, 8 + msg.size);
    __builtin_memcpy(packet + 8, msg.data, msg.size);
    return {ip_send(peer, 17, packet, 8 + msg.size) ? static_cast<int>(size) : -1};
}
}
