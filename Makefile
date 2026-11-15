# Top-level build.  `make` builds obj/efiboot.efi (loader with the kernel
# embedded), `make qemu` boots it under QEMU virt with GICv3.

OSNAME	?= unoq
CC	 = clang
LD	 = ld.lld
OBJ	 = obj

KCFLAGS	 = --target=aarch64-none-elf -ffreestanding -fno-builtin -nostdinc \
	   -fno-pic -fno-pie -mgeneral-regs-only -mno-outline-atomics \
	   -fno-stack-protector -fno-omit-frame-pointer -mcpu=cortex-a53 \
	   -O2 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
	   -Wno-sign-compare -Werror=implicit-function-declaration \
	   -Isys -Isys/arch/arm64/include/.. -I$(OBJ)/include \
	   -D_KERNEL -DOSNAME=\"$(OSNAME)\"

KSRCS	 = $(shell find sys -name '*.c' -o -name '*.S' | grep -v '/userland/' | sort)
KOBJS	 = $(patsubst %,$(OBJ)/%.o,$(KSRCS))

ECFLAGS	 = -Istand/efiboot/include --target=aarch64-unknown-windows -ffreestanding -fshort-wchar \
	   -mgeneral-regs-only -fno-stack-protector -fno-builtin -nostdinc \
	   -O2 -Wall -Isys -I$(OBJ)/include

QEMU_EFI = /usr/share/edk2/aarch64/QEMU_EFI.fd

all: $(OBJ)/efiboot.efi

# <machine/...> resolves to sys/arch/arm64/include
$(OBJ)/include/machine:
	mkdir -p $(OBJ)/include
	ln -sfn $(CURDIR)/sys/arch/arm64/include $@

$(OBJ)/%.c.o: %.c | $(OBJ)/include/machine
	@mkdir -p $(dir $@)
	@echo "  CC  $<"; $(CC) $(KCFLAGS) -MMD -c $< -o $@

$(OBJ)/%.S.o: %.S | $(OBJ)/include/machine
	@mkdir -p $(dir $@)
	@echo "  CC  $<"; $(CC) $(KCFLAGS) -D__ASSEMBLER__ -MMD -c $< -o $@

$(OBJ)/kernel.elf: $(KOBJS) sys/arch/arm64/conf/kern.ld
	$(LD) -nostdlib -static -T sys/arch/arm64/conf/kern.ld \
	    -o $@ $(KOBJS)

$(OBJ)/efiboot.o: stand/efiboot/efiboot.c | $(OBJ)/include/machine
	$(CC) $(ECFLAGS) -c $< -o $@

$(OBJ)/kblob.o: stand/efiboot/kblob.S $(OBJ)/kernel.elf
	$(CC) --target=aarch64-unknown-windows -DKERNEL_ELF=\"$(OBJ)/kernel.elf\" \
	    -c $< -o $@

$(OBJ)/efiboot.efi: $(OBJ)/efiboot.o $(OBJ)/kblob.o
	lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib \
	    /out:$@ $^

$(OBJ)/esp/EFI/BOOT/BOOTAA64.EFI: $(OBJ)/efiboot.efi
	@mkdir -p $(dir $@)
	cp $< $@

qemu: $(OBJ)/esp/EFI/BOOT/BOOTAA64.EFI
	qemu-system-aarch64 -M virt,gic-version=3,acpi=off -cpu cortex-a53 -smp 4 \
	    -m 2G -bios $(QEMU_EFI) -nographic -no-reboot \
	    -drive format=raw,file=fat:rw:$(OBJ)/esp

clean:
	rm -rf $(OBJ)

-include $(shell find $(OBJ) -name '*.d' 2>/dev/null)
.PHONY: all qemu clean
