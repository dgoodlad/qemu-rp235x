/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define OBS ((volatile uint32_t *)0x20002000)
#define ENTRY (MODE == 6 ? 0x20040000u : 0x20080ff0u)
#define NEXT (MODE == 6 ? 0x20040004u : 0x20081000u)
#define CODE(n) ((MODE == 6 ? 0xe7ff2000u : 0xe0052000u) | (n))
#define POLICY (MODE == 2 ? 0x4006003cu : MODE == 6 ? 0x40060030u : 0x40060040u)

extern uint32_t ns_cached_call(void);

/* Cross-page code exercises backing identity and fetch permission at SRAM9.
 * MODE2 separately exercises direct same-page TB chaining across a policy
 * MMIO write; upstream does not directly chain branches across pages.
 */
static uint32_t call(void)
{
    return ((uint32_t (*)(void))(ENTRY | 1))();
}

void record_fault(uint32_t *frame, uint32_t exception, uint32_t exc_return)
{
    OBS[8] = exception;
    OBS[9] = REG(0xe000ed28);
    OBS[10] = REG(0xe000ed2c);
    OBS[11] = REG(0xe000ede4);
    OBS[12] = frame[6];
    OBS[14] = REG(POLICY);
#if MODE >= 7
    OBS[15] = frame[2];
#endif
    OBS[17] = exc_return;
    OBS[0] = 0x4641554c;
    for (;;) {
        __asm__ volatile("wfe");
    }
}

void main(void)
{
    if (REG(0xd0000000)) {
        for (;;) {
            __asm__ volatile("wfe");
        }
    }
    for (unsigned i = 0; i < 18; i++) {
        OBS[i] = 0;
    }
    REG(0xe000ed24) = 0xf0000;
    REG(ENTRY) = CODE(17); /* MOVS R0,17; B.N NEXT. */
    REG(NEXT) = 0x4770;     /* BX LR. */
    OBS[1] = call();
    OBS[2] = call();
    REG(ENTRY) = CODE(34);
    OBS[3] = call();

    /* A real permanent-request DMA channel writes the same backing code. */
    REG(0x40023000) = 4;
    REG(0x20004000) = CODE(51);
    REG(0x50000000) = 0x20004000;
    REG(0x50000004) = ENTRY;
    REG(0x50000008) = 1;
    REG(0x5000000c) = 0x007e0059;
    while (REG(0x5000000c) & (1u << 26)) {
        __asm__ volatile("nop");
    }
    OBS[4] = call();
    OBS[5] = REG(0x50000008);
    OBS[6] = REG(0x5000000c);
    REG(0x50000010) = 0x007e0058;
    REG(0x50000400) = 1;
    OBS[0] = 0x57414954;
    /* Host stops both CPUs, rewrites ENTRY through the debugger port, then
     * publishes this word before continuing. It never edits code via a raw
     * backing pointer or repairs an exception/context.
     */
    while (!OBS[15]) {
        __asm__ volatile("nop");
    }
    OBS[7] = call();
    OBS[13] = REG(ENTRY);
#if MODE == 4 || MODE == 5
    /* Real NS code, target and exception-stack at independently bounded SAU
     * regions. Warm NSP first; then either revoke NS or change to NS user
     * without a policy write, retaining the privileged translation as a trap.
     */
    static const uint32_t bounds[6] = {
        0x20000c00, 0x20000fe1, 0x20060000, 0x20071fe1,
        0x20080000, 0x20081fe1,
    };
    for (unsigned i = 0; i < 3; i++) {
        REG(0xe000edd8) = i;
        REG(0xe000eddc) = bounds[2 * i];
        REG(0xe000ede0) = bounds[2 * i + 1];
    }
    REG(0xe000edd0) = 1;
    REG(0xe002ed08) = 0x20000c00;
    __asm__ volatile("msr msp_ns, %0; dsb; isb" :: "r"(0x20070000) : "memory");
#if MODE == 5
    REG(POLICY) = 0xacce00fe; /* NSP allowed; NSU denied. */
#endif
    OBS[16] = ns_cached_call();
#if MODE == 4
    REG(POLICY) = 0xacce00fd; /* Secure allowed; NS denied. */
#else
    __asm__ volatile("msr control_ns, %0; isb" :: "r"(1) : "memory");
#endif
    (void)ns_cached_call();
#elif MODE == 3
    REG(POLICY) = 0xacce00fb; /* SP allowed; SU denied. */
    __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
    (void)call();
#elif MODE == 6
    REG(POLICY) = 0xacce00ef; /* Only SRAM5 denied, not adjacent SRAM4. */
    (void)call();
#elif MODE >= 7
    /* The IDAU boundary at 0x4300 divides this ROM page's fetch attribution
     * only once the SAU makes the page Non-secure. Two calls warm the store,
     * its same-page branch and the block at 0x4300 while both sides are
     * Secure; the third makes the page Non-secure from that warmed store,
     * through each register that can: SAU_CTRL, SAU_RLAR or SAU_RBAR.
     */
    uint32_t (*cross)(uint32_t, uint32_t, uint32_t) = (void *)0x42fb;
    static const struct {
        uint32_t rbar, rlar, ctrl, reg, warm, revoke;
    } sau[] = {
        { 0x4000, 0x43e1, 0, 0xe000edd0, 0, 1 },           /* Enable the SAU. */
        { 0x4000, 0, 1, 0xe000ede0, 0, 0x43e1 },           /* Enable the region. */
        { 0x8000, 0x83e1, 1, 0xe000eddc, 0x8000, 0x4000 }, /* Extend it down. */
    }, *v = &sau[MODE - 7];

    REG(0xe000edd8) = 0;
    REG(0xe000eddc) = v->rbar;
    REG(0xe000ede0) = v->rlar;
    REG(0xe000edd0) = v->ctrl;
    OBS[13] = cross(v->warm, v->reg, 0);
    OBS[16] = cross(v->warm, v->reg, 0);
    (void)cross(v->revoke, v->reg, 2); /* Stacked R2 == 3: no ADDS R2,16. */
#elif MODE == 2
    /* STR R0,[R1]; B.N +10; BX LR. Warm unchanged grants so the MMIO-ending
     * TB can link to its same-page continuation. The third invocation revokes
     * its own page: the very next fetch must fault, not follow that old link.
     */
    REG(0x20080040) = 0xe0056008;
    REG(0x20080050) = 0x4770;
    void (*mutate)(uint32_t, uint32_t) = (void *)0x20080041;

    mutate(0xacce00ff, 0x4006003c);
    mutate(0xacce00ff, 0x4006003c);
    mutate(0xacce00ef, 0x4006003c);
#else
    REG(POLICY) = 0xacce00ef; /* Revoke core0 SRAM9, keep SRAM8 allowed. */
#endif
#if MODE == 1
    REG(0x40060008) = 0xacce0001;
    OBS[8] = call();
    OBS[14] = REG(0x40060040);
    OBS[0] = 0x444f4e45;
    for (;;) {
        __asm__ volatile("wfe");
    }
#else
#if MODE == 0
    (void)call();
#endif
    OBS[0] = 0x42414421; /* Reaching this is the stale chained-fetch failure. */
    for (;;) {
        __asm__ volatile("wfe");
    }
#endif
}
