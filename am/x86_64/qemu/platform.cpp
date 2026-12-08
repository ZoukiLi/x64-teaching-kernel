#include "am/am.hpp"
#include "am/net.hpp"
#include "ports.hpp"

extern "C" unsigned char am_kernel_end[];
extern "C" unsigned char am_ap_start[], am_ap_end[];
extern "C" uintptr_t am_exception_vectors[];
extern "C" void am_syscall_entry(), am_yield_entry(), am_timer_entry(), am_rendezvous_entry(), am_spurious_entry();
extern "C" void am_serial_entry();
extern "C" void am_net_irq_entry(), am_net_work_entry();
extern "C" { uintptr_t am_pending_ap_stack; }

namespace {

constexpr uint16_t kernel_code = 0x08;
constexpr uint16_t user_data = 0x1b;
constexpr uint16_t user_code = 0x23;
constexpr uint16_t tss_selector = 0x28;
constexpr uint16_t com = 0x3f8;
constexpr uint32_t serial_vector = 0x44;
constexpr uint32_t net_irq_vector = 0x45, net_work_vector = 0x46;
constexpr uintptr_t ioapic_base = 0xfec00000;
constexpr uintptr_t lapic_base = 0xfee00000;
constexpr uintptr_t ap_address = 0x8000;

struct [[gnu::packed]] TablePointer { uint16_t limit; uintptr_t address; };
struct [[gnu::packed]] Gate {
    uint16_t low, selector;
    uint8_t ist, flags;
    uint16_t middle;
    uint32_t high, reserved;
};
struct [[gnu::packed]] TaskState {
    uint32_t reserved0;
    uint64_t rsp[3], reserved1, ist[7], reserved2;
    uint16_t reserved3, iomap_offset;
};
static_assert(sizeof(TaskState) == 104 && sizeof(Gate) == 16 && sizeof(TablePointer) == 10);

alignas(16) Gate idt[256];
struct alignas(64) Cpu {
    alignas(16) TaskState tss;
    alignas(16) uint64_t gdt[7];
    bool online;
};
alignas(16) unsigned char ap_stacks[am::max_cpus][16384];
alignas(16) unsigned char trap_stacks[am::max_cpus][16384];
alignas(16) unsigned char emergency_stacks[am::max_cpus][4096];
Cpu cpus[am::max_cpus];
unsigned cpu_total = 1;
char command_line[1024];
am::Handler dispatch;
void (*ap_entry)();
bool aps_ready;

using am::x86::in8;
using am::x86::out8;

void init_serial() {
    out8(com + 1, 0);     // 关闭串口中断，初始阶段轮询发送。
    out8(com + 3, 0x80);  // 将低两个端口切换为波特率除数。
    out8(com, 1);
    out8(com + 1, 0);
    out8(com + 3, 0x03);  // 8N1
    out8(com + 2, 0x07);  // 启用 FIFO，收到一个字节即可触发接收中断。
    out8(com + 4, 0x03);
}

void install_gate(size_t vector, uintptr_t entry, uint8_t flags = 0x8e, uint8_t ist = 1) {
    idt[vector] = {static_cast<uint16_t>(entry), kernel_code, ist, flags,
                   static_cast<uint16_t>(entry >> 16), static_cast<uint32_t>(entry >> 32), 0};
}

void install_cpu(unsigned id) {
    auto& tss = cpus[id].tss;
    auto& gdt = cpus[id].gdt;
    gdt[1] = 0x00af9a000000ffff;
    gdt[2] = 0x00cf92000000ffff;
    gdt[3] = 0x00cff2000000ffff;
    gdt[4] = 0x00affa000000ffff;
    const auto base = reinterpret_cast<uintptr_t>(&tss);
    tss.iomap_offset = sizeof(TaskState);  // TSS 后没有 I/O 位图，用户态不能直接操作端口。
    // 每核 trap 栈与任务栈分离。调度器解锁后，旧任务可以立即在另一核恢复。
    tss.ist[0] = reinterpret_cast<uintptr_t>(trap_stacks[id] + sizeof(trap_stacks[id]));
    tss.ist[1] = reinterpret_cast<uintptr_t>(emergency_stacks[id] + sizeof(emergency_stacks[id]));
    gdt[5] = (sizeof(TaskState) - 1) | ((base & 0xffffff) << 16) |
             (uint64_t{0x89} << 40) | (((base >> 24) & 0xff) << 56);
    gdt[6] = base >> 32;
    const TablePointer table{sizeof(gdt) - 1, reinterpret_cast<uintptr_t>(gdt)};
    asm volatile("lgdt %0" : : "m"(table) : "memory");
    asm volatile("ltr %0" : : "r"(tss_selector) : "memory");
    const TablePointer vectors{sizeof(idt) - 1, reinterpret_cast<uintptr_t>(idt)};
    asm volatile("lidt %0" : : "m"(vectors) : "memory");
}

uintptr_t cr3() {
    uintptr_t root;
    asm volatile("mov %%cr3, %0" : "=r"(root));
    return root;
}

void install(const am::Context& context) {
    cpus[am::cpu_id()].tss.rsp[0] = context.kernel_stack;
    if (cr3() != context.root) asm volatile("mov %0, %%cr3" : : "r"(context.root) : "memory");
}

volatile uint32_t& lapic(size_t offset) {
    return *reinterpret_cast<volatile uint32_t*>(lapic_base + offset);
}

void ioapic_write(uint32_t reg, uint32_t value) {
    *reinterpret_cast<volatile uint32_t*>(ioapic_base) = reg;
    *reinterpret_cast<volatile uint32_t*>(ioapic_base + 0x10) = value;
}

void enable_serial_input(unsigned cpu) {
    // QEMU pc 的 COM1 接到 ISA IRQ4。将边沿中断经 I/O APIC 固定投递到 BSP。
    constexpr uint32_t redirection = 0x10 + 2 * 4;
    ioapic_write(redirection, 1u << 16);
    ioapic_write(redirection + 1, cpu << 24);
    ioapic_write(redirection, serial_vector);
    out8(com + 4, 0x0b);  // OUT2 接通 16550 到中断控制器的线路。
    out8(com + 1, 1);     // 只开接收中断，发送和早期启动仍然轮询。
}

void init_lapic() {
    lapic(0x80) = 0;            // TPR
    lapic(0xf0) = 0x100 | 0xff; // enable local APIC, spurious vector 0xff
    lapic(0x320) = 1u << 16;    // keep timer masked until the kernel asks for it
}

void delay(uint64_t ticks) {
    const auto begin = am::cycles();
    while (am::cycles() - begin < ticks) asm volatile("pause");
}

void ipi(unsigned cpu, uint32_t command) {
    while (lapic(0x300) & (1u << 12)) asm volatile("pause");
    lapic(0x310) = cpu << 24;
    lapic(0x300) = command;
    while (lapic(0x300) & (1u << 12)) asm volatile("pause");
}

unsigned parse_cpus(const char* cmdline) {
    const char key[] = "cpus=";
    while (*cmdline) {
        unsigned i = 0;
        while (key[i] && cmdline[i] == key[i]) ++i;
        if (!key[i]) {
            const int count = cmdline[i] - '0';
            if (count < 1 || count > static_cast<int>(am::max_cpus) ||
                (cmdline[i + 1] && cmdline[i + 1] != ' ')) am::halt(1);
            return static_cast<unsigned>(count);
        }
        while (*cmdline && *cmdline != ' ') ++cmdline;
        while (*cmdline == ' ') ++cmdline;
    }
    return 1;
}

} // namespace

