/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"

#define TRNG 0x400f0000u
/* Collection steps at the fixture's 12 MHz SYS clock. With the von Neumann
 * stage enabled (DEBUG_CONTROL bit1 clear) a candidate takes
 * 4*192*(SAMPLE_CNT1+1)+43 cycles: 811 at 0 and 20011 at 25. */
#define CHECKED0_NS 70000
#define CHECKED25_NS 2000000

static QTestState *start(unsigned core)
{
    QTestState *s = qtest_init("-machine rp2350 -seed 0x2350");

    qtest_irq_intercept_in(s, core ? "/machine/core1" : "/machine/core0");
    qtest_writel(s, 0x40023000, 0x2000000);
    return s;
}

static uint32_t reg(QTestState *s, unsigned off)
{
    return qtest_readl(s, TRNG + off);
}

static void wr(QTestState *s, unsigned off, uint32_t value)
{
    qtest_writel(s, TRNG + off, value);
}

static void failure(QTestState *s, unsigned test, bool level)
{
    qtest_set_irq_in(s, "/machine/trng", "health-failure", test, level);
}

static void test_registers(void)
{
    /* Independent literals from SDK/datasheet, not implementation symbols. */
    const unsigned offsets[] = { 0x100, 0x104, 0x108, 0x10c, 0x110,
        0x114, 0x118, 0x11c, 0x120, 0x124, 0x128, 0x12c, 0x130,
        0x134, 0x138, 0x140, 0x1b4, 0x1b8, 0x1bc, 0x1c0,
        0x1e0, 0x1e4, 0x1e8 };
    const unsigned rw[] = { 0x100, 0x10c, 0x130, 0x138 };
    const uint32_t masks[] = { 0xf, 3, UINT32_MAX, 0xe };
    QTestState *s = start(0);

    for (unsigned pass = 0; pass < 2; pass++) {
        for (unsigned n = 0; n < G_N_ELEMENTS(offsets); n++) {
            /* RNG_VERSION 0xf: A2 measurement, not the table's reset 0. */
            g_assert_cmphex(reg(s, offsets[n]), ==,
                            offsets[n] == 0x100 ? 15 :
                            offsets[n] == 0x1c0 ? 15 :
                            offsets[n] == 0x130 ? 0xffff : 0);
        }
        for (unsigned n = 0; n < G_N_ELEMENTS(rw); n++) {
            wr(s, rw[n], UINT32_MAX);
            g_assert_cmphex(reg(s, rw[n]), ==, masks[n]);
            wr(s, rw[n] + 0x3000, 0x55555555);
            g_assert_cmphex(reg(s, rw[n] + 0x2000), ==,
                            masks[n] & ~0x55555555);
            wr(s, rw[n] + 0x1000, 0x33333333);
            g_assert_cmphex(reg(s, rw[n]), ==,
                            ((masks[n] & ~0x55555555) ^ 0x33333333) & masks[n]);
            wr(s, rw[n] + 0x2000, 0x88888888);
            g_assert_cmphex(reg(s, rw[n]), ==,
                (((masks[n] & ~0x55555555) ^ 0x33333333) | 0x88888888) & masks[n]);
        }
        /* A2 measurement: DEBUG_EN_INPUT reads 0 after all-ones writes. */
        for (unsigned alias = 0; alias < 4; alias++) {
            wr(s, 0x1b4 + alias * 0x1000, UINT32_MAX);
            g_assert_cmphex(reg(s, 0x1b4), ==, 0);
        }
        wr(s, 0x134, UINT32_MAX); /* Any write clears, not stored statistics. */
        for (unsigned n = 0; n < G_N_ELEMENTS(offsets); n++) {
            unsigned off = offsets[n];

            if (off == 0x104 || off == 0x110 || (off >= 0x114 && off <= 0x128) ||
                off == 0x1b8 || off == 0x1c0 || off >= 0x1e0) {
                wr(s, off, UINT32_MAX);
                g_assert_cmphex(reg(s, off), ==, off == 0x1c0 ? 15 : 0);
            }
        }
        wr(s, 0x12c, 2); /* Only bit0 enables; reserved ones must not. */
        g_assert_cmphex(reg(s, 0x12c), ==, 0);
        wr(s, 0x140, 0xfffffffe); /* No reset on reserved bits. */
        g_assert_cmphex(reg(s, 0x130), !=, 0xffff);
        wr(s, 0x140, 1);
    }
    qtest_quit(s);
}

