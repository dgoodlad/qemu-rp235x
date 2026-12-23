/* Native pad-to-panel regression, debugger-origin stimulus, not firmware.
 * Literal asymmetric RGB565 expectations are independent of receiver logic.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define SIO 0xd0000000u
#define SPI 0x40080000u

static void level(QTestState *s, unsigned pin, bool high)
{
    qtest_writel(s, SIO + (high ? 0x18 : 0x20), 1u << pin);
}

static char *get(QTestState *s, const char *property)
{
    QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                        "{'path':'/machine/peripheral/panel','property':%s}}",
                        property);
    char *value = g_strdup(qdict_get_str(r, "return"));
    qobject_unref(r);
    return value;
}

static void byte(QTestState *s, uint8_t v)
{
    qtest_writel(s, SPI + 8, v);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, SPI + 12) & 31, ==, 7);
    qtest_readl(s, SPI + 8);
}

static void packet(QTestState *s, uint8_t cmd, const uint8_t *data, size_t n)
{
    level(s, 17, false);
    level(s, 16, false);
    byte(s, cmd);
    level(s, 16, true);
    for (size_t i = 0; i < n; i++) {
        byte(s, data[i]);
    }
    level(s, 17, true);
}

static QTestState *start_profile(bool clock_before_reset, bool late_cs,
                                bool edge, const char *profile)
{
    QTestState *s = qtest_initf("-M rp2350%s "
        "-device rp2350-panel-receiver,id=panel,pads=/machine/pads0,edge-level=%s",
        profile, edge ? "on" : "off");
    qtest_writel(s, 0x40010048, 0x800);
    qtest_writel(s, 0x40023000, 0xc0244);
    for (unsigned pin = 15; pin <= 20; pin++) {
        qtest_writel(s, 0x40028004 + 8 * pin, pin >= 18 && pin <= 19 ? 1 : 5);
        qtest_writel(s, 0x40038004 + 4 * pin, 0x56);
    }
    if (clock_before_reset) {
        qtest_writel(s, 0x40038004 + 4 * 20, 0xd6);
        qtest_writel(s, SPI, 0x1c7);
        qtest_writel(s, SPI + 16, 2);
        qtest_writel(s, SPI + 4, 2);
    }
    level(s, 17, true);
    qtest_writel(s, SIO + 0x38, (1u << 15) | (1u << 16) |
                 (late_cs ? 0 : 1u << 17) | (1u << 20));
    if (clock_before_reset) {
        /* Only reset publishes: no incidental SCK replay from SIO writes. */
        qtest_writel(s, 0x40038004 + 4 * 20, 0x56);
        qtest_writel(s, 0x40028004 + 8 * 20, 5 | (3 << 12));
    } else {
        level(s, 20, false);
        level(s, 20, true);
        qtest_writel(s, SPI, 0x1c7);
        qtest_writel(s, SPI + 16, 2);
        qtest_writel(s, SPI + 4, 2);
    }
    if (late_cs) {
        qtest_writel(s, SIO + 0x38, 1u << 17);
    }
    return s;
}

static QTestState *start_mode(bool clock_before_reset, bool late_cs, bool edge)
{
    return start_profile(clock_before_reset, late_cs, edge, "");
}

static QTestState *start(bool clock_before_reset, bool late_cs)
{
    return start_mode(clock_before_reset, late_cs, false);
}

/* Exercise both controllers through the single public machine profile. */
static void test_quick_master(gconstpointer data)
{
    unsigned profile = GPOINTER_TO_UINT(data);
    const char *options[] = { "", ",quick-mode=off", ",quick-mode=on" };
    bool quick = profile == 2;

    g_test_message("execution_profile=%s explicit_selection=%u",
                   quick ? "quick-functional" : "accurate", profile != 0);
    for (unsigned port = 0; port < 2; port++) {
        QTestState *s = qtest_initf("-M rp2350%s", options[profile]);
        uint32_t base = SPI + port * 0x8000;
        g_autofree char *path = g_strdup_printf("/machine/spi%u", port);

        qtest_writel(s, 0x40010048, 0x800);
        qtest_writel(s, 0x40023000, 0xc0044);
        /* Motorola modes0..3 and TI,4/8/16 bits. Asymmetric loopback
         * values distinguish bit order, masking and FIFO order mistakes.
         */
        for (unsigned format = 0; format < 5; format++) {
            for (unsigned width = 4; width <= 16; width *= 2) {
                unsigned cr0 = (width - 1) |
                    (format == 4 ? 0x10 : format * 0x40);
                uint16_t mask = (1u << width) - 1;
                qtest_writel(s, base + 4, 0);
                qtest_writel(s, base, cr0);
                qtest_writel(s, base + 16, 2);
                for (unsigned i = 0; i < 8; i++) {
                    qtest_writel(s, base + 8, 0xa531 + 37 * i);
                }
                g_assert_cmphex(qtest_readl(s, base + 12), ==, 0x10);
                qtest_writel(s, base + 4, 3);
                g_assert_cmphex(qtest_readl(s, base + 12), ==,
                                quick ? 0xf : 0x10);
                qtest_clock_step(s, 1000000);
                g_assert_cmphex(qtest_readl(s, base + 12), ==, 0xf);
                for (unsigned i = 0; i < 8; i++) {
                    g_assert_cmphex(qtest_readl(s, base + 8), ==,
                                    (0xa531 + 37 * i) & mask);
                }
                g_assert_cmphex(qtest_readl(s, base + 12), ==, 3);
            }
        }
        /* Microwire response sampling is external, not fabricated TX echo. */
        qtest_writel(s, base + 4, 0);
        qtest_writel(s, base, 0x2f);
        qtest_set_irq_in(s, path, "rx", 0, 1);
        for (unsigned i = 0; i < 8; i++) {
            qtest_writel(s, base + 8, 0x95 + i);
        }
        qtest_writel(s, base + 4, 2);
        g_assert_cmphex(qtest_readl(s, base + 12), ==, quick ? 15 : 16);
        qtest_clock_step(s, 1000000);
        for (unsigned i = 0; i < 8; i++) {
            g_assert_cmphex(qtest_readl(s, base + 8), ==, 0xffff);
        }
        qtest_set_irq_in(s, path, "rx", 0, 0);
        qtest_writel(s, base + 4, 3);
        /* Immediate RX threshold, overrun, latched requests and clear. */
        qtest_irq_intercept_out_named(s, path, "dma-request");
        qtest_writel(s, base, 7);
        qtest_writel(s, base + 0x24, 3);
        qtest_writel(s, base + 0x14, 5);
        for (unsigned i = 0; i < 10; i++) {
            qtest_writel(s, base + 8, 0x91 + i);
            if (!quick) {
                qtest_clock_step(s, 100000);
            }
        }
        g_assert_cmphex(qtest_readl(s, base + 12), ==, 15);
        g_assert_cmphex(qtest_readl(s, base + 0x1c), ==, 5);
        for (unsigned n = 0; n < 4; n++) {
            g_assert_true(qtest_get_irq(s, n));
        }
        for (unsigned i = 0; i < 8; i++) {
            g_assert_cmphex(qtest_readl(s, base + 8), ==, 0x91 + i);
        }
        qtest_writel(s, base + 0x20, 1);
        g_assert_cmphex(qtest_readl(s, base + 0x1c), ==, 0);
        for (unsigned n = 0; n < 2; n++) {
            qtest_set_irq_in(s, path, "dma-clear", n, 1);
        }
        for (unsigned n = 0; n < 4; n++) {
            g_assert_false(qtest_get_irq(s, n));
        }
        /* External slave clocks are never synthesized, even in quick. */
        qtest_writel(s, base + 4, 6);
        qtest_writel(s, base + 8, 0x57);
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, base + 12), ==, 0x12);
        qtest_set_irq_in(s, path, "fss", 0, 0);
        for (unsigned bit = 0; bit < 8; bit++) {
            qtest_set_irq_in(s, path, "rx", 0, (0xa6 >> (7 - bit)) & 1);
            qtest_set_irq_in(s, path, "sck", 0, 1);
            qtest_set_irq_in(s, path, "sck", 0, 0);
        }
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0xa6);
        /* Held reset ignores writes and clears both FIFOs. */
        qtest_writel(s, 0x40022000, 1u << (18 + port));
        qtest_writel(s, base + 8, 0xff);
        qtest_writel(s, 0x40023000, 1u << (18 + port));
        g_assert_cmphex(qtest_readl(s, base + 12), ==, 3);
        /* Clock admission is not bypassed. Queued TX resumes on enable. */
        qtest_writel(s, 0x40010048, 0);
        qtest_writel(s, base, 7);
        qtest_writel(s, base + 16, 2);
        qtest_writel(s, base + 4, 3);
        qtest_writel(s, base + 8, 0x5b);
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, base + 12), ==, 0x12);
        qtest_writel(s, 0x40010048, 0x800);
        g_assert_cmphex(qtest_readl(s, base + 12), ==, quick ? 7 : 0x12);
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0x5b);
        /* Real native DMA denial must not reach the quick DR path. */
        for (unsigned denied = 0; denied < 2; denied++) {
            qtest_writel(s, 0x40022000, 4);
            qtest_writel(s, 0x40023000, 4);
            qtest_writel(s, 0x40060090 + 4 * port,
                         denied ? 0xacce00bc : 0xacce00fc);
            qtest_writel(s, 0x20081000, 0x6d);
            qtest_writel(s, 0x50000000, 0x20081000);
            qtest_writel(s, 0x50000004, base + 8);
            qtest_writel(s, 0x50000008, 1);
            qtest_writel(s, 0x5000000c, 0x00fe0059);
            qtest_clock_step(s, 100000);
            g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                           0x00fe0059 | (denied ? 0xa0000000 : 0));
            g_assert_cmphex(qtest_readl(s, base + 12), ==, denied ? 3 : 7);
            if (!denied) {
                g_assert_cmphex(qtest_readl(s, base + 8), ==, 0x6d);
            }
        }
        qtest_quit(s);
    }
}