namespace am {

void x86::route_net_intx(unsigned irq) {
    // SeaBIOS 已把 PCI INTx 路由到 PCI 配置空间记录的 IRQ。在 I/O APIC 中使用电平触发。
    uint32_t entry = 0x10 + 2 * irq;
    ioapic_write(entry, 1u << 16);
    ioapic_write(entry + 1, cpu_id() << 24);
    ioapic_write(entry, (1u << 15) | net_irq_vector);
}

void nic::schedule_poll() { ipi(cpu_id(), net_work_vector); }

void put(char character) {
    while ((in8(com + 5) & 0x20) == 0) asm volatile("pause");
    out8(com, static_cast<uint8_t>(character));
}

int read_char() { return in8(com + 5) & 1 ? in8(com) : -1; }

void print(const char* text) {
    while (*text) put(*text++);
}

void hex(uintptr_t value) {
    constexpr char digits[] = "0123456789abcdef";
    print("0x");
    for (int shift = 60; shift >= 0; shift -= 4) put(digits[(value >> shift) & 15]);
}

[[noreturn]] void halt(unsigned status) {
    asm volatile("cli; outl %0, %1" : : "a"(status), "Nd"(uint16_t{0xf4}) : "memory");
    for (;;) asm volatile("hlt");
}

void init_traps(Handler handler) {
    dispatch = handler;
    for (size_t vector = 0; vector < 32; ++vector) install_gate(vector, am_exception_vectors[vector]);
    install_gate(8, am_exception_vectors[8], 0x8e, 2);
    install_gate(0x80, reinterpret_cast<uintptr_t>(am_syscall_entry), 0xee); // 用户态可执行 int 0x80。
    install_gate(0x81, reinterpret_cast<uintptr_t>(am_yield_entry));
    install_gate(0x40, reinterpret_cast<uintptr_t>(am_timer_entry));
    install_gate(0x41, reinterpret_cast<uintptr_t>(am_rendezvous_entry));
    install_gate(serial_vector, reinterpret_cast<uintptr_t>(am_serial_entry));
    install_gate(net_irq_vector, reinterpret_cast<uintptr_t>(am_net_irq_entry));
    install_gate(net_work_vector, reinterpret_cast<uintptr_t>(am_net_work_entry));
    install_gate(0xff, reinterpret_cast<uintptr_t>(am_spurious_entry));
    init_lapic();
    install_cpu(cpu_id());
    enable_serial_input(cpu_id());
}

unsigned cpu_id() { return lapic(0x20) >> 24; }
unsigned cpu_count() { return cpu_total; }

bool boot_option(const char* option) {
    for (const char* word = command_line; *word;) {
        size_t i = 0;
        while (option[i] && word[i] == option[i]) ++i;
        if (!option[i] && (!word[i] || word[i] == ' ')) return true;
        while (*word && *word != ' ') ++word;
        while (*word == ' ') ++word;
    }
    return false;
}

uint64_t cycles() {
    uint32_t low, high;
    asm volatile("lfence; rdtsc" : "=a"(low), "=d"(high) : : "memory");
    return (uint64_t{high} << 32) | low;
}

void idle() { asm volatile("sti; hlt" : : : "memory"); }

void set_user_fs_base(uintptr_t address) {
    asm volatile("wrmsr" :: "c"(0xc0000100u), "a"(uint32_t(address)), "d"(uint32_t(address >> 32)) : "memory");
}

void start_timer() {
    lapic(0x3e0) = 3;                // divide by 16
    lapic(0x320) = (1u << 17) | 0x40; // periodic
    lapic(0x380) = 500000;
}

void kick_cpu(unsigned id) { ipi(id, 0x41); }

void start_cpus(void (*entry)()) {
    if (cpu_total == 1) return;
    ap_entry = entry;
    // pc 的单 socket 布局由启动命令固定为连续 APIC ID。低端 0x8000 给 AP 跳板。
    auto* trampoline = reinterpret_cast<unsigned char*>(ap_address);
    const auto size = reinterpret_cast<uintptr_t>(am_ap_end) - reinterpret_cast<uintptr_t>(am_ap_start);
    if (size > page_size || cpu_id() != 0) halt(1);
    for (size_t i = 0; i < size; ++i) trampoline[i] = am_ap_start[i];
    for (unsigned id = 1; id < cpu_total; ++id) {
        am_pending_ap_stack = reinterpret_cast<uintptr_t>(ap_stacks[id] + sizeof(ap_stacks[id]));
        asm volatile("mfence" : : : "memory");
        ipi(id, 0xc500); // INIT assert
        delay(25000000);
        ipi(id, 0x8500); // INIT deassert
        ipi(id, 0x4600 | (ap_address >> 12));
        delay(1000000);
        if (!__atomic_load_n(&cpus[id].online, __ATOMIC_ACQUIRE)) ipi(id, 0x4600 | (ap_address >> 12));
        const auto started = cycles();
        while (!__atomic_load_n(&cpus[id].online, __ATOMIC_ACQUIRE)) {
            if (cycles() - started > 3000000000) {
                print("AP startup timeout\n");
                halt(1);
            }
            asm volatile("pause");
        }
    }
    // AP 报到后一起进入调度器，BSP 完成全部 AP 初始化前没有用户任务运行。
    __atomic_store_n(&aps_ready, true, __ATOMIC_RELEASE);
}

Context user_context(AddressSpace space, uintptr_t entry, uintptr_t stack, uintptr_t kernel_stack) {
    Context context{};
    context.frame.rip = entry;
    context.frame.rsp = stack;
    context.frame.rflags = 0x202;
    context.frame.cs = user_code;
    context.frame.ss = user_data;
    context.root = space.root;
    context.kernel_stack = kernel_stack;
    return context;
}

Context kernel_context(void (*entry)(void*), void* argument, uintptr_t stack) {
    Context context{};
    context.frame.rip = reinterpret_cast<uintptr_t>(entry);
    context.frame.rdi = reinterpret_cast<uintptr_t>(argument);
    // SysV C 函数入口假定 call 已经压入返回地址，保留相同的栈对齐。
    context.frame.rsp = stack - 8;
    context.frame.rflags = 0x202;
    context.frame.cs = kernel_code;
    context.frame.ss = 0x10;
    context.root = kernel_root();
    context.kernel_stack = stack;
    return context;
}

void yield() { asm volatile("int $0x81" : : : "memory"); }

} // namespace am

