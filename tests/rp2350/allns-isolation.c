/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Guest-only SAU transition: acknowledged Secure IRQ -> unchanged exempt ROM
 * memcpy -> actual NS exception return. No Secure SRAM fetch after ALLNS1.
 * Reuses dma-cpu-ns.S/.ld unchanged; this is a RAM probe, not normal ROM boot.
 */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define OBS_ADDR (0x20002400 + ACTIVE_CORE * 0x100)
#define OBS ((volatile uint32_t *)OBS_ADDR)
extern char ns_before_load, ns_after_load;

__attribute__((noreturn)) static void fail(uint32_t predicate)
{
    OBS[30] = predicate;
    OBS[0] = 0x42414421;
    for (;;) { __asm__ volatile("wfe"); }
}

void record_fault(uint32_t *frame, uint32_t exception, uint32_t exc_return)
{
    uint32_t pc = OBS[9] ? (uint32_t)&ns_after_load :
                          (uint32_t)&ns_before_load;
    OBS[10] = frame[6];
    OBS[11] = exc_return;
    OBS[12] = REG(0xe000ede4);
    OBS[13] = REG(0xe000ede8);
    OBS[14] = exception;
    if (exception != 7 || exc_return != 0xffffffb9 ||
        (uint32_t)frame != 0x20070000 - ACTIVE_CORE * 0x1000 - 32 ||
        frame[6] != pc || OBS[12] != 0x48 || OBS[13] != 0x10000000 ||
        REG(0xe000ed28) || REG(0xe002ed28) || REG(0xe000ed2c) ||
        OBS[9] >= (MODE == 1 ? 2 : 1)) { fail(1); }
    OBS[9]++;
    REG(0xe000ede4) = 0x48;
    frame[6] += 2;
    __asm__ volatile("dsb; isb" ::: "memory");
}

__attribute__((naked)) static void fault_entry(void)
{
    __asm__ volatile("tst lr, #64\nite eq\nmrseq r0, msp_ns\n"
                     "mrsne r0, msp\nmrs r1, ipsr\nmov r2, lr\nb record_fault");
}

__attribute__((naked)) static void irq_entry(void)
{
    __asm__ volatile("ldr r0, =0x400b0044\nmovs r1, #0\nstr r1, [r0]\n"
                     "ldr r0, =%c0\nmrs r1, ipsr\nstr r1, [r0, #60]\n"
                     "str lr, [r0, #64]\nldr r1, =0xe000edd0\nldr r2, [r1]\n"
                     "str r2, [r0, #68]\nldr r1, =0xe000ed28\nldr r2, [r1]\n"
                     "str r2, [r0, #100]\nldr r2, [r1, #188]\n"
                     "str r2, [r0, #104]\nldr r3, [r0, #12]\n"
                     "add r1, r0, #76\nldr r0, =0xe000edd0\nmovs r2, #4\n"
                     "dsb\nbx r3" :: "i"(OBS_ADDR));
}

__attribute__((naked, used, section(".allns_ns"))) static void ns_start(void)
{
    __asm__ volatile("ldr r0, =%c0\nmrs r2, control\nstr r2, [r0, #88]\n"
                     "mrs r2, ipsr\nstr r2, [r0, #92]\nmov r2, sp\n"
                     "str r2, [r0, #96]\nldr r1, =0x10001000\nldr r2, [r1]\n"
                     "str r2, [r0, #16]\ntt r2, r1\n"
                     "and r2, r2, #0xc0000\nstr r2, [r0, #20]\n"
                     "ldr r1, =0x10000000\nldr r2, =0x6d10e953\n"
                     ".global ns_before_load\nns_before_load:\nldr r2, [r1]\n"
                     "str r2, [r0, #24]\nldr r1, =0x400b0044\n"
                     "movs r2, #1\nstr r2, [r1]\n"
                     /* The next fetch after ROM exception return is NS. */
                     "ldr r1, =0x10000000\nldr r2, =0x6d10e953\n"
                     ".global ns_after_load\nns_after_load:\nldr r2, [r1]\n"
                     "str r2, [r0, #28]\ntt r2, r1\n"
                     "and r2, r2, #0xc0000\nstr r2, [r0, #32]\n"
                     "ldr r1, =0x444f4e45\nstr r1, [r0]\n"
                     "1: wfe\nb 1b" :: "i"(OBS_ADDR));
}

