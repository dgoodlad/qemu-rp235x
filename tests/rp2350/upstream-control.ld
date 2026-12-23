/* SPDX-License-Identifier: GPL-2.0-or-later */
ENTRY(Reset_Handler)
SECTIONS {
    . = DEFINED(IMAGE_BASE) ? IMAGE_BASE : 0x10000000;
    .text : { *(.vectors) *(.text*) }
}
