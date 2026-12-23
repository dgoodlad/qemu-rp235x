/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"

#define IO 0x40028000u
#define RAW 0x230u
#define ENABLE(d) (0x248u + (d) * 0x48u)
#define FORCE(d) (ENABLE(d) + 0x18u)
#define STATUS(d) (ENABLE(d) + 0x30u)

static QTestState *irq_start(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    qtest_writel(s, 0x40023000, 0x240);
    g_assert_cmphex(qtest_readl(s, IO + RAW), ==, 0x11111111);
    qtest_irq_intercept_out_named(s, "/machine/io0", "irq");
    return s;
}

static void input(QTestState *s, unsigned pin, bool value)
{
    qtest_set_irq_in(s, "/machine/io0", "pad-input", pin, value);
}

static void test_events(void)
{
    QTestState *s = irq_start();

    for (unsigned pin = 0; pin < 48; pin++) {
        unsigned word = pin / 8, shift = 4 * (pin % 8);
        uint32_t raw = IO + RAW + 4 * word;

        g_assert_cmphex(qtest_readl(s, raw), ==, 0x11111111);
        for (unsigned d = 0; d < 3; d++) {
            uint32_t en = IO + ENABLE(d) + 4 * word;
            uint32_t force = IO + FORCE(d) + 4 * word;
            uint32_t status = IO + STATUS(d) + 4 * word;
            uint32_t summary = IO + 0x200 + 16 * d + 4 * (pin / 32);

            /* Rising edge latched even before its destination is enabled. */
            input(s, pin, true);
            g_assert_cmphex((qtest_readl(s, raw) >> shift) & 15, ==, 10);
            g_assert_false(qtest_get_irq(s, 2 * d));
            qtest_writel(s, en, 8u << shift);
            g_assert_cmphex(qtest_readl(s, status), ==, 8u << shift);
            g_assert_cmphex(qtest_readl(s, summary), ==, 1u << (pin % 32));
            for (unsigned peer = 0; peer < 3; peer++) {
                g_assert_cmpint(qtest_get_irq(s, 2 * peer), ==, peer == d);
                g_assert_false(qtest_get_irq(s, 2 * peer + 1));
            }
            input(s, pin, false);
            g_assert_cmphex((qtest_readl(s, raw) >> shift) & 15, ==, 13);
            qtest_writel(s, raw, 8u << shift); /* Do not clear falling. */
            g_assert_cmphex((qtest_readl(s, raw) >> shift) & 15, ==, 5);
            g_assert_false(qtest_get_irq(s, 2 * d));
            input(s, pin, false); /* Repeated low is not another edge. */
            qtest_writel(s, raw, 4u << shift);
            g_assert_cmphex(qtest_readl(s, raw), ==, 0x11111111);
            input(s, pin, false);
            g_assert_cmphex(qtest_readl(s, raw), ==, 0x11111111);
            qtest_writel(s, en, 1u << shift); /* Live low cannot be W1C. */
            qtest_writel(s, raw, 15u << shift);
            g_assert_true(qtest_get_irq(s, 2 * d));
            input(s, pin, true);
            g_assert_false(qtest_get_irq(s, 2 * d));
            qtest_writel(s, en, 0);
            qtest_writel(s, force + 0x2000, 4u << shift);
            qtest_writel(s, raw, 15u << shift);
            g_assert_cmphex(qtest_readl(s, status), ==, 4u << shift);
            qtest_writel(s, status, UINT32_MAX); /* RO. */
            g_assert_cmphex(qtest_readl(s, status), ==, 4u << shift);
            qtest_writel(s, force + 0x1000, 12u << shift);
            g_assert_cmphex(qtest_readl(s, force), ==, 8u << shift);
            qtest_writel(s, force + 0x3000, 8u << shift);
            g_assert_false(qtest_get_irq(s, 2 * d));
            qtest_writel(s, en + 0x2000, 3u << shift);
            qtest_writel(s, en + 0x1000, 1u << shift);
            g_assert_cmphex(qtest_readl(s, en), ==, 2u << shift);
            g_assert_true(qtest_get_irq(s, 2 * d));
            qtest_writel(s, en + 0x3000, 2u << shift);
            input(s, pin, false);
            qtest_writel(s, raw, 15u << shift);
            g_assert_cmphex(qtest_readl(s, summary), ==, 0);
        }
    }
    /* Two words pending: acknowledging one must not drop the other. */
    qtest_writel(s, IO + ENABLE(0), 0x80000000);
    qtest_writel(s, IO + ENABLE(0) + 4, 8);
    for (unsigned alias = 0; alias < 4; alias++) {
        input(s, 7, true);
        input(s, 8, true);
        g_assert_cmphex(qtest_readl(s, IO + 0x200), ==, 0x180);
        qtest_writel(s, IO + 0x200, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, IO + 0x200), ==, 0x180);
        qtest_writel(s, IO + RAW + alias * 0x1000, 0x80000000);
        g_assert_true(qtest_get_irq(s, 0));
        g_assert_cmphex(qtest_readl(s, IO + 0x200), ==, 0x100);
        qtest_writel(s, IO + RAW + 4 + alias * 0x1000, 8);
        g_assert_false(qtest_get_irq(s, 0));
        input(s, 7, false);
        input(s, 8, false);
        qtest_writel(s, IO + RAW, UINT32_MAX);
        qtest_writel(s, IO + RAW + 4, UINT32_MAX);
    }
    qtest_quit(s);
}

static void test_pad_override(void)
{
    QTestState *s = irq_start();
    const unsigned truth[4][2] = { {0, 1}, {1, 0}, {0, 0}, {1, 1} };
    uint32_t ctrl = IO + 29 * 8 + 4;
    uint32_t raw = IO + RAW + 12;

    /* The touch producer supplies high explicitly, not through a pull-up. */
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 29, 1);
    g_assert_cmphex(qtest_readl(s, raw), ==, 0x11111111);
    qtest_writel(s, 0x40038078, 0x56); /* GPIO29: IE, transparent. */
    g_assert_cmphex((qtest_readl(s, raw) >> 20) & 15, ==, 10);
    qtest_writel(s, raw, 0xc00000);
    qtest_writel(s, IO + ENABLE(0) + 12, 0x400000);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 29, 0);
    g_assert_true(qtest_get_irq(s, 0));
    qtest_writel(s, raw, 0x400000);
    g_assert_false(qtest_get_irq(s, 0));
    for (unsigned over = 0; over < 4; over++) {
        for (unsigned level = 0; level < 2; level++) {
            qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 29, level);
            qtest_writel(s, ctrl, 31 | (over << 28) | (3 << 16));
            g_assert_cmphex(qtest_readl(s, ctrl), ==,
                            31 | (over << 28) | (3 << 16));
            g_assert_cmphex((qtest_readl(s, ctrl - 4) >> 26) & 1, ==,
                            truth[over][level]);
            g_assert_cmphex((qtest_readl(s, raw) >> 20) & 3, ==,
                            truth[over][level] ? 2 : 1);
        }
    }
    /* Changing IRQOVER, unlike INOVER, produces edges on its path. */
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 29, 0);
    qtest_writel(s, ctrl, 31);
    qtest_writel(s, raw, 0xc00000);
    qtest_writel(s, ctrl, 31 | (3 << 16));
    g_assert_cmphex((qtest_readl(s, raw) >> 20) & 15, ==, 1);
    qtest_writel(s, ctrl + 0x2000, 3u << 28);
    g_assert_cmphex((qtest_readl(s, raw) >> 20) & 15, ==, 10);
    qtest_writel(s, ctrl + 0x3000, 1u << 28);
    g_assert_cmphex((qtest_readl(s, raw) >> 20) & 15, ==, 13);
    qtest_quit(s);
}

/* A genuine non-secure privileged DMA transaction, not a debugger alias. */
static uint32_t ns_word(QTestState *s, uint32_t addr, bool write, uint32_t value)
{
    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x500004a8, 1); /* Channel10 NSP. */
    qtest_writel(s, 0x20080004, value);
    qtest_writel(s, 0x50000280, write ? 0x20080004 : addr);
    qtest_writel(s, 0x50000284, write ? addr : 0x20080004);
    qtest_writel(s, 0x50000288, 1);
    qtest_writel(s, 0x5000028c, 0x007f4009);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x5000028c), ==, 0x007f4009);
    return qtest_readl(s, 0x20080004);
}

static void test_security(void)
{
    QTestState *s = irq_start();

    qtest_writel(s, 0x40060068, 0xacce00ff); /* Admit NSP IO bus access. */
    for (unsigned word = 0; word < 6; word++) {
        unsigned pin = 8 * word + 5;
        uint32_t ns = 0x00f00000, secure = 0x0000000f;
        uint32_t raw = IO + RAW + 4 * word;

        qtest_writel(s, 0x4006000c + 4 * (pin / 32), 1u << (pin % 32));
        for (unsigned d = 0; d < 3; d++) {
            uint32_t en = IO + ENABLE(d) + 4 * word;
            uint32_t force = IO + FORCE(d) + 4 * word;
            uint32_t summary = IO + 0x200 + 16 * d + 4 * (pin / 32);

            qtest_writel(s, en, secure);
            ns_word(s, en, true, UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, en), ==, ns | secure);
            g_assert_cmphex(ns_word(s, en, false, 0), ==, ns);
            qtest_writel(s, force, secure | ns);
            g_assert_true(qtest_get_irq(s, 2 * d));
            g_assert_true(qtest_get_irq(s, 2 * d + 1));
            g_assert_cmphex(ns_word(s, force, false, 0), ==, ns);
            g_assert_cmphex(ns_word(s, IO + STATUS(d) + 4 * word,
                                   false, 0), ==, ns);
            g_assert_cmphex(ns_word(s, summary, false, 0), ==, 0);
            g_assert_cmphex(ns_word(s, summary + 8, false, 0), ==,
                            1u << (pin % 32));
            ns_word(s, force + 0x3000, true, UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, force), ==, secure);
            ns_word(s, en, true, 0);
            g_assert_cmphex(qtest_readl(s, en), ==, secure);
            qtest_writel(s, en, 0);
            qtest_writel(s, force, 0);
        }
        qtest_writel(s, 0x40038004 + 4 * pin, 0x56);
        qtest_writel(s, 0x40038004 + 32 * word, 0x56);
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", pin, 1);
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 8 * word, 1);
        ns_word(s, raw, true, UINT32_MAX);
        g_assert_cmphex(qtest_readl(s, raw) & 0x88888888, ==, 8);
        g_assert_cmphex(ns_word(s, raw, false, 0), ==, 0x00200000);
        qtest_writel(s, raw, UINT32_MAX);
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", pin, 0);
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 8 * word, 0);
        qtest_writel(s, raw, UINT32_MAX);
    }
    /* Repartition an already forced pin without changing shared storage. */
    qtest_writel(s, IO + FORCE(1), 0x400000);
    g_assert_true(qtest_get_irq(s, 2));
    qtest_writel(s, 0x4006000c, 1u << 5);
    g_assert_false(qtest_get_irq(s, 2));
    g_assert_true(qtest_get_irq(s, 3));
    g_assert_cmphex(qtest_readl(s, IO + FORCE(1)), ==, 0x400000);
    qtest_quit(s);
}

static void test_reset_refusal(void)
{
    QTestState *s = irq_start();

    qtest_writel(s, 0x400380c0, 0x56);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 47, 1);
    qtest_writel(s, IO + ENABLE(0) + 20, 0xf0000000);
    qtest_writel(s, IO + FORCE(2), 8);
    g_assert_true(qtest_get_irq(s, 0));
    g_assert_true(qtest_get_irq(s, 4));
    qtest_writel(s, 0x40022000, 0x40);
    for (unsigned i = 0; i < 6; i++) {
        g_assert_false(qtest_get_irq(s, i));
    }
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 47, 0);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 47, 1);
    /* No latched edge while held reset. */
    qtest_writel(s, IO + ENABLE(0), UINT32_MAX);
    qtest_writel(s, 0x40023000, 0x40);
    g_assert_cmphex(qtest_readl(s, IO + RAW + 20), ==, 0x21111111);
    for (unsigned d = 0; d < 3; d++) {
        for (unsigned word = 0; word < 6; word++) {
            g_assert_cmphex(qtest_readl(s, IO + ENABLE(d) + 4 * word), ==, 0);
            g_assert_cmphex(qtest_readl(s, IO + FORCE(d) + 4 * word), ==, 0);
        }
    }
    qtest_writel(s, 0x40023000, 0x80);
    qtest_writel(s, 0x40030014, 0x3000001f); /* QSPI remains refused. */
    g_assert_cmphex(qtest_readl(s, 0x40030014), ==, 31);
    qtest_writel(s, IO + 0x320, UINT32_MAX); /* Outside IRQ register file. */
    g_assert_cmphex(qtest_readl(s, IO + ENABLE(0)), ==, 0);
    qtest_system_reset(s);
    qtest_writel(s, 0x40023000, 0x40);
    g_assert_cmphex(qtest_readl(s, IO + FORCE(2)), ==, 0);
    qtest_quit(s);
}