__attribute__((naked)) static void ns_enter(void)
{
    __asm__ volatile("ldr r4, =ns_start\nbic r4, r4, #1\nblxns r4\nb .");
}

static const uint32_t vectors[68]
    __attribute__((aligned(512), section(".allns_vectors"))) = {
    [2] = (uint32_t)fault_entry, [3] = (uint32_t)fault_entry,
    [4] = (uint32_t)fault_entry, [5] = (uint32_t)fault_entry,
    [6] = (uint32_t)fault_entry, [7] = (uint32_t)fault_entry,
    [16] = (uint32_t)irq_entry,
};

void main(void)
{
    if (REG(0xd0000000) == 0) {
        REG(0xe000ed88) = 3 << 14;
        uint32_t lo = 0x12345678, hi = 0x9abcdef0;
        if (ACTIVE_CORE == 0) {
            __asm__ volatile("mcrr p7, #8, %0, %1, c0" :: "r"(lo), "r"(hi));
        } else {
            __asm__ volatile("mcrr p7, #8, %0, %1, c1" :: "r"(lo), "r"(hi));
            REG(0x200027fc) = 1;
            __asm__ volatile("dsb; sev" ::: "memory");
        }
    }
    if (REG(0xd0000000) != ACTIVE_CORE) {
        for (;;) { __asm__ volatile("wfe"); }
    }
    for (unsigned k = 0; k < 32; k++) { OBS[k] = 0; }
    OBS[1] = ACTIVE_CORE;
    OBS[2] = MODE;
    OBS[3] = ROM_ENTRY;
    OBS[19] = MODE;
    OBS[31] = 0x7359a1ce;
    REG(0xe000ed08) = (uint32_t)vectors;
    REG(0xe000ed24) = 0xf0000;
    REG(0xe000ed88) = 3 << 14;
    if (ACTIVE_CORE == 1) {
        /* Only core0 can seed salts; it then parks without entering this test. */
        while (!REG(0x200027fc)) { __asm__ volatile("wfe"); }
    }
    /* ALLNS1 downgrades ROM's accesses to its ordinary SRAM source/stack.
     * Explicitly admit them; this is not a hidden Secure-stack bypass.
     */
    for (unsigned k = 0; k < 10; k++) { REG(0x4006001c + 4 * k) = 0xacce00ff; }
    REG(0x40023000) = 1u << 23; /* RESET_CLR releases TIMER0. */
    REG(0x40060098) = 0xacce00ff;
    REG(0x400600e0) = 0xacce00ff;
    REG(0x400600e4) = 0xacce00ff;
    REG(0x400d0000) = 0x01800000;
    REG(0x400d0034) = 0x20000; /* Two 4KiB pages, for both independent values. */
    OBS[20] = REG(0x10000000);
    uint32_t tt;
    __asm__ volatile("tt %0, %1" : "=r"(tt) : "r"(0x10000000));
    OBS[21] = tt & 0x400000;
    REG(0xe000edd8) = 3;
    REG(0xe000eddc) = 0x20005000;
    REG(0xe000ede0) = 0x20005fe1;
    REG(0xe000edd8) = 4;
    REG(0xe000eddc) = 0x10001000;
    REG(0xe000ede0) = 0x10001fe1;
    ((void *(*)(void *, const void *, unsigned))ROM_ENTRY)(
        (void *)&OBS[29], (const void *)&OBS[19], 4);
    if (OBS[29] != MODE) { fail(2); }
    REG(0xe000e100) = 1;
    __asm__ volatile("dsb; isb" ::: "memory");
    ns_enter();
}
