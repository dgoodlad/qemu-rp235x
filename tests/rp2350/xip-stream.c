/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 4.4.3/Tables451/454–458: actual caller admission, not producer
 * attribution, physical timing, empty-read or active-reprogramming authority. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define OBS ((volatile uint32_t *)(0x20002000 + CORE * 256))
extern uint32_t ns_access(uint32_t, uint32_t, unsigned, volatile uint32_t *);
extern char ns_load_instruction, ns_store_instruction, stream_load, stream_store, stream_svc;

__attribute__((naked)) static uint32_t s_access(uint32_t a, uint32_t v, unsigned store)
{
    __asm__ volatile("cmp r2, #0\nbne 1f\nmov r2, r0\nldr r0, =0x6d10e953\n"
                     ".global stream_load\nstream_load: ldr r0, [r2]\nbx lr\n1:\n"
                     ".global stream_store\nstream_store: str r1, [r0]\nmovs r0, #0\nbx lr");
}
__attribute__((naked)) static void privileged_return(void)
{
    __asm__ volatile(".global stream_svc\nstream_svc: svc #0x53\nbx lr");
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
              frame[6] == (uint32_t)&stream_svc + 2 && exc_return == 0xfffffff9 &&
              !REG(0xe000ed28) && !REG(0xe000ede4) && !REG(0xe000ed2c));
        OBS[11]++;
        __asm__ volatile("msr control, %0; isb" :: "r"(0) : "memory");
        return;
    }
    OBS[26] = REG(0xe000ed38); OBS[27] = exception; OBS[28] = frame[6];
    OBS[29] = exc_return; OBS[30] = REG(0xe000ed28); OBS[31] = REG(0xe000ede4);
    uint32_t pc = OBS[20] ? (OBS[19] ? (uint32_t)&stream_store : (uint32_t)&stream_load) :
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

__attribute__((section(".xip_text")))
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

__attribute__((section(".xip_text"))) void main(void)
{
    const uint32_t words[] = { 0x17c349a5, 0x8ef026db, 0x6294b1e7, 0xd5037ac9,
                               0x48bf620d, 0xa6071bd3, 0x93e85c42, 0x0f42a6e1 };
    if (CORE) { while (REG(0x20002000) != 0x444f4e45) { __asm__ volatile("nop"); } }
    for (unsigned i = 0; i < 32; i++) { OBS[i] = 0; }
    REG(0xe000ed08) = (uint32_t)vectors; REG(0xe000ed24) = 0xf0000;
    REG(0x400d0000) = 0x01800000;
    for (unsigned level = 0; level < 4; level++) {
        unsigned secure = level >= 2, user = !(level & 1);
        uint32_t deny = level < 2 ? 0xfc : level == 2 ? 0xf8 :
                                                               0xff & ~(16u << CORE);
        for (unsigned route = 0; route < 2; route++) {
            unsigned index = level * 2 + route;
            uint32_t address = 0x10000100 + index * 4;
            uint32_t fifo = route ? 0x50500000 : 0x400c801c;
            uint32_t policy = route ? 0x400600e8 : 0x400600e0;
            REG(0x400600e0) = REG(0x400600e8) = 0xacce00ff;
            access(secure, user, 0x400c8014, address, 1, 0);
            access(secure, user, 0x400c8018, 1, 1, 0);
            while (REG(0x400c8018)) { __asm__ volatile("nop"); }
            check((REG(0x400c8008) & 6) == 0 && REG(0x400c8014) == address + 4);
            REG(policy) = 0xacce0000 | deny;
            access(secure, user, fifo, 0, 0, 1);
            REG(policy) = 0xacce00ff;
            check((REG(0x400c8008) & 6) == 0);
            OBS[9] = access(secure, user, fifo, words[index], 0, 0);
            check((REG(0x400c8008) & 6) == 2);
            REG(0x400600e0) = 0xacce0000 | deny;
            access(secure, user, 0x400c8014, address + 128, 1, 1);
            access(secure, user, 0x400c8018, 1, 1, 1);
            REG(0x400600e0) = 0xacce00ff;
            check(REG(0x400c8014) == address + 4 && !REG(0x400c8018) &&
                  (REG(0x400c8008) & 6) == 2);
            OBS[8]++;
        }
    }
    check(!REG(0xe000ed28) && !REG(0xe000ede4) && !REG(0xe000ed2c));
    for (unsigned n = 16; n < 32; n++) { OBS[n] = 0; }
    OBS[10] = CORE;
    __asm__ volatile("dmb" ::: "memory"); OBS[0] = 0x444f4e45;
    for (;;) { __asm__ volatile("wfe"); }
}
