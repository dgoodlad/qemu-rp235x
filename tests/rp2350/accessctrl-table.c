/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define BASE 0x40060000u
#define PASSWORD 0xacce0000u
#define CORE REG(0xd0000000)
#define RESULT ((volatile uint32_t *)(0x20001000 + CORE * 0x1000))

/* Independent literals from release8 Tables950..1003 and pinned SDK. */
static const uint8_t resets[54] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xfc, 0xfc, 0xfc, 0xfc,
    0xfc, 0xb8, 0xb8, 0xff, 0xfc, 0xfc, 0xfc, 0xfc,
    0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc,
    0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xfc, 0xb8,
    0xb8, 0xf8, 0xb8, 0xb8, 0xb8, 0xb8, 0xb8, 0xb8,
    0xb8, 0xb8, 0xb8, 0xb8, 0xb8, 0xf8,
};
extern void probe_store(uint32_t address, uint32_t value);
extern void probe_unpriv(uint32_t address, uint32_t value);
extern uint32_t probe_load(uint32_t address);
extern uint32_t probe_ns(uint32_t address, uint32_t value, uint32_t operation);
static volatile uint32_t expected_faults[2];
#define expected_fault expected_faults[CORE]

static void require(int good)
{
    if (!good) {
        RESULT[0] = 0xbad;
        for (;;) { __asm__ volatile("wfi"); }
    }
}

void record_fault(uint32_t *frame)
{
    require(expected_fault && REG(0xe000ed28) == 0x8200 &&
            REG(0xe000ed38) == expected_fault);
    expected_fault = 0;
    RESULT[2]++;
    frame[6] += 4; /* Only explicitly armed, fixed-width probe stores. */
    REG(0xe000ed28) = 0x8200;
    REG(0xe000ed2c) = 0x40000000;
}

void peer_main(void)
{
    unsigned last = 0;

    for (;;) {
        unsigned command = RESULT[0];
        if (command == last) {
            __asm__ volatile("yield");
            continue;
        }
        __asm__ volatile("dmb" ::: "memory");
        RESULT[2] = 0;
        expected_fault = RESULT[3] & 1 ? 0x20081000 : 0;
        RESULT[4] = probe_load(0x20081000);
        require(!expected_fault);
        expected_fault = RESULT[3] & 2 ? 0x401000b0 : 0;
        RESULT[5] = probe_load(0x401000b0);
        require(!expected_fault);
        if (!(RESULT[3] & 2)) {
            probe_store(0x401000b0, 0x2c931af7);
        }
        REG(BASE + 0x58) = PASSWORD | 0x5b;
        RESULT[6] = REG(BASE + 0x58);
        REG(BASE + 4) = PASSWORD; /* Forced core1 cannot restore Secure. */
        RESULT[7] = REG(BASE + 4);
        RESULT[8] = REG(0xd0000190); /* Local SIO is not reattributed. */
        last = command;
        __asm__ volatile("dmb" ::: "memory");
        RESULT[1] = last;
    }
}

void main(void)
{
    RESULT[0] = RESULT[1] = RESULT[2] = RESULT[3] = 0;
    require(REG(BASE) == 4);
    for (unsigned i = 0; i < 54; i++) {
        uint32_t a = BASE + 0x14 + 4 * i;
        RESULT[1] = i + 1;
        require(REG(a) == resets[i]);
        REG(a) = PASSWORD | 0xffff; /* Reserved low16 bits never stick. */
        require(REG(a) == 0xff && probe_ns(a, 0, 0) == 0xff);
        probe_ns(a, PASSWORD, 1);
        require(REG(a) == 0xfe); /* Only NSU, never the other seven bits. */
        probe_ns(a, PASSWORD | 1, 1);
        require(REG(a) == 0xff);
        /* Do not revoke the NS probe's own striped SRAM fetch/stack. */
        if (i < 2 || i >= 12) {
            REG(a) = PASSWORD | 0xfc;
            probe_ns(a, PASSWORD | 1, 1);
            require(REG(a) == 0xfc); /* No NSP: NSU is not delegated. */
        }
        REG(a) = PASSWORD | 0xff;
        expected_fault = a;
        probe_store(a, 0); /* Bad password faults even from SP. */
        require(!expected_fault && REG(a) == 0xff);
        expected_fault = a;
        probe_unpriv(a, PASSWORD);
        require(!expected_fault && REG(a) == 0xff);
        expected_fault = a;
        probe_ns(a, PASSWORD, 2);
        require(!expected_fault && REG(a) == 0xff);
        REG(a) = PASSWORD | resets[i];
    }
    /* Control registers are not NS-writable; GPIO masks need no password. */
    REG(BASE + 12) = 0x59ac173e;
    REG(BASE + 16) = 0xffffffff;
    require(REG(BASE + 16) == 0xff00ffff);
    probe_ns(BASE + 12, 0, 1);
    probe_ns(BASE + 4, PASSWORD | 2, 1);
    probe_ns(BASE, PASSWORD | 0xf, 1);
    require(REG(BASE + 12) == 0x59ac173e && REG(BASE + 4) == 0 && REG(BASE) == 4);
    REG(BASE + 4) = PASSWORD | 0xffff;
    require(REG(BASE + 4) == 2);
    REG(BASE + 8) = PASSWORD | 1;
    require(REG(BASE + 4) == 2 && REG(BASE + 8) == 0 && REG(BASE + 12) == 0);
    REG(BASE + 4) = PASSWORD;
    for (unsigned i = 0; i < 54; i++) {
        require(REG(BASE + 0x14 + 4 * i) == resets[i]);
    }
    /* Every register readable by DMA, but every write faults on its real
     * system-bus port, even GPIO words without a password. */
    REG(0x40023000) = 4;
    REG(0x50000480) = 3;
    for (unsigned offset = 0; offset < 0xec; offset += 4) {
        uint32_t a = BASE + offset, before = REG(a);
        REG(0x50000000) = a;
        REG(0x50000004) = 0x20081000;
        REG(0x50000008) = 1;
        REG(0x5000000c) = 0x00fe0059;
        while (REG(0x5000000c) & 0x04000000) { __asm__ volatile("yield"); }
        require(REG(0x5000000c) == 0x00fe0059 &&
                REG(0x50000008) == 0 && REG(0x20081000) == before);
        REG(0x20081004) = 0xacce00ff;
        REG(0x50000000) = 0x20081004;
        REG(0x50000004) = a;
        REG(0x50000008) = 1;
        REG(0x5000000c) = 0x00fe0059;
        while (REG(0x5000000c) & 0x04000000) { __asm__ volatile("yield"); }
        require(REG(0x5000000c) == 0xa0fe0059 && REG(a) == before);
        REG(0x50000010) = 0x60fe0058;
        RESULT[3]++;
    }
    /* Core0 cannot unlock itself or reset configuration after LOCK. */
    REG(BASE) = PASSWORD | 1;
    REG(BASE) = PASSWORD;
    REG(BASE + 0x58) = PASSWORD | 0xff;
    REG(BASE + 8) = PASSWORD | 1;
    require(REG(BASE) == 5 && REG(BASE + 0x58) == 0xb8);
    expected_fault = BASE + 0x58;
    probe_store(BASE + 0x58, 0xff);
    require(!expected_fault);
    expected_fault = BASE + 0x58;
    probe_unpriv(BASE + 0x58, PASSWORD | 0xff);
    require(!expected_fault);
    __asm__ volatile("dmb" ::: "memory");
    RESULT[0] = 0xacc354;
}
