/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Exercise DMA through the public machine profile switch. */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define DMA 0x50000000u
#define PIO 0x50200000u
#define SRC 0x20080000u
#define DST 0x20081000u
#define PERMANENT 0x007e0059u

static QTestState *start(const char *mode)
{
    g_test_message("machine quick-mode=%s",
                   mode ? mode : "omitted-accurate");
    return qtest_initf("-machine rp2350%s%s",
                       mode ? ",quick-mode=" : "",
                       mode ? mode : "");
}

static void program(QTestState *s, unsigned ch, uint32_t src, uint32_t dst,
                    unsigned count, uint32_t ctrl)
{
    qtest_writel(s, DMA + 64 * ch, src);
    qtest_writel(s, DMA + 64 * ch + 4, dst);
    qtest_writel(s, DMA + 64 * ch + 8, count);
    qtest_writel(s, DMA + 64 * ch + 12, ctrl);
}

static void test_timing(gconstpointer mode)
{
    QTestState *s = start(mode);
    bool quick = mode && !strcmp(mode, "on");

    qtest_writel(s, 0x40023000, 4);
    for (unsigned i = 0; i < 130; i++) {
        qtest_writel(s, SRC + 4 * i, 0x36a951c7 ^ (i * 0x10203));
        qtest_writel(s, DST + 4 * i, 0xdeadbeef);
    }
    qtest_irq_intercept_out_named(s, "/machine/dma", "sysbus-irq");
    qtest_writel(s, DMA + 0x404, 1);
    program(s, 0, SRC, DST, 130, PERMANENT);
    qtest_clock_step(s, 1); /* QTest forbids zero-length clock advances. */
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, quick ? 2 : 130);
    g_assert_false(qtest_get_irq(s, 0));
    qtest_clock_step(s, 1);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, quick ? 0 : 130);
    qtest_clock_step(s, 1);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, quick ? 0 : 130);
    if (!quick) {
        qtest_clock_step(s, 1000000);
    }
    for (unsigned i = 0; i < 130; i++) {
        g_assert_cmphex(qtest_readl(s, DST + 4 * i), ==,
                        0x36a951c7 ^ (i * 0x10203));
    }
    g_assert_cmphex(qtest_readl(s, DMA), ==, SRC + 520);
    g_assert_cmphex(qtest_readl(s, DMA + 4), ==, DST + 520);
    g_assert_cmphex(qtest_readl(s, DMA + 12), ==, PERMANENT);
    g_assert_true(qtest_get_irq(s, 0));
    qtest_writel(s, DMA + 0x400, 1);
    g_assert_false(qtest_get_irq(s, 0));
    QDict *r = qtest_qmp(s, "{'execute':'qom-set','arguments':"
                        "{'path':'/machine/dma','property':'quick-mode',"
                        "'value':true}}");
    g_assert_true(qdict_haskey(r, "error"));
    qobject_unref(r);
    qtest_quit(s);
}

static void force(QTestState *s, uint16_t insn)
{
    qtest_writel(s, PIO + 0xd8, insn);
    qtest_clock_step(s, 1000);
}

static void test_dreq(gconstpointer mode)
{
    QTestState *s = start(mode);

    qtest_writel(s, 0x40023000, 0x804);
    qtest_writel(s, DST, 0x95e3a76c);
    qtest_writel(s, DST + 4, 0x4c7ba192);
    program(s, 0, PIO + 0x20, DST, 2, (4u << 17) | 0x49);
    qtest_clock_step(s, 10000); /* RX0 empty: no invented request/data. */
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 2);
    g_assert_cmphex(qtest_readl(s, DMA + 12), ==, (4u << 17) | 0x04000049);
    g_assert_cmphex(qtest_readl(s, DST), ==, 0x95e3a76c);
    qtest_writel(s, PIO + 0x10, 0xb62d84a1);
    force(s, 0x80a0); /* PULL */
    force(s, 0xa0c7); /* MOV ISR,OSR */
    force(s, 0x8020); /* PUSH */
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 1);
    g_assert_cmphex(qtest_readl(s, DST), ==, 0xb62d84a1);
    g_assert_cmphex(qtest_readl(s, DST + 4), ==, 0x4c7ba192);
    g_assert_cmphex(qtest_readl(s, PIO + 0xc), ==, 0);
    qtest_clock_step(s, 10000);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 1);
    qtest_writel(s, PIO + 0x10, 0x713ce592);
    force(s, 0x80a0);
    force(s, 0xa0c7);
    force(s, 0x8020);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 0);
    g_assert_cmphex(qtest_readl(s, DST + 4), ==, 0x713ce592);
    g_assert_cmphex(qtest_readl(s, DMA + 0x400), ==, 1);
    /* Five TX words through a four-word FIFO: genuine backpressure. */
    for (unsigned i = 0; i < 5; i++) {
        qtest_writel(s, SRC + 4 * i, 0x48c17a95 ^ (i * 0x1973));
    }
    program(s, 0, SRC, PIO + 0x10, 5, 0x19);
    qtest_clock_step(s, 10000);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 1);
    g_assert_cmphex(qtest_readl(s, PIO + 0xc), ==, 4);
    for (unsigned i = 0; i < 5; i++) {
        force(s, 0x80a0);
        force(s, 0xa0c7);
        force(s, 0x8020);
        g_assert_cmphex(qtest_readl(s, PIO + 0x20), ==,
                        0x48c17a95 ^ (i * 0x1973));
    }
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 0);
    g_assert_cmphex(qtest_readl(s, PIO + 0xc), ==, 0);
    qtest_quit(s);
}

static void test_lifecycle(gconstpointer mode)
{
    QTestState *s = start(mode);
    bool quick = !strcmp(mode, "on");

    qtest_writel(s, 0x40023000, 4);
    /* Cyclic chains are allowed, but each same-time slice must be finite. */
    program(s, 1, SRC + 0x400, DST + 0x400, 1, PERMANENT & ~1u);
    qtest_writel(s, DMA + 80, PERMANENT); /* EN via non-trigger alias. */
    program(s, 0, SRC, DST, 1, PERMANENT | (1u << 13));
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, DMA), ==, SRC + (quick ? 256 : 0));
    g_assert_cmphex(qtest_readl(s, DMA + 64), ==,
                    SRC + 0x400 + (quick ? 256 : 0));
    qtest_writel(s, DMA + 0x464, 3); /* Abort both without stale retrigger. */
    uint32_t read = qtest_readl(s, DMA);

    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, DMA), ==, read);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 0);
    g_assert_cmpuint(qtest_readl(s, DMA + 72), ==, 0);
    /* Paused EN, then reset from a real DMA write: no stale completion. */
    program(s, 0, SRC, DST, 100, PERMANENT);
    qtest_writel(s, DMA + 16, PERMANENT & ~1u);
    /* The first quick slice may finish before the next host MMIO command. */
    unsigned paused = qtest_readl(s, DMA + 8);

    g_assert_cmpuint(paused, >, 0);
    g_assert_cmpuint(paused, <=, 100);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, paused);
    qtest_writel(s, DMA + 0x464, 1);
    qtest_writel(s, SRC, 4);
    program(s, 0, SRC, 0x40022000, 1, 0x007e0009);
    qtest_clock_step(s, 1000);
    qtest_writel(s, 0x40023000, 4);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 0);
    g_assert_cmphex(qtest_readl(s, DMA + 12), ==, 0);
    g_assert_cmphex(qtest_readl(s, DMA + 0x400), ==, 0);
    /* Fractional timer credits cannot be invented by quick scheduling. */
    qtest_writel(s, DST, 0x49c72d81);
    program(s, 0, SRC, DST, 1, (59u << 17) | 9);
    qtest_clock_step(s, 10000);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 1);
    g_assert_cmphex(qtest_readl(s, DST), ==, 0x49c72d81);
    qtest_writel(s, DMA + 0x440, 0x00010007);
    qtest_clock_step(s, 1);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 1);
    qtest_clock_step(s, 10000);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 0);
    g_assert_cmphex(qtest_readl(s, DST), ==, 4);
    /* Chaining must not escalate NSU0 into the armed SP1 channel. */
    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, DST + 0x400, 0x651b8ca3);
    qtest_writel(s, SRC + 0x400, 0x927d53e1);
    qtest_writel(s, DMA + 0x480, 0);
    program(s, 1, SRC + 0x400, DST + 0x400, 1, PERMANENT & ~1u);
    qtest_writel(s, DMA + 80, PERMANENT);
    program(s, 0, SRC, DST, 1, PERMANENT | (1u << 13));
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, DST), ==, 4);
    g_assert_cmphex(qtest_readl(s, DST + 0x400), ==, 0x651b8ca3);
    g_assert_cmphex(qtest_readl(s, DMA + 76), ==, PERMANENT);
    /* Reset/retrigger cannot renew a same-time slice, even across repeats. */
    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    qtest_clock_step(s, 1);
    qtest_writel(s, SRC, 0xb782ac19);
    program(s, 0, SRC, DST, 130, PERMANENT);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, quick ? 66 : 130);
    for (unsigned i = 0; i < 3; i++) {
        qtest_writel(s, 0x40022000, 4);
        qtest_writel(s, 0x40023000, 4);
        qtest_writel(s, DST, 0x916db3e5);
        program(s, 0, SRC, DST, 1, PERMANENT);
        g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 1);
        g_assert_cmphex(qtest_readl(s, DST), ==, 0x916db3e5);
    }
    qtest_clock_step(s, quick ? 1 : 1000);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 0);
    g_assert_cmphex(qtest_readl(s, DST), ==, 0xb782ac19);
    qtest_quit(s);
}

