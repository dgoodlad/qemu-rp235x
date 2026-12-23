/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Native board/MMIO tests, not an executed firmware or silicon verdict. */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define I2C0 0x40090000u
#define IO 0x40028000u
#define PADS 0x40038000u
#define SIO 0xd0000000u

static void setup(QTestState *s)
{
    g_assert_cmphex(qtest_readl(s, I2C0 + 0xfc), ==, 0x44570140);
    /* I2C0, IO_BANK0, PADS_BANK0; leave unrelated reset owners alone. */
    qtest_writel(s, 0x40023000, 0x250);
    for (unsigned pin = 12; pin <= 13; pin++) {
        qtest_writel(s, PADS + 4 + 4 * pin, 0x4a);
        qtest_writel(s, IO + 4 + 8 * pin, 3);
    }
    qtest_writel(s, PADS + 4 + 4 * 20, 0x16);
    qtest_writel(s, IO + 4 + 8 * 20, 5);
    qtest_writel(s, SIO + 0x38, 1u << 20);
    qtest_writel(s, SIO + 0x20, 1u << 20);
    qtest_clock_step(s, 10000000);
    qtest_writel(s, SIO + 0x18, 1u << 20);
    qtest_clock_step(s, 100000000);
    qtest_writel(s, I2C0, 0x65); /* Master, fast, restart, slave disabled. */
    qtest_writel(s, I2C0 + 0x1c, 30);
    qtest_writel(s, I2C0 + 0x20, 30);
}

static void select_target(QTestState *s, unsigned address)
{
    qtest_writel(s, I2C0 + 0x6c, 0);
    qtest_writel(s, I2C0 + 4, address);
    qtest_readl(s, I2C0 + 0x40);
    qtest_writel(s, I2C0 + 0x6c, 1);
}

static void complete(QTestState *s)
{
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x80), ==, 0);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x34) & 0x240, ==, 0x200);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x70) & 0x20, ==, 0);
}

static void write_reg(QTestState *s, unsigned reg, unsigned value)
{
    qtest_readl(s, I2C0 + 0x60);
    qtest_writel(s, I2C0 + 0x10, reg);
    qtest_writel(s, I2C0 + 0x10, value | 0x200);
    complete(s);
}

static unsigned read_reg(QTestState *s, unsigned reg)
{
    qtest_readl(s, I2C0 + 0x60);
    qtest_writel(s, I2C0 + 0x10, reg);
    qtest_writel(s, I2C0 + 0x10, 0x700); /* READ | STOP | RESTART */
    complete(s);
    g_assert_cmpuint(qtest_readl(s, I2C0 + 0x78), ==, 1);
    return qtest_readl(s, I2C0 + 0x10) & 0xff;
}

/* Datasheet 2.1.3: XOR, SET and CLR addresses, by read and write back. */
static void test_atomic(void)
{
    QTestState *s = qtest_init("-machine rp2350-pico2");

    qtest_writel(s, 0x40023000, 0x30); /* Release I2C0 and I2C1. */
    for (unsigned i = 0; i < 2; i++) {
        uint32_t base = I2C0 + 0x8000 * i, hcnt = base + 0x1c;

        qtest_writel(s, hcnt, 0x1234);
        qtest_writel(s, hcnt + 0x1000, 0x00ff);
        g_assert_cmphex(qtest_readl(s, hcnt), ==, 0x12cb);
        qtest_writel(s, hcnt + 0x2000, 0x0124);
        g_assert_cmphex(qtest_readl(s, hcnt), ==, 0x13ef);
        qtest_writel(s, hcnt + 0x3000, 0x1003);
        for (unsigned alias = 0; alias <= 0x3000; alias += 0x1000) {
            g_assert_cmphex(qtest_readl(s, hcnt + alias), ==, 0x03ec);
        }
        /* The other controller is untouched. */
        g_assert_cmphex(qtest_readl(s, (hcnt ^ 0x8000)), ==, i ? 0x03ec : 6);

        /* Reading DATA_CMD with an empty FIFO is an underflow. */
        qtest_writel(s, base + 0x6c + 0x2000, 1);
        g_assert_cmphex(qtest_readl(s, base + 0x9c), ==, 1);
        g_assert_cmphex(qtest_readl(s, base + 0x34) & 1, ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x70) & 0x20, ==, 0);
        qtest_writel(s, base + 0x10 + 0x1000, 0);
        g_assert_cmphex(qtest_readl(s, base + 0x34) & 1, ==, 1);
        /* The write that follows starts a transfer. */
        g_assert_cmphex(qtest_readl(s, base + 0x70) & 0x20, ==, 0x20);
        /* A read of a clear register works at any of its addresses. */
        qtest_readl(s, base + 0x44 + 0x3000);
        g_assert_cmphex(qtest_readl(s, base + 0x34) & 1, ==, 0);
    }

    /* A controller held in reset ignores them. */
    qtest_writel(s, 0x40022000, 0x10);
    qtest_writel(s, I2C0 + 0x1c + 0x2000, 0xf000);
    qtest_writel(s, 0x40023000, 0x10);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x1c), ==, 6);
    qtest_quit(s);
}

static void test_board_init(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    setup(s);
    /* Embassy checks SIO inputs before setting TAR or enabling I2C. */
    g_assert_cmphex(qtest_readl(s, SIO + 4) & (3u << 12), ==, 3u << 12);
    select_target(s, 0x6b);
    /* Disable the IMU, with independent asymmetric retention control. */
    write_reg(s, 3, 0x35);
    write_reg(s, 4, 0xa6);
    write_reg(s, 8, 0xdb);
    write_reg(s, 8, 0);
    write_reg(s, 2, 1);
    g_assert_cmphex(read_reg(s, 8), ==, 0);
    g_assert_cmphex(read_reg(s, 2), ==, 1);
    g_assert_cmphex(read_reg(s, 3), ==, 0x35);
    g_assert_cmphex(read_reg(s, 4), ==, 0xa6);
    select_target(s, 0x15);
    /* Cst816d::init: identity, disable auto-sleep, IRQ control. */
    g_assert_cmphex(read_reg(s, 0xa7), ==, 0xb6);
    write_reg(s, 0xfe, 1);
    write_reg(s, 0xfa, 0x71);
    g_assert_cmphex(read_reg(s, 0xfe), ==, 1);
    g_assert_cmphex(read_reg(s, 0xfa), ==, 0x71);
    qtest_quit(s);
}

