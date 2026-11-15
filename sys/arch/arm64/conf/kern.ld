ENTRY(_start)
SECTIONS
{
	. = 0xffffffc000000000;
	_text = .;
	.text : {
		*(.text.boot)
		*(.text .text.*)
	}
	. = ALIGN(4096);
	_etext = .;
	_rodata = .;
	.rodata : {
		*(.rodata .rodata.*)
		. = ALIGN(8);
		__start_set_drivers = .;
		KEEP(*(set_drivers))
		__stop_set_drivers = .;
	}
	. = ALIGN(4096);
	_erodata = .;
	.data : { *(.data .data.*) }
	.bss : {
		_bss = .;
		*(.bss .bss.* COMMON)
		_ebss = .;
	}
	. = ALIGN(4096);
	_end = .;
	/DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
