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
	-MMD -MP
LDFLAGS := -m elf_x86_64 -nostdlib -static -z max-page-size=0x1000 -T kernel/linker.ld

SOURCES := $(shell find kernel/src -name '*.c')
OBJECTS := $(SOURCES:kernel/src/%.c=$(BUILD)/obj/%.o)

QEMU := qemu-system-x86_64
QEMU_FLAGS := -M q35 -m 512M -smp 4 -no-reboot -no-shutdown

.PHONY: all limine run run-uefi test clean distclean

all: $(ISO)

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

$(BUILD)/obj/%.o: kernel/src/%.c | $(LIMINE_PROTOCOL_DIR)/include/limine.h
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

clean:
	rm -rf $(BUILD)

distclean: clean
	rm -rf $(LIMINE_DIR)

-include $(OBJECTS:.o=.d)