/*
 * Software may disable the controller and choose the next target as soon as
 * it sees the abort, while the STOP is still on the bus. IC_ENABLE[0] guards
 * the configuration registers, not IC_ENABLE_STATUS.
 */
static void test_retarget_during_stop(gconstpointer options)
{
    QTestState *s = qtest_initf("-machine rp2350%s", (const char *)options);
    unsigned steps = 0;

    setup(s);
    select_target(s, 0x55); /* No such part. */
    qtest_writel(s, I2C0 + 0x10, 0x300);
    while (!(qtest_readl(s, I2C0 + 0x34) & 0x40)) {
        g_assert_cmpuint(steps++, <, 100000);
        qtest_clock_step(s, 100);
    }
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x80) & 1, ==, 1);

    /* Not while enabled. */
    qtest_writel(s, I2C0 + 0x04, 0x6b);
    qtest_writel(s, I2C0 + 0x1c, 40);
    qtest_writel(s, I2C0 + 0x00, 0x63);
    qtest_writel(s, I2C0 + 0x08, 0x17);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x04), ==, 0x55);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x1c), ==, 30);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x00), ==, 0x65);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x08), ==, 0x55);

    qtest_readl(s, I2C0 + 0x54);
    qtest_writel(s, I2C0 + 0x6c, 0);
    if (!*(const char *)options) {
        g_assert_cmphex(qtest_readl(s, I2C0 + 0x9c) & 1, ==, 1);
    }
    qtest_writel(s, I2C0 + 0x04, 0x6b);
    qtest_writel(s, I2C0 + 0x1c, 40);
    qtest_writel(s, I2C0 + 0x00, 0x63);
    qtest_writel(s, I2C0 + 0x08, 0x17);
    qtest_writel(s, I2C0 + 0x6c, 1);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x04), ==, 0x6b);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x1c), ==, 40);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x00), ==, 0x63);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x08), ==, 0x17);
    g_assert_cmphex(read_reg(s, 0), ==, 0x05); /* QMI8658C WHO_AM_I. */

    /*
     * Disabling drops a command that is still queued for the old target.
     * Quick mode has already sent it.
     */
    if (!*(const char *)options) {
        qtest_writel(s, I2C0 + 0x10, 0x200);
        qtest_writel(s, I2C0 + 0x10, 0x2aa);
        qtest_writel(s, I2C0 + 0x6c, 1); /* Already enabled: no flush. */
        g_assert_cmpuint(qtest_readl(s, I2C0 + 0x74), ==, 1);
        qtest_writel(s, I2C0 + 0x6c, 0);
        qtest_writel(s, I2C0 + 0x6c, 1);
        g_assert_cmpuint(qtest_readl(s, I2C0 + 0x74), ==, 0);
        complete(s);
        g_assert_cmphex(read_reg(s, 0), ==, 0x05);
    }
    qtest_quit(s);
}

static void test_legacy_input_fixture(void)
{
    const uint32_t pins = 3u << 12;
    QTestState *s = qtest_init("-machine rp2350,"
                              "digital-inputs=0x0800000000000000");

    setup(s);
    /* The legacy fixture is post-pad, not a QSPI-only strap. It overrides
     * Bank0 input feedback even with IE and the native I2C F3 route set. */
    g_assert_cmphex(qtest_readl(s, SIO + 4) & pins, ==, 0);
    /* Embassy's SDA recovery switches to SIO and releases both outputs;
     * neither that nor returning to F3 changes the forced-low samples. */
    qtest_writel(s, SIO + 0x40, pins);
    qtest_writel(s, SIO + 0x20, pins);
    for (unsigned pin = 12; pin <= 13; pin++) {
        qtest_writel(s, IO + 4 + 8 * pin, 5);
    }
    g_assert_cmphex(qtest_readl(s, SIO + 4) & pins, ==, 0);
    for (unsigned pulse = 0; pulse < 9; pulse++) {
        qtest_writel(s, SIO + 0x38, 1u << 13);
        qtest_clock_step(s, 5000);
        qtest_writel(s, SIO + 0x40, 1u << 13);
        qtest_clock_step(s, 5000);
        g_assert_cmphex(qtest_readl(s, SIO + 4) & pins, ==, 0);
    }
    for (unsigned pin = 12; pin <= 13; pin++) {
        qtest_writel(s, IO + 4 + 8 * pin, 3);
    }
    g_assert_cmphex(qtest_readl(s, SIO + 4) & pins, ==, 0);
    qtest_quit(s);
}

static void test_qspi_input_fixture(void)
{
    const unsigned levels[] = { 2, 0x25 };
    const uint32_t samples[] = { 0x08000000, 0x94000000 };

    for (unsigned i = 0; i < G_N_ELEMENTS(levels); i++) {
        QTestState *s = qtest_initf("-machine rp2350,qspi-inputs=%u",
                                    levels[i]);

        /* QSPI samples admit HI independently of unsampled Bank0 GPIO32..47. */
        g_assert_cmphex(qtest_readl(s, SIO + 8), ==, samples[i]);
        qtest_writel(s, 0x40060010, 0x18000000);
        g_assert_cmphex(qtest_readl(s, SIO + 0x20008), ==,
                       i ? 0x10000000 : 0x08000000);
        qtest_writel(s, 0x40060010, 0);
        g_assert_cmphex(qtest_readl(s, SIO + 0x20008), ==, 0);
        setup(s);
        g_assert_cmphex(qtest_readl(s, SIO + 4) & (3u << 12), ==, 3u << 12);
        select_target(s, 0x6b);
        write_reg(s, 8, 0);
        write_reg(s, 2, 1);
        g_assert_cmphex(read_reg(s, 8), ==, 0);
        g_assert_cmphex(read_reg(s, 2), ==, 1);
        select_target(s, 0x15);
        g_assert_cmphex(read_reg(s, 0xa7), ==, 0xb6);
        qtest_system_reset(s);
        g_assert_cmphex(qtest_readl(s, SIO + 8), ==, samples[i]);
        qtest_quit(s);
    }
}

static void assert_no_stop(QTestState *s)
{
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x74), ==, 0);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x80), ==, 0);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x70) & 0x20, ==, 0x20);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x34) & 0x200, ==, 0);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x2c) & 0x200, ==, 0);
    g_assert_false(qtest_get_irq(s, 36));
}

static void test_stop_boundary(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    setup(s);
    qtest_irq_intercept_in(s, "/machine/core0");
    select_target(s, 0x6b);
    qtest_writel(s, I2C0 + 0x30, 0x200);
    qtest_writel(s, I2C0 + 0x10, 3); /* Pointer ACK is not STOP. */
    assert_no_stop(s);
    qtest_writel(s, I2C0 + 0x10, 0x35); /* Payload ACK is not STOP. */
    assert_no_stop(s);
    qtest_writel(s, I2C0 + 0x10, 0x500); /* Restart/read without STOP. */
    assert_no_stop(s);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x78), ==, 1);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x10) & 0xff, ==, 0x35);
    qtest_writel(s, I2C0 + 0x10, 0x300); /* Actual read and STOP. */
    complete(s);
    g_assert_true(qtest_get_irq(s, 36));
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x10) & 0xff, ==, 0x35);
    qtest_readl(s, I2C0 + 0x60);
    g_assert_false(qtest_get_irq(s, 36));
    qtest_quit(s);
}

static void test_reset_clock_irq(void)
{
    for (unsigned core = 0; core < 2; core++) {
        QTestState *s = qtest_init("-machine rp2350");
        g_autofree char *path = g_strdup_printf("/machine/core%u", core);

        setup(s);
        qtest_irq_intercept_in(s, path);
        select_target(s, 0x6b);
        qtest_writel(s, I2C0 + 0x30, 0x200); /* STOP_DET, IRQ36. */
        g_assert_false(qtest_get_irq(s, 36));
        write_reg(s, 3, 0x35);
        g_assert_true(qtest_get_irq(s, 36));
        qtest_readl(s, I2C0 + 0x60);
        g_assert_false(qtest_get_irq(s, 36));
        qtest_writel(s, 0x40022000, 0x10);
        g_assert_cmphex(qtest_readl(s, I2C0 + 0x6c), ==, 0);
        qtest_writel(s, I2C0 + 0x6c, 1); /* Held reset cannot enable. */
        g_assert_cmphex(qtest_readl(s, I2C0 + 0x6c), ==, 0);
        /* Gate only this destination while held reset; readiness follows. */
        qtest_writel(s, 0x400130ac, 0x800);
        qtest_writel(s, 0x40023000, 0x10);
        g_assert_cmphex(qtest_readl(s, 0x40020008) & 0x10, ==, 0);
        qtest_writel(s, 0x400120ac, 0x800);
        g_assert_cmphex(qtest_readl(s, 0x40020008) & 0x10, ==, 0x10);
        qtest_writel(s, I2C0, 0x65);
        qtest_writel(s, I2C0 + 0x1c, 30);
        qtest_writel(s, I2C0 + 0x20, 30);
        select_target(s, 0x6b);
        /* Peripheral reset did not reset the external IMU register file. */
        g_assert_cmphex(read_reg(s, 3), ==, 0x35);
        select_target(s, 0x15);
        write_reg(s, 0xfe, 1);
        qtest_writel(s, SIO + 0x20, 1u << 20);
        qtest_clock_step(s, 10000000);
        qtest_writel(s, SIO + 0x18, 1u << 20);
        qtest_clock_step(s, 50000000);
        qtest_writel(s, I2C0 + 0x10, 0x2a7);
        qtest_clock_step(s, 2000000);
        g_assert_cmphex(qtest_readl(s, I2C0 + 0x80) & 1, ==, 1);
        qtest_clock_step(s, 50000000);
        select_target(s, 0x15);
        g_assert_cmphex(read_reg(s, 0xfe), ==, 0); /* Physical reset20. */
        select_target(s, 0x6b);
        g_assert_cmphex(read_reg(s, 3), ==, 0x35); /* Not shared IMU reset. */
        qtest_system_reset(s);
        setup(s);
        select_target(s, 0x6b);
        g_assert_cmphex(read_reg(s, 3), ==, 0); /* Global reset owns peers. */
        qtest_quit(s);
    }
}

static void test_route_boundaries(void)
{
    /* No mux, wrong input polarity, disabled input, disabled pad drive. */
    for (unsigned fault = 0; fault < 4; fault++) {
        QTestState *s = qtest_init("-machine rp2350");

        setup(s);
        select_target(s, 0x6b);
        switch (fault) {
        case 0:
            qtest_writel(s, IO + 4 + 8 * 12, 31);
            break;
        case 1:
            qtest_writel(s, IO + 4 + 8 * 12, 0x10003);
            break;
        case 2:
            qtest_writel(s, PADS + 4 + 4 * 12, 0x1a);
            break;
        case 3:
            qtest_writel(s, PADS + 4 + 4 * 12, 0xda);
            break;
        }
        qtest_writel(s, I2C0 + 0x10, 3);
        qtest_writel(s, I2C0 + 0x10, 0x235);
        qtest_clock_step(s, 2000000);
        /* A broken wire route must not silently write the IMU. */
        qtest_writel(s, 0x40022000, 0x10);
        qtest_writel(s, IO + 4 + 8 * 12, 3);
        qtest_writel(s, PADS + 4 + 4 * 12, 0x5a);
        qtest_writel(s, 0x40023000, 0x10);
        qtest_writel(s, I2C0, 0x65);
        qtest_writel(s, I2C0 + 0x1c, 30);
        qtest_writel(s, I2C0 + 0x20, 30);
        select_target(s, 0x6b);
        g_assert_cmphex(read_reg(s, 3), ==, 0);
        write_reg(s, 3, 0xa6);
        g_assert_cmphex(read_reg(s, 3), ==, 0xa6);
        select_target(s, 0x16); /* Absent address is not a permissive sink. */
        qtest_writel(s, I2C0 + 0x10, 0x200);
        qtest_clock_step(s, 2000000);
        g_assert_cmphex(qtest_readl(s, I2C0 + 0x80) & 1, ==, 1);
        qtest_quit(s);
    }
}

/*
 * Commands execute synthetic attrs through the native core memory view;
 * they are not firmware execution or a substitute for CPU qualification.
 */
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

static void test_security_touch(void)
{
    QTestState *s = qtest_init("-machine rp2350-i2c-native-fixture");
    uint32_t value = 0;

    setup(s);
    for (unsigned core = 0; core < 2; core++) {
        for (unsigned user = 0; user < 2; user++) {
            unsigned attrs = (core << 3) | user;

            g_assert_cmpuint(cpu_access(s, attrs, I2C0 + 0xfc,
                                       false, &value), !=, 0);
            g_assert_cmpuint(cpu_access(s, attrs | 2, I2C0 + 0xfc,
                                       false, &value), ==, 0);
            g_assert_cmphex(value, ==, 0x44570140);
            g_assert_cmpuint(cpu_access(s, attrs | 6, I2C0 + 0xfc,
                                       false, &value), !=, 0); /* Fetch. */
        }
    }
    qtest_writel(s, 0x40060084, 0xacce00fe); /* NSP, not NSU. */
    for (unsigned core = 0; core < 2; core++) {
        g_assert_cmpuint(cpu_access(s, core << 3, I2C0 + 0xfc,
                                   false, &value), ==, 0);
        g_assert_cmpuint(cpu_access(s, (core << 3) | 1, I2C0 + 0xfc,
                                   false, &value), !=, 0);
    }
    qtest_writel(s, 0x4006000c, 0xacce3000); /* GP12/13 nonsecure. */
    qtest_writel(s, IO + 4 + 8 * 12, 3);
    qtest_writel(s, IO + 4 + 8 * 13, 3);
    qtest_writel(s, 0x40060084, 0xacce00fc); /* Assignment revocation. */
    g_assert_cmphex(qtest_readl(s, IO + 4 + 8 * 12) & 31, ==, 31);
    g_assert_cmphex(qtest_readl(s, IO + 4 + 8 * 13) & 31, ==, 31);
    value = 0x10;
    qtest_writel(s, 0x40060064, 0xacce00fe); /* RESETS admits NSP. */
    g_assert_cmpuint(cpu_access(s, 0, 0x40022000, true, &value), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40020000) & 0x10, ==, 0);
    qtest_writel(s, 0x40060084, 0xacce00fe);
    value = 0x10;
    g_assert_cmpuint(cpu_access(s, 0, 0x40022000, true, &value), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40020000) & 0x10, ==, 0x10);
    qtest_writel(s, 0x40023000, 0x10);
    qtest_writel(s, IO + 4 + 8 * 12, 3);
    qtest_writel(s, IO + 4 + 8 * 13, 3);
    qtest_writel(s, I2C0, 0x65);
    qtest_writel(s, I2C0 + 0x1c, 30);
    qtest_writel(s, I2C0 + 0x20, 30);
    select_target(s, 0x15);
    write_reg(s, 0xfe, 1);
    write_reg(s, 0xfa, 0x71);
    qtest_writel(s, PADS + 4 + 4 * 29, 0x5a);
    qtest_writel(s, IO + 4 + 8 * 29, 5);
    g_assert_cmphex(qtest_readl(s, SIO + 4) & (1u << 29), ==, 1u << 29);
    qtest_writel(s, 0x70000000, 0x123);
    qtest_writel(s, 0x70000004, 0x2ab);
    qtest_writel(s, 0x70000010, 0); /* Down, gesture zero. */
    g_assert_cmphex(qtest_readl(s, 0x7000000c), ==, 1);
    g_assert_cmphex(qtest_readl(s, SIO + 4) & (1u << 29), ==, 0);
    const uint8_t report[] = { 0, 1, 1, 0x23, 2, 0xab };
    for (unsigned i = 0; i < G_N_ELEMENTS(report); i++) {
        g_assert_cmphex(read_reg(s, i + 1), ==, report[i]);
    }
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(qtest_readl(s, SIO + 4) & (1u << 29), ==, 1u << 29);
    qtest_quit(s);
}

static void test_touch_gpio_irq(void)
{
    for (unsigned core = 0; core < 2; core++) {
        QTestState *s = qtest_init("-machine rp2350-i2c-native-fixture");
        g_autofree char *path = g_strdup_printf("/machine/core%u", core);
        uint32_t enable = IO + 0x248 + core * 0x48 + 12;
        uint32_t falling = 4u << 20; /* GP29, falling edge. */

        setup(s);
        select_target(s, 0x15);
        write_reg(s, 0xfe, 1);
        write_reg(s, 0xfa, 0x71);
        qtest_writel(s, PADS + 4 + 4 * 29, 0x5a);
        qtest_writel(s, IO + 4 + 8 * 29, 5);
        qtest_writel(s, IO + 0x230 + 12, 12u << 20);
        qtest_irq_intercept_in(s, path);
        g_assert_false(qtest_get_irq(s, 21));
        g_assert_false(qtest_get_irq(s, 22));
        qtest_writel(s, 0x70000000, 0x123);
        qtest_writel(s, 0x70000004, 0x2ab);
        qtest_writel(s, 0x70000010, 0); /* Public raw touch injection. */
        g_assert_cmphex(qtest_readl(s, 0x7000000c), ==, 1);
        g_assert_cmphex(qtest_readl(s, SIO + 4) & (1u << 29), ==, 0);
        g_assert_cmphex(qtest_readl(s, IO + 0x230 + 12) & falling,
                        ==, falling);
        g_assert_false(qtest_get_irq(s, 21)); /* Masked, not dropped. */
        qtest_writel(s, enable, falling);
        g_assert_true(qtest_get_irq(s, 21));
        g_assert_false(qtest_get_irq(s, 22));
        qtest_clock_step(s, 1000000);
        g_assert_cmphex(qtest_readl(s, SIO + 4) & (1u << 29), ==, 1u << 29);
        g_assert_true(qtest_get_irq(s, 21)); /* Pulse ended; edge retained. */
        qtest_writel(s, 0x4006000c, 1u << 29);
        g_assert_false(qtest_get_irq(s, 21));
        g_assert_true(qtest_get_irq(s, 22)); /* Live security rerouting. */
        const uint8_t report[] = { 0, 1, 1, 0x23, 2, 0xab };
        for (unsigned i = 0; i < G_N_ELEMENTS(report); i++) {
            g_assert_cmphex(read_reg(s, i + 1), ==, report[i]);
        }
        g_assert_true(qtest_get_irq(s, 22)); /* I2C read is not GPIO ack. */
        qtest_writel(s, IO + 0x230 + 12, falling);
        g_assert_false(qtest_get_irq(s, 21));
        g_assert_false(qtest_get_irq(s, 22));
        qtest_quit(s);
    }
}

static void touch_stimulus(QTestState *s, const char *value, bool accepted)
{
    QDict *reply = qtest_qmp(s, "{'execute':'qom-set','arguments':"
                            "{'path':'/machine/i2c-peers/touch',"
                            "'property':'touch','value':%s}}", value);

    g_assert_cmpint(qdict_haskey(reply, "return"), ==, accepted);
    g_assert_cmpint(qdict_haskey(reply, "error"), ==, !accepted);
    qobject_unref(reply);
}

static void assert_touch_report(QTestState *s, const uint8_t expected[6])
{
    qtest_readl(s, I2C0 + 0x60);
    qtest_writel(s, I2C0 + 0x10, 1);
    for (unsigned i = 0; i < 6; i++) {
        qtest_writel(s, I2C0 + 0x10, 0x100 | (i == 0 ? 0x400 : 0) |
                                      (i == 5 ? 0x200 : 0));
    }
    complete(s);
    g_assert_cmpuint(qtest_readl(s, I2C0 + 0x78), ==, 6);
    for (unsigned i = 0; i < 6; i++) {
        g_assert_cmphex(qtest_readl(s, I2C0 + 0x10) & 255, ==, expected[i]);
    }
}

static uint64_t touch_report_reads(QTestState *s)
{
    QDict *reply = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                            "{'path':'/machine/i2c-peers/touch',"
                            "'property':'report-reads'}}");
    uint64_t value = qdict_get_uint(reply, "return");

    qobject_unref(reply);
    return value;
}

static bool touch_irq_asserted(QTestState *s)
{
    QDict *reply = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                            "{'path':'/machine/i2c-peers/touch',"
                            "'property':'irq-asserted'}}");
    bool value = qdict_get_bool(reply, "return");

    qobject_unref(reply);
    return value;
}

static void test_host_touch(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    const uint32_t interrupt = 1u << 29;
    const uint8_t down[] = { 0, 1, 0x01, 0x23, 0x04, 0x2a };
    const uint8_t move[] = { 0, 1, 0x82, 0x47, 0x0a, 0x15 };
    const uint8_t up[] = { 0, 0, 0x40, 0, 0x0f, 0xff };
    const char *invalid[] = {
        "press:4096:1", "release:1:4096", "move:-1:2", "press:1",
        "press:1:2:3", "tap:1:2", "press:1x:2", "press::2",
        "press:99999999999999999999999:2",
    };

    touch_stimulus(s, "press:291:1066", false); /* Reset settling. */
    setup(s);
    select_target(s, 0x15);
    write_reg(s, 0xfe, 1);
    write_reg(s, 0xfa, 0x71);
    qtest_writel(s, PADS + 4 + 4 * 29, 0x4a);
    qtest_writel(s, IO + 4 + 8 * 29, 5);
    g_assert_cmphex(qtest_readl(s, SIO + 4) & interrupt, ==, interrupt);

    g_assert_cmpuint(touch_report_reads(s), ==, 0);
    touch_stimulus(s, "press:291:1066", true);
    g_assert_cmpuint(touch_report_reads(s), ==, 0); /* Not yet read. */
    g_assert_cmphex(qtest_readl(s, SIO + 4) & interrupt, ==, 0);
    g_assert_true(touch_irq_asserted(s));
    qtest_clock_step(s, 999999);
    g_assert_cmphex(qtest_readl(s, SIO + 4) & interrupt, ==, 0);
    g_assert_true(touch_irq_asserted(s));
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, SIO + 4) & interrupt, ==, interrupt);
    g_assert_false(touch_irq_asserted(s));
    assert_touch_report(s, down);
    g_assert_cmpuint(touch_report_reads(s), ==, 1);

    touch_stimulus(s, "move:583:2581", true);
    g_assert_cmphex(qtest_readl(s, SIO + 4) & interrupt, ==, 0);
    assert_touch_report(s, move);
    g_assert_cmphex(qtest_readl(s, SIO + 4) & interrupt, ==, interrupt);
    touch_stimulus(s, "move:583:2581", true);
    g_assert_cmphex(qtest_readl(s, SIO + 4) & interrupt, ==, interrupt);

    touch_stimulus(s, "release:0:4095", true);
    g_assert_cmphex(qtest_readl(s, SIO + 4) & interrupt, ==, 0);
    assert_touch_report(s, up);
    g_assert_cmpuint(touch_report_reads(s), ==, 3);
    for (unsigned i = 0; i < G_N_ELEMENTS(invalid); i++) {
        touch_stimulus(s, invalid[i], false);
    }
    g_assert_cmphex(qtest_readl(s, SIO + 4) & interrupt, ==, interrupt);
    assert_touch_report(s, up); /* Rejection does not mutate the report. */

    qtest_writel(s, SIO + 0x20, 1u << 20); /* External touch reset. */
    touch_stimulus(s, "press:1:2", false);
    qtest_quit(s);
}

static void test_transfer_profile(gconstpointer profile)
{
    const char *mode = profile;
    bool quick = !strcmp(mode, "on");
    g_autofree char *option = !strcmp(mode, "omitted") ? g_strdup("") :
        g_strdup_printf(",quick-mode=%s", mode);
    QTestState *s = qtest_initf("-machine rp2350-i2c-native-fixture%s", option);
    QDict *response;
    uint32_t value = 3;
    int64_t start;

    g_test_message("requested I2C profile=%s", mode);
    response = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                        "{'path':'/machine/i2c0','property':'quick-mode'}}");
    g_assert(qdict_haskey(response, "return"));
    g_assert_cmpint(qdict_get_bool(response, "return"), ==, quick);
    g_test_message("queried I2C quick-mode=%s", quick ? "on" : "off");
    qobject_unref(response);
    response = qtest_qmp(s, "{'execute':'qom-set','arguments':"
                        "{'path':'/machine/i2c0','property':'quick-mode',"
                        "'value':true}}");
    g_assert(qdict_haskey(response, "error")); /* Startup-only configuration. */
    qobject_unref(response);
    setup(s);
    qtest_irq_intercept_in(s, "/machine/core0");
    select_target(s, 0x6b);
    qtest_writel(s, I2C0 + 0x30, 0x200); /* STOP interrupt. */
    start = qtest_clock_step(s, 1);
    qtest_writel(s, I2C0 + 0x10, 3);
    qtest_writel(s, I2C0 + 0x10, 0x2a6);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x34) & 0x240, ==,
                    quick ? 0x200 : 0);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x74), ==, quick ? 0 : 1);
    g_assert_cmpint(qtest_get_irq(s, 36), ==, quick);
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x80), ==, 0);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x74), ==, 0);
    g_assert_true(qtest_get_irq(s, 36));
    g_assert_cmphex(read_reg(s, 3), ==, 0xa6); /* Actual peer side effect. */
    g_test_message("profile=%s start=%" PRId64 " final=%" PRId64,
                   mode, start, qtest_clock_step(s, 1));

    /*
     * STOP must not be synthesized on FIFO starvation. Repeated START
     * reads real retained peer state; the next explicit STOP raises IRQ.
     */
    qtest_readl(s, I2C0 + 0x60);
    qtest_writel(s, I2C0 + 0x10, 3);
    assert_no_stop(s);
    qtest_writel(s, I2C0 + 0x10, 0x500);
    assert_no_stop(s);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x10), ==, 0x8a6);
    qtest_writel(s, I2C0 + 0x10, 0x300);
    complete(s);
    g_assert_true(qtest_get_irq(s, 36));

    select_target(s, 0x16); /* Real missing peer must NACK, not succeed. */
    qtest_writel(s, I2C0 + 0x10, 0x235);
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x80) & 1, ==, 1);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x34) & 0x40, ==, 0x40);

    select_target(s, 0x6b);
    qtest_writel(s, I2C0 + 0x10, 0x27f); /* Unsupported IMU pointer NACK. */
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x80) & 0x1f, ==, 8);

    /*
     * Seventeen real reads: RX depth16 must stall the last command until
     * software drains one byte, rather than spinning at the same deadline.
     */
    qtest_writel(s, I2C0 + 0x6c, 0);
    qtest_writel(s, I2C0, 0x265); /* RX_FIFO_FULL_HLD_CTRL. */
    select_target(s, 0x6b);
    qtest_writel(s, I2C0 + 0x10, 3);
    assert_no_stop(s);
    for (unsigned i = 0; i < 17; i++) {
        qtest_writel(s, I2C0 + 0x10, i == 0 ? 0x500 :
                                      i == 16 ? 0x300 : 0x100);
    }
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x78), ==, 16);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x74), ==, 1);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x34) & 0x24a, ==, 0);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x10), ==, 0x8a6);
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x78), ==, 16);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x74), ==, 0);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x34) & 0x24a, ==, 0x200);
    for (unsigned i = 0; i < 16; i++) {
        g_assert_cmphex(qtest_readl(s, I2C0 + 0x10), ==, 0xa6);
    }
    select_target(s, 0x6b);
    qtest_writel(s, I2C0 + 0x10, 3);
    qtest_clock_step(s, 2000000);
    qtest_writel(s, I2C0 + 0x10, 0x500);
    qtest_clock_step(s, 2000000);
    qtest_writel(s, I2C0 + 0x6c, 3); /* Abort during RX ACK wait. */
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x80) & 0x10000, ==, 0x10000);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x78), ==, 0);

    /* No peer commit while disabled or held reset. */
    select_target(s, 0x6b);
    qtest_writel(s, I2C0 + 0x6c, 0);
    qtest_writel(s, I2C0 + 0x10, 3);
    qtest_writel(s, I2C0 + 0x10, 0x25b);
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x74), ==, 0);
    qtest_writel(s, 0x40022000, 0x10);
    qtest_writel(s, I2C0 + 0x6c, 1);
    qtest_writel(s, I2C0 + 0x10, 0x235);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x6c), ==, 0);
    qtest_writel(s, 0x40023000, 0x10);
    qtest_writel(s, I2C0, 0x65);
    qtest_writel(s, I2C0 + 0x1c, 30);
    qtest_writel(s, I2C0 + 0x20, 30);
    select_target(s, 0x6b);
    g_assert_cmphex(read_reg(s, 3), ==, 0xa6);

    /* Denied CPU writes do not become transfers even in the quick lane. */
    qtest_writel(s, 0x40060084, 0xacce00b8); /* Remove DMA, SU, all NS. */
    g_assert_cmpuint(cpu_access(s, 0, I2C0 + 0x10, true, &value), !=, 0);
    g_assert_cmphex(qtest_readl(s, I2C0 + 0x74), ==, 0);
    /* A real DMA write uses the checked port, not the raw debugger view. */
    for (unsigned allowed = 0; allowed < 2; allowed++) {
        qtest_writel(s, 0x40022000, 4);
        qtest_writel(s, 0x40023000, 4);
        qtest_writel(s, 0x40060084, allowed ? 0xacce00fc : 0xacce00b8);
        qtest_writel(s, I2C0 + 0x3c, 0);
        qtest_writel(s, 0x20004000, 5);
        qtest_writel(s, 0x50000000, 0x20004000);
        qtest_writel(s, 0x50000004, I2C0 + 0x3c);
        qtest_writel(s, 0x50000008, 1);
        qtest_writel(s, 0x5000000c, 0x007e0009);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0x5000000c) & 0x60000000, ==,
                        allowed ? 0 : 0x20000000);
        g_assert_cmphex(qtest_readl(s, I2C0 + 0x3c), ==, allowed ? 5 : 0);
    }
    qtest_quit(s);
}

/* The 3.5-inch board's bus is I2C1 on GPIO34 (SDA) and GPIO35 (SCL). */
#define I2C1 0x40098000u

static void i2c1_setup(QTestState *s)
{
    /* I2C1, IO_BANK0, PADS_BANK0. */
    qtest_writel(s, 0x40023000, 0x260);
    for (unsigned pin = 34; pin <= 35; pin++) {
        qtest_writel(s, PADS + 4 + 4 * pin, 0x4a);
        qtest_writel(s, IO + 4 + 8 * pin, 3);
    }
    qtest_clock_step(s, 10000000);
    qtest_writel(s, I2C1, 0x65);
    qtest_writel(s, I2C1 + 0x1c, 30);
    qtest_writel(s, I2C1 + 0x20, 30);
    qtest_writel(s, I2C1 + 0x6c, 0);
    qtest_writel(s, I2C1 + 4, 0x34); /* AXP2101 */
    qtest_writel(s, I2C1 + 0x6c, 1);
}

static void i2c1_complete(QTestState *s)
{
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x80), ==, 0); /* No abort. */
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x34) & 0x240, ==, 0x200);
}

/* Register write: pointer byte, then data and STOP. */
static void axp_write(QTestState *s, unsigned reg, unsigned value)
{
    qtest_readl(s, I2C1 + 0x60);
    qtest_writel(s, I2C1 + 0x10, reg);
    qtest_writel(s, I2C1 + 0x10, value | 0x200);
    i2c1_complete(s);
}

/* Register read: pointer byte, then READ | STOP | RESTART. */
static unsigned axp_read(QTestState *s, unsigned reg)
{
    qtest_readl(s, I2C1 + 0x60);
    qtest_writel(s, I2C1 + 0x10, reg);
    qtest_writel(s, I2C1 + 0x10, 0x700);
    i2c1_complete(s);
    g_assert_cmpuint(qtest_readl(s, I2C1 + 0x78), ==, 1);
    return qtest_readl(s, I2C1 + 0x10) & 0xff;
}

/* Datasheet 6.10 (p23): 14-bit data, high six bits read first. */
static unsigned axp_adc(QTestState *s, unsigned high)
{
    unsigned msb = axp_read(s, high) & 0x3f;

    return msb << 8 | axp_read(s, high + 1);
}

/*
 * An AXP2101 added to the 3.5-inch board at I2C address 0x34. A typical
 * driver reads REG 30, writes 0x1f and reads it back, then samples REG 00 and
 * the VBUS, VSYS and die ADC pairs. Register meanings are from the AXP2101
 * datasheet V1.0: REG 00 6.13.2.1 (p25), REG 30 6.13.2.30 (p32), REG 38 to
 * 3D 6.13.2.35 to 40 (p33), REG 68 6.13.2.66 (p39). The board's VBUS, VSYS
 * and die values are placeholders; the datasheet gives only the ADC scales.
 */
static void test_axp2101(void)
{
    QTestState *s = qtest_init("-machine rp2350-touch-lcd-3-5 -device "
                               "axp2101,bus=/rp2350-i2c-peers/i2c,address=0x34");

    i2c1_setup(s);
    /* Power-on: VBAT and TS channels enabled (REG 30 = 0x03), others off. */
    g_assert_cmphex(axp_read(s, 0x30), ==, 0x03);
    g_assert_cmphex(axp_read(s, 0x18), ==, 0x0a);
    g_assert_cmphex(axp_read(s, 0x36), ==, 0x80);
    g_assert_cmpuint(axp_adc(s, 0x38), ==, 0);
    /* Write the enables, then verify the whole byte. */
    axp_write(s, 0x30, 0x1f);
    g_assert_cmphex(axp_read(s, 0x30), ==, 0x1f);
    /* Reserved bits 7:6 are read-only zero. */
    axp_write(s, 0x30, 0xdf);
    g_assert_cmphex(axp_read(s, 0x30), ==, 0x1f);
    /* VBUS good, battery absent. */
    g_assert_cmphex(axp_read(s, 0x00) & 0x28, ==, 0x20);
    g_assert_cmphex(axp_read(s, 0x68) & 1, ==, 1); /* Detection enabled. */
    /* REG 01 (6.13.2.2, p26): standby (6:5 = 00), on, tri_charge..not
     * charging (2:0 = 101) is the consistent choice with no battery. */
    g_assert_cmphex(axp_read(s, 0x01), ==, 0x15);
    /* Reserved bits are read-only zero: REG 18[7:4], REG 50[7:5], REG 68[7:1]. */
    axp_write(s, 0x18, 0xff);
    g_assert_cmphex(axp_read(s, 0x18), ==, 0x0f);
    axp_write(s, 0x50, 0xff);
    g_assert_cmphex(axp_read(s, 0x50), ==, 0x1f);
    axp_write(s, 0x68, 0xff);
    g_assert_cmphex(axp_read(s, 0x68), ==, 0x01);
    /* ADC data registers are read-only. */
    g_assert_cmpuint(axp_adc(s, 0x38), ==, 5000);
    g_assert_cmpuint(axp_adc(s, 0x3a), ==, 4800);
    g_assert_cmpuint(axp_adc(s, 0x3c), ==, 0x1c6a);
    /* Compare the whole byte: bits 7:6 would show a stored write. */
    axp_write(s, 0x38, 0xff);
    g_assert_cmphex(axp_read(s, 0x38), ==, 0x13);
    g_assert_cmpuint(axp_adc(s, 0x38), ==, 5000);

    /* Writes auto-increment too: two data bytes fill REG 04 then REG 05. */
    qtest_writel(s, I2C1 + 0x10, 0x04);
    qtest_writel(s, I2C1 + 0x10, 0xa5);
    qtest_writel(s, I2C1 + 0x10, 0x5a | 0x200);
    i2c1_complete(s);
    g_assert_cmphex(axp_read(s, 0x04), ==, 0xa5);
    g_assert_cmphex(axp_read(s, 0x05), ==, 0x5a);

    /*
     * Registers auto-increment within one read transfer: after the pointer
     * byte, two reads (the first without STOP) return the high then low byte
     * of VBUS, 5000 = 0x1388. A fixed pointer would return 0x13 twice.
     */
    qtest_readl(s, I2C1 + 0x60);
    qtest_writel(s, I2C1 + 0x10, 0x38);
    qtest_writel(s, I2C1 + 0x10, 0x500);
    qtest_writel(s, I2C1 + 0x10, 0x300);
    i2c1_complete(s);
    g_assert_cmpuint(qtest_readl(s, I2C1 + 0x78), ==, 2);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x10) & 0xff, ==, 0x13);
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x10) & 0xff, ==, 0x88);
    qtest_quit(s);
}

/* No board creates an AXP2101: without -device nothing answers at 0x34. */
static void test_axp2101_is_optional(void)
{
    QTestState *s = qtest_init("-machine rp2350-touch-lcd-3-5");

    i2c1_setup(s);
    qtest_readl(s, I2C1 + 0x60);
    qtest_writel(s, I2C1 + 0x10, 0x00);
    qtest_writel(s, I2C1 + 0x10, 0x700);
    qtest_clock_step(s, 2000000);
    /* TX_ABRT_SOURCE bit 0: 7-bit address not acknowledged. */
    g_assert_cmphex(qtest_readl(s, I2C1 + 0x80) & 1, ==, 1);
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp2350/i2c-native/atomic", test_atomic);
    qtest_add_func("/rp2350/i2c-native/board-init", test_board_init);
    qtest_add_data_func("/rp2350/i2c-native/retarget-during-stop", "",
                        test_retarget_during_stop);
    qtest_add_data_func("/rp2350/i2c-native/retarget-during-stop-quick",
                        ",quick-mode=on", test_retarget_during_stop);
    qtest_add_func("/rp2350/i2c-native/legacy-input-fixture",
                   test_legacy_input_fixture);
    qtest_add_func("/rp2350/i2c-native/qspi-input-fixture",
                   test_qspi_input_fixture);
    qtest_add_func("/rp2350/i2c-native/stop-boundary", test_stop_boundary);
    qtest_add_func("/rp2350/i2c-native/reset-clock-irq", test_reset_clock_irq);
    qtest_add_func("/rp2350/i2c-native/route-boundaries", test_route_boundaries);
    qtest_add_func("/rp2350/i2c-native/security-touch", test_security_touch);
    qtest_add_func("/rp2350/i2c-native/touch-gpio-irq", test_touch_gpio_irq);
    qtest_add_func("/rp2350/i2c-native/host-touch", test_host_touch);
    qtest_add_func("/rp2350/i2c-native/axp2101", test_axp2101);
    qtest_add_func("/rp2350/i2c-native/axp2101-optional",
                   test_axp2101_is_optional);
    qtest_add_data_func("/rp2350/i2c-native/profile-omitted", "omitted",
                        test_transfer_profile);
    qtest_add_data_func("/rp2350/i2c-native/profile-off", "off",
                        test_transfer_profile);
    qtest_add_data_func("/rp2350/i2c-native/profile-on", "on",
                        test_transfer_profile);
    return g_test_run();
}
