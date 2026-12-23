/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define PWM 0x400a8000u
#define IO 0x40028000u
#define PAD 0x40038000u
#define SLICE(n) (PWM + 20 * (n))

static QTestState *start(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    qtest_writel(s, 0x40023000, 0x10240); /* PWM, IO0 and PADS0. */
    return s;
}

static uint32_t pin(QTestState *s, unsigned n)
{
    g_autofree char *property = g_strdup_printf("pin-state%u", n);
    QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                        "{'path':'/machine/pads0','property':%s}}", property);
    uint32_t value = qdict_get_int(r, "return");

    qobject_unref(r);
    return value;
}

static void sys_150mhz(QTestState *s)
{
    qtest_writel(s, 0x4004800c, 3);
    qtest_writel(s, 0x40048000, 0xfabaa0);
    qtest_clock_step(s, 1000000);
    qtest_writel(s, 0x40023000, 0x4000);
    qtest_writel(s, 0x40050000, 1);
    qtest_writel(s, 0x40050008, 125);
    qtest_writel(s, 0x4005000c, 5 << 16 | 2 << 12);
    qtest_writel(s, 0x40050004, 0);
    qtest_clock_step(s, 100000); /* Accurate PLL lock: 600 periods, 50 us. */
    qtest_writel(s, 0x4001003c, 1);
    QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                        "{'path':'/machine/clocks/sys',"
                        "'property':'qtest-clock-period'}}");

    g_assert_cmpint(qdict_get_int(r, "return"), ==, 28633115306LL);
    qobject_unref(r);
}

static void test_registers(void)
{
    QTestState *s = start();

    /* Exact first retained fault is the CSR read, before any CSR write. */
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x50000480, 3); /* Secure privileged DMA channel0. */
    qtest_writel(s, 0x50000000, 0x400a8064);
    qtest_writel(s, 0x50000004, 0x20080000);
    qtest_writel(s, 0x50000008, 1);
    qtest_writel(s, 0x5000000c, 0x007e0009);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0x007e0009);
    g_assert_cmphex(qtest_readl(s, 0x20080000), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400a8064), ==, 0);
    for (unsigned n = 0; n < 12; n++) {
        uint32_t base = SLICE(n);

        g_assert_cmphex(qtest_readl(s, base + 4), ==, 16);
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 12), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 16), ==, 65535);
        qtest_writel(s, base + 4, 0xfffff035);
        g_assert_cmphex(qtest_readl(s, base + 4), ==, 0x35);
        qtest_writel(s, base + 0x2004, 0x82);
        qtest_writel(s, base + 0x3004, 0x21);
        qtest_writel(s, base + 0x1004, 0x14);
        g_assert_cmphex(qtest_readl(s, base + 4), ==, 0x82);
        qtest_writel(s, base + 8, 0xdead7135);
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0x7135);
        qtest_writel(s, base + 12, 0x24681357);
        g_assert_cmphex(qtest_readl(s, base + 12), ==, 0x24681357);
        qtest_writel(s, base + 16, 0xbeef8421);
        g_assert_cmphex(qtest_readl(s, base + 16), ==, 0x8421);
        qtest_writel(s, base + 4, 1); /* Forbidden INT=0/FRAC!=0. */
        g_assert_cmphex(qtest_readl(s, base + 4), ==, 0x82);
    }
    qtest_writel(s, PWM + 0xf0, 0xfffffa25);
    g_assert_cmphex(qtest_readl(s, PWM + 0xf0), ==, 0xa25);
    for (unsigned n = 0; n < 12; n++) {
        g_assert_cmphex(qtest_readl(s, SLICE(n)) & 1, ==, (0xa25 >> n) & 1);
    }
    qtest_writel(s, SLICE(5) + 0x3000, 1);
    g_assert_cmphex(qtest_readl(s, PWM + 0xf0), ==, 0xa05);
    qtest_writel(s, PWM + 0x30f0, 0xfff);
    qtest_system_reset(s);
    qtest_writel(s, 0x40023000, 0x10000);
    g_assert_cmphex(qtest_readl(s, SLICE(11) + 4), ==, 16);
    g_assert_cmphex(qtest_readl(s, PWM + 0xf0), ==, 0);
    qtest_quit(s);
}

static void test_xclk_buffering(void)
{
    QTestState *s = start();

    sys_150mhz(s);
    qtest_writel(s, IO + 8 * 11 + 4, 4);
    qtest_writel(s, PAD + 4 * 11 + 4, 0x16);
    qtest_writel(s, SLICE(5) + 16, 5);
    qtest_writel(s, SLICE(5) + 12, 3u << 16 | 1);
    qtest_writel(s, PWM + 0xf0, 1u << 5);
    g_assert_cmphex(pin(s, 11) & 3, ==, 3);
    qtest_clock_step(s, 19);
    g_assert_cmphex(pin(s, 11) & 3, ==, 3);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 3);
    g_assert_cmphex(pin(s, 11) & 3, ==, 2);
    qtest_writel(s, SLICE(5) + 12, 5u << 16); /* Buffered, not live. */
    qtest_writel(s, SLICE(5) + 16, 9);
    g_assert_cmphex(pin(s, 11) & 3, ==, 2);
    qtest_clock_step(s, 19);
    g_assert_cmphex(pin(s, 11) & 3, ==, 2);
    qtest_clock_step(s, 1); /* Old TOP wraps; new values become active. */
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 0);
    g_assert_cmphex(pin(s, 11) & 3, ==, 3);
    qtest_clock_step(s, 33);
    g_assert_cmphex(pin(s, 11) & 3, ==, 3);
    qtest_clock_step(s, 1);
    g_assert_cmphex(pin(s, 11) & 3, ==, 2);
    qtest_writel(s, PWM + 0xf0, 0);
    uint32_t frozen = qtest_readl(s, SLICE(5) + 8);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, frozen);
    qtest_writel(s, SLICE(5) + 12, 0); /* Stopped compare changes directly. */
    g_assert_cmphex(pin(s, 11) & 3, ==, 2);
    qtest_writel(s, SLICE(5) + 0x2000, 8); /* B inversion. */
    g_assert_cmphex(pin(s, 11) & 3, ==, 3);
    qtest_quit(s);
}

static void test_phase_divider(void)
{
    QTestState *s = start();

    sys_150mhz(s);
    qtest_writel(s, SLICE(0) + 4, 0x28); /* 2.5: two pulses in five clocks. */
    qtest_writel(s, SLICE(0), 1);
    qtest_clock_step(s, 33);
    g_assert_cmphex(qtest_readl(s, SLICE(0) + 8), ==, 1);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, SLICE(0) + 8), ==, 2);
    qtest_writel(s, SLICE(0) + 0x2000, 0x40); /* Retard next pulse. */
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, SLICE(0) + 8), ==, 2);
    g_assert_cmphex(qtest_readl(s, SLICE(0)) & 0x40, ==, 0);
    qtest_writel(s, SLICE(0) + 0x2000, 0x80); /* Next divider gap. */
    qtest_clock_step(s, 7);
    g_assert_cmphex(qtest_readl(s, SLICE(0)) & 0x80, ==, 0);
    g_assert_cmphex(qtest_readl(s, SLICE(0) + 8), ==, 3);
    qtest_writel(s, SLICE(0), 0);
    qtest_writel(s, SLICE(0) + 4, 0);
    qtest_writel(s, SLICE(0) + 8, 0);
    qtest_writel(s, SLICE(0), 1);
    qtest_clock_step(s, 1706);
    g_assert_cmphex(qtest_readl(s, SLICE(0) + 8), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, SLICE(0) + 8), ==, 1);
    qtest_writel(s, SLICE(0), 0);
    qtest_writel(s, SLICE(0) + 4, 16);
    qtest_writel(s, SLICE(0) + 8, 0);
    qtest_writel(s, SLICE(0) + 16, 2);
    qtest_writel(s, SLICE(0), 3);
    const unsigned counts[] = { 1, 2, 2, 1, 0, 0, 1 };
    int64_t epoch = qtest_clock_step(s, 1) - 1;
    for (unsigned n = 0; n < G_N_ELEMENTS(counts); n++) {
        int64_t target = epoch + ((n + 1) * 20 + 2) / 3;

        qtest_clock_set(s, target);
        g_assert_cmphex(qtest_readl(s, SLICE(0) + 8), ==, counts[n]);
    }
    qtest_quit(s);
}

static void test_phase_alias_controls(void)
{
    QTestState *s = start();

    sys_150mhz(s);
    qtest_writel(s, SLICE(0) + 4, 0x20);
    qtest_writel(s, SLICE(0), 1);
    qtest_writel(s, SLICE(0) + 0x3000, 0x80);
    g_assert_cmphex(qtest_readl(s, SLICE(0)), ==, 1);
    qtest_clock_step(s, 7);
    g_assert_cmphex(qtest_readl(s, SLICE(0) + 8), ==, 0);
    qtest_clock_step(s, 7);
    g_assert_cmphex(qtest_readl(s, SLICE(0) + 8), ==, 1);
    qtest_writel(s, SLICE(0) + 0x3000, 0xff);
    g_assert_cmphex(qtest_readl(s, SLICE(0)), ==, 0);
    qtest_writel(s, SLICE(0), 0x40); /* Pending while disabled. */
    qtest_writel(s, SLICE(0), 0); /* Zero cannot cancel SC. */
    g_assert_cmphex(qtest_readl(s, SLICE(0)), ==, 0x40);
    qtest_writel(s, SLICE(0), 1);
    qtest_clock_step(s, 14);
    g_assert_cmphex(qtest_readl(s, SLICE(0)), ==, 1);
    g_assert_cmphex(qtest_readl(s, SLICE(0) + 8), ==, 1);
    qtest_writel(s, SLICE(0) + 0x1000, 0x80);
    qtest_clock_step(s, 7);
    g_assert_cmphex(qtest_readl(s, SLICE(0)), ==, 1);
    g_assert_cmphex(qtest_readl(s, SLICE(0) + 8), ==, 2);
    qtest_quit(s);
}

