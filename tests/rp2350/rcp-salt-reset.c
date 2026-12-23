/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Which RCP salts each core-local reset clears. Both cores report only salt
 * validity: the A4 runs behind this rule did not read salt values. */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define OBS ((volatile uint32_t *)0x20002000)
#define BOOTS (&OBS[1])
#define VALID ((volatile uint32_t (*)[2])&OBS[3])
/* Core 0 asks, core 1 answers with the same number. */
#define ASK OBS[16]
#define ANSWER OBS[17]
#define RESET 0x80000000
#define PROC1 (1u << 24)

static uint32_t salt_status(void)
{
    uint32_t status;

    __asm__ volatile("mrc p7, #1, %0, c0, c0, #0" : "=r"(status));
    return status;
}

static void local_reset(void)
{
    __asm__ volatile("dsb" ::: "memory");
    REG(0xe000ed0c) = 0x05fa0004;
    __asm__ volatile("dsb" ::: "memory");
    for (;;) {
        __asm__ volatile("wfe");
    }
}

static void sample(unsigned stage)
{
    ASK = stage + 1;
    while (ANSWER != stage + 1) {
        __asm__ volatile("yield");
    }
    VALID[stage][0] = salt_status();
}

/* Write only invalid salts. A second write to a valid one is an RCP fault,
 * and each stage must start from two valid salts whatever the last one did. */
static void seed(unsigned stage)
{
    if (VALID[stage][0] != 0xa500a500) {
        __asm__ volatile("mcrr p7, #8, %0, %1, c0" ::
            "r"(0x9abcdef0), "r"(0x12345678));
    }
    if (VALID[stage][1] != 0xa500a500) {
        __asm__ volatile("mcrr p7, #8, %0, %1, c1" ::
            "r"(0x0fedcba9), "r"(0x87654321));
    }
}

static void wait_boot(unsigned count)
{
    while (BOOTS[1] != count) {
        __asm__ volatile("yield");
    }
}

void main(void)
{
    unsigned core = REG(0xd0000000);
    unsigned boot = ++BOOTS[core];

    REG(0xe000ed88) = 3 << 14; /* CP7 */
    __asm__ volatile("dsb; isb" ::: "memory");
    if (core) {
        uint32_t seen = ANSWER;

        for (;;) {
            uint32_t ask = ASK;

            if (ask == RESET && boot == 1) {
                local_reset();
            }
            if (ask != seen && ask != RESET) {
                VALID[ask - 1][1] = salt_status();
                __asm__ volatile("dmb" ::: "memory");
                ANSWER = seen = ask;
            }
        }
    }
    if (boot == 1) {
        wait_boot(1);
        seed(0); /* Nothing sampled yet: both read as invalid. */
        sample(0);

        ASK = RESET;
        wait_boot(2);
        sample(1);
        seed(1);

        REG(0x4001a004) = PROC1; /* PSM.FRCE_OFF set, then clear. */
        while (REG(0x4001800c) & PROC1) {
            __asm__ volatile("yield");
        }
        REG(0x4001b004) = PROC1;
        wait_boot(3);
        sample(2);
        seed(2);
        local_reset();
    }
    sample(3);
    seed(3);
    sample(4);
    OBS[0] = 0x444f4e45;
    for (;;) {
        __asm__ volatile("wfi");
    }
}
