.DEFAULT_GOAL := image

CXX := x86_64-linux-gnu-g++
CC := x86_64-linux-gnu-gcc
LD := x86_64-linux-gnu-ld
OBJCOPY := x86_64-linux-gnu-objcopy
QEMU ?= qemu-system-x86_64
HOST_CXX ?= g++
CXXFLAGS ?= -std=c++20 -g -O2 -Wall -Wextra -Wconversion -Wsign-conversion -pedantic
smp ?= 1
EXTRA_APPS ?=

BUILD := build/kernel
ISO := $(BUILD)/os-lab.iso
USER_BUILD := build/user
AM_BACKEND := am/x86_64/qemu
KERNEL_CFLAGS := -I. -m64 -g -ffreestanding -fno-pic -fno-pie -mno-sse -mno-mmx \
                 -mno-red-zone -fno-stack-protector -fno-asynchronous-unwind-tables
KERNEL_CXXFLAGS := $(KERNEL_CFLAGS) -std=c++20 -O2 -fno-exceptions -fno-rtti \
                   -fno-threadsafe-statics -Wall -Wextra -Werror -MMD -MP
USER_CFLAGS := -m64 -O2 -fPIC -mno-sse -ffreestanding -fno-stack-protector \
               -fno-asynchronous-unwind-tables -Wall -Wextra -Werror

AM_OBJECTS := $(addprefix $(AM_BACKEND)/, ap_start.o trap.o platform.o vm.o disk.o e1000.o)
OBJECTS := $(addprefix $(BUILD)/, boot/x86_64/boot.o $(AM_OBJECTS) \
              kernel/main.o kernel/mm/pmm.o kernel/mm/slab.o kernel/mm/vma.o kernel/task/scheduler.o \
              kernel/task/process.o kernel/task/elf.o kernel/task/programs.o kernel/task/image.o \
              kernel/fs/fs.o kernel/fs/file.o kernel/net/wire.o kernel/net/socket.o kernel/net/tcp.o tests/boot.o)
APPS := sh echo cat ls wc uptime ps futex_demo sync_demo mmap_demo pair_demo netecho poll_demo cache_demo iostat kilo ubasic guestbook $(EXTRA_APPS)
PROGRAMS := $(addprefix $(USER_BUILD)/,$(addsuffix .elf,$(sort $(APPS))))
.SECONDARY: $(PROGRAMS:.elf=.o)

.PHONY: image shell run check check-all check-journal check-shell check-fair check-models FORCE_APPS
image: $(ISO)

.PHONY: compdb
compdb:
	@mkdir -p build
	@set -eu; db=$$(mktemp build/compile_commands.XXXXXX.json); trap 'rm -f -- "$$db"' EXIT; \
	bear --output "$$db" -- $(MAKE) -B $(BUILD)/kernel.elf build/memory-model; \
	mv "$$db" build/compile_commands.json

$(BUILD)/%.o: %.cpp
	mkdir -p $(@D)
	$(CXX) $(KERNEL_CXXFLAGS) -c $< -o $@

$(BUILD)/%.o: %.S
	mkdir -p $(@D)
	$(CC) $(KERNEL_CFLAGS) -MMD -MP -c $< -o $@

$(USER_BUILD)/%.o: user/%.c abi.h user/lib.h
	mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -MMD -MP -c $< -o $@

-include $(PROGRAMS:.elf=.d)

PORT_RT := $(USER_BUILD)/ports/runtime.o $(USER_BUILD)/start.o $(USER_BUILD)/lib.o
BASIC_OBJS := $(addprefix $(USER_BUILD)/ports/ubasic/,main.o ubasic.o tokenizer.o)
KILO_OBJ := $(USER_BUILD)/ports/kilo/kilo.o

$(USER_BUILD)/ubasic.elf: $(BASIC_OBJS) $(PORT_RT) user/elf.ld
	$(LD) --no-relax -T user/elf.ld -o $@ $(filter %.o,$^)

$(USER_BUILD)/kilo.elf: $(KILO_OBJ) $(PORT_RT) user/elf.ld
	$(LD) --no-relax -T user/elf.ld -o $@ $(filter %.o,$^)

-include $(BASIC_OBJS:.o=.d) $(KILO_OBJ:.o=.d) $(USER_BUILD)/ports/runtime.d

