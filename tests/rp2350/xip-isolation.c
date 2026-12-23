/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Table450 read-only cache controls and E3 selected A2/QFN60 pad masks.
 * Reuses the unchanged real NSP/NSU transition and fault instruction fixture.
 */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define BYTE(a) (*(volatile uint8_t *)(a))
#define CORE REG(0xd0000000)
#define OBS ((volatile uint32_t *)(0x20002000 + CORE * 0x100))
#define CTRL REG(0x400c8000)
#define MAP REG(0x400d0034)
extern uint32_t ns_access(uint32_t, uint32_t, unsigned, volatile uint32_t *);
extern char ns_load_instruction, ns_store_instruction;
extern char secure_load_instruction, secure_store_instruction;
extern char ns_store_byte_instruction;

__attribute__((naked, used, section(".ns_text"))) static void ns_byte_entry(void)
{
    __asm__ volatile("mrs r12, control\nstr r12, [r3]\n"
                     "mrs r12, ipsr\nstr r12, [r3, #4]\n"
                     "mov r12, sp\nstr r12, [r3, #8]\n"
                     ".global ns_store_byte_instruction\nns_store_byte_instruction:\n"
                     "strb r1, [r0]\nmovs r0, #0\nstr r0, [r3, #12]\nbx lr");
}

__attribute__((naked, section(".xip_text")))
static uint32_t ns_byte_access(uint32_t addr, uint32_t value, unsigned store,
                               volatile uint32_t *out)
{
    __asm__ volatile("push {r4, lr}\nldr r4, =ns_byte_entry\nbic r4, r4, #1\n"
                     "blxns r4\npop {r4, pc}");
}

__attribute__((naked)) static uint32_t secure_access(uint32_t addr,
                                                    uint32_t value,
                                                    unsigned store)
{
    __asm__ volatile("cmp r2, #0\nbne 1f\nmov r2, r0\n"
                     "ldr r0, =0x6d10e953\n"
                     ".global secure_load_instruction\nsecure_load_instruction:\n"
                     "ldr r0, [r2]\nbx lr\n1:\n"
                     ".global secure_store_instruction\nsecure_store_instruction:\n"
                     "str r1, [r0]\nmovs r0, #0\nbx lr");
}

__attribute__((naked)) static void fault_entry(void)
{
    __asm__ volatile("tst lr, #64\nite eq\nmrseq r0, msp_ns\n"
                     "mrsne r0, msp\nmrs r1, ipsr\nmov r2, lr\nb record_fault");
}
static const uint32_t vectors[16]
    __attribute__((aligned(128), section(".xip_vectors"))) = {
    [3] = (uint32_t)fault_entry, [4] = (uint32_t)fault_entry,
    [5] = (uint32_t)fault_entry, [7] = (uint32_t)fault_entry,
};

