/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 2.1.3/12.6: native storage, not filtered-read RMW. Host only.
 * Aliases of write-to-clear and trigger registers are not covered. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define OBS ((volatile uint32_t *)(0x20002000 + CORE * 256))
extern uint32_t ns_access(uint32_t, uint32_t, unsigned, volatile uint32_t *);
extern char ns_load_instruction, ns_store_instruction, s_load, s_store, s_svc;

__attribute__((naked)) static uint32_t s_access(uint32_t a, uint32_t v, unsigned store)
{
    __asm__ volatile("cmp r2, #0\nbne 1f\nmov r2, r0\nldr r0, =0x6d10e953\n"
                     ".global s_load\ns_load: ldr r0, [r2]\nbx lr\n1:\n"
                     ".global s_store\ns_store: str r1, [r0]\nmovs r0, #0\nbx lr");
}
__attribute__((naked)) static void privileged_return(void)
{
    __asm__ volatile(".global s_svc\ns_svc: svc #0x53\nbx lr");
}
__attribute__((naked)) static void fault_entry(void)
{
    __asm__ volatile("tst lr, #64\nite eq\nmrseq r0, msp_ns\n"
                     "mrsne r0, msp\nmrs r1, ipsr\nmov r2, lr\nb record_fault");
}
static const uint32_t vectors[16]
    __attribute__((aligned(128), section(".policy_vectors"))) = {
    [3] = (uint32_t)fault_entry, [4] = (uint32_t)fault_entry,
    [5] = (uint32_t)fault_entry, [7] = (uint32_t)fault_entry,
    [11] = (uint32_t)fault_entry,
};
__attribute__((noreturn)) static void fail(void)
{
    OBS[0] = 0x42414421;
    for (;;) { __asm__ volatile("wfe"); }
}
#define check(c) do { if (!(c)) { OBS[25] = __LINE__; fail(); } } while (0)

void record_fault(uint32_t *frame, uint32_t exception, uint32_t exc_return)
{
    uint32_t control;
    __asm__ volatile("mrs %0, control" : "=r"(control));
    if (exception == 11) {
        check(OBS[20] == 1 && OBS[18] == 1 && !OBS[21] && control == 1 &&
              frame[6] == (uint32_t)&s_svc + 2 && exc_return == 0xfffffff9 &&
              !REG(0xe000ed28) && !REG(0xe000ede4) && !REG(0xe000ed2c));
        OBS[11]++;
        __asm__ volatile("msr control, %0; isb" :: "r"(0) : "memory");
        return;
    }
    OBS[26] = REG(0xe000ed38); OBS[27] = exception; OBS[28] = frame[6];
    OBS[29] = exc_return; OBS[30] = REG(0xe000ed28); OBS[31] = REG(0xe000ede4);
    uint32_t pc = OBS[20] ? (OBS[19] ? (uint32_t)&s_store : (uint32_t)&s_load) :
                          (OBS[19] ? (uint32_t)&ns_store_instruction : (uint32_t)&ns_load_instruction);
    check(OBS[21] == 1 && exception == 5 && frame[6] == pc &&
          exc_return == (OBS[20] ? 0xfffffff9 : 0xffffffb9) &&
          control == (OBS[20] ? OBS[18] : 0) && OBS[30] == 0x8200 &&
          !OBS[31] && OBS[26] == OBS[16] && !REG(0xe000ed2c) &&
          !REG(0xe002ed28) && !REG(0xe002ed2c) &&
          (frame[7] & 0x010001ff) == 0x01000000);
    check(OBS[19] ? frame[0] == OBS[16] && frame[1] == OBS[17] &&
                       *(uint16_t *)pc == 0x6001 :
                       frame[2] == OBS[16] && frame[0] == 0x6d10e953 &&
                       *(uint16_t *)pc == 0x6810);
    OBS[OBS[20] ? OBS[18] ? 6 : 7 : 3]++;
    OBS[21] = 0;
    frame[6] += 2; REG(0xe000ed28) = 0x8200;
    __asm__ volatile("dsb; isb" ::: "memory");
}

__attribute__((section(".policy_text")))
static uint32_t access(unsigned secure, unsigned user, uint32_t addr,
                       uint32_t value, unsigned store, unsigned denied)
{
    volatile uint32_t *o = (volatile uint32_t *)(0x20002400 + CORE * 256);
    unsigned counter = secure ? user ? 6 : 7 : 3;
    uint32_t faults = OBS[counter], actual, control, ipsr;
    OBS[1]++; OBS[16] = addr; OBS[17] = value; OBS[18] = user;
    OBS[19] = store; OBS[20] = secure; OBS[21] = denied;
    if (secure) {
        __asm__ volatile("msr control, %0; isb" :: "r"(user) : "memory");
        actual = s_access(addr, value, store);
        __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
        check(control == user && !ipsr);
        if (user) { privileged_return(); OBS[5]++; }
    } else {
        __asm__ volatile("msr control_ns, %0; isb" :: "r"(user) : "memory");
        actual = ns_access(addr, value, store, o);
        check(o[0] == user && !o[1] && o[2] == 0x20070000 - CORE * 0x1000 &&
              o[3] == actual);
        __asm__ volatile("mrs %0, control_ns" : "=r"(control));
        check(control == user); OBS[2]++;
    }
    check(!OBS[21] && OBS[counter] == faults + denied &&
          actual == (store ? 0 : denied ? 0x6d10e953 : value));
    return actual;
}

__attribute__((section(".policy_text"))) void main(void)
{
    if (CORE) { while (REG(0x20002000) != 0x444f4e45) { __asm__ volatile("nop"); } }
    for (unsigned i = 0; i < 32; i++) { OBS[i] = 0; }
    REG(0xe000ed08) = (uint32_t)vectors; REG(0xe000ed24) = 0xf0000;
    REG(0x40060018) = 0xacce00ff; REG(0x40060044) = 0xacce00ff;
    REG(0x40023000) = 4;
    while (!(REG(0x40020008) & 4)) { __asm__ volatile("nop"); }
    if (!CORE) {
        for (unsigned n = 0; n < 3; n++) { REG(0x50000480 + n * 4) = n; }
    }
    REG(0x50000494) = 0; /* Second visible NSU force bit, distinct from NSP ch1. */
    for (unsigned alias = 1; alias < 4; alias++) {
        uint32_t base = 0x20006020;
        const uint32_t input[3] = {4, 0x80, 0x20};
        const uint32_t expected[3] = {0x20006024, 0x200060a4, 0x20006084};
        for (unsigned level = 0; level < 3; level++) {
            uint32_t addr = 0x50000000 + level * 64;
            if (alias == 1) { REG(addr) = base; }
            access(level == 2, level != 1, addr + alias * 0x1000,
                   input[alias - 1], 1, 0);
            access(level == 2, level != 1, addr + alias * 0x1000,
                   expected[alias - 1], 0, 0);
            check(REG(addr) == expected[alias - 1]);
        }
        /* Failed writes must not auto-LOCK a previously untouched SP channel. */
        access(0, 1, 0x50000100 + alias * 0x1000, 0x100, 1, 1);
        access(0, 0, 0x50000100 + alias * 0x1000, 0x100, 1, 1);
        access(1, 1, 0x50000100 + alias * 0x1000, 0x100, 1, 1);
        check(REG(0x50000100) == 0 && REG(0x50000490) == 3);
        /* Lower-origin INTF updates must retain a read-hidden SP flag. */
        REG(0x500004c0) = 3;
        if (alias == 1) { REG(0x50000408) = 0x8000; }
        REG(0x500004c0) = 0;
        uint32_t force = alias == 2 ? 0x20 : 1;
        uint32_t visible = alias == 1 ? 1 : alias == 2 ? 0x21 : 0x20;
        access(0, 1, 0x50000408 + alias * 0x1000, force, 1, 0);
        access(0, 1, 0x50000408 + alias * 0x1000, visible, 0, 0);
        REG(0x500004c0) = 3;
        check(REG(0x50000408) == (0x8000 | visible));
        access(0, 1, 0x50000414 + alias * 0x1000, 1, 1, 1);
        access(0, 0, 0x50000414 + alias * 0x1000, 1, 1, 1);
        access(1, 1, 0x50000414 + alias * 0x1000, 1, 1, 1);
        check(REG(0x50000414) == 0);
        /* NSHIDE_ALL filters reads, never the backing bits used by updates. */
        REG(0x50000500) = 8;
        if (alias == 1) { REG(0x50000504) = 0x20006000; REG(0x50000508) = 0x20006001; }
        access(0, 1, 0x50000508 + alias * 0x1000, 2, 1, 1);
        access(0, 0, 0x50000508 + alias * 0x1000, 2, 1, 0);
        uint32_t flags = alias < 3 ? 3 : 1;
        access(0, 0, 0x50000508 + alias * 0x1000, flags, 0, 0);
        check(REG(0x50000504) == 0x20006000 && REG(0x50000508) == (0x20006000 | flags));
    }
    REG(0x50000408) = 0;
    REG(0x50000500) = 0; REG(0x50000508) = 0x20006007;
    REG(0x20006000) = 0x83d149a7; REG(0x20006100) = 0x5a9173cd;
    REG(0x50000000) = 0x20006000; REG(0x50000004) = 0x20006100;
    REG(0x50000008) = 1; REG(0x5000000c) = 0x007e0009;
    while (REG(0x5000000c) & 0x04000000) { __asm__ volatile("nop"); }
    check(REG(0x5000000c) == 0xc07e0009 && REG(0x50000400) == 1);
    for (unsigned alias = 1; alias < 4; alias++) {
        REG(0x50002010) = 1u << 23; /* Ordinary CTRL storage preserves WC flag. */
        OBS[4]++;
        access(1, 0, 0x50000010 + alias * 0x1000, 1u << 30, 1, 1);
        access(1, 0, 0x50000400 + alias * 0x1000, 1, 1, 1);
        check(REG(0x5000000c) == 0xc0fe0009 && REG(0x50000400) == 1 &&
              REG(0x20006100) == 0x5a9173cd);
        REG(0x50000050) = 0x00762008; /* Channel1 timer0, disabled. */
        REG(0x50000040) = 0x20006000; REG(0x50000044) = 0x20006100;
        REG(0x50000048) = 2; REG(0x50000050) = 0x00762009;
        access(1, 0, 0x5000005c + alias * 0x1000, 1, 1, 1);
        check(REG(0x50000844) == 2 && !(REG(0x5000004c) & 0x04000000));
        REG(0x5000005c) = 1; /* Canonical trigger still works. */
        check(REG(0x5000004c) == 0x04762009 && REG(0x50000048) == 1);
        REG(0x50000050) = 0x00762008;
        access(1, 0, 0x50000464 + alias * 0x1000, 2, 1, 1);
        check(REG(0x5000004c) == 0x04762008 && REG(0x50000048) == 1);
        REG(0x50000464) = 2;
        while ((REG(0x50000464) & 2) || (REG(0x5000004c) & 0x04000000)) {
            __asm__ volatile("nop");
        }
    }
    /* Distinct live remaining versus reload state: no readback-based RMW. */
    REG(0x50000048) = 5;
    /* EN was cleared for abort; re-enable via non-triggering storage alias. */
    REG(0x50002050) = 1; REG(0x50000450) = 2;
    check(REG(0x50000048) == 5);
    REG(0x50002048) = 2; REG(0x50001064) = 4; REG(0x50003078) = 1;
    check(REG(0x50000048) == 5 && REG(0x50000844) == 2);
    OBS[8] = REG(0x50000844);
    REG(0x50003050) = 1; REG(0x50000464) = 2;
    while ((REG(0x50000464) & 2) || (REG(0x5000004c) & 0x04000000)) {
        __asm__ volatile("nop");
    }
    REG(0x50000508) = 0; REG(0x50000504) = 0;
    REG(0x50000010) = 0x00fe0008 | 0x40000000; REG(0x50000400) = 1;
    REG(0x50000008) = 1; REG(0x5000000c) = 0x007e0009;
    while (REG(0x5000000c) & 0x04000000) { __asm__ volatile("nop"); }
    OBS[9] = REG(0x20006100);
    check(OBS[9] == 0x83d149a7 && REG(0x50000400) == 1 && !REG(0x50000008));
    REG(0x50000010) = 0x007e0008; REG(0x50000400) = 1;
    for (unsigned n = 0; n < 16; n++) {
        check(!(REG(0x5000000c + n * 64) & 0xe4000001));
    }
    check(!REG(0xe000ed28) && !REG(0xe000ede4) && !REG(0xe000ed2c));
    for (unsigned n = 16; n <= 24; n++) { OBS[n] = 0; }
    OBS[10] = CORE;
    __asm__ volatile("dmb" ::: "memory"); OBS[0] = 0x444f4e45;
    for (;;) { __asm__ volatile("wfe"); }
}
