/* SPDX-License-Identifier: GPL-2.0-or-later */
ENTRY(Reset_Handler)
MEMORY { RAM (rwx) : ORIGIN = 0x20000000, LENGTH = 0x1000 }
__stack0_top = 0x20080000;
__stack1_top = 0x2007f000;
__probe0 = 0x20004000;
__probe1 = 0x20004100;
SECTIONS {
    .vectors : { KEEP(*(.vectors)) } > RAM
    .text : { *(.text*) *(.rodata*) *(.data*) } > RAM
    ASSERT(. <= 0x20000e00, "code overlaps fixed recovery trampoline")
    .trampoline 0x20000e00 : { KEEP(*(.trampoline)) } > RAM
    .bss : { *(.bss*) *(COMMON) } > RAM
    ASSERT(SIZEOF(.bss) == 0, "fixture requires no implicit BSS initialization")
    ASSERT(. <= 0x20001000, "image overlaps mailboxes")
    ASSERT((__probe0 & 31) == 0 && (__probe1 & 31) == 0, "32-byte probe alignment")
    ASSERT(__probe0 >= 0x20002208 && __probe0 + 32 <= __probe1, "probe/trace disjointness")
    ASSERT(__probe1 + 32 < __stack1_top - 0x800, "probe/stack disjointness")
    ASSERT(__stack1_top + 0x800 <= __stack0_top, "private stack disjointness")
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.extab*) *(.comment) }
}