static void test_routing_irq_inputs(void)
{
    QTestState *s = start();

    sys_150mhz(s);
    qtest_irq_intercept_in(s, "/machine/core0");
    for (unsigned n = 0; n < 12; n++) {
        qtest_writel(s, SLICE(n) + 16, 5);
        qtest_writel(s, SLICE(n) + 12, 4u << 16 | 2);
    }
    for (unsigned gpio = 0; gpio < 48; gpio++) {
        qtest_writel(s, IO + 8 * gpio + 4, 4);
        qtest_writel(s, PAD + 4 * gpio + 4, 0x16);
        g_assert_cmphex(pin(s, gpio) & 3, ==, 3);
    }
    for (unsigned active = 0; active < 12; active++) {
        for (unsigned n = 0; n < 12; n++) {
            qtest_writel(s, SLICE(n) + 12, n == active ? 0x10001 : 0);
        }
        for (unsigned gpio = 0; gpio < 48; gpio++) {
            unsigned slice = gpio < 32 ? (gpio / 2) % 8 :
                                        8 + ((gpio - 32) / 2) % 4;

            g_assert_cmphex(pin(s, gpio) & 3, ==, 2 | (slice == active));
        }
    }
    for (unsigned n = 0; n < 12; n++) {
        qtest_writel(s, SLICE(n) + 12, 4u << 16 | 2);
    }
    qtest_writel(s, PWM + 0xf8, 0xaaa);
    qtest_writel(s, PWM + 0x104, 0x555);
    qtest_writel(s, PWM + 0xf0, 0xfff);
    qtest_clock_step(s, 20); /* ctr=3: A low, B high. */
    for (unsigned gpio = 0; gpio < 48; gpio++) {
        g_assert_cmphex(pin(s, gpio) & 3, ==, (gpio & 1) ? 3 : 2);
    }
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, PWM + 0xf4), ==, 0xfff);
    g_assert_cmphex(qtest_readl(s, PWM + 0x100), ==, 0xaaa);
    g_assert_cmphex(qtest_readl(s, PWM + 0x10c), ==, 0x555);
    g_assert_true(qtest_get_irq(s, 8));
    g_assert_true(qtest_get_irq(s, 9));
    qtest_writel(s, PWM + 0xf4, 0xaaa);
    g_assert_false(qtest_get_irq(s, 8));
    g_assert_true(qtest_get_irq(s, 9));
    qtest_writel(s, PWM + 0xfc, 0x800);
    g_assert_true(qtest_get_irq(s, 8));
    qtest_writel(s, PWM + 0xf4, 0xfff);
    g_assert_true(qtest_get_irq(s, 8));
    qtest_writel(s, PWM + 0x30fc, 0x800);
    g_assert_false(qtest_get_irq(s, 8));
    qtest_writel(s, PWM + 0xf0, 0);
    qtest_writel(s, SLICE(5) + 8, 0);
    qtest_writel(s, SLICE(5), 0x21); /* Rising-edge B input. */
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 11, 1);
    qtest_writel(s, PAD + 48, 0x56);
    qtest_clock_step(s, 7);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 1);
    qtest_clock_step(s, 40);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 1);
    g_assert_cmphex(pin(s, 11) & 2, ==, 0); /* B does not drive in input mode. */
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 11, 0);
    qtest_clock_step(s, 7);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 11, 1);
    qtest_clock_step(s, 7);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 2);
    qtest_quit(s);
}

static void test_input_modes(void)
{
    QTestState *s = start();

    sys_150mhz(s);
    for (unsigned gpio = 11; gpio <= 27; gpio += 16) {
        qtest_writel(s, IO + 8 * gpio + 4, 4);
        qtest_writel(s, PAD + 4 * gpio + 4, 0x56);
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", gpio, 0);
    }
    qtest_writel(s, SLICE(5), 0x11); /* Level-gated, duplicate B pins OR. */
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 0);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 11, 1);
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 3);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 27, 1);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 11, 0);
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 6);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 27, 0);
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 6);
    qtest_writel(s, SLICE(5), 0x31); /* Falling, not rising or level. */
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 11, 1);
    qtest_clock_step(s, 7);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 6);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 11, 0);
    qtest_clock_step(s, 7);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 7);
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 7);
    qtest_writel(s, IO + 8 * 11 + 4, 4 | 3 << 16); /* INOVER high. */
    qtest_writel(s, SLICE(5), 0x11);
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 10);
    qtest_quit(s);
}

static void test_policy_clock_reset(void)
{
    QTestState *s = start();

    sys_150mhz(s);
    qtest_irq_intercept_in(s, "/machine/core1");
    qtest_writel(s, IO + 8 * 11 + 4, 4);
    qtest_writel(s, PAD + 48, 0x16);
    qtest_writel(s, SLICE(5) + 12, 3u << 16);
    g_assert_cmphex(pin(s, 11) & 3, ==, 3);
    qtest_writel(s, PAD + 48, 0x96); /* OD removes drive. */
    g_assert_cmphex(pin(s, 11) & 3, ==, 1);
    qtest_writel(s, PAD + 48, 0x116); /* ISO retains disabled drive. */
    g_assert_cmphex(pin(s, 11) & 3, ==, 1);
    qtest_writel(s, PAD + 48, 0x16);
    g_assert_cmphex(pin(s, 11) & 3, ==, 3);
    for (unsigned admitted = 0; admitted < 2; admitted++) {
        /* Real NS privileged DMA reads exercise checked-port admission. */
        qtest_writel(s, 0x4006008c, admitted ? 0xacce00fe : 0xacce00fc);
        qtest_writel(s, 0x40022000, 4);
        qtest_writel(s, 0x40023000, 4);
        qtest_writel(s, 0x500004a8, 1);
        qtest_writel(s, 0x20080004, 0xdeadbeef);
        qtest_writel(s, 0x50000280, SLICE(5) + 4);
        qtest_writel(s, 0x50000284, 0x20080004);
        qtest_writel(s, 0x50000288, 1);
        qtest_writel(s, 0x5000028c, 0x007f4009);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0x5000028c), ==,
                        admitted ? 0x007f4009 : 0xc07f4009);
        g_assert_cmphex(qtest_readl(s, 0x20080004), ==,
                        admitted ? 16 : 0xdeadbeef);
    }
    qtest_writel(s, 0x4006008c, 0xacce00fc);
    qtest_writel(s, 0x4006000c, 1u << 11); /* NS pin cannot select S PWM. */
    g_assert_cmphex(qtest_readl(s, IO + 92) & 31, ==, 31);
    qtest_writel(s, 0x4006008c, 0xacce00fe);
    g_assert_cmphex(qtest_readl(s, 0x4006008c), ==, 0xfe);
    qtest_writel(s, IO + 92, 4);
    g_assert_cmphex(pin(s, 11) & 3, ==, 3);
    qtest_writel(s, 0x4006008c, 0xacce00fc);
    g_assert_cmphex(qtest_readl(s, IO + 92) & 31, ==, 31);
    qtest_writel(s, SLICE(5), 1);
    qtest_clock_step(s, 7);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 1);
    qtest_writel(s, 0x400130ac, 1u << 25);
    qtest_clock_step(s, 100);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x40020008) & 0x10000, ==, 0);
    qtest_writel(s, 0x400120ac, 1u << 25);
    qtest_clock_step(s, 7);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 2);
    qtest_writel(s, PWM + 0xfc, 0x20);
    qtest_writel(s, PWM + 0x108, 0x40);
    g_assert_true(qtest_get_irq(s, 8));
    g_assert_true(qtest_get_irq(s, 9));
    qtest_writel(s, 0x40022000, 0x10000);
    g_assert_false(qtest_get_irq(s, 8));
    g_assert_false(qtest_get_irq(s, 9));
    qtest_clock_step(s, 100);
    qtest_writel(s, 0x40023000, 0x10000);
    g_assert_cmphex(qtest_readl(s, SLICE(5)), ==, 0);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 0);
    g_assert_cmphex(qtest_readl(s, PWM + 0x108), ==, 0);
    qtest_quit(s);
}

static uint64_t callbacks(QTestState *s)
{
    QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                        "{'path':'/machine/pwm','property':'timer-callbacks'}}");

    g_assert_true(qdict_haskey(r, "return"));
    uint64_t value = qdict_get_int(r, "return");

    qobject_unref(r);
    return value;
}

static void test_lazy_edges(void)
{
    QTestState *lazy = start(), *edges = start();
    QTestState *states[] = { lazy, edges };
    const unsigned samples[] = { 1, 6, 7, 19, 20, 21, 39, 40, 41, 103, 1001 };

    g_assert_cmpuint(callbacks(lazy), ==, 0);
    qtest_irq_intercept_out_named(edges, "/machine/pwm", "out");
    for (unsigned i = 0; i < 2; i++) {
        QTestState *s = states[i];

        sys_150mhz(s);
        qtest_writel(s, IO + 92, 4);
        qtest_writel(s, PAD + 48, 0x16);
        if (i) {
            qtest_set_irq_in(s, "/machine/pads0", "edge-demand", 11, 1);
        }
        qtest_writel(s, SLICE(5) + 16, 5);
        qtest_writel(s, SLICE(5) + 12, 3u << 16 | 1);
        qtest_writel(s, SLICE(5), 1);
    }
    unsigned previous = 0;
    for (unsigned i = 0; i < G_N_ELEMENTS(samples); i++) {
        for (unsigned j = 0; j < 2; j++) {
            qtest_clock_step(states[j], samples[i] - previous);
        }
        previous = samples[i];
        g_assert_cmpint(qtest_get_irq(edges, 11), ==, samples[i] % 40 < 20);
        g_assert_cmphex(pin(lazy, 11), ==, pin(edges, 11));
        g_assert_cmphex(qtest_readl(lazy, SLICE(5) + 8), ==,
                        qtest_readl(edges, SLICE(5) + 8));
        g_assert_cmphex(qtest_readl(lazy, PWM + 0xf4), ==,
                        qtest_readl(edges, PWM + 0xf4));
    }
    g_assert_cmpuint(callbacks(lazy), ==, 0);
    g_assert_cmpuint(callbacks(edges), >, 0);
    /* A compare above TOP is not constant when software writes CTR > TOP. */
    for (unsigned j = 0; j < 2; j++) {
        QTestState *s = states[j];

        qtest_writel(s, SLICE(5), 0);
        qtest_writel(s, SLICE(5) + 8, 0xffff);
        qtest_writel(s, SLICE(5) + 16, 0);
        qtest_writel(s, SLICE(5) + 12, 1u << 16);
        qtest_writel(s, SLICE(5), 1);
        qtest_clock_step(s, 7);
    }
    g_assert_true(qtest_get_irq(edges, 11));
    g_assert_cmphex(pin(lazy, 11), ==, pin(edges, 11));
    const unsigned dividers[] = { 0x28, 0x35, 0 };
    for (unsigned mode = 0; mode < 3; mode++) {
        for (unsigned j = 0; j < 2; j++) {
            QTestState *s = states[j];

            qtest_writel(s, SLICE(5), 0);
            qtest_writel(s, SLICE(5) + 8, 0);
            qtest_writel(s, SLICE(5) + 4, dividers[mode]);
            qtest_writel(s, SLICE(5) + 16, 7);
            qtest_writel(s, SLICE(5) + 12, 5u << 16 | 2);
            qtest_writel(s, SLICE(5), mode == 1 ? 3 : 1);
            qtest_clock_step(s, 13);
            qtest_writel(s, SLICE(5) + 12, 2u << 16 | 1);
            qtest_writel(s, SLICE(5) + 16, 3);
        }
        previous = 0;
        for (unsigned i = 0; i < G_N_ELEMENTS(samples); i++) {
            for (unsigned j = 0; j < 2; j++) {
                qtest_clock_step(states[j], samples[i] - previous);
            }
            previous = samples[i];
            g_assert_cmphex(pin(lazy, 11), ==, pin(edges, 11));
            g_assert_cmphex(qtest_readl(lazy, SLICE(5) + 8), ==,
                            qtest_readl(edges, SLICE(5) + 8));
        }
    }
    g_assert_cmpuint(callbacks(lazy), ==, 0);
    /* Duplicate GP27 keeps PWM5B subscribed after GP11 withdraws. */
    qtest_writel(edges, IO + 27 * 8 + 4, 4);
    qtest_set_irq_in(edges, "/machine/pads0", "edge-demand", 27, 1);
    qtest_set_irq_in(edges, "/machine/pads0", "edge-demand", 11, 0);
    uint64_t retained = callbacks(edges);
    qtest_clock_step(edges, 1000000);
    g_assert_cmpuint(callbacks(edges), >, retained);
    qtest_set_irq_in(edges, "/machine/pads0", "edge-demand", 27, 0);
    uint64_t stopped = callbacks(edges);
    qtest_clock_step(edges, 1000000);
    g_assert_cmpuint(callbacks(edges), ==, stopped);
    qtest_quit(edges);
    qtest_quit(lazy);
}