static void test_native_routes(gconstpointer data)
{
    unsigned core = GPOINTER_TO_UINT(data);
    QTestState *s = qtest_init("-machine rp2350");
    g_autofree char *path = g_strdup_printf("/machine/core%u", core);

    qtest_irq_intercept_in(s, path);
    qtest_writel(s, 0x40023000, 0x40);
    for (unsigned dest = 0; dest < 2; dest++) {
        qtest_writel(s, IO + FORCE(dest) + 12, 0x400000);
        g_assert_cmpint(qtest_get_irq(s, 21), ==, dest == core);
        g_assert_false(qtest_get_irq(s, 22));
        qtest_writel(s, 0x4006000c, 1u << 29);
        g_assert_false(qtest_get_irq(s, 21));
        g_assert_cmpint(qtest_get_irq(s, 22), ==, dest == core);
        qtest_writel(s, IO + FORCE(dest) + 12, 0);
        g_assert_false(qtest_get_irq(s, 21));
        g_assert_false(qtest_get_irq(s, 22));
        qtest_writel(s, 0x4006000c, 0);
    }
    qtest_writel(s, IO + FORCE(2) + 12, 0x400000);
    g_assert_false(qtest_get_irq(s, 21));
    g_assert_false(qtest_get_irq(s, 22)); /* Dormant is not a CPU fanout. */
    qtest_quit(s);
}

static void test_equal_input_reconfigure(void)
{
    QTestState *s = irq_start();

    qtest_writel(s, 0x4006000c, 0x40404040);
    qtest_writel(s, 0x40060010, 0x4040);
    for (unsigned word = 0; word < 6; word++) {
        unsigned a = word * 8 + 1, b = word * 8 + 6;
        uint32_t raw = IO + RAW + 4 * word;

        qtest_writel(s, 0x40038004 + 4 * a, 0x56);
        qtest_writel(s, 0x40038004 + 4 * b, 0x56);
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", a, true);
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", b, true);
        input(s, a, true);
        input(s, b, true);
        qtest_writel(s, raw, UINT32_MAX);
        for (unsigned d = 0; d < 3; d++) {
            uint32_t en = IO + ENABLE(d) + 4 * word;
            uint32_t force = IO + FORCE(d) + 4 * word;
            uint32_t summary = IO + 0x200 + 16 * d + 4 * (a / 32);

            qtest_writel(s, en, 0x02000020); /* Live high in both partitions. */
            input(s, a, true);
            input(s, b, true);
            g_assert_cmphex(qtest_readl(s, raw), ==, 0x12111121);
            g_assert_true(qtest_get_irq(s, 2 * d));
            g_assert_true(qtest_get_irq(s, 2 * d + 1));
            qtest_writel(s, en, 0); /* Equal input must not hide new masks. */
            input(s, a, true);
            g_assert_false(qtest_get_irq(s, 2 * d));
            g_assert_false(qtest_get_irq(s, 2 * d + 1));
            qtest_writel(s, force, 0x04000040);
            input(s, b, true);
            g_assert_true(qtest_get_irq(s, 2 * d));
            g_assert_true(qtest_get_irq(s, 2 * d + 1));
            g_assert_cmphex(qtest_readl(s, summary), ==, 1u << (a % 32));
            g_assert_cmphex(qtest_readl(s, summary + 8), ==, 1u << (b % 32));
            /* Move the forced, unchanged pin to Secure without losing force. */
            qtest_writel(s, 0x4006000c + 4 * (b / 32), 0);
            input(s, b, true);
            g_assert_true(qtest_get_irq(s, 2 * d));
            g_assert_false(qtest_get_irq(s, 2 * d + 1));
            g_assert_cmphex(qtest_readl(s, summary), ==,
                            (1u << (a % 32)) | (1u << (b % 32)));
            g_assert_cmphex(qtest_readl(s, summary + 8), ==, 0);
            g_assert_cmphex(qtest_readl(s, force), ==, 0x04000040);
            qtest_writel(s, force, 0);
            qtest_writel(s, 0x4006000c, 0x40404040);
            qtest_writel(s, 0x40060010, 0x4040);
        }
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", a, false);
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", b, false);
        qtest_writel(s, raw, UINT32_MAX);
    }
    qtest_writel(s, 0x400380c0, 0x56);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 47, true);
    qtest_writel(s, IO + ENABLE(1) + 20, 0xa0000000);
    g_assert_true(qtest_get_irq(s, 2));
    qtest_writel(s, 0x40022000, 0x40);
    input(s, 47, true);
    qtest_writel(s, 0x40023000, 0x40);
    for (unsigned i = 0; i < 6; i++) {
        g_assert_false(qtest_get_irq(s, i));
    }
    g_assert_cmphex(qtest_readl(s, IO + RAW + 20), ==, 0x21111111);
    qtest_writel(s, IO + ENABLE(1) + 20, 0x20000000);
    input(s, 47, true);
    g_assert_true(qtest_get_irq(s, 2));
    qtest_quit(s);
}

static void test_input_fanout(gconstpointer data)
{
    const char *group[] = { "to-spi", "to-i2c1", "to-pwm" };
    const unsigned pin_a[] = { 0, 2, 11 }, pin_b[] = { 16, 6, 27 };
    const unsigned function[] = { 1, 3, 4 }, signal[] = { 0, 1, 5 };
    unsigned kind = GPOINTER_TO_UINT(data);
    unsigned a = pin_a[kind], b = pin_b[kind], f = function[kind];
    uint32_t ca = IO + 8 * a + 4, cb = IO + 8 * b + 4;
    QTestState *s = qtest_init("-machine rp2350");

    qtest_writel(s, 0x40023000, 0x240);
    qtest_irq_intercept_out_named(s, "/machine/io0", group[kind]);
    qtest_writel(s, 0x40038004 + 4 * a, 0x56);
    qtest_writel(s, 0x40038004 + 4 * b, 0x56);
    qtest_writel(s, ca, f);
    qtest_writel(s, cb, f);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", a, true);
    g_assert_true(qtest_get_irq(s, signal[kind]));
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", b, true);
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", a, false);
    input(s, a, false);
    g_assert_true(qtest_get_irq(s, signal[kind])); /* Wired OR has a peer. */
    qtest_writel(s, cb, 31);
    g_assert_false(qtest_get_irq(s, signal[kind]));
    qtest_writel(s, ca, f | (3 << 16));
    g_assert_true(qtest_get_irq(s, signal[kind]));
    qtest_writel(s, ca, f | (1 << 16));
    g_assert_true(qtest_get_irq(s, signal[kind]));
    qtest_set_irq_in(s, "/machine/pads0", "input-fixture", a, true);
    g_assert_false(qtest_get_irq(s, signal[kind]));
    qtest_writel(s, ca, f | (3 << 16));
    g_assert_true(qtest_get_irq(s, signal[kind]));
    qtest_set_irq_in(s, "/machine/io0", "security", 3 + a, true);
    g_assert_cmphex(qtest_readl(s, ca) & 31, ==, 31);
    g_assert_false(qtest_get_irq(s, signal[kind]));
    qtest_writel(s, cb, f | (3 << 16));
    g_assert_true(qtest_get_irq(s, signal[kind]));
    qtest_writel(s, 0x40022000, 0x40);
    g_assert_false(qtest_get_irq(s, signal[kind]));
    qtest_writel(s, 0x40023000, 0x40);
    input(s, b, true);
    g_assert_false(qtest_get_irq(s, signal[kind]));
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp2350/gpio-irq/events", test_events);
    qtest_add_func("/rp2350/gpio-irq/pad-override", test_pad_override);
    qtest_add_func("/rp2350/gpio-irq/security", test_security);
    qtest_add_func("/rp2350/gpio-irq/reset-refusal", test_reset_refusal);
    qtest_add_data_func("/rp2350/gpio-irq/native-core0", GUINT_TO_POINTER(0),
                        test_native_routes);
    qtest_add_data_func("/rp2350/gpio-irq/native-core1", GUINT_TO_POINTER(1),
                        test_native_routes);
    qtest_add_func("/rp2350/gpio-irq/equal-input-reconfigure",
                   test_equal_input_reconfigure);
    qtest_add_data_func("/rp2350/gpio-irq/input-spi", GUINT_TO_POINTER(0),
                        test_input_fanout);
    qtest_add_data_func("/rp2350/gpio-irq/input-i2c", GUINT_TO_POINTER(1),
                        test_input_fanout);
    qtest_add_data_func("/rp2350/gpio-irq/input-pwm", GUINT_TO_POINTER(2),
                        test_input_fanout);
    return g_test_run();
}
