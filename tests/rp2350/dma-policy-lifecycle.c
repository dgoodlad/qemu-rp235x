/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Actual NS bitmap filtering and live DMA MPU policy changes; host only.
 * Release8 12.6.6.1/.3, 12.6.8.3 and E5. No reset-retirement oracle.
 */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define OBS ((volatile uint32_t *)(0x20002000 + CORE * 256))
#define CH(n) (0x50000000 + (n) * 64)
#define INTR REG(0x50000400)
#define TRIGGER REG(0x50000450)
#define ABORT REG(0x50000464)
#define TIMER(n) REG(0x50000440 + (n) * 4)
#define MPU REG(0x50000500)
#define BAR(n) REG(0x50000504 + (n) * 8)
#define LAR(n) REG(0x50000508 + (n) * 8)
#define BUSY 0x04000000u
#define ERRORS 0xe0000000u
extern uint32_t ns_access(uint32_t, uint32_t, unsigned, volatile uint32_t *);

__attribute__((naked)) static void fault_entry(void)
{
    __asm__ volatile("tst lr, #64\nite eq\nmrseq r0, msp_ns\n"
                     "mrsne r0, msp\nmrs r1, ipsr\nmov r2, lr\nb record_fault");
}
static const uint32_t vectors[16]
    __attribute__((aligned(128), section(".policy_vectors"))) = {
    [3] = (uint32_t)fault_entry, [4] = (uint32_t)fault_entry,
    [5] = (uint32_t)fault_entry, [7] = (uint32_t)fault_entry,
};

__attribute__((noreturn)) static void fail(void)
{
    OBS[0] = 0x42414421;
    for (;;) { __asm__ volatile("wfe"); }
}
#define check(condition) do { \
    if (!(condition)) { OBS[25] = __LINE__; fail(); } \
} while (0)
void record_fault(uint32_t *frame, uint32_t exception, uint32_t exc_return)
{
    OBS[26] = REG(0xe000ed38);
    OBS[27] = exception; OBS[28] = frame[6]; OBS[29] = exc_return;
    OBS[30] = REG(0xe000ed28); OBS[31] = REG(0xe000ede4);
    fail(); /* No expected CPU fault or frame repair in this fixture. */
}
static uint32_t ctrl(unsigned n, unsigned timer)
{
    return 9u | n << 13 | (59u + timer) << 17;
}
static void setup(unsigned n, uint32_t source, uint32_t dest, unsigned timer)
{
    REG(CH(n) + 16) = ctrl(n, timer) & ~1u;
    /* Table1301: write CTDREQ to discard credits accumulated while idle.
     * This clears existing state; it never injects an external DREQ. */
    REG(0x50000800 + n * 64) = 0;
    REG(CH(n)) = source; REG(CH(n) + 4) = dest; REG(CH(n) + 8) = 8;
    REG(CH(n) + 16) = ctrl(n, timer);
}
static void stopped(unsigned n, uint32_t source, uint32_t dest,
                    unsigned timer, unsigned busy)
{
    check(REG(CH(n)) == source && REG(CH(n) + 4) == dest &&
          REG(CH(n) + 8) == (busy ? 8 : 0) &&
          REG(0x50000804 + n * 64) == 8 &&
          REG(CH(n) + 12) == (ctrl(n, timer) | (busy ? BUSY : 0)) &&
          REG(0x50000480 + n * 4) == (n | 4));
}
static void abort_mask(uint32_t mask)
{
    /* Self-chained channels only; caller has already removed EN. E5's
     * matching ABORT and BUSY drain checks, never reset-lost state. */
    ABORT = mask;
    while (ABORT & mask) { __asm__ volatile("nop"); }
    for (unsigned n = 0; n < 4; n++) {
        if (mask & (1u << n)) {
            while (REG(CH(n) + 12) & BUSY) { __asm__ volatile("nop"); }
        }
    }
    __asm__ volatile("dsb" ::: "memory");
}
static void ns_bitmap(unsigned user, uint32_t address)
{
    volatile uint32_t *o = (volatile uint32_t *)(0x20002400 + CORE * 256);
    for (unsigned i = 0; i < 4; i++) { o[i] = 0xdeadbeef; }
    __asm__ volatile("msr control_ns, %0; dsb; isb" :: "r"(user) : "memory");
    check(ns_access(address, 15, 1, o) == 0);
    check(o[0] == user && o[1] == 0 &&
          o[2] == 0x20070000 - CORE * 0x1000 && o[3] == 0);
    uint32_t control, ipsr, ns_control;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr\nmrs %2, control_ns"
                     : "=r"(control), "=r"(ipsr), "=r"(ns_control));
    check(!control && !ipsr && ns_control == user);
    OBS[2]++;
}

