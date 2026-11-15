	.section .rodata
	.balign	16
	.globl	ramdisk_start
ramdisk_start:
#ifdef RAMDISK_FILE
	.incbin	RAMDISK_FILE
#endif
	.globl	ramdisk_end
ramdisk_end:
