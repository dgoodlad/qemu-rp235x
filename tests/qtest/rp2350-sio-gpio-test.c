/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define SIO 0xd0000000u
#define IO 0x40028000u
#define PADS 0x40038000u

static uint64_t pin_record(QTestState *s, const char *field, unsigned pin)
{
    g_autofree char *property = g_strdup_printf("pin-%s%u", field, pin);
    QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                        "{'path':'/machine/pads0','property':%s}}", property);
    uint64_t value = qdict_get_int(r, "return");

    qobject_unref(r);
    return value;
}

static uint32_t pin_state(QTestState *s, unsigned pin)
{
    g_autofree char *property = g_strdup_printf("pin-state%u", pin);
    QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                        "{'path':'/machine/pads0','property':%s}}", property);
    uint32_t value = qdict_get_int(r, "return");

    qobject_unref(r);
    return value;
}

static void test_latches(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    for (unsigned oe = 0; oe < 2; oe++) {
        for (unsigned hi = 0; hi < 2; hi++) {
            uint32_t reg = SIO + 0x10 + oe * 0x20 + hi * 4;
            uint32_t mask = hi ? 0xff00ffff : UINT32_MAX;

            g_assert_cmphex(qtest_readl(s, reg), ==, 0);
            qtest_writel(s, reg, 0x81234567);
            g_assert_cmphex(qtest_readl(s, reg), ==, 0x81234567 & mask);
            qtest_writel(s, reg + 8, 0x42008100);
            g_assert_cmphex(qtest_readl(s, reg), ==, 0xc323c567 & mask);
            qtest_writel(s, reg + 16, 0x01000401);
            g_assert_cmphex(qtest_readl(s, reg), ==, 0xc223c166 & mask);
            qtest_writel(s, reg + 24, 0x82008006);
            g_assert_cmphex(qtest_readl(s, reg), ==, 0x40234160 & mask);
            qtest_writel(s, 0x4006000c + hi * 4, 0x40004020);
            g_assert_cmphex(qtest_readl(s, reg + 0x20000), ==, 0x40004020);
            qtest_writel(s, reg + 0x20000, 0);
            g_assert_cmphex(qtest_readl(s, reg), ==, 0x00230140 & mask);
            qtest_writel(s, reg + 0x20000 + 8, UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, reg), ==, 0x40234160 & mask);
            qtest_writel(s, reg + 0x20000 + 24, UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, reg), ==, 0x00230140 & mask);
            qtest_writel(s, reg + 0x20000 + 16, UINT32_MAX);
            g_assert_cmphex(qtest_readl(s, reg), ==, 0x00230140 & mask);
            /* Explicit core1 debug port sees the same shared register. */
            g_autofree char *command = g_strdup_printf("xp /1wx 0x%x", reg);
            g_autofree char *expected = g_strdup_printf(": 0x%08x",
                                                       0x00230140 & mask);
            QDict *r = qtest_qmp(s,
                "{'execute':'human-monitor-command','arguments':"
                "{'command-line':%s,'cpu-index':1}}", command);

            g_assert_nonnull(strstr(qdict_get_str(r, "return"), expected));
            qobject_unref(r);
        }
    }
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, SIO + 0x10), ==, 0);
    g_assert_cmphex(qtest_readl(s, SIO + 0x34), ==, 0);
    qtest_quit(s);
}

static void test_mux_pad(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    const unsigned pins[] = { 15, 16, 17, 18, 19, 20, 32, 47 };
    const unsigned truth[4][2] = { {0, 1}, {1, 0}, {0, 0}, {1, 1} };

    qtest_writel(s, 0x40023000, 0x240); /* Release IO_BANK0 and PADS_BANK0. */
    for (unsigned i = 0; i < G_N_ELEMENTS(pins); i++) {
        unsigned pin = pins[i], hi = pin / 32;
        uint32_t ctrl = IO + 8 * pin + 4, pad = PADS + 4 * pin + 4;
        uint32_t bit = 1u << (pin % 32);

        qtest_writel(s, pad, 0x56); /* IE, transparent, default pull/drive. */
        for (unsigned source = 0; source < 4; source++) {
            qtest_writel(s, SIO + (source & 1 ? 0x18 : 0x20) + hi * 4, bit);
            qtest_writel(s, SIO + (source & 2 ? 0x38 : 0x40) + hi * 4, bit);
            for (unsigned out = 0; out < 4; out++) {
                for (unsigned oe = 0; oe < 4; oe++) {
                    qtest_writel(s, ctrl, 5 | out << 12 | oe << 14);
                    g_assert_cmphex(qtest_readl(s, ctrl - 4) & 0x2200, ==,
                        truth[out][source & 1] << 9 | truth[oe][source >> 1] << 13);
                }
            }
        }
        qtest_writel(s, ctrl, 5);
        g_assert_cmpint(pin_state(s, pin) & 3, ==, 3);
        qtest_writel(s, pad, 0x16); /* Outward drive is independent of IE. */
        g_assert_cmpint(pin_state(s, pin) & 3, ==, 3);
        g_assert_cmpint(pin_state(s, pin) & (1u << 28), ==, 0);
        qtest_writel(s, pad, 0xd6); /* OD has priority over OE. */
        g_assert_cmpint(pin_state(s, pin) & 3, ==, 1);
        qtest_writel(s, pad, 0x56);
        qtest_writel(s, pad, 0x156); /* Freeze high and enabled. */
        qtest_writel(s, SIO + 0x20 + hi * 4, bit);
        qtest_writel(s, SIO + 0x40 + hi * 4, bit);
        g_assert_cmpint(pin_state(s, pin) & 3, ==, 3);
        qtest_writel(s, pad, 0x56);
        g_assert_cmpint(pin_state(s, pin) & 3, ==, 0);
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", pin, 1);
        g_assert_cmphex(pin_state(s, pin) & 0x1000003c, ==, 0x1000003c);
        g_assert_cmphex(qtest_readl(s, SIO + 4 + hi * 4) & bit, ==, bit);
        qtest_writel(s, ctrl, 5 | 1u << 16); /* INOVER does not alter raw pad. */
        g_assert_cmphex(pin_state(s, pin) & 0x1800001c, ==, 0x1000001c);
        g_assert_cmphex(qtest_readl(s, SIO + 4 + hi * 4) & bit, ==, 0);
        qtest_writel(s, ctrl, 5);
        qtest_writel(s, pad, 0x156);
        qtest_writel(s, pad, 0x116); /* IE latch remains enabled under ISO. */
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", pin, 0);
        g_assert_cmphex(pin_state(s, pin) & 0x1000003c, ==, 0x10000028);
        qtest_writel(s, pad, 0x16); /* Disable input. */
        g_assert_cmphex(qtest_readl(s, SIO + 4 + hi * 4) & bit, ==, 0);
        qtest_writel(s, ctrl, 31);
        qtest_writel(s, SIO + 0x18 + hi * 4, bit);
        qtest_writel(s, SIO + 0x38 + hi * 4, bit);
        g_assert_cmphex(qtest_readl(s, ctrl - 4) & 0x2200, ==, 0);
    }
    qtest_quit(s);
}

static void test_observation(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    uint64_t generation;

    qtest_writel(s, 0x40023000, 0x240);
    for (unsigned pin = 15; pin <= 20; pin++) {
        uint32_t ctrl = IO + pin * 8 + 4;

        g_assert_cmphex(pin_state(s, pin) & 0x1000000b, ==, 0);
        qtest_writel(s, PADS + pin * 4 + 4, 0x16);
        qtest_writel(s, ctrl, 5);
        generation = pin_record(s, "generation", pin);
        qtest_writel(s, ctrl, 5 | 2u << 12); /* Metadata-only change at low. */
        g_assert_cmpuint(pin_record(s, "generation", pin), >, generation);
        g_assert_cmphex((pin_state(s, pin) >> 16) & 31, ==, 5);
        g_assert_cmphex((pin_state(s, pin) >> 21) & 3, ==, 2);
        qtest_clock_step(s, 37);
        qtest_writel(s, ctrl, 31);
        g_assert_cmpuint(pin_record(s, "time", pin), ==, (pin - 14) * 37);
    }
    /* Peripheral sources remain selected instead of SIO, and expose OUT/OE. */
    qtest_set_irq_in(s, "/machine/io0", "from-spi", 0, 1); /* SPI0 SCK18. */
    qtest_set_irq_in(s, "/machine/io0", "from-spi", 3, 1);
    qtest_set_irq_in(s, "/machine/io0", "from-spi", 2, 1); /* SPI0 TX19. */
    qtest_set_irq_in(s, "/machine/io0", "from-spi", 5, 1);
    for (unsigned pin = 18; pin <= 19; pin++) {
        qtest_writel(s, IO + pin * 8 + 4, 1);
        g_assert_cmphex(pin_state(s, pin) & 0xf03, ==, 0xf03);
        qtest_writel(s, IO + pin * 8 + 4, 5);
        g_assert_cmphex(pin_state(s, pin) & 0xf03, ==, 0);
    }
    for (unsigned block = 0; block < 3; block++) {
        qtest_set_irq_in(s, "/machine/io0", "from-pio", block * 96 + 17, 1);
        qtest_set_irq_in(s, "/machine/io0", "from-pio", block * 96 + 65, 1);
        qtest_writel(s, IO + 17 * 8 + 4, 6 + block);
        g_assert_cmphex(pin_state(s, 17) & 0xf03, ==, 0xf03);
    }
    generation = pin_record(s, "generation", 17);
    qtest_system_reset(s);
    g_assert_cmpuint(pin_record(s, "generation", 17), >, generation);
    g_assert_cmphex(pin_state(s, 17) & 0x10000003, ==, 0);
    qtest_quit(s);
}

static void test_bank0_pad_storage(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    qtest_writel(s, 0x40023000, 0x240);
    /* Exact retained DVP store: GPIO21, STR zero to 0x40038058. */
    g_assert_cmphex(qtest_readl(s, 0x40038058), ==, 0x116);
    qtest_writel(s, 0x40038058, 0);
    g_assert_cmphex(qtest_readl(s, 0x40038058), ==, 0);
    for (unsigned pin = 0; pin < 48; pin++) {
        uint32_t pad = PADS + 4 + pin * 4;
        uint32_t state;

        qtest_writel(s, pad, 0);
        g_assert_cmphex(qtest_readl(s, pad), ==, 0);
        qtest_writel(s, IO + 4 + pin * 8, 0xf01f); /* Force OUT and OE high. */
        state = pin_state(s, pin);
        g_assert_cmphex(state & 3, ==, 3);
        qtest_writel(s, pad + 0x2000, 0x21);
        g_assert_cmphex(qtest_readl(s, pad), ==, 0x21);
        g_assert_cmphex(pin_state(s, pin), ==, state);
        qtest_writel(s, pad + 0x1000, 0x13);
        g_assert_cmphex(qtest_readl(s, pad), ==, 0x32);
        g_assert_cmphex(pin_state(s, pin), ==, state);
        qtest_writel(s, pad + 0x3000, 0x20);
        g_assert_cmphex(qtest_readl(s, pad), ==, 0x12);
        g_assert_cmphex(pin_state(s, pin), ==, state);
        qtest_writel(s, pad, 0xfffffe33); /* Reserved bits are not stored. */
        g_assert_cmphex(qtest_readl(s, pad), ==, 0x33);
        g_assert_cmphex(pin_state(s, pin), ==, state);
        qtest_writel(s, pad, 0x3f);
        /* Both native I2C buses and touch INT have explicit input samples. */
        g_assert_cmphex(qtest_readl(s, pad), ==,
                       pin == 12 || pin == 13 || pin == 22 || pin == 23 ||
                       pin == 29 ? 0x3f : 0x33);
    }
    qtest_writel(s, PADS, 1); /* Voltage switching remains unsupported. */
    g_assert_cmphex(qtest_readl(s, PADS), ==, 0);
    qtest_writel(s, 0x40023000, 0x400);
    qtest_writel(s, 0x40040004, 0); /* QSPI scope remains unchanged. */
    g_assert_cmphex(qtest_readl(s, 0x40040004), ==, 0x156);
    qtest_writel(s, 0x40022000, 0x200); /* Held reset forbids writes. */
    qtest_writel(s, 0x40038058, 0x33);
    g_assert_cmphex(qtest_readl(s, 0x40038058), ==, 0x16);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x40038058), ==, 0x116);
    qtest_quit(s);
}

static void test_pio_publications(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    qtest_writel(s, 0x40023000, 0xa40); /* IO, pads and PIO0. */
    qtest_writel(s, PADS + 4, 0x16);
    qtest_writel(s, IO + 4, 6);
    uint64_t generation = pin_record(s, "generation", 0);

    /* Disabled SMs must not repeatedly publish the same digital levels. */
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(pin_record(s, "generation", 0), ==, generation);
    /* A real forced SET still reaches the pad; repeating it is not an edge. */
    qtest_writel(s, 0x502000dc, 1u << 26); /* SET_COUNT=1, SET_BASE=0. */
    qtest_writel(s, 0x502000d8, 0xe081); /* SET PINDIRS,1. */
    qtest_writel(s, 0x502000d8, 0xe001); /* SET PINS,1. */
    g_assert_cmphex(pin_state(s, 0) & 3, ==, 3);
    generation = pin_record(s, "generation", 0);
    qtest_writel(s, 0x502000d8, 0xe001);
    qtest_clock_step(s, 1000);
    g_assert_cmpuint(pin_record(s, "generation", 0), ==, generation);
    qtest_writel(s, PADS + 4 + 16 * 4, 0x16);
    qtest_writel(s, IO + 4 + 16 * 8, 6);
    qtest_writel(s, 0x50200168, 16);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(pin_state(s, 0) & 3, ==, 0);
    g_assert_cmphex(pin_state(s, 16) & 3, ==, 3);
    qtest_writel(s, 0x40022000, 0x800);
    g_assert_cmphex(pin_state(s, 16) & 3, ==, 0);
    qtest_quit(s);
}

static void test_spi_publications(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    qtest_writel(s, 0x40023000, 0x240); /* IO and pads, SPI held. */
    for (unsigned base = 0; base < 48; base += 4) {
        unsigned instance = (base >> 3) & 1;

        for (unsigned n = 0; n < 6; n++) {
            qtest_set_irq_in(s, "/machine/io0", "from-spi", 6 * instance + n, 0);
        }
        for (unsigned role = 0; role < 4; role++) {
            qtest_writel(s, PADS + 4 + 4 * (base + role), 0x16);
            qtest_writel(s, IO + 4 + 8 * (base + role), 1);
        }
        for (unsigned signal = 0; signal < 3; signal++) {
            unsigned role = signal == 0 ? 2 : signal == 1 ? 1 : 3;
            unsigned pin = base + role;
            unsigned other = (base + 4) % 48;
            uint64_t unrelated = pin_record(s, "generation", other);
            uint64_t other_role = pin_record(s, "generation", base);

            qtest_set_irq_in(s, "/machine/io0", "from-spi",
                             6 * instance + signal, 0x40);
            g_assert_cmphex(pin_state(s, pin) & 3, ==, 1);
            /* Other mux functions and SPI RX consume none of this output. */
            g_assert_cmpuint(pin_record(s, "generation", other), ==, unrelated);
            g_assert_cmpuint(pin_record(s, "generation", base), ==, other_role);
            uint64_t generation = pin_record(s, "generation", pin);

            /* All nonzero IRQ values represent the same digital high. */
            qtest_set_irq_in(s, "/machine/io0", "from-spi",
                             6 * instance + signal, 1);
            g_assert_cmpuint(pin_record(s, "generation", pin), ==, generation);
            qtest_set_irq_in(s, "/machine/io0", "from-spi",
                             6 * instance + 3 + signal, 1);
            g_assert_cmphex(pin_state(s, pin) & 3, ==, 3);
            generation = pin_record(s, "generation", pin);
            qtest_set_irq_in(s, "/machine/io0", "from-spi",
                             6 * instance + 3 + signal, 0x40);
            g_assert_cmpuint(pin_record(s, "generation", pin), ==, generation);
            /* Forced pad output still exposes changes to the raw source. */
            qtest_writel(s, IO + 4 + 8 * pin, 1 | 2u << 12);
            qtest_set_irq_in(s, "/machine/io0", "from-spi",
                             6 * instance + signal, 0);
            g_assert_cmphex(pin_state(s, pin) & 0x101, ==, 0);
            qtest_set_irq_in(s, "/machine/io0", "from-spi",
                             6 * instance + signal, 1);
            g_assert_cmphex(pin_state(s, pin) & 0x101, ==, 0x100);
            qtest_writel(s, IO + 4 + 8 * pin, 31);
            qtest_set_irq_in(s, "/machine/io0", "from-spi",
                             6 * instance + signal, 0);
            qtest_writel(s, IO + 4 + 8 * pin, 1);
            g_assert_cmphex(pin_state(s, pin) & 3, ==, 2);
        }
        /* IO reset/remux publishes the retained current SPI sources. */
        qtest_writel(s, 0x40022000, 0x40);
        qtest_writel(s, 0x40023000, 0x40);
        for (unsigned role = 1; role < 4; role++) {
            qtest_writel(s, IO + 4 + 8 * (base + role), 1);
            g_assert_cmphex(pin_state(s, base + role) & 3, ==, 2);
        }
    }
    qtest_quit(s);
}

static void test_peri_nonsec(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    g_assert_cmphex(qtest_readl(s, SIO + 0x190), ==, 0);
    qtest_writel(s, SIO + 0x190, UINT32_MAX);
    /* A2 measurement: all-ones reads 0x33 on both cores. Bit4 is
     * documented reserved; it is stored with no modelled effect. */
    g_assert_cmphex(qtest_readl(s, SIO + 0x190), ==, 0x33);
    for (unsigned bit = 0; bit < 32; bit++) {
        qtest_writel(s, SIO + 0x190, 1u << bit);
        g_assert_cmphex(qtest_readl(s, SIO + 0x190), ==,
                        bit == 0 || bit == 1 || bit == 4 || bit == 5 ?
                        1u << bit : 0);
    }
    qtest_writel(s, SIO + 0x190, 0x21);
    /* Secure debugger's NS mirror must not change its Secure policy. Actual
     * CPU fault syndromes are checked by test_sio_peri_nonsec.py, not inferred
     * from QTest's unspecified value on a failed read. */
    qtest_writel(s, SIO + 0x20190, 2);
    g_assert_cmphex(qtest_readl(s, SIO + 0x190), ==, 0x21);
    QDict *r = qtest_qmp(s,
        "{'execute':'human-monitor-command','arguments':"
        "{'command-line':'xp /1wx 0xd0000190','cpu-index':1}}");

    g_assert_nonnull(strstr(qdict_get_str(r, "return"), ": 0x00000000"));
    qobject_unref(r);
    /* Delegation never makes SIO reachable by DMA, even for Secure channels.
     * RAM sentinel and policy readback distinguish denial from silent RAZ/WI. */
    qtest_writel(s, 0x40023000, 4);
    for (unsigned context = 0; context < 4; context++) {
        for (unsigned bank = 0; bank < 2; bank++) {
            for (unsigned write = 0; write < 2; write++) {
                uint32_t endpoint = SIO + 0x190 + bank * 0x20000;

                qtest_writel(s, 0x40022000, 4);
                qtest_writel(s, 0x40023000, 4);
                qtest_writel(s, 0x50000480, context);
                qtest_writel(s, 0x20080000, 0x6ab148d2);
                qtest_writel(s, 0x50000000, write ? 0x20080000 : endpoint);
                qtest_writel(s, 0x50000004, write ? endpoint : 0x20080000);
                qtest_writel(s, 0x50000008, 1);
                qtest_writel(s, 0x5000000c, 0x007e0009);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                                write ? 0xa07e0009 : 0xc07e0009);
                g_assert_cmphex(qtest_readl(s, 0x20080000), ==, 0x6ab148d2);
                g_assert_cmphex(qtest_readl(s, SIO + 0x190), ==, 0x21);
            }
        }
    }
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, SIO + 0x190), ==, 0);
    qtest_quit(s);
}

/*
 * The Pico 2 has no parts, so a pin takes its level from whatever drives it
 * from outside, else its own driver, else its pull. Datasheet 9.6 and 9.6.1.
 */
#define PAD_ISO     0x100
#define PAD_OD      0x80
#define PAD_IE      0x40
#define PAD_PUE     0x08
#define PAD_PDE     0x04
#define PAD_KEEPER  (PAD_PUE | PAD_PDE)

static QTestState *pico2_start(void)
{
    QTestState *s = qtest_init("-machine rp2350-pico2,qspi-inputs=2");

    qtest_writel(s, 0x40023000, 0x240);
    return s;
}

/* The two input registers, without the QSPI pins. */
static uint64_t gpio_in(QTestState *s)
{
    return qtest_readl(s, SIO + 4) |
           (uint64_t)(qtest_readl(s, SIO + 8) & 0xffff) << 32;
}

static bool readable(QTestState *s, uint32_t addr)
{
    g_autofree char *command = g_strdup_printf("xp /1wx 0x%x", addr);
    g_autofree char *out = qtest_hmp(s, "%s", command);

    return !strstr(out, "Cannot access memory");
}

static void test_undriven_pulls(void)
{
    static const struct {
        uint16_t pad;
        bool level;
    } steps[] = {
        { PAD_IE, 0 },                          /* Floating: reads low. */
        { PAD_IE | PAD_PUE, 1 },
        { PAD_PUE, 0 },                         /* Input disabled. */
        { PAD_IE | PAD_PUE, 1 },
        { PAD_IE | PAD_KEEPER, 1 },             /* Keeps the high level, */
        { PAD_IE | PAD_PDE, 0 },
        { PAD_IE | PAD_KEEPER, 0 },             /* then the low one. */
        { PAD_IE | PAD_PUE, 1 },
        { PAD_ISO | PAD_IE | PAD_PUE, 1 },
        { PAD_ISO | PAD_PDE, 1 },               /* ISO holds pull and IE. */
        { PAD_IE | PAD_PDE, 0 },
    };
    QTestState *s = pico2_start();

    g_assert_cmphex(gpio_in(s), ==, 0);
    for (unsigned pin = 0; pin < 48; pin++) {
        uint32_t pad = PADS + 4 * pin + 4;

        for (unsigned i = 0; i < G_N_ELEMENTS(steps); i++) {
            qtest_writel(s, pad, steps[i].pad);
            g_assert_cmphex(qtest_readl(s, pad), ==, steps[i].pad);
            g_assert_cmphex(gpio_in(s), ==, (uint64_t)steps[i].level << pin);
        }
    }

    /* Reset turns the pull-up back into the pull-down. */
    qtest_writel(s, PADS + 4, PAD_IE | PAD_PUE);
    g_assert_cmphex(gpio_in(s), ==, 1);
    qtest_system_reset(s);
    qtest_writel(s, 0x40023000, 0x240);
    qtest_writel(s, PADS + 4, PAD_IE | PAD_KEEPER);
    g_assert_cmphex(gpio_in(s), ==, 0);
    qtest_quit(s);
}

static void test_undriven_driver(void)
{
    const unsigned pin = 22;
    const uint32_t bit = 1u << pin, pad = PADS + 4 * pin + 4;
    QTestState *s = pico2_start();

    qtest_writel(s, IO + 8 * pin + 4, 5);
    qtest_writel(s, SIO + 0x38, bit);
    for (unsigned level = 0; level < 2; level++) {
        uint32_t against = PAD_IE | (level ? PAD_PDE : PAD_PUE);
        uint32_t driven = level ? bit : 0;

        /* The driver beats a pull the other way, which returns without it. */
        qtest_writel(s, pad, against);
        qtest_writel(s, SIO + (level ? 0x18 : 0x20), bit);
        g_assert_cmphex(gpio_in(s), ==, driven);
        qtest_writel(s, pad, against | PAD_OD);
        g_assert_cmphex(gpio_in(s), ==, bit - driven);
        qtest_writel(s, pad, against);
        g_assert_cmphex(gpio_in(s), ==, driven);
        qtest_writel(s, SIO + 0x40, bit);
        g_assert_cmphex(gpio_in(s), ==, bit - driven);

        /* The bus keeper holds what was last driven. */
        qtest_writel(s, SIO + 0x38, bit);
        qtest_writel(s, pad, PAD_IE | PAD_KEEPER);
        qtest_writel(s, SIO + 0x40, bit);
        g_assert_cmphex(gpio_in(s), ==, driven);
        qtest_writel(s, SIO + 0x38, bit);

        /* ISO holds the driver, so the pin ignores a change of output. */
        qtest_writel(s, pad, against | PAD_ISO);
        qtest_writel(s, SIO + 0x28, bit);
        g_assert_cmphex(gpio_in(s), ==, driven);
        qtest_writel(s, pad, against);
        g_assert_cmphex(gpio_in(s), ==, bit - driven);
    }
    qtest_quit(s);
}

static void test_undriven_external(void)
{
    const unsigned pin = 9;
    const uint32_t bit = 1u << pin, pad = PADS + 4 * pin + 4;

    for (unsigned level = 0; level < 2; level++) {
        QTestState *s = pico2_start();
        uint32_t against = PAD_IE | (level ? PAD_PDE : PAD_PUE);

        qtest_writel(s, pad, against);
        g_assert_cmphex(gpio_in(s), ==, level ? 0 : bit);
        g_assert_cmphex(pin_state(s, pin) & 0xc, ==, level ? 0 : 4);
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", pin, level);
        g_assert_cmphex(gpio_in(s), ==, level ? bit : 0);
        g_assert_cmphex(pin_state(s, pin) & 0xc, ==, level ? 0xc : 8);
        qtest_writel(s, pad, against ^ PAD_KEEPER);
        qtest_writel(s, pad, against);
        g_assert_cmphex(gpio_in(s), ==, level ? bit : 0);
        qtest_quit(s);
    }
}

/* A change of pull is an edge like any other. */
static void test_undriven_interrupt(void)
{
    const unsigned pin = 9, shift = 4 * (pin % 8);
    const uint32_t raw = IO + 0x230 + 4 * (pin / 8);
    const uint32_t pad = PADS + 4 * pin + 4;
    QTestState *s = pico2_start();

    qtest_irq_intercept_out_named(s, "/machine/io0", "irq");
    qtest_writel(s, pad, PAD_IE | PAD_PDE);
    qtest_writel(s, IO + 0x248 + 4 * (pin / 8), 4u << shift); /* Falling. */
    g_assert_cmphex((qtest_readl(s, raw) >> shift) & 15, ==, 1);
    qtest_writel(s, pad, PAD_IE | PAD_PUE);
    g_assert_cmphex((qtest_readl(s, raw) >> shift) & 15, ==, 0xa);
    g_assert_false(qtest_get_irq(s, 0));
    qtest_writel(s, pad, PAD_IE | PAD_PDE);
    g_assert_cmphex((qtest_readl(s, raw) >> shift) & 15, ==, 0xd);
    g_assert_true(qtest_get_irq(s, 0));
    qtest_quit(s);
}

/* I2C releases its lines and needs the pull-ups to bring them high. */
static void test_undriven_i2c(void)
{
    const uint32_t i2c = 0x40090000;

    for (unsigned pulls = 0; pulls < 2; pulls++) {
        QTestState *s = pico2_start();

        qtest_writel(s, 0x40023000, 0x10);
        for (unsigned pin = 4; pin <= 5; pin++) {
            qtest_writel(s, PADS + 4 * pin + 4,
                         PAD_IE | (pulls ? PAD_PUE : PAD_PDE));
            qtest_writel(s, IO + 8 * pin + 4, 3);
        }
        qtest_writel(s, i2c + 0x1c, 30);
        qtest_writel(s, i2c + 0x20, 30);
        qtest_writel(s, i2c + 0x04, 0x55);
        qtest_writel(s, i2c + 0x6c, 1);
        qtest_writel(s, i2c + 0x10, 0x3a5); /* Read, then stop. */
        qtest_clock_step(s, 2000000);
        /* Nothing answers: an address NACK, and the lines are high again. */
        g_assert_cmphex(qtest_readl(s, i2c + 0x80) & 0x1fffff, ==, pulls);
        g_assert_cmphex(gpio_in(s), ==, pulls ? 0x30 : 0);
        qtest_quit(s);
    }
}

/* Only a board without parts can tell that nothing else drives a pin. */
static void test_undriven_refusal(void)
{
    static const struct {
        const char *machine;
        bool high;
    } cases[] = {
        { "rp2350", false },
        { "rp2350-pico2", false }, /* The high word has QSPI pins. */
        { "rp2350-pico2,qspi-inputs=2", true },
    };

    for (unsigned i = 0; i < G_N_ELEMENTS(cases); i++) {
        QTestState *s = qtest_initf("-machine %s", cases[i].machine);

        if (!i) {
            /* Pin 0 is not connected to any of the board's parts. */
            qtest_writel(s, 0x40023000, 0x240);
            qtest_writel(s, PADS + 4, PAD_IE | PAD_PUE);
            g_assert_cmphex(pin_state(s, 0) & 0x1c, ==, 0);
        } else {
            g_assert_true(readable(s, SIO + 4));
        }
        g_assert_cmpint(readable(s, SIO + 8), ==, cases[i].high);
        qtest_quit(s);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp2350/sio-gpio/peri-nonsec", test_peri_nonsec);
    qtest_add_func("/rp2350/sio-gpio/latches", test_latches);
    qtest_add_func("/rp2350/sio-gpio/mux-pad", test_mux_pad);
    qtest_add_func("/rp2350/sio-gpio/observation", test_observation);
    qtest_add_func("/rp2350/sio-gpio/bank0-pad-storage", test_bank0_pad_storage);
    qtest_add_func("/rp2350/sio-gpio/pio-publications", test_pio_publications);
    qtest_add_func("/rp2350/sio-gpio/spi-publications", test_spi_publications);
    qtest_add_func("/rp2350/sio-gpio/undriven-pulls", test_undriven_pulls);
    qtest_add_func("/rp2350/sio-gpio/undriven-driver", test_undriven_driver);
    qtest_add_func("/rp2350/sio-gpio/undriven-external",
                   test_undriven_external);
    qtest_add_func("/rp2350/sio-gpio/undriven-interrupt",
                   test_undriven_interrupt);
    qtest_add_func("/rp2350/sio-gpio/undriven-i2c", test_undriven_i2c);
    qtest_add_func("/rp2350/sio-gpio/undriven-refusal",
                   test_undriven_refusal);
    return g_test_run();
}
