/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host-only reset/continuity control, not a silicon timing or ROM oracle. */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define OBS ((volatile uint32_t *)0x20002000)
#define FRCE_OFF REG(0x40018004)
#define DONE REG(0x4001800c)

static void check(int condition, unsigned predicate)
{
    if (!condition) {
        OBS[1] = predicate;
        OBS[0] = 0x42414421;
        for (;;) {
            __asm__ volatile("wfi");
        }
    }
}

static void settle(void)
{
    for (volatile unsigned i = 0; i < 10000; i++) {
        __asm__ volatile("sev");
    }
}

void main(void)
{
    unsigned core = REG(0xd0000000);

    OBS[2 + core]++;
    if (core) {
        for (;;) {
            OBS[4]++;
            __asm__ volatile("wfe");
        }
    }
    while (!OBS[3]) {
        __asm__ volatile("sev");
    }
    REG(0x40023000) = 0x800; /* Release PIO0 only. */
    REG(0x502000c8) = 0x70000;
    REG(0x50200174) = 0x100; /* Shared PIO IRQ line stays asserted. */
    REG(0x20003000) = 0x6d93a52b;
    FRCE_OFF = 0x01000000;
    check(FRCE_OFF == 0x01000000, 1);
    settle();
    unsigned progress = OBS[4];
    check(!(DONE & 0x01000000), 2);
    settle();
    check(OBS[4] == progress && OBS[3] == 1, 3);
    check(REG(0x502000c8) == 0x70000, 4);
    check(REG(0x20003000) == 0x6d93a52b && OBS[2] == 1, 5);
    /* Repeated SET/ordinary writes and production-disabled FRCE_ON neither
     * pulse nor release the persistent PROC1 request. */
    REG(0x4001a004) = 0x01000000;
    REG(0x40018000) = 0x01000000;
    settle();
    check(OBS[4] == progress && FRCE_OFF == 0x01000000, 6);
    /* Release through CLEAR: normal reset vector entry increments boots. */
    REG(0x4001b004) = 0x01000000;
    while (!(DONE & 0x01000000) || OBS[3] != 2) {
        __asm__ volatile("sev");
    }
    check(FRCE_OFF == 0 && OBS[2] == 1, 7);
    check(REG(0x502000c8) == 0x70000, 8);
    OBS[5] = REG(0xe000e200) & (1u << 15);
    check(OBS[5] == 1u << 15, 9);
    OBS[6] = DONE & 0x01000000;
    OBS[0] = 0x444f4e45;
    for (;;) {
        __asm__ volatile("wfi");
    }
}
