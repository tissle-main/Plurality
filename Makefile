# Plurality: kernel, boot image and QEMU targets. Run in WSL2 (see CLAUDE.md)

LIMINE_VERSION := v11.4.1-binary
LIMINE_URL := https://github.com/limine-bootloader/limine.git
LIMINE_DIR := third_party/limine
LIMINE_PROTOCOL_COMMIT := 877c2d4c50e170575f8b8e7fbf7b8fa89b1dc157
LIMINE_PROTOCOL_URL := https://github.com/limine-bootloader/limine-protocol.git
LIMINE_PROTOCOL_DIR := third_party/limine-protocol

BUILD := build
KERNEL := $(BUILD)/plurality.elf
ISO := $(BUILD)/plurality.iso
ISO_ROOT := $(BUILD)/iso_root
OVMF := /usr/share/ovmf/OVMF.fd

CC := clang
LD := ld.lld

CFLAGS := --target=x86_64-unknown-none-elf -std=c17 -O2 -g \
	-Wall -Wextra -Werror \
	-ffreestanding -fno-builtin -nostdinc -fno-stack-protector -fno-stack-check -fno-lto -fno-pic -fno-pie \
	-fno-omit-frame-pointer -march=x86-64 -mgeneral-regs-only -mno-red-zone -mcmodel=kernel \
	-isystem $(shell $(CC) -print-resource-dir)/include \
	-Ikernel/include -I$(LIMINE_PROTOCOL_DIR)/include \
	-MMD -MP $(EXTRA_CFLAGS)
LDFLAGS := -m elf_x86_64 -nostdlib -static -z max-page-size=0x1000 -T kernel/linker.ld

SOURCES := $(shell find kernel/src -name '*.c' -o -name '*.S')
OBJECTS := $(patsubst kernel/src/%,$(BUILD)/obj/%.o,$(SOURCES))

QEMU := qemu-system-x86_64
QEMU_FLAGS := -M q35 -m 512M -smp 4 -no-reboot -no-shutdown

.PHONY: all iso limine run run-uefi test test-crash test-large-memory test-cpus measure measure-iso clean distclean FORCE

all: $(ISO)

iso: $(ISO)

limine: $(LIMINE_DIR)/limine $(LIMINE_PROTOCOL_DIR)/include/limine.h

# Bootloader binaries and the host utility that installs the BIOS stage into the image
$(LIMINE_DIR)/limine:
	@if [ ! -d $(LIMINE_DIR) ]; then git clone --depth 1 --branch $(LIMINE_VERSION) $(LIMINE_URL) $(LIMINE_DIR); fi
	$(MAKE) -C $(LIMINE_DIR) CC=$(CC)

# Header of the boot protocol, pinned to a commit
$(LIMINE_PROTOCOL_DIR)/include/limine.h:
	rm -rf $(LIMINE_PROTOCOL_DIR)
	git init -q $(LIMINE_PROTOCOL_DIR)
	git -C $(LIMINE_PROTOCOL_DIR) fetch -q --depth 1 $(LIMINE_PROTOCOL_URL) $(LIMINE_PROTOCOL_COMMIT)
	git -C $(LIMINE_PROTOCOL_DIR) checkout -q FETCH_HEAD

# EXTRA_CFLAGS of the last build of this directory: the file changes only when they do, and every object depends on
# it, so "make measure-iso MEASURE_STEP_MS=..." with other flags rebuilds instead of keeping the old kernel
FLAGS_STAMP := $(BUILD)/extra-cflags
$(FLAGS_STAMP): FORCE
	@mkdir -p $(BUILD)
	@echo '$(EXTRA_CFLAGS)' | cmp -s - $@ || echo '$(EXTRA_CFLAGS)' > $@

FORCE:

$(BUILD)/obj/%.c.o: kernel/src/%.c $(FLAGS_STAMP) | $(LIMINE_PROTOCOL_DIR)/include/limine.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/obj/%.S.o: kernel/src/%.S $(FLAGS_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(KERNEL): $(OBJECTS) kernel/linker.ld
	$(LD) $(LDFLAGS) $(OBJECTS) -o $@

$(ISO): $(KERNEL) limine.conf $(LIMINE_DIR)/limine
	rm -rf $(ISO_ROOT)
	mkdir -p $(ISO_ROOT)/boot/limine $(ISO_ROOT)/EFI/BOOT
	cp $(KERNEL) $(ISO_ROOT)/boot/
	cp limine.conf $(LIMINE_DIR)/limine-bios.sys $(LIMINE_DIR)/limine-bios-cd.bin $(LIMINE_DIR)/limine-uefi-cd.bin $(ISO_ROOT)/boot/limine/
	cp $(LIMINE_DIR)/BOOTX64.EFI $(ISO_ROOT)/EFI/BOOT/
	xorriso -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
		-apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		$(ISO_ROOT) -o $@ 2>/dev/null
	$(LIMINE_DIR)/limine bios-install $@

run: $(ISO)
	$(QEMU) $(QEMU_FLAGS) -cdrom $(ISO) -serial stdio -display none

run-uefi: $(ISO)
	$(QEMU) $(QEMU_FLAGS) -bios $(OVMF) -cdrom $(ISO) -serial stdio -display none

test: $(ISO)
	tools/boot-test.sh $(ISO) bios
	tools/boot-test.sh $(ISO) uefi $(OVMF)

# 6 GiB: memory above 4 GiB and a hole below it, as on real machines
test-large-memory: $(ISO)
	BOOT_TEST_MEMORY=6G BOOT_TEST_TIMEOUT=60 tools/boot-test.sh $(ISO) bios
	BOOT_TEST_MEMORY=6G BOOT_TEST_TIMEOUT=60 tools/boot-test.sh $(ISO) uefi $(OVMF)

# One CPU (no other CPU to start or call) and many (16)
test-cpus: $(ISO)
	BOOT_TEST_CPUS=1 tools/boot-test.sh $(ISO) bios
	BOOT_TEST_CPUS=16 BOOT_TEST_TIMEOUT=60 tools/boot-test.sh $(ISO) uefi $(OVMF)

# Measurements of HandleGC (measure.h): a kernel built with PLURALITY_MEASURE prints Markdown tables to the serial log,
# collected into $(BUILD)/measure/results.md. Under QEMU without hardware acceleration (TCG) the numbers only check the
# harness; MEASURE_QEMU_ARGS="-accel kvm -cpu host" where KVM is available
MEASURE_CPUS ?= 4
MEASURE_MEMORY ?= 4G
MEASURE_STEP_MS ?= 2000
# Bits of the parts (measure.c): 1 access, 2 allocation rate, 4 latency, 8 safepoints and memory, 16 breakdown
MEASURE_PARTS ?= 31
MEASURE_TIMEOUT ?= 1800
MEASURE_QEMU_ARGS ?=
measure-iso:
	$(MAKE) BUILD=$(BUILD)/measure EXTRA_CFLAGS="-DPLURALITY_MEASURE -DPLURALITY_MEASURE_STEP_MS=$(MEASURE_STEP_MS) -DPLURALITY_MEASURE_PARTS=$(MEASURE_PARTS)" iso

measure: measure-iso
	BOOT_TEST_EXPECT="Plurality: measure complete" BOOT_TEST_TIMEOUT=$(MEASURE_TIMEOUT) BOOT_TEST_CPUS=$(MEASURE_CPUS) \
		BOOT_TEST_MEMORY=$(MEASURE_MEMORY) BOOT_TEST_QEMU_ARGS="$(MEASURE_QEMU_ARGS)" \
		tools/boot-test.sh $(BUILD)/measure/plurality.iso uefi $(OVMF)
	sed 's/\x1b\[[0-9;=]*[A-Za-z]//g' $(BUILD)/measure/serial-uefi.log | tr -d '\r' \
		| sed -n '/^=== measure begin/,/^=== measure end/{/^===/d;p}' > $(BUILD)/measure/results.md
	@echo "Results: $(BUILD)/measure/results.md"

# Kernels that crash on purpose (see selftest_crash): each must print the dump and stop instead of rebooting
test-crash:
	$(MAKE) BUILD=$(BUILD)/crash1 EXTRA_CFLAGS=-DPLURALITY_CRASH_TEST=1 iso
	BOOT_TEST_EXPECT="PANIC: stopped after Invalid opcode" BOOT_TEST_FAIL="Plurality: boot complete" \
		tools/boot-test.sh $(BUILD)/crash1/plurality.iso bios
	$(MAKE) BUILD=$(BUILD)/crash2 EXTRA_CFLAGS=-DPLURALITY_CRASH_TEST=2 iso
	BOOT_TEST_EXPECT="PANIC: stopped after Double fault" BOOT_TEST_FAIL="Plurality: boot complete" \
		tools/boot-test.sh $(BUILD)/crash2/plurality.iso bios
	$(MAKE) BUILD=$(BUILD)/crash3 EXTRA_CFLAGS=-DPLURALITY_CRASH_TEST=3 iso
	BOOT_TEST_EXPECT="PANIC: pmm: double free" BOOT_TEST_FAIL="Plurality: boot complete" \
		tools/boot-test.sh $(BUILD)/crash3/plurality.iso bios
	$(MAKE) BUILD=$(BUILD)/crash4 EXTRA_CFLAGS=-DPLURALITY_CRASH_TEST=4 iso
	BOOT_TEST_EXPECT="PANIC: stopped after Double fault" BOOT_TEST_FAIL="Plurality: boot complete" \
		tools/boot-test.sh $(BUILD)/crash4/plurality.iso bios
	$(MAKE) BUILD=$(BUILD)/crash5 EXTRA_CFLAGS=-DPLURALITY_CRASH_TEST=5 iso
	BOOT_TEST_EXPECT="PANIC: kheap: double free" BOOT_TEST_FAIL="Plurality: boot complete" \
		tools/boot-test.sh $(BUILD)/crash5/plurality.iso bios
	$(MAKE) BUILD=$(BUILD)/crash6 EXTRA_CFLAGS=-DPLURALITY_CRASH_TEST=6 iso
	BOOT_TEST_EXPECT="PANIC: stopped after Unexpected interrupt" BOOT_TEST_FAIL="Plurality: boot complete" \
		tools/boot-test.sh $(BUILD)/crash6/plurality.iso bios
	$(MAKE) BUILD=$(BUILD)/crash7 EXTRA_CFLAGS=-DPLURALITY_CRASH_TEST=7 iso
	BOOT_TEST_EXPECT="PANIC: sched: switch with preemption disabled" BOOT_TEST_FAIL="Plurality: boot complete" \
		tools/boot-test.sh $(BUILD)/crash7/plurality.iso bios

clean:
	rm -rf $(BUILD)

distclean: clean
	rm -rf $(LIMINE_DIR)

-include $(OBJECTS:.o=.d)
