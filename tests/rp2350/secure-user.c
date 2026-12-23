/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Actual SU BOOTRAM canonical actions and idle XIP STAT, not alias-action,
 * narrow-access, reset-retention or silicon fault-response authority. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define OBS ((volatile uint32_t *)(0x20002000 + CORE * 256))
extern char su_load, su_store, su_svc;

__attribute__((naked)) static uint32_t s_access(uint32_t a, uint32_t v, unsigned store)
{
    __asm__ volatile("cmp r2, #0\nbne 1f\nmov r2, r0\nldr r0, =0x6d10e953\n"
                     ".global su_load\nsu_load: ldr r0, [r2]\nbx lr\n1:\n"
                     ".global su_store\nsu_store: str r1, [r0]\nmovs r0, #0\nbx lr");
}
__attribute__((naked)) static void privileged_return(void)
{
    __asm__ volatile(".global su_svc\nsu_svc: svc #0x53\nbx lr");
}
__attribute__((naked)) static void fault_entry(void)
{
    __asm__ volatile("mrs r0, msp\nmrs r1, ipsr\nmov r2, lr\nb record_fault");
}
static const uint32_t vectors[16]
    __attribute__((aligned(128), section(".xip_vectors"))) = {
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
    check(OBS[21] == 1 && control == 1 && exc_return == 0xfffffff9 &&
          (frame[7] & 0x010001ff) == 0x01000000 && !REG(0xe000ede4) &&
          !REG(0xe000ed2c));
    if (exception == 11) {
        check(!OBS[19] && frame[6] == (uint32_t)&su_svc + 2 &&
              *(uint16_t *)(frame[6] - 2) == 0xdf53 && !REG(0xe000ed28));
        OBS[2]++;
        __asm__ volatile("msr control, %0; isb" :: "r"(0) : "memory");
        return;
    }
    uint32_t pc = OBS[18] ? (uint32_t)&su_store : (uint32_t)&su_load;
    check(OBS[19] == 1 && exception == 5 && frame[6] == pc &&
          REG(0xe000ed28) == 0x8200 && REG(0xe000ed38) == OBS[16]);
    check(OBS[18] ? frame[0] == OBS[16] && frame[1] == OBS[17] &&
                       *(uint16_t *)pc == 0x6001 :
                       frame[2] == OBS[16] && frame[0] == 0x6d10e953 &&
                       *(uint16_t *)pc == 0x6810);
    OBS[3]++; OBS[19] = 0;
    frame[6] += 2; REG(0xe000ed28) = 0x8200;
    __asm__ volatile("dsb; isb" ::: "memory");
}

__attribute__((section(".xip_text")))
static uint32_t access(uint32_t addr, uint32_t value, unsigned store, unsigned denied)
{
    uint32_t control, ipsr, actual, faults = OBS[3], returns = OBS[2];
    OBS[16] = addr; OBS[17] = value; OBS[18] = store;
    OBS[19] = denied; OBS[21] = 1;
    __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
    actual = s_access(addr, value, store);
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    check(control == 1 && !ipsr && !OBS[19]);
    privileged_return();
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    check(!control && !ipsr && OBS[2] == returns + 1 && OBS[3] == faults + denied);
    OBS[21] = 0; OBS[1]++;
    OBS[addr < 0x400e0000 ? 5 : 4]++;
    if (!store && !denied && (addr & ~0x3000u) == 0x400c8008) { actual &= 6; }
    check(actual == (store ? 0 : denied ? 0x6d10e953 : value));
    check(REG(OBS[22]) == OBS[23] && REG(0x400e0800 + (1 - CORE) * 4) == OBS[24] &&
          !(REG(0x400e0808) & OBS[26]));
    check(REG(0x400e0004) == (0xa8365be2 ^ CORE) &&
          REG(0x400e03f8) == (0x6fa927d1 ^ CORE));
    return actual;
}