__attribute__((section(".policy_text"))) static void bitmaps(void)
{
    for (unsigned user = 0; user < 2; user++) {
        OBS[1] = 1 + user;
        uint32_t visible = user ? 1 : 3;
        uint32_t raw = user ? 9 : 6;
        /* Establish real latched raw flags, including hidden peers, before
         * rearming. INTF would test forced IRQ state, not this raw state. */
        for (unsigned n = 0; n < 4; n++) {
            REG(0x20006000 + n * 32) = 0x3b7195e7 ^ n * 0x10203;
            setup(n, 0x20006000 + n * 32, 0x20006100 + n * 32, 4);
        }
        TRIGGER = 15;
        for (unsigned n = 0; n < 4; n++) {
            while (REG(CH(n) + 12) & BUSY) { __asm__ volatile("nop"); }
        }
        check(INTR == 15);
        INTR = 15 & ~raw; /* Complementary zero/one hidden-peer IRQ controls. */
        for (unsigned n = 0; n < 4; n++) {
            REG(0x20006000 + n * 32) = 0x3b7195e7 ^ n * 0x10203;
            REG(0x20006100 + n * 32) = 0x695da3c1 ^ n;
            for (unsigned k = 1; k < 8; k++) {
                REG(0x20006000 + n * 32 + k * 4) = 0x31e795ab ^ n ^ k;
                REG(0x20006100 + n * 32 + k * 4) = 0xc9715de3 ^ n ^ k;
            }
            setup(n, 0x20006000 + n * 32, 0x20006100 + n * 32, 0);
        }
        ns_bitmap(user, 0x50000450);
        for (unsigned n = 0; n < 4; n++) {
            stopped(n, 0x20006000 + n * 32, 0x20006100 + n * 32,
                    0, !!(visible & (1u << n)));
        }
        check(INTR == raw && !ABORT);
        TRIGGER = 15; /* Now every peer is active, still with no timer credit. */
        for (unsigned n = 0; n < 4; n++) {
            stopped(n, 0x20006000 + n * 32, 0x20006100 + n * 32, 0, 1);
            REG(CH(n) + 16) = ctrl(n, 0) & ~1u;
        }
        ns_bitmap(user, 0x50000464);
        while (ABORT & visible) { __asm__ volatile("nop"); }
        for (unsigned n = 0; n < 4; n++) {
            while ((visible & (1u << n)) && (REG(CH(n) + 12) & BUSY)) {
                __asm__ volatile("nop");
            }
            check(REG(CH(n) + 12) == ((ctrl(n, 0) & ~1u) |
                  ((visible & (1u << n)) ? 0 : BUSY)));
            check(REG(CH(n)) == 0x20006000 + n * 32 &&
                  REG(CH(n) + 4) == 0x20006100 + n * 32 &&
                  REG(0x50000804 + n * 64) == 8 &&
                  REG(0x50000480 + n * 4) == (n | 4));
            if (!(visible & (1u << n))) { check(REG(CH(n) + 8) == 8); }
            check(REG(0x20006100 + n * 32) == (0x695da3c1 ^ n) &&
                  REG(0x20006000 + n * 32) == (0x3b7195e7 ^ n * 0x10203));
            for (unsigned k = 1; k < 8; k++) {
                check(REG(0x20006000 + n * 32 + k * 4) == (0x31e795ab ^ n ^ k) &&
                      REG(0x20006100 + n * 32 + k * 4) == (0xc9715de3 ^ n ^ k));
            }
        }
        check(INTR == raw);
        abort_mask(15 & ~visible);
        for (unsigned n = 0; n < 4; n++) {
            setup(n, 0x20006000 + n * 32, 0x20006100 + n * 32, 4);
        }
        TRIGGER = 15;
        for (unsigned n = 0; n < 4; n++) {
            while (REG(CH(n) + 12) & BUSY) { __asm__ volatile("nop"); }
            check(REG(CH(n) + 12) == ctrl(n, 4) && !REG(CH(n) + 8) &&
                  REG(0x20006100 + n * 32) == (0x3b7195e7 ^ n * 0x10203));
            REG(CH(n) + 16) = ctrl(n, 4) & ~1u;
        }
        check(INTR == 15); INTR = 15;
        OBS[3]++;
    }
}