$(USER_BUILD)/start.o: user/start.S abi.h
	mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/smoke.o: tests/user_smoke.c abi.h user/lib.h user/pthread.h
	mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/futex_demo.elf $(USER_BUILD)/sync_demo.elf: $(USER_BUILD)/pthread.o

$(USER_BUILD)/clone_test.o: tests/clone.c user/pthread.h user/lib.h abi.h
	mkdir -p $(@D)
	$(CC) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/smoke.elf: $(USER_BUILD)/clone_test.o $(USER_BUILD)/pthread.o $(USER_BUILD)/smoke.o $(USER_BUILD)/start.o $(USER_BUILD)/lib.o user/elf.ld
	$(LD) -T user/elf.ld -o $@ $(filter %.o,$^)

$(USER_BUILD)/%.elf: $(USER_BUILD)/%.o $(USER_BUILD)/start.o $(USER_BUILD)/lib.o user/elf.ld
	$(LD) -T user/elf.ld -o $@ $(filter %.o,$^)

$(USER_BUILD)/programs.img: $(PROGRAMS) tools/pack_apps.py FORCE_APPS
	python3 tools/pack_apps.py $@ $(PROGRAMS)

$(BUILD)/kernel/task/image.o: $(USER_BUILD)/smoke.elf $(USER_BUILD)/programs.img

$(BUILD)/kernel.elf: $(OBJECTS) boot/x86_64/link.ld
	$(LD) -T boot/x86_64/link.ld -o $@ $(OBJECTS)

$(BUILD)/kernel.bin: $(BUILD)/kernel.elf
	$(OBJCOPY) -O binary $< $@

$(ISO): $(BUILD)/kernel.bin boot/grub.cfg
	grub-file --is-x86-multiboot $<
	@set -eu; iso=$$(mktemp "$@.XXXXXX"); trap 'rm -f -- "$$iso"' EXIT; \
	grub-mkrescue -d /usr/lib/grub/i386-pc -o "$$iso" -graft-points \
	    /boot/kernel.bin=$< /boot/grub/grub.cfg=boot/grub.cfg; mv "$$iso" "$@"

# GRUB selects the experiment from the QEMU product name; all modes share one ISO.
boot_args = -smbios "type=1,product=os-lab:$(strip $(1))"
QEMU_FLAGS := -machine pc,accel=tcg -m 128M -smp $(smp),sockets=1,cores=$(smp),threads=1 \
              -boot order=d -cdrom $(ISO) -display none -monitor none \
              -serial stdio -no-reboot -device isa-debug-exit,iobase=0xf4,iosize=4
DISK := $(BUILD)/disk.raw
TEST_DISK := $(BUILD)/test.raw

$(DISK) $(TEST_DISK):
	mkdir -p $(@D)
	truncate -s 2M $@

shell: image $(DISK)
	@status=0; $(QEMU) $(QEMU_FLAGS) $(call boot_args,cpus=$(smp) shell) -drive file=$(DISK),format=raw,if=ide || status=$$?; test "$$status" = 1

.PHONY: net-shell check-net
port ?= 18080
net_mode ?=
net-shell: image $(DISK)
	@status=0; $(QEMU) $(QEMU_FLAGS) $(call boot_args,cpus=$(smp) shell net $(net_mode)) \
	-device e1000,netdev=lab -netdev user,id=lab,hostfwd=udp:127.0.0.1:$(port)-10.0.2.15:7000,hostfwd=tcp:127.0.0.1:$(port)-10.0.2.15:7000 \
	-drive file=$(DISK),format=raw,if=ide || status=$$?; test "$$status" = 1

check-net: image
	python3 tests/network.py $(QEMU) $(QEMU_FLAGS) $(call boot_args,cpus=$(smp) shell net netdrop netdup)

.PHONY: check-apps
check-apps: image
	python3 tests/apps.py $(QEMU) $(QEMU_FLAGS) $(call boot_args,cpus=$(smp) shell net)

run: image $(TEST_DISK)
	@status=0; $(QEMU) $(QEMU_FLAGS) $(call boot_args,cpus=$(smp)) \
	-drive file=$(TEST_DISK),format=raw,if=ide,snapshot=on || status=$$?; test "$$status" = 1

