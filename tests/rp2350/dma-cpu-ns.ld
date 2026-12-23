/* SPDX-License-Identifier: GPL-2.0-or-later */
ENTRY(Reset_Handler)
SECTIONS {
    . = 0x20000000;
    .vectors : { KEEP(*(.vectors)) }
    .text : { *(.text*) *(.rodata*) }
    .data : { *(.data*) }
    .bss : { *(.bss*) *(COMMON) }
    ASSERT(. <= 0x20000c00, "Secure control overlaps NS vectors")
    . = 0x20000c00;
    .ns_vectors : { KEEP(*(.ns_vectors)) }
    . = 0x20000d00;
    .ns_text : { *(.ns_text) }
    ASSERT(. <= 0x20001000, "NS image overlaps mailbox")
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) }
}
