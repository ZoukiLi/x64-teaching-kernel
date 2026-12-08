#pragma once
#include "am/net.hpp"

namespace net {
using Byte = uint8_t;
struct Peer { uint32_t ip; uint16_t port; am::nic::Mac mac; };
constexpr uint32_t guest_ip = 0x0a00020f;
inline uint16_t u16(const Byte* p) { return (p[0] << 8) | p[1]; }
inline uint32_t u32(const Byte* p) { return (uint32_t{u16(p)} << 16) | u16(p + 2); }
inline void put16(Byte* p, uint16_t n) { p[0] = n >> 8; p[1] = n; }
inline void put32(Byte* p, uint32_t n) { put16(p, n >> 16); put16(p + 2, n); }
bool ip_send(const Peer& peer, Byte protocol, Byte* segment, size_t length);
enum class Resolution { ready, waiting, unreachable };
Resolution next_hop(uint32_t ip, am::nic::Mac& mac);
void neighbor_changed();
void receive_segment(Peer peer, Byte protocol, const Byte* data, size_t size);
bool start_device(bool interrupts);
void arp_timer();
unsigned poll_device(unsigned budget);
}