extern "C" am::Frame* am_trap_dispatch(am::Frame* frame) {
    am::Event event{am::EventKind::exception, 0, frame->error};
    switch (frame->vector) {
    case 0x80: event.kind = am::EventKind::syscall; break;
    case 0x81: event.kind = am::EventKind::yield; break;
    case 0x40: event.kind = am::EventKind::timer; lapic(0xb0) = 0; break;
    case 0x41: event.kind = am::EventKind::rendezvous; lapic(0xb0) = 0; break;
    case serial_vector: event.kind = am::EventKind::serial_input; break;
    case net_irq_vector: event.kind = am::EventKind::net_irq; break;
    case net_work_vector: event.kind = am::EventKind::net_work; break;
    case 0xff: event.kind = am::EventKind::spurious; break;
    case 14:
        event.kind = am::EventKind::page_fault;
        asm volatile("mov %%cr2, %0" : "=r"(event.address));
        break;
    }
    am::Context current{*frame, cr3(), cpus[am::cpu_id()].tss.rsp[0]};
    auto* next = dispatch(event, current);
    if (!next) am::halt(1);
    if (event.kind == am::EventKind::serial_input || event.kind == am::EventKind::net_irq ||
        event.kind == am::EventKind::net_work) lapic(0xb0) = 0; // 设备确认完成后再 EOI。
    install(*next);
    if (next != &current) return &next->frame;
    *frame = current.frame;
    return frame;
}

