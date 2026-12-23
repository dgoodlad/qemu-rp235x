/* SPDX-License-Identifier: GPL-2.0-or-later */
ENTRY(Reset_Handler)
MEMORY { RAM (rwx) : ORIGIN = 0x20000000, LENGTH = 0x1000 }
SECTIONS {
    .vectors : { KEEP(*(.vectors)) } > RAM
    .text : { *(.text*) *(.rodata*) *(.data*) } > RAM
    .bss : { *(.bss*) *(COMMON) } > RAM
    ASSERT(SIZEOF(.bss) == 0, "fixture requires no implicit BSS initialization")
    ASSERT(. <= 0x20001000, "image overlaps mailboxes")
    ASSERT(0x20001248 <= 0x20002000, "phase flags overlap observations")
    ASSERT(0x20002040 <= 0x20002100, "private observations overlap")
    ASSERT(0x20002140 < 0x2007e800, "observations overlap core1 stack window")
    ASSERT(0x2007f000 <= 0x2007f800, "private stack windows overlap")
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) }
}
