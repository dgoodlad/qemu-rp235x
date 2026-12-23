/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Finite SU/NSP/NSU ROM data+TT, no ROM instructions or shared policy writes. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define OBS ((volatile uint32_t *)(0x20002400 + CORE * 0x200))
#define USER (CALLER != 1)
#define NS (CALLER != 0)
#ifndef ROM_MPU
#define ROM_MPU 0
#endif
extern char rc_s_load_b, rc_s_load_h, rc_s_load_w;
extern char rc_s_store_b, rc_s_store_h, rc_s_store_w;
extern char rc_ns_load_b, rc_ns_load_h, rc_ns_load_w;
extern char rc_ns_store_b, rc_ns_store_h, rc_ns_store_w, rc_svc;
extern uint32_t rc_s(uint32_t, uint32_t, unsigned, volatile uint32_t *);
extern uint32_t rc_ns(uint32_t, uint32_t, unsigned, volatile uint32_t *);

/* Same actual CONTROL/IPSR/SP recording pattern as dma-cpu-ns.S. Width op
 * 0/1/2 is byte/half/word, bit2 is store. All faulting instructions are16-bit. */
__asm__(".macro rc_probe name\n.thumb_func\n.global \\name\n\\name:\n"
        "mrs r12, control\nstr r12, [r3]\nmrs r12, ipsr\nstr r12, [r3, #4]\n"
        "mov r12, sp\nstr r12, [r3, #8]\ntt r12, r0\nstr r12, [r3, #12]\n"
        "tst r2, #4\nbne 2f\nmov r12, r2\nmov r2, r0\nldr r0, =0x6d10e953\n"
        "cmp r12, #0\nbeq 3f\ncmp r12, #1\nbeq 4f\n"
        ".global \\name\\()_load_w\n\\name\\()_load_w: ldr r0, [r2]\nbx lr\n"
        "3:\n.global \\name\\()_load_b\n\\name\\()_load_b: ldrb r0, [r2]\nbx lr\n"
        "4:\n.global \\name\\()_load_h\n\\name\\()_load_h: ldrh r0, [r2]\nbx lr\n"
        "2: cmp r2, #4\nbeq 5f\ncmp r2, #5\nbeq 6f\n"
        ".global \\name\\()_store_w\n\\name\\()_store_w: str r1, [r0]\nb 7f\n"
        "5:\n.global \\name\\()_store_b\n\\name\\()_store_b: strb r1, [r0]\nb 7f\n"
        "6:\n.global \\name\\()_store_h\n\\name\\()_store_h: strh r1, [r0]\n"
        "7: movs r0, #0\nbx lr\n.ltorg\n.endm\n"
        ".text\nrc_probe rc_s\n.section .ns_text, \"ax\"\nrc_probe rc_ns\n.text\n");

__attribute__((naked)) static uint32_t ns_call(uint32_t a, uint32_t v, unsigned op,
                                              volatile uint32_t *context)
{
    __asm__ volatile("push {r4, lr}\nldr r4, =rc_ns\nbic r4, #1\nblxns r4\npop {r4, pc}");
}
__attribute__((naked)) static void privileged_return(void)
{
    __asm__ volatile(".global rc_svc\nrc_svc: svc #0x53\nbx lr");
}
__attribute__((naked)) static void fault_entry(void)
{
    __asm__ volatile("tst lr, #64\nite eq\nmrseq r0, msp_ns\nmrsne r0, msp\n"
                     "mrs r1, ipsr\nmov r2, lr\nb record_fault");
}
static const uint32_t vectors[16]
    __attribute__((aligned(128), section(".caller_vectors"))) = {
    [3] = (uint32_t)fault_entry, [4] = (uint32_t)fault_entry,
    [5] = (uint32_t)fault_entry, [7] = (uint32_t)fault_entry,
    [11] = (uint32_t)fault_entry,
};
__attribute__((noreturn)) static void fail(void)
{
    OBS[7] = 0x42414421;
    for (;;) { __asm__ volatile("wfe"); }
}
#define check(c) do { if (!(c)) { OBS[6] = __LINE__; fail(); } } while (0)

void record_fault(uint32_t *frame, uint32_t exception, uint32_t exc_return)
{
    uint32_t control, ns_control, top = (NS ? 0x20070000 : 0x20080000) - CORE * 0x1000;
    __asm__ volatile("mrs %0, control\nmrs %1, control_ns" : "=r"(control), "=r"(ns_control));
    check(exc_return == (NS ? 0xffffffb9 : 0xfffffff9) &&
          control == !NS && (!NS || ns_control == USER) &&
          (uint32_t)frame >= top - 0x800 && (uint32_t)frame <= top - 32 &&
          !((uint32_t)frame & 7) && (frame[7] & 0x010001ff) == 0x01000000 &&
          REG(0xe000ed2c) == (OBS[5] == 3 && NS ? 0x40000000 : 0) &&
          (OBS[5] == 3 && NS ? REG(0xe002ed28) == 0x82 : !REG(0xe002ed28)) &&
          REG(0xe002ed2c) == (OBS[5] == 3 && NS ? 0x40000000 : 0));
    if (exception == 11) {
        check(!NS && !OBS[5] && frame[6] == (uint32_t)&rc_svc + 2 &&
              !REG(0xe000ed28) && !REG(0xe000ede4));
        OBS[2]++;
        __asm__ volatile("msr control, %0; isb" :: "r"(0) : "memory");
        return;
    }
    const uint32_t pcs[2][6] = {
        {(uint32_t)&rc_s_load_b, (uint32_t)&rc_s_load_h, (uint32_t)&rc_s_load_w,
         (uint32_t)&rc_s_store_b, (uint32_t)&rc_s_store_h, (uint32_t)&rc_s_store_w},
        {(uint32_t)&rc_ns_load_b, (uint32_t)&rc_ns_load_h, (uint32_t)&rc_ns_load_w,
         (uint32_t)&rc_ns_store_b, (uint32_t)&rc_ns_store_h, (uint32_t)&rc_ns_store_w},
    };
    unsigned op = OBS[4], kind = OBS[5];
    volatile uint32_t *context = OBS + 32 + OBS[8] * 8;
    check(kind && op < 7 && op != 3 && frame[3] == (uint32_t)context &&
          frame[6] == pcs[NS][(op & 3) + (op & 4 ? 3 : 0)] &&
          context[0] == USER && !context[1] &&
          (uint32_t)frame == context[2] - 32 &&
          (op & 4 ? frame[0] == OBS[3] && frame[1] == OBS[9] :
                    frame[2] == OBS[3] && frame[0] == 0x6d10e953));
    if (kind == 3) {
        /* NS MemManage is deliberately disabled: exact Secure HardFault
         * escalation preserves the banked NS DACCVIOL/MMFAR evidence. */
        uint32_t bank = NS ? 0xe0020000 : 0xe0000000;
        check(exception == (NS ? 3 : 4) && REG(bank + 0xed28) == 0x82 &&
              REG(bank + 0xed34) == OBS[3] && !REG(0xe000ede4) &&
              (NS || !REG(0xe000ed38)));
        REG(bank + 0xed28) = 0x82;
        if (NS) { REG(0xe000ed2c) = 0x40000000; }
        OBS[18]++; OBS[19] += NS;
    } else if (kind == 2) {
        check(NS && exception == 7 && !REG(0xe000ed28) &&
              REG(0xe000ede4) == 0x48 && REG(0xe000ede8) == OBS[3]);
        REG(0xe000ede4) = 0x48;
    } else {
        check(exception == 5 && REG(0xe000ed28) == 0x8200 &&
              REG(0xe000ed38) == OBS[3] && !REG(0xe000ede4));
        REG(0xe000ed28) = 0x8200;
    }
    OBS[1]++; OBS[5] = 0;
    frame[6] += 2;
    __asm__ volatile("dsb; isb" ::: "memory");
}

static uint32_t access(unsigned width, unsigned store, unsigned kind,
                       uint32_t address, uint32_t value, volatile uint32_t *context)
{
    uint32_t before = OBS[1], svc = OBS[2], control, ipsr;
    unsigned op = width | (store ? 4 : 0);
    OBS[3] = address; OBS[4] = op; OBS[5] = kind; OBS[9] = value;
    uint32_t actual;
    if (NS) {
        __asm__ volatile("msr control_ns, %0; isb" :: "r"(USER) : "memory");
        actual = ns_call(address, value, op, context);
    } else {
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        actual = rc_s(address, value, op, context);
        privileged_return();
    }
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    check(!control && !ipsr && !OBS[5] && OBS[1] == before + !!kind &&
          OBS[2] == svc + !NS && context[0] == USER && !context[1] &&
          !REG(0xe000ed28) && !REG(0xe000ede4) &&
          REG(0xe000ed94) == (!NS ? OBS[17] : 0) &&
          REG(0xe002ed94) == (NS ? OBS[17] : 0));
    check(REG(0x20002800) == 0x59a7c31e && REG(0x20002804) == 0x8e246db5);
    if (CORE) {
        check(REG(0x2000241c) == 0x444f4e45 && REG(0x20002434) == 0x13579bdf &&
              REG(0x200025fc) == 0x2468ace0);
    }
    OBS[10]++;
    return actual;
}