static void test_wrap_demand(void)
{
    QTestState *s = start();

    sys_150mhz(s);
    qtest_irq_intercept_in(s, "/machine/core0");
    qtest_writel(s, SLICE(5) + 16, 5);
    qtest_set_irq_in(s, "/machine/pwm", "wrap-demand", 5, 1);
    qtest_writel(s, SLICE(5), 1);
    qtest_clock_step(s, 400);
    g_assert_cmpuint(callbacks(s), ==, 10);
    g_assert_false(qtest_get_irq(s, 8));
    qtest_set_irq_in(s, "/machine/pwm", "wrap-demand", 5, 0);
    qtest_clock_step(s, 400);
    g_assert_cmpuint(callbacks(s), ==, 10);
    qtest_writel(s, PWM + 0xf4, 0x20);
    qtest_writel(s, PWM + 0xf8, 0x20);
    qtest_clock_step(s, 39);
    g_assert_false(qtest_get_irq(s, 8));
    qtest_clock_step(s, 1);
    g_assert_true(qtest_get_irq(s, 8));
    g_assert_cmpuint(callbacks(s), ==, 11);
    qtest_clock_step(s, 400);
    g_assert_cmpuint(callbacks(s), ==, 11);
    qtest_writel(s, PWM + 0xf8, 0);
    g_assert_false(qtest_get_irq(s, 8));
    qtest_clock_step(s, 1000000);
    g_assert_cmpuint(callbacks(s), ==, 11);
    g_assert_cmphex(qtest_readl(s, PWM + 0xf4), ==, 0x20);
    qtest_quit(s);
}

static void test_pending_advance(void)
{
    QTestState *s = start();

    sys_150mhz(s);
    qtest_writel(s, SLICE(5) + 4, 0x20);
    qtest_writel(s, SLICE(5) + 16, 5);
    qtest_writel(s, SLICE(5), 1);
    qtest_writel(s, SLICE(5) + 0x2000, 0x80);
    qtest_writel(s, SLICE(5) + 4, 0x10);
    qtest_clock_step(s, 1000000000);
    /* Q32 SYS period is just below 20/3ns: exactly 150M elapsed cycles. */
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 0);
    g_assert_cmphex(qtest_readl(s, SLICE(5)), ==, 0x81);
    g_assert_cmpuint(callbacks(s), ==, 0);
    qtest_quit(s);
}

static void test_direction_retention(void)
{
    QTestState *s = start();

    sys_150mhz(s);
    qtest_writel(s, SLICE(5) + 16, 3);
    qtest_writel(s, SLICE(5), 3);
    qtest_clock_step(s, 34); /* 0,1,2,3,3,2: now travelling down. */
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 2);
    qtest_writel(s, SLICE(5), 1);
    qtest_clock_step(s, 1000); /* Trailing-edge wraps do not change direction. */
    qtest_writel(s, SLICE(5), 0);
    qtest_writel(s, SLICE(5) + 8, 2);
    qtest_writel(s, SLICE(5), 3);
    qtest_clock_step(s, 7);
    g_assert_cmphex(qtest_readl(s, SLICE(5) + 8), ==, 1);
    qtest_quit(s);
}

static void test_pad_publications(void)
{
    QTestState *s = start();

    sys_150mhz(s);
    qtest_writel(s, IO + 92, 4);
    qtest_writel(s, PAD + 48, 0x16);
    qtest_writel(s, SLICE(5) + 16, 5);
    qtest_writel(s, SLICE(5) + 12, 3u << 16);
    qtest_writel(s, SLICE(5), 1);
    qtest_clock_step(s, 30);
    qtest_writel(s, 0xd0000018, 1); /* Unselected SIO republishes GPIOs. */
    g_assert_cmphex(pin(s, 11) & 3, ==, 2);
    qtest_clock_step(s, 40);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 11, 1);
    g_assert_cmphex(pin(s, 11) & 15, ==, 14); /* Low, driven, raw high/present. */
    qtest_clock_step(s, 20);
    qtest_set_irq_in(s, "/machine/pads0", "reset", 0, 1);
    g_assert_cmphex(pin(s, 11) & 15, ==, 15);
    qtest_set_irq_in(s, "/machine/pads0", "reset", 0, 0);
    qtest_quit(s);
}

