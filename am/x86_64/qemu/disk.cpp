#include "am/disk.hpp"
#include "am/am.hpp"
#include "ports.hpp"

namespace am::disk {
namespace {

constexpr uint16_t data = 0x1f0;
constexpr uint16_t count = 0x1f2;
constexpr uint16_t status = 0x1f7;
constexpr uint16_t control = 0x3f6;
constexpr uint8_t busy = 0x80, drq = 8, faults = 0x21;

bool await(bool wants_data) {
    const auto started = cycles();
    do {
        const auto state = x86::in8(control);
        if (state == 0 || state == 0xff) return false;
        if (!(state & busy)) {
            if (state & faults) return false;
            if (bool(state & drq) == wants_data) return true;
        }
        asm volatile("pause");
    } while (cycles() - started < 1000000000);
    return false;
}

bool issue(uint32_t sector, uint8_t command) {
    if (sector >= 0x10000000) return false; // ATA LBA28。
    x86::out8(control, 2);                 // PIO 轮询模式，暂时屏蔽设备 IRQ。
    x86::out8(0x1f6, static_cast<uint8_t>(0xe0 | (sector >> 24)));
    for (int i = 0; i < 4; ++i) x86::in8(control); // 给 drive select 留出稳定时间。
    if (!await(false)) return false;
    x86::out8(count, 1);
    for (unsigned i = 0; i < 3; ++i) x86::out8(0x1f3 + i, static_cast<uint8_t>(sector >> (8 * i)));
    x86::out8(status, command);
    return true;
}

} // namespace

// 这一层只认扇区。文件名、日志和缓存策略都属于内核。上层负责串行化 IDE 通道。
bool read(uint32_t sector, void* destination) {
    if (!issue(sector, 0x20) || !await(true)) return false;
    auto* bytes = static_cast<unsigned char*>(destination);
    for (unsigned i = 0; i < sector_size; i += 2) {
        const auto word = x86::in16(data);
        bytes[i] = static_cast<unsigned char>(word);
        bytes[i + 1] = static_cast<unsigned char>(word >> 8);
    }
    return await(false);
}

bool write(uint32_t sector, const void* source) {
    if (!issue(sector, 0x30) || !await(true)) return false;
    const auto* bytes = static_cast<const unsigned char*>(source);
    for (unsigned i = 0; i < sector_size; i += 2) {
        x86::out16(data, static_cast<uint16_t>(bytes[i] | (bytes[i + 1] << 8)));
    }
    return await(false);
}

bool flush() {
    if (!await(false)) return false;
    x86::out8(status, 0xe7);
    return await(false);
}

} // namespace am::disk
