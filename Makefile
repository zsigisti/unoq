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
KOBJS	 = $(patsubst %,$(OBJ)/%.o,$(KSRCS)) $(OBJ)/syscalls.c.o
SYSSRCS	 = $(filter %.c,$(KSRCS))

ECFLAGS	 = -Istand/efiboot/include --target=aarch64-unknown-windows -ffreestanding -fshort-wchar \
	   -mgeneral-regs-only -fno-stack-protector -fno-builtin -nostdinc \
	   -O2 -Wall -Isys -I$(OBJ)/include

QEMU_EFI = /usr/share/edk2/aarch64/QEMU_EFI.fd

all: $(OBJ)/efiboot.efi $(OBJ)/esp/EFI/BOOT/BOOTAA64.EFI

# <machine/...> resolves to sys/arch/arm64/include
$(OBJ)/include/machine:
	mkdir -p $(OBJ)/include
	ln -sfn $(CURDIR)/sys/arch/arm64/include $@

# hassh.h wants <stdint.h>/<stddef.h>: map them to <sys/types.h>
$(OBJ)/sys/kern/subr_hash.c.o: KCFLAGS += -Isys/lib/hassh

# wave1-net: the OpenBSD network stack, built against its compat layer
NETCFLAGS = -include sys/sys/net_compat.h -idirafter sys/netcompat -ferror-limit=0 \
	   -DQUEUE_MACRO_DEBUG \
	   -Wno-unused-variable -Wno-unused-but-set-variable \
	   -Wno-unused-function -Wno-missing-field-initializers \
	   -Wno-pointer-sign -Wno-address-of-packed-member \
	   -Wno-implicit-fallthrough -Wno-unused-label
NETOBJS	 = $(filter $(OBJ)/sys/net/% $(OBJ)/sys/netinet/% $(OBJ)/sys/crypto/% \
	   $(OBJ)/sys/kern/uipc_% $(OBJ)/sys/kern/sys_socket.c.o \
	   $(OBJ)/sys/dev/virtio/vionet.c.o, $(KOBJS))
$(NETOBJS): KCFLAGS += $(NETCFLAGS)

$(OBJ)/%.c.o: %.c | $(OBJ)/include/machine
	@mkdir -p $(dir $@)
	@echo "  CC  $<"; $(CC) $(KCFLAGS) -MMD -c $< -o $@

$(OBJ)/%.S.o: %.S | $(OBJ)/include/machine
	@mkdir -p $(dir $@)
	@echo "  CC  $<"; $(CC) $(KCFLAGS) -D__ASSEMBLER__ -MMD -c $< -o $@

$(OBJ)/syscalls.c: tools/mksyscalls.py sys/sys/syscall.h $(SYSSRCS)
	@mkdir -p $(OBJ)
	python3 tools/mksyscalls.py sys/sys/syscall.h $@ $(SYSSRCS)

$(OBJ)/syscalls.c.o: $(OBJ)/syscalls.c | $(OBJ)/include/machine
	@echo "  CC  $<"; $(CC) $(KCFLAGS) -c $< -o $@

RAMDISK	?= $(OBJ)/ramdisk.cpio

$(OBJ)/sys/arch/arm64/arm64/ramdisk.S.o: sys/arch/arm64/arm64/ramdisk.S $(RAMDISK)
	@mkdir -p $(dir $@)
	$(CC) $(KCFLAGS) -D__ASSEMBLER__ -DRAMDISK_FILE=\"$(RAMDISK)\" -c $< -o $@

# every link gets a fresh build id (uname -v, boot banner): it tells an
# updated kernel apart from the known-good one after an A/B boot
$(OBJ)/kernel.elf: $(KOBJS) sys/arch/arm64/conf/kern.ld
	@printf 'const char kern_buildid[] = "%s";\n' \
	    "$$(git describe --always --dirty 2>/dev/null || echo nogit)-$$(date +%Y%m%d.%H%M%S)" \
	    > $(OBJ)/buildid.c
	@$(CC) $(KCFLAGS) -c $(OBJ)/buildid.c -o $(OBJ)/buildid.o
	$(LD) -nostdlib -static -T sys/arch/arm64/conf/kern.ld \
	    -o $@ $(KOBJS) $(OBJ)/buildid.o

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
	    -drive format=raw,file=fat:$(OBJ)/esp,readonly=on

clean:
	rm -rf $(OBJ)

-include $(shell find $(OBJ)/sys -name '*.d' 2>/dev/null)
.PHONY: all qemu clean
