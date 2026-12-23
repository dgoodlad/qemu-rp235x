/* SPDX-License-Identifier: GPL-2.0-or-later */
ENTRY(Reset_Handler)
SECTIONS {
    . = 0x20000000;
    .text : { *(.vectors) *(.text*) }
    ASSERT(. <= 0x20000400, "Secure control overlaps NS vectors")
    . = 0x20000400;
    .ns_vectors : { *(.ns_vectors) }
    . = 0x20000800;
    .ns_text : { *(.ns_text) }
}
