/* SPDX-License-Identifier: GPL-2.0-or-later */
ENTRY(boot_entry)
MEMORY { FLASH(rx) : ORIGIN = 0x10000000, LENGTH = 4M }
SECTIONS {
    .vectors : { KEEP(*(.vectors)) } > FLASH
    .embedded_block : { KEEP(*(.embedded_block)) } > FLASH
    .text : { *(.text*) } > FLASH
}
