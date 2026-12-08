#include "wire.hpp"

namespace net {
namespace {
am::nic::Mac local;
struct Neighbor { uint32_t ip; am::nic::Mac mac; };
Neighbor neighbors[8];
struct Request { uint32_t ip; unsigned ticks, attempts; };
Request requests[4];
unsigned replace;
uint16_t identification;
Byte incoming[1514], outgoing[1514];

// Internet checksum：奇数字节补零，最高位进位回卷。验证时包括原校验和字段。
uint32_t sum(const Byte* p, size_t n, uint32_t total = 0) {
    while (n >= 2) { total += u16(p); p += 2; n -= 2; }
    if (n) total += p[0] << 8;
    return total;
}
uint16_t finish(uint32_t total) {
    while (total >> 16) total = (total & 65535) + (total >> 16);
    return static_cast<uint16_t>(~total);
}
uint16_t transport_sum(uint32_t src, uint32_t dst, Byte protocol, const Byte* data, size_t n) {
    auto pseudo = (src >> 16) + (src & 65535) + (dst >> 16) + (dst & 65535) + protocol + n;
    return finish(sum(data, n, pseudo));
}
void remember(uint32_t ip, am::nic::Mac mac) {
    for (auto& r : requests) if (r.ip == ip) { r = {}; neighbor_changed(); }
    for (auto& entry : neighbors) if (entry.ip == ip) { entry.mac = mac; return; }
    neighbors[replace++ % 8] = {ip, mac};
}
void ethernet(am::nic::Mac destination, uint16_t type) {
    __builtin_memcpy(outgoing, destination.octet, 6);
    __builtin_memcpy(outgoing + 6, local.octet, 6);
    put16(outgoing + 12, type);
}
void ask(uint32_t ip) {
    ethernet({{255, 255, 255, 255, 255, 255}}, 0x0806);
    Byte* p = outgoing + 14;
    put16(p, 1);
    put16(p + 2, 0x0800);
    p[4] = 6;
    p[5] = 4;
    put16(p + 6, 1);
    __builtin_memcpy(p + 8, local.octet, 6);
    put32(p + 14, guest_ip);
    __builtin_memset(p + 18, 0, 6);
    put32(p + 24, ip);
    am::nic::send(outgoing, 42);
}
void receive(const Byte* frame, size_t length) {
    if (length < 14) return;
    am::nic::Mac from;
    __builtin_memcpy(from.octet, frame + 6, 6);
    const Byte* p = frame + 14;
    length -= 14;
    if (u16(frame + 12) == 0x0806) {
        if (length < 28 || u16(p) != 1 || u16(p + 2) != 0x0800 || p[4] != 6 || p[5] != 4 ||
            (u16(p + 6) != 1 && u16(p + 6) != 2) || u32(p + 24) != guest_ip) return;
        remember(u32(p + 14), from);
        if (u16(p + 6) == 2) return;
        ethernet(from, 0x0806);
        Byte* reply = outgoing + 14;
        __builtin_memcpy(reply, p, 8);
        put16(reply + 6, 2);
        __builtin_memcpy(reply + 8, local.octet, 6);
        put32(reply + 14, guest_ip);
        __builtin_memcpy(reply + 18, p + 8, 10);
        am::nic::send(outgoing, 42);
        return;
    }
    if (u16(frame + 12) != 0x0800 || length < 20 || p[0] >> 4 != 4) return;
    size_t header = (p[0] & 15) * 4, total = u16(p + 2);
    if (header < 20 || total < header || total > length || (u16(p + 6) & 0x3fff) ||
        u32(p + 16) != guest_ip || finish(sum(p, header))) return;
    uint32_t src = u32(p + 12);
    Byte protocol = p[9];
    auto* segment = p + header;
    size_t n = total - header;
    if (protocol == 17) {
        if (n < 8 || u16(segment + 4) < 8 || u16(segment + 4) > n) return;
        n = u16(segment + 4);
    } else if (protocol != 6 || n < 20) return;
    if ((protocol == 6 || u16(segment + 6)) && transport_sum(src, guest_ip, protocol, segment, n)) return;
    remember(src, from);
    receive_segment({src, u16(segment), from}, protocol, segment, n);
}
}

bool start_device(bool interrupts) { return am::nic::init(local, interrupts); }
void arp_timer() {
    // ARP 等待也由时钟驱动；无应答时有限次重试，唤醒阻塞的 send。
    for (auto& r : requests) {
        if (!r.ip || ++r.ticks < 32) continue;
        r.ticks = 0;
        if (++r.attempts < 3) ask(r.ip);
        else if (r.attempts == 3) neighbor_changed();
        else r = {};
    }
}

unsigned poll_device(unsigned budget) {
    unsigned frames = 0;
    for (unsigned i = 0; i < budget && am::nic::rx_ready(); ++i) {
        size_t length = am::nic::receive(incoming, sizeof(incoming));
        if (length) { receive(incoming, length); ++frames; }
    }
    return frames;
}
Resolution next_hop(uint32_t ip, am::nic::Mac& mac) {
    if (!ip || ip == guest_ip || (ip >> 24) >= 224) return Resolution::unreachable;
    const uint32_t hop = (ip >> 8) == (guest_ip >> 8) ? ip : 0x0a000202;
    for (auto& entry : neighbors) {
        if (entry.ip == hop) { mac = entry.mac; return Resolution::ready; }
    }
    Request* free = nullptr;
    for (auto& r : requests) {
        if (r.ip == hop) return r.attempts < 3 ? Resolution::waiting : Resolution::unreachable;
        if (!r.ip) free = &r;
    }
    if (!free) return Resolution::unreachable;
    *free = {hop, 0, 0};
    ask(hop);
    return Resolution::waiting;
}
bool ip_send(const Peer& peer, Byte protocol, Byte* segment, size_t n) {
    if (n > 1480) return false;
    ethernet(peer.mac, 0x0800);
    Byte* ip = outgoing + 14;
    __builtin_memset(ip, 0, 20);
    ip[0] = 0x45;
    put16(ip + 2, 20 + n);
    put16(ip + 4, ++identification);
    put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = protocol;
    put32(ip + 12, guest_ip);
    put32(ip + 16, peer.ip);
    put16(ip + 10, finish(sum(ip, 20)));
    size_t offset = protocol == 6 ? 16 : 6;
    put16(segment + offset, 0);
    auto checksum = transport_sum(guest_ip, peer.ip, protocol, segment, n);
    put16(segment + offset, !checksum && protocol == 17 ? 0xffff : checksum);
    __builtin_memcpy(ip + 20, segment, n);
    return am::nic::send(outgoing, 34 + n);
}
}