static void test_live_policy(gconstpointer mode)
{
    g_test_message("machine source-policy quick-mode=%s",
                   (const char *)mode);
    QTestState *s = qtest_initf("-machine rp2350,"
        "dma-request-fixture=on,quick-mode=%s",
        (const char *)mode);
    const uint32_t rx = 0x5f000000, ctrl = (4u << 17) | 0x49;

    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, DST, 0x9817c5e2);
    program(s, 0, rx, DST, 2, ctrl & ~1u);
    qtest_writel(s, rx + 4, 0x2f6ba095);
    qtest_writel(s, rx + 4, 0xc5821d4b);
    qtest_writel(s, rx + 8, 1);
    qtest_writel(s, rx + 20, 0xf0); /* Revoke while EN is still clear. */
    qtest_writel(s, DMA + 12, ctrl);
    qtest_clock_step(s, 10000);
    g_assert_cmpuint(qtest_readl(s, DMA + 0x800), ==, 1);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 2);
    g_assert_cmpuint(qtest_readl(s, rx + 4), ==, 2);
    g_assert_cmphex(qtest_readl(s, DST), ==, 0x9817c5e2);
    qtest_writel(s, rx + 20, 0xff);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, DST), ==, 0x2f6ba095);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 1);
    g_assert_cmpuint(qtest_readl(s, DMA + 0x800), ==, 0);
    qtest_writel(s, rx + 8, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, DST + 4), ==, 0xc5821d4b);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 0);
    for (unsigned level = 0; level < 4; level++) {
        qtest_writel(s, 0x40022000, 4);
        qtest_writel(s, 0x40023000, 4);
        qtest_writel(s, rx + 20, 0xfc);
        qtest_writel(s, DMA + 0x480, level);
        program(s, 0, rx, DST, 1, ctrl & ~1u);
        qtest_writel(s, rx + 4, 0x61b798e3 ^ level);
        qtest_writel(s, rx + 8, 1);
        /* EN clear makes this credit observation valid in either profile. */
        g_assert_cmpuint(qtest_readl(s, DMA + 0x800), ==, level >= 2);
        qtest_writel(s, DMA + 12, ctrl);
        qtest_clock_step(s, 1000);
        g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, level < 2);
        if (level < 2) {
            qtest_writel(s, rx + 20, 0xff);
            qtest_writel(s, rx + 8, 1);
            qtest_clock_step(s, 1000);
        }
        g_assert_cmphex(qtest_readl(s, DST), ==, 0x61b798e3 ^ level);
    }
    qtest_quit(s);
}

