/* GPIOC input-only functional subset; SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define CPACR REG(0xe000ed88)
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)

typedef struct Result {
    uint32_t done, core, case_id, guard0, value[8];
    uint32_t faults, exception, cfsr, sfsr, bfar, guard1;
} Result;

extern uint32_t gpioc_lo(void), gpioc_hi(void), gpioc_flags(void);
extern uint64_t gpioc_pair(void), gpioc_ns_sample(void);
extern void gpioc_bad_op(void), gpioc_bad_form(void), gpioc_reserved(void);
extern void gpioc_write(void), gpioc_cdp(void), gpioc_bad_pair(void);
extern void gpioc_sp(void), gpioc_pair_sp0(void), gpioc_pair_sp1(void);
extern void gpioc_ns_probe(void), ns_gpioc_probe(void);

static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 256);
}

void record_fault(uint32_t *frame, uint32_t exception)
{
    volatile Result *r = result();
    volatile uint32_t *probe = (volatile uint32_t *)(0x20001280 + CORE * 16);

    if (exception == 11 && !probe[3]) {
        __asm__ volatile("msr control, %0; isb" :: "r"(0) : "memory");
        return;
    }
    r->faults++;
    r->exception = exception;
    r->cfsr = REG(0xe000ed28);
    r->sfsr = REG(0xe000ede4);
    r->bfar = REG(0xe000ed38);
    if (probe[2] != 1 || exception != 6 || frame[6] != (probe[0] & ~1u) ||
        r->cfsr != probe[1] || r->sfsr || r->bfar) {
        r->guard0 = 0;
    }
    __asm__ volatile("msr control, %0; isb" :: "r"(0) : "memory");
    REG(0xe000ed28) = r->cfsr;
    frame[6] += 4;
    frame[0] = 0;
}

#define DENIED_STATUS(instruction, status) do { \
    uint32_t before = r->faults; \
    probe[0] = (uint32_t)(instruction); \
    probe[1] = (status); \
    probe[2] = 1; \
    instruction(); \
    probe[2] = 0; \
    if (r->faults != before + 1) { \
        r->guard0 = 0; \
    } \
} while (0)
#define DENIED(instruction) DENIED_STATUS(instruction, 0x80000)

void main(void)
{
    volatile Result *r = result();
    uint32_t core = CORE;
    volatile uint32_t *probe = (volatile uint32_t *)(0x20001280 + core * 16);

    for (unsigned i = 0; i < sizeof(*r) / 4; i++) {
        ((volatile uint32_t *)r)[i] = 0;
    }
    r->core = core;
    r->case_id = CASE;
    r->guard0 = 0x13579bdf;
    r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 1u << 18;
    if (core) {
        while (SYNC != 1) {
            __asm__ volatile("wfe");
        }
    }
#if CASE == 60
    CPACR = 0;
    __asm__ volatile("dsb; isb" ::: "memory");
    DENIED(gpioc_lo);
    CPACR = 1;
    __asm__ volatile("dsb; isb; msr control, %0; isb" :: "r"(1) : "memory");
    DENIED(gpioc_lo);
    CPACR = 2;
    __asm__ volatile("dsb; isb" ::: "memory");
    DENIED(gpioc_lo);
#endif
    CPACR = 3;
    __asm__ volatile("dsb; isb" ::: "memory");
#if CASE == 61
    /* Absent digital-input fixture is unsupported, not synthetic all-zero. */
    DENIED(gpioc_lo);
    DENIED(gpioc_hi);
    DENIED(gpioc_pair);
    r->value[0] = r->faults;
    r->value[1] = CPACR & 3;
#else
    __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
    r->value[0] = gpioc_lo();
    __asm__ volatile("svc #0" ::: "memory");
    r->value[1] = gpioc_hi();
    uint64_t pair = gpioc_pair();
    if (pair != UINT64_C(0x9400800184218142) ||
        r->value[0] != 0x84218142 || r->value[1] != 0x94008001) {
        r->guard0 = 0;
    }
    r->value[6] = gpioc_flags();
    DENIED(gpioc_bad_op);
    DENIED(gpioc_bad_form);
    DENIED(gpioc_reserved);
    DENIED(gpioc_write);
    DENIED(gpioc_cdp);
    DENIED(gpioc_bad_pair);
    uint32_t sp_before, sp_after;
    __asm__ volatile("mov %0, sp" : "=r"(sp_before));
    DENIED_STATUS(gpioc_sp, 0x10000);
    DENIED_STATUS(gpioc_pair_sp0, 0x10000);
    DENIED_STATUS(gpioc_pair_sp1, 0x10000);
    __asm__ volatile("mov %0, sp" : "=r"(sp_after));
    if (sp_before != sp_after) {
        r->guard0 = 0;
    }

    REG(0xe002ed88) = 3;
    REG(0xe000ed8c) = 1;
    REG(0x4006000c) = 0x80010002;
    REG(0x40060010) = 0x14000001;
    __asm__ volatile("dsb; isb" ::: "memory");
    probe[3] = 1;
    pair = gpioc_ns_sample();
    r->value[2] = pair;
    r->value[3] = pair >> 32;
    REG(0x4006000c) = 0x04208040;
    REG(0x40060010) = 0x80008000;
    __asm__ volatile("msr control_ns, %0; dsb; isb" :: "r"(1) : "memory");
    pair = gpioc_ns_sample();
    r->value[4] = pair;
    r->value[5] = pair >> 32;

    /* NSACR denial targets Secure UsageFault using the interrupted NS frame. */
    REG(0xe000ed8c) = 0;
    __asm__ volatile("dsb; isb" ::: "memory");
    uint32_t before = r->faults;
    probe[0] = (uint32_t)ns_gpioc_probe;
    probe[1] = 0x80000;
    probe[2] = 1;
    gpioc_ns_probe();
    probe[2] = probe[3] = 0;
    REG(0xe000ed8c) = 1;
    r->value[7] = REG(0xe002ed28);
    if (r->faults != before + 1 || gpioc_lo() != 0x84218142 ||
        gpioc_hi() != 0x94008001 || (CPACR & 3) != 3) {
        r->guard0 = 0;
    }
#endif
    SYNC = core ? 2 : 1;
    __asm__ volatile("dmb; sev" ::: "memory");
    r->done = 0x434f4d50;
    for (;;) {
        __asm__ volatile("wfe");
    }
}
