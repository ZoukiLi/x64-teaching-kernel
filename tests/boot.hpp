#pragma once

#include "kernel/task/scheduler.hpp"

namespace boot_tests {

void journal_mode();
void check_storage();
void check_memory(size_t baseline);
void start_scheduler(kernel::Task& init, bool fairness);
void tick();
void on_thread_exit(const kernel::Task& task);

} // namespace boot_tests