__attribute__((noreturn)) static void fail(void)
{
    OBS[0] = 0x42414421;
    for (;;) { __asm__ volatile("wfe"); }
}
static void check(unsigned condition)
{
    if (!condition) { fail(); }
    OBS[10]++;
}
void record_fault(uint32_t *frame, uint32_t exception, uint32_t exc_return)
{
    if (OBS[26]) {
        OBS[28] = REG(0xe000ed28);
        OBS[29] = REG(0xe000ed38);
        OBS[30] = frame[6];
        uint32_t pc = OBS[26] == 2 ? (uint32_t)&secure_store_instruction :
                                    (uint32_t)&secure_load_instruction;
        if (exception != 5 || exc_return != 0xfffffff9 ||
            OBS[28] != 0x8200 || OBS[29] != OBS[27] || frame[6] != pc ||
            REG(0xe000ed2c) || REG(0xe000ede4)) { fail(); }
        OBS[25]++;
        OBS[26] = 0;
        frame[6] += 2;
        REG(0xe000ed28) = 0x8200;
        __asm__ volatile("dsb; isb" ::: "memory");
        return;
    }
    if (exc_return & 64) {
        OBS[16] = frame[6];
        OBS[17] = exception;
        OBS[18] = REG(0xe000ed28);
        OBS[19] = REG(0xe000ed2c);
        OBS[20] = REG(0xe000ede4);
        OBS[21] = exc_return;
        if (OBS[15] != 1 || exception != 5 || frame[6] != 0x10000008 ||
            OBS[18] != 0x100 || OBS[19] || OBS[20]) { fail(); }
        REG(0x40060018) = 0xacce00ff; /* Let the peer run its own sequence. */
        OBS[0] = 0x444f4e45;
        for (;;) { __asm__ volatile("wfe"); }
    }
    uint32_t pc = OBS[5] == 2 ? (uint32_t)&ns_store_byte_instruction :
                  OBS[5] ? (uint32_t)&ns_store_instruction :
                           (uint32_t)&ns_load_instruction;
    OBS[6] = REG(0xe000ed28);
    OBS[7] = frame[6];
    OBS[8] = REG(0xe000ed38);
    if (OBS[3] != 1 || exception != 5 || exc_return != 0xffffffb9 ||
        OBS[6] != 0x8200 || OBS[8] != OBS[4] || frame[6] != pc ||
        REG(0xe000ed2c) || REG(0xe000ede4) ||
        (uint32_t)frame != 0x20070000 - CORE * 0x1000 - 32) { fail(); }
    OBS[2]++;
    OBS[3] = 0;
    frame[6] += 2;
    REG(0xe000ed28) = 0x8200;
    __asm__ volatile("dsb; isb" ::: "memory");
}
static void access(uint32_t addr, uint32_t value, unsigned store,
                   unsigned denied, unsigned user)
{
    volatile uint32_t *o = (volatile uint32_t *)(0x20002400 + CORE * 0x100);
    unsigned faults = OBS[2];
    OBS[1]++;
    OBS[3] = denied;
    OBS[4] = addr;
    OBS[5] = store;
    OBS[9] = user;
    __asm__ volatile("msr control_ns, %0; dsb; isb" :: "r"(user) : "memory");
    uint32_t actual = store == 2 ? ns_byte_access(addr, value, store, o) :
                                  ns_access(addr, value, store, o);
    check(OBS[3] == 0 && OBS[2] == faults + denied);
    if (!store && !denied && addr >= 0x400c8000 && addr < 0x400cc000 &&
        (addr & 0xfff) == 8) {
        actual &= 6; /* Table451 defines only FULL/EMPTY, not reserved bit0. */
    }
    check(actual == (store ? 0 : denied ? 0x6d10e953 : value));
    check(o[0] == user && o[1] == 0 && o[2] == 0x20070000 - CORE * 0x1000);
}
static void flash_ns(unsigned enabled)
{
    REG(0xe000edd8) = 3;
    REG(0xe000eddc) = 0x10000000;
    REG(0xe000ede0) = enabled ? 0x1fffffe1 : 0;
    __asm__ volatile("dsb; isb" ::: "memory");
}
__attribute__((section(".xip_text")))
static void secure_probe(uint32_t addr, uint32_t value, unsigned store,
                         unsigned denied)
{
    unsigned faults = OBS[25];
    OBS[26] = denied ? store + 1 : 0;
    OBS[27] = addr;
    uint32_t actual = secure_access(addr, value, store);
    check(!OBS[26] && OBS[25] == faults + denied);
    check(actual == (store ? 0 : denied ? 0x6d10e953 : value));
}
__attribute__((noinline, section(".xip_text"))) static void pinned_sram(void)
{
    BYTE(0x1bffc007) = 0;
    REG(0x13ffc000) = 0xa51c7e93;
    check(REG(0x13ffc000) == 0xa51c7e93);
    flash_ns(1);
    access(0x1bffc007, 0, 2, 1, 0);
    REG(0x400ca000) = 0x100;
    access(0x1bffc007, 0, 2, 0, 0);
    access(0x13ffc000, 0xb62d8fa4, 1, 0, 0);
    access(0x13ffc000, 0xb62d8fa4, 0, 0, 1);
    flash_ns(0);
    check(REG(0x13ffc000) == 0xa51c7e93);
    flash_ns(1);
    access(0x1bffc003, 0, 2, 0, 0);
    access(0x13ffc000, 0xb62d8fa4, 0, 0, 0);
    REG(0x40060018) = 0xacce00fd;
    access(0x13ffc000, 0, 0, 1, 0);
    access(0x13ffc000, 0xdeadbeef, 1, 1, 1);
    REG(0x40060018) = 0xacce00ff;
    access(0x13ffc000, 0xb62d8fa4, 0, 0, 0);
    REG(0x400cb000) = 0x100;
    access(0x1bffc002, 0, 2, 1, 1);
    access(0x13ffc000, 0xb62d8fa4, 0, 0, 0);
    REG(0x400cb000) = 2;
    access(0x13ffc000, 0, 0, 1, 0);
    REG(0x400ca000) = 2;
    access(0x13ffc000, 0xb62d8fa4, 0, 0, 1);
    REG(0x400ca000) = 0x100;
    access(0x1bffc002, 0, 2, 0, 0);
    access(0x13ffc000, 0, 0, 1, 0);
    flash_ns(0);
    check(REG(0x13ffc000) == 0xa51c7e93);
    REG(0x400cb000) = 0x100;
    OBS[31] = 1;
}
__attribute__((noinline, section(".xip_text"))) static void idle_stat(void)
{
    for (unsigned alias = 0; alias < 4; alias++) {
        uint32_t stat = 0x400c8008 + alias * 4096;

        check((REG(stat) & 6) == 2);
        access(stat, 2, 0, 0, 0);
        access(stat, 2, 0, 0, 1);
        access(stat, 0xffffffff, 1, 1, 0); /* RO in every aperture. */
        access(stat, 0xffffffff, 1, 1, 1);
        REG(0x400600e0) = 0xacce00fc;
        access(stat, 0, 0, 1, 0);
        access(stat, 0, 0, 1, 1);
        REG(0x400600e0) = 0xacce00ff;
        access(stat, 2, 0, 0, 1);
        OBS[14]++;
    }
}
void main(void)
{
    if (CORE) {
        while (REG(0x20002000) != 0x444f4e45) { __asm__ volatile("nop"); }
    }
    for (unsigned n = 0; n < 32; n++) { OBS[n] = 0; }
    REG(0xe000ed08) = (uint32_t)vectors;
    REG(0xe000ed24) = 0xf0000;
    REG(0x40060018) = 0xacce00ff;
    REG(0x400600e0) = 0xacce00ff;
    REG(0x400600e4) = 0xacce00ff;
    idle_stat();
    REG(0x400d0000) = 0x01800000;
    MAP = 0x10000;
    CTRL = 0x83;
    REG(0x18000000) = 0; /* Set0 way0 and way1, before split change. */
    REG(0x18002000) = 0;
    CTRL = 0x283;
    check(REG(0x10000000) == 0x17c349a5); /* Secure way0. */
    MAP = 0x10001;
    flash_ns(1);
    access(0x10000000, 0xb5317ea9, 0, 0, 0); /* NSP way1, not S tag. */
    flash_ns(0);
    check(REG(0x10000000) == 0x17c349a5);
    MAP = 1; /* SIZE0; retained hits do not re-translate. */
    flash_ns(1);
    access(0x10000000, 0xb5317ea9, 0, 0, 1);
    OBS[22] = REG(0x10000000); /* Warm NS-attributed S-origin data lookup. */
    REG(0xe000edd0) = 0;
    __asm__ volatile("dsb; isb" ::: "memory");
    OBS[23] = REG(0x10000000); /* Disabled SAU/ALLNS0 must use Secure way. */
    REG(0xe000edd0) = 1;
    __asm__ volatile("dsb; isb" ::: "memory");
    OBS[24] = REG(0x10000000);
    check(OBS[22] == 0xb5317ea9 && OBS[23] == 0x17c349a5 &&
          OBS[24] == 0xb5317ea9);
    REG(0x400cb000) = 2; /* Disable NS cache only, including warmed data. */
    access(0x10000000, 0, 0, 1, 0);
    flash_ns(0);
    check(REG(0x10000000) == 0x17c349a5);
    REG(0x400ca000) = 2;
    flash_ns(1);
    access(0x10000000, 0xb5317ea9, 0, 0, 0);
    access(0x400ca000, 0x100, 1, 0, 0); /* NS cannot grant maintenance. */
    check(CTRL == 0x283);
    access(0x18000000, 0, 1, 1, 0);
    REG(0x400ca000) = 0x100;
    access(0x10000000, 0xb5317ea9, 0, 0, 0);
    access(0x18000000, 0, 1, 0, 0); /* NS invalidates only NS way. */
    access(0x10000000, 0, 0, 1, 0);
    flash_ns(0);
    check(REG(0x10000000) == 0x17c349a5);
    MAP = 0x10001;
    flash_ns(1);
    access(0x10000000, 0xb5317ea9, 0, 0, 0);
    REG(0x400cb000) = 0x100;
    access(0x18000000, 0, 1, 1, 1);
    REG(0x400d2000) = 1; /* Prove denied maintenance kept NS line. */
    access(0x10000000, 0xb5317ea9, 0, 0, 0);
    REG(0x400d3000) = 1;
    /* Untranslated permission belongs to XIP_CTRL, not hardwired QMI. */
    access(0x1c000000, 0, 0, 1, 0);
    REG(0x400cb000) = 0x80;
    access(0x1c000000, 0x17c349a5, 0, 0, 0);
    REG(0x400ca000) = 0x20;
    access(0x14000000, 0, 0, 1, 1);
    access(0x1c000000, 0x17c349a5, 0, 0, 1);
    REG(0x400cb000) = 0x20;
    access(0x14000000, 0xb5317ea9, 0, 0, 1);
    /* Read-downgrade stores must not fault or modify cached/flash bytes. */
    access(0x10000000, 0xdeadbeef, 1, 0, 0);
    access(0x14000000, 0xdeadbeef, 1, 0, 1);
    access(0x10000000, 0xb5317ea9, 0, 0, 0);
    access(0x1c000000, 0x17c349a5, 0, 0, 0);

    /* Secure restrictions are independent of NS and the other alias. */
    flash_ns(0);
    REG(0x400ca000) = 0x10;
    secure_probe(0x14000000, 0, 0, 1);
    secure_probe(0x14000000, 0xdeadbeef, 1, 1);
    secure_probe(0x1c000000, 0x17c349a5, 0, 0);
    flash_ns(1);
    access(0x14000000, 0xb5317ea9, 0, 0, 0);
    REG(0x400cb000) = 0x10;
    flash_ns(0);
    secure_probe(0x14000000, 0xb5317ea9, 0, 0);
    REG(0x400ca000) = 0x40;
    secure_probe(0x1c000000, 0, 0, 1);
    secure_probe(0x1c000000, 0xdeadbeef, 1, 1);
    secure_probe(0x14000000, 0xb5317ea9, 0, 0);
    flash_ns(1);
    access(0x1c000000, 0x17c349a5, 0, 0, 1);
    REG(0x400cb000) = 0x40;
    flash_ns(0);
    secure_probe(0x1c000000, 0x17c349a5, 0, 0);
    pinned_sram();

    /* E3: isolate mask bits0/8 and29/47; IO retains logical numbering. */
    REG(0x40023000) = 0x640; /* IO0, PADS0/1. */
    REG(0x40060070) = 0xacce00ff;
    REG(0x40060074) = 0xacce00ff;
    REG(0x40060068) = 0xacce00ff;
    REG(0x40038004) = 0x196;
    REG(0x40038078) = 0x112;
    REG(0x40040004) = 0x1d6;
    REG(0x4006000c) = 1;
    REG(0x40060010) = 0;
    access(0x40038004, A2 ? 0 : 0x196, 0, 0, 0);
    access(0x40038004, 0x116, 1, 0, 0);
    check(REG(0x40038004) == (A2 ? 0x196 : 0x116));
    REG(0x4006000c) = 0x100;
    access(0x40038004, A2 ? 0x196 : 0, 0, 0, 1);
    access(0x40038004, 0x192, 1, 0, 1);
    check(REG(0x40038004) == (A2 ? 0x192 : 0x116));
    access(0x40028004, 0, 0, 0, 0); /* IO0 hidden by logical mask0. */
    REG(0x4006000c) = 1u << 29;
    access(0x40038078, A2 ? 0 : 0x112, 0, 0, 0);
    REG(0x40060010) = 1u << 15;
    REG(0x4006000c) = 0;
    access(0x40038078, A2 ? 0x112 : 0, 0, 0, 1);
    REG(0x40060010) = 1u << 26; /* QSPI pad0 follows58 in both profiles. */
    access(0x40040004, 0x1d6, 0, 0, 0);
    REG(0x40060010) = 0;
    access(0x40040004, 0, 0, 0, 1);
    check(REG(0x40040004) == 0x1d6);
    REG(0x40060074) = 0xacce00fc;
    access(0x40040004, 0, 0, 1, 0); /* Endpoint denial precedes hidden-pin RAZ. */
    access(0x40040004, 0x156, 1, 1, 1); /* And precedes hidden-pin WI. */
    check(REG(0x40040004) == 0x1d6);
    REG(0x40060074) = 0xacce00ff;
    access(0x40040004, 0, 0, 0, 0);
    OBS[11] = A2;
    flash_ns(0);
    CTRL = 0x83;
    MAP = 0x10000;
    REG(0x18000008) = 0;
    REG(0x18002008) = 0;
    OBS[12] = ((uint32_t (*)(void))0x10000009)();
    OBS[13] = ((uint32_t (*)(void))0x10000009)();
    check(OBS[12] == 0x5a && OBS[13] == 0x5a);
    OBS[15] = 1;
    REG(0x40060018) = 0xacce00ff & ~(0x10 << CORE);
    (void)((uint32_t (*)(void))0x10000009)();
    fail(); /* A warmed XIP fetch must not outlive its master's permission. */
}
