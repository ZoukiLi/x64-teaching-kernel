#include "../abi.h"

.section .text.start,"ax"
.global _start
_start:
    mov (%rsp), %rdi
    lea 8(%rsp), %rsi
    lea 8(%rsi,%rdi,8), %rdx
    mov %rdx, environ(%rip)
    call main
    mov %eax, %edi
    mov $SYS_EXIT_GROUP, %eax
    int $0x80
    ud2

# os_clone_start(flags, stack_top, parent_tid, child_tid, tls, start_record)
# 栈顶下的两个字保存入口和参数。子分支不能返回到父线程的 C 调用帧。
.global os_clone_start
.hidden os_clone_start
os_clone_start:
    sub $16, %rsi
    mov 0(%r9), %rax
    mov %rax, 0(%rsi)
    mov 8(%r9), %rax
    mov %rax, 8(%rsi)
    mov %rcx, %r10
    mov $SYS_CLONE, %eax
    int $0x80
    test %rax, %rax
    jz 1f
    ret
1:
    pop %rax
    pop %rdi
    call *%rax
    mov %eax, %edi
    mov $SYS_EXIT, %eax
    int $0x80
    ud2

.section .note.GNU-stack,"",@progbits