static void test_quick_irq(void)
{
    g_test_message("execution_profile=quick-functional");
    QTestState *s = qtest_init("-M rp2350,quick-mode=on");

    qtest_irq_intercept_in(s, "/machine/core0");
    qtest_writel(s, 0x40010048, 0x800);
    qtest_writel(s, 0x40023000, 0xc0044);
    for (unsigned port = 0; port < 2; port++) {
        uint32_t base = SPI + port * 0x8000;

        qtest_writel(s, base, 7);
        qtest_writel(s, base + 16, 2);
        qtest_writel(s, base + 4, 3);
        qtest_writel(s, base + 0x14, 6);
        for (unsigned i = 0; i < 4; i++) {
            qtest_writel(s, base + 8, 0x52 + i);
            g_assert_cmpint(qtest_get_irq(s, 31 + port), ==, i == 3);
        }
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0x52);
        g_assert_false(qtest_get_irq(s, 31 + port));
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, base + 0x1c), ==, 2);
        g_assert_true(qtest_get_irq(s, 31 + port));
        qtest_writel(s, base + 0x20, 2);
        g_assert_false(qtest_get_irq(s, 31 + port));
    }
    qtest_quit(s);
}

static void test_quick_panel(void)
{
    char *images[2];
    const uint8_t bytes[] = {0x3a, 0x55, 0x2a, 0, 3, 0, 4,
                            0x2b, 0, 7, 0, 7, 0x2c,
                            0xf8, 0x13, 0x07, 0xe0};
    g_test_message("execution_profile=quick-functional");
    for (unsigned edge = 0; edge < 2; edge++) {
        QTestState *s = start_profile(false, false, edge,
                                      ",quick-mode=on");
        int64_t now = qtest_clock_set(s, 0);
        level(s, 17, false);
        for (unsigned i = 0; i < ARRAY_SIZE(bytes); i++) {
            level(s, 16, !(i == 0 || i == 2 || i == 7 || i == 12));
            qtest_writel(s, SPI + 8, bytes[i]);
            g_assert_cmphex(qtest_readl(s, SPI + 12), ==, 7);
            g_assert_cmphex(qtest_readl(s, SPI + 8), ==, 0);
        }
        level(s, 17, true);
        g_assert_cmpint(qtest_clock_set(s, 0), ==, now);
        images[edge] = get(s, "gram-rgb565be");
        g_assert_cmpint(strncmp(images[edge] + 4 * (7 * 240 + 3),
                               "f81307e0", 8), ==, 0);
        g_autofree char *status = get(s, "receipt");
        g_assert_nonnull(strstr(status, "errors=0 "));
        g_assert_nonnull(strstr(status, edge ? "fast_bytes=0 " :
                                             "fast_bytes=17 "));
        qtest_quit(s);
    }
    g_assert_cmpstr(images[0], ==, images[1]);
    g_free(images[0]);
    g_free(images[1]);
}

static void test_transfer_oracle(void)
{
    uint32_t trace[2][4000][4];
    char *images[2];

    for (unsigned edge = 0; edge < 2; edge++) {
        QTestState *s = start_mode(false, false, edge);
        const uint8_t format[] = { 0x55 }, cols[] = { 0, 3, 0, 4 };
        const uint8_t rows[] = { 0, 7, 0, 7 };

        qtest_irq_intercept_in(s, "/machine/core0");
        packet(s, 0x3a, format, 1);
        packet(s, 0x2a, cols, 4);
        packet(s, 0x2b, rows, 4);
        level(s, 17, false);
        level(s, 16, false);
        byte(s, 0x2c);
        level(s, 16, true);
        qtest_writel(s, SPI + 0x14, 15);
        /* Four queued bytes cover continuous frames and a real final gap. */
        for (unsigned i = 0; i < 4; i++) {
            qtest_writel(s, SPI + 8, (uint8_t[]){0xf8, 0x13, 0x07, 0xe0}[i]);
        }
        for (unsigned i = 0; i < 4000; i++) {
            qtest_clock_step(s, 10);
            trace[edge][i][0] = qtest_readl(s, SPI + 12);
            trace[edge][i][1] = qtest_readl(s, SPI + 24);
            trace[edge][i][2] = qtest_readl(s, SPI + 28);
            trace[edge][i][3] = qtest_get_irq(s, 31);
        }
        g_assert_cmphex(trace[edge][3999][0], ==, 7);
        level(s, 17, true);
        images[edge] = get(s, "gram-rgb565be");
        g_assert_cmpint(strncmp(images[edge] + 4 * (7 * 240 + 3),
                               "f81307e0", 8), ==, 0);
        g_autofree char *status = get(s, "receipt");
        const char *count = strstr(status, "fast_bytes=");
        g_assert_nonnull(count);
        g_assert_cmpint(g_ascii_strtoull(count + strlen("fast_bytes="), NULL, 10) > 0,
                        ==, !edge);
        qtest_quit(s);
    }
    g_assert_cmpmem(trace[0], sizeof(trace[0]), trace[1], sizeof(trace[1]));
    g_assert_cmpstr(images[0], ==, images[1]);
    g_free(images[0]);
    g_free(images[1]);
}

static void test_pixels(void)
{
    QTestState *s = start(false, false);
    const uint8_t colmod[] = {0x55}, madctl[] = {0};
    const uint8_t cols[] = {0, 3, 0, 4}, rows[] = {0, 7, 0, 9};
    const uint8_t pixels[] = {0xf8, 0, 0x07, 0xe0, 0, 0x1f,
                             0x12, 0x34, 0xab, 0xcd, 0x5a, 0xa5};
    const char *expected[] = {"f800", "07e0", "001f", "1234", "abcd", "5aa5"};

    packet(s, 0x01, NULL, 0);
    packet(s, 0x11, NULL, 0);
    packet(s, 0x36, madctl, 1);
    packet(s, 0x3a, colmod, 1);
    packet(s, 0x29, NULL, 0);
    packet(s, 0x2a, cols, 4);
    packet(s, 0x2b, rows, 4);
    packet(s, 0x2c, pixels, sizeof(pixels));
    g_autofree char *image = get(s, "gram-rgb565be");
    for (unsigned i = 0; i < 6; i++) {
        g_assert_cmpint(strncmp(image + 4 * ((7 + i / 2) * 240 + 3 + i % 2),
                               expected[i], 4), ==, 0);
    }
    /* Unselected wire bytes cannot alter GRAM. */
    byte(s, 0xff);
    g_autofree char *unchanged = get(s, "gram-rgb565be");
    g_assert_cmpstr(image, ==, unchanged);
    g_autofree char *status = get(s, "receipt");
    g_assert_nonnull(strstr(status, "errors=0 "));
    qtest_quit(s);
}

/* Each offset interrupts a different serial prefix. A getter must expose
 * the elapsed phase, not the cached pre-byte state or a completed byte.
 */
static void test_observation_oracle(void)
{
    const unsigned offsets[] = { 1750, 3600, 6000, 12500, 21000 };

    for (unsigned action = 0; action < 8; action++) {
        for (unsigned offset = 0; offset < ARRAY_SIZE(offsets); offset++) {
            uint32_t observed[2][5];
            char *controls[2];

            for (unsigned edge = 0; edge < 2; edge++) {
                QTestState *s = start_mode(false, false, edge);
                if (action == 7) {
                    qtest_writel(s, 0x40023000, 1u << 11);
                    /* WAIT 1 GPIO18: enabling this observer must end batching. */
                    qtest_writel(s, 0x50200048, 0x2092);
                    /* Instruction memory is WO; SM0_INSTR reads current PC. */
                    g_assert_cmphex(qtest_readl(s, 0x502000d8), ==, 0x2092);
                }
                qtest_writel(s, SPI + 16, 20);
                level(s, 17, false);
                level(s, 16, false);
                byte(s, 0x3a);
                level(s, 16, true);
                qtest_writel(s, SPI + 8, 0x55);
                qtest_clock_step(s, offsets[offset]);
                if (action == 0) {
                    QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                        "{'path':'/machine/pads0','property':'pin-state18'}}");
                    observed[edge][0] = qdict_get_int(r, "return");
                    qobject_unref(r);
                } else if (action == 1) {
                    observed[edge][0] = qtest_readl(s, SIO + 4);
                } else if (action == 2) {
                    level(s, 16, false);
                    observed[edge][0] = qtest_readl(s, 0x40028094);
                } else if (action == 3) {
                    level(s, 17, true);
                    observed[edge][0] = qtest_readl(s, 0x40028094);
                } else if (action == 4) {
                    qtest_writel(s, 0x40010048, 0);
                    qtest_clock_step(s, 100000);
                    observed[edge][0] = qtest_readl(s, SPI + 12);
                    g_assert_cmphex(observed[edge][0] & 4, ==, 0);
                    qtest_writel(s, 0x40010048, 0x800);
                } else if (action == 5) {
                    qtest_writel(s, 0x40022000, 1u << 18);
                    observed[edge][0] = qtest_readl(s, SPI + 12);
                    g_assert_cmphex(observed[edge][0], ==, 3);
                } else if (action == 6) {
                    qtest_writel(s, 0x4006000c, 1u << 19);
                    observed[edge][0] = qtest_readl(s, 0x4002809c);
                } else {
                    qtest_writel(s, 0x50200000, 1);
                    observed[edge][0] = qtest_readl(s, 0x50200000);
                    g_assert_cmphex(observed[edge][0] & 1, ==, 1);
                }
                observed[edge][1] = qtest_readl(s, SPI + 12);
                observed[edge][2] = qtest_readl(s, SPI + 24);
                qtest_clock_step(s, 100000);
                observed[edge][3] = qtest_readl(s, SPI + 12);
                observed[edge][4] = qtest_readl(s, SPI + 8);
                g_autofree char *status = get(s, "receipt");
                if (action == 6) {
                    g_assert_null(strstr(status, "errors=0 "));
                } else {
                    g_assert_nonnull(strstr(status, "errors=0 "));
                }
                const char *control = strstr(status, "control=");
                controls[edge] = g_strndup(control, strcspn(control, " "));
                if (action < 2 || action == 4 || action == 7) {
                    g_assert_cmpstr(controls[edge], ==, "control=5501");
                }
                qtest_quit(s);
            }
            g_assert_cmpmem(observed[0], sizeof(observed[0]),
                            observed[1], sizeof(observed[1]));
            g_assert_cmpstr(controls[0], ==, controls[1]);
            g_free(controls[0]);
            g_free(controls[1]);
        }
    }
}

static void test_admission(void)
{
    for (unsigned observer = 0; observer < 8; observer++) {
        QTestState *s = start(false, false);

        if (observer == 0) {
            qtest_writel(s, 0x40028250, 15u << 8); /* GP18 GPIO IRQ. */
        } else if (observer == 1) {
            qtest_set_irq_in(s, "/machine/io0", "edge-demand", 18, 1);
        } else if (observer == 2) {
            qtest_irq_intercept_out_named(s, "/machine/pads0", "digital-state");
        } else if (observer == 3) {
            qtest_writel(s, 0x40023000, 1u << 11);
            qtest_writel(s, 0x50200048, 0x2092); /* WAIT1 GPIO18. */
            qtest_writel(s, 0x50200000, 1);
            g_assert_cmphex(qtest_readl(s, 0x50200000) & 1, ==, 1);
        } else if (observer == 4) {
            /* A second physical SCK route is not a plain panel-only bus. */
            qtest_writel(s, 0x40028004 + 8 * 2, 1);
        } else if (observer == 5) {
            qtest_irq_intercept_out_named(s, "/machine/spi0", "serial");
        } else {
            qtest_irq_intercept_out_named(s, "/machine/io0",
                observer == 6 ? "digital-state" : "out-to-pad");
        }
        const uint8_t format[] = {0x55};
        packet(s, 0x3a, format, 1);
        g_autofree char *status = get(s, "receipt");
        g_test_message("observer=%u %s", observer, status);
        g_assert_nonnull(strstr(status, "errors=0 "));
        g_assert_nonnull(strstr(status, "control=5501 "));
        g_assert_nonnull(strstr(status, "fast_bytes=0"));
        qtest_quit(s);
    }
}

static uint64_t receipt_count(QTestState *s, const char *key)
{
    g_autofree char *status = get(s, "receipt");
    const char *value = strstr(status, key);

    g_assert_nonnull(value);
    return g_ascii_strtoull(value + strlen(key), NULL, 10);
}

/* PIO0 drives the 3.5-inch panel, one byte per FIFO word. */
static QTestState *start_pio_panel(const char *options)
{
    QTestState *s = qtest_initf("-M rp2350,board=touch-lcd-3-5%s "
        "-device rp2350-pio-panel-receiver,id=panel,pads=/machine/pads0",
        options);

    qtest_writel(s, 0x40023000, 0xa40); /* IO, pads and PIO0. */
    for (unsigned pin = 18; pin <= 23; pin++) {
        qtest_writel(s, 0x40028004 + 8 * pin, pin < 20 ? 6 : 5);
        qtest_writel(s, 0x40038004 + 4 * pin, 0x56);
    }
    qtest_writel(s, SIO + 0x38, 15u << 20);
    level(s, 23, true);
    qtest_writel(s, 0x502000dc, (2u << 26) | (18 << 5));
    qtest_writel(s, 0x502000d8, 0xe083); /* SET PINDIRS,3 */
    qtest_clock_step(s, 1000);
    qtest_writel(s, 0x502000dc, (1u << 29) | (1u << 20) | (18 << 10) | 19);
    qtest_writel(s, 0x502000cc, 3 << 12); /* Wrap after JMP. */
    qtest_writel(s, 0x502000d0, 0);       /* Shift left. */
    qtest_writel(s, 0x50200048, 0x80a0); /* PULL BLOCK */
    qtest_writel(s, 0x5020004c, 0xe027); /* SET X,7 */
    qtest_writel(s, 0x50200050, 0x6001); /* OUT PINS,1 SIDE 0 */
    qtest_writel(s, 0x50200054, 0x1042); /* JMP X--,2 SIDE 1 */
    qtest_writel(s, 0x50200010, 0x3a000000); /* COLMOD */
    qtest_writel(s, 0x50200000, 1);
    return s;
}

/*
 * The final bit leaves the accelerated loop and must still see the last
 * published pins.
 */
static void test_pio_panel(void)
{
    const char *options[] = { "", ",quick-mode=on",
                              ",quick-mode=on,fast-mode=on" };

    for (unsigned i = 0; i < ARRAY_SIZE(options); i++) {
        QTestState *s = start_pio_panel(options[i]);

        qtest_clock_step(s, 100000);
        g_assert_cmpuint(receipt_count(s, "edges="), ==, 8);
        uint64_t bits = receipt_count(s, "fast_bits=");
        g_assert_cmpuint(bits, ==, i == 2 ? 7 : 0);

        /* Enabling GPIO18 IRQs forces per-edge fallback even in fast. */
        qtest_writel(s, 0x40028250, 15u << 8);
        level(s, 20, true);
        qtest_writel(s, 0x50200010, 0x55000000);
        qtest_clock_step(s, 100000);
        g_assert_cmpuint(receipt_count(s, "edges="), ==, 16);
        g_assert_cmpuint(receipt_count(s, "fast_bits="), ==, bits);
        g_assert_cmpuint(receipt_count(s, "errors="), ==, 0);
        g_autofree char *status = get(s, "receipt");
        g_assert_nonnull(strstr(status, "control=5501 "));
        qtest_quit(s);
    }
}

static void test_pio_early_cs(void)
{
    for (unsigned quick = 0; quick <= 1; quick++) {
        QTestState *s = start_pio_panel(quick ? ",quick-mode=on" : "");

        qtest_clock_step(s, 100000);
        g_assert_cmpuint(receipt_count(s, "edges="), ==, 8);
        level(s, 20, true); /* COLMOD parameter */
        qtest_writel(s, 0x50200010, 0x55000000);
        /*
         * At the reset clock (12 MHz), 12 cycles allow PULL, SET and
         * five OUT/JMP pairs. Quick publishes the remaining pairs early.
         */
        qtest_clock_step(s, 1000);
        level(s, 21, true); /* Deselect before the last clock. */
        qtest_clock_step(s, 100000);
        g_autofree char *status = get(s, "receipt");
        uint64_t edges = receipt_count(s, "edges=") - 8;

        g_test_message("early CS quick=%u data edges=%" PRIu64 " %s",
                       quick, edges, status);
        g_assert_cmpuint(edges, ==, quick ? 8 : 5);
        g_assert_nonnull(strstr(status, quick ? "control=5501 " :
                                                "control=601 "));
        g_assert_cmpuint(receipt_count(s, "errors="), ==, 0);
        qtest_quit(s);
    }
}

/* Cumulative backlight observations; a window is the difference of two. */
typedef struct { uint64_t edges, high_ns, driven_ns; } Backlight;

static Backlight backlight_now(QTestState *s)
{
    return (Backlight){ receipt_count(s, "backlight_edges="),
                        receipt_count(s, "backlight_high_ns="),
                        receipt_count(s, "backlight_driven_ns=") };
}

/* The decoder's backlight input, which gates what a viewer would see. */
static bool decoder_backlight(QTestState *s)
{
    QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
        "{'path':'/machine/peripheral/panel/decoder',"
        "'property':'backlight-input'}}");
    bool value = qdict_get_bool(r, "return");

    qobject_unref(r);
    return value;
}

static void pio_pin(QTestState *s, uint32_t base, bool high)
{
    qtest_writel(s, base + 0xd8, high ? 0xe001 : 0xe000); /* SET PINS,x */
}

/*
 * Drive the 3.5-inch backlight (GPIO22) from PIO0, FUNCSEL 6 (datasheet 9.4,
 * p540). The receipt must then show the level, and the
 * cumulative edge, high-time and driven-time counters must tell a steady on,
 * a steady off and a pulsed backlight apart over any window.
 */
static void test_pio_backlight(void)
{
    QTestState *s = qtest_init("-M rp2350,board=touch-lcd-3-5 "
        "-device rp2350-pio-panel-receiver,id=panel,pads=/machine/pads0");
    const uint32_t pio0 = 0x50200000;
    Backlight a, b;

    qtest_writel(s, 0x40023000, 0xa40); /* IO, pads and PIO0. */
    qtest_writel(s, 0x40028004 + 8 * 22, 6);
    qtest_writel(s, 0x40038004 + 4 * 22, 0x56);
    qtest_writel(s, pio0 + 0xdc, (1u << 26) | (22 << 5)); /* SET pin 22 */
    qtest_writel(s, pio0 + 0xd8, 0xe081); /* SET PINDIRS,1 */

    /* Off: no edges, no high time, and the time driven keeps counting. */
    pio_pin(s, pio0, false);
    qtest_clock_step(s, 1000000);
    g_assert_cmpuint(receipt_count(s, "backlight="), ==, 0);
    a = backlight_now(s);
    qtest_clock_step(s, 2000000);
    b = backlight_now(s);
    g_assert_cmpuint(b.edges - a.edges, ==, 0);
    g_assert_cmpuint(b.high_ns - a.high_ns, ==, 0);
    g_assert_cmpuint(b.driven_ns - a.driven_ns, ==, 2000000);

    /* On: the level is reported and all driven time is high time. */
    pio_pin(s, pio0, true);
    qtest_clock_step(s, 1000000);
    g_assert_cmpuint(receipt_count(s, "backlight="), ==, 1);
    a = backlight_now(s);
    qtest_clock_step(s, 2000000);
    b = backlight_now(s);
    g_assert_cmpuint(b.edges - a.edges, ==, 0);
    g_assert_cmpuint(b.high_ns - a.high_ns, ==, 2000000);
    g_assert_cmpuint(b.driven_ns - a.driven_ns, ==, 2000000);

    /* Pulsed at 25% over four periods of 1 ms: eight edges. */
    a = backlight_now(s);
    for (unsigned period = 0; period < 4; period++) {
        pio_pin(s, pio0, false);
        qtest_clock_step(s, 750000);
        pio_pin(s, pio0, true);
        qtest_clock_step(s, 250000);
    }
    b = backlight_now(s);
    g_assert_cmpuint(b.edges - a.edges, ==, 8);
    g_assert_cmpuint(b.driven_ns - a.driven_ns, ==, 4000000);
    g_assert_cmpuint(b.high_ns - a.high_ns, >, 4000000 * 20 / 100);
    g_assert_cmpuint(b.high_ns - a.high_ns, <, 4000000 * 30 / 100);

    /* PIO1 and PIO2 (FUNCSEL 7 and 8) are PIO drivers too. */
    for (unsigned n = 1; n < 3; n++) {
        uint32_t base = pio0 + 0x100000 * n;

        qtest_writel(s, 0x40023000, 1u << (11 + n));
        qtest_writel(s, 0x40028004 + 8 * 22, 6 + n);
        qtest_writel(s, base + 0xdc, (1u << 26) | (22 << 5));
        qtest_writel(s, base + 0xd8, 0xe081);
        pio_pin(s, base, false);
        qtest_clock_step(s, 1000);
        g_assert_cmpuint(receipt_count(s, "backlight="), ==, 0);
        pio_pin(s, base, true);
        qtest_clock_step(s, 1000);
        g_assert_cmpuint(receipt_count(s, "backlight="), ==, 1);
    }

    /* The existing SIO path (FUNCSEL 5) still reports and counts. */
    qtest_writel(s, 0x40028004 + 8 * 22, 5);
    qtest_writel(s, SIO + 0x38, 1u << 22); /* OE set */
    level(s, 22, false);
    a = backlight_now(s);
    level(s, 22, true);
    g_assert_cmpuint(receipt_count(s, "backlight="), ==, 1);
    b = backlight_now(s);
    g_assert_cmpuint(b.edges - a.edges, ==, 1);
    g_assert_cmpuint(receipt_count(s, "errors="), ==, 0);
    g_assert_true(decoder_backlight(s));

    /*
     * The pin is available only while driven by SIO or PIO. Any other
     * function (SPI 1, I2C 3, PWM 4, null 31) leaves the receipt at 0, adds
     * no driven or high time, and the decoder must follow the receipt,
     * including when the pin was high on the way out. IO overrides force the
     * pad to drive high under each of them, so only the function rules it out.
     */
    static const unsigned others[] = { 1, 3, 4, 31 };
    for (unsigned i = 0; i < ARRAY_SIZE(others); i++) {
        qtest_writel(s, 0x40028004 + 8 * 22, 5);
        level(s, 22, true);
        g_assert_cmpuint(receipt_count(s, "backlight="), ==, 1);
        g_assert_true(decoder_backlight(s));
        qtest_writel(s, 0x40028004 + 8 * 22, others[i] | 3u << 12 | 3u << 14);
        g_assert_cmpuint(receipt_count(s, "backlight="), ==, 0);
        g_assert_false(decoder_backlight(s));
        a = backlight_now(s);
        qtest_clock_step(s, 1000000);
        b = backlight_now(s);
        g_assert_cmpuint(b.edges, ==, a.edges);
        g_assert_cmpuint(b.high_ns, ==, a.high_ns);
        g_assert_cmpuint(b.driven_ns, ==, a.driven_ns);
        g_assert_cmpuint(receipt_count(s, "backlight="), ==, 0);
    }

    /* An undriven pad (output enable clear) is unavailable too. */
    qtest_writel(s, 0x40028004 + 8 * 22, 5);
    level(s, 22, true);
    g_assert_true(decoder_backlight(s));
    qtest_writel(s, SIO + 0x40, 1u << 22); /* OE clear */
    g_assert_cmpuint(receipt_count(s, "backlight="), ==, 0);
    g_assert_false(decoder_backlight(s));
    a = backlight_now(s);
    qtest_clock_step(s, 1000000);
    b = backlight_now(s);
    g_assert_cmpuint(b.high_ns, ==, a.high_ns);
    g_assert_cmpuint(b.driven_ns, ==, a.driven_ns);

    /* Driven again, the pin is available and the decoder sees it on. */
    qtest_writel(s, SIO + 0x38, 1u << 22);
    g_assert_cmpuint(receipt_count(s, "backlight="), ==, 1);
    g_assert_true(decoder_backlight(s));
    g_assert_cmpuint(receipt_count(s, "errors="), ==, 0);
    qtest_quit(s);
}