__attribute__((section(".xip_text"))) void main(void)
{
    const uint32_t a[2] = { 0x12560000, 0x84206109 };
    const uint32_t b[2] = { 0x00003478, 0x08128450 };
    if (CORE) { while (REG(0x20002000) != 0x444f4e45) { __asm__ volatile("nop"); } }
    for (unsigned i = 0; i < 32; i++) { OBS[i] = 0; }
    REG(0xe000ed08) = (uint32_t)vectors; REG(0xe000ed24) = 0xf0000;
    if (!CORE) { REG(0x400e0804) = a[1]; }
    OBS[22] = 0x400e0100 + (1 - CORE) * 4;
    OBS[23] = 0x71c3a95e ^ CORE; REG(OBS[22]) = OBS[23];
    OBS[24] = CORE ? 0xffffffff : a[1];
    OBS[26] = CORE ? 1 : 128;
    check(REG(CORE ? 0x400e080c : 0x400e0828) == OBS[26]);
    REG(0x400e0004) = 0xa8365be2 ^ CORE;
    REG(0x400e03f8) = 0x6fa927d1 ^ CORE;
    for (unsigned end = 0; end < 2; end++) {
        uint32_t addr = end ? 0x400e03fc : 0x400e0000;
        uint32_t value = (end ? 0x9362a71d : 0x4e95c328) ^ (CORE * 0x01030507);
        access(addr, value, 1, 0); access(addr, value, 0, 0);
    }
    uint32_t own = 0x400e0100 + CORE * 4;
    access(own, 0x8ef026db ^ CORE, 1, 0);
    access(own, 0x8ef026db ^ CORE, 0, 0);
    uint32_t latch = 0x400e0800 + CORE * 4;
    REG(latch) = a[CORE];
    access(latch, a[CORE], 0, 0);
    access(latch, b[CORE], 1, 0); access(latch, a[CORE] | b[CORE], 0, 0);
    access(latch, 0, 1, 0); access(latch, a[CORE] | b[CORE], 0, 0);
    access(latch, ~a[CORE], 1, 0); access(latch, 0xffffffff, 0, 0);
    for (unsigned n = CORE * 4; n < CORE * 4 + 4; n++) {
        uint32_t addr = 0x400e080c + n * 4, bit = 1u << n;
        uint32_t free = 0xff ^ OBS[26];
        access(0x400e0808, free, 0, 0);
        access(addr, bit, 0, 0); access(addr, 0, 0, 0);
        access(0x400e0808, free ^ bit, 0, 0);
        access(addr, 0, 1, 0); access(0x400e0808, free, 0, 0);
        access(addr, bit, 0, 0); access(addr, 0x6a5193e7, 1, 0);
        access(0x400e0808, free, 0, 0);
    }
    for (unsigned alias = 0; alias < 4; alias++) {
        uint32_t addr = 0x400c8008 + alias * 0x1000;
        const uint32_t denies[] = { 0xf8, 0xf4, 0xff & ~(16u << CORE) };
        REG(0x400600e0) = 0xacce00ff;
        access(addr, 2, 0, 0); access(addr, 0x5193a76c, 1, 1);
        for (unsigned p = 0; p < 3; p++) {
            REG(0x400600e0) = 0xacce0000 | denies[p];
            access(addr, 0, 0, 1); access(addr, 0x8e642bd1, 1, 1);
            REG(0x400600e0) = 0xacce00ff;
            access(addr, 2, 0, 0);
        }
    }
    REG(CORE ? 0x400e080c : 0x400e0828) = 0;
    OBS[6] = REG(0x400e0004); OBS[7] = REG(0x400e03f8);
    OBS[8] = REG(latch); OBS[9] = REG(0x400e0808); OBS[10] = CORE;
    __asm__ volatile("mrs %0, control" : "=r"(OBS[11]));
    __asm__ volatile("mrs %0, ipsr" : "=r"(OBS[12]));
    check(!REG(0xe000ed28) && !REG(0xe000ede4) && !REG(0xe000ed2c));
    OBS[13] = A2; OBS[14] = 0x13579bdf;
    for (unsigned i = 16; i < 32; i++) { OBS[i] = 0; }
    __asm__ volatile("dmb" ::: "memory"); OBS[0] = 0x444f4e45;
    for (;;) { __asm__ volatile("wfe"); }
}
