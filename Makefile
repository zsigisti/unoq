# Top-level build.  `make` builds obj/$(PROFILE)/efiboot.efi (loader with
# the kernel embedded), `make qemu` boots it under QEMU virt with GICv3.
#
# PROFILE picks the system built on top of the base: profiles/<name>/
# holds its kernel options (kernel.mk), userland (userland.sh) and /etc
# overlay.  Everything a profile builds lands in obj/<name>/; the sysroot,
# libraries and host tools in obj/ are shared by all profiles.

OSNAME	?= unoq
PROFILE	?= base
CC	 = clang
LD	 = ld.lld
OBJ	 = obj/$(PROFILE)

ifeq ($(wildcard profiles/$(PROFILE)/kernel.mk),)
$(error no such profile: $(PROFILE) (see profiles/))
endif

# Optional kernel parts.  A profile turns them on with KOPTIONS += name;
# each gets a config(8)-style count header (obj/<p>/include/<name>.h,
# shadowing the 0 default in sys/netcompat) and its sources are built.
KOPT_ALL	 = wg pf wlan
KOPT_SRCS_wg	 = sys/net/if_wg.c sys/net/wg_noise.c sys/net/wg_cookie.c \
		   sys/crypto/blake2s.c sys/crypto/chachapoly.c \
		   sys/crypto/curve25519.c \
		   sys/crypto/poly1305.c
KOPT_SRCS_pf	 = $(wildcard sys/net/pf*.c) sys/net/hfsc.c sys/net/fq_codel.c \
	   sys/netinet6/ip6_divert.c \
		   sys/net/radix.c sys/net/toeplitz.c sys/netinet/ip_divert.c \
		   sys/crypto/md5.c sys/kern/subr_tree.c sys/kern/kern_pfcompat.c