static void test_route_cache(void)
{
    QTestState *s = start(false, false);

    level(s, 17, false);
    level(s, 16, false);
    byte(s, 0);
    uint64_t before = receipt_count(s, "route_checks=");
    for (unsigned i = 0; i < 64; i++) {
        byte(s, 0);
    }
    g_assert_cmpuint(receipt_count(s, "route_checks=") - before, <=, 1);
    g_assert_cmpuint(receipt_count(s, "fast_bytes="), ==, 65);
    qtest_quit(s);
}

static void test_cache_invalidation(void)
{
    for (unsigned change = 0; change < 9; change++) {
        char *images[2];

        for (unsigned edge = 0; edge < 2; edge++) {
            QTestState *s = start_mode(false, false, edge);
            const uint8_t format[] = {0x55};

            if (change == 7) {
                qtest_writel(s, 0x40023000, 1u << 11);
                qtest_writel(s, 0x50200048, 0x2092);
                g_assert_cmphex(qtest_readl(s, 0x502000d8), ==, 0x2092);
            }
            packet(s, 0x3a, format, 1);
            level(s, 17, false);
            level(s, 16, false);
            byte(s, 0x2c);
            level(s, 16, true);
            byte(s, 0x12); /* Warm eligibility before attaching the observer. */
            uint64_t before = receipt_count(s, "fast_bytes=");
            g_assert_cmpuint(before > 0, ==, !edge);
            if (change == 0) {
                qtest_writel(s, 0x40028250, 15u << 8);
            } else if (change == 1) {
                qtest_set_irq_in(s, "/machine/io0", "edge-demand", 18, 1);
            } else if (change == 2) {
                qtest_set_irq_in(s, "/machine/pads0", "edge-demand", 18, 1);
            } else if (change == 3) {
                qtest_irq_intercept_out_named(s, "/machine/spi0", "serial");
            } else if (change == 4) {
                qtest_irq_intercept_out_named(s, "/machine/io0", "digital-state");
            } else if (change == 5) {
                qtest_irq_intercept_out_named(s, "/machine/pads0", "digital-state");
            } else if (change == 6) {
                qtest_writel(s, 0x40028004 + 8 * 2, 1);
            } else if (change == 7) {
                qtest_writel(s, 0x50200000, 1);
                g_assert_cmphex(qtest_readl(s, 0x50200000) & 1, ==, 1);
            } else {
                qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 19, 0);
            }
            /* No intervening SIO/MMIO control may mask a missing invalidation. */
            byte(s, 0x34);
            g_assert_cmpuint(receipt_count(s, "fast_bytes="), ==, before);
            g_autofree char *status = get(s, "receipt");
            g_assert_nonnull(strstr(status, "errors=0 "));
            images[edge] = get(s, "gram-rgb565be");
            g_assert_cmpint(strncmp(images[edge], "1234", 4), ==, 0);
            qtest_quit(s);
        }
        g_assert_cmpstr(images[0], ==, images[1]);
        g_free(images[0]);
        g_free(images[1]);
    }
}

static void test_cache_recovery(void)
{
    char *images[2];

    for (unsigned edge = 0; edge < 2; edge++) {
        QTestState *s = start_mode(false, false, edge);
        const uint8_t format[] = {0x55};

        packet(s, 0x3a, format, 1);
        level(s, 17, false);
        level(s, 16, false);
        byte(s, 0x2c);
        level(s, 16, true);
        qtest_writel(s, 0x40023000, 1u << 11);
        /* SM1 delays, then raises IRQ0. Disabled SM0 has a forced WAIT1 IRQ0. */
        qtest_writel(s, 0x50200048, 0xbf42); /* MOV Y,Y [31]. */
        qtest_writel(s, 0x5020004c, 0xc000); /* IRQ SET 0. */
        qtest_writel(s, 0x502000e0, 0x1000000);
        qtest_writel(s, 0x502000e4, 1u << 12);
        qtest_writel(s, 0x502000d8, 0x20c0);
        qtest_writel(s, 0x50200000, 2);
        g_assert_cmphex(qtest_readl(s, 0x502000cc) >> 31, ==, 1);
        uint64_t before = receipt_count(s, "fast_bytes=");
        byte(s, 0x12);
        g_assert_cmpuint(receipt_count(s, "fast_bytes="), ==, before);
        qtest_clock_step(s, 2000000);
        g_assert_cmphex(qtest_readl(s, 0x502000cc) >> 31, ==, 0);
        /* No control write: autonomous PIO completion must restore eligibility. */
        byte(s, 0x34);
        g_assert_cmpuint(receipt_count(s, "fast_bytes="), ==, before + !edge);
        images[edge] = get(s, "gram-rgb565be");
        g_assert_cmpint(strncmp(images[edge], "1234", 4), ==, 0);
        qtest_quit(s);
    }
    g_assert_cmpstr(images[0], ==, images[1]);
    g_free(images[0]);
    g_free(images[1]);
}

static void test_reconnected_peer(void)
{
    char *images[2];

    for (unsigned edge = 0; edge < 2; edge++) {
        QTestState *s = start_mode(false, false, edge);
        const uint8_t format[] = {0x55};

        packet(s, 0x3a, format, 1);
        level(s, 17, false);
        level(s, 16, false);
        byte(s, 0x2c);
        level(s, 16, true);
        qtest_writel(s, SPI + 16, 20);
        byte(s, 0xff);
        QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
            "{'path':'/machine/pads0','property':'digital-state[19]'}}");
        g_autofree char *target = g_strdup(qdict_get_str(r, "return"));
        qobject_unref(r);
        uint64_t before = receipt_count(s, "fast_bytes=");
        qtest_writel(s, SPI + 8, 0xff);
        qtest_writel(s, SPI + 8, 0xff);
        qtest_clock_step(s, 6000);
        qtest_qmp_assert_success(s, "{'execute':'qom-set','arguments':"
            "{'path':'/machine/pads0','property':'digital-state[19]','value':''}}");
        qtest_set_irq_in(s, "/machine/pads0", "input-fixture", 19, 1);
        qtest_qmp_assert_success(s, "{'execute':'qom-set','arguments':"
            "{'path':'/machine/pads0','property':'digital-state[19]','value':%s}}",
            target);
        /* Constant queued TX avoids a publication that could refresh the peer. */
        qtest_clock_step(s, 100000);
        g_assert_cmpuint(receipt_count(s, "fast_bytes="), ==, before);
        images[edge] = get(s, "gram-rgb565be");
        g_assert_cmpint(strncmp(images[edge], "ffff", 4), ==, 0);
        g_autofree char *status = get(s, "receipt");
        g_assert_nonnull(strstr(status, "errors=0 "));
        qtest_quit(s);
    }
    g_assert_cmpstr(images[0], ==, images[1]);
    g_free(images[0]);
    g_free(images[1]);
}