void main(void)
{
    if (CORE) {
        while (REG(0x20002400 + 7 * 4) != 0x444f4e45) { __asm__ volatile("nop"); }
    } else {
        REG(0x20002800) = 0x59a7c31e; REG(0x20002804) = 0x8e246db5;
    }
    for (unsigned i = 0; i < 128; i++) { OBS[i] = 0; }
    REG(0xe000ed08) = (uint32_t)vectors;
    REG(0xe000ed24) = 0xf0000;
    /* NS configurable MemManage remains disabled; BFHFNMINS=0 routes its
     * escalation to the Secure HardFault vector, not the NS default trap. */
    check(!(REG(0xe002ed24) & 0x10000) && !(REG(0xe000ed0c) & 0x2000));
    /* No MPU regions are enabled. TT permissions are not storage/SAU oracles. */
    check(!REG(0xe000ed94) && !REG(0xe002ed94));
    /* Make the selected ROM and repeated blocks SAU-NS, so hardening at7e00
     * andfe00 cannot be explained by the default Secure SAU attribute. */
    REG(0xe000edd8) = 3;
    REG(0xe000eddc) = 0;
    REG(0xe000ede0) = 0xffe1;
    __asm__ volatile("dsb; isb" ::: "memory");
    static const uint32_t addresses[] = {
        0x42fe, 0x4300, 0x7dfe, 0x7e00, 0x7ffe, 0x7fff,
        0x8000, 0xc300, 0xfdfe, 0xfe00, 0xffff,
    };
    static const uint8_t widths[] = {1, 2, 1, 2, 1, 0, 1, 2, 1, 2, 0};
    for (unsigned i = 0; i < (ROM_MPU ? 9 : 11); i++) {
        uint32_t address = addresses[i];
        unsigned width = widths[i];
        if (ROM_MPU) {
            unsigned phase = i / 3, slot = i % 3;
            address = slot == 0 ? 0x42fc : slot == 1 ? 0x4300 : 0x7e00;
            width = 2;
            uint32_t bank = NS ? 0xe0020000 : 0xe0000000;
            if (!slot) {
                REG(bank + 0xed94) = 0;
                REG(bank + 0xedc0) = 0xff;
                /* SRAM code, context, vectors and stacks remain user RW/X. */
                REG(bank + 0xed98) = 0;
                REG(bank + 0xed9c) = 0x20000002;
                REG(bank + 0xeda0) = 0x20081fe1;
                REG(bank + 0xed98) = 1;
                REG(bank + 0xed9c) = 0x42e3; /* user RW, XN */
                REG(bank + 0xeda0) = 0x42e1;
                REG(bank + 0xed98) = 2;
                REG(bank + 0xed9c) = 0x4305; /* privileged RO, XN */
                REG(bank + 0xeda0) = 0x4301;
                REG(bank + 0xed98) = 3;
                REG(bank + 0xed9c) = 0x7e03; /* user RW, XN; IDAU still wins */
                REG(bank + 0xeda0) = 0x7e01;
                OBS[17] = phase == 1 ? 5 : 0;
                REG(bank + 0xed94) = OBS[17];
                __asm__ volatile("dsb; isb" ::: "memory");
            }
        }
        /* Exempt DATA follows caller security; the final512 bytes of each
         * repeated block are Secure NSC, even when no ROM storage is present. */
        unsigned secure = ROM_MPU ? address == 0x7e00 :
                          i == 3 || i == 4 || i == 5 || i == 9 || i == 10;
        unsigned kind = NS && secure ? 2 : !ROM_MPU && i >= 6 ? 1 : 0;
        unsigned load_kind = ROM_MPU && OBS[17] && address == 0x4300 && USER ? 3 : kind;
        unsigned store_kind = ROM_MPU && OBS[17] && address == 0x4300 ? 3 : kind;
        volatile uint32_t *row = OBS + 32 + i * 8;
        OBS[8] = i;
        row[4] = access(width, 0, load_kind, address, 0, row);
        check(access(width, 1, store_kind, address,
                     0xb735a16c ^ (CORE << 12) ^ i * 0x10203, row) == 0);
        row[5] = access(width, 0, load_kind, address, 0, row);
        check(row[4] == row[5]);
        row[6] = OBS[1]; row[7] = OBS[2];
    }
    __asm__ volatile("msr control_ns, %0; isb" :: "r"(0) : "memory");
    OBS[11] = CORE; OBS[12] = CALLER; OBS[13] = 0x13579bdf ^ CORE;
    __asm__ volatile("mrs %0, control_ns\nmrs %1, control\nmrs %2, ipsr"
                     : "=r"(OBS[14]), "=r"(OBS[15]), "=r"(OBS[16]));
    check(!OBS[14] && !OBS[15] && !OBS[16]);
    OBS[127] = 0x2468ace0 ^ CORE;
    __asm__ volatile("dmb" ::: "memory"); OBS[7] = 0x444f4e45;
    for (;;) { __asm__ volatile("wfe"); }
}
