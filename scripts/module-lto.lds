/* SPDX-License-Identifier: GPL-2.0 */
SECTIONS {
	.bss : { *(.bss .bss.[0-9a-zA-Z_]* .bss..L*) }
	.data : { *(.data .data.[0-9a-zA-Z_]* .data..L*) }
	.rodata : { *(.rodata .rodata.[0-9a-zA-Z_]* .rodata..L*) }
	.text : { *(.text .text.[0-9a-zA-Z_]*) }
}