__attribute__((section(".policy_text"))) static void live_policy(void)
{
    /* Three independently distinguishable owners of policy: changed winner,
     * disabled winner revealing overlap, and unmatched default. Both tighten
     * after progress and relax before the first credit while BUSY stays set. */
    for (unsigned mode = 0; mode < 3; mode++) {
        for (unsigned relax = 0; relax < 2; relax++) {
            for (unsigned write = 0; write < 2; write++) {
                OBS[1] = 10 + mode * 4 + relax * 2 + write;
                uint32_t target = 0x20008000, helper = 0x20008100;
                uint32_t source = write ? helper : target;
                uint32_t dest = write ? target : helper;
                uint32_t peer_dest = write ? target : 0x20008160;
                uint32_t old = 0x49c3b17d, input = 0xa5e92173 ^ OBS[1];
                TIMER(0) = 0; TIMER(1) = 0;
                for (unsigned i = 0; i < 8; i++) { BAR(i) = 0; LAR(i) = 0; }
                MPU = 0;
                /* All helper/peer memory is explicitly NSU, not the target. */
                BAR(2) = helper; LAR(2) = 0x200081e1;
                if (mode < 2) {
                    BAR(0) = target; BAR(1) = target;
                    LAR(1) = target | (relax ? 1 : 7);
                    LAR(0) = target | (relax ? 7 : 1);
                } else { MPU = relax ? 6 : 0; }
                for (unsigned k = 0; k < 128; k++) {
                    REG(target + k * 4) = 0x6d9317ab ^ k * 0x10203;
                }
                REG(source) = input; REG(dest) = old;
                REG(0x20008120) = 0x7359a1ce;
                REG(0x20008140) = 0x1937b5ad;
                REG(0x20008160) = 0x59317acb;
                REG(0x20008180) = 0x217d6b39;
                setup(0, source, dest, 0);
                setup(1, 0x20008120, 0x20008140, 1);
                setup(3, source, peer_dest, 1);
                TRIGGER = 11;
                if (!relax) {
                    TIMER(0) = 0x00010fff;
                    while (REG(CH(0) + 8) == 8) { __asm__ volatile("nop"); }
                    TIMER(0) = 0;
                    check(REG(CH(0) + 8) > 0 && REG(CH(0) + 8) < 8 &&
                          REG(CH(0) + 12) == (ctrl(0, 0) | BUSY) && REG(dest) == input);
                    OBS[4]++; /* Independently observed pre-change progress. */
                } else { check(REG(CH(0) + 8) == 8); }
                check(REG(CH(0) + 12) == (ctrl(0, 0) | BUSY) &&
                      !REG(0x50000800) && !INTR);
                stopped(1, 0x20008120, 0x20008140, 1, 1);
                stopped(3, source, peer_dest, 1, 1);
                /* A new data marker distinguishes pre- from post-change beats. */
                REG(source) = input ^ 0x00ff55aa;
                uint32_t before = REG(dest);
                if (mode == 0) { LAR(0) = target | (relax ? 1 : 7); }
                if (mode == 1) { LAR(0) = 0; }
                if (mode == 2) { MPU = relax ? 0 : 6; }
                __asm__ volatile("dsb" ::: "memory");
                TIMER(0) = 0x00010001;
                while (REG(CH(0) + 12) & BUSY) { __asm__ volatile("nop"); }
                TIMER(0) = 0;
                uint32_t error = relax ? 0 : write ? 0xa0000000u : 0xc0000000u;
                check(REG(CH(0) + 12) == (ctrl(0, 0) | error) && INTR == 1 &&
                      REG(dest) == (relax ? (input ^ 0x00ff55aa) : before));
                if (relax) { check(!REG(CH(0) + 8)); OBS[6]++; }
                else { OBS[write ? 8 : 7]++; }
                /* Neither an errored channel nor live global policy may
                 * disturb the held NSP exemption peer or held SP peer. */
                stopped(1, 0x20008120, 0x20008140, 1, 1);
                stopped(3, source, peer_dest, 1, 1);
                check(REG(0x20008140) == 0x1937b5ad &&
                      REG(0x20008160) == 0x59317acb && REG(0x20008180) == 0x217d6b39 &&
                      BAR(2) == helper && LAR(2) == 0x200081e1);
                TIMER(1) = 0x00010001;
                while ((REG(CH(1) + 12) | REG(CH(3) + 12)) & BUSY) {
                    __asm__ volatile("nop");
                }
                TIMER(1) = 0;
                check(REG(CH(1) + 12) == ctrl(1, 1) && !REG(CH(1) + 8) &&
                      REG(CH(3) + 12) == ctrl(3, 1) && !REG(CH(3) + 8) && INTR == 11 &&
                      REG(0x20008140) == 0x7359a1ce &&
                      REG(peer_dest) == (input ^ 0x00ff55aa));
                OBS[9] += 2;
                /* Repair alone and trigger cannot clear the subject's error. */
                LAR(0) = 0; LAR(1) = 0; MPU = 0;
                INTR = 11;
                if (!relax) {
                    TRIGGER = 1;
                    check(REG(CH(0) + 12) == (ctrl(0, 0) | error) && !INTR);
                    REG(CH(0) + 16) = (ctrl(0, 0) & ~1u) | error;
                }
                REG(dest) = old;
                setup(0, source, dest, 4);
                TRIGGER = 1;
                while (REG(CH(0) + 12) & BUSY) { __asm__ volatile("nop"); }
                check(REG(CH(0) + 12) == ctrl(0, 4) && !REG(CH(0) + 8) &&
                      REG(dest) == (input ^ 0x00ff55aa) && INTR == 1);
                for (unsigned k = 0; k < 128; k++) {
                    if (k != 0 && k != 64 && k != 72 && k != 80 && k != 88 && k != 96) {
                        check(REG(target + k * 4) == (0x6d9317ab ^ k * 0x10203));
                    }
                }
                INTR = 1;
                REG(CH(0) + 16) = ctrl(0, 4) & ~1u;
                REG(CH(1) + 16) = ctrl(1, 1) & ~1u;
                REG(CH(3) + 16) = ctrl(3, 1) & ~1u;
                OBS[5]++;
            }
        }
    }
}

