#include "am/net.hpp"
#include "ports.hpp"

namespace am::nic {
namespace {
using namespace am::x86;
constexpr unsigned slots = 16;
constexpr uint32_t rx_causes = (1u << 7) | (1u << 4) | (1u << 6); // RXT0, RXDMT0, RXO
constexpr size_t capacity = 2048;
struct Rx {
    uint64_t address;
    uint16_t length, checksum;
    volatile uint8_t status;
    uint8_t errors;
    uint16_t special;
};
struct Tx {
    uint64_t address;
    uint16_t length;
    uint8_t checksum_offset, command;
    volatile uint8_t status;
    uint8_t checksum_start;
    uint16_t special;
};
static_assert(sizeof(Rx) == 16 && sizeof(Tx) == 16);
alignas(128) Rx rx[slots];
alignas(128) Tx tx[slots];
alignas(16) uint8_t rx_data[slots][capacity], tx_data[slots][capacity];
volatile uint32_t* mmio;
unsigned rx_next, tx_next;

void pci_select(unsigned device, unsigned offset) {
    uint32_t select = 0x80000000u | (device << 11) | offset;
    asm volatile("outl %0, %1" :: "a"(select), "Nd"(uint16_t{0xcf8}));
}
uint32_t pci_read(unsigned device, unsigned offset) {
    pci_select(device, offset);
    uint32_t result;
    asm volatile("inl %1, %0" : "=a"(result) : "Nd"(uint16_t{0xcfc}));
    return result;
}
volatile uint32_t& reg(unsigned offset) { return mmio[offset / 4]; }
void ring(unsigned base, uintptr_t physical, unsigned tail) {
    reg(base) = static_cast<uint32_t>(physical);
    reg(base + 4) = static_cast<uint32_t>(physical >> 32);
    reg(base + 8) = slots * 16;
    reg(base + 0x10) = 0;
    reg(base + 0x18) = tail;
}
}

bool init(Mac& local, bool interrupts) {
    // QEMU pc 的 e1000 位于根 PCI 总线；内核恒等映射覆盖 BAR 和静态 DMA 缓冲。
    unsigned device = 0;
    while (device < 32 && pci_read(device, 0) != 0x100e8086) ++device;
    if (device == 32) return false;
    auto bar = pci_read(device, 0x10);
    if (!bar || (bar & 7)) return false;
    mmio = reinterpret_cast<volatile uint32_t*>(static_cast<uintptr_t>(bar & ~15u));
    auto command = static_cast<uint16_t>(pci_read(device, 4));
    out16(0xcfc, (command | 6) & ~(1u << 10)); // MMIO、DMA、PCI INTx。
    reg(0xd8) = ~0u;
    if (interrupts) {
        unsigned line = pci_read(device, 0x3c) & 0xff;
        if (line < 5 || line >= 16) return false;
        route_net_intx(line);
    }
    reg(0) = reg(0) | (1u << 6);
    uint32_t low = reg(0x5400), high = reg(0x5404);
    for (unsigned i = 0; i < 4; ++i) local.octet[i] = low >> (8 * i);
    local.octet[4] = high;
    local.octet[5] = high >> 8;
    reg(0x5404) = high | (1u << 31);
    for (unsigned i = 0; i < slots; ++i) {
        rx[i].address = reinterpret_cast<uintptr_t>(rx_data[i]);
        tx[i].address = reinterpret_cast<uintptr_t>(tx_data[i]);
        tx[i].status = 1;
    }
    // RDBAL/TDBAL 两组寄存器各描述一圈 DMA 描述符，尾指针由软件推进。
    ring(0x2800, reinterpret_cast<uintptr_t>(rx), slots - 1);
    ring(0x3800, reinterpret_cast<uintptr_t>(tx), 0);
    reg(0x410) = 0x0060200a; // TIPG，帧间隔。
    reg(0x400) = (1u << 1) | (1u << 3) | (0x10u << 4) | (0x40u << 12);
    reg(0x100) = (1u << 1) | (1u << 15) | (1u << 26); // RCTL，接收单播/广播，去掉 FCS。
    if (interrupts) enable_rx_interrupts(true);
    return true;
}

bool take_rx_interrupt() { return (reg(0xc0) & rx_causes) != 0; } // 读 ICR 确认中断。
void enable_rx_interrupts(bool enable) { reg(enable ? 0xd0 : 0xd8) = rx_causes; }
bool rx_ready() { return (rx[rx_next].status & 1) != 0; }

bool send(const uint8_t* frame, size_t size) {
    auto& d = tx[tx_next];
    if (size > capacity || !(d.status & 1)) return false;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    for (size_t i = 0; i < size; ++i) tx_data[tx_next][i] = frame[i];
    d.length = size;
    d.command = 0xb; // EOP、插入 FCS、写回完成状态。
    d.status = 0;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    tx_next = (tx_next + 1) % slots;
    reg(0x3818) = tx_next;
    return true;
}

size_t receive(uint8_t* frame, size_t limit) {
    auto& d = rx[rx_next];
    auto status = d.status;
    if (!(status & 1)) return 0;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    size_t size = (status & 2) && !d.errors && d.length <= limit ? d.length : 0;
    for (size_t i = 0; i < size; ++i) frame[i] = rx_data[rx_next][i];
    // 软件复制完成后才把描述符交还设备，DMA 不会覆盖正在解析的字节。
    d.status = 0;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    reg(0x2818) = rx_next;
    rx_next = (rx_next + 1) % slots;
    return size;
}
}