static void test_rewire_prefix(void)
{
    const unsigned offsets[] = {1750, 3600, 6000, 12500, 21000};
    const char *paths[] = {"/machine/spi0", "/machine/io0", "/machine/pads0"};
    const char *outputs[] = {"serial", "digital-state", "digital-state"};

    for (unsigned wire = 0; wire < ARRAY_SIZE(paths); wire++) {
        for (unsigned at = 0; at < ARRAY_SIZE(offsets); at++) {
            char *images[2];
            uint32_t status[2][3];

            for (unsigned edge = 0; edge < 2; edge++) {
                QTestState *s = start_mode(false, false, edge);
                const uint8_t format[] = {0x55};
                packet(s, 0x3a, format, 1);
                qtest_writel(s, SPI + 16, 20);
                level(s, 17, false);
                level(s, 16, false);
                byte(s, 0x2c);
                level(s, 16, true);
                byte(s, 0x12);
                qtest_writel(s, SPI + 8, 0x34);
                qtest_clock_step(s, offsets[at]);
                qtest_irq_intercept_out_named(s, paths[wire], outputs[wire]);
                status[edge][0] = qtest_readl(s, SPI + 12);
                qtest_clock_step(s, 100000);
                status[edge][1] = qtest_readl(s, SPI + 12);
                status[edge][2] = qtest_readl(s, SPI + 8);
                uint64_t before = receipt_count(s, "fast_bytes=");
                byte(s, 0xab);
                byte(s, 0xcd);
                g_assert_cmpuint(receipt_count(s, "fast_bytes="), ==, before);
                images[edge] = get(s, "gram-rgb565be");
                g_assert_cmpint(strncmp(images[edge], "1234abcd", 8), ==, 0);
                g_autofree char *receipt = get(s, "receipt");
                g_assert_nonnull(strstr(receipt, "errors=0 "));
                qtest_quit(s);
            }
            g_assert_cmpmem(status[0], sizeof(status[0]), status[1], sizeof(status[1]));
            g_assert_cmpstr(images[0], ==, images[1]);
            g_free(images[0]);
            g_free(images[1]);
        }
    }
}

static void test_observer_trace(void)
{
    for (unsigned io = 0; io < 2; io++) {
        bool trace[2][400][2];

        for (unsigned edge = 0; edge < 2; edge++) {
            QTestState *s = start_mode(false, false, edge);
            qtest_writel(s, SPI + 16, 20);
            level(s, 17, false);
            level(s, 16, false);
            byte(s, 0x3a);
            level(s, 16, true);
            qtest_irq_intercept_out_named(s,
                io ? "/machine/io0" : "/machine/spi0",
                io ? "out-to-pad" : "serial");
            qtest_writel(s, SPI + 8, 0x55);
            unsigned transitions = 0;
            bool previous = true;
            for (unsigned i = 0; i < 400; i++) {
                qtest_clock_step(s, 100);
                trace[edge][i][0] = qtest_get_irq(s, io ? 18 : 0);
                trace[edge][i][1] = qtest_get_irq(s, io ? 19 : 2);
                transitions += trace[edge][i][0] != previous;
                previous = trace[edge][i][0];
            }
            g_assert_cmpuint(transitions, ==, 16);
            g_autofree char *status = get(s, "receipt");
            g_assert_nonnull(strstr(status, "errors=0 "));
            g_assert_nonnull(strstr(status, "control=5501 "));
            qtest_quit(s);
        }
        g_assert_cmpmem(trace[0], sizeof(trace[0]), trace[1], sizeof(trace[1]));
    }
}

static void test_request_oracle(void)
{
    uint32_t trace[2][8000][7];

    for (unsigned edge = 0; edge < 2; edge++) {
        QTestState *s = start_mode(false, false, edge);
        qtest_irq_intercept_out_named(s, "/machine/spi0", "dma-request");
        level(s, 17, false);
        level(s, 16, false);
        qtest_writel(s, SPI + 0x24, 3);
        qtest_writel(s, SPI + 0x14, 15);
        for (unsigned i = 0; i < 8; i++) {
            qtest_writel(s, SPI + 8, 0);
        }
        for (unsigned i = 0; i < 8000; i++) {
            if (i == 400 || i == 401) {
                for (unsigned n = 0; n < 2; n++) {
                    qtest_set_irq_in(s, "/machine/spi0", "dma-clear", n,
                                     i == 400);
                }
            }
            if (i == 6000) {
                /* Full RX must not backpressure another pair of bytes. */
                qtest_writel(s, SPI + 8, 0);
                qtest_writel(s, SPI + 8, 0);
            }
            qtest_clock_step(s, 10);
            for (unsigned n = 0; n < 4; n++) {
                trace[edge][i][n] = qtest_get_irq(s, n);
            }
            trace[edge][i][4] = qtest_readl(s, SPI + 12);
            trace[edge][i][5] = qtest_readl(s, SPI + 24);
            trace[edge][i][6] = qtest_readl(s, SPI + 28);
        }
        for (unsigned n = 0; n < 4; n++) {
            g_assert_cmpuint(trace[edge][400][n], ==, 0);
        }
        g_assert_cmphex(trace[edge][7999][4], ==, 15);
        g_assert_cmphex(trace[edge][7999][5] & 1, ==, 1);
        g_autofree char *status = get(s, "receipt");
        g_assert_nonnull(strstr(status, "errors=0 "));
        g_assert_nonnull(strstr(status, edge ? "fast_bytes=0" : "fast_bytes=10"));
        qtest_quit(s);
    }
    g_assert_cmpmem(trace[0], sizeof(trace[0]), trace[1], sizeof(trace[1]));
}

static void test_dma_observation(void)
{
    uint32_t trace[2][32];

    for (unsigned edge = 0; edge < 2; edge++) {
        QTestState *s = start_mode(false, false, edge);
        level(s, 17, false);
        level(s, 16, false);
        byte(s, 0x3a);
        level(s, 16, true);
        /* Arm a running DMA reader before SPI starts, so no CPU control
         * write during the byte can accidentally hide a missing DMA hook.
         */
        qtest_writel(s, 0x50000000, 0x40028090); /* GPIO18 STATUS. */
        qtest_writel(s, 0x50000004, 0x20081000);
        qtest_writel(s, 0x50000008, 32);
        qtest_writel(s, 0x5000000c, 0x00fe0049);
        qtest_writel(s, SPI + 8, 0x55);
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0x00fe0049);
        bool low = false, high = false;
        for (unsigned i = 0; i < 32; i++) {
            trace[edge][i] = qtest_readl(s, 0x20081000 + 4 * i);
            low |= !(trace[edge][i] & 0x200);
            high |= !!(trace[edge][i] & 0x200);
        }
        g_assert_true(low && high);
        g_autofree char *status = get(s, "receipt");
        g_assert_nonnull(strstr(status, "errors=0 "));
        g_assert_nonnull(strstr(status, "control=5501 "));
        qtest_quit(s);
    }
    g_assert_cmpmem(trace[0], sizeof(trace[0]), trace[1], sizeof(trace[1]));
}

static void test_unavailable_mosi(void)
{
    for (unsigned pin = 17; pin <= 19; pin += 2) {
        QTestState *s = start(false, false);
        level(s, 17, false);
        /* Losing a previously driven CS or MOSI is not a startup exemption. */
        qtest_writel(s, 0x40028004 + 8 * pin,
                     (pin == 17 ? 5 : 1) | (2 << 14));
        byte(s, 0x55);
        g_autofree char *status = get(s, "receipt");
        g_assert_null(strstr(status, "errors=0 "));
        QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                            "{'path':'/machine/peripheral/panel',"
                            "'property':'gram-rgb565be'}}");
        g_assert_true(qdict_haskey(r, "error"));
        qobject_unref(r);
        qtest_quit(s);
    }
}

static void test_pre_reset_clock(void)
{
    QTestState *s = start(true, false);
    const uint8_t colmod[] = {0x66};

    level(s, 17, false);
    level(s, 16, false);
    qtest_writel(s, 0x40028004 + 8 * 19, 1 | (2 << 14));
    /* A duplicate high clock with changed IE is NOT a sampling edge. */
    qtest_writel(s, 0x40038004 + 4 * 18, 0x16);
    qtest_writel(s, 0x40028004 + 8 * 19, 1);
    packet(s, 0x3a, colmod, 1);
    g_autofree char *status = get(s, "receipt");
    g_assert_nonnull(strstr(status, "errors=0 "));
    g_assert_nonnull(strstr(status, "control=6601 "));
    qtest_quit(s);
}

static void test_late_cs(void)
{
    QTestState *s = start(false, true);
    const uint8_t colmod[] = {0x55};

    /* Shared reset precedes CS setup, as when the touch driver owns the shared line. */
    packet(s, 0x3a, colmod, 1);
    g_autofree char *status = get(s, "receipt");
    g_assert_nonnull(strstr(status, "errors=0 "));
    g_assert_nonnull(strstr(status, "control=5501 "));
    qtest_quit(s);
}

/* Opt-in component benchmark, not a production-app or silicon timing claim. */
static void test_clear_blit(void)
{
    QTestState *s = start(false, false);
    const uint8_t format[] = { 0x55 }, rotation[] = { 0 };
    const uint8_t columns[] = { 0, 0, 0, 239 }, rows[] = { 0, 0, 1, 63 };
    g_autofree uint8_t *pixels = g_malloc0(240 * 320 * 2);
    static const char hex[] = "0123456789abcdef";

    packet(s, 0x01, NULL, 0);
    packet(s, 0x11, NULL, 0);
    packet(s, 0x36, rotation, 1);
    packet(s, 0x3a, format, 1);
    packet(s, 0x29, NULL, 0);
    for (unsigned phase = 0; phase < 2; phase++) {
        if (phase) {
            for (unsigned i = 0; i < 240 * 320; i++) {
                unsigned x = i % 240, y = i / 240;
                uint16_t value = (((x * 31) & 31) << 11) |
                    (((y * 7) & 63) << 5) | (((x ^ y) * 3) & 31);

                pixels[2 * i] = value >> 8;
                pixels[2 * i + 1] = value;
            }
        }
        packet(s, 0x2a, columns, 4);
        packet(s, 0x2b, rows, 4);
        int64_t begin = g_get_monotonic_time();
        packet(s, 0x2c, pixels, 240 * 320 * 2);
        int64_t elapsed = g_get_monotonic_time() - begin;
        g_autofree char *image = get(s, "gram-rgb565be");
        g_autofree char *status = get(s, "receipt");
        g_autofree char *digest = g_compute_checksum_for_string(
            G_CHECKSUM_SHA256, image, -1);

        g_assert_cmpuint(strlen(image), ==, 240 * 320 * 4);
        for (unsigned i = 0; i < 240 * 320 * 2; i++) {
            g_assert_cmpint(image[2 * i], ==, hex[pixels[i] >> 4]);
            g_assert_cmpint(image[2 * i + 1], ==, hex[pixels[i] & 15]);
        }
        g_assert_nonnull(strstr(status, "errors=0 "));
        g_test_message("panel-bench phase=%s bytes=153600 host_us=%" PRId64
                       " gram_sha256=%s %s", phase ? "blit" : "clear",
                       elapsed, digest, status);
    }
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_data_func("/rp2350/panel/profile-default", GUINT_TO_POINTER(0),
                        test_quick_master);
    qtest_add_data_func("/rp2350/panel/profile-off", GUINT_TO_POINTER(1),
                        test_quick_master);
    qtest_add_data_func("/rp2350/panel/profile-quick", GUINT_TO_POINTER(2),
                        test_quick_master);
    qtest_add_func("/rp2350/panel/pio-profiles", test_pio_panel);
    qtest_add_func("/rp2350/panel/pio-early-cs", test_pio_early_cs);
    qtest_add_func("/rp2350/panel/pio-backlight", test_pio_backlight);
    qtest_add_func("/rp2350/panel/quick-pixels", test_quick_panel);
    qtest_add_func("/rp2350/panel/quick-irq", test_quick_irq);
    qtest_add_func("/rp2350/panel/pixels", test_pixels);
    qtest_add_func("/rp2350/panel/unavailable-mosi", test_unavailable_mosi);
    qtest_add_func("/rp2350/panel/pre-reset-clock", test_pre_reset_clock);
    qtest_add_func("/rp2350/panel/late-cs", test_late_cs);
    qtest_add_func("/rp2350/panel/transfer-oracle", test_transfer_oracle);
    qtest_add_func("/rp2350/panel/observation-oracle", test_observation_oracle);
    qtest_add_func("/rp2350/panel/admission", test_admission);
    qtest_add_func("/rp2350/panel/route-cache", test_route_cache);
    qtest_add_func("/rp2350/panel/cache-invalidation", test_cache_invalidation);
    qtest_add_func("/rp2350/panel/cache-recovery", test_cache_recovery);
    qtest_add_func("/rp2350/panel/reconnected-peer", test_reconnected_peer);
    qtest_add_func("/rp2350/panel/rewire-prefix", test_rewire_prefix);
    qtest_add_func("/rp2350/panel/observer-trace", test_observer_trace);
    qtest_add_func("/rp2350/panel/request-oracle", test_request_oracle);
    qtest_add_func("/rp2350/panel/dma-observation", test_dma_observation);
    if (g_test_perf()) {
        qtest_add_func("/rp2350/panel/clear-blit", test_clear_blit);
    }
    return g_test_run();
}