__attribute__((section(".policy_text"))) void main(void)
{
    if (CORE) { while (REG(0x20002000) != 0x444f4e45) { __asm__ volatile("nop"); } }
    for (unsigned i = 0; i < 32; i++) { OBS[i] = 0; }
    REG(0xe000ed08) = (uint32_t)vectors;
    REG(0xe000ed24) = 0xf0000;
    /* Shared startup owns the NS code/mailbox/stack SAU regions. Peripheral
     * accesses use the existing IDAU contract; Secure setup stays Secure. */
    REG(0x40060044) = 0xacce00ff;
    REG(0x40060018) = 0xacce00ff;
    REG(0x40023000) = 4;
    while (!(REG(0x40020008) & 4)) { __asm__ volatile("nop"); }
    if (!CORE) {
        for (unsigned n = 0; n < 4; n++) { REG(0x50000480 + n * 4) = n; }
        REG(0x500004d0) = 0x3c3; /* Timer0/1 NSU, sniffer/2/3 SP. */
    }
    check(!MPU && !INTR && !ABORT);
    bitmaps();
    live_policy();
    for (unsigned i = 0; i < 8; i++) { BAR(i) = 0; LAR(i) = 0; }
    check(!MPU && !INTR && !ABORT && !TIMER(0) && !TIMER(1));
    for (unsigned n = 0; n < 16; n++) { check(!(REG(CH(n) + 12) & (BUSY | ERRORS | 1))); }
    check(!REG(0xe000ed28) && !REG(0xe000ede4) && !REG(0xe000ed2c) &&
          !REG(0xe002ed28) && !REG(0xe002ed2c));
    OBS[10] = CORE;
    __asm__ volatile("dmb" ::: "memory"); OBS[0] = 0x444f4e45;
    for (;;) { __asm__ volatile("wfe"); }
}