static void test_health_irq(void)
{
    for (unsigned core = 0; core < 2; core++) {
        QTestState *s = start(core);
        uint32_t data[6];

        wr(s, 0x140, 1);
        wr(s, 0x130, 25);
        g_assert_cmphex(reg(s, 0x130), ==, 25);
        wr(s, 0x10c, 1);
        wr(s, 0x138, 0); /* Default health checks enabled. */
        wr(s, 0x108, 15);
        wr(s, 0x100, 0); /* Exact retained fault. */
        g_assert_cmphex(reg(s, 0x100), ==, 0);
        wr(s, 0x12c, 1);
        /* A2 measurement: BUSY reads 3 while collecting (bit1 reserved). */
        g_assert_cmphex(reg(s, 0x1b8), ==, 3);
        g_assert_false(qtest_get_irq(s, 39));
        for (unsigned n = 0; n < 6; n++) {
            g_assert_cmphex(reg(s, 0x114 + 4 * n), ==, 0);
        }
        qtest_clock_step(s, CHECKED25_NS);
        g_assert_cmphex(reg(s, 0x110), ==, 1);
        g_assert_cmphex(reg(s, 0x104), ==, 1);
        g_assert_cmphex(reg(s, 0x1b8), ==, 0);
        g_assert_true(qtest_get_irq(s, 39));
        wr(s, 0x100, 15); /* IRQ handler masks, task later rearms. */
        g_assert_false(qtest_get_irq(s, 39));
        g_assert_cmphex(reg(s, 0x104), ==, 1);
        wr(s, 0x100, 0);
        g_assert_true(qtest_get_irq(s, 39));
        wr(s, 0x108, 4); /* Clearing the wrong source cannot acknowledge EHR. */
        g_assert_true(qtest_get_irq(s, 39));
        wr(s, 0x108, 1);
        g_assert_false(qtest_get_irq(s, 39));
        g_assert_cmphex(reg(s, 0x110), ==, 1);
        for (unsigned n = 0; n < 5; n++) {
            data[n] = reg(s, 0x114 + n * 4);
        }
        g_assert_cmphex(reg(s, 0x114), ==, data[0]);
        g_assert_cmphex(reg(s, 0x110), ==, 1);
        data[5] = reg(s, 0x128);
        g_assert_cmphex(reg(s, 0x110), ==, 0);
        g_assert_cmphex(reg(s, 0x1b8), ==, 3);
        qtest_clock_step(s, CHECKED25_NS);
        g_assert_true(qtest_get_irq(s, 39));
        wr(s, 0x12c, 0);
        g_assert_cmphex(reg(s, 0x110), ==, 1); /* Disable preserves ready data. */
        for (unsigned n = 0; n < 5; n++) {
            data[n] = reg(s, 0x114 + 4 * n);
        }
        /* A2 measurement: with SRC 0 and a valid block, RST_BITS_COUNTER
         * had no visible effect on VALID, ISR or EHR. */
        wr(s, 0x1bc, 0);
        g_assert_cmphex(reg(s, 0x110), ==, 1);
        g_assert_cmphex(reg(s, 0x104), ==, 1);
        g_assert_true(qtest_get_irq(s, 39));
        for (unsigned n = 0; n < 5; n++) {
            g_assert_cmphex(reg(s, 0x114 + 4 * n), ==, data[n]);
        }
        reg(s, 0x128); /* Consuming the block is what clears it. */
        g_assert_cmphex(reg(s, 0x110), ==, 0);
        wr(s, 0x108, 1);
        g_assert_false(qtest_get_irq(s, 39));
        wr(s, 0x12c, 1);
        qtest_clock_step(s, CHECKED25_NS);
        g_assert_true(qtest_get_irq(s, 39));
        wr(s, 0x1bc, 1); /* Ignored while source enabled. */
        g_assert_cmphex(reg(s, 0x110), ==, 1);
        g_assert_true(qtest_get_irq(s, 39));
        wr(s, 0x140, 1);
        g_assert_false(qtest_get_irq(s, 39));
        qtest_clock_step(s, 1000000);
        g_assert_cmphex(reg(s, 0x104), ==, 0);
        qtest_quit(s);
    }
}

static void test_health(void)
{
    QTestState *s = start(0);

    wr(s, 0x130, 0); /* Small synthetic candidates, no analog timing claim. */
    wr(s, 0x100, 0);
    for (unsigned test = 1; test <= 2; test++) {
        failure(s, test, true);
        wr(s, 0x12c, 1);
        qtest_clock_step(s, CHECKED0_NS);
        g_assert_cmphex(reg(s, 0x104), ==, 2u << test);
        g_assert_true(qtest_get_irq(s, 39));
        wr(s, 0x100, 2u << test);
        g_assert_false(qtest_get_irq(s, 39));
        wr(s, 0x100, test == 1 ? 8 : 4);
        g_assert_true(qtest_get_irq(s, 39));
        wr(s, 0x100, 0);
        g_assert_cmphex(reg(s, 0x110), ==, 0);
        g_assert_cmphex(reg(s, 0x114), ==, 0);
        g_assert_cmphex(reg(s, 0x1b8), ==, 3); /* Rejected run retries. */
        failure(s, test, false);
        wr(s, 0x108, 2u << test);
        g_assert_false(qtest_get_irq(s, 39));
        qtest_clock_step(s, CHECKED0_NS);
        g_assert_cmphex(reg(s, 0x110), ==, 1);
        g_assert_cmphex(reg(s, 0x104), ==, 1);
        wr(s, 0x12c, 0);
        reg(s, 0x128);
        wr(s, 0x108, 15);
    }
    wr(s, 0x134, 0);
    failure(s, 0, true);
    wr(s, 0x12c, 1);
    for (unsigned n = 1; n <= 4; n++) {
        qtest_clock_step(s, CHECKED0_NS);
        g_assert_cmphex(reg(s, 0x134), ==, n << 14 | n);
        g_assert_cmphex(reg(s, 0x104), ==, n == 4 ? 2 : 0);
    }
    g_assert_true(qtest_get_irq(s, 39));
    g_assert_cmphex(reg(s, 0x1b8), ==, 0);
    wr(s, 0x108, 15); /* AUTOCORR is reset-only, even with all ones. */
    g_assert_cmphex(reg(s, 0x104), ==, 2);
    g_assert_true(qtest_get_irq(s, 39));
    wr(s, 0x134, UINT32_MAX);
    g_assert_cmphex(reg(s, 0x134), ==, 0);
    failure(s, 0, false);
    wr(s, 0x138, 0xe); /* Bypassing after fatal latch cannot restart it. */
    wr(s, 0x12c, 1);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(reg(s, 0x110), ==, 0);
    wr(s, 0x140, 1);
    wr(s, 0x130, 0);
    wr(s, 0x12c, 1);
    qtest_clock_step(s, CHECKED0_NS);
    g_assert_cmphex(reg(s, 0x110), ==, 1);
    g_assert_cmphex(reg(s, 0x134), ==, 1);
    qtest_quit(s);
}

static void test_bypass(void)
{
    for (unsigned test = 0; test < 3; test++) {
        QTestState *s = start(0);

        failure(s, test, true);
        wr(s, 0x130, 0);
        wr(s, 0x138, test == 0 ? 8 : test == 1 ? 4 : 2);
        wr(s, 0x100, 0);
        wr(s, 0x12c, 1);
        qtest_clock_step(s, CHECKED0_NS);
        g_assert_cmphex(reg(s, 0x110), ==, 1);
        g_assert_cmphex(reg(s, 0x104), ==, 1);
        g_assert_cmphex(reg(s, 0x134), ==, test == 0 ? 0 : 1);
        g_assert_true(qtest_get_irq(s, 39));
        qtest_writel(s, 0x40022000, 0x2000000);
        g_assert_false(qtest_get_irq(s, 39));
        qtest_clock_step(s, 1000000);
        qtest_writel(s, 0x40023000, 0x2000000);
        g_assert_cmphex(reg(s, 0x104), ==, 0);
        g_assert_cmphex(reg(s, 0x100), ==, 15);
        qtest_quit(s);
    }
}

/* Timing profiles must not manufacture readiness: source disable/reset and
 * SYS clock gating still stop collection; rejected candidates expose no EHR.
 * These are independent state expectations, not an analog-quality test or a
 * permission to shorten this device's existing synthetic sampling deadline.
 */
static void test_retry_gate_reset(void)
{
    QTestState *s = start(0);
    uint32_t stats;

    wr(s, 0x130, 25);
    wr(s, 0x100, 0);
    g_assert_cmphex(reg(s, 0x1b8), ==, 0);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(reg(s, 0x110), ==, 0);
    g_assert_cmphex(reg(s, 0x104), ==, 0);
    g_assert_false(qtest_get_irq(s, 39));

    failure(s, 1, true); /* CRNGT rejection retries, not synthetic success. */
    wr(s, 0x12c, 1);
    qtest_clock_step(s, CHECKED25_NS);
    g_assert_cmphex(reg(s, 0x110), ==, 0);
    g_assert_cmphex(reg(s, 0x104), ==, 4);
    g_assert_cmphex(reg(s, 0x1b8), ==, 3);
    for (unsigned n = 0; n < 5; n++) {
        g_assert_cmphex(reg(s, 0x114 + 4 * n), ==, 0);
    }
    stats = reg(s, 0x134);
    g_assert_cmpuint(stats, >, 0);
    qtest_writel(s, 0x400130b0, 0x200000); /* Gate only SYS_TRNG. */
    failure(s, 1, false);
    qtest_clock_step(s, 10000000);
    g_assert_true(qtest_get_irq(s, 39)); /* Error remains latched. */
    qtest_writel(s, 0x400120b0, 0x200000);
    /* No gated-MMIO oracle: inspect retained state only after reopening. */
    g_assert_cmphex(reg(s, 0x134), ==, stats);
    g_assert_cmphex(reg(s, 0x110), ==, 0);
    g_assert_cmphex(reg(s, 0x104), ==, 4);
    g_assert_cmphex(reg(s, 0x1b8), ==, 3);
    wr(s, 0x108, 4);
    g_assert_false(qtest_get_irq(s, 39));
    qtest_clock_step(s, CHECKED25_NS);
    g_assert_cmphex(reg(s, 0x110), ==, 1);
    g_assert_cmphex(reg(s, 0x104), ==, 1);
    g_assert_true(qtest_get_irq(s, 39));
    reg(s, 0x128); /* Consume EHR, leaving another collection pending. */
    g_assert_cmphex(reg(s, 0x110), ==, 0);
    g_assert_cmphex(reg(s, 0x1b8), ==, 3);
    qtest_writel(s, 0x40022000, 0x2000000);
    g_assert_false(qtest_get_irq(s, 39));
    qtest_clock_step(s, 10000000);
    qtest_writel(s, 0x40023000, 0x2000000);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(reg(s, 0x12c), ==, 0);
    g_assert_cmphex(reg(s, 0x130), ==, 0xffff);
    g_assert_cmphex(reg(s, 0x110), ==, 0);
    g_assert_cmphex(reg(s, 0x104), ==, 0);
    g_assert_cmphex(reg(s, 0x1b8), ==, 0);
    for (unsigned n = 0; n < 6; n++) {
        g_assert_cmphex(reg(s, 0x114 + 4 * n), ==, 0);
    }
    qtest_quit(s);
}

static void test_statistics(void)
{
    QTestState *s = start(0);

    wr(s, 0x130, 0);
    wr(s, 0x12c, 1);
    for (unsigned n = 0; n < 0x4001; n++) {
        qtest_clock_step(s, CHECKED0_NS);
        reg(s, 0x128);
    }
    g_assert_cmphex(reg(s, 0x134), ==, 0x3fff);
    /* Frozen statistics do not disable health checking. */
    failure(s, 0, true);
    qtest_clock_step(s, CHECKED0_NS);
    g_assert_cmphex(reg(s, 0x134), ==, 0x3fff);
    failure(s, 0, false);
    qtest_clock_step(s, CHECKED0_NS); /* Pass breaks the failure streak. */
    reg(s, 0x128);
    wr(s, 0x134, 0);
    for (unsigned n = 0; n < 256; n++) {
        failure(s, 0, true);
        qtest_clock_step(s, CHECKED0_NS);
        g_assert_cmphex(reg(s, 0x110), ==, 0);
        failure(s, 0, false);
        qtest_clock_step(s, CHECKED0_NS);
        g_assert_cmphex(reg(s, 0x110), ==, 1);
        reg(s, 0x128);
    }
    /* At fail255, try509: the successful next trial cannot increment either. */
    g_assert_cmphex(reg(s, 0x134), ==, (255u << 14) | 509);
    g_assert_cmphex(reg(s, 0x104), ==, 1); /* No false fatal on cumulative fails. */
    wr(s, 0x134, 0);
    qtest_clock_step(s, CHECKED0_NS);
    g_assert_cmphex(reg(s, 0x134), ==, 1);
    qtest_quit(s);
}

static void test_seeded_health(void)
{
    uint32_t baseline[6], words[6];

    for (unsigned trial = 0; trial < 3; trial++) {
        QTestState *s = start(0);

        wr(s, 0x130, 25);
        wr(s, 0x138, trial == 2 ? 0xe : 0);
        wr(s, 0x12c, 1);
        qtest_clock_step(s, CHECKED25_NS);
        for (unsigned n = 0; n < 6; n++) {
            words[n] = reg(s, 0x114 + 4 * n);
        }
        if (trial == 0) {
            memcpy(baseline, words, sizeof(words));
        } else {
            g_assert_cmpmem(baseline, sizeof(baseline), words, sizeof(words));
        }
        qtest_quit(s);
    }
}

