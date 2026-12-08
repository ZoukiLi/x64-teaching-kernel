#pragma once

#include <stddef.h>
#include <stdint.h>

namespace am {

inline constexpr uintptr_t page_size = 4096;
inline constexpr uintptr_t user_begin = 0x100000000000;
inline constexpr uintptr_t user_end = 0x108000000000;
inline constexpr unsigned max_cpus = 8;

/// 启动时交给内核页分配器的可用物理地址区间 [begin, end)。
struct Memory {
    uintptr_t begin;
    uintptr_t end;
};

using AllocatePage = void* (*)();
using ReleasePage = void (*)(void*);
struct AddressSpace { uintptr_t root; };

// x86-64 的 PTE 总允许读。代码页通常用 execute，数据页用 write，纯读页用 read。
enum class Access { none, read, write, execute };
struct Mapping { uintptr_t physical; bool writable; bool executable; };

// 顺序要和 trap.S 一致。vector/error 由入口汇编补齐，RIP 以下由 CPU 入栈。
struct Frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdi, rsi, rbp, rdx, rcx, rbx, rax;
    uint64_t vector, error, rip, cs, rflags, rsp, ss;
    bool user() const { return (cs & 3) == 3; }
};
static_assert(sizeof(Frame) == 22 * sizeof(uint64_t));
static_assert(offsetof(Frame, rip) == 17 * sizeof(uint64_t));

/// 在一个 CPU 上恢复任务所需的整数寄存器现场、页表根和内核栈顶。
struct Context {
    Frame frame;
    uintptr_t root;          ///< 恢复时使用的页表根物理地址。
    uintptr_t kernel_stack;  ///< 任务的内核栈顶。被打断时的栈指针保存在 frame.rsp。
};

enum class EventKind { syscall, yield, timer, serial_input, net_irq, net_work, rendezvous, page_fault, exception, spurious };
/// kind 表示进入内核的原因；发生缺页时 address 是出错的虚拟地址，error 是硬件错误码。
struct Event { EventKind kind; uintptr_t address; uint64_t error; };
/// 第二个参数是本次 trap 借用的现场。返回它可原地恢复，也可返回任务或本核 idle 的持久现场。
/// 返回值必须非空，目标必须存活到 AM 完成恢复。多个 CPU 可同时进入回调。
using Handler = Context* (*)(Event, Context&);

/// 注册内核的事件回调；AM 负责保存现场、分派事件和恢复回调选中的上下文。
void init_traps(Handler handler);
/// 构造用户程序的初始现场。首次被调度时从 entry 开始，使用给定页表和栈。
Context user_context(AddressSpace space, uintptr_t entry, uintptr_t stack, uintptr_t kernel_stack);
/// 构造内核线程的初始现场。首次被调度时执行 entry(argument)。
Context kernel_context(void (*entry)(void*), void* argument, uintptr_t stack);
void yield();
void start_cpus(void (*entry)());
unsigned cpu_id();
unsigned cpu_count();
bool boot_option(const char* option);
void start_timer();
void kick_cpu(unsigned id);
void idle();
uint64_t cycles();
uintptr_t kernel_root();
void put(char c);
int read_char();
void print(const char* text);
void hex(uintptr_t value);
[[noreturn]] void halt(unsigned status);

void init_vm(AllocatePage allocate, ReleasePage release);
AddressSpace create_space();
void destroy_space(AddressSpace& space);
bool map(AddressSpace space, uintptr_t address, void* page, Access access);
bool unmap(AddressSpace space, uintptr_t address);
bool lookup(AddressSpace space, uintptr_t address, Mapping& result);
void leave_user_space();
void set_user_fs_base(uintptr_t address);

} // namespace am

extern "C" void kernel_main(am::Memory memory);
