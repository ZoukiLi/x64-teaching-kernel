#pragma once

#include "scheduler.hpp"

namespace kernel::process {

Task* load_initial(const char* path, const char* name);
void handle(Task& task, am::Event event);
void tick();
void set_baseline(size_t free_pages, bool selftest);
void check_finished();
void return_to_user(Task& task);
void leave_user(Task& task);

} // namespace kernel::process
