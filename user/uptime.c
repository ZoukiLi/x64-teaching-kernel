#include "lib.h"

int main(void) {
    const uint64_t ticks = (uint64_t)uptime_ticks();
    return print(1, "ticks: ") || print_uint(1, ticks) || print(1, "\n");
}
