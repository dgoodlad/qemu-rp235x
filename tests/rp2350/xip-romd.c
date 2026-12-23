/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Actual CPU reads/fetches: image refresh, live writes and maintenance. */
#include <stdint.h>
#define R(a) (*(volatile uint32_t *)(a))
#define OBS ((volatile uint32_t *)(0x20002000 + R(0xd0000000) * 0x100))
#define CTRL R(0x400c8000)
#define ACCESS R(0x400c8010)
#define MAP R(0x400d0034)

static void check(unsigned yes)
{
    OBS[1]++;
    if (!yes) {
        OBS[0] = 0x42414421;
        for (;;) { __asm__ volatile("wfe"); }
    }
}

__attribute__((naked)) static uint32_t load(uint32_t address)
{
    __asm__ volatile("ldr r0, [r0]\nbx lr");
}

void fault(uint32_t *frame)
{
    if (OBS[2]) {
        OBS[2] = 0;
        OBS[3]++;
        frame[6] += 2; /* The explicit 16-bit LDR in load(). */
        frame[0] = 0;
        R(0xe000ed28) = R(0xe000ed28);
        return;
    }
    OBS[8] = R(0xe000ed28);
    OBS[9] = R(0xe000ed2c);
    OBS[10] = frame[6];
    OBS[11] = R(0xe000ed38);
    check(0);
}

__attribute__((naked)) static void handler(void)
{
    __asm__ volatile("mrs r0, msp\nb fault");
}

static const uint32_t vectors[16] __attribute__((aligned(128))) = {
    [3] = (uint32_t)handler, [5] = (uint32_t)handler,
};

void record_fault(uint32_t *frame, uint32_t exception, uint32_t exc_return)
{
    check(0);
}

void main(void)
{
    uint32_t (*function)(void) = (void *)0x10000009;
    uint32_t (*quiet)(void) = (void *)0x10002009;
    if (R(0xd0000000)) {
        OBS[0] = 0x444f4e45;
        for (;;) { __asm__ volatile("wfe"); }
    }
    OBS[0] = OBS[1] = OBS[2] = OBS[3] = 0;
    R(0xe000ed08) = (uint32_t)vectors;
    R(0xe000ed24) = 1 << 17;
    ACCESS = 0;
    check(load(0x10000000) == 0x17c349a5);
    check(function() == 0x5a);
    check(ACCESS == 0); /* These must be direct ROMD reads and fetches. */
    OBS[4] = 0x52454144;
    while (OBS[4] == 0x52454144) {
        OBS[5] = function(); /* Host changes ATRANS while this CPU runs. */
    }
    check(load(0x10000000) == 0xb5317ea9);
    check(function() == 0xa3);
    OBS[4] = OBS[5] = 0;
    MAP = 0x04000000;
    R(0x10000000) = 0xfeedbeef;
    check(ACCESS != 0); /* Stores still take the real read-only MMIO action. */
    check(load(0x10000000) == 0x17c349a5);
    MAP = 0x04000001;
    check(load(0x10000000) == 0xb5317ea9);
    check(function() == 0xa3); /* Also invalidate already translated code. */
    MAP = 0x04000000;
    check(load(0x10001000) == 0xb5317ea9); /* Warm a distinct image page. */
    MAP = 0;
    OBS[2] = 1;
    load(0x10001000); /* No ordinary cache line from the earlier live store. */
    check(!OBS[2] && OBS[3] == 1); /* Revoked SIZE must not retain a grant. */
    MAP = 0x04000000;
    *(volatile uint8_t *)0x18000002 = 0; /* Live invalidate by address. */
    check(load(0x10000000) == 0x17c349a5);
    check(function() == 0x5a);
    CTRL = 0x80; /* Cache disabled: CPU reads fall back to checked QMI. */
    ACCESS = 0;
    check(load(0x10000000) == 0x17c349a5);
    check(ACCESS != 0);
    CTRL = 0x83;
    ACCESS = 0;
    check(function() == 0x5a);
    check(ACCESS == 0);
    R(0x40060018) = 0xacce00ef; /* Revoke core0's warmed XIP grant. */
    OBS[2] = 1;
    load(0x10000000);
    check(!OBS[2] && OBS[3] == 2);
    R(0x40060018) = 0xacce00ff;
    check(function() == 0x5a);
    /* Maintenance that leaves every pin alone keeps the published image and
     * the translations made from it: the host counts one at quiet().
     */
    check(quiet() == 0x3c);
    *(volatile uint8_t *)0x18002000 = 0; /* Invalidate an unpinned line. */
    *(volatile uint8_t *)0x18000001 = 0; /* Clean. */
    ACCESS = 0;
    check(quiet() == 0x3c && ACCESS == 0);
    *(volatile uint8_t *)0x18000007 = 0; /* Pin lower cache: stay checked. */
    ACCESS = 0;
    check(function() == 0x5a && ACCESS != 0);
    *(volatile uint8_t *)0x18000000 = 0;
    ACCESS = 0;
    check(function() == 0x5a && ACCESS == 0);
    /* Invalidate by address releases a lower pin too. */
    *(volatile uint8_t *)0x18000007 = 0;
    ACCESS = 0;
    check(function() == 0x5a && ACCESS != 0);
    *(volatile uint8_t *)0x18000002 = 0;
    ACCESS = 0;
    check(function() == 0x5a && ACCESS == 0);
    /* So does pinning an upper-half tag into the same set and way. */
    *(volatile uint8_t *)0x18000007 = 0;
    ACCESS = 0;
    check(function() == 0x5a && ACCESS != 0);
    *(volatile uint8_t *)0x1a000007 = 0;
    ACCESS = 0;
    check(function() == 0x5a && ACCESS == 0);
    /* Pinned SRAM and its maintenance remain live, never flash snapshots. */
    *(volatile uint8_t *)0x1a001007 = 0;
    R(0x12001000) = 0x6fa927d1;
    check(load(0x12001000) == 0x6fa927d1);
    OBS[0] = 0x444f4e45;
    for (;;) { __asm__ volatile("wfe"); }
}