static void test_policy(gconstpointer mode)
{
    QTestState *s = start(mode);
    static const uint8_t access[] = { 0xff, 0xfe, 0xfc, 0xf8 };

    for (unsigned level = 0; level < 4; level++) {
        for (unsigned minimum = 0; minimum < 4; minimum++) {
            for (unsigned write = 0; write < 2; write++) {
                uint32_t error = level < minimum ?
                                 (write ? 0xa0000000 : 0xc0000000) : 0;

                qtest_writel(s, 0x40022000, 4);
                qtest_writel(s, 0x40023000, 4);
                qtest_writel(s, 0x4006003c, 0xacce00ff);
                qtest_writel(s, 0x40060040, 0xacce00ff);
                qtest_writel(s, SRC, 0x7326a9e1);
                qtest_writel(s, DST, 0x4c8fb052);
                qtest_writel(s, write ? 0x40060040 : 0x4006003c,
                              0xacce0000 | access[minimum]);
                qtest_writel(s, DMA + 0x480, level);
                program(s, 0, SRC, DST, 1, PERMANENT | (1u << 23));
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, DMA + 12), ==,
                                (PERMANENT | (1u << 23)) | error);
                g_assert_cmphex(qtest_readl(s, DST), ==,
                                error ? 0x4c8fb052 : 0x7326a9e1);
                g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, !!error);
                g_assert_cmpuint(qtest_readl(s, DMA + 0x400), ==, !!error);
            }
        }
    }
    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x4006003c, 0xacce00bf); /* CPU yes, DMA master no. */
    qtest_writel(s, 0x40060040, 0xacce00ff);
    program(s, 0, SRC, DST, 1, PERMANENT);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, DMA + 12), ==, PERMANENT | 0xc0000000);
    g_assert_cmphex(qtest_readl(s, DST), ==, 0x7326a9e1);
    /* MPU crossing must be checked on each beat, including within a batch. */
    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x4006003c, 0xacce00ff);
    qtest_writel(s, DST + 0x1c, 0x12345678);
    qtest_writel(s, DST + 0x20, 0x91a7b5c3);
    qtest_writel(s, DMA + 0x480, 0); /* NSU. */
    qtest_writel(s, DMA + 0x500, 6); /* Unmatched requires SP. */
    qtest_writel(s, DMA + 0x504, SRC);
    qtest_writel(s, DMA + 0x508, SRC | 1);
    qtest_writel(s, DMA + 0x50c, DST);
    qtest_writel(s, DMA + 0x510, DST | 1);
    program(s, 0, SRC, DST + 0x1c, 2, PERMANENT);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, DST + 0x1c), ==, 0x7326a9e1);
    g_assert_cmphex(qtest_readl(s, DST + 0x20), ==, 0x91a7b5c3);
    g_assert_cmphex(qtest_readl(s, DMA + 12), ==, PERMANENT | 0xa0000000);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, 1);
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_data_func("/rp2350-dma-quick/omitted/timing", NULL, test_timing);
    for (unsigned i = 0; i < 2; i++) {
        const char *mode = i ? "on" : "off";
        g_autofree char *timing = g_strdup_printf("/rp2350-dma-quick/%s/timing",
                                                  mode);
        g_autofree char *dreq = g_strdup_printf(
            "/rp2350-dma-quick/%s/dreq", mode);
        g_autofree char *policy = g_strdup_printf("/rp2350-dma-quick/%s/policy",
                                                  mode);
        g_autofree char *lifecycle = g_strdup_printf(
            "/rp2350-dma-quick/%s/lifecycle", mode);
        g_autofree char *live = g_strdup_printf(
            "/rp2350-dma-quick/%s/live-policy", mode);

        qtest_add_data_func(timing, mode, test_timing);
        qtest_add_data_func(dreq, mode, test_dreq);
        qtest_add_data_func(policy, mode, test_policy);
        qtest_add_data_func(lifecycle, mode, test_lifecycle);
        qtest_add_data_func(live, mode, test_live_policy);
    }
    return g_test_run();
}
