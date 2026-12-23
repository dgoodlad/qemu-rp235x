/* SPDX-License-Identifier: GPL-2.0-or-later */
ENTRY(Reset_Handler)
SECTIONS {
    . = 0x20000000;
    .text : { *(.vectors) *(.text*) *(.rodata*) }
    ASSERT(. <= 0x20000600, "Secure control overlaps gateway")
    . = 0x20000600;
    .gateway : { *(.gateway) }
    ASSERT(. <= 0x20000680, "Gateway exceeds NSC region")
    . = 0x20000800;
    .ns_vectors : { *(.ns_vectors) }
    . = 0x20000c00;
    .ns_text : { *(.ns_text) }
    ASSERT(. <= 0x20001000, "NS code overlaps mailboxes")
}
