#include "am/am.hpp"
#include "kernel/fs/file.hpp"
#include "kernel/net/socket.hpp"
#include "kernel/fs/fs.hpp"
#include "kernel/mm/pmm.hpp"
#include "kernel/task/process.hpp"
#include "kernel/task/programs.hpp"
#include "kernel/task/scheduler.hpp"
#include "tests/boot.hpp"

namespace {

am::Context* trap(am::Event event, am::Context& current) {
    // 远核等待 IPI 确认时持有调度锁，因此必须先退出用户页表，再申请调度锁。
    if (current.frame.user()) {
        auto* interrupted = kernel::current_task();
        if (!interrupted || !interrupted->group) am::halt(1);
        kernel::process::leave_user(*interrupted);
    }

    kernel::IrqGuard guard{kernel::schedule_lock};
    kernel::save_context(current);
    auto* task = kernel::current_task();
    if (event.kind == am::EventKind::timer) {
        boot_tests::tick();
        kernel::process::tick();
        if (am::cpu_id() == 0) net::tick();
    }
    if (event.kind == am::EventKind::serial_input) files::receive_console();
    if (event.kind == am::EventKind::net_irq) net::interrupt();
    if (event.kind == am::EventKind::net_work) net::receive_batch();
    if (current.frame.user()) {
        if (!task || !task->group) am::halt(1);
        kernel::process::handle(*task, event);
    } else if (event.kind == am::EventKind::yield) {
        if (task && !task->group) {
            kernel::finish_request(*task);
            if (task->state == kernel::State::dead) boot_tests::on_thread_exit(*task);
        }
    } else if (event.kind != am::EventKind::timer && event.kind != am::EventKind::spurious &&
               event.kind != am::EventKind::rendezvous && event.kind != am::EventKind::serial_input &&
               event.kind != am::EventKind::net_irq && event.kind != am::EventKind::net_work) {
        am::print("unexpected trap vector="); am::hex(current.frame.vector);
        am::print(" pc="); am::hex(current.frame.rip);
        am::print(" address="); am::hex(event.address);
        am::print(" error="); am::hex(event.error);
        am::put('\n');
        am::halt(1);
    }
    kernel::process::check_finished();
    auto* next = kernel::select_next();
    if (auto* selected = kernel::current_task(); selected && selected->group) {
        kernel::process::return_to_user(*selected);
    }
    return next;
}

} // namespace

extern "C" void kernel_main(am::Memory memory) {
    am::print("C++ kernel: standalone QEMU AM\n");
    pmm::init(memory);
    am::init_traps(trap);
    am::init_vm(pmm::zero_page, pmm::release);
    if (!fs::mount()) { am::print("filesystem mount failed\n"); am::halt(1); }
    boot_tests::journal_mode();
    if (am::boot_option("net")) net::init();

    const auto baseline = pmm::free_pages();
    const bool shell = am::boot_option("shell");
    const bool fairness = am::boot_option("fairness");
    kernel::process::set_baseline(baseline, !shell);
    if (!shell) {
        boot_tests::check_storage();
        boot_tests::check_memory(baseline);
    }
    const bool installed = shell ? kernel::programs::install_shell() : kernel::programs::install_smoke();
    if (!installed) { am::print("cannot install user programs\n"); am::halt(1); }
    auto* init = kernel::process::load_initial(
        shell ? kernel::programs::shell_path : kernel::programs::smoke_path,
        shell ? "sh" : "kernel-smoke");
    if (!init) { am::print("cannot load init\n"); am::halt(1); }

    if (shell) {
        kernel::ready(*init);
        am::start_cpus(kernel::run_cpu);
    } else {
        boot_tests::start_scheduler(*init, fairness);
    }
    kernel::run_cpu();
}
