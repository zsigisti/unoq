	.section .rdata, "dr"
	.balign 16
	.globl	kernel_elf
kernel_elf:
	.incbin	KERNEL_ELF
	.globl	kernel_elf_end
kernel_elf_end:
