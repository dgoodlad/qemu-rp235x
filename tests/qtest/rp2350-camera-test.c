/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Native SCCB control transactions, not firmware or image capture. */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "rp2350-camera/init.inc"

#define I2C1 0x40098000u
#define IO 0x40028000u
#define PADS 0x40038000u
#define SIO 0xd0000000u

static void controller_setup(QTestState *s)
{
    qtest_writel(s, I2C1, 0x65);
    qtest_writel(s, I2C1 + 0x1c, 30);
    qtest_writel(s, I2C1 + 0x20, 30);
    qtest_writel(s, I2C1 + 4, 0x3c);
    qtest_writel(s, I2C1 + 0x6c, 1);
}

static void setup_bus(QTestState *s)
{
    g_assert_cmphex(qtest_readl(s, I2C1 + 0xfc), ==, 0x44570140);
    qtest_writel(s, 0x40023000, 0x260);
    for (unsigned pin = 22; pin <= 23; pin++) {
        qtest_writel(s, PADS + 4 + 4 * pin, 0x5a);
        qtest_writel(s, IO + 4 + 8 * pin, 3);
    }
    qtest_writel(s, PADS + 4 + 4 * 21, 0x16);
    qtest_writel(s, IO + 4 + 8 * 21, 5);
    qtest_writel(s, SIO + 0x38, 1u << 21);
    qtest_writel(s, SIO + 0x20, 1u << 21);
}

static void setup(QTestState *s)
{
    setup_bus(s);
    qtest_writel(s, 0x40023000, 1u << 16);
    qtest_writel(s, PADS + 4 + 4 * 11, 0x16);
    qtest_writel(s, IO + 4 + 8 * 11, 4);
    qtest_writel(s, 0x400a8068, 16);
    qtest_writel(s, 0x400a8074, 5);
    qtest_writel(s, 0x400a8070, 3u << 16);
    qtest_writel(s, 0x400a8064, 1);
    qtest_clock_step(s, 20000000);
    controller_setup(s);
}

static void complete(QTestState *s)
{
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x80), ==, 0);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x34) & 0x240, ==, 0x200);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x70) & 0x20, ==, 0);
    qtest_readl(s, I2C1 + 0x60);
}

static void pointer(QTestState *s, uint16_t reg, bool stop)
{
    qtest_writel(s, I2C1 + 0x10, reg >> 8);
    qtest_writel(s, I2C1 + 0x10, (reg & 255) | (stop ? 0x200 : 0));
}

static void write_reg(QTestState *s, uint16_t reg, uint8_t value)
{
    pointer(s, reg, false);
    qtest_writel(s, I2C1 + 0x10, value | 0x200);
    complete(s);
}

static unsigned read_reg(QTestState *s, uint16_t reg)
{
    pointer(s, reg, true);
    complete(s); /* SCCB reads have a real STOP between address/read. */
    qtest_writel(s, I2C1 + 0x10, 0x300);
    complete(s);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x78), ==, 1);
    return qtest_readl(s, I2C1 + 0x10) & 255;
}

static void test_camera_init(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    setup(s);
    g_assert_cmphex(read_reg(s, 0x300a), ==, 0x56);
    g_assert_cmphex(read_reg(s, 0x300b), ==, 0x40);
    for (unsigned i = 0; i < G_N_ELEMENTS(camera_init); i++) {
        if (camera_init[i].reg == 0xffff) {
            qtest_clock_step(s, camera_init[i].value * 1000000);
        } else {
            write_reg(s, camera_init[i].reg, camera_init[i].value);
        }
    }
    g_assert_cmphex(read_reg(s, 0x3008), ==, 0x42);
    g_assert_cmphex(read_reg(s, 0x3809), ==, 240);
    g_assert_cmphex(read_reg(s, 0x380b), ==, 180);
    g_assert_cmphex(read_reg(s, 0x4300), ==, 0x10);
    g_assert_cmphex(read_reg(s, 0x501f), ==, 0);
    g_assert_cmphex(read_reg(s, 0x3036), ==, 24);
    g_assert_cmphex(read_reg(s, 0x3034), ==, 0x1a);
    g_assert_cmphex(read_reg(s, 0x3035), ==, 0x11);
    g_assert_cmphex(read_reg(s, 0x3037), ==, 1);
    g_assert_cmphex(read_reg(s, 0x3108), ==, 0x16);
    g_assert_cmphex(read_reg(s, 0x3824), ==, 8);
    g_assert_cmphex(read_reg(s, 0x460c), ==, 0x22);
    g_assert_cmphex(read_reg(s, 0x5186), ==, 9);
    g_assert_cmphex(read_reg(s, 0x4514), ==, 0xaa);
    g_assert_cmphex(read_reg(s, 0x4520), ==, 0x0b);
    write_reg(s, 0x3008, 2);
    g_assert_cmphex(read_reg(s, 0x3008), ==, 2);
    qtest_quit(s);
}

static void expect_abort(QTestState *s, unsigned source)
{
    qtest_clock_step(s, 2000000);
    /* Bits31:23 count flushed TX entries, not additional abort reasons. */
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x80) & 0x7fffff, ==, source);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x34) & 0x40, ==, 0x40);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x78), ==, 0);
    qtest_readl(s, I2C1 + 0x54);
    qtest_readl(s, I2C1 + 0x60);
}

static void test_register_contract(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    setup(s);
    g_assert_cmphex(read_reg(s, 0x3008), ==, 2);
    g_assert_cmphex(read_reg(s, 0x3036), ==, 0x69); /* Datasheet, not init. */
    pointer(s, 0x3824, true); /* No published default: cannot invent zero. */
    complete(s);
    qtest_writel(s, I2C1 + 0x10, 0x300);
    expect_abort(s, 1); /* Address NACK. */
    write_reg(s, 0x3824, 0x35);
    g_assert_cmphex(read_reg(s, 0x3824), ==, 0x35);
    pointer(s, 0x300a, false);
    qtest_writel(s, I2C1 + 0x10, 0x299); /* Read-only ID. */
    expect_abort(s, 8); /* Data NACK. */
    g_assert_cmphex(read_reg(s, 0x300a), ==, 0x56);
    pointer(s, 0x0a30, true); /* Wrong endian is not chip-ID addressing. */
    expect_abort(s, 8);
    qtest_writel(s, I2C1 + 0x10, 0x230); /* Incomplete pointer + STOP. */
    complete(s);
    qtest_writel(s, I2C1 + 0x10, 0x300);
    expect_abort(s, 1);
    /* Sequential addressed byte storage is not a collapsed multi-byte row. */
    pointer(s, 0x3808, false);
    qtest_writel(s, I2C1 + 0x10, 0x13);
    qtest_writel(s, I2C1 + 0x10, 0x2a6);
    complete(s);
    g_assert_cmphex(read_reg(s, 0x3808), ==, 0x13);
    g_assert_cmphex(read_reg(s, 0x3809), ==, 0xa6);
    write_reg(s, 0x3602, 0x23); /* Driver manual-focus DAC API. */
    write_reg(s, 0x3603, 0x57);
    write_reg(s, 0x3008, 0x82);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(read_reg(s, 0x3008), ==, 2);
    g_assert_cmphex(read_reg(s, 0x3036), ==, 0x69);
    pointer(s, 0x3824, true);
    complete(s);
    qtest_writel(s, I2C1 + 0x10, 0x300);
    expect_abort(s, 1); /* Unknown again after reset. */
    qtest_quit(s);
}

static void test_controls(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    setup(s);
    write_reg(s, 0x3036, 0x27);
    qtest_writel(s, SIO + 0x18, 1u << 21); /* Effective PWDN high. */
    pointer(s, 0x300a, true);
    expect_abort(s, 1);
    qtest_writel(s, SIO + 0x20, 1u << 21);
    g_assert_cmphex(read_reg(s, 0x3036), ==, 0x27); /* Standby retains. */
    qtest_writel(s, 0x400a8064, 0);
    pointer(s, 0x300a, true);
    expect_abort(s, 1);
    qtest_writel(s, 0x400a8064, 1);
    pointer(s, 0x300a, true);
    expect_abort(s, 1); /* Address arrived before the 1ms clock gate. */
    g_assert_cmphex(read_reg(s, 0x300b), ==, 0x40);
    g_assert_cmphex(read_reg(s, 0x3036), ==, 0x27);
    /* GP20 belongs to LCD/touch, not the camera's RC RESETB. */
    qtest_writel(s, PADS + 4 + 4 * 20, 0x16);
    qtest_writel(s, IO + 4 + 8 * 20, 5);
    qtest_writel(s, SIO + 0x38, 1u << 20);
    qtest_writel(s, SIO + 0x20, 1u << 20);
    qtest_clock_step(s, 10000000);
    g_assert_cmphex(read_reg(s, 0x3036), ==, 0x27);
    for (unsigned fault = 0; fault < 4; fault++) {
        if (fault == 0) {
            qtest_writel(s, IO + 4 + 8 * 11, 5); /* Wrong producer. */
        } else if (fault == 1) {
            qtest_writel(s, IO + 4 + 8 * 11, 4 | (2 << 12));
        } else {
            /* ISO can retain drive-high, but cannot establish a clock. */
            qtest_writel(s, PADS + 4 + 4 * 11,
                         fault == 2 ? 0x116 : 0x96);
        }
        pointer(s, 0x300a, true);
        expect_abort(s, 1);
        qtest_writel(s, PADS + 4 + 4 * 11, 0x16);
        qtest_writel(s, IO + 4 + 8 * 11, 4);
        pointer(s, 0x300a, true);
        expect_abort(s, 1); /* Every invalid interval restarts qualification. */
        g_assert_cmphex(read_reg(s, 0x300a), ==, 0x56);
    }
    qtest_writel(s, 0x400a8070, 2u << 16);
    /* Valid-to-valid duty changes do not claim frequency continuity and do
     * not restart this control-only Boolean's qualification interval. */
    g_assert_cmphex(read_reg(s, 0x300b), ==, 0x40);
    QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                        "{'path':'/machine/pwm','property':'timer-callbacks'}}");
    uint64_t callbacks = qdict_get_int(r, "return");

    qobject_unref(r);
    qtest_clock_step(s, 10000000);
    r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                   "{'path':'/machine/pwm','property':'timer-callbacks'}}");
    g_assert_cmpuint(qdict_get_int(r, "return"), ==, callbacks);
    qobject_unref(r);
    qtest_quit(s);
}

static void assert_no_stop(QTestState *s)
{
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x80), ==, 0);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x74), ==, 0);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x70) & 0x20, ==, 0x20);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x34) & 0x200, ==, 0);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x2c) & 0x200, ==, 0);
    g_assert_false(qtest_get_irq(s, 37));
}

static void test_reset_clock_irq(void)
{
    for (unsigned core = 0; core < 2; core++) {
        QTestState *s = qtest_init("-machine rp2350");
        g_autofree char *path = g_strdup_printf("/machine/core%u", core);

        setup(s);
        qtest_irq_intercept_in(s, path);
        qtest_writel(s, I2C1 + 0x30, 0x200);
        pointer(s, 0x3036, false);
        assert_no_stop(s); /* Pointer ACK is not STOP. */
        qtest_writel(s, I2C1 + 0x10, 0x27);
        assert_no_stop(s); /* Data ACK is not STOP. */
        qtest_writel(s, I2C1 + 0x10, 0x300); /* Real STOP. */
        qtest_clock_step(s, 2000000);
        g_assert_cmphex(qtest_readl(s, I2C1 + 0x80), ==, 0);
        g_assert_cmphex(qtest_readl(s, I2C1 + 0x34) & 0x200, ==, 0x200);
        g_assert_cmphex(qtest_readl(s, I2C1 + 0x10) & 255, ==, 3);
        g_assert_true(qtest_get_irq(s, 37));
        g_assert_false(qtest_get_irq(s, 36));
        qtest_readl(s, I2C1 + 0x60);
        g_assert_false(qtest_get_irq(s, 37));
        qtest_writel(s, 0x40023000, 0x10); /* I2C0 independently enabled. */
        qtest_writel(s, 0x4009006c, 1);
        qtest_writel(s, 0x40022000, 0x20);
        g_assert_cmphex(qtest_readl(s, I2C1 + 0x6c), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x4009006c), ==, 1);
        qtest_writel(s, I2C1 + 0x6c, 1);
        g_assert_cmphex(qtest_readl(s, I2C1 + 0x6c), ==, 0);
        qtest_writel(s, 0x400130ac, 0x1000);
        qtest_writel(s, 0x40023000, 0x20);
        g_assert_cmphex(qtest_readl(s, 0x40020008) & 0x30, ==, 0x10);
        qtest_writel(s, 0x400120ac, 0x1000);
        g_assert_cmphex(qtest_readl(s, 0x40020008) & 0x30, ==, 0x30);
        controller_setup(s);
        g_assert_cmphex(read_reg(s, 0x3036), ==, 0x27);
        qtest_system_reset(s);
        setup(s);
        g_assert_cmphex(read_reg(s, 0x3036), ==, 0x69);
        qtest_quit(s);
    }
}

static void test_route_boundaries(void)
{
    for (unsigned fault = 0; fault < 4; fault++) {
        QTestState *s = qtest_init("-machine rp2350");

        setup(s);
        switch (fault) {
        case 0:
            qtest_writel(s, IO + 4 + 8 * 22, 31);
            break;
        case 1:
            qtest_writel(s, IO + 4 + 8 * 22, 0x10003);
            break;
        case 2:
            qtest_writel(s, PADS + 4 + 4 * 22, 0x1a);
            break;
        case 3:
            qtest_writel(s, PADS + 4 + 4 * 22, 0xda);
            break;
        }
        pointer(s, 0x3036, false);
        qtest_writel(s, I2C1 + 0x10, 0x227);
        qtest_clock_step(s, 2000000);
        qtest_writel(s, 0x40022000, 0x20);
        qtest_writel(s, IO + 4 + 8 * 22, 3);
        qtest_writel(s, PADS + 4 + 4 * 22, 0x5a);
        qtest_writel(s, 0x40023000, 0x20);
        controller_setup(s);
        g_assert_cmphex(read_reg(s, 0x3036), ==, 0x69);
        write_reg(s, 0x3036, 0x27);
        g_assert_cmphex(read_reg(s, 0x3036), ==, 0x27);
        qtest_quit(s);
    }
}

static unsigned cpu_access(QTestState *s, unsigned attrs, uint32_t addr,
                           bool write, uint32_t *value)
{
    qtest_writel(s, 0x70000000, addr);
    qtest_writel(s, 0x70000004, *value);
    qtest_writel(s, 0x70000008, attrs);
    qtest_writel(s, 0x7000000c, write);
    unsigned result = qtest_readl(s, 0x7000000c);

    *value = qtest_readl(s, 0x70000004);
    return result;
}

static void test_security(void)
{
    QTestState *s = qtest_init("-machine rp2350-i2c-native-fixture");
    uint32_t value = 0;

    setup(s);
    for (unsigned core = 0; core < 2; core++) {
        for (unsigned user = 0; user < 2; user++) {
            unsigned attrs = (core << 3) | user;

            g_assert_cmpuint(cpu_access(s, attrs, I2C1 + 0xfc,
                                       false, &value), !=, 0);
            g_assert_cmpuint(cpu_access(s, attrs | 2, I2C1 + 0xfc,
                                       false, &value), ==, 0);
            g_assert_cmphex(value, ==, 0x44570140);
            g_assert_cmpuint(cpu_access(s, attrs | 6, I2C1 + 0xfc,
                                       false, &value), !=, 0);
        }
    }
    qtest_writel(s, 0x40060088, 0xacce00fe); /* NSP only. */
    for (unsigned core = 0; core < 2; core++) {
        g_assert_cmpuint(cpu_access(s, core << 3, I2C1 + 0xfc,
                                   false, &value), ==, 0);
        g_assert_cmpuint(cpu_access(s, (core << 3) | 1, I2C1 + 0xfc,
                                   false, &value), !=, 0);
        g_assert_cmpuint(cpu_access(s, core << 3, 0x400900fc,
                                   false, &value), !=, 0); /* Separate I2C0. */
    }
    qtest_writel(s, 0x4006000c, 0xacce0000 | (3u << 22));
    qtest_writel(s, 0x40060088, 0xacce00fc);
    g_assert_cmphex(qtest_readl(s, IO + 4 + 8 * 22) & 31, ==, 31);
    g_assert_cmphex(qtest_readl(s, IO + 4 + 8 * 23) & 31, ==, 31);
    qtest_writel(s, 0x40060064, 0xacce00fe);
    value = 0x20;
    g_assert_cmpuint(cpu_access(s, 0, 0x40022000, true, &value), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40020000) & 0x20, ==, 0);
    qtest_writel(s, 0x40060088, 0xacce00fe);
    value = 0x30;
    g_assert_cmpuint(cpu_access(s, 0, 0x40022000, true, &value), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40020000) & 0x30, ==, 0x30);
    /* I2C0 bit4 was already held, so NS must not be able to clear it. */
    value = 0x30;
    g_assert_cmpuint(cpu_access(s, 0, 0x40023000, true, &value), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40020000) & 0x30, ==, 0x10);
    qtest_quit(s);
}

static void test_capture_observer(void)
{
    QTestState *s = qtest_init("-machine rp2350-i2c-native-fixture");
    const uint32_t stream = 1, pwdn = 2, xclk = 4, ready = 8;

    setup(s);
    /* Query the public C snapshot through the qtest-only observer bridge. */
    g_assert_cmphex(qtest_readl(s, 0x70000020), ==, stream | xclk | ready);
    g_assert_cmphex(qtest_readl(s, 0x70000024), ==, (1944u << 16) | 2592);
    g_assert_cmphex(qtest_readl(s, 0x70000028), ==, 0xf8);
    qtest_writel(s, 0x7000002c, 1); /* Subscribe, with initial snapshot. */
    write_reg(s, 0x3808, 0x01);
    write_reg(s, 0x3809, 0x23);
    write_reg(s, 0x380a, 0x02);
    write_reg(s, 0x380b, 0x45);
    write_reg(s, 0x4300, 0x10);
    write_reg(s, 0x501f, 0x03);
    g_assert_cmphex(qtest_readl(s, 0x70000024), ==, (0x245u << 16) | 0x123);
    g_assert_cmphex(qtest_readl(s, 0x70000034), ==, (0x245u << 16) | 0x123);
    g_assert_cmphex(qtest_readl(s, 0x70000028), ==, 0x310);
    g_assert_cmphex(qtest_readl(s, 0x70000038), ==, 0x310);
    write_reg(s, 0x3008, 0x42);
    g_assert_cmphex(qtest_readl(s, 0x70000030), ==, xclk | ready);
    qtest_writel(s, SIO + 0x18, 1u << 21);
    g_assert_cmphex(qtest_readl(s, 0x70000030), ==, pwdn | xclk);
    qtest_writel(s, SIO + 0x20, 1u << 21);
    g_assert_cmphex(qtest_readl(s, 0x70000030), ==, xclk | ready);
    qtest_writel(s, 0x400ab064, 1); /* XCLK control stops. */
    g_assert_cmphex(qtest_readl(s, 0x70000030), ==, 0);
    qtest_writel(s, 0x400aa064, 1);
    g_assert_cmphex(qtest_readl(s, 0x70000030), ==, xclk);
    uint64_t deadline = qtest_readl(s, 0x70000040) |
                        ((uint64_t)qtest_readl(s, 0x70000044) << 32);
    int64_t now = qtest_clock_step(s, 1);
    g_assert_cmpint(deadline, ==, now + 999999);
    qtest_clock_step(s, 999998);
    g_assert_cmphex(qtest_readl(s, 0x70000020), ==, xclk);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, 0x70000020), ==, xclk | ready);
    /* No sensor timer/notification is fabricated at a time-only boundary. */
    g_assert_cmphex(qtest_readl(s, 0x70000030), ==, xclk);
    write_reg(s, 0x3008, 2);
    g_assert_cmphex(qtest_readl(s, 0x70000030), ==, stream | xclk | ready);
    write_reg(s, 0x3008, 0x82);
    g_assert_cmphex(qtest_readl(s, 0x70000030), ==, stream | xclk);
    g_assert_cmphex(qtest_readl(s, 0x70000034), ==, (1944u << 16) | 2592);
    qtest_writel(s, 0x7000002c, 0); /* Standard notifier_remove. */
    write_reg(s, 0x3008, 0x42);
    g_assert_cmphex(qtest_readl(s, 0x70000020), ==, xclk | ready);
    g_assert_cmphex(qtest_readl(s, 0x70000030), ==, stream | xclk);
    qtest_writel(s, 0x7000002c, 1);
    QDict *reply = qtest_qmp(s, "{'execute':'system_reset'}");
    g_assert_true(qdict_haskey(reply, "return"));
    qobject_unref(reply);
    g_assert_cmphex(qtest_readl(s, 0x70000030), ==, stream);
    g_assert_cmphex(qtest_readl(s, 0x70000034), ==, (1944u << 16) | 2592);
    g_assert_cmphex(qtest_readl(s, 0x70000038), ==, 0xf8);
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp2350/camera/sensor-init", test_camera_init);
    qtest_add_func("/rp2350/camera/register-contract", test_register_contract);
    qtest_add_func("/rp2350/camera/controls", test_controls);
    qtest_add_func("/rp2350/camera/reset-clock-irq", test_reset_clock_irq);
    qtest_add_func("/rp2350/camera/routes", test_route_boundaries);
    qtest_add_func("/rp2350/camera/security", test_security);
    qtest_add_func("/rp2350/camera/capture-observer", test_capture_observer);
    return g_test_run();
}
