/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host-only digital lifecycle discriminator, not a physical reset recipe. */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define BOOTS ((volatile uint32_t *)0x20003000)
#define READY ((volatile uint32_t *)0x20003010)
#define PHASE REG(0x20003020)
#define OBS ((volatile uint32_t *)(0x20002000 + core * 0x100))

static void publish(volatile uint32_t *where, uint32_t value)
{
    __asm__ volatile("dmb" ::: "memory");
    *where = value;
    __asm__ volatile("dsb; sev" ::: "memory");
}

static void wait(volatile uint32_t *where, uint32_t value)
{
    while (*where != value) {
        __asm__ volatile("wfe");
    }
    __asm__ volatile("dmb" ::: "memory");
}

static void check(int condition, uint32_t predicate)
{
    unsigned core = REG(0xd0000000);

    if (!condition) {
        OBS[30] = predicate;
        publish(&OBS[0], 0x42414421);
        for (;;) {
            __asm__ volatile("wfe");
        }
    }
}

void record_fault(uint32_t exception)
{
    unsigned core = REG(0xd0000000);

    OBS[31] = exception;
    check(0, 0xf00);
}

static void changed_state(unsigned core)
{
    /* Distinct bank values, NS-targeted IRQ1, priorities and pending state.
     * IRQs stay disabled: reset must resample shared TIMER0 IRQ0's high
     * level without requiring a new edge or an exception handler.
     */
    REG(0xe000ed0c) = 0x05fa0308;
    REG(0xe002ed0c) = 0x05fa0500;
    REG(0xe000e380) = 2;
    REG(0xe000e400) = 0x000000a0;
    REG(0xe002e400) = 0x0000b000;
    REG(0xe000e200) = 4;
    REG(0xe002e200) = 2;
    REG(0xe002ed08) = 0x20000c00;
    for (unsigned bank = 0; bank < 2; bank++) {
        uint32_t base = bank ? 0xe002e010 : 0xe000e010;

        REG(base + 4) = 31 + core * 8 + bank;
        REG(base + 8) = 0;
        REG(base) = 5;
        while (!(REG(base) & 0x10000)) {
            __asm__ volatile("nop");
        }
    }
    check((REG(0xe000ed0c) & 0x708) == 0x308 &&
          (REG(0xe002ed0c) & 0x700) == 0x500 &&
          REG(0xe000e380) == 2 && (REG(0xe000e200) & 5) == 5 &&
          (REG(0xe002e200) & 2) == 2, 0x100 + core);
}

static void retained(unsigned core)
{
    check(REG(0x400e0808) == 0xfc && REG(0x400e0800) == 3 &&
          REG(0x400e0000 + core * 4) == (0x69a12340 + core) &&
          REG(0x40060000) == 5 && REG(0x400b0044) == 1,
          0x200 + core);
}

void main(void)
{
    unsigned core = REG(0xd0000000);
    unsigned boot = ++BOOTS[core];

    check(boot <= 3, 1);
    OBS[1] = REG(0xe000ed00);
    OBS[2] = REG(0xe000ed90);
    OBS[3] = REG(0xe002ed90);
    OBS[4] = REG(0xe000edd4);
    check(OBS[1] == 0x411fd210 && OBS[2] == 0x800 &&
          OBS[3] == 0x800 && OBS[4] == 8, 2);
    if (boot == 1) {
        check(REG(0x400e080c + core * 4) == (1u << core), 3);
        REG(0x400e0800) = 1u << core;
        REG(0x400e0000 + core * 4) = 0x69a12340 + core;
        if (!core) {
            REG(0x40023000) = 0x800000;
            REG(0x400b0044) = 1; /* Survives every core-local reset. */
            REG(0x400600a0) = 0xacce00f8; /* UART0 policy canary. */
            REG(0x40060000) = 0xacce0001;
            REG(0x40060008) = 0xacce0001; /* Locked core0 cannot CFGRESET. */
            check(REG(0x400600a0) == 0xf8, 4);
        }
        changed_state(core);
        publish(&READY[core], 1);
        wait(&READY[core ^ 1], 1);
        if (core) {
            REG(0x40060008) = 0xacce0000;
            check(REG(0x400600a0) == 0xf8, 5);
            REG(0x40060008) = 0xacce0001;
            check(REG(0x400600a0) == 0xfc, 6);
            publish(&PHASE, 1);
        }
    } else {
        /* Capture reset values before changing either bank again. */
        unsigned slot = 5 + (boot - 2) * 10;

        OBS[slot] = REG(0xe000ed0c) & 0x708;
        OBS[slot + 1] = REG(0xe002ed0c) & 0x700;
        OBS[slot + 2] = REG(0xe000e380);
        OBS[slot + 3] = REG(0xe000e400);
        OBS[slot + 4] = REG(0xe002e400);
        OBS[slot + 5] = REG(0xe000e200);
        OBS[slot + 6] = REG(0xe002ed08);
        OBS[slot + 7] = REG(0xe000e010) & 0x10007;
        OBS[slot + 8] = REG(0xe002e010) & 0x10007;
        OBS[slot + 9] = REG(0xe000e014) | REG(0xe002e014);
        for (unsigned i = 0; i < 10; i++) {
            check(OBS[slot + i] == (i == 5 ? 1 : 0), 0x300 + i);
        }
        retained(core);
        /* Peer has not reset out of order; shared mailboxes are not rebuilt. */
        check(BOOTS[core ^ 1] == (core ? boot : boot - 1), 7);
        if (boot == 2) {
            changed_state(core);
        }
        publish(&PHASE, (boot - 1) * 2 + core);
    }
    if (boot < 3) {
        wait(&PHASE, (boot - 1) * 2 + core + 1);
        retained(core);
        check(REG(0xe000e380) == 2 &&
              (REG(0xe000ed0c) & 0x708) == 0x308 &&
              (REG(0xe002ed0c) & 0x700) == 0x500, 8);
        /* Same Secure write updates the gate and requests local reset. */
        REG(0xe000ed0c) = 0x05fa000c;
        __asm__ volatile("dsb; isb" ::: "memory");
        for (;;) {
            __asm__ volatile("wfe");
        }
    }
    wait(&PHASE, 5);
    OBS[25] = BOOTS[0];
    OBS[26] = BOOTS[1];
    retained(core);
    publish(&OBS[0], 0x444f4e45);
    for (;;) {
        __asm__ volatile("wfe");
    }
}
