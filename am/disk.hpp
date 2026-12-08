#pragma once

#include <stdint.h>

namespace am::disk {

inline constexpr unsigned sector_size = 512;
bool read(uint32_t sector, void* destination);
bool write(uint32_t sector, const void* source);
bool flush();

} // namespace am::disk