/*
 * measured-health needs executing cores, so this runs a RAM guest under TCG
 * rather than the qtest accelerator. Vectors at 0x20000000, then (Thumb):
 *   mov.w r0, #0xd0000000; ldr r0, [r0]      @ SIO CPUID
 *   ldr r1, mode; lsrs r1, r0; lsls r1, #31; beq spin
 *   sleep: wfi; b sleep
 *   spin: b spin
 *   mode: .word  @ bit n set: core n sleeps
 */
static void test_measured_health(void)
{
    static const struct {
        uint32_t sleepers, sample_count, debug;
        bool model, fails;
    } cases[] = {
        { 0, 25, 0, true, true },   /* Busy at 25: A2 measured, A4 inferred. */
        { 0, 26, 0, true, false },  /* Busy above 25: extrapolated pass. */
        { 3, 33, 0, true, true },   /* Quiet below 34: extrapolated fail. */
        { 3, 34, 0, true, false },
        { 2, 33, 0, true, false },  /* Core1 in WFI, core0 spinning. */
        { 1, 33, 0, true, false },  /* Any running core counts as busy. */
        { 3, 200, 0, true, false }, /* A conservative setting. */
        { 3, 25, 8, true, false },  /* Autocorrelation bypassed. */
        { 3, 25, 0, false, false }, /* The law is opt-in. */
    };
    const uint32_t code[] = { 0x4050f04f, 0x49036800, 0x07c940c1,
                              0xbf30d001, 0xe7fee7fd };
    uint8_t image[88];
    g_autofree char *path = NULL;
    int fd = g_file_open_tmp("rp2350-trng-XXXXXX.bin", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    stl_le_p(image, 0x20040000);
    for (unsigned n = 1; n < 16; n++) {
        stl_le_p(image + n * 4, 0x20000041); /* Reset and every handler. */
    }
    for (unsigned n = 0; n < G_N_ELEMENTS(code); n++) {
        stl_le_p(image + 64 + n * 4, code[n]);
    }
    for (unsigned n = 0; n < G_N_ELEMENTS(cases); n++) {
        gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
        QTestState *s;

        stl_le_p(image + 84, cases[n].sleepers);
        g_assert_true(g_file_set_contents(path, (char *)image, sizeof(image),
                                          NULL));
        s = qtest_initf("-machine rp2350 -accel tcg,thread=single "
                        "-icount shift=0,sleep=off -kernel %s "
                        "-global rp2350-trng.measured-health=%s",
                        path, cases[n].model ? "on" : "off");
        qtest_writel(s, 0x40023000, 0x2000000);
        wr(s, 0x130, cases[n].sample_count);
        wr(s, 0x138, cases[n].debug);
        wr(s, 0x12c, 1);
        /* Ends on a published block or on the fourth failed trial. */
        while (!reg(s, 0x110) && !(reg(s, 0x104) & 2)) {
            g_assert_cmpint(g_get_monotonic_time(), <, deadline);
            g_usleep(1000);
        }
        if (cases[n].fails) {
            g_assert_cmphex(reg(s, 0x110), ==, 0);
            g_assert_cmphex(reg(s, 0x104), ==, 2);
            g_assert_cmphex(reg(s, 0x134), ==, 4 | 4 << 14);
        } else {
            g_assert_cmphex(reg(s, 0x110), ==, 1);
            g_assert_cmphex(reg(s, 0x104), ==, 1);
            g_assert_cmphex(reg(s, 0x134), ==, cases[n].debug & 8 ? 0 : 1);
        }
        qtest_quit(s);
    }
    unlink(path);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp2350/trng/registers", test_registers);
    qtest_add_func("/rp2350/trng/health-irq", test_health_irq);
    qtest_add_func("/rp2350/trng/health", test_health);
    qtest_add_func("/rp2350/trng/bypass", test_bypass);
    qtest_add_func("/rp2350/trng/retry-gate-reset", test_retry_gate_reset);
    qtest_add_func("/rp2350/trng/statistics", test_statistics);
    qtest_add_func("/rp2350/trng/seeded-health", test_seeded_health);
    qtest_add_func("/rp2350/trng/measured-health", test_measured_health);
    return g_test_run();
}