static void test_config_valid(void)
{
    QTestState *s = start();

    qtest_irq_intercept_out_named(s, "/machine/pwm", "config-valid");
    sys_150mhz(s);
    for (unsigned i = 0; i < 12; i++) {
        qtest_writel(s, SLICE(i) + 16, 5);
        qtest_writel(s, SLICE(i) + 12, 6u << 16 | 1);
        g_assert_false(qtest_get_irq(s, 2 * i));
        qtest_writel(s, SLICE(i), 1);
        g_assert_true(qtest_get_irq(s, 2 * i));
        g_assert_false(qtest_get_irq(s, 2 * i + 1)); /* Full duty is constant. */
    }
    qtest_clock_step(s, 1000000);
    g_assert_cmpuint(callbacks(s), ==, 0);
    qtest_writel(s, PWM + 0xf0, 0);
    for (unsigned i = 0; i < 24; i++) {
        g_assert_false(qtest_get_irq(s, i));
    }
    qtest_writel(s, SLICE(5) + 12, 3u << 16);
    qtest_writel(s, SLICE(5), 0xd); /* Inversion does not affect validity. */
    g_assert_true(qtest_get_irq(s, 11));
    g_assert_false(qtest_get_irq(s, 10));
    qtest_writel(s, SLICE(5), 0x11); /* Gated/edge-driven modes are excluded. */
    g_assert_false(qtest_get_irq(s, 11));
    qtest_writel(s, SLICE(5), 3); /* Phase-correct is still free-running. */
    g_assert_true(qtest_get_irq(s, 11));
    qtest_writel(s, 0x400130ac, 1u << 25);
    g_assert_false(qtest_get_irq(s, 11));
    qtest_clock_step(s, 1000000);
    g_assert_cmpuint(callbacks(s), ==, 0);
    qtest_writel(s, 0x400120ac, 1u << 25);
    g_assert_true(qtest_get_irq(s, 11));
    qtest_set_irq_in(s, "/machine/pwm", "reset", 0, 1);
    g_assert_false(qtest_get_irq(s, 11));
    qtest_clock_step(s, 1000000);
    g_assert_cmpuint(callbacks(s), ==, 0);
    qtest_set_irq_in(s, "/machine/pwm", "reset", 0, 0);
    g_assert_false(qtest_get_irq(s, 11));
    qtest_writel(s, SLICE(5) + 16, 5);
    qtest_writel(s, SLICE(5) + 12, 3u << 16);
    qtest_writel(s, SLICE(5), 1);
    g_assert_true(qtest_get_irq(s, 11));
    qtest_quit(s);
}

