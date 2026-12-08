#include "lib.h"

static void field(const char* name, uint64_t value) { print(1, name); print_uint(1, value); }

int main(void) {
    struct os_io_stats s;
    if (io_stats(&s)) return 1;
    field("irqs=", s.rx_interrupts);
    field(" batches=", s.rx_batches);
    field(" empty=", s.rx_empty);
    field(" frames=", s.rx_frames);
    field(" max_batch=", s.rx_max_batch);
    field(" budget=", s.rx_budget);
    field(" file_fills=", s.file_fills);
    field(" file_hits=", s.file_hits);
    print(1, "\n");
    return 0;
}
