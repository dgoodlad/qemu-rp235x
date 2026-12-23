/* SPDX-License-Identifier: GPL-2.0-or-later */
/* RAM bootstrap, unchanged ROM data only; no normal-ROM boot. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define OBS ((volatile uint32_t *)(0x20002000 + CORE * 0x400))
extern void fetch_resume(void);
extern uint32_t probe_fetch(uint32_t);
extern char rom_load_word, rom_load_byte, rom_store_word, rom_store_byte;

__attribute__((naked)) static uint32_t load_word(uint32_t a)
{
    __asm__ volatile("mov r2, r0\nldr r0, =0x6d10e953\n"
                     ".global rom_load_word\nrom_load_word: ldr r0, [r2]\nbx lr");
}
__attribute__((naked)) static uint32_t load_byte(uint32_t a)
{
    __asm__ volatile("mov r2, r0\nldr r0, =0x6d10e953\n"
                     ".global rom_load_byte\nrom_load_byte: ldrb r0, [r2]\nbx lr");
}
__attribute__((naked)) static void store_word(uint32_t a, uint32_t v)
{
    __asm__ volatile(".global rom_store_word\nrom_store_word: str r1, [r0]\nbx lr");
}
__attribute__((naked)) static void store_byte(uint32_t a, uint32_t v)
{
    __asm__ volatile(".global rom_store_byte\nrom_store_byte: strb r1, [r0]\nbx lr");
}
__attribute__((noreturn)) static void fail(void)
{
    OBS[0] = 0x42414421;
    for (;;) { __asm__ volatile("wfe"); }
}
#define check(c) do { if (!(c)) { OBS[7] = __LINE__; fail(); } } while (0)

void record_fault(uint32_t *frame, uint32_t exception, uint32_t exc_return)
{
    unsigned action = OBS[3], byte = OBS[4];
    uint32_t addr = OBS[2];
    uint32_t pc = action == 2 ? addr : action == 1 ?
        (uint32_t)(byte ? &rom_store_byte : &rom_store_word) :
        (uint32_t)(byte ? &rom_load_byte : &rom_load_word);
    uint32_t top = 0x20080000 - CORE * 0x1000;

    check(OBS[5] == 1 && exc_return == 0xfffffff9 &&
          (uint32_t)frame >= top - 0x800 && (uint32_t)frame <= top - 32 &&
          !((uint32_t)frame & 7) && frame[6] == pc &&
          (frame[7] & 0x010001ff) == 0x01000000 && !REG(0xe000ed2c));
    if (action == 2) {
        check(exception == 7 && !REG(0xe000ed28) && REG(0xe000ede4) == 0x10 &&
              frame[5] == ((uint32_t)fetch_resume | 1));
        frame[6] = (uint32_t)fetch_resume & ~1u;
        REG(0xe000ede4) = 0x10;
    } else {
        check(exception == 5 && REG(0xe000ed28) == 0x8200 &&
              REG(0xe000ed38) == addr && !REG(0xe000ede4));
        check(action ? frame[0] == addr && frame[1] == OBS[6] :
                       frame[2] == addr && frame[0] == 0x6d10e953);
        frame[6] += 2;
        REG(0xe000ed28) = 0x8200;
    }
    OBS[1]++;
    OBS[5] = 0;
    __asm__ volatile("dsb; isb" ::: "memory");
}

void main(void)
{
    static const uint32_t addresses[] = {
        0x42fc, 0x42ff, 0x4300, 0x7dfc, 0x7dff, 0x7e00, 0x7ffc, 0x7fff,
        0x8000, 0x8000, 0xc2ff, 0xc300, 0xfdff, 0xfe00, 0xffff, 0x10000,
        0x0fffffff,
    };
    static const uint8_t widths[] = {4, 1, 4, 4, 1, 4, 4, 1,
                                    1, 4, 1, 4, 1, 4, 1, 4, 1};
    static const uint32_t fetches[] = {0x4300, 0x7dfc, 0xc300, 0xfdfc};
    for (unsigned i = 0; i < 128; i++) { OBS[i] = 0; }
    REG(0xe000ed24) = 0xf0000;
    /* One explicit NS SAU region covers top-nibble0. IDAU still hardens NSC.
     * SRAM code, stacks and records remain Secure. */
    REG(0xe000edd8) = 0;
    REG(0xe000eddc) = 0;
    REG(0xe000ede0) = 0x0fffffe1;
    REG(0xe000edd0) = 1;
    __asm__ volatile("dsb; isb" ::: "memory");
    for (unsigned i = 0; i < sizeof(addresses) / sizeof(addresses[0]); i++) {
        uint32_t addr = addresses[i], response;
        unsigned byte = widths[i] == 1, denied = i >= 8;
        volatile uint32_t *row = OBS + 16 + i * 5;
        row[0] = addr;
        __asm__ volatile("tt %0, %1" : "=r"(response) : "r"(addr));
        row[1] = response;
        OBS[2] = addr; OBS[3] = 0; OBS[4] = byte; OBS[5] = denied;
        row[2] = byte ? load_byte(addr) : load_word(addr);
        check(!OBS[5]);
        OBS[3] = 1; OBS[5] = denied;
        OBS[6] = 0xa7315ec9 ^ (CORE << 12) ^ (i * 0x10203);
        if (byte) { store_byte(addr, OBS[6]); } else { store_word(addr, OBS[6]); }
        check(!OBS[5]);
        OBS[3] = 0; OBS[5] = denied;
        row[3] = byte ? load_byte(addr) : load_word(addr);
        check(!OBS[5] && row[3] == row[2]);
        row[4] = OBS[1];
    }
    for (unsigned i = 0; i < 4; i++) {
        OBS[2] = fetches[i]; OBS[3] = 2; OBS[5] = 1;
        (void)probe_fetch(fetches[i] | 1);
        check(!OBS[5]);
        OBS[104 + i] = OBS[1];
    }
    uint32_t control, ipsr;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    check(!control && !ipsr && !REG(0xe000ed28) && !REG(0xe000ede4));
    OBS[8] = CORE;
    OBS[9] = 0x13579bdf ^ CORE;
    __asm__ volatile("dmb" ::: "memory");
    OBS[0] = 0x444f4e45;
    for (;;) { __asm__ volatile("wfe"); }
}
