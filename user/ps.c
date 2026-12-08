#include "lib.h"

static const char* state_name(uint32_t state) {
    switch (state) {
    case OS_TASK_READY: return "ready";
    case OS_TASK_RUNNING: return "running";
    case OS_TASK_WAIT_CHILD: return "child";
    case OS_TASK_WAIT_SLEEP: return "sleep";
    case OS_TASK_WAIT_IO: return "io";
    case OS_TASK_WAIT_FUTEX: return "futex";
    default: return "waiting";
    }
}

int main(void) {
    static struct os_task_io rows[OS_TASK_LIMIT];
    const long count = task_io(rows, OS_TASK_LIMIT);
    if (count < 0) return 1;
    if (print(1, "PID TID CPU STATE CYCLES IO_BLOCK IO_WAKE COMMAND\n")) return 1;
    for (long i = 0; i < count; ++i) {
        const struct os_task_info* row = &rows[i].task;
        if (print_uint(1, row->pid) || print(1, " ") ||
            print_uint(1, row->tid) || print(1, " ") ||
            (row->cpu < 0 ? print(1, "-") : print_uint(1, (uint32_t)row->cpu)) ||
            print(1, " ") || print(1, state_name(row->state)) ||
            print(1, " ") || print_uint(1, row->cycles) ||
            print(1, " ") || print_uint(1, rows[i].blocks) ||
            print(1, " ") || print_uint(1, rows[i].wakes) ||
            print(1, " ") || print(1, row->name) || print(1, "\n")) return 1;
    }
    return 0;
}
