#pragma once
#include <stddef.h>
#include <stdint.h>

namespace am::nic {
struct Mac { uint8_t octet[6]; };
bool init(Mac& local, bool interrupts);
bool take_rx_interrupt();
void enable_rx_interrupts(bool enable);
bool rx_ready();
void schedule_poll();
bool send(const uint8_t* frame, size_t size);
size_t receive(uint8_t* frame, size_t capacity);
}
