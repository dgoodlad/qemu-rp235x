/* SPDX-License-Identifier: GPL-2.0-or-later */
ENTRY(boot_entry)
MEMORY {
    FLASH(rx) : ORIGIN = 0x10000000, LENGTH = 4M
    RAM(rwx) : ORIGIN = 0x20002000, LENGTH = 16K
}
SECTIONS {
    .vectors : { KEEP(*(.vectors)) } > FLASH
    .embedded_block : { KEEP(*(.embedded_block)) } > FLASH
    .text : { *(.text*) *(.rodata*) . = ALIGN(4); } > FLASH
    .ARM.exidx : { *(.ARM.exidx*) } > FLASH
    .data : {
        _sdata = .; *(.data*) . = ALIGN(4); _edata = .;
    } > RAM AT> FLASH
    _sidata = LOADADDR(.data);
    .bss (NOLOAD) : {
        _sbss = .; *(.bss*) *(COMMON) . = ALIGN(4); _ebss = .;
    } > RAM
}