static void test_config_latch(void)
{
    QTestState *s = start();

    qtest_irq_intercept_out_named(s, "/machine/pwm", "config-valid");
    sys_150mhz(s);
    qtest_writel(s, SLICE(5) + 16, 5);
    qtest_writel(s, SLICE(5), 1);
    qtest_clock_step(s, 7);
    qtest_writel(s, SLICE(5) + 12, 3u << 16);
    g_assert_false(qtest_get_irq(s, 11));
    qtest_clock_step(s, 32);
    g_assert_false(qtest_get_irq(s, 11));
    g_assert_cmpuint(callbacks(s), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_true(qtest_get_irq(s, 11)); /* No read/query caused the rise. */
    g_assert_cmpuint(callbacks(s), ==, 1);
    qtest_clock_step(s, 1000000);
    g_assert_cmpuint(callbacks(s), ==, 1);
    qtest_writel(s, SLICE(5) + 12, 2u << 16); /* Valid-to-valid: no timer. */
    qtest_clock_step(s, 1000000);
    g_assert_true(qtest_get_irq(s, 11));
    g_assert_cmpuint(callbacks(s), ==, 1);
    qtest_writel(s, SLICE(5) + 16, 0); /* TOP latch makes B constant. */
    qtest_clock_step(s, 39);
    g_assert_true(qtest_get_irq(s, 11));
    qtest_clock_step(s, 1);
    g_assert_false(qtest_get_irq(s, 11));
    g_assert_cmpuint(callbacks(s), ==, 2);
    qtest_clock_step(s, 1000000);
    g_assert_cmpuint(callbacks(s), ==, 2);
    qtest_writel(s, SLICE(5), 0);
    qtest_writel(s, SLICE(5) + 16, 5);
    qtest_writel(s, SLICE(5) + 12, 0);
    qtest_writel(s, SLICE(5) + 8, 0);
    qtest_writel(s, SLICE(5), 3);
    qtest_writel(s, SLICE(5) + 12, 1); /* A rises at 0-to-0, not TOP. */
    qtest_clock_step(s, 79);
    g_assert_false(qtest_get_irq(s, 10));
    qtest_clock_step(s, 1);
    g_assert_true(qtest_get_irq(s, 10));
    g_assert_cmpuint(callbacks(s), ==, 3);
    qtest_writel(s, SLICE(5) + 12, 0);
    qtest_writel(s, SLICE(5), 0); /* Cancel pending timer; invalidate now. */
    g_assert_false(qtest_get_irq(s, 10));
    qtest_clock_step(s, 1000000);
    g_assert_cmpuint(callbacks(s), ==, 3);
    qtest_writel(s, SLICE(5) + 8, 0);
    qtest_writel(s, SLICE(5), 1);
    qtest_clock_step(s, 7);
    qtest_writel(s, SLICE(5) + 12, 3u << 16);
    qtest_writel(s, 0x400130ac, 1u << 25); /* Pending latch, clock removed. */
    qtest_clock_step(s, 1000000);
    g_assert_false(qtest_get_irq(s, 11));
    g_assert_cmpuint(callbacks(s), ==, 3);
    qtest_writel(s, 0x400120ac, 1u << 25);
    qtest_clock_step(s, 33); /* Four restored SYS edges: not at wrap yet. */
    g_assert_false(qtest_get_irq(s, 11));
    qtest_clock_step(s, 1); /* Five edges, remaining counts1..5->0. */
    g_assert_true(qtest_get_irq(s, 11));
    g_assert_cmpuint(callbacks(s), ==, 4);
    qtest_writel(s, SLICE(5) + 12, 0);
    qtest_set_irq_in(s, "/machine/pwm", "reset", 0, 1);
    g_assert_false(qtest_get_irq(s, 11));
    qtest_clock_step(s, 1000000);
    g_assert_cmpuint(callbacks(s), ==, 4);
    qtest_set_irq_in(s, "/machine/pwm", "reset", 0, 0);
    qtest_clock_step(s, 1000000);
    g_assert_false(qtest_get_irq(s, 11));
    g_assert_cmpuint(callbacks(s), ==, 4);
    qtest_quit(s);
}

static void test_config_phase_requests(void)
{
    const unsigned requests[] = { 0x80, 0x40, 0x80 };
    const unsigned deadlines[] = { 67, 94, 7 }; /* 10/14/1 SYS edges. */

    for (unsigned i = 0; i < G_N_ELEMENTS(requests); i++) {
        QTestState *s = start();

        qtest_irq_intercept_out_named(s, "/machine/pwm", "config-valid");
        sys_150mhz(s);
        qtest_writel(s, SLICE(5) + 4, i == 2 ? 0x11 : 0x20);
        qtest_writel(s, SLICE(5) + 16, 5);
        qtest_writel(s, SLICE(5), 1);
        if (i == 2) {
            qtest_clock_step(s, 7); /* Fractional accumulator16, no count yet. */
            qtest_writel(s, SLICE(5) + 8, 5); /* Ordinary wrap precedes ADV gap. */
        }
        qtest_writel(s, SLICE(5) + 12, 3u << 16);
        qtest_writel(s, SLICE(5) + 0x2000, requests[i]);
        qtest_clock_step(s, deadlines[i] - 1);
        g_assert_false(qtest_get_irq(s, 11));
        g_assert_cmpuint(callbacks(s), ==, 0);
        qtest_clock_step(s, 1);
        g_assert_true(qtest_get_irq(s, 11));
        g_assert_cmpuint(callbacks(s), ==, 1);
        qtest_clock_step(s, 1000000);
        g_assert_cmpuint(callbacks(s), ==, 1);
        g_assert_cmphex(qtest_readl(s, SLICE(5)) & 0xc0, ==, 0);
        qtest_quit(s);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp2350/pwm/registers", test_registers);
    qtest_add_func("/rp2350/pwm/xclk-buffering", test_xclk_buffering);
    qtest_add_func("/rp2350/pwm/phase-divider", test_phase_divider);
    qtest_add_func("/rp2350/pwm/phase-alias-controls", test_phase_alias_controls);
    qtest_add_func("/rp2350/pwm/routing-irq-inputs", test_routing_irq_inputs);
    qtest_add_func("/rp2350/pwm/input-modes", test_input_modes);
    qtest_add_func("/rp2350/pwm/policy-clock-reset", test_policy_clock_reset);
    qtest_add_func("/rp2350/pwm/lazy-edges", test_lazy_edges);
    qtest_add_func("/rp2350/pwm/wrap-demand", test_wrap_demand);
    qtest_add_func("/rp2350/pwm/pending-advance", test_pending_advance);
    qtest_add_func("/rp2350/pwm/direction-retention", test_direction_retention);
    qtest_add_func("/rp2350/pwm/pad-publications", test_pad_publications);
    qtest_add_func("/rp2350/pwm/config-valid", test_config_valid);
    qtest_add_func("/rp2350/pwm/config-latch", test_config_latch);
    qtest_add_func("/rp2350/pwm/config-phase-requests", test_config_phase_requests);
    return g_test_run();
}