KOPT_SRCS_wlan	 = $(wildcard sys/dev/qcom/qcwcn*.c sys/net80211/*.c) \
		   sys/crypto/aes.c sys/crypto/arc4.c sys/crypto/cmac.c \
		   sys/crypto/hmac.c sys/crypto/md5.c sys/crypto/sha1.c sys/crypto/michael.c \
		   sys/crypto/key_wrap.c sys/crypto/ec_p256_m31.c \
		   $(wildcard sys/crypto/i31_*.c) sys/net/if_media.c \
		   sys/kern/subr_tree.c
KOPTIONS	 =
include profiles/$(PROFILE)/kernel.mk
KOPTIONS	:= $(sort $(KOPTIONS))
KOPT_OFF	 = $(filter-out $(KOPTIONS),$(KOPT_ALL))
KPROFILE	:= $(shell echo $(PROFILE) | tr a-z A-Z)

KCFLAGS	 = --target=aarch64-none-elf -ffreestanding -fno-builtin -nostdinc \
	   -fno-pic -fno-pie -mgeneral-regs-only -mno-outline-atomics \
	   -fno-stack-protector -fno-omit-frame-pointer -mcpu=cortex-a53 \
	   -O2 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
	   -Wno-sign-compare -Werror=implicit-function-declaration \
	   -Isys -Isys/arch/arm64/include/.. -I$(OBJ)/include \
	   -D_KERNEL -DOSNAME=\"$(OSNAME)\" -DKPROFILE=\"$(KPROFILE)\" \
	   $(KCFLAGS_PROFILE)

# a file two options share stays if either is on
KOPT_DROP = $(filter-out $(foreach o,$(KOPTIONS),$(KOPT_SRCS_$(o))), \
		$(foreach o,$(KOPT_OFF),$(KOPT_SRCS_$(o))))
KSRCS	 = $(filter-out $(KOPT_DROP) $(KSRCS_DROP), \
	   $(shell find sys -name '*.c' -o -name '*.S' | grep -v '/userland/' | sort))
KOBJS	 = $(patsubst %,$(OBJ)/%.o,$(KSRCS)) $(OBJ)/syscalls.c.o \
	   $(OBJ)/linux_syscalls.c.o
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

# option headers, all of them with 0 or 1, rewritten only when the
# profile's option set changes: the .d files then rebuild exactly the
# files that test the option
KOPT_GEN := $(shell mkdir -p $(OBJ)/include; \
	echo '$(KOPTIONS) of $(KOPT_ALL)' | cmp -s - $(OBJ)/kopts 2>/dev/null || { \
	for o in $(KOPT_ALL); do n=0; for e in $(KOPTIONS); do [ $$o = $$e ] && n=1; done; \
	    printf '\043define N%s %s\t/* profile $(PROFILE) */\n' $$(echo $$o | tr a-z A-Z) $$n \
	    > $(OBJ)/include/$$o.h; done; echo '$(KOPTIONS) of $(KOPT_ALL)' > $(OBJ)/kopts; })

# hassh.h wants <stdint.h>/<stddef.h>: map them to <sys/types.h>
$(OBJ)/sys/kern/subr_hash.c.o: KCFLAGS += -Isys/lib/hassh
# pf_norm declares some locals only under DIAGNOSTIC, but our KASSERT
# always evaluates
$(OBJ)/sys/net/pf_norm.c.o: KCFLAGS += -DDIAGNOSTIC

# the OpenBSD network stack, built against its compat layer
NETCFLAGS = -include sys/sys/net_compat.h -idirafter sys/netcompat -ferror-limit=0 \
	   -DINET6 \
	   -DQUEUE_MACRO_DEBUG \
	   -Wno-unused-variable -Wno-unused-but-set-variable \
	   -Wno-unused-function -Wno-missing-field-initializers \
	   -Wno-pointer-sign -Wno-address-of-packed-member \
	   -Wno-implicit-fallthrough -Wno-unused-label
NETOBJS	 = $(filter $(OBJ)/sys/net/% $(OBJ)/sys/netinet/% $(OBJ)/sys/netinet6/% $(OBJ)/sys/crypto/% \
	   $(OBJ)/sys/net80211/% $(OBJ)/sys/dev/qcom/qcwcn% \
	   $(OBJ)/sys/kern/uipc_% $(OBJ)/sys/kern/sys_socket.c.o \
	   $(OBJ)/sys/kern/kern_pfcompat.c.o $(OBJ)/sys/kern/kern_pledge.c.o $(OBJ)/sys/kern/subr_tree.c.o \
	   $(OBJ)/sys/kern/kern_event.c.o $(OBJ)/sys/kern/kern_ktrace.c.o \
	   $(OBJ)/sys/kern/subr_log.c.o \
	   $(OBJ)/sys/dev/virtio/vionet.c.o, $(KOBJS))
$(NETOBJS): KCFLAGS += $(NETCFLAGS)
# sends mbufs, but is our own: with all warnings
$(OBJ)/sys/dev/usb/dwc3.c.o: KCFLAGS += -include sys/sys/net_compat.h -idirafter sys/netcompat

$(OBJ)/%.c.o: %.c | $(OBJ)/include/machine
	@mkdir -p $(dir $@)
	@echo "  CC  $<"; $(CC) $(KCFLAGS) -MMD -c $< -o $@

$(OBJ)/%.S.o: %.S | $(OBJ)/include/machine
	@mkdir -p $(dir $@)
	@echo "  CC  $<"; $(CC) $(KCFLAGS) -D__ASSEMBLER__ -MMD -c $< -o $@

$(OBJ)/syscalls.c: tools/mksyscalls.py sys/sys/syscall.h $(SYSSRCS) $(OBJ)/kopts
	@mkdir -p $(OBJ)
	python3 tools/mksyscalls.py sys/sys/syscall.h $@ $(SYSSRCS)

$(OBJ)/syscalls.c.o: $(OBJ)/syscalls.c | $(OBJ)/include/machine
	@echo "  CC  $<"; $(CC) $(KCFLAGS) -c $< -o $@

$(OBJ)/linux_syscalls.c: tools/genlinux.py sys/sys/linux_syscall.h sys/kern/sys_linux.c
	@mkdir -p $(OBJ)
	python3 tools/genlinux.py sys/sys/linux_syscall.h $@ sys/kern/sys_linux.c

$(OBJ)/linux_syscalls.c.o: $(OBJ)/linux_syscalls.c | $(OBJ)/include/machine
	@echo "  CC  $<"; $(CC) $(KCFLAGS) -c $< -o $@

# the profile's root tree, packed by tools/build-userland.sh
RAMDISK	?= $(OBJ)/ramdisk.cpio

$(OBJ)/sys/arch/arm64/arm64/ramdisk.S.o: sys/arch/arm64/arm64/ramdisk.S $(RAMDISK)
	@mkdir -p $(dir $@)
	$(CC) $(KCFLAGS) -D__ASSEMBLER__ -DRAMDISK_FILE=\"$(RAMDISK)\" -c $< -o $@

$(RAMDISK):
	@echo "no $@: run tools/build-userland.sh $(PROFILE) first" >&2; exit 1

# every link gets a fresh build id (uname -v, boot banner): it tells an
# updated kernel apart from the known-good one after an A/B boot
$(OBJ)/kernel.elf: $(KOBJS) sys/arch/arm64/conf/kern.ld
	@printf 'const char kern_buildid[] = "%s";\n' \
	    "$(PROFILE)-$$(git describe --always --dirty 2>/dev/null || echo nogit)-$$(date +%Y%m%d.%H%M%S)" \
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

profiles:
	@for p in profiles/*/; do p=$${p%/}; p=$${p#profiles/}; \
	    printf '%-8s %s\n' $$p "$$(sed -n 's/^# profile: //p' profiles/$$p/kernel.mk)"; done

clean:
	rm -rf $(OBJ)

-include $(shell find $(OBJ)/sys -name '*.d' 2>/dev/null)
.PHONY: all qemu clean profiles