extern "C" void am_ap_entry() {
    const auto id = am::cpu_id();
    if (id == 0 || id >= cpu_total) am::halt(1);
    init_lapic();
    install_cpu(id);
    __atomic_store_n(&cpus[id].online, true, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&aps_ready, __ATOMIC_ACQUIRE)) asm volatile("pause");
    ap_entry();
    for (;;) asm volatile("cli; hlt");
}

extern "C" void am_boot(unsigned magic, uintptr_t info) {
    init_serial();
    out8(0x21, 0xff);
    out8(0xa1, 0xff);
    struct Info { uint32_t flags, lower_kib, upper_kib, boot_device, cmdline; };
    const auto* boot = reinterpret_cast<const Info*>(info);
    if (magic != 0x2badb002 || (boot->flags & 1) == 0) am::halt(1);
    if ((boot->flags & 4) && boot->cmdline) {
        // GRUB 借出的内存稍后可被页分配器复用，先将启动参数复制到 AM。
        const auto* source = reinterpret_cast<const char*>(static_cast<uintptr_t>(boot->cmdline));
        size_t index = 0;
        while (source[index]) {
            if (index == sizeof(command_line) - 1) {
                am::print("Multiboot command line too long\n");
                am::halt(1);
            }
            command_line[index] = source[index];
            ++index;
        }
        command_line[index] = '\0';
        cpu_total = parse_cpus(command_line);
    }
    auto end = (uintptr_t{1024} + boot->upper_kib) * 1024;
    if (end > 0x100000000) end = 0x100000000;
    kernel_main({reinterpret_cast<uintptr_t>(am_kernel_end), end & ~(am::page_size - 1)});
    am::halt(1);
}

extern "C" void* memset(void* out, int value, size_t size) {
    auto* bytes = static_cast<volatile unsigned char*>(out);
    for (size_t index = 0; index < size; ++index) bytes[index] = static_cast<unsigned char>(value);
    return out;
}

extern "C" void* memcpy(void* out, const void* in, size_t size) {
    auto* destination = static_cast<volatile unsigned char*>(out);
    const auto* source = static_cast<const unsigned char*>(in);
    for (size_t index = 0; index < size; ++index) destination[index] = source[index];
    return out;
}
