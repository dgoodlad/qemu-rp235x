// SPDX-License-Identifier: GPL-2.0-or-later
#![no_std]
use core::ptr::{addr_of, read_volatile, write_volatile};

#[no_mangle]
static mut INITIALIZED: u32 = 0x72a91c53;
#[no_mangle]
static mut ZERO: u32 = 0;

#[no_mangle]
pub unsafe extern "C" fn rust_main(out: *mut u32) -> u32 {
    let data = read_volatile(addr_of!(INITIALIZED));
    let zero = read_volatile(addr_of!(ZERO));
    let mixed = data.rotate_left(7) ^ 0x51c3a927;
    write_volatile(out.add(1), data);
    write_volatile(out.add(2), zero);
    write_volatile(out.add(3), mixed);
    if data == 0x72a91c53 && zero == 0 {
        0x52555354
    } else {
        0xbad05253
    }
}