check: image $(TEST_DISK)
	@status=0; timeout 15s $(QEMU) $(QEMU_FLAGS) $(call boot_args,cpus=$(smp)) -drive file=$(TEST_DISK),format=raw,if=ide,snapshot=on \
	>$(BUILD)/check.log 2>&1 || status=$$?; \
	cat $(BUILD)/check.log; test "$$status" = 1
	grep -F 'GRUB: loading os-lab' $(BUILD)/check.log
	grep -Fx 'pmm cross-cpu allocation/free ok; cpus=$(smp)' $(BUILD)/check.log
	grep -Fx 'ATA sector read/write/flush ok' $(BUILD)/check.log
	grep -Fx 'filesystem directories, hard links and blocks ok' $(BUILD)/check.log
	grep -Fx 'hello from GCC user mode' $(BUILD)/check.log
	grep -Fx 'clone: 8 sharing combinations, cross-group futex, exec unshare, TLS and join ok' $(BUILD)/check.log
	grep -Fx 'VMA sparse range, capacity, split and remap ok' $(BUILD)/check.log
	grep -Fx 'scheduler preemption and semaphore handoff ok' $(BUILD)/check.log
	grep -Fx 'fork, wait, private COW and shared mmap ok' $(BUILD)/check.log
	grep -Fx 'multithreaded fork snapshot and join ok' $(BUILD)/check.log
	grep -Fx 'futex wait, bounded wake, address-space isolation and snapshot ok' $(BUILD)/check.log
	grep -Fx 'readonly file mmap after close, lazy fork and EOF ok' $(BUILD)/check.log
	grep -Fx 'file page index invalidation and mapping lifetime ok' $(BUILD)/check.log
	grep -Fx 'shared file offsets and blocking pipe ok' $(BUILD)/check.log
	grep -Fx 'socketpair blocked reader and writer wakeups ok' $(BUILD)/check.log
	grep -Fx 'COW and process page reclamation ok' $(BUILD)/check.log
	grep -Fx 'user exit 0' $(BUILD)/check.log

check-journal: image
	@set -eu; disk=$$(mktemp $(BUILD)/journal.XXXXXX); trap 'rm -f -- "$$disk"' EXIT; \
	truncate -s 2M "$$disk"; status=0; \
	timeout 15s $(QEMU) $(QEMU_FLAGS) -drive file=$$disk,format=raw,if=ide \
	$(call boot_args,journal-crash) >$(BUILD)/journal-crash.log 2>&1 || status=$$?; \
	cat $(BUILD)/journal-crash.log; test "$$status" = 85; status=0; \
	timeout 15s $(QEMU) $(QEMU_FLAGS) -drive file=$$disk,format=raw,if=ide \
	$(call boot_args,journal-recover) >$(BUILD)/journal-recover.log 2>&1 || status=$$?; \
	cat $(BUILD)/journal-recover.log; test "$$status" = 1; \
	grep -Fx 'filesystem journal replay ok' $(BUILD)/journal-recover.log; \
	grep -Fx 'filesystem recovery visible after reboot' $(BUILD)/journal-recover.log

check-shell: image
	@set -eu; disk=$$(mktemp $(BUILD)/shell.XXXXXX); trap 'rm -f -- "$$disk"' EXIT; \
	truncate -s 2M "$$disk"; python3 tests/shell.py $(QEMU) $(QEMU_FLAGS) \
	-drive file=$$disk,format=raw,if=ide $(call boot_args,cpus=$(smp) shell)

check-fair: image $(TEST_DISK)
	@status=0; timeout 15s $(QEMU) $(QEMU_FLAGS) $(call boot_args,cpus=1 fairness) -drive file=$(TEST_DISK),format=raw,if=ide,snapshot=on \
	>$(BUILD)/fair.log 2>&1 || status=$$?; \
	cat $(BUILD)/fair.log; test "$$status" = 1
	grep -Fx 'weighted CPU share ok' $(BUILD)/fair.log
	grep -Fx 'user exit 0' $(BUILD)/fair.log

check-all: check-models
	@set -e; for cpus in 1 2 4 8; do $(MAKE) check smp=$$cpus; done
	$(MAKE) check-fair smp=1
	$(MAKE) check-journal smp=4
	$(MAKE) check-shell smp=4
	$(MAKE) check-net smp=4
	$(MAKE) check-apps smp=4

check-models: build/memory-model
	./build/memory-model

build/memory-model: models/memory.cpp models/cache.hpp
	mkdir -p $(@D)
	$(HOST_CXX) $(CXXFLAGS) -pthread models/memory.cpp -o $@

-include $(OBJECTS:.o=.d)
