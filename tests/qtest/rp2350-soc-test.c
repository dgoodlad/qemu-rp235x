/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qnum.h"
#include "qemu/bswap.h"
#include "qemu/units.h"

static uint64_t clock_period(QTestState *s, const char *path)
{
    QDict *response = qtest_qmp(s,
        "{'execute':'qom-get','arguments':{'path':%s,"
        "'property':'qtest-clock-period'}}", path);
    uint64_t period;

    g_assert(qdict_haskey(response, "return"));
    period = qnum_get_uint(qobject_to(QNum, qdict_get(response, "return")));
    qobject_unref(response);
    return period;
}

/* With no device deadlines a sleeping pair must not advance virtual time
 * through TCG's own round-robin kicks. Wake both with an external reset. */
static void test_idle_clock(void)
{
    /* idle-warp=on keeps the kick out of warps, so it never races. */
    const char *profiles[] = { "", ",quick-mode=on",
                               ",quick-mode=on,fast-mode=on", ",idle-warp=on" };
    /* Read SIO CPUID, set byte [0x20000080 + CPUID], then WFI in a loop. */
    const uint32_t code[] = { 0x4050f04f, 0x49026800, 0x540a2201,
                              0xe7fdbf30, 0x20000080 };
    uint8_t image[64 + sizeof(code)];
    g_autofree char *path = NULL;
    int fd = g_file_open_tmp("rp2350-idle-XXXXXX.bin", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    stl_le_p(image, 0x20040000);
    for (unsigned n = 1; n < 16; n++) {
        stl_le_p(image + n * 4, 0x20000041);
    }
    for (unsigned n = 0; n < ARRAY_SIZE(code); n++) {
        stl_le_p(image + 64 + n * 4, code[n]);
    }
    g_assert_true(g_file_set_contents(path, (char *)image, sizeof(image), NULL));
    for (unsigned i = 0; i < ARRAY_SIZE(profiles); i++) {
        QTestState *s = qtest_initf("-machine rp2350%s "
            "-accel tcg,thread=single -icount shift=0,sleep=off -kernel %s",
            profiles[i], path);
        for (unsigned boot = 0; boot < 2; boot++) {
            gint64 limit = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
            while (qtest_readw(s, 0x20000080) != 0x101) {
                g_assert_cmpint(g_get_monotonic_time(), <, limit);
                g_usleep(1000);
            }
            QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                "{'path':'/machine','property':'virtual-clock-ns'}}");
            /* A handful of instructions per boot, well below one 100 ms kick. */
            g_assert_cmpint(qdict_get_int(r, "return"), <, 100000000);
            qobject_unref(r);
            if (!boot) {
                qtest_writew(s, 0x20000080, 0);
                qtest_system_reset(s);
            }
        }
        qtest_quit(s);
    }
    unlink(path);
}

static void test_execution_profile(gconstpointer option)
{
    const char *suffix = option;
    bool quick = g_str_has_prefix(suffix, ",quick-mode=on");
    bool fast = strstr(suffix, ",fast-mode=on") != NULL;
    g_autofree char *args = g_strdup_printf(
        "-machine rp2350%s", suffix);
    QTestState *s = qtest_init(args);
    QDict *reply = qtest_qmp(s, "{'execute':'qom-get','arguments':"
        "{'path':'/machine','property':'execution-profile'}}");

    g_assert_cmpstr(qdict_get_str(reply, "return"), ==,
                    fast ? "fast-functional" :
                    quick ? "quick-functional" : "accurate");
    qobject_unref(reply);
    reply = qtest_qmp(s, "{'execute':'qom-get','arguments':"
        "{'path':'/machine/pio','property':'serial-fast-forward'}}");
    g_assert_cmpint(qdict_get_bool(reply, "return"), ==, fast);
    qobject_unref(reply);
    reply = qtest_qmp(s, "{'execute':'qom-get','arguments':"
        "{'path':'/machine','property':'icount-wake'}}");
    g_assert_cmpstr(qdict_get_str(reply, "return"), ==,
                    strstr(suffix, "icount-wake=main-expired") ?
                    "main-expired" : quick ? "expired" : "all");
    qobject_unref(reply);
    reply = qtest_qmp(s, "{'execute':'qom-set','arguments':"
        "{'path':'/machine','property':'icount-wake','value':'all'}}");
    g_assert_nonnull(strstr(qdict_get_str(qdict_get_qdict(reply, "error"),
                                        "desc"), "startup-only"));
    qobject_unref(reply);
    reply = qtest_qmp(s, "{'execute':'qom-set','arguments':"
        "{'path':'/machine','property':'fast-mode','value':%i}}", !fast);
    g_assert_true(qdict_haskey(reply, "error"));
    qobject_unref(reply);
    const char *children[] = { "/machine/xosc", "/machine/pll-sys",
        "/machine/pll-usb", "/machine/i2c0", "/machine/i2c1",
        "/machine/spi0", "/machine/spi1", "/machine/dma" };

    for (unsigned i = 0; i < ARRAY_SIZE(children); i++) {
        reply = qtest_qmp(s, "{'execute':'qom-get','arguments':"
            "{'path':%s,'property':'quick-mode'}}", children[i]);
        g_assert_cmpint(qdict_get_bool(reply, "return"), ==, quick);
        qobject_unref(reply);
    }
    reply = qtest_qmp(s, "{'execute':'qom-set','arguments':"
        "{'path':'/machine','property':'quick-mode','value':%i}}", !quick);
    g_assert_true(qdict_haskey(reply, "error"));
    g_assert_nonnull(strstr(qdict_get_str(qdict_get_qdict(reply, "error"),
                                        "desc"), "startup-only"));
    qobject_unref(reply);

    /* Held/powered-down PLLs cannot acquire lock even in quick mode. */
    g_assert_cmphex(qtest_readl(s, 0x40050000), ==, 1);
    /* Accurate startup: 50 us measured offset plus DELAY*256 (64 us) = 114 us. */
    qtest_writel(s, 0x4004800c, 3);
    qtest_writel(s, 0x40048000, 0xfabaa0);
    g_assert_cmphex(qtest_readl(s, 0x40048004), ==,
                    quick ? 0x80001000 : 0x1000);
    qtest_clock_step(s, 113990);
    reply = qtest_qmp(s, "{'execute':'qom-get','arguments':"
        "{'path':'/machine','property':'virtual-clock-ns'}}");
    g_assert_cmpint(qdict_get_int(reply, "return"), ==, 113990);
    qobject_unref(reply);
    g_assert_cmphex(qtest_readl(s, 0x40048004), ==,
                    quick ? 0x80001000 : 0x1000);
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, 0x40048004), ==, 0x80001000);
    qtest_writel(s, 0x40023000, 0xc000); /* Release PLL resets. */
    qtest_writel(s, 0x40050008, 125);
    g_assert_cmphex(qtest_readl(s, 0x40050000), ==, 1);
    qtest_writel(s, 0x40053004, 0x21);
    g_assert_cmphex(qtest_readl(s, 0x40050000), ==,
                    quick ? 0x80000001 : 1);
    /* Accurate lock: 600 reference periods (A2 measurement, REFDIV1). */
    qtest_clock_step(s, 49990);
    g_assert_cmphex(qtest_readl(s, 0x40050000), ==,
                    quick ? 0x80000001 : 1);
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, 0x40050000), ==, 0x80000001);
    qtest_writel(s, 0x40052004, 0x21); /* Power-down revokes lock. */
    g_assert_cmphex(qtest_readl(s, 0x40050000), ==, 0x40000001);
    qtest_writel(s, 0x40048000, 0xd1eaa0);
    g_assert_cmphex(qtest_readl(s, 0x40048004), ==, 0);
    g_assert_cmpuint(clock_period(s, "/machine/xosc/out"), ==, 0);
    qtest_system_reset(s);
    reply = qtest_qmp(s, "{'execute':'qom-get','arguments':"
        "{'path':'/machine','property':'quick-mode'}}");
    g_assert_cmpint(qdict_get_bool(reply, "return"), ==, quick);
    qobject_unref(reply);
    g_assert_cmphex(qtest_readl(s, 0x40050000), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x40048004), ==, 0);
    qtest_quit(s);
}

static void test_quick_pll_eligibility(void)
{
    QTestState *s = qtest_init("-machine rp2350,quick-mode=on");

    qtest_writel(s, 0x40048000, 0xfabaa0);
    qtest_writel(s, 0x40023000, 0xc000);
    for (unsigned n = 0; n < 2; n++) {
        uint32_t base = 0x40050000 + 0x8000 * n;
        uint32_t reset = 1u << (14 + n);
        const char *out = n ? "/machine/pll-usb/out" : "/machine/pll-sys/out";

        qtest_writel(s, base + 8, 125);
        qtest_writel(s, base + 12, 0x52000);
        qtest_writel(s, base + 0x3004, 0x29);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x80000001);
        g_assert_cmpuint(clock_period(s, out), ==, 28633115306ULL);
        /* Loss of reference alone revokes an otherwise eligible PLL. */
        qtest_writel(s, 0x40048000, 0xd1eaa0);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x40000001);
        g_assert_cmpuint(clock_period(s, out), ==, 0);
        qtest_clock_step(s, 2000);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x40000001);
        qtest_writel(s, 0x40048000, 0xfabaa0);
        g_assert_cmphex(qtest_readl(s, base), ==, 0xc0000001);
        /* An invalid VCO setting must not become ready just because quick. */
        qtest_writel(s, base + 8, 1);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x40000001);
        g_assert_cmpuint(clock_period(s, out), ==, 0);
        qtest_clock_step(s, 2000);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x40000001);
        qtest_writel(s, base + 8, 125);
        g_assert_cmphex(qtest_readl(s, base), ==, 0xc0000001);
        g_assert_cmpuint(clock_period(s, out), ==, 28633115306ULL);
        qtest_writel(s, 0x40022000, reset);
        g_assert_cmphex(qtest_readl(s, base), ==, 1);
        g_assert_cmpuint(clock_period(s, out), ==, 0);
        qtest_clock_step(s, 2000);
        g_assert_cmphex(qtest_readl(s, base), ==, 1);
        /* Release is immediate, but erased PLL configuration stays invalid. */
        qtest_writel(s, 0x40023000, reset);
        g_assert_cmphex(qtest_readl(s, base), ==, 1);
    }
    qtest_quit(s);
}

static void test_reset_and_dma_port(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    unsigned i;

    /* Debugger inspection is not evidence of CPU-originated enforcement. */
    for (i = 0; i < 2; i++) {
        QDict *response;

        g_assert_cmphex(qtest_readl(s, 0x40060000), ==, 4);
        g_assert_cmphex(qtest_readl(s, 0x400600a0), ==, 0xfc);
        response = qtest_qmp(s,
            "{'execute':'qom-get','arguments':"
            "{'path':'/machine','property':'dma-probe'}}");
        /* SP/SU receive ID 0x11; NSP/NSU get MEMTX_ACCESS_ERROR (4). */
        g_assert(qdict_haskey(response, "return"));
        g_assert_cmphex(qdict_get_int(response, "return"), ==, 0x11114400);
        qobject_unref(response);
        qtest_system_reset(s);
    }
    qtest_quit(s);
}

static void test_spi_native(gconstpointer core)
{
    QTestState *s = qtest_init("-machine rp2350");

    qtest_irq_intercept_in(s, core);
    qtest_writel(s, 0x40010048, 0x800); /* Explicit PERI <- live SYS. */
    qtest_writel(s, 0x4001004c, 0x20000); /* Distinguish PERI from SYS. */
    qtest_writel(s, 0x40023000, 0xc0044); /* Both SPI, BANK0 and DMA. */
    for (unsigned i = 0; i < 2; i++) {
        uint32_t base = 0x40080000 + 0x8000 * i;
        uint32_t peer = 0x40080000 + 0x8000 * (1 - i);
        uint32_t mask = 1u << (18 + i);
        g_autofree char *sys = g_strdup_printf("/machine/spi%u/clk_sys", i);
        g_autofree char *peri = g_strdup_printf("/machine/spi%u/clk_peri", i);

        g_assert_cmpuint(clock_period(s, sys), ==,
                         clock_period(s, "/machine/clocks/sys"));
        g_assert_cmpuint(clock_period(s, peri), ==,
                         clock_period(s, "/machine/clocks/peri"));
        g_assert_cmpuint(clock_period(s, sys), !=, clock_period(s, peri));
        g_assert_cmphex(qtest_readl(s, 0x40060090 + 4 * i), ==, 0xfc);
        for (unsigned alias = 0; alias < 8; alias++) {
            g_assert_cmphex(qtest_readl(s, base + alias * 0x1000 + 0xfe0),
                           ==, 0x22);
        }
        qtest_writel(s, peer, 0x57);
        qtest_writel(s, base, 7);
        qtest_writel(s, base + 0x2000, 0x40);
        g_assert_cmphex(qtest_readl(s, base + 0x7000), ==, 0x47);
        qtest_writel(s, base + 0x1000, 0x80);
        g_assert_cmphex(qtest_readl(s, base), ==, 0xc7);
        qtest_writel(s, base + 0x3000, 0x40);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x87);
        /* SSE stays zero: TX FIFO interrupt requires no serial transfer. */
        qtest_writel(s, base + 0x14, 8);
        g_assert_true(qtest_get_irq(s, 31 + i));
        g_assert_false(qtest_get_irq(s, 32 - i));
        qtest_writel(s, 0x40022000, mask);
        qtest_writel(s, 0x40022000, mask); /* Repeated assertion is inert. */
        g_assert_false(qtest_get_irq(s, 31 + i));
        qtest_writel(s, base + 0x2000, 0x67);
        qtest_writel(s, 0x40023000, mask);
        g_assert_cmphex(qtest_readl(s, base), ==, 0);
        g_assert_cmphex(qtest_readl(s, peer), ==, 0x57);
        g_assert_cmphex(qtest_readl(s, 0x40020008) & mask, ==, mask);
        qtest_writel(s, base, 0x97);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x97);
        /* Real DMA bus: no SPI DREQ adapter or SPI transfer is involved. */
        for (unsigned denied = 0; denied < 2; denied++) {
            qtest_writel(s, 0x40022000, 4);
            qtest_writel(s, 0x40023000, 4);
            qtest_writel(s, 0x40060090 + 4 * i,
                         denied ? 0xacce00bc : 0xacce00fc);
            qtest_writel(s, 0x20081000, 0x4c8fb052);
            qtest_writel(s, 0x50000000, base + 0xfe0);
            qtest_writel(s, 0x50000004, 0x20081000);
            qtest_writel(s, 0x50000008, 1);
            qtest_writel(s, 0x5000000c, 0x00fe0059);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                           0x00fe0059 | (denied ? 0xc0000000 : 0));
            g_assert_cmphex(qtest_readl(s, 0x20081000), ==,
                           denied ? 0x4c8fb052 : 0x22);
        }
        qtest_writel(s, 0x40060090 + 4 * i, 0xacce00fc);
    }
    /* SPI resets must not reuse the currently occupied PIO output slots. */
    qtest_writel(s, 0x40023000, 0x3800);
    qtest_writel(s, 0x502000c8, 0x12340000);
    qtest_writel(s, 0x40022000, 0xc0000);
    g_assert_cmphex(qtest_readl(s, 0x502000c8), ==, 0x12340000);
    qtest_quit(s);
}

static void test_memory_permissions(void)
{
    /* Datasheet4.2 table444: literal independent bank/word addresses. */
    static const uint32_t addresses[] = {
        0x20000000, 0x20000004, 0x20000008, 0x2000000c,
        0x20040000, 0x20040004, 0x20040008, 0x2004000c,
        0x20080000, 0x20081000,
    };
    static const struct {
        uint8_t access;
        const char *status;
        int last_write;
    } profiles[] = {
        { 0xbf, "44444444", -1 }, /* No DMA master permission. */
        { 0xc8, "00444444", 0 },
        { 0xcc, "00004444", 1 },
        { 0xca, "00440044", 2 },
        { 0xcb, "00440000", 3 },
        { 0xcf, "00000000", 3 },
        { 0xc4, "44444444", -1 }, /* SU requires SP, NSU requires NSP. */
        { 0xc1, "44444444", -1 },
    };
    QTestState *s = qtest_init("-machine rp2350");
    unsigned target, profile, bank;

    for (target = 0; target < 11; target++) {
        uint32_t control = target < 10 ? 0x4006001c + target * 4 : 0x40060014;

        for (profile = 0; profile < G_N_ELEMENTS(profiles); profile++) {
            QDict *response;
            const char *status;

            for (bank = 0; bank < 10; bank++) {
                qtest_writel(s, addresses[bank], 0x51c3a900 | bank);
            }
            qtest_writel(s, control, 0xacce0000 | profiles[profile].access);
            response = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                "{'path':'/machine','property':'dma-memory-probe'}}");
            status = qdict_get_str(response, "return");
            g_assert_cmpuint(strlen(status), ==, 88);
            /* Inspect canaries with DBG/SP restored, not through denied debug. */
            qtest_writel(s, control, 0xacce00ff);
            for (bank = 0; bank < 11; bank++) {
                const char *expected = bank == target ? profiles[profile].status :
                                                       "00000000";
                int last = bank == target ? profiles[profile].last_write : 3;

                g_assert_cmpmem(status + bank * 8, 8, expected, 8);
                if (bank < 10) {
                    uint32_t data = last < 0 ? 0x51c3a900 | bank :
                                              0x925af000 | bank * 16 | last;

                    g_assert_cmphex(qtest_readl(s, addresses[bank]), ==, data);
                }
            }
            g_assert_cmphex(qtest_readl(s, 0x7d00), ==, 0);
            qobject_unref(response);
        }
    }
    qtest_writel(s, 0x40060014, 0xacce00c8);
    qtest_writel(s, 0x4006003c, 0xacce00ca);
    qtest_writel(s, 0x40060008, 0xacce0001);
    g_assert_cmphex(qtest_readl(s, 0x40060014), ==, 0xff);
    g_assert_cmphex(qtest_readl(s, 0x4006003c), ==, 0xff);
    qtest_writel(s, 0x40060040, 0xacce00cb);
    qtest_writel(s, 0x40060000, 0xacce0008);
    qtest_writel(s, 0x40060040, 0xacce00ff);
    g_assert_cmphex(qtest_readl(s, 0x40060040), ==, 0xcb);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x40060014), ==, 0xff);
    for (bank = 0; bank < 10; bank++) {
        g_assert_cmphex(qtest_readl(s, 0x4006001c + bank * 4), ==, 0xff);
    }
    qtest_quit(s);
}

static void test_sram_debug_banks(void)
{
    static const uint32_t words[] = {
        0x20000100, 0x20000104, 0x20000108, 0x2000010c,
        0x20040100, 0x20040104, 0x20040108, 0x2004010c,
        0x20080100, 0x20081100,
    };
    QTestState *s = qtest_init("-machine rp2350");

    for (unsigned bank = 0; bank < 10; bank++) {
        uint32_t addr = words[bank], policy = 0x4006001c + bank * 4;
        uint32_t scratch = bank == 9 ? 0x20080200 : 0x20081200;
        uint32_t seed = 0x9362a71d ^ (bank * 0x01030507);

        for (unsigned width = 1; width <= 4; width *= 2) {
            qtest_writel(s, addr, seed);
            qtest_writel(s, addr - 4, 0x4729b6e1);
            qtest_writel(s, addr + 4, 0xca815d36);
            qtest_writel(s, policy, 0xacce007f); /* Only DBG denied. */
            g_autofree char *command = g_strdup_printf("xp /1%cx 0x%x",
                width == 1 ? 'b' : width == 2 ? 'h' : 'w', addr);
            g_autofree char *reply = qtest_hmp(s, "%s", command);

            g_assert_nonnull(strstr(reply, "Cannot access memory"));
            if (width == 1) {
                qtest_writeb(s, addr + 3, 0x48);
            } else if (width == 2) {
                qtest_writew(s, addr + 2, 0x37c8);
            } else {
                qtest_writel(s, addr, 0xe42b59c0);
            }
            qtest_writel(s, scratch, 0x69c2b51e);
            g_assert_cmphex(qtest_readl(s, scratch), ==, 0x69c2b51e);
            qtest_writel(s, policy, 0xacce00ff);
            g_assert_cmphex(qtest_readl(s, addr), ==, seed);
            g_assert_cmphex(qtest_readl(s, addr - 4), ==, 0x4729b6e1);
            g_assert_cmphex(qtest_readl(s, addr + 4), ==, 0xca815d36);
        }
        for (unsigned context = 0; context < 4; context++) {
            unsigned n = context * 5;
            uint32_t ch = 0x50000000 + n * 64;
            uint32_t ctrl = 0x007e0009 | n << 13;

            qtest_writel(s, addr, seed);
            qtest_writel(s, scratch, 0x69c2b51e);
            qtest_writel(s, policy, 0xacce007f);
            for (unsigned write = 0; write < 2; write++) {
                qtest_writel(s, 0x40022000, 4);
                qtest_writel(s, 0x40023000, 4);
                qtest_writel(s, 0x50000480 + n * 4, 3 - context);
                qtest_writel(s, ch, write ? scratch : addr);
                qtest_writel(s, ch + 4, write ? addr : scratch + 4);
                qtest_writel(s, ch + 8, 1);
                qtest_writel(s, ch + 12, ctrl);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, ch + 12), ==, ctrl);
                g_assert_cmphex(qtest_readl(s, ch + 8), ==, 0);
                g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1u << n);
                g_assert_cmphex(qtest_readl(s, scratch + 4), ==, seed);
            }
            qtest_writel(s, policy, 0xacce00ff);
            g_assert_cmphex(qtest_readl(s, addr), ==, 0x69c2b51e);
            g_assert_cmphex(qtest_readl(s, addr - 4), ==, 0x4729b6e1);
            g_assert_cmphex(qtest_readl(s, addr + 4), ==, 0xca815d36);
        }
    }
    qtest_quit(s);
}

static void test_sram_boundary_beats(void)
{
    static const struct {
        uint32_t edge, scratch;
        unsigned left, right;
    } edges[] = {
        { 0x20000104, 0x20081080, 0, 1 },
        { 0x20000110, 0x20081080, 3, 0 },
        { 0x20040000, 0x20081080, 3, 4 },
        { 0x20080000, 0x20081080, 7, 8 },
        { 0x20081000, 0x20002000, 8, 9 },
        { 0x20082000, 0x20080080, 9, 10 },
    };
    QTestState *s = qtest_init("-machine rp2350");

    for (unsigned e = 0; e < G_N_ELEMENTS(edges); e++) {
        uint32_t edge = edges[e].edge, scratch = edges[e].scratch;
        bool mapped = edges[e].right < 10;

        /* An eight-byte debugger write is two checked word beats. Denial of
         * either beat must not erase a permitted beat, in either ordering. */
        for (unsigned side = 0; side < (mapped ? 2 : 1); side++) {
            unsigned denied = side ? edges[e].left : edges[e].right;

            qtest_writel(s, edge - 4, 0x1d7b93a6);
            qtest_writel(s, edge - 8, 0xb53e08c2);
            if (mapped) {
                qtest_writel(s, edge, 0xc4826e59);
                qtest_writel(s, edge + 4, 0x6fa927d1);
                qtest_writel(s, 0x4006001c + denied * 4, 0xacce007f);
            }
            qtest_writeq(s, edge - 4, UINT64_C(0x579ec281a34d680f));
            if (mapped) {
                qtest_writel(s, 0x4006001c + denied * 4, 0xacce00ff);
                g_assert_cmphex(qtest_readl(s, edge), ==,
                                side ? 0x579ec281 : 0xc4826e59);
                g_assert_cmphex(qtest_readl(s, edge + 4), ==, 0x6fa927d1);
            }
            g_assert_cmphex(qtest_readl(s, edge - 4), ==,
                            side ? 0x1d7b93a6 : 0xa34d680f);
            g_assert_cmphex(qtest_readl(s, edge - 8), ==, 0xb53e08c2);
        }
        for (unsigned size = 0; size < 3; size++) {
            unsigned width = 1u << size;
            unsigned n = ((e + size) % 4) * 5;
            uint32_t ch = 0x50000000 + n * 64;
            uint32_t ctrl = 0x007e0051 | size << 2 | n << 13;

            for (unsigned write = 0; write < 2; write++) {
                for (unsigned phase = 0; phase < 3; phase++) {
                    unsigned denied = phase == 2 ? edges[e].left :
                                                  edges[e].right;
                    bool first = phase != 2;
                    bool second = mapped && phase == 0;
                    uint8_t source[8] = { 0x73, 0xc1, 0x2e, 0xa9,
                                          0x85, 0x4b, 0xf6, 0x18 };
                    uint8_t before[16], expected[16], actual[16];
                    uint32_t dest = write ? edge - 8 : scratch + 16;
                    unsigned offset = write ? 8 - width : 4;
                    unsigned length = write && !mapped ? 8 : 16;

                    memset(before, 0xd6, sizeof(before));
                    memcpy(expected, before, sizeof(expected));
                    qtest_memwrite(s, dest, before, length);
                    qtest_memwrite(s, write ? scratch : edge - width,
                                   source, mapped || write ? width * 2 : width);
                    qtest_writel(s, 0x40022000, 4);
                    qtest_writel(s, 0x40023000, 4);
                    qtest_writel(s, 0x50000480 + n * 4, 3 - n / 5);
                    if (phase && denied < 10) {
                        qtest_writel(s, 0x4006001c + denied * 4, 0xacce00bf);
                    }
                    qtest_writel(s, ch, write ? scratch : edge - width);
                    qtest_writel(s, ch + 4, dest + offset);
                    qtest_writel(s, ch + 8, 2);
                    qtest_writel(s, ch + 12, ctrl);
                    qtest_clock_step(s,
                        (clock_period(s, "/machine/clocks/sys") >> 32) + 1);
                    if (first) {
                        memcpy(expected + offset, source, width);
                        g_assert_cmphex(qtest_readl(s, ch + 8), ==, 1);
                    }
                    /* Observe a completed prefix before the second event. */
                    qtest_memread(s, dest, actual, length);
                    g_assert_cmpmem(actual, length, expected, length);
                    qtest_clock_step(s, 1000);
                    if (second) {
                        memcpy(expected + offset + width, source + width, width);
                    }
                    g_assert_cmphex(qtest_readl(s, ch + 12), ==, ctrl |
                        (second ? 0 : write ? 0xa0000000 : 0xc0000000));
                    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1u << n);
                    if (phase && denied < 10) {
                        qtest_writel(s, 0x4006001c + denied * 4, 0xacce00ff);
                    }
                    qtest_memread(s, dest, actual, length);
                    g_assert_cmpmem(actual, length, expected, length);
                }
            }
        }
    }
    qtest_quit(s);
}

static void test_dma_transfers(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    qtest_irq_intercept_out_named(s, "/machine/dma", "sysbus-irq");
    qtest_writel(s, 0x40023000, 4);
    g_assert_cmphex(qtest_readl(s, 0x40020008) & 4, ==, 4);
    g_assert_cmphex(qtest_readl(s, 0x50000468), ==, 16);
    /* Section12.6.6.1: manual LOCK before any private-register write.
     * Auto-lock alone would not detect a model ignoring this software bit.
     */
    g_assert_cmphex(qtest_readl(s, 0x50000480), ==, 3);
    qtest_writel(s, 0x50000480, 5); /* SP assigns NSP and sets LOCK. */
    g_assert_cmphex(qtest_readl(s, 0x50000480), ==, 5);
    qtest_writel(s, 0x50000480, 0); /* Cannot clear LOCK or change P. */
    g_assert_cmphex(qtest_readl(s, 0x50000480), ==, 5);
    qtest_writel(s, 0x50000480, 7); /* Cannot raise S while locked either. */
    g_assert_cmphex(qtest_readl(s, 0x50000480), ==, 5);
    for (unsigned reg = 0; reg < 4; reg++) {
        g_assert_cmphex(qtest_readl(s, 0x50000000 + reg * 4), ==, 0);
    }
    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0);
    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    g_assert_cmphex(qtest_readl(s, 0x50000480), ==, 3);
    /* Every channel, asymmetric data and independently assigned bus level. */
    for (unsigned n = 0; n < 16; n++) {
        uint32_t channel = 0x50000000 + n * 64;
        uint32_t source = 0x20080000 + n * 16;
        uint32_t dest = 0x20081000 + n * 16;
        uint32_t ctrl = 0x7e0059 | (n << 13);

        qtest_writel(s, source, 0x36a951c7 ^ n);
        qtest_writel(s, source + 4, 0x9d2480eb ^ (n << 16));
        qtest_writel(s, dest, 0xdeadbeef);
        qtest_writel(s, dest + 4, 0xdeadbeef);
        qtest_writel(s, 0x50000480 + n * 4, n % 4);
        qtest_writel(s, channel, source);
        qtest_writel(s, channel + 4, dest);
        qtest_writel(s, channel + 8, 2);
        qtest_writel(s, channel + 12, ctrl);
        g_assert_cmphex(qtest_readl(s, channel + 12), ==, ctrl | 0x4000000);
        g_assert_cmphex(qtest_readl(s, 0x50000480 + n * 4), ==, (n % 4) | 4);
        qtest_writel(s, 0x50000480 + n * 4, 3); /* Auto-locked. */
        g_assert_cmphex(qtest_readl(s, 0x50000480 + n * 4), ==, (n % 4) | 4);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, dest), ==, 0x36a951c7 ^ n);
        g_assert_cmphex(qtest_readl(s, dest + 4), ==, 0x9d2480eb ^ (n << 16));
        g_assert_cmphex(qtest_readl(s, channel), ==, source + 8);
        g_assert_cmphex(qtest_readl(s, channel + 4), ==, dest + 8);
        g_assert_cmphex(qtest_readl(s, channel + 8), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x50000804 + n * 64), ==, 2);
        g_assert_cmphex(qtest_readl(s, channel + 12), ==, ctrl);
    }
    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0xffff);
    for (unsigned irq = 0; irq < 4; irq++) {
        static const uint16_t masks[] = { 0x1111, 0x3333, 0x7777, 0xffff };

        qtest_writel(s, 0x500004c0 + irq * 4, irq);
        qtest_writel(s, 0x50000404 + irq * 16, 0xffff);
        g_assert_cmphex(qtest_readl(s, 0x5000040c + irq * 16), ==, masks[irq]);
        g_assert_true(qtest_get_irq(s, irq));
    }
    /* Low-security acknowledgement cannot clear higher-security channels. */
    qtest_writel(s, 0x5000040c, 0xffff);
    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0xeeee);
    g_assert_false(qtest_get_irq(s, 0));
    qtest_writel(s, 0x50000400, 0xffff);
    for (unsigned irq = 0; irq < 4; irq++) {
        g_assert_false(qtest_get_irq(s, irq));
    }
    /* Narrow writes retain untouched lanes; byte swap and reverse source. */
    qtest_writel(s, 0x20080000, 0x39a51ce7);
    qtest_writel(s, 0x20081000, 0x8f62d4b0);
    qtest_writel(s, 0x50000000, 0x20080002);
    qtest_writel(s, 0x50000004, 0x20081000);
    qtest_writel(s, 0x50000008, 2);
    qtest_writel(s, 0x5000000c, 0x017e0075);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x20081000), ==, 0xe71ca539);
    /* Read wrap at eight bytes, six halfword transfers. */
    qtest_writel(s, 0x20080004, 0x6d28b403);
    qtest_writel(s, 0x50000000, 0x20080004);
    qtest_writel(s, 0x50000004, 0x20081010);
    qtest_writel(s, 0x50000008, 6);
    qtest_writel(s, 0x5000000c, 0x007e0355);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x20081010), ==, 0x6d28b403);
    g_assert_cmphex(qtest_readl(s, 0x20081014), ==, 0x39a51ce7);
    g_assert_cmphex(qtest_readl(s, 0x20081018), ==, 0x6d28b403);
    /* Pause must preserve BUSY/count without starting another sequence. */
    qtest_writel(s, 0x50000008, 100);
    qtest_writel(s, 0x5000000c, 0x007e0059);
    qtest_writel(s, 0x50000010, 0x007e0058);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 100);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0x047e0058);
    qtest_writel(s, 0x50000464, 1);
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0x007e0058);
    /* An active channel cannot survive peripheral reset; SRAM can. */
    qtest_writel(s, 0x50000000, 0x20080000);
    qtest_writel(s, 0x50000004, 0x20081000);
    qtest_writel(s, 0x50000008, 1);
    qtest_writel(s, 0x5000000c, 0x007e0059);
    qtest_writel(s, 0x40022000, 4);
    qtest_clock_step(s, 1000);
    qtest_writel(s, 0x40023000, 4);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x50000480), ==, 3);
    g_assert_cmphex(qtest_readl(s, 0x20081000), ==, 0xe71ca539);
    /* A DMA-originated reset must not publish stale completion afterward. */
    qtest_writel(s, 0x20080000, 4);
    qtest_writel(s, 0x50000000, 0x20080000);
    qtest_writel(s, 0x50000004, 0x40022000);
    qtest_writel(s, 0x50000008, 1);
    qtest_writel(s, 0x5000000c, 0x007e0009);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x40020000) & 4, ==, 4);
    qtest_writel(s, 0x40023000, 4);
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0);
    qtest_quit(s);
}

static void test_dma_protection(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    /* Four channel security levels against every ordered bus-level policy. */
    static const uint8_t access[] = { 0xff, 0xfe, 0xfc, 0xf8 };

    for (unsigned level = 0; level < 4; level++) {
        for (unsigned minimum = 0; minimum < 4; minimum++) {
            for (unsigned write = 0; write < 2; write++) {
                uint32_t ctrl = 0x00fe0059; /* QUIET must not suppress errors. */
                uint32_t error = level < minimum ?
                                 (write ? 0xa0000000 : 0xc0000000) : 0;

                qtest_writel(s, 0x40022000, 4);
                qtest_writel(s, 0x40023000, 4);
                qtest_writel(s, 0x4006003c, 0xacce00ff);
                qtest_writel(s, 0x40060040, 0xacce00ff);
                qtest_writel(s, 0x20080000, 0x7326a9e1);
                qtest_writel(s, 0x20081000, 0x4c8fb052);
                qtest_writel(s, write ? 0x40060040 : 0x4006003c,
                              0xacce0000 | access[minimum]);
                qtest_writel(s, 0x50000480, level);
                qtest_writel(s, 0x50000000, 0x20080000);
                qtest_writel(s, 0x50000004, 0x20081000);
                qtest_writel(s, 0x50000008, 1);
                qtest_writel(s, 0x5000000c, ctrl);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, ctrl | error);
                g_assert_cmphex(qtest_readl(s, 0x20081000), ==,
                                error ? 0x4c8fb052 : 0x7326a9e1);
                g_assert_cmphex(qtest_readl(s, 0x50000400), ==, !!error);
            }
        }
    }
    /* Remove only DMA master access: SP CPU reads still succeed. */
    qtest_writel(s, 0x4006003c, 0xacce00bf);
    qtest_writel(s, 0x50000000, 0x20080000);
    qtest_writel(s, 0x50000004, 0x20081004);
    qtest_writel(s, 0x5000000c, 0x007e0059);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0xc07e0059);
    g_assert_cmphex(qtest_readl(s, 0x20081004), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x20080000), ==, 0x7326a9e1);
    qtest_quit(s);
}

static void test_dma_scratch_policy(gconstpointer profile)
{
    /* Datasheet10.6 +12.9/12.10: policy precedes alias semantics; POWMAN
     * independently denies NS writes even when ACCESSCTRL permits them.
     * Literal level masks are SP/SU/NSP/NSU, not ordered minima.
     */
    static const struct {
        uint8_t access, allowed;
    } profiles[] = {
        { 0xff, 15 }, { 0xf8, 1 }, { 0xfc, 3 }, { 0xfa, 5 },
        { 0xfb, 13 }, { 0xf4, 0 }, { 0xf1, 0 }, { 0xbf, 0 },
    };
    static const struct {
        uint32_t address, control;
        bool secure_write;
    } targets[] = {
        { 0x400d800c, 0x400600d8, false },
        { 0x401000b0, 0x400600b0, true },
    };
    QTestState *s = qtest_initf("-machine rp2350,silicon-profile=%s",
                              (const char *)profile);

    for (unsigned t = 0; t < G_N_ELEMENTS(targets); t++) {
        for (unsigned p = 0; p < G_N_ELEMENTS(profiles); p++) {
            for (unsigned context = 0; context < 4; context++) {
                for (unsigned alias = 0; alias < 4; alias++) {
                    uint32_t original = 0x7326a9e1, payload = 0x5e913c47;
                    uint32_t after = alias == 0 ? payload :
                        alias == 1 ? original ^ payload :
                        alias == 2 ? original | payload : original & ~payload;
                    uint32_t endpoint = targets[t].address + 4096 * alias;

                    g_test_message("target=%u profile=%u context=%u alias=%u",
                                   t, p, context, alias);
                    for (unsigned write = 0; write < 2; write++) {
                        bool allowed = (profiles[p].allowed & (1u << context)) &&
                            (!write || !targets[t].secure_write || context < 2);
                        uint32_t error = allowed ? 0 :
                                                write ? 0xa0000000 : 0xc0000000;

                        qtest_writel(s, 0x40022000, 4);
                        qtest_writel(s, 0x40023000, 4);
                        qtest_writel(s, targets[t].control, 0xacce00ff);
                        qtest_writel(s, targets[t].address, original);
                        qtest_writel(s, targets[t].address + 4, 0x8ce752a9);
                        qtest_writel(s, 0x20080000, payload);
                        qtest_writel(s, 0x20081000, 0x51a7c03d);
                        qtest_writel(s, 0x20081004, 0x9d432e61);
                        qtest_writel(s, targets[t].control,
                                      0xacce0000 | profiles[p].access);
                        qtest_writel(s, 0x50000480, 3 - context);
                        qtest_writel(s, 0x50000000,
                                      write ? 0x20080000 : endpoint);
                        qtest_writel(s, 0x50000004,
                                      write ? endpoint : 0x20081000);
                        qtest_writel(s, 0x50000008, 1);
                        qtest_writel(s, 0x5000000c, 0x007e0009);
                        qtest_clock_step(s, 1000);
                        g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                                        0x007e0009 | error);
                        g_assert_cmphex(qtest_readl(s, 0x50000008), ==, !allowed);
                        g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1);
                        qtest_writel(s, targets[t].control, 0xacce00ff);
                        g_assert_cmphex(qtest_readl(s, targets[t].address), ==,
                                        write && allowed ? after : original);
                        g_assert_cmphex(qtest_readl(s, targets[t].address + 4),
                                        ==, 0x8ce752a9);
                        g_assert_cmphex(qtest_readl(s, 0x20081000), ==,
                                        !write && allowed ? original : 0x51a7c03d);
                        g_assert_cmphex(qtest_readl(s, 0x20081004), ==, 0x9d432e61);
                        g_assert_cmphex(qtest_readl(s, 0x20080000), ==, payload);
                    }
                }
            }
        }
    }
    qtest_quit(s);
}

static void test_dma_endpoint_reads(void)
{
    /* One stable, sourced read per implemented peripheral policy route.
     * Literal allowed masks are SP/SU/NSP/NSU, not computed from readback.
     * Memory, BOOTRAM and XIP data paths have their separate existing tests.
     */
    static const struct {
        uint8_t access, allowed;
    } profiles[] = {
        { 0xff, 15 }, { 0xf8, 1 }, { 0xfc, 3 }, { 0xfa, 5 },
        { 0xfb, 13 }, { 0xf4, 0 }, { 0xf1, 0 }, { 0xbf, 0 },
    };
    static const struct {
        uint32_t address, policy, expected;
        unsigned aliases;
    } targets[] = {
        { 0x40000000, 0x40060060, 0x30004927, 4 }, /* SYSINFO CHIP_ID */
        { 0x40020004, 0x40060064, 0, 4 },          /* RESETS WDSEL */
        { 0x40028004, 0x40060068, 31, 4 },         /* IO_BANK0 GPIO0 */
        { 0x40030014, 0x4006006c, 31, 4 },         /* IO_QSPI SCLK */
        { 0x40038000, 0x40060070, 0, 4 },          /* PADS voltage */
        { 0x40040000, 0x40060074, 0, 4 },
        { 0x40070fe0, 0x400600a0, 0x11, 1 },       /* PL011 ID */
        { 0x4012000c, 0x400600a8, 0, 4 },          /* OTP SW_LOCK3 */
        { 0x401000b0, 0x400600b0, 0x7326a9e1, 4 }, /* POWMAN scratch */
        { 0x400f0100, 0x400600b4, 15, 1 },         /* TRNG IMR */
        { 0x400f8000, 0x400600b8, 0x1206, 1 },     /* SHA CSR */
        { 0x400100ac, 0x400600c0, 0xffffffff, 4 },  /* CLOCKS WAKE_EN0 */
        { 0x40048008, 0x400600c4, 0x77616b65, 4 }, /* XOSC DORMANT */
        { 0x400e8000, 0x400600c8, 0x00fabaa0, 1 }, /* ROSC CTRL */
        { 0x40050008, 0x400600cc, 0, 4 },          /* PLL FBDIV */
        { 0x40058008, 0x400600d0, 0, 4 },
        { 0x40108004, 0x400600d4, 0, 4 },          /* TICKS PROC0 cycles */
        { 0x400d800c, 0x400600d8, 0x5e913c47, 4 }, /* WATCHDOG scratch */
        { 0x40018008, 0x400600dc, 0, 4 },          /* PSM WDSEL */
        { 0x400c8000, 0x400600e0, 0x83, 1 },       /* XIP CTRL */
        { 0x400c8008, 0x400600e0, 2, 4 },          /* Idle XIP STAT */
        { 0x400d0034, 0x400600e4, 0x04000000, 4 }, /* QMI ATRANS0 */
        { 0x400b0040, 0x40060098, 0, 4 },          /* TIMER0 INTE */
        { 0x50000468, 0x40060044, 16, 1 },         /* DMA channel count */
        { 0x5011004c, 0x40060048, 0x8000, 4 },     /* USB latch */
        { 0x50100ffc, 0x40060048, 0x963ac15e, 1 }, /* USB DPRAM end */
    };
    QTestState *s = qtest_init("-machine rp2350 "
                              "-global rp2350-otp.synthetic-fixture=on");

    qtest_writel(s, 0x40020000, 0);
    qtest_writel(s, 0x4006000c, 0xffffffff);
    qtest_writel(s, 0x40060010, 0xff00ffff);
    qtest_writel(s, 0x401000b0, 0x7326a9e1);
    qtest_writel(s, 0x400d800c, 0x5e913c47);
    qtest_writel(s, 0x50100ffc, 0x963ac15e);
    for (unsigned t = 0; t < G_N_ELEMENTS(targets); t++) {
        uint32_t mask = targets[t].address == 0x400c8008 ? 6 : UINT32_MAX;

        for (unsigned p = 0; p < G_N_ELEMENTS(profiles); p++) {
            for (unsigned context = 0; context < 4; context++) {
                for (unsigned alias = 0; alias < targets[t].aliases; alias++) {
                    /* Warm, tighten, reopen the exact channel-origin address. */
                    for (unsigned phase = 0; phase < 3; phase++) {
                        bool allowed = phase != 1 ||
                            (profiles[p].allowed & (1u << context));

                        g_test_message("target=%u profile=%u context=%u "
                                       "alias=%u phase=%u",
                                       t, p, context, alias, phase);
                        qtest_writel(s, targets[t].policy, 0xacce00ff);
                        qtest_writel(s, 0x40022000, 4);
                        qtest_writel(s, 0x40023000, 4);
                        qtest_writel(s, 0x20081000, 0x51a7c03d);
                        qtest_writel(s, 0x20081004, 0x9d432e61);
                        qtest_writel(s, 0x50000480, 3 - context);
                        qtest_writel(s, 0x50000000,
                                      targets[t].address + alias * 4096);
                        qtest_writel(s, 0x50000004, 0x20081000);
                        qtest_writel(s, 0x50000008, 1);
                        qtest_writel(s, 0x5000000c, 0x007e0009);
                        /* Apply after triggering but before the timed beat:
                         * profiles may deny DBG/SP on DMA or RESETS itself.
                         */
                        qtest_writel(s, targets[t].policy, 0xacce0000 |
                                      (phase == 1 ? profiles[p].access : 0xff));
                        qtest_clock_step(s, 1000);
                        qtest_writel(s, targets[t].policy, 0xacce00ff);
                        g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                                        0x007e0009 | (allowed ? 0 : 0xc0000000));
                        g_assert_cmphex(qtest_readl(s, 0x50000008), ==, !allowed);
                        g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1);
                        g_assert_cmphex(qtest_readl(s, 0x20081000) &
                                        (allowed ? mask : UINT32_MAX), ==,
                                        allowed ? targets[t].expected : 0x51a7c03d);
                        g_assert_cmphex(qtest_readl(s, 0x20081004), ==, 0x9d432e61);
                    }
                }
            }
        }
        qtest_writel(s, targets[t].policy, 0xacce00ff);
        g_assert_cmphex(qtest_readl(s, targets[t].address) & mask, ==,
                        targets[t].expected);
    }
    qtest_quit(s);
}

static void test_dma_scratch_live_policy(void)
{
    /* Section10.6: an allowed pair does not authorize subsequent pairs.
     * Stop requests after one pair, tighten master permission, then repair
     * policy without clearing the latched DMA error. No physical race claim.
     */
    static const uint32_t address[] = { 0x400d800c, 0x401000b0 };
    static const uint32_t policy[] = { 0x400600d8, 0x400600b0 };
    static const uint32_t payload[] = { 0x5e913c47, 0xa26d08b3, 0x19c754ea };
    QTestState *s = qtest_init("-machine rp2350");
    uint64_t period = clock_period(s, "/machine/core0/cpuclk");

    for (unsigned t = 0; t < 2; t++) {
        for (unsigned level = 0; level < 4; level++) {
            for (unsigned write = 0; write < 2; write++) {
                /* POWMAN's hardwired NS-write prohibition is already tested
                 * separately; it cannot provide an initially allowed write.
                 */
                if (t && write && level < 2) {
                    continue;
                }
                for (unsigned alias = 0; alias < 4; alias++) {
                    uint32_t endpoint = address[t] + alias * 0x1000;
                    uint32_t ctrl = 0x00760009 | (write ? 0x10 : 0x40);
                    uint32_t error = write ? 0xa0000000 : 0xc0000000;
                    uint32_t expected = 0x7326a9e1;

                    qtest_writel(s, 0x40022000, 4);
                    qtest_writel(s, 0x40023000, 4);
                    qtest_writel(s, policy[t], 0xacce00ff);
                    qtest_writel(s, address[t], expected);
                    qtest_writel(s, address[t] + 4, 0x8ce752a9);
                    for (unsigned i = 0; i < 4; i++) {
                        qtest_writel(s, 0x20080000 + i * 4,
                                      i < 3 ? payload[i] : 0xf28d5143);
                        qtest_writel(s, 0x20081000 + i * 4, 0x51a7c03d);
                    }
                    qtest_writel(s, 0x500004d0, 0x3f3);
                    qtest_writel(s, 0x50000480, level);
                    qtest_writel(s, 0x50000000, write ? 0x20080000 : endpoint);
                    qtest_writel(s, 0x50000004, write ? endpoint : 0x20081000);
                    qtest_writel(s, 0x50000008, 3);
                    qtest_writel(s, 0x50000010, ctrl); /* Select timer before credits. */
                    qtest_writel(s, 0x50000440, 0x00010007);
                    qtest_clock_step(s, (period * 7 >> 32) + 1);
                    qtest_writel(s, 0x50000440, 0);
                    qtest_writel(s, 0x5000000c, ctrl);
                    qtest_clock_step(s, 1000);
                    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 2);
                    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                                    ctrl | 0x04000000);
                    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0);
                    if (write) {
                        expected = alias == 0 ? payload[0] :
                            alias == 1 ? expected ^ payload[0] :
                            alias == 2 ? expected | payload[0] :
                                         expected & ~payload[0];
                    }
                    g_assert_cmphex(qtest_readl(s, address[t]), ==, expected);
                    g_assert_cmphex(qtest_readl(s, 0x20081000), ==,
                                    write ? 0x51a7c03d : expected);
                    qtest_writel(s, policy[t], 0xacce00bf); /* DMA only denied. */
                    qtest_writel(s, 0x50000440, 0x00010001);
                    qtest_clock_step(s, 1000);
                    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, ctrl | error);
                    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 2);
                    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1);
                    qtest_writel(s, policy[t], 0xacce00ff);
                    qtest_clock_step(s, 1000); /* Policy repair is not restart. */
                    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, ctrl | error);
                    g_assert_cmphex(qtest_readl(s, address[t]), ==, expected);
                    g_assert_cmphex(qtest_readl(s, 0x20081004), ==, 0x51a7c03d);
                    /* Explicitly restore the failed pair's addresses: error
                     * address advancement is not used as an output oracle.
                     */
                    qtest_writel(s, 0x50000010, ctrl | error);
                    qtest_writel(s, 0x50000400, 1);
                    qtest_writel(s, 0x50000000, write ? 0x20080004 : endpoint);
                    qtest_writel(s, 0x50000004, write ? endpoint : 0x20081004);
                    qtest_writel(s, 0x50000008, 2);
                    qtest_writel(s, 0x5000000c, ctrl);
                    qtest_clock_step(s, 1000);
                    for (unsigned i = 1; write && i < 3; i++) {
                        expected = alias == 0 ? payload[i] :
                            alias == 1 ? expected ^ payload[i] :
                            alias == 2 ? expected | payload[i] :
                                         expected & ~payload[i];
                    }
                    g_assert_cmphex(qtest_readl(s, address[t]), ==, expected);
                    g_assert_cmphex(qtest_readl(s, address[t] + 4), ==, 0x8ce752a9);
                    for (unsigned i = 0; i < 4; i++) {
                        g_assert_cmphex(qtest_readl(s, 0x20081000 + i * 4), ==,
                                        !write && i < 3 ? expected : 0x51a7c03d);
                        g_assert_cmphex(qtest_readl(s, 0x20080000 + i * 4), ==,
                                        i < 3 ? payload[i] : 0xf28d5143);
                    }
                    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 0);
                    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, ctrl);
                    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1);
                }
            }
        }
    }
    qtest_quit(s);
}

static void test_psm_processor_selection(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    g_assert_cmphex(qtest_readl(s, 0x40018008), ==, 0);
    qtest_writel(s, 0x40018008, 0x00800000);
    qtest_writel(s, 0x4001a008, 0x01000000);
    g_assert_cmphex(qtest_readl(s, 0x40019008), ==, 0x01800000);
    qtest_writel(s, 0x40019008, 0x00800000);
    g_assert_cmphex(qtest_readl(s, 0x40018008), ==, 0x01000000);
    qtest_writel(s, 0x4001b008, 0x01000000);
    g_assert_cmphex(qtest_readl(s, 0x40018008), ==, 0);
    qtest_writel(s, 0x40018008, 0xfe800000); /* Reserved high bits ignored. */
    g_assert_cmphex(qtest_readl(s, 0x40018008), ==, 0x00800000);
    /* Every Table564 stage is RW; A2 was seen with WDSEL 0x01fffffe. */
    qtest_writel(s, 0x40018008, 0x01000020);
    g_assert_cmphex(qtest_readl(s, 0x40018008), ==, 0x01000020);
    qtest_writel(s, 0x40018008, 0x01fffffe);
    g_assert_cmphex(qtest_readl(s, 0x40018008), ==, 0x01fffffe);
    qtest_writel(s, 0x4001a008, 0xffffffff);
    g_assert_cmphex(qtest_readl(s, 0x40018008), ==, 0x01ffffff);
    qtest_writeb(s, 0x4001800b, 1);
    qtest_writew(s, 0x4001800a, 0x100);
    g_assert_cmphex(qtest_readl(s, 0x40018008), ==, 0x01ffffff);
    qtest_writel(s, 0x40018008, 0x00800000);
    for (unsigned alias = 0; alias < 4; alias++) {
        qtest_writel(s, 0x40018000 + alias * 0x1000, 0x01ffffff);
        g_assert_cmphex(qtest_readl(s, 0x40018000), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x40018004), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x40018008), ==, 0x00800000);
    }
    /* A2 measurement: DONE 0x1ffffff when up, 0x0ffffff with PROC1 held. */
    g_assert_cmphex(qtest_readl(s, 0x4001800c), ==, 0x01ffffff);
    qtest_writel(s, 0x40018004, 0x01000000);
    g_assert_cmphex(qtest_readl(s, 0x4001800c), ==, 0x00ffffff);
    /* Release completion needs real CPU reset work: test_proc1_hold.py. */
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x40018008), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x4001800c), ==, 0x01ffffff);
    qtest_quit(s);
}

static void psm_watchdog_pulse(QTestState *s, uint32_t wdsel)
{
    qtest_writel(s, 0x40018008, wdsel);
    qtest_set_irq_in(s, "/machine/psm", "watchdog", 0, 1);
    qtest_set_irq_in(s, "/machine/psm", "watchdog", 0, 0);
    qtest_clock_step(s, 1000);
}

static void test_psm_sio_stage(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    /* Measured on A2: a processor-only watchdog keeps PERI_NONSEC
     * and spinlocks; a SIO-only WDSEL clears both (and resets both cores,
     * checked with real CPUs by test_sio_peri_nonsec.py). ACCESSCTRL is the
     * next PSM stage (section7.4.1), so its policy returns to reset too;
     * that part is datasheet sequencing, not measured. */
    qtest_writel(s, 0xd0000190, 0x21);
    g_assert_cmphex(qtest_readl(s, 0xd0000178), ==, 0x40000000);
    qtest_writel(s, 0xd000014c, 0); /* Release lock19, keep lock30 only. */
    g_assert_cmphex(qtest_readl(s, 0xd000005c), ==, 0x40000000);
    qtest_writel(s, 0x400600b4, 0xacce00fc);
    g_assert_cmphex(qtest_readl(s, 0x400600b4), ==, 0xfc);
    for (unsigned n = 0; n < 4; n++) {
        qtest_writel(s, 0xd0000054, 0x5a5a5a50 + n); /* Fill core0 -> core1. */
    }
    qtest_writel(s, 0xd0000010, 0x00a5005a); /* SIO GPIO_OUT / GPIO_OE. */
    qtest_writel(s, 0xd0000030, 0x00ff00ff);
    g_assert_cmphex(qtest_readl(s, 0xd0000050) & 2, ==, 0);
    psm_watchdog_pulse(s, 0x01800000);
    g_assert_cmphex(qtest_readl(s, 0xd0000190), ==, 0x21);
    g_assert_cmphex(qtest_readl(s, 0xd000005c), ==, 0x40000000);
    g_assert_cmphex(qtest_readl(s, 0x400600b4), ==, 0xfc);
    g_assert_cmphex(qtest_readl(s, 0xd0000050) & 2, ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xd0000010), ==, 0x00a5005a);
    g_assert_cmphex(qtest_readl(s, 0xd0000030), ==, 0x00ff00ff);
    psm_watchdog_pulse(s, 0x00200000);
    g_assert_cmphex(qtest_readl(s, 0xd0000190), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xd000005c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400600b4), ==, 0xb8);
    g_assert_cmphex(qtest_readl(s, 0xd0000050) & 2, ==, 2); /* FIFO reset. */
    g_assert_cmphex(qtest_readl(s, 0xd0000010), ==, 0); /* GPIO reset. */
    g_assert_cmphex(qtest_readl(s, 0xd0000030), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40018008), ==, 0x00200000);
    /* The lowest selected stage wins: ACCESSCTRL|PROC1 resets policy (and
     * both processors) but not SIO state. */
    qtest_writel(s, 0xd0000190, 0x10);
    g_assert_cmphex(qtest_readl(s, 0xd0000178), ==, 0x40000000);
    qtest_writel(s, 0x400600b4, 0xacce00fc);
    qtest_writel(s, 0xd0000010, 0x3c);
    qtest_writel(s, 0xd0000030, 0xc3);
    psm_watchdog_pulse(s, 0x01400000);
    g_assert_cmphex(qtest_readl(s, 0xd0000010), ==, 0x3c);
    g_assert_cmphex(qtest_readl(s, 0xd0000030), ==, 0xc3);
    g_assert_cmphex(qtest_readl(s, 0xd0000190), ==, 0x10);
    g_assert_cmphex(qtest_readl(s, 0xd000005c), ==, 0x40000000);
    g_assert_cmphex(qtest_readl(s, 0x400600b4), ==, 0xb8);
    qtest_quit(s);
}

static void test_dma_mpu(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x20080000, 0xa729d14e);
    /* Every region and level; exact 32-byte bounds and lowest-region winner. */
    for (unsigned region = 0; region < 8; region++) {
        for (unsigned level = 0; level < 4; level++) {
            for (unsigned minimum = 0; minimum < 4; minimum++) {
                uint32_t bar = 0x50000504 + region * 8;

                qtest_writel(s, 0x40022000, 4);
                qtest_writel(s, 0x40023000, 4);
                qtest_writel(s, 0x20081000, 0x413eb86d);
                qtest_writel(s, 0x50000480, level);
                qtest_writel(s, bar, 0x2008101f); /* Masks low five bits. */
                qtest_writel(s, bar + 4, 0x20081001 | (minimum << 1));
                qtest_writel(s, 0x50000000, 0x20080000);
                qtest_writel(s, 0x50000004, 0x20081000);
                qtest_writel(s, 0x50000008, 1);
                qtest_writel(s, 0x5000000c, 0x00fe0059);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                                level < minimum ? 0xa0fe0059 : 0x00fe0059);
                g_assert_cmphex(qtest_readl(s, 0x20081000), ==,
                                level < minimum ? 0x413eb86d : 0xa729d14e);
            }
        }
    }
    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x50000480, 0); /* NSU channel. */
    qtest_writel(s, 0x50000500, 6); /* Unmatched addresses require SP. */
    qtest_writel(s, 0x50000504, 0x20080000);
    qtest_writel(s, 0x50000508, 0x20080001); /* Region0 permits NSU source. */
    qtest_writel(s, 0x5000050c, 0x20080000);
    qtest_writel(s, 0x50000510, 0x20081027); /* Later SP overlaps source. */
    qtest_writel(s, 0x50000514, 0x20081000);
    qtest_writel(s, 0x50000518, 0x20081001); /* Loses to region1 at dest. */
    qtest_writel(s, 0x50000000, 0x2008001c); /* Last aligned word in source. */
    qtest_writel(s, 0x50000004, 0x20081000);
    qtest_writel(s, 0x50000008, 1);
    qtest_writel(s, 0x5000000c, 0x007e0059);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0xa07e0059);
    qtest_writel(s, 0x50000510, 0); /* Disable region1. */
    qtest_writel(s, 0x2008001c, 0xf24d6893);
    qtest_writel(s, 0x50000000, 0x2008001c);
    qtest_writel(s, 0x50000004, 0x2008101c);
    qtest_writel(s, 0x5000000c, 0xa07e0059); /* W1C, restart after error. */
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x2008101c), ==, 0xf24d6893);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0x007e0059);
    qtest_writel(s, 0x50000000, 0x20080020); /* First excluded source word. */
    qtest_writel(s, 0x50000004, 0x20081000);
    qtest_writel(s, 0x5000000c, 0x007e0059);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0xc07e0059);
    /* Errors block retrigger even after policy repair, until W1C. */
    qtest_writel(s, 0x50000500, 0);
    qtest_writel(s, 0x50000450, 1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0xc07e0059);
    /* Live MPU changes after two beats, crossing a 32-byte region boundary.
     * Every region/context and source/destination direction; SP is the allowed
     * control for the newly SP-only region. No physical pipeline claim.
     */
    for (unsigned region = 0; region < 8; region++) {
        for (unsigned level = 0; level < 4; level++) {
            for (unsigned write = 0; write < 2; write++) {
                unsigned n = region * 2 + write;
                uint32_t channel = 0x50000000 + n * 64;
                uint32_t ctrl = 0x00760059 | (n << 13);
                uint32_t bar = 0x50000504 + region * 8;
                uint32_t boundary = write ? 0x20081020 : 0x20080020;
                uint32_t error = level == 3 ? 0 :
                                 write ? 0xa0000000 : 0xc0000000;
                uint64_t period = clock_period(s, "/machine/core0/cpuclk");
                unsigned completed = error ? 2 : 5;

                qtest_writel(s, 0x40022000, 4);
                qtest_writel(s, 0x40023000, 4);
                for (unsigned i = 0; i < 16; i++) {
                    qtest_writel(s, 0x20080000 + i * 4, 0x39a751e3 ^ (i * 0x10203));
                    qtest_writel(s, 0x20081000 + i * 4, 0xc58b206d ^ i);
                }
                qtest_writel(s, 0x50000480 + n * 4, level);
                qtest_writel(s, 0x500004d0, 0x3f3); /* NSU timer0. */
                qtest_writel(s, channel, 0x20080018);
                qtest_writel(s, channel + 4, 0x20081018);
                qtest_writel(s, channel + 8, 5);
                qtest_writel(s, channel + 16, ctrl & ~1u);
                qtest_writel(s, 0x50000440, 0x00010007);
                qtest_clock_step(s, (period * 14 >> 32) + 1);
                qtest_writel(s, 0x50000440, 0);
                g_assert_cmphex(qtest_readl(s, 0x50000800 + n * 64), ==, 2);
                qtest_writel(s, channel + 12, ctrl);
                qtest_clock_step(s, 10000);
                g_assert_cmphex(qtest_readl(s, channel + 8), ==, 3);
                g_assert_cmphex(qtest_readl(s, channel + 12), ==, ctrl | 0x04000000);

                qtest_writel(s, bar, boundary);
                qtest_writel(s, bar + 4, boundary | 7); /* SP-only, enabled. */
                qtest_writel(s, 0x50000440, 0x00010001);
                qtest_clock_step(s, 10000);
                g_assert_cmphex(qtest_readl(s, channel + 12), ==, ctrl | error);
                g_assert_cmphex(qtest_readl(s, channel + 8), ==, error ? 3 : 0);
                g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1u << n);
                for (unsigned i = 0; i < 16; i++) {
                    uint32_t input = 0x39a751e3 ^ (i * 0x10203);
                    uint32_t expected = i >= 6 && i < 6 + completed ?
                                        input : 0xc58b206d ^ i;

                    g_assert_cmphex(qtest_readl(s, 0x20081000 + i * 4), ==, expected);
                    g_assert_cmphex(qtest_readl(s, 0x20080000 + i * 4), ==, input);
                }
                qtest_writel(s, bar + 4, 0); /* Repair alone cannot restart. */
                qtest_writel(s, 0x50000400, 1u << n);
                if (error) {
                    qtest_writel(s, 0x50000450, 1u << n);
                    qtest_clock_step(s, 10000);
                    g_assert_cmphex(qtest_readl(s, channel + 8), ==, 3);
                    g_assert_cmphex(qtest_readl(s, channel + 12), ==, ctrl | error);
                    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0);
                    qtest_writel(s, channel, 0x20080020);
                    qtest_writel(s, channel + 4, 0x20081020);
                    qtest_writel(s, channel + 8, 3);
                    qtest_writel(s, channel + 12, ctrl | error);
                    qtest_clock_step(s, 10000);
                    g_assert_cmphex(qtest_readl(s, channel + 8), ==, 0);
                    g_assert_cmphex(qtest_readl(s, channel + 12), ==, ctrl);
                    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1u << n);
                    for (unsigned i = 0; i < 16; i++) {
                        g_assert_cmphex(qtest_readl(s, 0x20081000 + i * 4), ==,
                            i >= 6 && i < 11 ? 0x39a751e3 ^ (i * 0x10203) :
                                              0xc58b206d ^ i);
                    }
                }
            }
        }
    }
    qtest_quit(s);
}

static void test_dma_triggers(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    const uint32_t triggers[] = { 0x007e0051, 1, 0x20081000, 0x20080000 };

    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x20080000, 0x93a562e7);
    /* Four hardware register aliases, not APB atomic XOR/SET/CLR aliases. */
    for (unsigned alias = 0; alias < 4; alias++) {
        qtest_writel(s, 0x20081000, 0x3c8a5210);
        qtest_writel(s, 0x50000000, 0x20080000);
        qtest_writel(s, 0x50000004, 0x20081000);
        qtest_writel(s, 0x50000008, 1);
        qtest_writel(s, 0x50000010, 0x007e0051);
        qtest_writel(s, 0x5000000c + alias * 16, triggers[alias]);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0x20081000), ==, 0x3c8a52e7);
    }
    /* Unsupported enable/configuration rejects before count/control mutation. */
    qtest_writel(s, 0x5000000c, 0x007e005d); /* Reserved size3. */
    qtest_writel(s, 0x50000008, 0x10000007); /* Self-trigger mode unsupported. */
    qtest_writel(s, 0x5000000c, 0x00740059); /* Peripheral DREQ58 unsupported. */
    qtest_writel(s, 0x5000000c, 0x027e0059); /* Sniffer unsupported. */
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0x007e0051);
    g_assert_cmphex(qtest_readl(s, 0x50000804), ==, 1);
    qtest_writel(s, 0x50000010, 0x00fe0051); /* IRQ_QUIET null trigger. */
    qtest_writel(s, 0x50000400, 0xffff);
    qtest_writel(s, 0x5000001c, 0);
    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1);
    /* Ordered completion chaining cannot escalate from NSU channel0 to SP1. */
    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x50000480, 0);
    qtest_writel(s, 0x20080000, 0x195e3ba7);
    qtest_writel(s, 0x20080020, 0x6dc29048);
    qtest_writel(s, 0x20081000, 0);
    qtest_writel(s, 0x20081004, 0x491fa53b);
    qtest_writel(s, 0x20081020, 0xa59231dc);
    qtest_writel(s, 0x50000040, 0x20080020);
    qtest_writel(s, 0x50000044, 0x20081020);
    qtest_writel(s, 0x50000048, 1);
    qtest_writel(s, 0x50000050, 0x007e0059); /* SP1 armed, chains to NSU0. */
    qtest_writel(s, 0x50000000, 0x20080000);
    qtest_writel(s, 0x50000004, 0x20081000);
    qtest_writel(s, 0x50000008, 1);
    qtest_writel(s, 0x5000000c, 0x007e2049); /* NSU0 chains to SP1: blocked. */
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x20081000), ==, 0x195e3ba7);
    g_assert_cmphex(qtest_readl(s, 0x20081020), ==, 0xa59231dc);
    qtest_writel(s, 0x20080000, 0x8136d5ac);
    qtest_writel(s, 0x50000450, 2); /* SP1 completes, then NSU0 sees new data. */
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x20081020), ==, 0x6dc29048);
    g_assert_cmphex(qtest_readl(s, 0x20081004), ==, 0x8136d5ac);
    qtest_quit(s);
}

static void test_bootram(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    unsigned n;

    qtest_writel(s, 0x400e03fc, 0x18273645);
    qtest_writel(s, 0x400e13fc, 0x00ff00ff);
    qtest_writel(s, 0x400e23fc, 0x80000000);
    qtest_writel(s, 0x400e33fc, 0x00003000);
    g_assert_cmphex(qtest_readl(s, 0x400e03fc), ==, 0x98d806ba);
    g_assert_cmphex(qtest_readb(s, 0x400e03ff), ==, 0x98);
    g_assert_cmphex(qtest_readw(s, 0x400e03fc), ==, 0x06ba);
    qtest_writeb(s, 0x400e03fd, 0x51);
    g_assert_cmphex(qtest_readl(s, 0x400e03fc), ==, 0x98d851ba);
    qtest_writel(s, 0x400e03fc, 0x98d806ba);
    qtest_writel(s, 0x400e0800, 0x12340000);
    qtest_writel(s, 0x400e0800, 0x00005678);
    qtest_writel(s, 0x400e0800, 0);
    g_assert_cmphex(qtest_readl(s, 0x400e0800), ==, 0x12345678);
    qtest_writel(s, 0x400e0804, 0x89abcdef);
    g_assert_cmphex(qtest_readl(s, 0x400e0804), ==, 0x89abcdef);
    for (n = 0; n < 8; n++) {
        uint32_t address = 0x400e080c + n * 4;

        g_assert_cmphex(qtest_readl(s, address), ==, 1u << n);
        g_assert_cmphex(qtest_readl(s, address), ==, 0);
    }
    g_assert_cmphex(qtest_readl(s, 0x400e0808), ==, 0);
    qtest_writel(s, 0x400e0820, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(s, 0x400e0808), ==, 0x20);
    g_assert_cmphex(qtest_readl(s, 0x400e0820), ==, 0x20);
    qtest_writel(s, 0x400e0808, 0);
    g_assert_cmphex(qtest_readl(s, 0x400e0820), ==, 0);
    qtest_writel(s, 0x400e0808, 0xffffff42);
    g_assert_cmphex(qtest_readl(s, 0x400e0808), ==, 0x42);
    g_assert_cmphex(qtest_readl(s, 0x400e0820), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400e0810), ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x400e0810), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400e0808), ==, 0x40);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x400e0808), ==, 0xff);
    g_assert_cmphex(qtest_readl(s, 0x400e0800), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400e0804), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400e03fc), ==, 0x98d806ba);
    qtest_quit(s);
}

static void bootram_dma_word(QTestState *s, unsigned context, uint32_t addr,
                             bool write, uint32_t value, bool allowed)
{
    unsigned n = context * 5;
    uint32_t ch = 0x50000000 + n * 64;
    uint32_t ctrl = 0x007e0009 | n << 13;

    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x20080000, 0x5ca193e7);
    qtest_writel(s, 0x20080004, write ? value : 0x72b4e96a);
    qtest_writel(s, 0x20080008, 0xa624d83b);
    qtest_writel(s, 0x50000480 + n * 4, 3 - context);
    qtest_writel(s, ch, write ? 0x20080004 : addr);
    qtest_writel(s, ch + 4, write ? addr : 0x20080004);
    qtest_writel(s, ch + 8, 1);
    qtest_writel(s, ch + 12, ctrl);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, ch + 12), ==, ctrl |
                    (allowed ? 0 : write ? 0xa0000000 : 0xc0000000));
    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1u << n);
    g_assert_cmphex(qtest_readl(s, 0x20080004), ==,
                    write || allowed ? value : 0x72b4e96a);
    g_assert_cmphex(qtest_readl(s, 0x20080000), ==, 0x5ca193e7);
    g_assert_cmphex(qtest_readl(s, 0x20080008), ==, 0xa624d83b);
}

static void test_bootram_callers(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    for (unsigned context = 0; context < 4; context++) {
        bool allowed = context < 2;

        /* Explicit whole-system QTest reset, not PSM or RAM-reset authority. */
        qtest_system_reset(s);
        g_assert_cmphex(qtest_readl(s, 0x400e0800), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400e0804), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400e0808), ==, 0xff);
        qtest_writel(s, 0x20081004, 0x831da67c);
        bootram_dma_word(s, context, 0x20081004, false, 0x831da67c, true);
        bootram_dma_word(s, context, 0x20081004, true, 0x62e948b5, true);
        g_assert_cmphex(qtest_readl(s, 0x20081004), ==, 0x62e948b5);
        for (unsigned end = 0; end < 2; end++) {
            uint32_t addr = end ? 0x400e03fc : 0x400e0000;
            uint32_t guard = end ? addr - 4 : addr + 4;

            for (unsigned alias = 0; alias < 4; alias++) {
                uint32_t expected = !allowed ? 0x9362a71d :
                    alias == 0 ? 0x4e95c328 : alias == 1 ? 0xddf76435 :
                    alias == 2 ? 0xdff7e73d : 0x91622415;

                qtest_writel(s, addr, 0x9362a71d);
                qtest_writel(s, guard, 0xa8365be2);
                bootram_dma_word(s, context, addr + alias * 0x1000,
                                 false, 0x9362a71d, allowed);
                bootram_dma_word(s, context, addr + alias * 0x1000,
                                 true, 0x4e95c328, allowed);
                for (unsigned read_alias = 0; read_alias < 4; read_alias++) {
                    g_assert_cmphex(qtest_readl(s, addr + read_alias * 0x1000),
                                    ==, expected);
                }
                g_assert_cmphex(qtest_readl(s, guard), ==, 0xa8365be2);
            }
        }
        for (unsigned latch = 0; latch < 2; latch++) {
            uint32_t addr = 0x400e0800 + latch * 4;
            uint32_t a = latch ? 0x84206109 : 0x12560000;
            uint32_t b = latch ? 0x08128450 : 0x00003478;

            qtest_writel(s, addr, a);
            bootram_dma_word(s, context, addr, false, a, allowed);
            bootram_dma_word(s, context, addr, true, b, allowed);
            g_assert_cmphex(qtest_readl(s, addr), ==, allowed ? a | b : a);
            bootram_dma_word(s, context, addr, true, 0, allowed);
            g_assert_cmphex(qtest_readl(s, addr), ==, allowed ? a | b : a);
            bootram_dma_word(s, context, addr, true, ~a, allowed);
            g_assert_cmphex(qtest_readl(s, addr), ==, allowed ? UINT32_MAX : a);
        }
        for (unsigned lock = 0; lock < 8; lock++) {
            uint32_t addr = 0x400e080c + lock * 4;
            uint32_t bit = 1u << lock;
            uint32_t free = 0xff;

            /* Previous locks are released. STAT must never claim one. */
            bootram_dma_word(s, context, 0x400e0808, false, free, allowed);
            bootram_dma_word(s, context, addr, false, bit, allowed);
            free = allowed ? 0xff ^ bit : 0xff;
            g_assert_cmphex(qtest_readl(s, 0x400e0808), ==, free);
            bootram_dma_word(s, context, addr, false, 0, allowed);
            g_assert_cmphex(qtest_readl(s, 0x400e0808), ==, free);
            if (!allowed) {
                /* Debug claims the lock so a denied NS release is observable. */
                g_assert_cmphex(qtest_readl(s, addr), ==, bit);
            }
            bootram_dma_word(s, context, addr, true, 0, allowed);
            g_assert_cmphex(qtest_readl(s, 0x400e0808), ==,
                            allowed ? 0xff : 0xff ^ bit);
            if (allowed) {
                bootram_dma_word(s, context, addr, false, bit, true);
            }
            bootram_dma_word(s, context, addr, true, 0x6a5193e7, allowed);
            g_assert_cmphex(qtest_readl(s, 0x400e0808), ==,
                            allowed ? 0xff : 0xff ^ bit);
            qtest_writel(s, addr, 0); /* Restore for next literal lock. */
        }
        /* Dedicated selected-core debug ports reach the same seeded RAM,
         * latches and nonclaiming STAT; no NS attribute inference. */
        for (unsigned core = 0; core < 2; core++) {
            const uint32_t addresses[] = {
                0x400e03fc, 0x400e0800, 0x400e0804, 0x400e0808,
            };
            const uint32_t values[] = {
                allowed ? 0x91622415 : 0x9362a71d,
                allowed ? UINT32_MAX : 0x12560000,
                allowed ? UINT32_MAX : 0x84206109, 0xff,
            };

            for (unsigned i = 0; i < G_N_ELEMENTS(addresses); i++) {
                g_autofree char *command = g_strdup_printf("xp /1wx 0x%x",
                                                           addresses[i]);
                g_autofree char *value = g_strdup_printf(": 0x%08x", values[i]);
                QDict *response = qtest_qmp(s,
                    "{'execute':'human-monitor-command','arguments':"
                    "{'command-line':%s,'cpu-index':%u}}", command, core);

                g_assert_nonnull(strstr(qdict_get_str(response, "return"), value));
                qobject_unref(response);
            }
            g_assert_cmphex(qtest_readl(s, 0x400e0808), ==, 0xff);
        }
    }
    qtest_quit(s);
}

static void test_powman(gconstpointer profile)
{
    QTestState *s = qtest_initf("-machine rp2350,silicon-profile=%s",
                              (const char *)profile);
    QDict *response;
    unsigned n;

    response = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                         "{'path':'/machine','property':'silicon-profile'}}");
    g_assert_cmpstr(qdict_get_str(response, "return"), ==, profile);
    qobject_unref(response);
    response = qtest_qmp(s, "{'execute':'qom-set','arguments':"
                         "{'path':'/machine','property':'silicon-profile',"
                         "'value':'a2'}}");
    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(response, "error"), "desc"),
                    ==, "silicon-profile is startup-only");
    qobject_unref(response);

    g_assert_cmphex(qtest_readl(s, 0x400600b0), ==, 0xb8);
    g_assert_cmphex(qtest_readl(s, 0x4010002c), ==, 0x80000);
    g_assert_cmphex(qtest_readl(s, 0x40100030), ==, 0);
    qtest_writel(s, 0x40100030, 0x5afeffff);
    g_assert_cmphex(qtest_readl(s, 0x40100030), ==, 0x1111);
    qtest_writel(s, 0x40100030, 0x1000);
    g_assert_cmphex(qtest_readl(s, 0x40100030), ==, 0x1111);
    g_assert_cmphex(qtest_readl(s, 0x40100000), ==, 1);
    qtest_writel(s, 0x40100000, 0x5afe0001);
    qtest_writel(s, 0x40100030, 0x5afe1000);
    g_assert_cmphex(qtest_readl(s, 0x40100030), ==, 0x1000);
    g_assert_cmphex(qtest_readl(s, 0x40100004), ==, 0x8050);
    g_assert_cmphex(qtest_readl(s, 0x4010000c), ==, 0xb0);
    /* Endpoint policy still precedes the powered-on VREG profile. */
    bootram_dma_word(s, 0, 0x4010000c, false, 0, false);
    qtest_writel(s, 0x400600b0, 0xacce00fc);
    bootram_dma_word(s, 0, 0x40100004, false, 0x8050, true);
    bootram_dma_word(s, 0, 0x4010000c, false, 0xb0, true);
    bootram_dma_word(s, 0, 0x40100004, true, 0x5afe8050, true);
    bootram_dma_word(s, 0, 0x4010000c, true, 0x5afe00b0, true);
    /* Ignore reserved/RO bits, not requests for regulator transitions. */
    bootram_dma_word(s, 0, 0x40100004, true, 0x5afecedf, true);
    bootram_dma_word(s, 0, 0x4010000c, true, 0x5afefebd, true);
    static const struct { uint32_t offset, value; } vreg_unsupported[] = {
        { 4, 0x5afea050 }, /* Unlock is outside the fixed profile. */
        { 4, 0x5afe0050 }, /* Regulator reset. */
        { 4, 0x5afe9050 }, /* Isolate. */
        { 4, 0x5afe8150 }, /* Voltage-limit disable. */
        { 4, 0x5afe8040 }, /* Temperature protection threshold. */
        { 0xc, 0x5afe00c0 }, /* Non-default VSEL. */
        { 0xc, 0x5afe00b2 }, /* High impedance. */
    };

    for (n = 0; n < G_N_ELEMENTS(vreg_unsupported); n++) {
        bootram_dma_word(s, 0, 0x40100000 + vreg_unsupported[n].offset,
                         true, vreg_unsupported[n].value, false);
        g_assert_cmphex(qtest_readl(s, 0x40100004), ==, 0x8050);
        g_assert_cmphex(qtest_readl(s, 0x4010000c), ==, 0xb0);
        g_assert_cmphex(qtest_readl(s, 0x40100000), ==, 0);
    }
    for (n = 1; n < 4; n++) {
        bootram_dma_word(s, 0, 0x40100004 + n * 0x1000,
                         false, 0, false);
        bootram_dma_word(s, 0, 0x4010000c + n * 0x1000,
                         true, 0x5afe00b0, false);
    }
    bootram_dma_word(s, 2, 0x40100004, true, 0x5afe8050, false);
    bootram_dma_word(s, 2, 0x4010000c, true, 0x000000c0, false);
    g_assert_cmphex(qtest_readl(s, 0x40100000), ==, 0);
    bootram_dma_word(s, 0, 0x4010000c, true, 0x000000c0, true);
    g_assert_cmphex(qtest_readl(s, 0x40100000), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x4010000c), ==, 0xb0);
    qtest_writel(s, 0x40100000, 0x5afe0001);
    qtest_writew(s, 0x40100004, 0);
    g_assert_cmphex(qtest_readl(s, 0x40100004), ==, 0x8050);
    g_assert_cmphex(qtest_readl(s, 0x40100000), ==, 0);
    qtest_writel(s, 0x4010002c, 1);
    g_assert_cmphex(qtest_readl(s, 0x4010002c), ==, 0x80000);
    g_assert_cmphex(qtest_readl(s, 0x40100000), ==, 1);
    qtest_writel(s, 0x40100000, 0x5afe0000);
    g_assert_cmphex(qtest_readl(s, 0x40100000), ==, 1);
    qtest_writel(s, 0x40100000, 0x5afe0001);
    g_assert_cmphex(qtest_readl(s, 0x40100000), ==, 0);
    qtest_writel(s, 0x4010002c, 0x5afeffff);
    g_assert_cmphex(qtest_readl(s, 0x4010002c), ==, 0x80001);
    qtest_writel(s, 0x4010002c, 0x5afe0000);
    g_assert_cmphex(qtest_readl(s, 0x4010002c), ==, 0x80000);
    qtest_writel(s, 0x4010002c, 0x5afe0001);
    g_assert_cmphex(qtest_readl(s, 0x40100038), ==, 0);
    qtest_writel(s, 0x40100038, 0x5afe0000);
    g_assert_cmphex(qtest_readl(s, 0x40100088), ==, 0);
    qtest_writel(s, 0x40103088, 0x5afe0020);
    for (n = 0; n < 4; n++) {
        uint32_t address = 0x4010008c + n * 4;

        g_assert_cmphex(qtest_readl(s, address), ==, 0x3f);
        qtest_writel(s, address + 0x3000, 0x5afe0040);
        qtest_writel(s, address, 0x5afe003f);
        qtest_writel(s, address + 0x1000, 0x5afe0000);
        qtest_writel(s, address + 0x2000, 0x5afe003f);
        g_assert_cmphex(qtest_readl(s, address + 0x1000), ==, 0x3f);
    }
    for (n = 0; n < 12; n++) {
        uint32_t address = 0x401000b0 + n * 4;

        g_assert_cmphex(qtest_readl(s, address), ==, 0);
        qtest_writel(s, address, 0x12345670 + n);
        qtest_writel(s, address + 0x1000, 0x00ff00ff);
        qtest_writel(s, address + 0x2000, 0x80000000);
        qtest_writel(s, address + 0x3000, 0x00003000);
        g_assert_cmphex(qtest_readl(s, address + 0x2000), ==,
                        0x92cb468f - n);
    }
    /* Full-width scratch writes are exempt from POWMAN's password rule. */
    g_assert_cmphex(qtest_readl(s, 0x40100000), ==, 0);
    qtest_writel(s, 0x401000a8, 0x5afe0001);
    g_assert_cmphex(qtest_readl(s, 0x401000a8), ==, 0);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x4010002c), ==, 0x80000);
    g_assert_cmphex(qtest_readl(s, 0x40100000), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40100004), ==, 0x8050);
    g_assert_cmphex(qtest_readl(s, 0x4010000c), ==, 0xb0);
    for (n = 0; n < 12; n++) {
        g_assert_cmphex(qtest_readl(s, 0x401000b0 + n * 4), ==,
                        0x92cb468f - n);
    }
    qtest_quit(s);
}

static void test_watchdog_scratch(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    unsigned n;

    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 0);
    qtest_writel(s, 0x400d8008, 3);
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 0);
    for (n = 0; n < 8; n++) {
        g_assert_cmphex(qtest_readl(s, 0x400d800c + n * 4), ==, 0);
        qtest_writel(s, 0x400d800c + n * 4, 0x12345670 + n);
    }
    qtest_writel(s, 0x400d9018, 0x00ff00ff);
    qtest_writel(s, 0x400da018, 0x80000000);
    qtest_writel(s, 0x400db018, 0x00003000);
    g_assert_cmphex(qtest_readl(s, 0x400db018), ==, 0x92cb468c);
    qtest_system_reset(s);
    for (n = 0; n < 8; n++) {
        g_assert_cmphex(qtest_readl(s, 0x400d800c + n * 4), ==,
                        n == 3 ? 0x92cb468c : 0x12345670 + n);
    }
    qtest_quit(s);
}

static void test_watchdog_countdown(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x07000000);
    qtest_writel(s, 0x400da000, 0x40000000); /* Zero-at-enable rejects. */
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x07000000);
    qtest_writel(s, 0x400d800c, 0x7326a9e1);
    qtest_writel(s, 0x40108034, 12); /* WATCHDOG tick, nominal1us. */
    qtest_writel(s, 0x40108030, 1);
    qtest_writel(s, 0x400d8004, 9);
    qtest_writel(s, 0x400da000, 0x40000000);
    qtest_clock_step(s, 2500);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000007);
    qtest_writel(s, 0x400db000, 0x40000000); /* Pause retains whole ticks. */
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x07000007);
    qtest_writel(s, 0x400d8004, 0x01000003); /* LOAD masks to24 bits. */
    qtest_writel(s, 0x400da000, 0x40000000);
    qtest_writel(s, 0x400d8004, 0); /* Unsupported enabled-zero load rejects. */
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000003);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000002);
    qtest_writel(s, 0x40108030, 0);
    qtest_clock_step(s, 9000);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000002);
    qtest_writel(s, 0x40108034, 24); /* Resume at half the old rate. */
    qtest_writel(s, 0x40108030, 1);
    qtest_clock_step(s, 3999);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000001);
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000000);
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 1);
    qtest_writel(s, 0x400d8004, 5); /* Reload rearms after timeout. */
    qtest_writel(s, 0x400db000, 0x80000000); /* CLR of SC trigger cannot fire. */
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000005);
    qtest_writel(s, 0x400d9000, 0x80000000); /* XOR from clear triggers FORCE. */
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 2);
    qtest_clock_step(s, 20000); /* No stale timeout may replace FORCE. */
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x400d800c), ==, 0x7326a9e1);
    qtest_writel(s, 0x400d8008, 3);
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 2);
    /* Pause bits are stored; with no debug halts modeled they never pause. */
    qtest_writel(s, 0x400db000, 0x01000000);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x46000000);
    qtest_writel(s, 0x400da000, 0x01000000);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000000);
    qtest_writel(s, 0x400d8004, 3);
    qtest_clock_step(s, 1000); /* Half a tick before the core-only event. */
    qtest_set_irq_in(s, "/machine/watchdog", "core-reset", 0, 1);
    qtest_set_irq_in(s, "/machine/watchdog", "core-reset", 0, 0);
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000003);
    g_assert_cmphex(qtest_readl(s, 0x400d800c), ==, 0x7326a9e1);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000002);
    qtest_clock_step(s, 4000); /* Warm reset did not cancel/rephase expiry. */
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 1);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x07000000);
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400d800c), ==, 0x7326a9e1);
    qtest_writel(s, 0x400d8004, 7);
    qtest_writel(s, 0x400da000, 0x40000000);
    qtest_writel(s, 0x400d8000, 0); /* Disable and clear pause. */
    g_assert_cmphex(qtest_readl(s, 0x400d8000) & 0xc7000000, ==, 0);
    qtest_clock_step(s, 20000);
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 0);
    /* DMA and expiry share a deadline. Stopping tick4 first must not erase
     * the timeout which is already due under the old clock.
     */
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x400600d4, 0xacce00f8);
    qtest_writel(s, 0x40108034, 1);
    qtest_writel(s, 0x40108030, 1);
    qtest_writel(s, 0x400d8004, 1);
    qtest_writel(s, 0x20080000, 0);
    qtest_writel(s, 0x50000000, 0x20080000);
    qtest_writel(s, 0x50000004, 0x40108030);
    qtest_writel(s, 0x50000008, 1);
    qtest_writel(s, 0x5000000c, 0x007e0009);
    qtest_writel(s, 0x400da000, 0x40000000);
    qtest_clock_step(s, 84);
    g_assert_cmphex(qtest_readl(s, 0x40108030), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 1);
    qtest_quit(s);
}

static void test_watchdog_idempotent(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    qtest_writel(s, 0x40108034, 12);
    qtest_writel(s, 0x40108030, 1);
    qtest_writel(s, 0x400d8004, 3);
    qtest_writel(s, 0x400da000, 0x40000000);
    for (unsigned half = 1; half <= 6; half++) {
        qtest_clock_step(s, 500);
        qtest_writel(s, 0x400da000, 0); /* No-op is not a watchdog feed. */
        g_assert_cmphex(qtest_readl(s, 0x400d8000), ==,
                        0x47000000 | (3 - half / 2));
        g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, half == 6 ? 1 : 0);
    }
    qtest_quit(s);
}

static void test_watchdog_deadline_reload(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    qtest_writel(s, 0x40023000, 0x800004);
    qtest_writel(s, 0x40020004, 0x800000); /* Expiry resets TIMER0, not DMA. */
    qtest_writel(s, 0x400b0044, 4);
    qtest_writel(s, 0x400600d8, 0xacce00f8);
    qtest_writel(s, 0x40108034, 1);
    qtest_writel(s, 0x40108030, 1);
    qtest_writel(s, 0x400d8004, 1);
    qtest_writel(s, 0x20080000, 9);
    qtest_writel(s, 0x50000000, 0x20080000);
    qtest_writel(s, 0x50000004, 0x400d8004);
    qtest_writel(s, 0x50000008, 1);
    qtest_writel(s, 0x5000000c, 0x007e0009); /* DMA callback precedes expiry. */
    qtest_writel(s, 0x400da000, 0x40000000);
    qtest_clock_step(s, 84);
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x400b0044), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000009);
    qtest_writel(s, 0x400b0044, 2);
    qtest_clock_step(s, 749);
    g_assert_cmphex(qtest_readl(s, 0x400b0044), ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000001);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, 0x400b0044), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000000);
    qtest_quit(s);
}

static void test_watchdog_subsystems(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    static const uint32_t selections[] = { 4, 0x800000, 0x800004, 0 };

    for (unsigned i = 0; i < G_N_ELEMENTS(selections); i++) {
        uint32_t selected = selections[i];

        qtest_system_reset(s);
        qtest_writel(s, 0x40023000, 0x800004); /* Release DMA and TIMER0. */
        qtest_writel(s, 0x4010801c, 12);
        qtest_writel(s, 0x40108018, 1);
        qtest_writel(s, 0x400b0010, 7); /* Pending future alarm0. */
        qtest_writel(s, 0x400b0040, 5);
        qtest_writel(s, 0x400b0044, 4); /* Already pending IRQ2. */
        qtest_writel(s, 0x20080000, 0x5e913c47);
        qtest_writel(s, 0x20081000, 0x51a7c03d);
        qtest_writel(s, 0x400d8028, 0x7326a9e1);
        qtest_writel(s, 0x50000000, 0x20080000);
        qtest_writel(s, 0x50000004, 0x20081000);
        qtest_writel(s, 0x50000008, 3);
        qtest_writel(s, 0x5000000c, 0x00760059); /* Waiting for timer0 DREQ. */
        qtest_writel(s, 0x40020004, 0);
        qtest_writel(s, 0x40022004, selected | 0x100);
        qtest_writel(s, 0x40021004, 0x300);
        qtest_writel(s, 0x40023004, 0x200); /* SET/XOR/CLR independent of RESET. */
        g_assert_cmphex(qtest_readl(s, 0x40020004), ==, selected);
        qtest_writel(s, 0x400da000, 0x80000000);
        g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 2);
        g_assert_cmphex(qtest_readl(s, 0x40020000), ==, 0x1f7ffffb);
        g_assert_cmphex(qtest_readl(s, 0x40020008), ==, 0x800004);
        g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                        selected & 4 ? 0 : 0x04760059);
        g_assert_cmphex(qtest_readl(s, 0x50000008), ==, selected & 4 ? 0 : 3);
        g_assert_cmphex(qtest_readl(s, 0x400b0048), ==,
                        selected & 0x800000 ? 0 : 4);
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, 0x400b003c), ==,
                        selected & 0x800000 ? 0 : 1);
        g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400b0048), ==,
                        selected & 0x800000 ? 0 : 5);
        g_assert_cmphex(qtest_readl(s, 0x20081000), ==, 0x51a7c03d);
        g_assert_cmphex(qtest_readl(s, 0x20080000), ==, 0x5e913c47);
        g_assert_cmphex(qtest_readl(s, 0x400d8028), ==, 0x7326a9e1);
        g_assert_cmphex(qtest_readl(s, 0x40020004), ==, selected);
    }
    /* DMA itself triggers the watchdog which resets DMA: no stale completion. */
    qtest_system_reset(s);
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x40020004, 4);
    qtest_writel(s, 0x400600d8, 0xacce00f8); /* Grant SP DMA watchdog access. */
    qtest_writel(s, 0x20080000, 0x80000000);
    qtest_writel(s, 0x50000000, 0x20080000);
    qtest_writel(s, 0x50000004, 0x400da000);
    qtest_writel(s, 0x50000008, 1);
    qtest_writel(s, 0x5000000c, 0x007e0009);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40020000), ==, 0x1ffffffb);
    qtest_quit(s);
}

static void test_clocks_profile(gconstpointer profile)
{
    static const uint32_t changed[] = { 0x35, 0xa3, 0xb7, 0x82 };
    QTestState *s = qtest_initf("-machine rp2350,silicon-profile=%s",
                               (const char *)profile);
    uint64_t ref_period = clock_period(s, "/machine/clocks/ref");
    uint64_t sys_period = clock_period(s, "/machine/clocks/sys");
    unsigned i;

    /* SLEEP_EN reset readback is independent of the live WAKE_EN gates. */
    qtest_writel(s, 0x400600c0, 0xacce00ff);
    qtest_writel(s, 0x400130ac, 1u << 18); /* PIO0 */
    qtest_writel(s, 0x400130b0, 1u << 19); /* TIMER0 */
    g_assert_cmphex(qtest_readl(s, 0x400100ac), ==, 0xfffbffff);
    g_assert_cmphex(qtest_readl(s, 0x400100b0), ==, 0x7ff7ffff);
    for (unsigned alias = 0; alias < 4; alias++) {
        uint32_t addr = 0x400100b4 + alias * 0x1000;

        bootram_dma_word(s, 0, addr, false, 0xffffffff, true);
        bootram_dma_word(s, 0, addr + 4, false, 0x7fffffff, true);
        bootram_dma_word(s, 0, addr, true, 1u << 18, false);
        bootram_dma_word(s, 0, addr + 4, true, 1u << 19, false);
    }
    qtest_system_reset(s);

    /*
     * Tables576/579/582/585: disabled GPOUT CTRL reset profile only.
     * Checked transactions distinguish refusal from a coincidental zero.
     */
    qtest_writel(s, 0x40010084, 0x96);
    qtest_writel(s, 0x40010070, 0xb0000);
    for (unsigned gpout = 0; gpout < 4; gpout++) {
        uint32_t addr = 0x40010000 + gpout * 12;

        for (unsigned context = 0; context < 4; context++) {
            qtest_writel(s, 0x400600c0, 0xacce0080); /* DBG only. */
            bootram_dma_word(s, context, addr, false, 0, false);
            bootram_dma_word(s, context, addr, true, 0, false);
            qtest_writel(s, 0x400600c0, 0xacce00ff);
            bootram_dma_word(s, context, addr, false, 0, true);
            bootram_dma_word(s, context, addr, true, 0, true);
        }
        for (unsigned alias = 0; alias < 4; alias++) {
            uint32_t target = addr + alias * 0x1000;
            static const uint32_t transitions[] = {
                0x800, 0x400, 0x20, 0x40, 0x80, 0x100,
                0x1000, 0x10000, 0x20000, 0x100000,
            };

            bootram_dma_word(s, 0, target, false, 0, true);
            /* Reserved and RO ENABLED writes do not change CTRL. */
            bootram_dma_word(s, 0, target, true, ~0x00131de0u, true);
            for (unsigned t = 0; t < G_N_ELEMENTS(transitions); t++) {
                bootram_dma_word(s, 0, target, true, transitions[t],
                                 alias == 3);
                g_assert_cmphex(qtest_readl(s, addr), ==, 0);
            }
            bootram_dma_word(s, 0, target, true, 0, true);
            bootram_dma_word(s, 0, addr + 0x3000, true, UINT32_MAX, true);
            /* Adjacent DIV/SELECTED are not silently admitted by this slice. */
            bootram_dma_word(s, 0, target + 4, false, 0, false);
            bootram_dma_word(s, 0, target + 8, true, 0, false);
        }
        for (unsigned width = 0; width < 2; width++) {
            for (unsigned write = 0; write < 2; write++) {
                uint32_t ctrl = 0x007e0001 | width * 4;

                qtest_writel(s, 0x40022000, 4);
                qtest_writel(s, 0x40023000, 4);
                qtest_writel(s, 0x20080004, 0xa17c93e5);
                qtest_writel(s, 0x50000480, 3);
                qtest_writel(s, 0x50000000, write ? 0x20080004 : addr);
                qtest_writel(s, 0x50000004, write ? addr : 0x20080004);
                qtest_writel(s, 0x50000008, 1);
                qtest_writel(s, 0x5000000c, ctrl);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                                ctrl | (write ? 0xa0000000 : 0xc0000000));
                g_assert_cmphex(qtest_readl(s, 0x20080004), ==, 0xa17c93e5);
                g_assert_cmphex(qtest_readl(s, addr), ==, 0);
            }
        }
    }
    g_assert_cmpuint(clock_period(s, "/machine/clocks/ref"), ==, ref_period);
    g_assert_cmpuint(clock_period(s, "/machine/clocks/sys"), ==, sys_period);
    g_assert_cmphex(qtest_readl(s, 0x40010084), ==, 0x96);
    g_assert_cmphex(qtest_readl(s, 0x40010070), ==, 0xb0000);
    qtest_system_reset(s);
    for (unsigned gpout = 0; gpout < 4; gpout++) {
        g_assert_cmphex(qtest_readl(s, 0x40010000 + gpout * 12), ==, 0);
    }
    for (i = 0; i < 2; i++) {
        g_assert_cmphex(qtest_readl(s, 0x400600c0), ==, 0xb8);
        g_assert_cmphex(qtest_readl(s, 0x400100ac), ==, 0xffffffff);
        g_assert_cmphex(qtest_readl(s, 0x400100b0), ==, 0x7fffffff);
        qtest_writel(s, 0x400100ac, 0xffffffff);
        qtest_writel(s, 0x400100b0, 0xffffffff);
        g_assert_cmphex(qtest_readl(s, 0x400100b0), ==, 0x7fffffff);
        /* Debugger master3 through the checked peripheral port. */
        qtest_writel(s, 0x400600c0, 0xacce00bc);
        g_assert_cmphex(qtest_readl(s, 0x400600c0), ==, 0xbc);
        qtest_writel(s, 0x40060008, 0xacce0001);
        g_assert_cmphex(qtest_readl(s, 0x400600c0), ==, 0xb8);
        qtest_system_reset(s);
    }
    /* WAKE_EN0 is fixed all-enabled: unchanged writes cannot prove denial.
     * Use the supported RESUS TIMEOUT storage to discriminate leaked writes,
     * without pretending destination gates or resuscitation are implemented. */
    for (unsigned alias = 0; alias < 4; alias++) {
        uint32_t wake = 0x400100ac + alias * 4096;
        uint32_t resus = 0x40010084 + alias * 4096;

        for (unsigned phase = 0; phase < 3; phase++) {
            bool allowed = phase != 1;

            qtest_writel(s, 0x40010084, 0x96);
            qtest_writel(s, 0x40010070, 0xb0000); /* Inactive ADC divider. */
            qtest_writel(s, 0x400d800c, 0x5e913c47);
            qtest_writel(s, 0x400600c0,
                         allowed ? 0xacce00ff : 0xacce007f); /* Only DBG. */
            for (unsigned core = 0; core < 2; core++) {
                g_autofree char *command = g_strdup_printf("xp /1wx 0x%x", wake);
                QDict *response = qtest_qmp(s,
                    "{'execute':'human-monitor-command','arguments':"
                    "{'command-line':%s,'cpu-index':%u}}", command, core);

                g_assert_nonnull(strstr(qdict_get_str(response, "return"),
                    allowed ? ": 0xffffffff" : "Cannot access memory"));
                qobject_unref(response);
            }
            qtest_writel(s, resus, 0x35);
            /* Independent endpoint and ordinary RAM remain debugger-writable. */
            qtest_writel(s, 0x400d800c, 0xca815d36);
            qtest_writel(s, 0x20081020, 0x4729b6e1);
            g_assert_cmphex(qtest_readl(s, 0x400d800c), ==, 0xca815d36);
            g_assert_cmphex(qtest_readl(s, 0x20081020), ==, 0x4729b6e1);
            qtest_writel(s, 0x400600c0, 0xacce00ff);
            g_assert_cmphex(qtest_readl(s, 0x40010084), ==,
                            allowed ? changed[alias] : 0x96);
            g_assert_cmphex(qtest_readl(s, 0x40010070), ==, 0xb0000);
            g_assert_cmphex(qtest_readl(s, wake), ==, 0xffffffff);
            g_assert_cmphex(qtest_readl(s, 0x400100b0), ==, 0x7fffffff);
        }
        /* DMA is requester2, not debugger3 or CPU0/1. Actual channels in all
         * four contexts still read WAKE/write RESUS while DBG alone is denied.
         * Existing endpoint CPU and DMA matrices own the other policy bytes. */
        for (unsigned context = 0; context < 4; context++) {
            unsigned n = context * 5;
            uint32_t ch = 0x50000000 + n * 64;
            uint32_t ctrl = 0x007e0009 | n << 13;

            qtest_writel(s, 0x40010084, 0x96);
            qtest_writel(s, 0x20081000, 0x35);
            qtest_writel(s, 0x20081004, 0x9d432e61);
            qtest_writel(s, 0x20081010, 0x51a7c03d);
            qtest_writel(s, 0x20081014, 0x69c2b51e);
            qtest_writel(s, 0x400600c0, 0xacce007f);
            for (unsigned write = 0; write < 2; write++) {
                qtest_writel(s, 0x40022000, 4);
                qtest_writel(s, 0x40023000, 4);
                qtest_writel(s, 0x50000480 + n * 4, 3 - context);
                qtest_writel(s, ch, write ? 0x20081000 : wake);
                qtest_writel(s, ch + 4, write ? resus : 0x20081010);
                qtest_writel(s, ch + 8, 1);
                qtest_writel(s, ch + 12, ctrl);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, ch + 12), ==, ctrl);
                g_assert_cmphex(qtest_readl(s, ch + 8), ==, 0);
                g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1u << n);
                g_assert_cmphex(qtest_readl(s, 0x20081010), ==, 0xffffffff);
            }
            qtest_writel(s, 0x400600c0, 0xacce00ff);
            g_assert_cmphex(qtest_readl(s, 0x40010084), ==, changed[alias]);
            g_assert_cmphex(qtest_readl(s, 0x40010070), ==, 0xb0000);
            g_assert_cmphex(qtest_readl(s, 0x400d800c), ==, 0xca815d36);
            g_assert_cmphex(qtest_readl(s, 0x20081000), ==, 0x35);
            g_assert_cmphex(qtest_readl(s, 0x20081004), ==, 0x9d432e61);
            g_assert_cmphex(qtest_readl(s, 0x20081014), ==, 0x69c2b51e);
        }
    }
    qtest_quit(s);
}

static void test_sdk_clock_tree(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    /* Reset-domain release does not make an absent peripheral functional. */
    g_assert_cmphex(qtest_readl(s, 0x40010084), ==, 0xff);
    qtest_writel(s, 0x40011084, 0);
    qtest_writel(s, 0x40012084, 0);
    qtest_writel(s, 0x40013084, 0);
    g_assert_cmphex(qtest_readl(s, 0x40010084), ==, 0xff);
    qtest_writel(s, 0x40010084, 0);
    g_assert_cmphex(qtest_readl(s, 0x40010084), ==, 0);
    qtest_writel(s, 0x40012084, 0x53);
    qtest_writel(s, 0x40011084, 0x0a);
    qtest_writel(s, 0x40013084, 0x18);
    g_assert_cmphex(qtest_readl(s, 0x40010084), ==, 0x41);
    qtest_writel(s, 0x40010084, 0x17c); /* Enabled profile rejects atomically. */
    g_assert_cmphex(qtest_readl(s, 0x40010084), ==, 0x41);
    qtest_writel(s, 0x40023000, 0x1fffffff);
    g_assert_cmphex(qtest_readl(s, 0x40020000), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40020008), ==, 0x03f3fff6);
    g_assert_cmphex(qtest_readl(s, 0x400600c4), ==, 0xb8);
    g_assert_cmphex(qtest_readl(s, 0x400600cc), ==, 0xb8);
    g_assert_cmphex(qtest_readl(s, 0x400600d0), ==, 0xb8);
    /* 600 + 768 crystal cycles = 114 us: the A2 measurement offset
     * (STABLE 49-57 us after DELAY*256, warm crystal) plus the counter. */
    qtest_writel(s, 0x4004800c, 3);
    qtest_writel(s, 0x40048000, 0xfabaa0);
    g_assert_cmphex(qtest_readl(s, 0x40048004), ==, 0x1000);
    qtest_clock_step(s, 113990);
    g_assert_cmpuint(clock_period(s, "/machine/xosc/out"), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40048004), ==, 0x1000);
    qtest_clock_step(s, 20);
    g_assert_cmphex(qtest_readl(s, 0x40048004), ==, 0x80001000);
    qtest_writel(s, 0x40048000, 0x123456); /* Invalid fields preserve state. */
    g_assert_cmphex(qtest_readl(s, 0x40048000), ==, 0xfabaa0);
    g_assert_cmphex(qtest_readl(s, 0x40048004), ==, 0x81001000);
    qtest_writel(s, 0x40048004, 0x1000000);
    g_assert_cmphex(qtest_readl(s, 0x40048004), ==, 0x80001000);

    for (unsigned n = 0; n < 2; n++) {
        unsigned base = 0x40050000 + n * 0x8000;

        g_assert_cmphex(qtest_readl(s, base), ==, 1);
        qtest_writel(s, base + 8, n ? 120 : 125); /* 1440/1500 MHz VCO. */
        qtest_writel(s, base + 0x3004, 0x21);
        g_assert_cmphex(qtest_readl(s, base), ==, 1);
        qtest_clock_step(s, 49990); /* 600 periods of 12 MHz = 50 us. */
        g_assert_cmphex(qtest_readl(s, base), ==, 1);
        qtest_clock_step(s, 20);
        g_assert_cmphex(qtest_readl(s, base), ==, 0x80000001);
        qtest_writel(s, base + 12, n ? 0x56000 : 0x52000);
        g_assert_cmpuint(clock_period(s, n ? "/machine/pll-usb/out" :
                                                "/machine/pll-sys/out"), ==, 0);
        qtest_writel(s, base + 0x3004, 8);
    }
    /* Independent 12/150/48 MHz period literals, QEMU Q32 ns, rounded down. */
    g_assert_cmpuint(clock_period(s, "/machine/pll-sys/out"), ==, 28633115306ULL);
    g_assert_cmpuint(clock_period(s, "/machine/pll-usb/out"), ==, 89478485333ULL);
    qtest_writel(s, 0x4001303c, 1); /* SYS -> REF while changing AUXSRC. */
    g_assert_cmphex(qtest_readl(s, 0x40010044), ==, 1);
    qtest_writel(s, 0x40010030, 2); /* REF -> XOSC. */
    g_assert_cmphex(qtest_readl(s, 0x40010038), ==, 4);
    qtest_writel(s, 0x4001003c, 1); /* SYS -> PLL_SYS. */
    g_assert_cmphex(qtest_readl(s, 0x40010044), ==, 2);
    for (unsigned n = 0; n < 2; n++) {
        g_autofree char *path = g_strdup_printf("/machine/core%u/cpuclk", n);

        g_assert_cmpuint(clock_period(s, path), ==, 28633115306ULL);
    }
    /* SYS 16.16 division publishes average periods, not physical edge jitter. */
    qtest_writel(s, 0x40010048, 0x800); /* PERI follows SYS live. */
    const struct {
        uint32_t divider;
        uint64_t period;
    } fractional[] = {
        { 0x18000, 42949672959ULL },
        { 0x24000, 64424509438ULL },
        { 0x10001, 28633552212ULL },
        { 0x08000, 1876514161251669ULL }, /* INT zero means 65536. */
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(fractional); i++) {
        qtest_writel(s, 0x40010040, fractional[i].divider);
        g_assert_cmphex(qtest_readl(s, 0x40010040), ==, fractional[i].divider);
        g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==,
                         fractional[i].period);
        g_assert_cmpuint(clock_period(s, "/machine/core1/cpuclk"), ==,
                         fractional[i].period);
        g_assert_cmpuint(clock_period(s, "/machine/clocks/peri"), ==,
                         fractional[i].period);
    }
    qtest_writel(s, 0x40010040, 0x10000);
    qtest_writel(s, 0x40012040, 0x8000); /* SET: 1.5. */
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, 42949672959ULL);
    qtest_writel(s, 0x40011040, 0xc000); /* XOR: 1.25. */
    g_assert_cmphex(qtest_readl(s, 0x40010040), ==, 0x14000);
    g_assert_cmpuint(clock_period(s, "/machine/core1/cpuclk"), ==, 35791394132ULL);
    qtest_writel(s, 0x40013040, 0x4000); /* CLR: 1.0. */
    g_assert_cmphex(qtest_readl(s, 0x40010040), ==, 0x10000);
    g_assert_cmpuint(clock_period(s, "/machine/clocks/peri"), ==, 28633115306ULL);
    qtest_writel(s, 0x40010040, 0x10000000); /* DIV bit28 is not CTRL.ENABLED. */
    g_assert_cmphex(qtest_readl(s, 0x40010040), ==, 0x10000000);
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), >, 100000000000000ULL);
    qtest_writel(s, 0x40010040, 0x10000);
    for (unsigned n = 0; n < 4; n++) {
        const char *names[] = { "peri", "hstx", "usb", "adc" };
        g_autofree char *path = g_strdup_printf("/machine/clocks/%s", names[n]);

        qtest_writel(s, 0x40010048 + n * 12, 0x800);
        g_assert_cmpuint(clock_period(s, path), ==,
                         n < 2 ? 28633115306ULL : 89478485333ULL);
    }
    g_assert_cmphex(qtest_readl(s, 0x40020008), ==, 0x1fffffff);
    qtest_writel(s, 0x40013060, 0x800); /* Stop USB source before reset release. */
    g_assert_cmphex(qtest_readl(s, 0x40020008), ==, 0x0fffffff);
    qtest_writel(s, 0x40012060, 0x800);
    qtest_writel(s, 0x40012060, 0x400); /* KILL also stops the output. */
    g_assert_cmpuint(clock_period(s, "/machine/clocks/usb"), ==, 0);
    qtest_writel(s, 0x40013060, 0x400);
    g_assert_cmphex(qtest_readl(s, 0x40020008), ==, 0x1fffffff);

    /* Pending relock is cancelled by reset; no stale lock/output publication. */
    qtest_writel(s, 0x40050008, 100);
    qtest_writel(s, 0x40022000, 0x4000);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x40050000), ==, 1);
    g_assert_cmpuint(clock_period(s, "/machine/pll-sys/out"), ==, 0);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x40048004), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40010084), ==, 0xff);
    g_assert_cmphex(qtest_readl(s, 0x40020008), ==, 0);
    qtest_quit(s);
}

static void test_pll_fbdiv_held(gconstpointer option)
{
    g_autofree char *args = g_strdup_printf(
        "-machine rp2350,silicon-profile=a2,quick-mode=%s",
        (const char *)option);
    QTestState *s = qtest_init(args);

    for (unsigned usb = 0; usb < 2; usb++) {
        uint32_t base = usb ? 0x40058000 : 0x40050000;
        uint32_t policy = usb ? 0x400600d0 : 0x400600cc;
        uint32_t held = 0x0d4ab109 | (usb ? 0 : 0x4000);

        /* FBDIV=0x64 held writes are dropped without a fault: both
         * measured on A2 (docs/specs/rp2350-measurements.rst). DMA explicitly
         * granted here tests endpoint behavior, not the measured Secure
         * privileged core0 identity/admission context.
         */
        qtest_writel(s, 0x40020000, 0);
        qtest_writel(s, policy, 0xacce00fc);
        bootram_dma_word(s, 0, base + 8, true, 0x64, true);
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0x64);
        qtest_writel(s, 0x40020000, held);
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0);
        bootram_dma_word(s, 0, base + 8, true, 0x64, true);
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0);
        qtest_writel(s, 0x40023000, usb ? 0x8000 : 0x4000);
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0);
        /* Released writes must still work; this is not unconditional RAZ/WI. */
        bootram_dma_word(s, 0, base + 8, true, 0x64, true);
        g_assert_cmphex(qtest_readl(s, base + 8), ==, 0x64);
    }
    qtest_quit(s);
}

static void test_pll_usb_held(void)
{
    QTestState *s = qtest_init("-machine rp2350,silicon-profile=a2");
    const uint32_t reset_values[] = { 1, 0x2d, 0, 0x77000 };

    qtest_writel(s, 0x40020000, 0x0d4ab109);
    qtest_writel(s, 0x40023000, 1u << 28); /* Release USBCTRL only. */
    g_assert_cmphex(qtest_readl(s, 0x40020000) & 0x8000, ==, 0x8000);
    g_assert_cmphex(qtest_readl(s, 0x40020008) & 0x8000, ==, 0);
    /* Actual DMA reports endpoint bus errors, unlike debugger writes. This
     * explicitly grants DMA admission, not the silicon record's CPU identity.
     * A2 core0 SP silicon observed PWR read/ORR0x29/write/read all return0x2d.
     */
    qtest_writel(s, 0x400600d0, 0xacce00fc);
    bootram_dma_word(s, 0, 0x40058004, false, 0x2d, true);
    bootram_dma_word(s, 0, 0x40058004, true, 0x2d, true);
    bootram_dma_word(s, 0, 0x40058004, false, 0x2d, true);
    /* Reset-held admission must not bypass the upstream permission gate. */
    qtest_writel(s, 0x400600d0, 0xacce00f4); /* Clear SP, not manager CORE0. */
    bootram_dma_word(s, 0, 0x40058004, true, 0, false);
    bootram_dma_word(s, 0, 0x40058004, false, 0x2d, false);
    qtest_writel(s, 0x400600d0, 0xacce00fc);
    /* Other register/value/alias combinations remain unmeasured model
     * policy. The measured FBDIV_INT=0x64 write is covered above.
     */
    for (unsigned alias = 0; alias < 4; alias++) {
        for (unsigned reg = 0; reg < G_N_ELEMENTS(reset_values); reg++) {
            bootram_dma_word(s, 0, 0x40058000 + alias * 0x1000 + reg * 4,
                             true, ~reset_values[reg], true);
            g_assert_cmphex(qtest_readl(s, 0x40058000 + reg * 4), ==,
                            reset_values[reg]);
        }
    }
    g_assert_cmpuint(clock_period(s, "/machine/pll-usb/out"), ==, 0);
    qtest_writel(s, 0x40023000, 0x8000);
    g_assert_cmphex(qtest_readl(s, 0x40020008) & 0x8000, ==, 0x8000);
    for (unsigned reg = 0; reg < G_N_ELEMENTS(reset_values); reg++) {
        g_assert_cmphex(qtest_readl(s, 0x40058000 + reg * 4), ==,
                        reset_values[reg]);
    }
    bootram_dma_word(s, 0, 0x40058008, true, 73, true);
    g_assert_cmphex(qtest_readl(s, 0x40058008), ==, 73);
    /* Held PLL_SYS also drops writes with no bus error (measured). */
    qtest_writel(s, 0x40022000, 0x4000);
    qtest_writel(s, 0x400600cc, 0xacce00fc);
    bootram_dma_word(s, 0, 0x40050008, true, 0x64, true);
    g_assert_cmphex(qtest_readl(s, 0x40050008), ==, 0);
    bootram_dma_word(s, 0, 0x40050004, true, 0, true);
    g_assert_cmphex(qtest_readl(s, 0x40050004), ==, 0x2d);
    qtest_quit(s);
}

static void test_pll_lifecycle(void)
{
    QTestState *s = qtest_init("-machine rp2350,silicon-profile=a2");

    qtest_writel(s, 0x40023000, 0xc000);
    qtest_writel(s, 0x4004800c, 1);
    qtest_writel(s, 0x40048000, 0xfabaa0);
    qtest_clock_step(s, 72000); /* (600 + 256) crystal cycles = 71.3 us. */
    for (unsigned n = 0; n < 2; n++) {
        uint32_t base = 0x40050000 + n * 0x8000;
        g_autofree char *path = g_strdup_printf("/machine/pll-%s/out",
                                              n ? "usb" : "sys");

        for (unsigned cause = 0; cause < 6; cause++) {
            g_test_message("PLL%u cancellation cause%u", n, cause);
            /* Start an unfinished acquisition; the old deadline lies25us
             * after the mutation. The 50 us REFDIV1 lock was
             * measured on A2; cancellation and REFDIV2 scaling remain
             * model conventions, not physical acquisition behavior.
             */
            qtest_writel(s, base + 4, 0x2d);
            qtest_writel(s, base, 1);
            qtest_writel(s, base + 8, 125);
            qtest_writel(s, base + 12, 0x52000);
            qtest_writel(s, base + 4, 0);
            qtest_clock_step(s, 25000);
            g_assert_cmphex(qtest_readl(s, base) & 0xc0000000, ==, 0);
            switch (cause) {
            case 0: qtest_writel(s, base + 4, 1); break; /* PD */
            case 1: qtest_writel(s, base + 4, 0x20); break; /* VCOPD */
            case 2: qtest_writel(s, 0x40048000, 0xd1eaa0); break;
            case 3: qtest_writel(s, base, 2); break; /* REFDIV */
            case 4: qtest_writel(s, base + 8, 100); break;
            case 5: qtest_writel(s, 0x40022000, 1u << (14 + n)); break;
            }
            qtest_clock_step(s, 25001);
            g_assert_cmphex(qtest_readl(s, base) & 0x80000000, ==, 0);
            g_assert_cmpuint(clock_period(s, path), ==, 0);
            /* FBDIV relock takes 50 us; REFDIV2 takes 100 us (REFDIV scaling
             * is a model convention). */
            qtest_clock_step(s, 50000);
            g_assert_cmphex(qtest_readl(s, base) & 0x80000000, ==,
                            cause == 4 ? 0x80000000 : 0);
            qtest_clock_step(s, 25000);
            g_assert_cmphex(qtest_readl(s, base) & 0x80000000, ==,
                            cause == 3 || cause == 4 ? 0x80000000 : 0);
            if (cause == 2) {
                qtest_writel(s, 0x40048000, 0xfabaa0);
                qtest_clock_step(s, 72000);
            } else if (cause == 5) {
                qtest_writel(s, 0x40023000, 1u << (14 + n));
            }
            qtest_writel(s, base + 4, 0x2d);
            qtest_writel(s, base, 0x40000001); /* Clear sticky loss. */
            qtest_writel(s, base + 8, 125);
            qtest_writel(s, base + 12, 0x52000);
            qtest_writel(s, base + 4, 0);
            qtest_clock_step(s, 49990);
            g_assert_cmphex(qtest_readl(s, base), ==, 1);
            qtest_clock_step(s, 20);
            g_assert_cmphex(qtest_readl(s, base), ==, 0x80000001);
            g_assert_cmpuint(clock_period(s, path), ==, 28633115306ULL);
            qtest_writel(s, base + 4, 8); /* POSTDIVPD retains lock. */
            g_assert_cmphex(qtest_readl(s, base), ==, 0x80000001);
            g_assert_cmpuint(clock_period(s, path), ==, 0);
            qtest_writel(s, base + 0x2000, 0x100); /* BYPASS uses reference. */
            g_assert_cmpuint(clock_period(s, path), ==, 357913941333ULL);
            qtest_writel(s, base + 4, 0x2d);
            g_assert_cmphex(qtest_readl(s, base), ==, 0x40000101);
            qtest_writel(s, base, 0x40000001);
            g_assert_cmphex(qtest_readl(s, base), ==, 1);
        }
    }
    qtest_quit(s);
}

static void test_rosc_init(gconstpointer profile)
{
    QTestState *s = qtest_initf("-machine rp2350,"
                               "silicon-profile=%s", (const char *)profile);
    uint64_t raw = clock_period(s, "/machine/fixture-rosc-source");

    g_assert_cmphex(qtest_readl(s, 0x400e8004), ==, 0x88);
    g_assert_cmphex(qtest_readl(s, 0x400e8008), ==, 0);
    qtest_writel(s, 0x400600c8, 0xacce00fc); /* Admit SP DMA separately. */
    bootram_dma_word(s, 0, 0x400e8004, true, 0x96960000, true);
    bootram_dma_word(s, 0, 0x400e8008, true, 0x96960000, true);
    g_assert_cmphex(qtest_readl(s, 0x400e8004), ==, 0x96960000);
    g_assert_cmphex(qtest_readl(s, 0x400e8008), ==, 0x96960000);
    /* FREQA has RANDOM bits; the same FREQB positions are reserved. */
    bootram_dma_word(s, 0, 0x400e8004, true, 0x96968888, true);
    bootram_dma_word(s, 0, 0x400e8008, true, 0x96968888, true);
    g_assert_cmphex(qtest_readl(s, 0x400e8004), ==, 0x96960088);
    g_assert_cmphex(qtest_readl(s, 0x400e8008), ==, 0x96960000);
    bootram_dma_word(s, 0, 0x400e8004, true, 0x96960000, true);
    qtest_writel(s, 0x400e8014, 0xaa10);
    bootram_dma_word(s, 0, 0x400e8000, true, 0x00fabfa5, true);
    g_assert_cmphex(qtest_readl(s, 0x400e8000), ==, 0x00fabfa5);
    /* Range/drive latches do not calibrate the explicit nominal source. */
    g_assert_cmpuint(clock_period(s, "/machine/rosc/out"), ==, raw * 16);
    bootram_dma_word(s, 0, 0x400e8000, true, 0xfffabfa4, true);
    g_assert_cmphex(qtest_readl(s, 0x400e8000), ==, 0x00fabfa4);
    g_assert_cmpuint(clock_period(s, "/machine/rosc/out"), ==, raw * 16);

    static const struct { uint32_t offset, value; } unsupported[] = {
        { 4, 0x96960001 }, { 8, 0x96961000 }, /* Nonzero drive. */
        { 4, 0x96970000 }, { 8, 0x00000000 }, /* Password effects unmodeled. */
        { 0, 0x00d1efa4 }, { 0, 0x00fabfa7 }, /* Disable / HIGH. */
        { 0, 0x00fabfa6 }, { 0, 0x00fabaa0 }, /* TOOHIGH / reset encoding. */
        { 0x1004, 0x96960000 }, { 0x2004, 0x96960000 },
        { 0x3004, 0x96960000 },
    };

    for (unsigned i = 0; i < G_N_ELEMENTS(unsupported); i++) {
        bootram_dma_word(s, 0, 0x400e8000 + unsupported[i].offset,
                         true, unsupported[i].value, false);
        g_assert_cmphex(qtest_readl(s, 0x400e8000), ==, 0x00fabfa4);
        g_assert_cmphex(qtest_readl(s, 0x400e8004), ==, 0x96960000);
        g_assert_cmphex(qtest_readl(s, 0x400e8008), ==, 0x96960000);
        g_assert_cmpuint(clock_period(s, "/machine/rosc/out"), ==, raw * 16);
    }
    bootram_dma_word(s, 2, 0x400e8000, true, 0x00fabfa5, false);
    g_assert_cmphex(qtest_readl(s, 0x400e8000), ==, 0x00fabfa4);
    qtest_writew(s, 0x400e8004, 0x88);
    g_assert_cmphex(qtest_readl(s, 0x400e8004), ==, 0x96960000);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x400e8000), ==, 0x00fabaa0);
    g_assert_cmphex(qtest_readl(s, 0x400e8004), ==, 0x88);
    g_assert_cmphex(qtest_readl(s, 0x400e8008), ==, 0);
    g_assert_cmpuint(clock_period(s, "/machine/rosc/out"), ==, raw * 32);
    qtest_quit(s);
}

static void test_clock_dividers(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    uint64_t initial = clock_period(s, "/machine/core0/cpuclk");
    uint64_t raw = clock_period(s, "/machine/fixture-rosc-source");

    g_assert_cmpuint(initial, >, 0);
    g_assert_cmpuint(initial, ==, raw * 32);
    g_assert_cmphex(qtest_readl(s, 0x400e8000), ==, 0x00fabaa0);
    g_assert_cmphex(qtest_readl(s, 0x400e800c), ==, 0x3f04b16d);
    qtest_writel(s, 0x400e800c, 0x12345678);
    g_assert_cmphex(qtest_readl(s, 0x400e800c), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, 0x40010034), ==, 0x10000);
    g_assert_cmpuint(clock_period(s, "/machine/core1/cpuclk"), ==, initial);
    qtest_writel(s, 0x40010034, 0xff03abcd);
    g_assert_cmphex(qtest_readl(s, 0x40010034), ==, 0x30000);
    g_assert_cmpuint(clock_period(s, "/machine/clocks/ref"), ==, initial * 3);
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, initial);
    qtest_writel(s, 0x400e8014, 0x1234aa07);
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, raw * 7);
    g_assert_cmpuint(clock_period(s, "/machine/core1/cpuclk"), ==, raw * 7);
    g_assert_cmpuint(clock_period(s, "/machine/clocks/ref"), ==, raw * 21);
    qtest_writel(s, 0x400e8014, 0xaa00); /* Zero divisor encodes /256. */
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, raw * 256);
    qtest_writel(s, 0x400e8014, 0xaa02);
    qtest_writel(s, 0x400e8014, 0xab02); /* Wrong password also selects /256. */
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, raw * 256);
    qtest_writel(s, 0x40010034, 0); /* Independent reference divisor /256. */
    g_assert_cmpuint(clock_period(s, "/machine/clocks/ref"), ==,
                     raw * 256 * 256);
    /* Integer product fits; FRAC alone crosses the Q32-ns upper boundary. */
    qtest_writel(s, 0x4001003c, 0); /* SYS -> REF. */
    qtest_writel(s, 0x40010048, 0x800); /* PERI -> SYS. */
    qtest_writel(s, 0x40010040, 0x624d0000);
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==,
                     18446140074222551040ULL);
    qtest_writel(s, 0x40012040, 0xffff);
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, UINT64_MAX);
    g_assert_cmpuint(clock_period(s, "/machine/core1/cpuclk"), ==, UINT64_MAX);
    g_assert_cmpuint(clock_period(s, "/machine/clocks/peri"), ==, UINT64_MAX);
    qtest_writel(s, 0x40010040, 0x624e0000); /* Integer product also overflows. */
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, UINT64_MAX);
    qtest_writel(s, 0x400e8014, 0xaa80); /* Live source change leaves saturation. */
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==,
                     9223436540987179008ULL);
    qtest_writel(s, 0x400e8014, 0xaa00); /* And re-enters it without a DIV write. */
    g_assert_cmpuint(clock_period(s, "/machine/core1/cpuclk"), ==, UINT64_MAX);
    qtest_writel(s, 0x40010040, 0x10000);
    qtest_writel(s, 0x4001003c, 0x41); /* Restore direct ROSC AUX path. */
    qtest_writel(s, 0x400e8014, 0x0fabaa02); /* Actual ROM encoding. */
    qtest_writel(s, 0x40010034, 0x54040000);
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, raw * 2);
    g_assert_cmpuint(clock_period(s, "/machine/clocks/ref"), ==, raw * 8);
    qtest_writel(s, 0x400600c8, 0xacce00bc);
    qtest_writel(s, 0x40060008, 0xacce0001);
    g_assert_cmphex(qtest_readl(s, 0x400600c8), ==, 0xb8);
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, raw * 2);
    qtest_system_reset(s);
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, initial);
    g_assert_cmpuint(clock_period(s, "/machine/clocks/ref"), ==, initial);
    g_assert_cmpuint(clock_period(s, "/machine/core1/refclk"), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40010034), ==, 0x10000);
    qtest_quit(s);
}

static void test_ticks_ref_gate(gconstpointer profile)
{
    /* §8.5.1: REF drives the generators, not their SYS register interface.
     * Retain the existing period/whole-tick model, not a physical edge phase. */
    const unsigned cycles[] = { 12, 17, 12, 31, 24, 37 };

    for (unsigned alias = 0; alias < 3; alias++) {
        QTestState *s = qtest_initf("-machine rp2350,silicon-profile=%s",
                                   (const char *)profile);
        uint64_t ref = clock_period(s, "/machine/clocks/ref");
        uint64_t sys = clock_period(s, "/machine/clocks/sys");

        qtest_writel(s, 0x40023000, 0x800004); /* TIMER0 and DMA. */
        for (unsigned i = 0; i < G_N_ELEMENTS(cycles); i++) {
            qtest_writel(s, 0x40108004 + 12 * i, cycles[i]);
            qtest_writel(s, 0x40108000 + 12 * i, i != 3);
        }
        qtest_writel(s, 0x400b0004, 100);
        qtest_writel(s, 0x400b0000, 0);
        qtest_writel(s, 0x400b0010, 111);
        qtest_writel(s, 0x400b0040, 1);
        qtest_writel(s, 0x400d800c, 0x51a7c03d);
        qtest_writel(s, 0x400d8004, 100);
        qtest_writel(s, 0x400d8000, 0x47000000);
        qtest_clock_step(s, 3000);
        g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 103);

        /* Ordinary/XOR/CLR closure; SYS_TICKS is deliberately unsupported.
         * Mixed writes must reject before closing either destination. */
        qtest_writel(s, 0x400130b0, 0x60000);
        g_assert_cmphex(qtest_readl(s, 0x400100b0), ==, 0x7fffffff);
        qtest_writel(s, 0x400100b0 + (alias == 0 ? 0 : alias == 1 ? 0x1000 : 0x3000),
                     alias == 0 ? 0x7ffdffff : 0x20000);

        /* A real SYS-driven DMA transfer completes while the REF destination
         * is closed. Do not access the selected TICKS MMIO during closure. */
        qtest_writel(s, 0x20080100, 0x9d432e61);
        qtest_writel(s, 0x20080104, 0x51a7c03d);
        qtest_writel(s, 0x50000000, 0x20080100);
        qtest_writel(s, 0x50000004, 0x20080104);
        qtest_writel(s, 0x50000008, 1);
        qtest_writel(s, 0x5000000c, 0x007e0059);
        qtest_clock_step(s, 20000);
        g_assert_cmphex(qtest_readl(s, 0x20080104), ==, 0x9d432e61);
        g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 0);
        g_assert_cmpuint(clock_period(s, "/machine/clocks/ref"), ==, ref);
        g_assert_cmpuint(clock_period(s, "/machine/clocks/sys"), ==, sys);
        g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, sys);
        g_assert_cmpuint(clock_period(s, "/machine/core1/cpuclk"), ==, sys);

        /* Ordinary/XOR/SET reopen without reset or re-enabling each output. */
        qtest_writel(s, 0x400100b0 + (alias == 0 ? 0 : alias == 1 ? 0x1000 : 0x2000),
                     alias == 0 ? 0x7fffffff : 0x20000);
        g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 103);
        g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 1);
        g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x47000063);
        g_assert_cmphex(qtest_readl(s, 0x400d8008), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400d800c), ==, 0x51a7c03d);
        for (unsigned i = 0; i < G_N_ELEMENTS(cycles); i++) {
            g_autofree char *path = g_strdup_printf("/machine/ticks/tick%u", i);

            g_assert_cmphex(qtest_readl(s, 0x40108004 + 12 * i), ==, cycles[i]);
            g_assert_cmphex(qtest_readl(s, 0x40108000 + 12 * i), ==, i == 3 ? 0 : 3);
            g_assert_cmpuint(clock_period(s, path), ==, i == 3 ? 0 : ref * cycles[i]);
        }
        qtest_clock_step(s, 7999);
        g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
        qtest_clock_step(s, 1);
        g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 111);
        g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 1);
        g_assert_cmphex(qtest_readl(s, 0x400d8000), ==, 0x4700005f);

        /* Fixture reset cancels pending downstream work and clears generator
         * configuration; opening the gate must not resurrect it. */
        qtest_writel(s, 0x400b003c, 1);
        qtest_writel(s, 0x400b0010, 120);
        qtest_writel(s, 0x400130b0, 0x20000);
        qtest_system_reset(s);
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, 0x400100b0), ==, 0x7fffffff);
        g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
        for (unsigned i = 0; i < G_N_ELEMENTS(cycles); i++) {
            g_autofree char *path = g_strdup_printf("/machine/ticks/tick%u", i);

            g_assert_cmphex(qtest_readl(s, 0x40108000 + 12 * i), ==, 0);
            g_assert_cmphex(qtest_readl(s, 0x40108004 + 12 * i), ==, 0);
            g_assert_cmpuint(clock_period(s, path), ==, 0);
        }
        qtest_quit(s);
    }
}

static void test_tick_timebases(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    uint64_t ref = clock_period(s, "/machine/clocks/ref");
    unsigned i;

    g_assert_cmphex(qtest_readl(s, 0x400600d4), ==, 0xb8);
    for (i = 0; i < 6; i++) {
        uint32_t base = 0x40108000 + i * 12;
        g_autofree char *path = g_strdup_printf("/machine/ticks/tick%u", i);

        g_assert_cmphex(qtest_readl(s, base), ==, 0);
        g_assert_cmphex(qtest_readl(s, base + 4), ==, 0);
        g_assert_cmpuint(clock_period(s, path), ==, 0);
        qtest_writel(s, base + 4, 0xfffffe00 | (12 + i * 5));
        g_assert_cmphex(qtest_readl(s, base + 4), ==, 12 + i * 5);
        qtest_writel(s, base, 0xfffffff3); /* RO/reserved bits ignored. */
        g_assert_cmphex(qtest_readl(s, base), ==, 3);
        g_assert_cmpuint(clock_period(s, path), ==, ref * (12 + i * 5));
    }
    g_assert_cmpuint(clock_period(s, "/machine/core0/refclk"), ==, ref * 12);
    g_assert_cmpuint(clock_period(s, "/machine/core1/refclk"), ==, ref * 17);
    qtest_writel(s, 0x40010034, 0x30000);
    g_assert_cmpuint(clock_period(s, "/machine/core0/refclk"), ==, ref * 36);
    g_assert_cmpuint(clock_period(s, "/machine/ticks/tick2"), ==, ref * 66);
    qtest_writel(s, 0x40108000, 0);
    g_assert_cmpuint(clock_period(s, "/machine/core0/refclk"), ==, 0);
    g_assert_cmpuint(clock_period(s, "/machine/core1/refclk"), ==, ref * 51);
    qtest_writel(s, 0x40108004, 511);
    qtest_writel(s, 0x40108000, 1);
    g_assert_cmpuint(clock_period(s, "/machine/core0/refclk"), ==, ref * 1533);
    qtest_writel(s, 0x400600d4, 0xacce00bc);
    qtest_writel(s, 0x40060008, 0xacce0001);
    g_assert_cmphex(qtest_readl(s, 0x400600d4), ==, 0xb8);
    g_assert_cmphex(qtest_readl(s, 0x40108004), ==, 511);
    qtest_system_reset(s);
    for (i = 0; i < 6; i++) {
        g_assert_cmphex(qtest_readl(s, 0x40108000 + i * 12), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x40108004 + i * 12), ==, 0);
    }
    g_assert_cmpuint(clock_period(s, "/machine/core0/refclk"), ==, 0);
    g_assert_cmpuint(clock_period(s, "/machine/core1/refclk"), ==, 0);
    qtest_quit(s);
}

static void test_dma_atomic_storage(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x50000480, 0); /* IRQ filtering control: channel0 NSU. */
    qtest_writel(s, 0x500014bc, 1); /* SP XOR: channel15 SU. */
    qtest_writel(s, 0x500024bc, 4); /* Manual LOCK. */
    qtest_writel(s, 0x500034bc, 7); /* Locked storage cannot be changed. */
    g_assert_cmphex(qtest_readl(s, 0x500004bc), ==, 6);
    for (unsigned n = 0; n < 16; n++) {
        uint32_t ch = 0x50000000 + n * 64;
        uint32_t source = 0x20010000 + n * 256;
        static const unsigned address_regs[2][3] = {
            { 0x00, 0x14, 0x28 }, { 0x04, 0x18, 0x34 },
        };

        for (unsigned reg = 0; reg < 2; reg++) {
            uint32_t base = source + reg * 0x8000;

            for (unsigned permutation = 0; permutation < 3; permutation++) {
                uint32_t addr = ch + address_regs[reg][permutation];

                qtest_writel(s, ch + reg * 4, base);
                qtest_writel(s, addr + 0x1000, 0x24);
                qtest_writel(s, addr + 0x2000, 0x80);
                qtest_writel(s, addr + 0x3000, 4);
                for (unsigned alias = 0; alias < 4; alias++) {
                    g_assert_cmphex(qtest_readl(s, ch + reg * 4 + alias * 0x1000),
                                    ==, base + 0xa0);
                }
            }
        }
        /* Three non-triggering count permutations share RELOAD, not the
         * currently zero live count seen through all read apertures. */
        qtest_writel(s, ch + 8, 5);
        qtest_writel(s, ch + 0x1024, 2);
        qtest_writel(s, ch + 0x2038, 8);
        qtest_writel(s, ch + 0x3008, 1);
        g_assert_cmphex(qtest_readl(s, 0x50000804 + n * 64), ==, 14);
        g_assert_cmphex(qtest_readl(s, ch + 0x2008), ==, 0);
        qtest_writel(s, ch + 16, 0x007e0008 | n << 13);
        qtest_writel(s, ch + 0x1020, 1u << 23);
        qtest_writel(s, ch + 0x2030, 1u << 24);
        qtest_writel(s, ch + 0x3010, 1u << 23);
        g_assert_cmphex(qtest_readl(s, ch + 12), ==, 0x017e0008 | n << 13);
        /* Atomic trigger forms are an explicit held row, not storage. */
        qtest_writel(s, ch + 0x100c, 1);
        qtest_writel(s, ch + 0x201c, 1);
        qtest_writel(s, ch + 0x302c, source);
        qtest_writel(s, ch + 0x103c, source);
        g_assert_cmphex(qtest_readl(s, ch + 12), ==, 0x017e0008 | n << 13);
        g_assert_cmphex(qtest_readl(s, ch + 8), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x50000804 + n * 64), ==, 14);
    }
    for (unsigned n = 0; n < 4; n++) {
        uint32_t bank = 0x50000404 + n * 16;
        uint32_t timer = 0x50000440 + n * 4;

        qtest_writel(s, bank, 0x51);
        qtest_writel(s, bank + 0x1000, 0x15);
        qtest_writel(s, bank + 0x2000, 0x82);
        qtest_writel(s, bank + 0x3000, 0x40);
        g_assert_cmphex(qtest_readl(s, bank + 0x2000), ==, 0x86);
        qtest_writel(s, timer, 7);
        qtest_writel(s, timer + 0x1000, 2);
        qtest_writel(s, timer + 0x2000, 8);
        qtest_writel(s, timer + 0x3000, 1);
        g_assert_cmphex(qtest_readl(s, timer), ==, 12);
        qtest_writel(s, timer, 0);
    }
    qtest_writel(s, 0x50000408, 0x81);
    qtest_writel(s, 0x500004c0, 0);
    g_assert_cmphex(qtest_readl(s, 0x50002408), ==, 1);
    qtest_writel(s, 0x50001408, 1);
    g_assert_cmphex(qtest_readl(s, 0x50000408), ==, 0);
    qtest_writel(s, 0x50002408, 1);
    g_assert_cmphex(qtest_readl(s, 0x50000408), ==, 1);
    qtest_writel(s, 0x50003408, 1);
    qtest_writel(s, 0x500024c0, 3);
    g_assert_cmphex(qtest_readl(s, 0x50000408), ==, 0x80);
    qtest_writel(s, 0x50000408, 0);
    for (unsigned n = 0; n < 8; n++) {
        uint32_t bar = 0x50000504 + n * 8;
        uint32_t lar = bar + 4;

        qtest_writel(s, bar, 0x20001000 + n * 256);
        qtest_writel(s, bar + 0x1000, 0x20);
        qtest_writel(s, bar + 0x2000, 0x40);
        qtest_writel(s, bar + 0x3000, 0x20);
        g_assert_cmphex(qtest_readl(s, bar), ==, 0x20001040 + n * 256);
        qtest_writel(s, lar, 2);
        qtest_writel(s, lar + 0x1000, 6);
        qtest_writel(s, lar + 0x2000, 3);
        qtest_writel(s, lar + 0x3000, 1);
        g_assert_cmphex(qtest_readl(s, lar), ==, 6);
    }
    qtest_writel(s, 0x500004d0, 0x3ff);
    qtest_writel(s, 0x500014d0, 0x30);
    qtest_writel(s, 0x500034d0, 0xc);
    g_assert_cmphex(qtest_readl(s, 0x500004d0), ==, 0x3c3);
    qtest_writel(s, 0x500024d0, 0xc);
    g_assert_cmphex(qtest_readl(s, 0x500004d0), ==, 0x3cf);
    qtest_writel(s, 0x50000500, 4);
    qtest_writel(s, 0x50001500, 2);
    qtest_writel(s, 0x50002500, 8);
    qtest_writel(s, 0x50003500, 4);
    g_assert_cmphex(qtest_readl(s, 0x50000500), ==, 10);
    g_assert_cmphex(qtest_readl(s, 0x50003468), ==, 16);
    qtest_quit(s);
}

static void test_dma_wake_gate(gconstpointer profile)
{
    QTestState *s = qtest_initf("-machine rp2350,silicon-profile=%s",
                               (const char *)profile);
    static const uint32_t close[] = { 0x400100ac, 0x400110ac, 0x400130ac };
    static const uint32_t open[] = { 0x400100ac, 0x400110ac, 0x400120ac };

    /* Release8 section6.5.1/Table619: only DMA's awake endpoint is gated.
     * Pending transfers keep the system awake (section6.5.2). No claim about
     * sleeping CPUs, gate-edge latency or stopped-clock MMIO response. */
    for (unsigned phase = 0; phase < G_N_ELEMENTS(close); phase++) {
        uint32_t expected[5] = { 0x6d9142e7, 0x6d9142e7, 0x6d9142e7,
                                 0x6d9142e7, 0xa93c715e };
        static const uint32_t source[] = { 0x135a8ec7, 0x93b624df, 0x7e41a962 };
        uint32_t actual[5];
        uint64_t period = clock_period(s, "/machine/clocks/sys");

        qtest_writel(s, 0x40023000, 4);
        for (unsigned i = 0; i < G_N_ELEMENTS(source); i++) {
            qtest_writel(s, 0x20080000 + i * 4, source[i]);
        }
        for (unsigned i = 0; i < G_N_ELEMENTS(expected); i++) {
            qtest_writel(s, 0x20081000 + i * 4, expected[i]);
        }
        qtest_writel(s, 0x50000000, 0x20080000);
        qtest_writel(s, 0x50000004, 0x20081004);
        qtest_writel(s, 0x50000008, 3);
        qtest_writel(s, 0x5000000c, 0x007e0059); /* Permanent, increment both. */
        qtest_clock_step(s, (period >> 32) + 1); /* One model beat, not silicon time. */
        g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 2);
        expected[1] = source[0];
        qtest_writel(s, close[phase], phase ? 0x80 : 0xffffff7f);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 2);
        qtest_memread(s, 0x20081000, actual, sizeof(actual));
        g_assert_cmpmem(actual, sizeof(actual), expected, sizeof(expected));
        g_assert_cmphex(qtest_readl(s, 0x50000000), ==, 0x20080004);
        g_assert_cmphex(qtest_readl(s, 0x50000004), ==, 0x20081008);
        g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0x047e0059);
        g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0);
        for (unsigned alias = 0; alias < 4; alias++) {
            g_assert_cmphex(qtest_readl(s, 0x400100ac + alias * 4096), ==, 0xffffff7f);
        }
        g_assert_cmpuint(clock_period(s, "/machine/dma/clk"), ==, 0);
        g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, period);
        g_assert_cmpuint(clock_period(s, "/machine/core1/cpuclk"), ==, period);
        /* Mixed unsupported destination plus DMA reopening must reject as
         * one configuration, not partially restart pending work. */
        qtest_writel(s, 0x400110ac, 0x180);
        /* A source-period change while gated cannot restart DMA. */
        qtest_writel(s, 0x40010040, 0x20000);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 2);
        g_assert_cmpuint(clock_period(s, "/machine/dma/clk"), ==, 0);
        g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, period * 2);
        qtest_writel(s, open[phase], phase ? 0x80 : 0xffffffff);
        g_assert_cmpuint(clock_period(s, "/machine/dma/clk"), ==, period * 2);
        qtest_clock_step(s, 10000);
        expected[2] = source[1]; expected[3] = source[2];
        qtest_memread(s, 0x20081000, actual, sizeof(actual));
        g_assert_cmpmem(actual, sizeof(actual), expected, sizeof(expected));
        g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0x007e0059);
        g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1);
        /* Closing again before fixture reset must not retain a stopped gate. */
        qtest_writel(s, 0x400130ac, 0x80);
        qtest_system_reset(s);
        g_assert_cmphex(qtest_readl(s, 0x400100ac), ==, 0xffffffff);
        g_assert_cmpuint(clock_period(s, "/machine/dma/clk"), ==,
                         clock_period(s, "/machine/clocks/sys"));
    }
    /* Preserve a nonzero timer phase:3/7 before gating plus4/7 afterward
     * must yield one credit, not zero (lost phase) or63 (gated-time catchup). */
    uint64_t period = clock_period(s, "/machine/clocks/sys");

    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x50000010, 0x00760008); /* Timer0, EN0. */
    qtest_writel(s, 0x50000440, 0x00010007);
    qtest_clock_step(s, (period * 3 >> 32) + 1);
    g_assert_cmphex(qtest_readl(s, 0x50000800), ==, 0);
    qtest_writel(s, 0x400130ac, 0x80);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x50000800), ==, 0);
    qtest_writel(s, 0x400120ac, 0x80);
    qtest_clock_step(s, (period * 4 >> 32) + 1);
    g_assert_cmphex(qtest_readl(s, 0x50000800), ==, 1);
    /* Fixture reset of gated pending work must not revive the old channel.
     * This is model generation isolation, not silicon downstream drain. */
    qtest_writel(s, 0x400130ac, 0x80);
    qtest_writel(s, 0x50000000, 0x20080000);
    qtest_writel(s, 0x50000004, 0x20081000);
    qtest_writel(s, 0x50000008, 3);
    qtest_writel(s, 0x5000000c, 0x007e0059);
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 3);
    qtest_system_reset(s);
    uint32_t retained = qtest_readl(s, 0x20081000);

    qtest_writel(s, 0x40023000, 4);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x50000800), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x20081000), ==, retained);
    qtest_quit(s);
}

static void test_dma_external_requests(gconstpointer profile)
{
    for (unsigned level = 0; level < 4; level++) {
        g_autofree char *args = g_strdup_printf(
            "-machine rp2350,silicon-profile=%s,dma-request-fixture=on",
            (const char *)profile);
        QTestState *s = qtest_init(args);
        uint32_t ctrl = (4u << 17) | 0x48; /* RX word, increment RAM only. */
        const uint32_t rx = 0x5f000000, tx = 0x5f001000;

        qtest_writel(s, 0x40023000, 4);
        qtest_writel(s, 0x50000480, level);
        qtest_writel(s, rx + 4, 0x7139a6e2);
        qtest_writel(s, rx + 4, 0xc5821d4b);
        qtest_writel(s, rx + 4, 0x2f6ba095);
        qtest_writel(s, 0x20080000, 0x8a42c17e);
        qtest_writel(s, 0x20080004, 0x59d3e20c);
        qtest_writel(s, 0x2008000c, 0x681e7a92);
        qtest_writel(s, 0x20080010, 0xd98b203e);
        qtest_writel(s, 0x50000000, rx);
        qtest_writel(s, 0x50000004, 0x20080000);
        qtest_writel(s, 0x50000008, 3);
        qtest_writel(s, 0x50000010, ctrl); /* EN0 selection still binds. */
        g_assert_cmpuint(qtest_readl(s, rx + 24), ==, 1);
        g_assert_cmpuint(qtest_readl(s, 0x50000800), ==, 0);
        qtest_writel(s, 0x5000000c, ctrl | 1);
        qtest_clock_step(s, 10000);
        g_assert_cmpuint(qtest_readl(s, 0x50000008), ==, 3);
        g_assert_cmphex(qtest_readl(s, 0x20080000), ==, 0x8a42c17e);
        qtest_writel(s, 0x400130ac, 1u << 7); /* Only DMA destination stops. */
        qtest_writel(s, rx + 8, 1); /* Exactly one scarce credit. */
        qtest_clock_step(s, 10000);
        g_assert_cmpuint(qtest_readl(s, rx + 4), ==, 3);
        g_assert_cmpuint(qtest_readl(s, 0x50000800), ==, 1);
        g_assert_cmpuint(qtest_readl(s, rx + 12), ==, 0);
        qtest_writel(s, 0x400120ac, 1u << 7);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x20080000), ==, 0x7139a6e2);
        g_assert_cmphex(qtest_readl(s, 0x20080004), ==, 0x59d3e20c);
        g_assert_cmpuint(qtest_readl(s, rx + 4), ==, 2);
        g_assert_cmpuint(qtest_readl(s, rx + 12), ==, 1);
        g_assert_cmpuint(qtest_readl(s, 0x50000008), ==, 2);
        qtest_writel(s, 0x50000010, ctrl); /* Pause, retain generation/credits. */
        qtest_writel(s, rx + 8, 1);
        qtest_writel(s, rx + 8, 1);
        qtest_clock_step(s, 10000);
        g_assert_cmpuint(qtest_readl(s, 0x50000800), ==, 2);
        qtest_writel(s, 0x50000800, 0); /* Explicit producer reconciliation. */
        g_assert_cmpuint(qtest_readl(s, rx + 28), ==, 1);
        g_assert_cmpuint(qtest_readl(s, rx + 8), ==, 0);
        g_assert_cmpuint(qtest_readl(s, rx + 4), ==, 2);
        qtest_writel(s, rx + 8, 1);
        qtest_writel(s, 0x50000010, ctrl | 1);
        qtest_clock_step(s, 10000);
        g_assert_cmpuint(qtest_readl(s, 0x50000008), ==, 1);
        g_assert_cmphex(qtest_readl(s, 0x20080004), ==, 0xc5821d4b);
        qtest_writel(s, rx + 8, 1);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x20080008), ==, 0x2f6ba095);
        g_assert_cmpuint(qtest_readl(s, 0x50000008), ==, 0);
        qtest_writel(s, rx + 4, 0x9615cb37);
        qtest_writel(s, rx + 8, 1);
        qtest_clock_step(s, 10000); /* EN1 after finite completion is not issue. */
        g_assert_cmpuint(qtest_readl(s, rx + 4), ==, 1);
        g_assert_cmpuint(qtest_readl(s, 0x50000800), ==, 1);
        qtest_writel(s, 0x50000464, 1); /* Abort does not erase entitlement. */
        g_assert_cmpuint(qtest_readl(s, 0x50000800), ==, 1);
        g_assert_cmpuint(qtest_readl(s, rx + 24), ==, 1);

        /* Denied FIFO read releases reservation, never pops or completes. */
        qtest_writel(s, rx + 16, 1);
        qtest_writel(s, 0x50000004, 0x2008000c);
        qtest_writel(s, 0x50000008, 1);
        qtest_writel(s, 0x5000000c, ctrl | 1);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x5000000c) & 0x64000000, ==, 0x40000000);
        g_assert_cmpuint(qtest_readl(s, rx + 4), ==, 1);
        g_assert_cmpuint(qtest_readl(s, rx + 16), ==, 3);
        g_assert_cmpuint(qtest_readl(s, rx + 20), ==, 4);
        g_assert_cmpuint(qtest_readl(s, 0x50000008), ==, 1);
        /* Successful FIFO pop followed by denied RAM write is NOT completion. */
        qtest_writel(s, rx + 16, 0);
        qtest_writel(s, 0x4006003c, 0xacce00bf); /* DMA manager only. */
        qtest_writel(s, 0x5000000c, ctrl | 1 | (1u << 30));
        qtest_writel(s, rx + 8, 1);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x5000000c) & 0x64000000, ==, 0x20000000);
        g_assert_cmpuint(qtest_readl(s, rx + 4), ==, 0);
        g_assert_cmpuint(qtest_readl(s, 0x50000008), ==, 1);
        qtest_writel(s, 0x4006003c, 0xacce00ff);
        g_assert_cmphex(qtest_readl(s, 0x2008000c), ==, 0x681e7a92);
        g_assert_cmphex(qtest_readl(s, 0x20080010), ==, 0xd98b203e);
        /* Quiescent reset only: no unspent credit or unread reservation. */
        qtest_writel(s, 0x40022000, 4);
        qtest_writel(s, 0x40023000, 4);
        g_assert_cmpuint(qtest_readl(s, 0x50000800), ==, 0);
        g_assert_cmpuint(qtest_readl(s, 0x5000000c), ==, 0);

        /* Independent TX source: slots are finite, credits do not self-renew. */
        qtest_writel(s, 0x50000484, level);
        qtest_writel(s, 0x50000040, 0x20080000);
        qtest_writel(s, 0x50000044, tx);
        qtest_writel(s, 0x50000048, 3);
        qtest_writel(s, 0x5000004c, 0x2019); /* source0, channel1 self-chain */
        qtest_writel(s, tx + 8, 1);
        qtest_clock_step(s, 10000);
        g_assert_cmpuint(qtest_readl(s, tx + 4), ==, 1);
        g_assert_cmphex(qtest_readl(s, tx + 32), ==, 0x7139a6e2);
        g_assert_cmpuint(qtest_readl(s, 0x50000048), ==, 2);
        g_assert_cmpuint(qtest_readl(s, 0x50000840), ==, 0);
        qtest_writel(s, tx + 16, 1); /* Denied FIFO push cannot consume a slot. */
        qtest_writel(s, tx + 8, 1);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x5000004c) & 0x64000000, ==, 0x20000000);
        g_assert_cmpuint(qtest_readl(s, tx + 4), ==, 1);
        g_assert_cmpuint(qtest_readl(s, 0x50000048), ==, 2);
        qtest_writel(s, tx + 16, 0);
        qtest_writel(s, 0x5000004c, 0x20002019); /* W1C then finite restart. */
        qtest_writel(s, tx + 8, 1);
        qtest_clock_step(s, 10000);
        g_assert_cmpuint(qtest_readl(s, tx + 4), ==, 2);
        g_assert_cmpuint(qtest_readl(s, 0x50000048), ==, 2);
        qtest_writel(s, tx + 8, 1);
        qtest_writel(s, tx + 12, 1); /* Outstanding flush is unsupported/blocked. */
        qtest_clock_step(s, 10000);
        g_assert_cmpuint(qtest_readl(s, tx + 4), ==, 2);
        g_assert_cmpuint(qtest_readl(s, 0x50000840), ==, 1);
        qtest_quit(s);
    }
}

static void test_dma_request_policy(gconstpointer profile)
{
    /* Literal connection masks for levels NSU/NSP/SU/SP. The fA case
     * distinguishes a minimum-level disconnect from full MMIO admission. */
    static const uint8_t policy[] = { 0xf8, 0xf4, 0xfc, 0xf2, 0xf1, 0xfa, 0xf3 };
    static const uint8_t connected[] = { 8, 0, 12, 14, 0, 14, 15 };
    const uint32_t rx = 0x5f000000, ctrl = (4u << 17) | 8;

    for (unsigned level = 0; level < 4; level++) {
        g_autofree char *args = g_strdup_printf(
            "-machine rp2350,silicon-profile=%s,dma-request-fixture=on",
            (const char *)profile);
        QTestState *s = qtest_init(args);

        qtest_writel(s, 0x40023000, 4);
        qtest_writel(s, 0x50000480, level);
        qtest_writel(s, 0x50000000, rx);
        qtest_writel(s, 0x50000004, 0x20080000);
        qtest_writel(s, 0x50000010, ctrl);
        for (unsigned i = 0; i < ARRAY_SIZE(policy); i++) {
            uint32_t word = 0x7139a6e2 ^ (i * 0x1365c8b);
            bool allowed = connected[i] & (1u << level);

            qtest_writel(s, rx + 4, word);
            qtest_writel(s, rx + 20, policy[i]); /* Host source-policy stimulus. */
            qtest_writel(s, rx + 8, 1);
            g_assert_cmpuint(qtest_readl(s, 0x50000800), ==, allowed);
            g_assert_cmpuint(qtest_readl(s, rx + 8), ==, allowed);
            g_assert_cmpuint(qtest_readl(s, rx + 4), ==, 1);
            if (!allowed) {
                qtest_writel(s, rx + 20, 0xff);
                qtest_writel(s, rx + 8, 1);
            }
            qtest_writel(s, 0x50000008, 1);
            qtest_writel(s, 0x5000000c, ctrl | 1);
            qtest_clock_step(s, 10000);
            g_assert_cmphex(qtest_readl(s, 0x20080000), ==, word);
            g_assert_cmpuint(qtest_readl(s, rx + 4), ==, 0);
            g_assert_cmpuint(qtest_readl(s, 0x50000008), ==, 0);
            qtest_writel(s, 0x50000010, ctrl);
        }
        /* Revoke after acceptance: retain credit/binding/data, not early
         * issue, entitlement clear or terminal invalidation. */
        qtest_writel(s, rx + 20, 0xff);
        qtest_writel(s, rx + 4, 0x2f6ba095);
        qtest_writel(s, rx + 4, 0xc5821d4b);
        qtest_writel(s, rx + 8, 1);
        qtest_writel(s, rx + 20, 0xf0);
        qtest_writel(s, rx + 8, 1); /* Rejected, no second credit. */
        qtest_writel(s, 0x50000008, 2);
        qtest_writel(s, 0x5000000c, ctrl | 1);
        qtest_writel(s, 0x20080080, 0x9615cb37);
        qtest_writel(s, 0x50000040, 0x20080080);
        qtest_writel(s, 0x50000044, 0x20080084);
        qtest_writel(s, 0x50000048, 1);
        qtest_writel(s, 0x5000004c, 0x007e2009); /* Permanent peer. */
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x20080084), ==, 0x9615cb37);
        g_assert_cmpuint(qtest_readl(s, rx + 4), ==, 2);
        g_assert_cmpuint(qtest_readl(s, rx + 12), ==, ARRAY_SIZE(policy));
        g_assert_cmpuint(qtest_readl(s, 0x50000800), ==, 1);
        qtest_writel(s, rx + 20, 0xff);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x20080000), ==, 0x2f6ba095);
        g_assert_cmpuint(qtest_readl(s, rx + 4), ==, 1);
        g_assert_cmpuint(qtest_readl(s, 0x50000008), ==, 1);
        g_assert_cmpuint(qtest_readl(s, rx + 24), ==, 1);
        qtest_writel(s, 0x50000464, 1);
        /* Quiescent DMA reset does not reset board-owned source policy. */
        qtest_writel(s, rx + 20, 0xfc);
        qtest_writel(s, 0x40022000, 4);
        qtest_writel(s, 0x40023000, 4);
        qtest_writel(s, 0x50000480, level);
        qtest_writel(s, 0x50000000, rx);
        qtest_writel(s, 0x50000004, 0x20080000);
        qtest_writel(s, 0x50000008, 1);
        qtest_writel(s, 0x5000000c, ctrl | 1);
        qtest_writel(s, rx + 8, 1);
        g_assert_cmpuint(qtest_readl(s, 0x50000800), ==, level >= 2);
        qtest_clock_step(s, 10000);
        g_assert_cmpuint(qtest_readl(s, rx + 4), ==, level < 2);
        if (level < 2) {
            qtest_writel(s, rx + 20, 0xff);
            qtest_writel(s, rx + 8, 1);
            qtest_clock_step(s, 10000);
        }
        g_assert_cmphex(qtest_readl(s, 0x20080000), ==, 0xc5821d4b);
        qtest_quit(s);
    }
}

static void test_dma_request_self_reset(void)
{
    QTestState *s = qtest_init(
        "-machine rp2350,dma-request-fixture=on");

    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x5f000004, 4);
    qtest_writel(s, 0x50000000, 0x5f000000);
    qtest_writel(s, 0x50000004, 0x40022000);
    qtest_writel(s, 0x50000008, 1);
    qtest_writel(s, 0x5000000c, 0x00080009);
    qtest_writel(s, 0x5f000008, 1);
    qtest_clock_step(s, 10000);
    g_assert_cmpuint(qtest_readl(s, 0x5f000004), ==, 0);
    g_assert_cmpuint(qtest_readl(s, 0x5f000010), ==, 1);
    g_assert_cmpuint(qtest_readl(s, 0x5f000014), ==, 1);
    g_assert_cmpuint(qtest_readl(s, 0x5f000018), ==, 2);
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x5000000c, 0x00080009);
    /* Safe settlement is NOT independent-reset recovery/qualification. */
    g_assert_cmpuint(qtest_readl(s, 0x5000000c), ==, 0);
    qtest_quit(s);
}

static void test_dma_sniffer_disabled(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    /* SDK079c6f39 dma.h: reset CTRL/DATA=0; MISC.SNIFF_S/P=1.
     * Actual DMA transactions distinguish a rejected zero write from a NOP.
     */
    for (int level = 3; level >= 0; level--) {
        for (unsigned reg = 0; reg < 2; reg++) {
            for (int write = 1; write >= 0; write--) {
                uint32_t address = 0x50000454 + reg * 4;
                uint32_t value = reg ? 0x65c29a17 : 0;
                uint32_t error = level == 3 ? 0 :
                                 write ? 0xa0000000 : 0xc0000000;

                qtest_writel(s, 0x40022000, 4);
                qtest_writel(s, 0x40023000, 4);
                g_assert_cmphex(qtest_readl(s, 0x50000454), ==, 0);
                g_assert_cmphex(qtest_readl(s, 0x50000458), ==, 0);
                qtest_writel(s, 0x50000458, write ? 0 : value);
                qtest_writel(s, 0x20080000, write ? value : 0xb43f802e);
                qtest_writel(s, 0x50000480, level);
                qtest_writel(s, 0x50000000, write ? 0x20080000 : address);
                qtest_writel(s, 0x50000004, write ? address : 0x20080000);
                qtest_writel(s, 0x50000008, 1);
                qtest_writel(s, 0x5000000c, 0x007e0009);
                qtest_clock_step(s, 1000);
                g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                                0x007e0009 | error);
                g_assert_cmphex(qtest_readl(s, address), ==,
                                write && error ? 0 : value);
                g_assert_cmphex(qtest_readl(s, 0x20080000), ==,
                                write ? value : error ? 0xb43f802e : value);
            }
        }
    }
    /* Seed storage is real RW state, not a constant-zero boot workaround. */
    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x50000458, 0x65c29a17);
    qtest_writel(s, 0x50001458, 0x913602c5);
    qtest_writel(s, 0x50002458, 0x08004000);
    qtest_writel(s, 0x50003458, 0x04000012);
    g_assert_cmphex(qtest_readl(s, 0x50000458), ==, 0xf8f4d8c0);
    /* Enabling the unimplemented engine must fail without touching the seed. */
    qtest_writel(s, 0x20080000, 1);
    qtest_writel(s, 0x50000000, 0x20080000);
    qtest_writel(s, 0x50000004, 0x50000454);
    qtest_writel(s, 0x50000008, 1);
    qtest_writel(s, 0x5000000c, 0x007e0009);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0xa07e0009);
    g_assert_cmphex(qtest_readl(s, 0x50000454), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x50000458), ==, 0xf8f4d8c0);
    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    g_assert_cmphex(qtest_readl(s, 0x50000458), ==, 0);
    qtest_quit(s);
}

static void test_dma_pacing(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    uint64_t period = clock_period(s, "/machine/core0/cpuclk");

    qtest_writel(s, 0x40023000, 4);
    g_assert_cmphex(qtest_readl(s, 0x500004d0), ==, 0x3ff);
    /* Four independent rates and levels; disabled channels still count TREQs. */
    qtest_writel(s, 0x500004d0, 0x393); /* NSU, NSP, SU, SP timers. */
    for (unsigned i = 0; i < 4; i++) {
        qtest_writel(s, 0x50000480 + i * 4, i);
        qtest_writel(s, 0x50000010 + i * 64, ((59 + i) << 17) | 8);
        qtest_writel(s, 0x50000440 + i * 4, ((i + 1) << 16) | 7);
    }
    qtest_clock_step(s, (period * 14 >> 32) + 1);
    for (unsigned i = 0; i < 4; i++) {
        g_assert_cmphex(qtest_readl(s, 0x50000800 + i * 64), ==, 2 * (i + 1));
    }
    qtest_clock_step(s, (period * 1000 >> 32) + 1);
    for (unsigned i = 0; i < 4; i++) {
        g_assert_cmphex(qtest_readl(s, 0x50000800 + i * 64), ==, 63);
        qtest_writel(s, 0x50000800 + i * 64, 0xa39e14c7);
        g_assert_cmphex(qtest_readl(s, 0x50000800 + i * 64), ==, 0);
    }
    /* Raising the timer's level blocks fresh credits and queued transfers. */
    qtest_writel(s, 0x500004d0, 0x39f);
    qtest_clock_step(s, (period * 700 >> 32) + 1);
    g_assert_cmphex(qtest_readl(s, 0x50000800), ==, 0);
    qtest_writel(s, 0x500004d0, 0x393);
    qtest_clock_step(s, (period * 700 >> 32) + 1);
    g_assert_cmphex(qtest_readl(s, 0x50000800), ==, 63);
    qtest_writel(s, 0x20080000, 0x93e5c72a);
    qtest_writel(s, 0x20081000, 0x4c187fb3);
    qtest_writel(s, 0x50000000, 0x20080000);
    qtest_writel(s, 0x50000004, 0x20081000);
    qtest_writel(s, 0x50000008, 1);
    qtest_writel(s, 0x500004d0, 0x39f);
    qtest_writel(s, 0x5000000c, 0x00760009);
    qtest_clock_step(s, (period * 20 >> 32) + 1);
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x20081000), ==, 0x4c187fb3);
    qtest_writel(s, 0x500004d0, 0x393);
    qtest_clock_step(s, (period * 2 >> 32) + 1);
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x20081000), ==, 0x93e5c72a);

    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    g_assert_cmphex(qtest_readl(s, 0x50000440), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x50000800), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x500004d0), ==, 0x3ff);
    /* 1/5 pacing: not permanent, and disabling pulses does not finish work. */
    qtest_writel(s, 0x50000000, 0x20080000);
    qtest_writel(s, 0x50000004, 0x20081000);
    qtest_writel(s, 0x50000008, 3);
    qtest_writel(s, 0x50000440, 0x00010005);
    qtest_writel(s, 0x50000440, 0x00010000); /* Undefined zero divisor rejects. */
    g_assert_cmphex(qtest_readl(s, 0x50000440), ==, 0x00010005);
    qtest_writel(s, 0x5000000c, 0x00760009);
    qtest_clock_step(s, (period * 4 >> 32));
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 3);
    qtest_clock_step(s, (period * 2 >> 32) + 1);
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 2);
    qtest_clock_step(s, (period * 5 >> 32) + 1);
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 1);
    qtest_writel(s, 0x50000440, 0);
    qtest_clock_step(s, (period * 100 >> 32) + 1);
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0x04760009);
    qtest_writel(s, 0x50000440, 0x00030002); /* X>=Y caps at one/clock. */
    qtest_clock_step(s, (period * 2 >> 32) + 1);
    g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 0);
    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    g_assert_cmphex(qtest_readl(s, 0x50000800), ==, 0);
    qtest_writel(s, 0x50000010, 0x00760008); /* Idle timer0 subscription. */
    qtest_writel(s, 0x50000440, 0x00030002);
    qtest_clock_step(s, (period * 10 >> 32) + 1);
    g_assert_cmphex(qtest_readl(s, 0x50000800), ==, 10); /* Not15 requests. */
    qtest_writel(s, 0x400e8014, 0xaa40); /* ROSC divisor32 ->64. */
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, period * 2);
    qtest_clock_step(s, (period * 10 >> 32) + 1);
    g_assert_cmphex(qtest_readl(s, 0x50000800), ==, 15); /* Not20 requests. */
    qtest_quit(s);
}

static void dma_step_partitioned(QTestState *s, uint64_t ns, bool split)
{
    static const unsigned weights[] = { 1, 7, 13, 29, 47 };
    uint64_t remaining = ns;

    if (split) {
        for (unsigned i = 0; i < G_N_ELEMENTS(weights); i++) {
            uint64_t part = ns * weights[i] / 100;

            qtest_clock_step(s, part);
            remaining -= part;
        }
    }
    qtest_clock_step(s, remaining);
}

static void test_dma_transitions(void)
{
    /* Same seeded valid sequences, with two equivalent virtual-time partitions.
     * Reference bytes use transfer indices/modulo, not device register readback.
     * This tests the documented non-pipelined model, not physical abort timing.
     */
    for (unsigned split = 0; split < 2; split++) {
        QTestState *s = qtest_init("-machine rp2350");
        GRand *random = g_rand_new_with_seed(0x7326a9e1);
        uint64_t period = clock_period(s, "/machine/core0/cpuclk");

        qtest_irq_intercept_out_named(s, "/machine/dma", "sysbus-irq");
        for (unsigned trial = 0; trial < 80; trial++) {
            unsigned n = trial % 16, level = (trial + trial / 16) % 4;
            unsigned action = trial % 5;
            unsigned size_log = g_rand_int_range(random, 0, 3);
            unsigned size = 1u << size_log;
            unsigned ring_log = g_rand_int_range(random, 3, 6);
            unsigned ring = 1u << ring_log;
            unsigned count = g_rand_int_range(random, 9, 32);
            unsigned prefix = g_rand_int_range(random, 1, 6);
            bool write_ring = g_rand_boolean(random);
            bool quiet = g_rand_boolean(random);
            uint32_t channel = 0x50000000 + n * 64;
            uint32_t ctrl = 1 | (size_log << 2) | 0x50 | (ring_log << 8) |
                            (write_ring << 12) | (n << 13) | (59 << 17) |
                            (quiet << 23);
            uint8_t input[128], expected[128], actual[128];
            unsigned completed = action == 0 ? count : prefix;
            uint32_t error = action < 3 ? 0 :
                             action == 3 ? 0xc0000000 : 0xa0000000;
            uint32_t interrupt = action == 0 ? !quiet : action >= 3;

            g_test_message("seed=7326a9e1 trial=%u split=%u", trial, split);
            qtest_writel(s, 0x40022000, 4);
            qtest_writel(s, 0x40023000, 4);
            qtest_writel(s, 0x4006003c, 0xacce00ff);
            qtest_writel(s, 0x40060040, 0xacce00ff);
            for (unsigned i = 0; i < sizeof(input); i++) {
                input[i] = g_rand_int(random);
                expected[i] = 0xc3 ^ i;
            }
            qtest_memwrite(s, 0x20080000, input, sizeof(input));
            qtest_memwrite(s, 0x20081000, expected, sizeof(expected));
            qtest_writel(s, 0x20081080, 0x5e913c47);
            qtest_writel(s, 0x50000480 + n * 4, level);
            qtest_writel(s, 0x500004d0, 0x3f3); /* Timer0 visible to NSU. */
            qtest_writel(s, 0x50000404, 1u << n);
            qtest_writel(s, channel, 0x20080000);
            qtest_writel(s, channel + 4, 0x20081000);
            qtest_writel(s, channel + 8, count);
            qtest_writel(s, channel + 0x10, ctrl & ~1u); /* Paused, no trigger. */
            qtest_writel(s, 0x50000440, 0x00010007);
            dma_step_partitioned(s, (period * 7 * prefix >> 32) + 1, split);
            qtest_writel(s, 0x50000440, 0); /* Retain exactly prefix credits. */
            g_assert_cmphex(qtest_readl(s, 0x50000800 + n * 64), ==, prefix);
            qtest_writel(s, channel + 12, ctrl);
            dma_step_partitioned(s, 10000, split);
            g_assert_cmphex(qtest_readl(s, channel + 8), ==, count - prefix);
            g_assert_cmphex(qtest_readl(s, channel + 12), ==, ctrl | 0x04000000);
            g_assert_cmphex(qtest_readl(s, 0x50000800 + n * 64), ==, 0);
            g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0);

            /* Every transition starts from a known partially completed prefix. */
            if (action == 1) {
                qtest_writel(s, 0x50000464, 1u << n);
                g_assert_cmphex(qtest_readl(s, 0x50000464), ==, 0);
            } else if (action == 2) {
                qtest_writel(s, 0x40022000, 4);
                dma_step_partitioned(s, 10000, split);
                qtest_writel(s, 0x40023000, 4);
            } else if (action >= 3) {
                /* Remove DMA only; CPU/debugger can still inspect canaries. */
                qtest_writel(s, action == 3 ? 0x4006003c : 0x40060040,
                              0xacce00bf);
            }
            qtest_writel(s, 0x50000440, 0x00010007);
            dma_step_partitioned(s, 100000, split);
            g_assert_cmphex(qtest_readl(s, channel + 12), ==,
                            action == 2 ? 0 : ctrl | error);
            g_assert_cmphex(qtest_readl(s, channel + 8), ==,
                            action == 0 || action == 1 || action == 2 ?
                            0 : count - prefix);
            g_assert_cmphex(qtest_readl(s, 0x50000400), ==, interrupt << n);
            g_assert_cmpint(qtest_get_irq(s, 0), ==, interrupt != 0);
            if (action >= 3) {
                qtest_writel(s, action == 3 ? 0x4006003c : 0x40060040,
                              0xacce00ff);
                qtest_writel(s, 0x50000450, 1u << n); /* Error still latched. */
                dma_step_partitioned(s, 10000, split);
                g_assert_cmphex(qtest_readl(s, channel + 12), ==, ctrl | error);
            }
            for (unsigned t = 0; t < completed; t++) {
                unsigned src = write_ring ? t * size : t * size % ring;
                unsigned dst = write_ring ? t * size % ring : t * size;

                memcpy(expected + dst, input + src, size);
            }
            qtest_memread(s, 0x20081000, actual, sizeof(actual));
            g_assert_cmpmem(actual, sizeof(actual), expected, sizeof(expected));
            g_assert_cmphex(qtest_readl(s, 0x20081080), ==, 0x5e913c47);
            qtest_memread(s, 0x20080000, actual, sizeof(actual));
            g_assert_cmpmem(actual, sizeof(actual), input, sizeof(input));
            qtest_writel(s, 0x50000400, 0xffff);
            g_assert_false(qtest_get_irq(s, 0));
        }
        g_rand_free(random);
        qtest_quit(s);
    }
}

static void test_hostile_mmio(void)
{
    static const uint32_t seeds[] = { 0x2350a19d, 0x6f32c8b7, 0xd941075e };
    static const unsigned ctrl_offsets[] = { 12, 16, 32, 48 };
    static const unsigned count_offsets[] = { 8, 28, 36, 56 };

    for (unsigned seed = 0; seed < G_N_ELEMENTS(seeds); seed++) {
        QTestState *s = qtest_init("-machine rp2350");
        GRand *random = g_rand_new_with_seed(seeds[seed]);
        uint8_t input[16][128], expected[16][128], actual[128];
        uint32_t ctrl[16], count[16], width[16], scratch[20] = {};

        qtest_writel(s, 0x40023000, 4);
        for (unsigned n = 0; n < 16; n++) {
            unsigned size_log = g_rand_int_range(random, 0, 3);
            uint32_t channel = 0x50000000 + n * 64;
            uint32_t source = 0x20010000 + n * 512;

            width[n] = 1u << size_log;
            count[n] = g_rand_int_range(random, 9, 32);
            ctrl[n] = 1 | (size_log << 2) | 0x50 | (n << 13) | (59 << 17);
            for (unsigned i = 0; i < 128; i++) {
                input[n][i] = g_rand_int(random);
                expected[n][i] = 0xa7 ^ i ^ n;
            }
            qtest_memwrite(s, source, input[n], 128);
            qtest_memwrite(s, source + 256, expected[n], 128);
            qtest_writel(s, source + 384, 0x519c73e2 ^ n);
            qtest_writel(s, channel, source);
            qtest_writel(s, channel + 4, source + 256);
            qtest_writel(s, channel + 8, count[n]);
            qtest_writel(s, channel + 16, ctrl[n]); /* Configure, no trigger. */
        }
        for (unsigned i = 0; i < 20; i++) {
            uint32_t address = i < 8 ? 0x400d800c + i * 4 :
                                      0x401000b0 + (i - 8) * 4;

            scratch[i] = g_rand_int(random);
            qtest_writel(s, address, scratch[i]);
        }
        for (unsigned active = 0; active < 2; active++) {
            if (active) {
                uint64_t period = clock_period(s, "/machine/core0/cpuclk");

                /* Two credits per channel, then stop requests before launch. */
                qtest_writel(s, 0x50000440, 0x00010007);
                qtest_clock_step(s, (period * 14 >> 32) + 1);
                qtest_writel(s, 0x50000440, 0);
                qtest_writel(s, 0x50000450, 0xffff);
                qtest_clock_step(s, 10000);
            }
            for (unsigned trial = 0; trial < 128; trial++) {
                unsigned n = trial % 16, alias = (trial / 16) % 4;
                unsigned word = g_rand_int_range(random, 0, 20);
                uint32_t channel = 0x50000000 + n * 64;
                uint32_t address = word < 8 ? 0x400d800c + word * 4 :
                                             0x401000b0 + (word - 8) * 4;
                uint32_t data = g_rand_int(random);
                uint32_t bad_ctrl = ctrl[n];
                uint32_t divider = g_rand_int_range(random, 1, 65) << 16;

                g_test_message("seed=%08x active=%u trial=%u", seeds[seed],
                               active, trial);
                /* Accepted work interleaved with hostile operations. */
                qtest_writel(s, address + alias * 0x1000, data);
                scratch[word] = alias == 0 ? data : alias == 1 ?
                    scratch[word] ^ data : alias == 2 ? scratch[word] | data :
                    scratch[word] & ~data;
                qtest_writel(s, 0x40010040, divider);

                /* Each candidate has a known unsupported field, not a random
                 * value which might legitimately change the contract state.
                 */
                switch (alias) {
                case 0: bad_ctrl |= 12; break; /* Reserved transfer width. */
                case 1: bad_ctrl |= 2; break;  /* Unimplemented priority. */
                case 2: bad_ctrl |= 1u << 25; break; /* Sniffer. */
                case 3:
                    bad_ctrl = (bad_ctrl & ~0x7e0000u) |
                               (g_rand_int_range(random, 24, 59) << 17);
                    break; /* Sources24..58 still have no producer. */
                }
                qtest_writel(s, channel + ctrl_offsets[alias], bad_ctrl);
                qtest_writel(s, channel + count_offsets[alias],
                              data | 0x10000000); /* Unimplemented count mode. */
                /* Generic DMA aliases now exist. SET of an unsupported
                 * control field must still reject before any mutation. */
                qtest_writel(s, channel + 0x2010, 1u << 25);
                qtest_writel(s, 0x50000804 + n * 64, data); /* Reload is RO. */
                qtest_writel(s, 0x50000440 + alias * 4,
                              (data | 0x10000) & 0xffff0000); /* X != 0, Y=0. */
                qtest_writel(s, 0x4001003c, 0xe0); /* Unsupported SYS AUXSRC. */
                qtest_writel(s, 0x40010044, data); /* SELECTED is RO. */

                /* Byte/halfword and unaligned word writes must not become
                 * accepted word operations or corrupt neighboring registers.
                 */
                qtest_writeb(s, address + (trial & 3), data);
                qtest_writew(s, address + (trial & 1) * 2, data);
                qtest_writel(s, address + 1 + trial % 3, data);
                qtest_writeb(s, channel + 16, data);
                qtest_writew(s, channel + 8, data);
                qtest_writel(s, channel + 1 + trial % 3, data);
                qtest_writel(s, 0x40010041 + trial % 3, data);
                /* Reserved reads/writes are not used as a fault oracle. */
                qtest_writel(s, 0x400d802c + alias * 0x1000, data);
                qtest_writel(s, 0x401000e0 + alias * 0x1000, data);
                qtest_readl(s, 0x50000ffc);
                qtest_readw(s, address + 1);

                for (unsigned i = 0; i < 20; i++) {
                    uint32_t canonical = i < 8 ? 0x400d800c + i * 4 :
                                                0x401000b0 + (i - 8) * 4;

                    g_assert_cmphex(qtest_readl(s, canonical), ==, scratch[i]);
                }
                g_assert_cmphex(qtest_readl(s, 0x40010040), ==, divider);
                g_assert_cmphex(qtest_readl(s, 0x40010044), ==, 2);
                g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0);
                for (unsigned i = 0; i < 4; i++) {
                    g_assert_cmphex(qtest_readl(s, 0x50000440 + i * 4), ==, 0);
                }
                for (unsigned i = 0; i < 16; i++) {
                    uint32_t source = 0x20010000 + i * 512;
                    uint32_t registers = 0x50000000 + i * 64;
                    unsigned consumed = active ? 2 : 0;

                    g_assert_cmphex(qtest_readl(s, registers), ==,
                                    source + consumed * width[i]);
                    g_assert_cmphex(qtest_readl(s, registers + 4), ==,
                                    source + 256 + consumed * width[i]);
                    g_assert_cmphex(qtest_readl(s, registers + 8), ==,
                                    active ? count[i] - 2 : 0);
                    g_assert_cmphex(qtest_readl(s, registers + 12), ==,
                                    ctrl[i] | (active ? 0x04000000 : 0));
                    g_assert_cmphex(qtest_readl(s, 0x50000804 + i * 64), ==,
                                    count[i]);
                    g_assert_cmphex(qtest_readl(s, 0x50000800 + i * 64), ==, 0);
                }
                qtest_writel(s, 0x40010040, 0x10000);
            }
        }
        qtest_writel(s, 0x50000440, 0x00010001);
        qtest_clock_step(s, 1000000);
        g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0xffff);
        for (unsigned n = 0; n < 16; n++) {
            uint32_t source = 0x20010000 + n * 512;

            memcpy(expected[n], input[n], count[n] * width[n]);
            qtest_memread(s, source + 256, actual, 128);
            g_assert_cmpmem(actual, 128, expected[n], 128);
            qtest_memread(s, source, actual, 128);
            g_assert_cmpmem(actual, 128, input[n], 128);
            g_assert_cmphex(qtest_readl(s, source + 384), ==, 0x519c73e2 ^ n);
            g_assert_cmphex(qtest_readl(s, 0x50000008 + n * 64), ==, 0);
            g_assert_cmphex(qtest_readl(s, 0x5000000c + n * 64), ==, ctrl[n]);
        }
        g_rand_free(random);
        qtest_quit(s);
    }
}

static void test_dma_concurrent_policy(void)
{
    /* Datasheet12.6: concurrent equal-priority channels share service;10.6:
     * endpoint policy applies independently to each DMA transaction. Check
     * bounded progress/isolation, not physical arbitration or CPU ordering.
     */
    static const unsigned channels[][2] = { { 0, 15 }, { 3, 8 },
                                           { 14, 1 }, { 7, 6 } };

    for (unsigned split = 0; split < 2; split++) {
        QTestState *s = qtest_init("-machine rp2350");
        uint64_t period = clock_period(s, "/machine/core0/cpuclk");

        qtest_irq_intercept_out_named(s, "/machine/dma", "sysbus-irq");
        for (unsigned trial = 0; trial < G_N_ELEMENTS(channels); trial++) {
            uint32_t ctrl[2], mask = 0;
            uint8_t input[2][64], expected[2][64], actual[64];

            qtest_system_reset(s);
            qtest_writel(s, 0x40023000, 4);
            qtest_writel(s, 0x500004d0, 0x3f3); /* Timer0 available at all levels. */
            for (unsigned j = 0; j < 2; j++) {
                unsigned n = channels[trial][j];
                unsigned level = j ? 3 - trial : trial;
                uint32_t channel = 0x50000000 + 64 * n;

                mask |= 1u << n;
                ctrl[j] = 0x59 | (59 << 17) | (n << 13);
                for (unsigned i = 0; i < 64; i++) {
                    input[j][i] = 0x37 + 23 * i + 61 * j + trial;
                    expected[j][i] = 0xc3 ^ (7 * i + j);
                }
                qtest_memwrite(s, 0x20000000 + 256 * j, input[j], 64);
                qtest_memwrite(s, 0x20080000 + 4096 * j, expected[j], 64);
                qtest_writel(s, 0x50000480 + 4 * n, level);
                qtest_writel(s, channel, 0x20000000 + 256 * j);
                qtest_writel(s, channel + 4, 0x20080000 + 4096 * j);
                qtest_writel(s, channel + 8, j ? 13 : 9);
                qtest_writel(s, channel + 0x10, ctrl[j]); /* No trigger yet. */
            }
            qtest_writel(s, 0x50000404, mask);
            qtest_writel(s, 0x50000440, 0x00010007);
            dma_step_partitioned(s, (period * 14 >> 32) + 1, split);
            qtest_writel(s, 0x50000440, 0);
            qtest_writel(s, 0x50000450, mask); /* Start both with two credits. */
            dma_step_partitioned(s, 10000, split);
            for (unsigned j = 0; j < 2; j++) {
                unsigned n = channels[trial][j];
                uint32_t channel = 0x50000000 + 64 * n;

                g_assert_cmphex(qtest_readl(s, channel + 8), ==, j ? 11 : 7);
                g_assert_cmphex(qtest_readl(s, channel + 12), ==,
                                ctrl[j] | 0x04000000);
                g_assert_cmphex(qtest_readl(s, 0x50000800 + 64 * n), ==, 0);
                memcpy(expected[j], input[j], 8);
                qtest_memread(s, 0x20080000 + 4096 * j, actual, 64);
                g_assert_cmpmem(actual, 64, expected[j], 64);
            }
            g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 0);
            g_assert_false(qtest_get_irq(s, 0));
            /* SRAM8 loses DMA only. SRAM9 and both source buffers retain it. */
            qtest_writel(s, 0x4006003c, 0xacce00bf);
            qtest_writel(s, 0x50000440, 0x00010007);
            dma_step_partitioned(s, 100000, split);
            for (unsigned j = 0; j < 2; j++) {
                uint32_t channel = 0x50000000 + 64 * channels[trial][j];

                if (j) {
                    memcpy(expected[j], input[j], 13 * 4);
                }
                qtest_memread(s, 0x20080000 + 4096 * j, actual, 64);
                g_assert_cmpmem(actual, 64, expected[j], 64);
                qtest_memread(s, 0x20000000 + 256 * j, actual, 64);
                g_assert_cmpmem(actual, 64, input[j], 64);
                g_assert_cmphex(qtest_readl(s, channel + 8), ==, j ? 0 : 7);
                g_assert_cmphex(qtest_readl(s, channel + 12), ==,
                                ctrl[j] | (j ? 0 : 0xa0000000));
            }
            g_assert_cmphex(qtest_readl(s, 0x50000400), ==, mask);
            g_assert_true(qtest_get_irq(s, 0));
            qtest_writel(s, 0x50000400, 1u << channels[trial][0]);
            g_assert_cmphex(qtest_readl(s, 0x50000400), ==,
                            1u << channels[trial][1]);
            g_assert_true(qtest_get_irq(s, 0));
            qtest_writel(s, 0x50000400, mask);
            g_assert_false(qtest_get_irq(s, 0));
            qtest_writel(s, 0x4006003c, 0xacce00ff);
        }
        qtest_quit(s);
    }
}

static void test_timer_wake_gate(gconstpointer profile)
{
    static const uint32_t close[] = { 0x400100b0, 0x400110b0, 0x400130b0 };
    static const uint32_t open[] = { 0x400100b0, 0x400110b0, 0x400120b0 };

    /* §8.5.1 ticks do not clock registers; §6.5.1 retains endpoint state.
     * Whole-tick model only: no physical edge/catchup or gated-MMIO oracle. */
    for (unsigned phase = 0; phase < G_N_ELEMENTS(close); phase++) {
        QTestState *s = qtest_initf("-machine rp2350,silicon-profile=%s",
                                    (const char *)profile);
        uint64_t sys = clock_period(s, "/machine/clocks/sys");
        uint64_t ref = clock_period(s, "/machine/clocks/ref");

        qtest_irq_intercept_out_named(s, "/machine/timer0", "sysbus-irq");
        qtest_writel(s, 0x40023000, 0x800000);
        qtest_writel(s, 0x4010801c, 12); /* TIMER0 tick2; independent of SYS. */
        qtest_writel(s, 0x40108018, 1);
        qtest_writel(s, 0x40108034, 12); /* WATCHDOG tick4 peer. */
        qtest_writel(s, 0x40108030, 1);
        qtest_writel(s, 0x400d8004, 100);
        qtest_writel(s, 0x400da000, 1u << 30);
        qtest_writel(s, 0x400b0004, 100);
        qtest_writel(s, 0x400b0000, 3);
        qtest_readl(s, 0x400b000c); /* Retained high-read latch. */
        qtest_writel(s, 0x400b0000, 4); /* Live high now differs from latch3. */
        qtest_writel(s, 0x400b0004, 0x11223344); /* Staged, not committed. */
        qtest_writel(s, 0x400b0010, 109);
        qtest_writel(s, 0x400b0018, 116);
        qtest_writel(s, 0x400b0040, 5);
        qtest_clock_step(s, 3000);
        g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 103);
        qtest_writel(s, close[phase], phase ? 0x80000 : 0x7ff7ffff);
        qtest_clock_step(s, 17000);
        g_assert_cmphex(qtest_readl(s, 0x400d8000) & 0xffffff, ==, 80);
        g_assert_cmpuint(clock_period(s, "/machine/ticks/tick2"), ==,
                         ref * 12);
        g_assert_cmpuint(clock_period(s, "/machine/clocks/ref"), ==, ref);
        g_assert_cmpuint(clock_period(s, "/machine/clocks/sys"), ==, sys);
        g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, sys);
        g_assert_cmpuint(clock_period(s, "/machine/core1/cpuclk"), ==, sys);
        qtest_writel(s, 0x40010040, 0x20000); /* SYS speed is not tick speed. */
        qtest_writel(s, 0x400110b0, 0x180000); /* TIMER1 + reopen rejects. */
        qtest_clock_step(s, 3000);
        g_assert_cmphex(qtest_readl(s, 0x400d8000) & 0xffffff, ==, 77);
        qtest_writel(s, open[phase], phase ? 0x80000 : 0x7fffffff);
        /* Only now observe TIMER0: elapsed gated ticks were not caught up. */
        g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 103);
        g_assert_cmphex(qtest_readl(s, 0x400b0008), ==, 3);
        g_assert_cmphex(qtest_readl(s, 0x400b0008), ==, 4);
        g_assert_cmphex(qtest_readl(s, 0x400b0010), ==, 109);
        g_assert_cmphex(qtest_readl(s, 0x400b0018), ==, 116);
        g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 5);
        g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400b0040), ==, 5);
        qtest_clock_step(s, 500);
        qtest_writel(s, 0x40010040, 0x30000);
        qtest_clock_step(s, 5499); /* Nonzero SYS change must not reset epoch. */
        g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 108);
        g_assert(!qtest_get_irq(s, 0));
        qtest_clock_step(s, 1);
        g_assert(qtest_get_irq(s, 0));
        g_assert(!qtest_get_irq(s, 2));
        g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 1);
        g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 4);
        qtest_clock_step(s, 7000);
        g_assert(qtest_get_irq(s, 2));
        g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 5);
        g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 0);
        qtest_writel(s, 0x400b0000, 4); /* Original staged low write retained. */
        g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 0x11223344);
        qtest_writel(s, 0x400b0010, 0x1122334d);
        qtest_writel(s, 0x400130b0, 0x80000);
        qtest_writel(s, 0x40022000, 0x800000);
        qtest_writel(s, 0x40023000, 0x800000);
        qtest_clock_step(s, 10000);
        qtest_writel(s, 0x400120b0, 0x80000);
        g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
        qtest_clock_step(s, 12000);
        g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 12);
        g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
        qtest_writel(s, 0x400130b0, 0x80000);
        qtest_system_reset(s);
        g_assert_cmphex(qtest_readl(s, 0x400100b0), ==, 0x7fffffff);
        g_assert_cmpuint(clock_period(s, "/machine/timer0/sys"), ==,
                         clock_period(s, "/machine/clocks/sys"));
        qtest_quit(s);
    }
}

static void test_timer_alarms(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    qtest_irq_intercept_out_named(s, "/machine/timer0", "sysbus-irq");
    qtest_writel(s, 0x40023000, 0x800000);
    qtest_writel(s, 0x4010801c, 12);
    qtest_writel(s, 0x40108018, 1);
    qtest_writel(s, 0x400b0004, 0xfffffff9);
    qtest_writel(s, 0x400b0000, 0);
    qtest_writel(s, 0x400b0010, 0xfffffffc); /* 3 ticks. */
    qtest_writel(s, 0x400b0014, 1); /* 8 ticks, across low-word wrap. */
    qtest_writel(s, 0x400b0018, 0xfffffffa); /* Disarm before 1 tick. */
    qtest_writel(s, 0x400b001c, 3); /* 10 ticks. */
    g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 15);
    qtest_writel(s, 0x400b0020, 4);
    qtest_writel(s, 0x400b2040, 1);
    qtest_writel(s, 0x400b2044, 8); /* Force bypasses INTE, not raw INTR. */
    g_assert(qtest_get_irq(s, 3));
    g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
    qtest_clock_step(s, 2999);
    g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 10);
    g_assert_cmphex(qtest_readl(s, 0x400b0048), ==, 9);
    g_assert(qtest_get_irq(s, 0));
    qtest_writel(s, 0x400b003c, 1);
    g_assert(!qtest_get_irq(s, 0));
    qtest_writel(s, 0x400b3044, 8);
    g_assert(!qtest_get_irq(s, 3));
    qtest_clock_step(s, 5000);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 2);
    g_assert(!qtest_get_irq(s, 1));
    qtest_writel(s, 0x400b2040, 10);
    g_assert(qtest_get_irq(s, 1));
    qtest_writel(s, 0x400b303c, 2); /* W1C through the documented CLR alias. */
    g_assert(!qtest_get_irq(s, 1));
    qtest_writel(s, 0x400b0030, 1);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 8);
    g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
    qtest_writel(s, 0x400b0030, 0);
    qtest_clock_step(s, 1999);
    g_assert(!qtest_get_irq(s, 3));
    qtest_clock_step(s, 1);
    g_assert(qtest_get_irq(s, 3));
    g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 0);
    qtest_writel(s, 0x400b003c, 8);
    qtest_writel(s, 0x400b0010, 8);
    qtest_writel(s, 0x40108018, 0); /* A stopped tick cannot finish the alarm. */
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 1);
    qtest_writel(s, 0x40108018, 1);
    qtest_writel(s, 0x400b0034, 1);
    qtest_writel(s, 0x400b0010, 100); /* Locked writes cannot defer alarm0. */
    qtest_writel(s, 0x400b3040, 1);
    g_assert_cmphex(qtest_readl(s, 0x400b0010), ==, 8);
    qtest_clock_step(s, 5000);
    g_assert(qtest_get_irq(s, 0));
    qtest_writel(s, 0x40022000, 0x800000);
    g_assert(!qtest_get_irq(s, 0));
    qtest_writel(s, 0x40023000, 0x800000);
    qtest_writel(s, 0x400b0018, 3);
    qtest_writel(s, 0x40022000, 0x800000); /* Cancel pending event on reset. */
    qtest_writel(s, 0x40023000, 0x800000);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400b0044), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400b0034), ==, 0);

    /* Clear altered alarm/IRQ/PAUSE/LOCKED state independently of scheduling. */
    for (unsigned n = 0; n < 4; n++) {
        qtest_writel(s, 0x400b0010 + 4 * n, 10 + n);
    }
    qtest_writel(s, 0x400b0040, 15);
    qtest_writel(s, 0x400b0044, 15);
    qtest_writel(s, 0x400b0030, 1);
    qtest_writel(s, 0x400b0034, 1);
    for (unsigned n = 0; n < 4; n++) {
        g_assert_true(qtest_get_irq(s, n));
    }
    qtest_writel(s, 0x40022000, 0x800000);
    qtest_writel(s, 0x40023000, 0x800000);
    for (unsigned n = 0; n < 4; n++) {
        g_assert_false(qtest_get_irq(s, n));
        g_assert_cmphex(qtest_readl(s, 0x400b0010 + 4 * n), ==, 0);
    }
    for (unsigned offset = 0x30; offset <= 0x48; offset += 4) {
        if (offset != 0x38) {
            g_assert_cmphex(qtest_readl(s, 0x400b0000 + offset), ==, 0);
        }
    }
    /* A known running epoch makes7 a future match. Reset while it is armed,
     * without PAUSE/disarm/clock changes removing the pending event first.
     * New alarm2 must survive the old deadline and expire only at23.
     */
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 0);
    qtest_writel(s, 0x400b0040, 1);
    qtest_writel(s, 0x400b0010, 7);
    g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 1);
    qtest_writel(s, 0x40022000, 0x800000);
    qtest_writel(s, 0x40023000, 0x800000);
    qtest_writel(s, 0x400b0040, 4);
    qtest_writel(s, 0x400b0018, 23);
    qtest_clock_step(s, 7000);
    g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 4);
    g_assert_false(qtest_get_irq(s, 0));
    g_assert_false(qtest_get_irq(s, 2));
    qtest_clock_step(s, 15000);
    g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 4);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 4);
    g_assert_true(qtest_get_irq(s, 2));
    qtest_writel(s, 0x400b003c, 4);

    /* Equality is a match even when the counter cannot advance. */
    qtest_writel(s, 0x400b0030, 1);
    qtest_writel(s, 0x400b0040, 7);
    qtest_writel(s, 0x400b0010, qtest_readl(s, 0x400b0028));
    qtest_writel(s, 0x400b0014, 0x1234); /* Nonmatching paused control. */
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 1);
    g_assert(qtest_get_irq(s, 0));
    qtest_writel(s, 0x400b003c, 1);
    qtest_writel(s, 0x400b0004, 0x1234);
    qtest_writel(s, 0x400b0000, 0); /* Counter commit establishes equality. */
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 2);
    g_assert(qtest_get_irq(s, 1));
    qtest_writel(s, 0x400b003c, 2);
    qtest_writel(s, 0x40108018, 0);
    qtest_writel(s, 0x400b0030, 0);
    qtest_writel(s, 0x400b0018, 0x1234);
    qtest_writel(s, 0x400b001c, 0x1235); /* Nonmatching stopped control. */
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x400b0020), ==, 8);
    g_assert_cmphex(qtest_readl(s, 0x400b003c), ==, 4);
    g_assert(qtest_get_irq(s, 2));
    qtest_quit(s);
}

static void test_timer_counter(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    g_assert_cmphex(qtest_readl(s, 0x40060098), ==, 0xfc);
    qtest_writel(s, 0x40023000, 0x800000);
    g_assert_cmphex(qtest_readl(s, 0x40020008), ==, 0x800000);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 0); /* Tick stopped. */
    qtest_writel(s, 0x4010801c, 12);
    qtest_writel(s, 0x40108018, 1);
    qtest_clock_step(s, 750);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 0);
    qtest_clock_step(s, 250);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 1);
    qtest_writel(s, 0x400b0004, 0xfffffffe);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 1); /* Not committed. */
    qtest_writel(s, 0x400b0000, 7);
    g_assert_cmphex(qtest_readl(s, 0x400b000c), ==, 0xfffffffe);
    qtest_clock_step(s, 3000);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x400b0024), ==, 8); /* Raw did not latch. */
    g_assert_cmphex(qtest_readl(s, 0x400b0008), ==, 7); /* Held across rollover. */
    g_assert_cmphex(qtest_readl(s, 0x400b0008), ==, 8); /* Latch consumed. */
    qtest_writel(s, 0x40023000, 0x800000); /* Idempotent release keeps epoch. */
    qtest_clock_step(s, 2000);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 3);
    qtest_writel(s, 0x400b0030, 1);
    qtest_clock_step(s, 9000);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 3);
    qtest_writel(s, 0x400b0030, 0);
    qtest_clock_step(s, 5000);
    qtest_writel(s, 0x40010034, 0x20000); /* Preserve elapsed old-rate ticks. */
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 8);
    qtest_clock_step(s, 6000);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 11);
    qtest_writel(s, 0x40108018, 0);
    qtest_clock_step(s, 17000);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 11);
    qtest_writel(s, 0x40108018, 1);
    qtest_clock_step(s, 4000);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 13);
    qtest_writel(s, 0x400b0030, 1);
    qtest_writel(s, 0x400b0034, 1);
    qtest_writel(s, 0x400b0034, 0);
    qtest_writel(s, 0x400b0030, 0);
    qtest_writel(s, 0x400b0004, 0x12345678);
    qtest_writel(s, 0x400b0000, 0x87654321);
    qtest_clock_step(s, 8000);
    g_assert_cmphex(qtest_readl(s, 0x400b0034), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 13);
    g_assert_cmphex(qtest_readl(s, 0x400b0024), ==, 8);
    qtest_writel(s, 0x40060098, 0xacce00b8);
    qtest_writel(s, 0x40060008, 0xacce0001);
    g_assert_cmphex(qtest_readl(s, 0x40060098), ==, 0xfc);
    g_assert_cmphex(qtest_readl(s, 0x400b0034), ==, 1);
    qtest_writel(s, 0x40022000, 0x800000);
    qtest_writel(s, 0x40023000, 0x800000);
    g_assert_cmphex(qtest_readl(s, 0x400b0034), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400b0030), ==, 0);
    qtest_clock_step(s, 4000);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 2);
    qtest_quit(s);
}

static void test_syscfg_registers(void)
{
    static const uint32_t reset[] = { 0, 0, 0, 6, 0, 0 };
    static const uint32_t mask[] = {
        0, 0xffffffff, 0xff00ffff, 0xe, 0x1fff, 0xff,
    };
    QTestState *s = qtest_init("-machine rp2350");

    qtest_writel(s, 0x40023000, 1u << 20);
    for (unsigned i = 0; i < G_N_ELEMENTS(reset); i++) {
        uint32_t addr = 0x40008000 + i * 4;

        g_assert_cmphex(qtest_readl(s, addr), ==, reset[i]);
        qtest_writel(s, addr, 0xffffffff);
        g_assert_cmphex(qtest_readl(s, addr), ==, mask[i]);
        qtest_writel(s, addr + 0x3000, 0x9635c7a9);
        g_assert_cmphex(qtest_readl(s, addr), ==, mask[i] & ~0x9635c7a9u);
        qtest_writel(s, addr + 0x1000, 0x376a58c2);
        g_assert_cmphex(qtest_readl(s, addr), ==,
                        (mask[i] & ~0x9635c7a9u) ^ (mask[i] & 0x376a58c2));
        qtest_writel(s, addr + 0x2000, 0x8a610934);
        g_assert_cmphex(qtest_readl(s, addr), ==,
                        ((mask[i] & ~0x9635c7a9u) ^
                         (mask[i] & 0x376a58c2)) | (mask[i] & 0x8a610934));
    }
    /* APB narrow writes replicate, including nonzero byte lanes/aliases. */
    qtest_writeb(s, 0x40008005, 0xa6);
    g_assert_cmphex(qtest_readl(s, 0x40008004), ==, 0xa6a6a6a6);
    qtest_writew(s, 0x40009006, 0x531c);
    g_assert_cmphex(qtest_readl(s, 0x40008004), ==, 0xf5baf5ba);
    g_assert_cmphex(qtest_readb(s, 0x40008005), ==, 0xf5);
    g_assert_cmphex(qtest_readw(s, 0x40008006), ==, 0xf5ba);
    /* AUXCTRL is storage only: no invented POWMAN state/timer transition. */
    qtest_writel(s, 0x4000a014, 0xff);
    g_assert_cmphex(qtest_readl(s, 0x40100038), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40100088), ==, 0);
    qtest_writel(s, 0x40022000, 1u << 20);
    qtest_writel(s, 0x4000a004, 0x71384296); /* Held-reset write discarded. */
    qtest_writel(s, 0x40023000, 1u << 20);
    for (unsigned i = 0; i < G_N_ELEMENTS(reset); i++) {
        g_assert_cmphex(qtest_readl(s, 0x40008000 + i * 4), ==, reset[i]);
    }
    qtest_quit(s);
}

static void test_syscfg_gate(void)
{
    QTestState *s = qtest_init("-machine rp2350-i2c-native-fixture");
    uint32_t done;

    qtest_writel(s, 0x40023000, (1u << 20) | (1u << 21));
    qtest_writel(s, 0x40008004, 0x92854b13);
    done = qtest_readl(s, 0x40020008);
    for (unsigned alias = 0; alias < 3; alias++) {
        uint32_t close[] = { 0x400100b0, 0x400110b0, 0x400130b0 };
        uint32_t open[] = { 0x400100b0, 0x400110b0, 0x400120b0 };

        qtest_writel(s, close[alias], alias ? 0x4000 : 0x7fffbfff);
        g_assert_cmpuint(clock_period(s, "/machine/syscfg/clk"), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x40020008), ==, done & ~(1u << 20));
        qtest_writel(s, 0x40008004, 0);
        qtest_writel(s, 0x70000000, 0x40008004);
        qtest_writel(s, 0x70000008, 2); /* CPU0, Secure privileged. */
        qtest_writel(s, 0x7000000c, 0);
        g_assert_cmphex(qtest_readl(s, 0x7000000c), ==, 2); /* Decode error. */
        qtest_writel(s, open[alias], alias ? 0x4000 : 0x7fffffff);
        g_assert_cmpuint(clock_period(s, "/machine/syscfg/clk"), ==,
                         clock_period(s, "/machine/clocks/sys"));
        g_assert_cmphex(qtest_readl(s, 0x40020008), ==, done);
        g_assert_cmphex(qtest_readl(s, 0x40008004), ==, 0x92854b13);
    }
    /* Reset must work even while its destination is gated. */
    qtest_writel(s, 0x400130b0, 0x4000);
    qtest_writel(s, 0x40022000, 1u << 20);
    qtest_writel(s, 0x40023000, 1u << 20);
    qtest_writel(s, 0x400120b0, 0x4000);
    g_assert_cmphex(qtest_readl(s, 0x40008004), ==, 0);
    qtest_quit(s);
}

static void test_syscfg_policy(void)
{
    static const uint32_t expected[] = {
        0x1438e9c2, 0x864bf394, 0x967bfbd6, 0x82431214,
    };
    QTestState *s = qtest_init("-machine rp2350-i2c-native-fixture");

    qtest_writel(s, 0x40023000, (1u << 20) | 4);
    g_assert_cmphex(qtest_readl(s, 0x400600bc), ==, 0xb8);
    for (unsigned core = 0; core < 2; core++) {
        for (unsigned attr = 0; attr < 4; attr++) {
            for (unsigned alias = 0; alias < 4; alias++) {
                bool allowed = attr == 2;

                qtest_writel(s, 0x40008004, 0x92731a56);
                qtest_writel(s, 0x70000000, 0x40008004 + alias * 4096);
                qtest_writel(s, 0x70000008, attr | core * 8);
                qtest_writel(s, 0x7000000c, 0);
                g_assert_cmphex(qtest_readl(s, 0x7000000c), ==,
                                allowed ? 0 : 4);
                if (allowed) {
                    g_assert_cmphex(qtest_readl(s, 0x70000004), ==, 0x92731a56);
                }
                qtest_writel(s, 0x70000004, 0x1438e9c2);
                qtest_writel(s, 0x7000000c, 1);
                g_assert_cmphex(qtest_readl(s, 0x7000000c), ==,
                                allowed ? 0 : 4);
                g_assert_cmphex(qtest_readl(s, 0x40008004), ==,
                                allowed ? expected[alias] : 0x92731a56);
            }
        }
    }
    /* Source masks must distinguish the two CPUs, not just their contexts. */
    qtest_writel(s, 0x400600bc, 0xacce0018); /* CPU0 SP only. */
    for (unsigned core = 0; core < 2; core++) {
        qtest_writel(s, 0x70000000, 0x40008004);
        qtest_writel(s, 0x70000008, 2 | core * 8);
        qtest_writel(s, 0x7000000c, 0);
        g_assert_cmphex(qtest_readl(s, 0x7000000c), ==, core ? 4 : 0);
    }
    /* Opening context bits really admits CPU NSU, not a fixed SP filter. */
    qtest_writel(s, 0x400600bc, 0xacce00ff);
    qtest_writel(s, 0x70000008, 9); /* CPU1 NSU. */
    qtest_writel(s, 0x7000000c, 0);
    g_assert_cmphex(qtest_readl(s, 0x7000000c), ==, 0);
    /* Real DMA accesses through its policy port, including SET alias writes. */
    for (unsigned allow = 0; allow < 2; allow++) {
        for (unsigned write = 0; write < 2; write++) {
            qtest_writel(s, 0x40022000, 4);
            qtest_writel(s, 0x40023000, 4);
            qtest_writel(s, 0x400600bc, allow ? 0xacce00fc : 0xacce00b8);
            qtest_writel(s, 0x40008004, 0x13579246);
            qtest_writel(s, 0x20004000, 0x84216839);
            qtest_writel(s, 0x50000000, write ? 0x20004000 : 0x40008004);
            qtest_writel(s, 0x50000004, write ? 0x4000a004 : 0x20004000);
            qtest_writel(s, 0x50000008, 1);
            qtest_writel(s, 0x5000000c, 0x007e0009);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, write ? 0x40008004 : 0x20004000),
                            ==, write ? (allow ? 0x9777fa7f : 0x13579246) :
                                         (allow ? 0x13579246 : 0x84216839));
            g_assert_cmphex(qtest_readl(s, 0x5000000c) & 0x60000000, ==,
                            allow ? 0 : write ? 0x20000000 : 0x40000000);
        }
    }
    qtest_quit(s);
}

static void test_sysinfo_identity(const void *profile)
{
    bool a2 = !strcmp(profile, "a2");
    QTestState *s = qtest_initf("-machine rp2350,silicon-profile=%s",
                              (const char *)profile);

    /* Release8 C.1/Table1425 plus values read from A2. PLATFORM 2 is the documented
     * ASIC value; the A2 chip read 0, which the datasheet does not explain.
     * No ROM is supplied: identity must follow selection, not ROM contents.
     */
    for (unsigned reset = 0; reset < 2; reset++) {
        /* Datasheet 3.7.5 (p169) and Table206 identify the M33 r1p0
         * independently of SIO core number, SYSINFO or silicon profile.
         */
        for (unsigned core = 0; core < 2; core++) {
            g_autofree char *path = g_strdup_printf("/machine/core%u/cpu", core);
            QDict *response = qtest_qmp(s,
                "{'execute':'qom-get','arguments':{'path':%s,'property':'midr'}}",
                path);

            g_assert(qdict_haskey(response, "return"));
            g_assert_cmphex(qdict_get_int(response, "return"), ==,
                            0x411fd210);
            qobject_unref(response);
        }
        /* Section8.1.1: only A3+ resets SYS to AUX/ROSC. Equivalent output
         * frequencies cannot discriminate an incorrectly selected source.
         */
        g_assert_cmphex(qtest_readl(s, 0x4001003c) & 0xe1, ==, a2 ? 0 : 0x41);
        g_assert_cmphex(qtest_readl(s, 0x40010044) & 3, ==, a2 ? 1 : 2);
        qtest_writel(s, 0x40023000, 0x00200004);
        for (unsigned alias = 0; alias < 4; alias++) {
            uint32_t base = 0x40000000 + alias * 4096;

            g_assert_cmphex(qtest_readl(s, base), ==,
                            a2 ? 0x20004927 : 0x30004927);
            g_assert_cmphex(qtest_readl(s, base + 4), ==, 1);
            g_assert_cmphex(qtest_readl(s, base + 8), ==, 2);
            qtest_writel(s, base, 0x9b7135e8);
            g_assert_cmphex(qtest_readl(s, base), ==,
                            a2 ? 0x20004927 : 0x30004927);
            qtest_writel(s, base + 0x14, 0x9b7135e8);
            /* Real DMA distinguishes unsupported A4 GITREF from a zero
             * register or accidental shared A2 value. Reset clears errors.
             */
            qtest_writel(s, 0x40022000, 4);
            qtest_writel(s, 0x40023000, 4);
            qtest_writel(s, 0x20004000, 0x83e16b29);
            qtest_writel(s, 0x50000000, base + 0x14);
            qtest_writel(s, 0x50000004, 0x20004000);
            qtest_writel(s, 0x50000008, 1);
            qtest_writel(s, 0x5000000c, 0x007e0009);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, 0x20004000), ==,
                            a2 ? 0x5a09d5a2 : 0x83e16b29);
            g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                            a2 ? 0x007e0009 : 0xc07e0009);
        }
        uint64_t period = clock_period(s, "/machine/core0/cpuclk");

        qtest_writel(s, 0x40010034, 0x20000);
        g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==,
                         period * (a2 ? 2 : 1));
        qtest_writel(s, 0x40010040, 0x20000);
        g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==,
                         period * (a2 ? 4 : 2));
        qtest_system_reset(s);
    }
    qtest_quit(s);
}

static void test_reset_requests(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    g_assert_cmphex(qtest_readl(s, 0x40060064), ==, 0xfc);
    g_assert_cmphex(qtest_readl(s, 0x40020000), ==, 0x1fffffff);
    g_assert_cmphex(qtest_readl(s, 0x40020008), ==, 0);
    qtest_writel(s, 0x40023000, 0x02220000);
    g_assert_cmphex(qtest_readl(s, 0x40020000), ==, 0x1dddffff);
    g_assert_cmphex(qtest_readl(s, 0x40020008), ==, 0x02220000);
    g_assert_cmphex(qtest_readl(s, 0x40000000), ==, 0x30004927);
    g_assert_cmphex(qtest_readl(s, 0x40000004), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x40000008), ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x40060060), ==, 0xff);
    qtest_writel(s, 0x40060060, 0xacce00b8);
    qtest_writel(s, 0x40021000, 0x00220000);
    g_assert_cmphex(qtest_readl(s, 0x40023000), ==, 0x1dffffff);
    g_assert_cmphex(qtest_readl(s, 0x40021008), ==, 0x02000000);
    qtest_writel(s, 0x40022000, 0x02000000);
    g_assert_cmphex(qtest_readl(s, 0x40021000), ==, 0x1fffffff);
    qtest_writel(s, 0x40020000, 0xfdddffff);
    g_assert_cmphex(qtest_readl(s, 0x40020000), ==, 0x1dddffff);
    qtest_writel(s, 0x40060064, 0xacce00f8);
    qtest_writel(s, 0x40060008, 0xacce0001);
    g_assert_cmphex(qtest_readl(s, 0x40060064), ==, 0xfc);
    g_assert_cmphex(qtest_readl(s, 0x40060060), ==, 0xff);
    /* CFGRESET resets permissions, not the peripheral RESET requests. */
    g_assert_cmphex(qtest_readl(s, 0x40020000), ==, 0x1dddffff);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x40020000), ==, 0x1fffffff);
    g_assert_cmphex(qtest_readl(s, 0x40020008), ==, 0);
    qtest_quit(s);
}

static void test_sha256(void)
{
    /* NIST's 56-byte/two-block SHA-256 example, not device-derived output. */
    static const char message[] =
        "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    static const uint32_t digest[8] = {
        0x248d6a61, 0xd20638b8, 0xe5c02693, 0x0c3e6039,
        0xa33ce459, 0x64ff2167, 0xf6ecedd4, 0x19db06c1,
    };
    uint8_t padded[128] = {};
    QTestState *s = qtest_init("-machine rp2350");
    unsigned width, swap, block, i;

    memcpy(padded, message, sizeof(message) - 1);
    padded[56] = 0x80;
    stq_be_p(padded + 120, 56 * 8);
    qtest_writel(s, 0x40023000, 0x00020000);
    g_assert_cmphex(qtest_readl(s, 0x400600b8), ==, 0xf8);
    g_assert_cmphex(qtest_readl(s, 0x400f8000), ==, 0x1206);
    for (width = 1; width <= 4; width *= 2) {
        for (swap = 0; swap < 2; swap++) {
            uint32_t control = 0x200 | (swap ? 0x1000 : 0);
            uint8_t input[128];

            memcpy(input, padded, sizeof(input));
            if (!swap) {
                for (i = 0; i < sizeof(input); i += 4) {
                    stl_le_p(input + i, ldl_be_p(padded + i));
                }
            }
            qtest_writel(s, 0x400f8000, control | 1);
            g_assert_cmphex(qtest_readl(s, 0x400f8008), ==, 0x6a09e667);
            for (block = 0; block < 2; block++) {
                for (i = block * 64; i < (block + 1) * 64; i += width) {
                    if (width == 1) {
                        qtest_writeb(s, 0x400f8004, input[i]);
                    } else if (width == 2) {
                        qtest_writew(s, 0x400f8004, lduw_le_p(input + i));
                    } else {
                        qtest_writel(s, 0x400f8004, ldl_le_p(input + i));
                    }
                    g_assert_cmphex(qtest_readl(s, 0x400f8000) & 4, ==, 0);
                }
                g_assert_cmphex(qtest_readl(s, 0x400f8000) & 6, ==, 0);
                qtest_writel(s, 0x400f8004, 0xdeadbeef); /* Busy: discarded. */
                g_assert_cmphex(qtest_readl(s, 0x400f8000) & 0x10, ==, 0x10);
                qtest_clock_step(s, 100000);
                g_assert_cmphex(qtest_readl(s, 0x400f8000) & 0x16, ==, 0x16);
                qtest_writel(s, 0x400f8000, control | 0x10);
                g_assert_cmphex(qtest_readl(s, 0x400f8000), ==, control | 6);
            }
            for (i = 0; i < 8; i++) {
                g_assert_cmphex(qtest_readl(s, 0x400f8008 + i * 4), ==, digest[i]);
            }
        }
    }
    /*
     * Width may change at a word boundary, as the A4 ROM's sb_sha256_finish
     * writes padding as bytes and the length as words.
     */
    qtest_writel(s, 0x400f8000, 0x1201);
    for (block = 0; block < 2; block++) {
        for (i = block * 64; i < (block + 1) * 64; i += 4) {
            if ((i / 4) & 1) {
                qtest_writel(s, 0x400f8004, ldl_le_p(padded + i));
            } else {
                for (width = 0; width < 4; width++) {
                    qtest_writeb(s, 0x400f8004, padded[i + width]);
                    if (width == 0) {
                        /* Within a word, a wider write is still refused. */
                        qtest_writel(s, 0x400f8004, 0xdeadbeef);
                    }
                }
            }
        }
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, 0x400f8000) & 0x16, ==, 0x06);
    }
    for (i = 0; i < 8; i++) {
        g_assert_cmphex(qtest_readl(s, 0x400f8008 + i * 4), ==, digest[i]);
    }
    /* Reset assertion cancels pending work and clears the chaining state. */
    for (i = 0; i < 16; i++) {
        qtest_writel(s, 0x400f8004, 0x12345678 + i);
    }
    g_assert_cmphex(qtest_readl(s, 0x400f8000) & 6, ==, 0);
    qtest_writel(s, 0x40022000, 0x20000);
    qtest_writel(s, 0x40023000, 0x20000);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x400f8008), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400f8000), ==, 0x1206);
    qtest_quit(s);
}

static void test_sha_wake_gate(gconstpointer profile)
{
    /* FIPS180-4 SHA256("abc"); 57 cycles is the existing scheduling model,
     * not a silicon latency oracle. No MMIO access while SHA is gated. */
    static const uint32_t digest[] = {
        0xba7816bf, 0x8f01cfea, 0x414140de, 0x5dae2223,
        0xb00361a3, 0x96177a9c, 0xb410ff61, 0xf20015ad,
    };
    static const uint32_t close[] = { 0x400100ac, 0x400110ac, 0x400130ac };
    static const uint32_t open[] = { 0x400100ac, 0x400110ac, 0x400120ac };
    QTestState *s = qtest_initf("-machine rp2350,silicon-profile=%s",
                               (const char *)profile);

    qtest_writel(s, 0x40023000, 0x20004); /* SHA and DMA. */
    for (unsigned phase = 0; phase < G_N_ELEMENTS(close); phase++) {
        uint64_t period = clock_period(s, "/machine/clocks/sys");

        qtest_writel(s, 0x400f8000, 0x201);
        for (unsigned i = 0; i < 16; i++) {
            qtest_writel(s, 0x400f8004,
                         i == 0 ? 0x61626380 : i == 15 ? 24 : 0);
        }
        qtest_clock_step(s, (period * 17 >> 32) + 1);
        g_assert_cmphex(qtest_readl(s, 0x400f8000) & 6, ==, 0);
        qtest_writel(s, close[phase], phase ? 0x40000000 : 0xbfffffff);
        /* A functional peer still completes actual DMA work while SHA stops. */
        qtest_writel(s, 0x20080000, 0x93b624df);
        qtest_writel(s, 0x20081000, 0x6d9142e7);
        qtest_writel(s, 0x50000000, 0x20080000);
        qtest_writel(s, 0x50000004, 0x20081000);
        qtest_writel(s, 0x50000008, 1);
        qtest_writel(s, 0x5000000c, 0x007e0059);
        qtest_clock_step(s, 100000);
        g_assert_cmphex(qtest_readl(s, 0x20081000), ==, 0x93b624df);
        g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 0);
        g_assert_cmpuint(clock_period(s, "/machine/dma/clk"), ==, period);
        g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, period);
        g_assert_cmpuint(clock_period(s, "/machine/core1/cpuclk"), ==, period);
        /* Mixed unsupported neighbor + reopen rejects without mutation. */
        qtest_writel(s, 0x400110ac, 0x60000000);
        qtest_writel(s, 0x40010040, 0x20000); /* Double period while stopped. */
        qtest_clock_step(s, 100000);
        qtest_writel(s, open[phase], phase ? 0x40000000 : 0xffffffff);
        /* Neither complete-during-gate nor restart-from57 can pass these
         * asymmetric before/after checks around the remaining40 cycles. */
        g_assert_cmphex(qtest_readl(s, 0x400f8000) & 6, ==, 0);
        g_assert_cmpuint(clock_period(s, "/machine/clocks/sys-sha"), ==, period * 2);
        qtest_clock_step(s, (period * 2 * 39 >> 32));
        g_assert_cmphex(qtest_readl(s, 0x400f8000) & 6, ==, 0);
        qtest_clock_step(s, (period * 2 * 2 >> 32) + 1);
        g_assert_cmphex(qtest_readl(s, 0x400f8000) & 6, ==, 6);
        for (unsigned i = 0; i < G_N_ELEMENTS(digest); i++) {
            g_assert_cmphex(qtest_readl(s, 0x400f8008 + i * 4), ==, digest[i]);
        }
        qtest_writel(s, 0x40010040, 0x10000);
    }
    /* Twenty sub-cycle runs must retain fractional progress. Nothing reads
     * SHA between clock changes, so PreUpdate must account unobserved time. */
    qtest_writel(s, 0x40010040, 0x1000000);
    qtest_writel(s, 0x400130ac, 0x80); /* Preserve an independently closed peer. */
    uint64_t slow = clock_period(s, "/machine/clocks/sys");
    uint64_t half_ns = slow >> 33;
    uint64_t full_ns = (slow * 57 >> 32) + 1;

    qtest_writel(s, 0x400f8000, 0x201);
    for (unsigned i = 0; i < 16; i++) {
        qtest_writel(s, 0x400f8004, i == 0 ? 0x61626380 : i == 15 ? 24 : 0);
    }
    for (unsigned i = 0; i < 20; i++) {
        qtest_clock_step(s, half_ns);
        qtest_writel(s, 0x400130ac, 0x40000000);
        qtest_clock_step(s, 100000);
        qtest_writel(s, 0x400120ac, 0x40000000);
    }
    qtest_clock_step(s, full_ns - 20 * half_ns - 1);
    g_assert_cmphex(qtest_readl(s, 0x400f8000) & 6, ==, 0);
    qtest_clock_step(s, 2);
    g_assert_cmphex(qtest_readl(s, 0x400f8000) & 6, ==, 6);
    for (unsigned i = 0; i < G_N_ELEMENTS(digest); i++) {
        g_assert_cmphex(qtest_readl(s, 0x400f8008 + i * 4), ==, digest[i]);
    }
    g_assert_cmpuint(clock_period(s, "/machine/dma/clk"), ==, 0);
    for (unsigned alias = 0; alias < 4; alias++) {
        g_assert_cmphex(qtest_readl(s, 0x400100ac + alias * 4096), ==, 0xffffff7f);
    }
    qtest_writel(s, 0x400120ac, 0x80);
    qtest_writel(s, 0x40010040, 0x10000);
    /* Reset a gated pending operation, then reopen: no stale compression. */
    qtest_writel(s, 0x400f8000, 0x201);
    for (unsigned i = 0; i < 16; i++) {
        qtest_writel(s, 0x400f8004, 0x93e5c72a + i);
    }
    qtest_writel(s, 0x400130ac, 0x40000000);
    qtest_writel(s, 0x40022000, 0x20000);
    qtest_writel(s, 0x400120ac, 0x40000000);
    qtest_writel(s, 0x40023000, 0x20000);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x400f8000), ==, 0x1206);
    for (unsigned i = 0; i < G_N_ELEMENTS(digest); i++) {
        g_assert_cmphex(qtest_readl(s, 0x400f8008 + i * 4), ==, 0);
    }
    qtest_writel(s, 0x400130ac, 0x40000080);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x400100ac), ==, 0xffffffff);
    g_assert_cmpuint(clock_period(s, "/machine/clocks/sys-sha"), ==,
                     clock_period(s, "/machine/clocks/sys"));
    g_assert_cmpuint(clock_period(s, "/machine/dma/clk"), ==,
                     clock_period(s, "/machine/clocks/sys"));
    qtest_quit(s);
}

static void test_trng_raw(void)
{
    QTestState *s = qtest_init("-machine rp2350 -seed 0x2350");
    uint32_t first[6], again[6];
    unsigned i, trial;

    qtest_writel(s, 0x40023000, 0x02000000);
    g_assert_cmphex(qtest_readl(s, 0x400600b4), ==, 0xb8);
    g_assert_cmphex(qtest_readl(s, 0x400f0130), ==, 0xffff);
    g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
    qtest_writel(s, 0x400f0130, 0);
    qtest_writel(s, 0x400f0138, 0xff);
    qtest_writel(s, 0x400f012c, 0xff);
    g_assert_cmphex(qtest_readl(s, 0x400f01b8), ==, 3);
    g_assert_cmphex(qtest_readl(s, 0x400f0114), ==, 0);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x400f01b8), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x400f0104), ==, 1);
    for (i = 0; i < 5; i++) {
        first[i] = qtest_readl(s, 0x400f0114 + i * 4);
    }
    g_assert_cmphex(qtest_readl(s, 0x400f0114), ==, first[0]);
    qtest_writel(s, 0x400f0108, 0xff);
    g_assert_cmphex(qtest_readl(s, 0x400f0104), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 1);
    first[5] = qtest_readl(s, 0x400f0128); /* Consume all six and resample. */
    g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400f01b8), ==, 3);
    for (i = 0; i < 5; i++) {
        g_assert_cmphex(qtest_readl(s, 0x400f0114 + i * 4), ==, 0);
    }
    qtest_writel(s, 0x400f012c, 0);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
    qtest_writel(s, 0x400f010c, 0xff);
    g_assert_cmphex(qtest_readl(s, 0x400f010c), ==, 3);
    qtest_writel(s, 0x400f0140, 1);
    g_assert_cmphex(qtest_readl(s, 0x400f0140), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400f0130), ==, 0xffff);
    g_assert_cmphex(qtest_readl(s, 0x400f0138), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400f012c), ==, 0);
    qtest_quit(s);
    /* The same explicit seed reproduces; a different seed is not constant. */
    for (trial = 0; trial < 2; trial++) {
        s = qtest_initf("-machine rp2350 -seed %u", 0x2350 + trial);
        qtest_writel(s, 0x40023000, 0x02000000);
        qtest_writel(s, 0x400f0130, 0);
        qtest_writel(s, 0x400f0138, 0xe);
        qtest_writel(s, 0x400f012c, 1);
        qtest_clock_step(s, 100000);
        for (i = 0; i < 6; i++) {
            again[i] = qtest_readl(s, 0x400f0114 + i * 4);
        }
        if (trial == 0) {
            g_assert_cmpmem(first, sizeof(first), again, sizeof(again));
        } else {
            g_assert_cmpint(memcmp(first, again, sizeof(first)), !=, 0);
        }
        qtest_quit(s);
    }
}

static void test_trng_wake_gate(gconstpointer profile)
{
    static const uint32_t close[] = { 0x400100b0, 0x400110b0, 0x400130b0 };
    static const uint32_t open[] = { 0x400100b0, 0x400110b0, 0x400120b0 };

    /* SYS-clock sampling, not the asynchronous internal ROSC. The existing
     * 192*(sample_count+1)+43 delay is only an emulator scheduling model. */
    for (unsigned phase = 0; phase < G_N_ELEMENTS(close); phase++) {
        QTestState *s = qtest_initf("-machine rp2350,silicon-profile=%s"
                                    " -seed 0x2350", (const char *)profile);
        uint64_t period = clock_period(s, "/machine/clocks/sys");
        uint32_t actual[6], reference[6];

        qtest_writel(s, 0x40023000, 0x2020000); /* TRNG and SHA. */
        qtest_writel(s, 0x400f0130, 17); /* Existing model:3499 cycles. */
        qtest_writel(s, 0x400f0138, 0xe);
        qtest_writel(s, 0x400f012c, 1);
        qtest_clock_step(s, (period * 1234 >> 32) + 1);
        g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
        qtest_writel(s, close[phase], phase ? 0x200000 : 0x7fdfffff);
        /* SHA really compresses while TRNG's digital sampling is stopped. */
        qtest_writel(s, 0x400f8000, 0x201);
        for (unsigned i = 0; i < 16; i++) {
            qtest_writel(s, 0x400f8004, i == 0 ? 0x61626380 : i == 15 ? 24 : 0);
        }
        qtest_clock_step(s, 10000000);
        g_assert_cmphex(qtest_readl(s, 0x400f8000) & 6, ==, 6);
        g_assert_cmphex(qtest_readl(s, 0x400f8008), ==, 0xba7816bf);
        g_assert_cmphex(qtest_readl(s, 0x400f8024), ==, 0xf20015ad);
        g_assert_cmpuint(clock_period(s, "/machine/clocks/sys-sha"), ==, period);
        g_assert_cmpuint(clock_period(s, "/machine/dma/clk"), ==, period);
        g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, period);
        g_assert_cmpuint(clock_period(s, "/machine/core1/cpuclk"), ==, period);
        qtest_writel(s, 0x400110b0, 0x300000); /* Unsupported TIMER1 + reopen. */
        qtest_writel(s, 0x40010040, 0x20000);
        qtest_clock_step(s, 10000000);
        qtest_writel(s, open[phase], phase ? 0x200000 : 0x7fffffff);
        /* Read TRNG only after ungating; no gated-MMIO response oracle. */
        g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400f01b8), ==, 3);
        g_assert_cmphex(qtest_readl(s, 0x400f0130), ==, 17);
        g_assert_cmphex(qtest_readl(s, 0x400f0138), ==, 0xe);
        g_assert_cmphex(qtest_readl(s, 0x400f012c), ==, 1);
        qtest_clock_step(s, (period * 2 * 2264 >> 32));
        g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
        qtest_clock_step(s, (period * 2 * 2 >> 32) + 1);
        g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 1);
        g_assert_cmphex(qtest_readl(s, 0x400f0104), ==, 1);
        qtest_writel(s, 0x400130b0, 0x200000); /* Retain an already valid block. */
        qtest_clock_step(s, 10000000);
        qtest_writel(s, 0x400120b0, 0x200000);
        g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 1);
        for (unsigned i = 0; i < 6; i++) {
            actual[i] = qtest_readl(s, 0x400f0114 + i * 4);
        }
        qtest_writel(s, 0x400f012c, 0);
        qtest_quit(s);

        /* Same explicit seed without gating preserves the same first block.
         * This is a deterministic fixture control, never entropy quality. */
        s = qtest_initf("-machine rp2350,silicon-profile=%s"
                         " -seed 0x2350", (const char *)profile);
        qtest_writel(s, 0x40023000, 0x2000000);
        qtest_writel(s, 0x400f0130, 17);
        qtest_writel(s, 0x400f0138, 0xe);
        qtest_writel(s, 0x400f012c, 1);
        qtest_clock_step(s, 10000000);
        for (unsigned i = 0; i < 6; i++) {
            reference[i] = qtest_readl(s, 0x400f0114 + i * 4);
        }
        g_assert_cmpmem(actual, sizeof(actual), reference, sizeof(reference));
        /* Full32-bit sample count must not wrap the pending-work budget. */
        qtest_writel(s, 0x400f0130, UINT32_MAX);
        qtest_writel(s, 0x400130b0, 0x200000);
        qtest_clock_step(s, 10000000);
        qtest_writel(s, 0x400120b0, 0x200000);
        qtest_clock_step(s, 10000000);
        g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400f01b8), ==, 3);
        /* Peripheral reset while stopped cancels, not resumes, this work. */
        qtest_writel(s, 0x400130b0, 0x200000);
        qtest_writel(s, 0x40022000, 0x2000000);
        qtest_writel(s, 0x400120b0, 0x200000);
        qtest_writel(s, 0x40023000, 0x2000000);
        qtest_clock_step(s, 10000000);
        g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400f012c), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400f01b8), ==, 0);
        if (phase == 0) {
            /* Fresh generation after reset; twenty sub-cycle runs must not
             * lose fractional sampling progress or count gated elapsed time. */
            qtest_writel(s, 0x40010040, 0x1000000);
            uint64_t slow = clock_period(s, "/machine/clocks/sys");
            uint64_t half_ns = slow >> 33;
            uint64_t full_ns = (slow * 3499 >> 32) + 1;

            qtest_writel(s, 0x400f0130, 17);
            qtest_writel(s, 0x400f0138, 0xe);
            qtest_writel(s, 0x400f012c, 1);
            for (unsigned i = 0; i < 20; i++) {
                qtest_clock_step(s, half_ns);
                qtest_writel(s, 0x400130b0, 0x200000);
                qtest_clock_step(s, 10000000);
                qtest_writel(s, 0x400120b0, 0x200000);
            }
            qtest_clock_step(s, full_ns - 20 * half_ns - 1);
            g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
            qtest_clock_step(s, 2);
            g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 1);
        }
        qtest_writel(s, 0x400130b0, 0x200000);
        qtest_system_reset(s);
        g_assert_cmphex(qtest_readl(s, 0x400100b0), ==, 0x7fffffff);
        qtest_quit(s);
    }
}

static void test_trng_held(void)
{
    QTestState *s = qtest_init("-machine rp2350,silicon-profile=a2");
    const uint32_t window[] = { 0xf, 0, 0, 0 }; /* IMR, ISR, ICR, CONFIG. */

    /* A2 measurement: IMR-window access while TRNG is held in RESETS does
     * not fault, reads reset values, and an IMR=3 write is not visible while
     * held or after release. DMA is granted explicitly to observe bus errors;
     * the measured caller was a Secure privileged CPU. */
    qtest_writel(s, 0x400600b4, 0xacce00fc);
    g_assert_cmphex(qtest_readl(s, 0x40020000) & 0x2000000, ==, 0x2000000);
    for (unsigned n = 0; n < G_N_ELEMENTS(window); n++) {
        bootram_dma_word(s, 0, 0x400f0100 + 4 * n, false, window[n], true);
    }
    bootram_dma_word(s, 0, 0x400f0100, true, 3, true);
    bootram_dma_word(s, 0, 0x400f0100, false, 0xf, true);
    bootram_dma_word(s, 0, 0x400f012c, true, 1, true);
    qtest_writel(s, 0x40023000, 0x2000000);
    g_assert_cmphex(qtest_readl(s, 0x400f0100), ==, 0xf);
    g_assert_cmphex(qtest_readl(s, 0x400f012c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400f01b8), ==, 0);
    /* Released: DEBUG_EN_INPUT accepts an all-ones write and reads 0 with
     * no bus error, as the measured CPU accesses did. */
    bootram_dma_word(s, 0, 0x400f01b4, true, UINT32_MAX, true);
    bootram_dma_word(s, 0, 0x400f01b4, false, 0, true);
    qtest_quit(s);
}

static void test_trng_generation_time(void)
{
    /* A2 measurement at SAMPLE_CNT1 100: bypass (DEBUG 0xe) VALID within
     * 19,419 cycles; all checks on (DEBUG 0) 77,829 and 61,997 cycles. The
     * model keeps 192*(S+1)+43 for bypass and quadruples the sampling term
     * when the von Neumann stage (bit1) is enabled: 77,611 cycles. Which bit
     * owns the slowdown is extrapolated; only 0 and 0xe were measured. */
    const struct { uint32_t debug, cycles; } cases[] = {
        { 0xe, 19435 }, { 0, 77611 }, { 0x2, 19435 }, { 0xc, 77611 },
    };

    for (unsigned i = 0; i < G_N_ELEMENTS(cases); i++) {
        QTestState *s = qtest_init("-machine rp2350 -seed 0x2350");
        uint64_t period = clock_period(s, "/machine/clocks/sys");

        qtest_writel(s, 0x40023000, 0x2000000);
        qtest_writel(s, 0x400f0130, 100);
        qtest_writel(s, 0x400f0138, cases[i].debug);
        qtest_writel(s, 0x400f012c, 1);
        qtest_clock_step(s, period * (cases[i].cycles - 1) >> 32);
        g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x400f01b8), ==, 3);
        qtest_clock_step(s, (period * 2 >> 32) + 1);
        g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 1);
        g_assert_cmphex(qtest_readl(s, 0x400f01b8), ==, 0);
        qtest_quit(s);
    }
    /* The largest checked candidate (768 * 2^32 cycles) must not wrap the
     * pending-work budget into an early sample. */
    QTestState *s = qtest_init("-machine rp2350 -seed 0x2350");

    qtest_writel(s, 0x40023000, 0x2000000);
    qtest_writel(s, 0x400f0130, UINT32_MAX);
    qtest_writel(s, 0x400f012c, 1);
    qtest_clock_step(s, 1000000);
    g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400f01b8), ==, 3);
    qtest_quit(s);
}

static void test_trng_deadline_horizon(void)
{
    QTestState *s = qtest_init("-machine rp2350 -seed 0x2350");

    /* A finite host-time boundary, not elapsed silicon time. The collection
     * needs3499 cycles, longer than the remaining1000ns virtual horizon. */
    qtest_clock_set(s, INT64_MAX - 1000);
    qtest_writel(s, 0x40023000, 0x2000000);
    qtest_writel(s, 0x400f0130, 17);
    qtest_writel(s, 0x400f0138, 0xe);
    qtest_writel(s, 0x400f012c, 1);
    qtest_clock_set(s, INT64_MAX);
    g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400f01b8), ==, 3);
    qtest_writel(s, 0x400130b0, 0x200000);
    qtest_writel(s, 0x400120b0, 0x200000);
    g_assert_cmphex(qtest_readl(s, 0x400f0110), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400f01b8), ==, 3);
    qtest_quit(s);
}

static void pio_force(QTestState *s, uint32_t base, unsigned sm, uint16_t insn)
{
    qtest_writel(s, base + 0xd8 + 24 * sm, insn);
    qtest_clock_step(s, 1000);
}

static void test_pio_native_wiring(gconstpointer profile)
{
    QTestState *s = qtest_initf("-machine rp2350,"
                               "silicon-profile=%s,digital-inputs=0x96a51c37",
                               (const char *)profile);
    uint64_t period = clock_period(s, "/machine/clocks/sys");

    qtest_irq_intercept_in(s, "/machine/core0");
    qtest_writel(s, 0x40023000, 0x3844); /* BANK0, all PIOs, DMA. */
    for (unsigned i = 0; i < 3; i++) {
        uint32_t base = 0x50200000 + 0x100000 * i;
        uint32_t bit = 1u << (18 + i);
        g_autofree char *path = g_strdup_printf("/machine/clocks/sys-pio%u", i);

        g_assert_cmphex(qtest_readl(s, 0x4006004c + 4 * i), ==, 0xfc);
        g_assert_cmphex(qtest_readl(s, base + 0x44), ==, 0x10200404);
        g_assert_cmpuint(clock_period(s, path), ==, period);
        /* All eight aperture views have one underlying register bank. */
        qtest_writel(s, base + 0xc8, 0x10000);
        qtest_writel(s, base + 0x20c8, 0x40000);
        g_assert_cmphex(qtest_readl(s, base + 0x70c8), ==, 0x50000);
        qtest_writel(s, base + 0x30c8, 0x40000);
        qtest_writel(s, base + 0xdc, 1u << 26); /* SET_COUNT=1, SET_BASE=0 */
        pio_force(s, base, 0, 0xe001); /* SET PINS,1 */
        pio_force(s, base, 0, 0xe081); /* SET PINDIRS,1 */
        qtest_writel(s, 0x40028004, 6 + i);
        g_assert_cmphex(qtest_readl(s, 0x40028000) & 0x2200, ==, 0x2200);
        /* Gate queues forced work; siblings and shared SYS stay live. */
        qtest_writel(s, 0x400130ac, bit);
        qtest_writel(s, base + 0xd8, 0xe000);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, base + 0x3c) & 1, ==, 1);
        g_assert_cmpuint(clock_period(s, path), ==, 0);
        g_assert_cmpuint(clock_period(s, "/machine/clocks/sys"), ==, period);
        pio_force(s, 0x50200000 + 0x100000 * ((i + 1) % 3), 0, 0xe021);
        qtest_writel(s, 0x400120ac, bit);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x3c) & 1, ==, 0);
        /* Each IRQ line reaches the native core0 input at its named number. */
        for (unsigned n = 0; n < 2; n++) {
            qtest_writel(s, base + 0x174 + n * 12, 0x100);
            g_assert_true(qtest_get_irq(s, 15 + 2 * i + n));
            qtest_writel(s, base + 0x174 + n * 12, 0);
            g_assert_false(qtest_get_irq(s, 15 + 2 * i + n));
        }
        /* GPIO_NSMASK change coerces a Secure-only selection to NULL. */
        qtest_writel(s, 0x4006000c, 1);
        g_assert_cmphex(qtest_readl(s, 0x40028004) & 31, ==, 31);
        qtest_writel(s, 0x40028004, 6 + i);
        g_assert_cmphex(qtest_readl(s, 0x40028004) & 31, ==, 31);
        qtest_writel(s, 0x4006004c + 4 * i, 0xacce00ff);
        qtest_writel(s, 0x40028004, 6 + i);
        g_assert_cmphex(qtest_readl(s, 0x40028004) & 31, ==, 6 + i);
        /* Nonsecure-accessible PIO sees only masked inputs, even when
         * sampling directly without function-selecting any GPIO. */
        qtest_writel(s, base + 0x38, UINT32_MAX); /* bypass synchronizers */
        pio_force(s, base, 0, 0x4000); /* IN PINS,32 */
        pio_force(s, base, 0, 0x8020); /* PUSH BLOCK */
        g_assert_cmphex(qtest_readl(s, base + 0x20), ==, 1);
        qtest_writel(s, 0x4006004c + 4 * i, 0xacce00fc);
        g_assert_cmphex(qtest_readl(s, 0x40028004) & 31, ==, 31);
        pio_force(s, base, 0, 0x4000);
        pio_force(s, base, 0, 0x8020);
        g_assert_cmphex(qtest_readl(s, base + 0x20), ==, 0x96a51c37);
        qtest_writel(s, 0x4006000c, 0);
        /* Persistent child reset holds, ignores forced work, and does not
         * reset a sibling's programmed divider. */
        uint32_t sibling = 0x50200000 + 0x100000 * ((i + 1) % 3);

        qtest_writel(s, sibling + 0xc8, 0x70000);
        qtest_writel(s, 0x40022000, 1u << (11 + i));
        qtest_writel(s, base + 0xd8, 0xe001);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x3c), ==, 0);
        g_assert_cmphex(qtest_readl(s, sibling + 0xc8), ==, 0x70000);
        g_assert_cmphex(qtest_readl(s, 0x40020008) & (1u << (11 + i)), ==, 0);
        qtest_writel(s, 0x40023000, 1u << (11 + i));
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, base + 0x3c), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x40020008) & (1u << (11 + i)), ==,
                        1u << (11 + i));
    }
    qtest_quit(s);
}

static void test_pio_native_dma(gconstpointer profile)
{
    /* Every real source/address/direction registration, with literal data.
     * One fresh process per transfer prevents retained producer
     * credits from being mistaken for reset recovery. */
    for (unsigned source = 0; source < 24; source++) {
        QTestState *s = qtest_initf("-machine rp2350,"
                                   "silicon-profile=%s", (const char *)profile);
        uint32_t base = 0x50200000 + 0x100000 * (source / 8);
        unsigned sm = source % 4;
        bool tx = source % 8 < 4;
        uint32_t ctrl = (source << 17) | 9;
        uint32_t value = 0xb62d84a1 ^ (source * 0x01010101);

        qtest_writel(s, 0x40023000, 0x3804);
        if (!tx) {
            qtest_writel(s, base + 0x10 + 4 * sm, value);
            pio_force(s, base, sm, 0x80a0); /* PULL BLOCK */
            pio_force(s, base, sm, 0xa0c7); /* MOV ISR,OSR */
            pio_force(s, base, sm, 0x8020); /* PUSH BLOCK */
            g_assert_cmphex(qtest_readl(s, base + 0xc), ==, 16u << (8 * sm));
        }
        qtest_writel(s, 0x20081000, value);
        qtest_writel(s, 0x20081004, 0x95e3a76c);
        qtest_writel(s, 0x50000000, tx ? 0x20081000 : base + 0x20 + 4 * sm);
        qtest_writel(s, 0x50000004, tx ? base + 0x10 + 4 * sm : 0x20081004);
        qtest_writel(s, 0x50000008, 1);
        qtest_writel(s, 0x5000000c, ctrl);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x50000008), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, ctrl);
        g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1);
        if (tx) {
            g_assert_cmphex((qtest_readl(s, base + 0xc) >> (8 * sm)) & 15, ==, 1);
            pio_force(s, base, sm, 0x80a0);
            pio_force(s, base, sm, 0xa0c7);
            pio_force(s, base, sm, 0x8020);
            g_assert_cmphex(qtest_readl(s, base + 0x20 + 4 * sm), ==, value);
        } else {
            g_assert_cmphex(qtest_readl(s, 0x20081004), ==, value);
            g_assert_cmphex(qtest_readl(s, base + 0xc), ==, 0);
        }
        qtest_quit(s);
    }
}

static void test_pio_native_policy(gconstpointer profile)
{
    static const struct {
        uint8_t access, level;
        bool disconnected, error;
    } tx[] = {
        { 0xfc, 3, false, false }, { 0xfc, 2, false, false },
        { 0xff, 1, false, false }, { 0xff, 0, false, false },
        { 0xfc, 1, true, false }, { 0xf8, 2, true, false },
        /* SU is above NSP's least permission, but exact SU MMIO is denied. */
        { 0xfa, 2, false, true }, { 0xbf, 3, false, true },
    };

    for (unsigned c = 0; c < G_N_ELEMENTS(tx); c++) {
        QTestState *s = qtest_initf("-machine rp2350,"
                                   "silicon-profile=%s", (const char *)profile);
        uint32_t ctrl = 9; /* TREQ0, PIO0 TX0, aligned word. */

        qtest_writel(s, 0x40023000, 0x3804);
        qtest_writel(s, 0x4006004c, 0xacce0000 | tx[c].access);
        qtest_writel(s, 0x20081000, 0xd23a51c7);
        qtest_writel(s, 0x50000480, tx[c].level);
        qtest_writel(s, 0x50000000, 0x20081000);
        qtest_writel(s, 0x50000004, 0x50200010);
        qtest_writel(s, 0x50000008, 1);
        qtest_writel(s, 0x5000000c, ctrl);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, ctrl |
                        (tx[c].disconnected ? 0x04000000 :
                         tx[c].error ? 0xa0000000 : 0));
        g_assert_cmphex(qtest_readl(s, 0x50000008), ==,
                        tx[c].disconnected || tx[c].error);
        g_assert_cmphex(qtest_readl(s, 0x5020000c), ==,
                        tx[c].disconnected || tx[c].error ? 0 : 1);
        g_assert_cmphex(qtest_readl(s, 0x20081000), ==, 0xd23a51c7);
        g_assert_cmphex(qtest_readl(s, 0x50000400), ==, !tx[c].disconnected);
        qtest_quit(s);
    }
    /* Endpoint MMIO denial on every alias leaves FIFO words untouched.
     * Permanent pacing is deliberately unbound, separating bus authorization
     * from the independent least-permission DREQ gate above. */
    for (unsigned i = 0; i < 3; i++) {
        for (unsigned alias = 0; alias < 8; alias++) {
            QTestState *s = qtest_initf("-machine rp2350,"
                                       "silicon-profile=%s",
                                       (const char *)profile);
            uint32_t base = 0x50200000 + 0x100000 * i;

            qtest_writel(s, 0x40023000, 0x3804);
            qtest_writel(s, base + 0x10, 0x6b9d42a7);
            pio_force(s, base, 0, 0x80a0);
            pio_force(s, base, 0, 0xa0c7);
            pio_force(s, base, 0, 0x8020);
            qtest_writel(s, 0x4006004c + 4 * i, 0xacce00bf); /* deny DMA */
            bootram_dma_word(s, 0, base + alias * 0x1000 + 0x20,
                              false, 0, false);
            g_assert_cmphex(qtest_readl(s, base + 0xc), ==, 0x10);
            g_assert_cmphex(qtest_readl(s, base + 0x20), ==, 0x6b9d42a7);
            qtest_quit(s);
        }
    }
    /* NS reset authority follows PIO policy and is not conferred by RESETS
     * endpoint access alone. Check actual request and programmed state. */
    for (unsigned i = 0; i < 3; i++) {
        for (unsigned ns = 0; ns < 2; ns++) {
            QTestState *s = qtest_initf("-machine rp2350,"
                                       "silicon-profile=%s",
                                       (const char *)profile);
            uint32_t base = 0x50200000 + 0x100000 * i;

            qtest_writel(s, 0x40023000, 0x3804);
            qtest_writel(s, 0x40060064, 0xacce00ff);
            qtest_writel(s, 0x4006004c + 4 * i, 0xacce00fc | (ns ? 3 : 0));
            qtest_writel(s, base + 0xc8, 0x90000);
            bootram_dma_word(s, 2, 0x40022000, true, 1u << (11 + i), true);
            g_assert_cmphex(qtest_readl(s, 0x40020000) & (1u << (11 + i)), ==,
                            ns ? 1u << (11 + i) : 0);
            g_assert_cmphex(qtest_readl(s, base + 0xc8), ==,
                            ns ? 0x10000 : 0x90000);
            qtest_quit(s);
        }
    }
}

static void test_otp_ecc_halfwords(gconstpointer profile)
{
    /*
     * Literal CHIPID lanes distinguish row selection from bus lane placement.
     * All four DMA attributes use the real checked peripheral address space.
     */
    static const uint16_t lanes[] = { 0x3210, 0x7654, 0xba98, 0xfedc };
    static const struct {
        uint32_t address;
        unsigned level;
        uint8_t access, lock;
        bool dctrl, write, error;
        uint16_t value;
    } controls[] = {
        { 0x401380aa, 3, 0xff, 0, true, false, false, 0 }, /* ROM LDRH */
        { 0x40138002, 3, 0xbf, 0, true, false, true, 0 }, /* DMA master */
        { 0x40138000, 2, 0xf8, 0, true, false, true, 0 }, /* SU denied */
        { 0x40138002, 1, 0xfc, 0, true, false, true, 0 }, /* NSP denied */
        { 0x40138000, 3, 0xff, 2, true, false, true, 0 }, /* Secure lock */
        { 0x40138002, 3, 0xff, 2, true, false, true, 0 },
        { 0x40138002, 0, 0xff, 8, true, false, true, 0 }, /* NS lock */
        { 0x40130002, 3, 0xff, 2, true, false, false, 0xffff },
        { 0x40138002, 3, 0xff, 0, false, false, true, 0 }, /* USR.DCTRL */
        { 0x40130000, 3, 0xff, 0, false, false, true, 0 },
        /*
         * Row f80 is zero, but its paired lock row f81 is not an error-free
         * ECC fixture row. Reading only the requested even row must not pass.
         * No silicon correction/uncorrectable-error semantics are inferred.
         */
        { 0x40139f00, 3, 0xff, 0, true, false, true, 0 },
        { 0x40131f00, 3, 0xff, 0, true, false, true, 0 },
        { 0x4013a000, 3, 0xff, 0, true, false, true, 0 }, /* ECC hole */
        { 0x40134000, 3, 0xff, 0, true, false, true, 0 }, /* Raw still word */
        { 0x40120000, 3, 0xff, 0, true, false, true, 0 }, /* Control word */
        { 0x40120128, 3, 0xff, 0, true, true, true, 0 }, /* No narrow write */
        { 0x40138000, 3, 0xff, 0, true, true, true, 0 }, /* No DATA write */
    };
    QTestState *s = qtest_initf("-machine rp2350,"
                               "silicon-profile=%s "
                               "-global rp2350-otp.synthetic-fixture=on",
                               (const char *)profile);

    for (unsigned n = 0; n < 32 + G_N_ELEMENTS(controls); n++) {
        bool control = n >= 32;
        unsigned c = control ? n - 32 : 0;
        uint32_t address = control ? controls[c].address :
            0x40130000 + (n / 16) * 0x8000 + (n % 4) * 2;
        unsigned level = control ? controls[c].level : (n / 4) % 4;
        uint8_t access = control ? controls[c].access : 0xff;
        bool write = control && controls[c].write;
        bool error = control && controls[c].error;
        uint16_t value = control ? controls[c].value : lanes[n % 4];
        uint32_t ctrl = 0x007e0005; /* One aligned halfword, permanent TREQ. */

        g_test_message("case=%u address=%08x level=%u", n, address, level);
        qtest_system_reset(s);
        qtest_writel(s, 0x40023000, 4);
        qtest_writel(s, 0x400600a8, 0xacce00ff);
        if (control) {
            qtest_writel(s, 0x40120000, controls[c].lock);
            qtest_writel(s, 0x40120128, controls[c].dctrl);
        }
        qtest_writel(s, 0x20081000, 0x963ac15e);
        qtest_writel(s, 0x20081004, 0x4b87e219);
        qtest_writel(s, 0x20081010, 0);
        qtest_writel(s, 0x50000480, level);
        qtest_writel(s, 0x50000000, write ? 0x20081010 : address);
        qtest_writel(s, 0x50000004, write ? address : 0x20081000);
        qtest_writel(s, 0x50000008, 1);
        qtest_writel(s, 0x400600a8, 0xacce0000 | access);
        qtest_writel(s, 0x5000000c, ctrl);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                        ctrl | (error ? write ? 0xa0000000 : 0xc0000000 : 0));
        g_assert_cmphex(qtest_readl(s, 0x50000008), ==, error);
        g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1);
        g_assert_cmphex(qtest_readl(s, 0x20081000), ==,
                        error || write ? 0x963ac15e : 0x963a0000 | value);
        g_assert_cmphex(qtest_readl(s, 0x20081004), ==, 0x4b87e219);
        if (write) {
            g_assert_cmphex(qtest_readl(s, 0x40120128), ==, 1);
            g_assert_cmphex(qtest_readl(s, 0x40130000), ==, 0x76543210);
        }
    }
    qtest_quit(s);
}

static void test_otp_fixture(void)
{
    QTestState *s = qtest_init("-machine rp2350 "
                              "-global rp2350-otp.synthetic-fixture=on");

    g_assert_cmphex(qtest_readl(s, 0x40130000), ==, 0x76543210);
    g_assert_cmphex(qtest_readl(s, 0x40138004), ==, 0xfedcba98);
    g_assert_cmphex(qtest_readl(s, 0x400600dc), ==, 0xb8);
    g_assert_cmphex(qtest_readl(s, 0x40018004), ==, 0);
    qtest_writel(s, 0x4001a004, 0xfe000000); /* Reserved bits ignored. */
    qtest_writel(s, 0x4001b004, 0x01ffffff); /* CLR of zero is idempotent. */
    g_assert_cmphex(qtest_readl(s, 0x40019004), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40134008), ==, 0x09ba98);
    g_assert_cmphex(qtest_readl(s, 0x4013fffc), ==, 0x141414);
    g_assert_cmphex(qtest_readl(s, 0x40120000), ==, 5);
    g_assert_cmphex(qtest_readl(s, 0x40120004), ==, 4);
    g_assert_cmphex(qtest_readl(s, 0x40120008), ==, 4);
    g_assert_cmphex(qtest_readl(s, 0x4012000c), ==, 0);
    qtest_writel(s, 0x40120000, 2);
    qtest_writel(s, 0x40120000, 0); /* Locks cannot be weakened. */
    g_assert_cmphex(qtest_readl(s, 0x40120000), ==, 7);
    g_assert_cmphex(qtest_readl(s, 0x40130000), ==, 0xffffffff);
    g_assert_cmphex(qtest_readl(s, 0x40120164), ==, 8);
    qtest_writel(s, 0x40120164, 8);
    g_assert_cmphex(qtest_readl(s, 0x40120164), ==, 0);
    qtest_writel(s, 0x40120128, 0);
    qtest_writel(s, 0x400600a8, 0xacce00b8);
    qtest_writel(s, 0x40060008, 0xacce0001);
    g_assert_cmphex(qtest_readl(s, 0x400600a8), ==, 0xfc);
    g_assert_cmphex(qtest_readl(s, 0x40120128), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40120000), ==, 7);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x40120128), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x40120000), ==, 5);
    g_assert_cmphex(qtest_readl(s, 0x40130000), ==, 0x76543210);
    qtest_quit(s);
}

/* One SBPI instruction, as the A4 ROM's otp_access issues them. */
static void otp_sbpi(QTestState *s, unsigned target, unsigned cmd,
                     bool payload, uint8_t data)
{
    qtest_writel(s, 0x40120100, 1u << 30 | 1u << 29 | (payload ? 1u << 28 : 0) |
                 target << 16 | cmd << 8 | data);
}

static void otp_program(QTestState *s, unsigned row, uint32_t value)
{
    otp_sbpi(s, 0x02, 0xfc, true, row);
    otp_sbpi(s, 0x02, 0xfd, true, row >> 8);
    otp_sbpi(s, 0x02, 0xc0, true, value);
    otp_sbpi(s, 0x02, 0xc1, true, value >> 8);
    otp_sbpi(s, 0x02, 0xe0, true, value >> 16);
    otp_sbpi(s, 0x3a, 0x01, false, 0);
}

/*
 * The A4 ROM reads the low byte of OTP and POWMAN BOOTDIS before it takes a
 * scratch boot vector. A Secure DMA byte read reports the bus response; no
 * other byte lane or register becomes byte-readable.
 */
static void test_bootdis_byte_reads(void)
{
    static const struct { uint32_t addr; bool allowed; } reads[] = {
        { 0x40120160, true },  { 0x401000a8, true },
        { 0x40120161, false }, { 0x40120164, false },
        { 0x401000a9, false }, { 0x4010002c, false },
    };
    QTestState *s = qtest_init("-machine rp2350 "
                              "-global rp2350-otp.synthetic-fixture=on");
    const uint32_t ch = 0x50000000, ctrl = 0x007e0001;
    unsigned n;

    qtest_writel(s, 0x40022000, 4);
    qtest_writel(s, 0x40023000, 4);
    qtest_writel(s, 0x400600a8, 0xacce00fc);
    qtest_writel(s, 0x400600b0, 0xacce00fc);
    qtest_writel(s, 0x50000480, 3);
    for (n = 0; n < G_N_ELEMENTS(reads); n++) {
        qtest_writel(s, 0x20080004, 0x72b4e96a);
        qtest_writel(s, ch, reads[n].addr);
        qtest_writel(s, ch + 4, 0x20080004);
        qtest_writel(s, ch + 8, 1);
        qtest_writel(s, ch + 12, ctrl);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, ch + 12), ==,
                        ctrl | (reads[n].allowed ? 0 : 0xc0000000));
        g_assert_cmphex(qtest_readl(s, 0x20080004), ==,
                        reads[n].allowed ? 0x72b4e900 : 0x72b4e96a);
        qtest_writel(s, ch + 12, 0xc0000000); /* Clear the error flags. */
        qtest_writel(s, 0x50000400, 1);
    }
    qtest_quit(s);
}

static void test_otp_hard_locks(void)
{
    g_autofree uint32_t *rows = g_new0(uint32_t, 0x1000);
    g_autofree char *path = NULL;
    GError *err = NULL;
    QTestState *s;
    int fd;

    /* Page 3: BL read-only, NS inaccessible. Page 4: one stray S bit. */
    stl_le_p(&rows[0xf87], 0x1c001c);
    stl_le_p(&rows[0xf89], 0x000100);
    stl_le_p(&rows[0xffd], 0x111111);
    stl_le_p(&rows[0xfff], 0x010101);
    fd = g_file_open_tmp("rp2350-locks-XXXXXX", &path, &err);
    g_assert_no_error(err);
    close(fd);
    g_assert_true(g_file_set_contents(path, (char *)rows, 0x4000, &err));
    g_assert_no_error(err);
    s = qtest_initf("-machine rp2350 "
                    "-global rp2350-otp.synthetic-fixture=on "
                    "-global rp2350-otp.fixture-rows=%s", path);
    g_assert_cmphex(qtest_readl(s, 0x40120000), ==, 5);
    g_assert_cmphex(qtest_readl(s, 0x4012000c), ==, 12);
    g_assert_cmphex(qtest_readl(s, 0x40120010), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40137ffc), ==, 0x151515);
    qtest_writel(s, 0x40121128, 1);
    /* Lock words follow the described page, not their storage page. */
    otp_program(s, 0xf89, 0x010001);
    g_assert_cmphex(qtest_readl(s, 0x40120164) & 2, ==, 0);
    otp_program(s, 0x100, 1);
    qtest_writel(s, 0x4012000c, 1);
    for (unsigned row = 0xffc; row <= 0xfff; row++) {
        otp_program(s, row, 0x808080);
        g_assert_cmphex(qtest_readl(s, 0x40120164) & 2, ==, 2);
        qtest_writel(s, 0x40120164, 2);
    }
    otp_program(s, 0xf87, 0x010101);
    g_assert_cmphex(qtest_readl(s, 0x40120164) & 2, ==, 2);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x4012000c), ==, 12);
    g_assert_cmphex(qtest_readl(s, 0x40120010), ==, 1);
    g_assert_cmphex(qtest_readl(s, 0x401200f8), ==, 5);
    g_assert_cmphex(qtest_readl(s, 0x401200fc), ==, 5);
    g_assert_cmphex(qtest_readl(s, 0x40137ff8), ==, 0);
    qtest_writel(s, 0x40121128, 1);
    otp_program(s, 0x100, 2);
    qtest_writel(s, 0x40121128, 1);
    g_assert_cmphex(qtest_readl(s, 0x40120164) & 2, ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x40134400), ==, 1);
    qtest_quit(s);
    unlink(path);
}

static void test_otp_fixture_rows(void)
{
    g_autofree uint32_t *rows = g_new0(uint32_t, 0xf80);
    g_autofree char *path = NULL;
    GError *err = NULL;
    QTestState *s;
    int fd;

    stl_le_p(&rows[0x123], 0x000101);
    stl_le_p(&rows[0x40], 0xc0ffee);
    fd = g_file_open_tmp("rp2350-otp-XXXXXX", &path, &err);
    g_assert_no_error(err);
    g_assert_true(g_file_set_contents(path, (char *)rows, 0xf80 * 4, &err));
    g_assert_no_error(err);
    close(fd);
    s = qtest_initf("-machine rp2350 "
                    "-global rp2350-otp.synthetic-fixture=on "
                    "-global rp2350-otp.fixture-rows=%s "
                    "-global rp2350-otp.critical=0x31", path);

    g_assert_cmphex(qtest_readl(s, 0x40120148), ==, 0x31);
    g_assert_cmphex(qtest_readl(s, 0x40134000 + 0x40 * 4), ==, 0xc0ffee);
    /* CHIPID and the factory lock pages keep their documented values. */
    g_assert_cmphex(qtest_readl(s, 0x40130000), ==, 0x76543210);
    g_assert_cmphex(qtest_readl(s, 0x4013fffc), ==, 0x141414);

    /* SBPI is ignored while DCTRL (USR bit 0) owns the OTP macro. */
    otp_program(s, 0x123, 0x0a5a5c);
    g_assert_cmphex(qtest_readl(s, 0x40134000 + 0x123 * 4), ==, 0x000101);

    qtest_writel(s, 0x40121128, 1); /* XOR alias clears DCTRL. */
    g_assert_cmphex(qtest_readl(s, 0x40120128), ==, 0);
    otp_program(s, 0x123, 0x0a5a5c);
    g_assert_cmphex(qtest_readl(s, 0x40120124) & 0x10, ==, 0x10);
    qtest_writel(s, 0x40120124, 0x10);
    g_assert_cmphex(qtest_readl(s, 0x40120124) & 0x10, ==, 0);
    qtest_writel(s, 0x40121128, 1);
    /* OTP only sets bits: the existing 0x000101 ORs with the new value. */
    g_assert_cmphex(qtest_readl(s, 0x40134000 + 0x123 * 4), ==, 0x0a5b5d);

    /*
     * The lock shim refuses SBPI programming of a page whose Secure lock is
     * not read/write: page 0 (factory read-only) and a soft-locked page 4.
     */
    qtest_writel(s, 0x40120010, 1); /* SW_LOCK4: Secure read-only. */
    qtest_writel(s, 0x40121128, 1);
    otp_program(s, 0x100, 0x00ff00);
    otp_program(s, 0x010, 0x00ff00);
    qtest_writel(s, 0x40121128, 1);
    g_assert_cmphex(qtest_readl(s, 0x40120164) & 2, ==, 2);
    qtest_writel(s, 0x40120164, 2);
    g_assert_cmphex(qtest_readl(s, 0x40120164) & 2, ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40134000 + 0x010 * 4), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40120010), ==, 1);

    /* Programmed rows survive reset, like the fused bits they model. */
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x40120010), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40134000 + 0x100 * 4), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40134000 + 0x123 * 4), ==, 0x0a5b5d);
    qtest_quit(s);
    unlink(path);
}

static void test_pad_isolation(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    unsigned bank, n;

    for (bank = 0; bank < 2; bank++) {
        uint32_t base = 0x40038000 + bank * 0x8000;

        g_assert_cmphex(qtest_readl(s, 0x40060070 + bank * 4), ==, 0xfc);
        g_assert_cmphex(qtest_readl(s, base), ==, 0);
        qtest_writel(s, 0x40023000, 0x200 << bank);
        g_assert_cmphex(qtest_readl(s, 0x40020008) & 0x600, ==,
                        bank ? 0x600 : 0x200);
        for (n = 0; n < (bank ? 6 : 48); n++) {
            uint32_t addr = base + 4 + n * 4;
            static const uint32_t qspi_reset[] = {
                0x156, 0x156, 0x156, 0x15a, 0x15a, 0x15a
            };
            uint32_t reset = bank ? qspi_reset[n] : 0x116;

            g_assert_cmphex(qtest_readl(s, addr), ==, reset);
            qtest_writel(s, addr + 0x3000, 0x100);
            g_assert_cmphex(qtest_readl(s, addr + 0x1000), ==, reset - 0x100);
            qtest_writel(s, addr + 0x1000, 0x100);
            g_assert_cmphex(qtest_readl(s, addr), ==, reset);
            qtest_writel(s, addr, reset - 0x100);
            qtest_writel(s, addr + 0x2000, 0x100);
            g_assert_cmphex(qtest_readl(s, addr), ==, reset);
            qtest_writel(s, addr + 0x3000, 0x100);
        }
    }
    qtest_writel(s, 0x40022000, 0x200);
    g_assert_cmphex(qtest_readl(s, 0x40038004), ==, 0x16); /* ISO is retained. */
    g_assert_cmphex(qtest_readl(s, 0x40040004), ==, 0x56);
    qtest_writel(s, 0x40060070, 0xacce00b8);
    qtest_writel(s, 0x40060074, 0xacce00f8);
    qtest_writel(s, 0x40060008, 0xacce0001);
    g_assert_cmphex(qtest_readl(s, 0x40060070), ==, 0xfc);
    g_assert_cmphex(qtest_readl(s, 0x40060074), ==, 0xfc);
    g_assert_cmphex(qtest_readl(s, 0x40040004), ==, 0x56);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x40040004), ==, 0x156);
    g_assert_cmphex(qtest_readl(s, 0x40020008), ==, 0);
    qtest_quit(s);
}

static void test_pad_drive_enable(void)
{
    unsigned bank, n;

    for (bank = 0; bank < 2; bank++) {
        QTestState *s = qtest_init("-machine rp2350");
        g_autofree char *path = g_strdup_printf("/machine/pads%u", bank);
        uint32_t base = 0x40038000 + bank * 0x8000;

        qtest_irq_intercept_out_named(s, path, "drive-enable");
        qtest_writel(s, 0x40023000, (0x200 | 0x40) << bank);
        for (n = 0; n < (bank ? 6 : 48); n++) {
            /* Pad order: SCLK, SD0..SD3, SS. IO order: SCLK, SS, SD0..SD3. */
            static const uint8_t qspi_io[] = { 0, 2, 3, 4, 5, 1 };
            uint32_t addr = base + 4 + n * 4;
            uint32_t io = 0x40028004 + bank * 0x8000 +
                          (bank ? 16 + qspi_io[n] * 8 : n * 8);
            uint32_t reset = qtest_readl(s, addr);

            qtest_writel(s, io, 0xc01f); /* Override OE high at exactly one IO. */
            g_assert_false(qtest_get_irq(s, n)); /* ISO overrides OE. */
            qtest_writel(s, addr, reset & ~0x100);
            g_assert_true(qtest_get_irq(s, n));
            for (unsigned other = 0; other < (bank ? 6 : 48); other++) {
                if (other != n) {
                    g_assert_false(qtest_get_irq(s, other));
                }
            }
            qtest_writel(s, addr + 0x2000, 0x80);
            g_assert_false(qtest_get_irq(s, n)); /* OD overrides OE. */
            qtest_writel(s, io, 0x801f); /* Override OE low. */
            qtest_writel(s, addr + 0x3000, 0x80);
            g_assert_false(qtest_get_irq(s, n)); /* Clearing OD cannot force OE. */
            qtest_writel(s, io, 0xc01f);
            g_assert_true(qtest_get_irq(s, n));
            qtest_writel(s, addr + 0x1000, 0x80);
            g_assert_false(qtest_get_irq(s, n));
            qtest_writel(s, addr + 0x1000, 0x80);
            g_assert_true(qtest_get_irq(s, n));
            qtest_writel(s, addr + 0x2000, 0xa0);
            if (!bank) {
                /* Bank0 stores DRIVE; OD still suppresses digital drive. */
                g_assert_cmphex(qtest_readl(s, addr), ==,
                                (reset & ~0x100) | 0xa0);
                g_assert_false(qtest_get_irq(s, n));
                qtest_writel(s, addr + 0x3000, 0xa0);
            }
            /* QSPI still rejects; Bank0 has restored its prior setup. */
            g_assert_cmphex(qtest_readl(s, addr), ==, reset & ~0x100);
            g_assert_true(qtest_get_irq(s, n));
            qtest_writel(s, 0x40060008, 0xacce0001);
            g_assert_true(qtest_get_irq(s, n)); /* CFGRESET is not pad reset. */
            qtest_writel(s, addr + 0x2000, 0x100);
            g_assert_true(qtest_get_irq(s, n)); /* ISO latches high, not low. */
            qtest_writel(s, io, 0x801f);
            qtest_writel(s, addr + 0x2000, 0x80);
            g_assert_true(qtest_get_irq(s, n)); /* IO/OD changes stay hidden. */
            qtest_writel(s, 0x40022000, (0x200 | 0x40) << bank);
            g_assert_cmphex(qtest_readl(s, addr), ==, reset);
            g_assert_true(qtest_get_irq(s, n)); /* Both resets preserve latch. */
            qtest_writel(s, 0x40023000, (0x200 | 0x40) << bank);
            g_assert_true(qtest_get_irq(s, n));
            qtest_writel(s, addr + 0x3000, 0x100);
            g_assert_false(qtest_get_irq(s, n)); /* Release exposes reset IO OE. */
            qtest_writel(s, io, 0xc01f);
            qtest_writel(s, addr + 0x2000, 0x80);
            g_assert_false(qtest_get_irq(s, n));
            qtest_writel(s, 0x40022000, 0x200 << bank);
            g_assert_true(qtest_get_irq(s, n)); /* OD resets; IO OE is separate. */
            qtest_writel(s, addr + 0x2000, 0x80); /* Held reset rejects change. */
            g_assert_cmphex(qtest_readl(s, addr), ==, reset & ~0x100);
            qtest_writel(s, 0x40023000, 0x200 << bank);
            g_assert_true(qtest_get_irq(s, n)); /* IO OE survives pad reset. */
            qtest_writel(s, 0x40022000, 0x40 << bank);
            g_assert_false(qtest_get_irq(s, n));
            qtest_writel(s, 0x40023000, 0x40 << bank);
        }
        qtest_writel(s, 0x40028004 + bank * 0x8010, 0xc01f);
        g_assert_true(qtest_get_irq(s, 0));
        qtest_writel(s, base + 0x2004, 0x100);
        qtest_writel(s, 0x40028004 + bank * 0x8010, 0x801f);
        g_assert_true(qtest_get_irq(s, 0)); /* Retained high must reset to low. */
        qtest_system_reset(s);
        for (n = 0; n < (bank ? 6 : 48); n++) {
            g_assert_false(qtest_get_irq(s, n));
            g_assert_cmphex(qtest_readl(s, base + 4 + n * 4) & 0x100, ==, 0x100);
        }
        qtest_quit(s);
    }
}

static void test_pad_pulls(void)
{
    for (unsigned bank = 0; bank < 2; bank++) {
        QTestState *s = qtest_init("-machine rp2350");
        g_autofree char *path = g_strdup_printf("/machine/pads%u", bank);

        qtest_irq_intercept_out_named(s, path, "pull");
        for (unsigned n = 0; n < (bank ? 6 : 48); n++) {
            uint32_t addr = 0x40038004 + bank * 0x8000 + n * 4;
            uint32_t reset = bank ? (n < 3 ? 0x156 : 0x15a) : 0x116;
            uint32_t base = reset & ~0x10c;
            bool default_up = bank && n >= 3;

            /* Native I2C/camera peers own these inputs, not this fixture.
             * Their samples/routes have separate native transaction tests. */
            if (!bank && (n == 12 || n == 13 || n == 22 ||
                          n == 23 || n == 29)) {
                continue;
            }
            qtest_writel(s, 0x40023000, 0x200 << bank);
            qtest_writel(s, addr, reset); /* Publish isolated reset controls. */
            g_assert_cmpint(qtest_get_irq(s, n), ==, default_up);
            g_assert_cmpint(qtest_get_irq(s, 48 + n), ==, !default_up);
            qtest_writel(s, addr, base);
            g_assert_false(qtest_get_irq(s, n));
            g_assert_false(qtest_get_irq(s, 48 + n));
            qtest_writel(s, addr + 0x2000, 12); /* Missing keeper input rejects. */
            g_assert_cmphex(qtest_readl(s, addr), ==, base);
            qtest_writel(s, addr + 0x2000, 4);
            g_assert_false(qtest_get_irq(s, n));
            g_assert_true(qtest_get_irq(s, 48 + n));
            qtest_writel(s, addr + 0x1000, 12);
            g_assert_true(qtest_get_irq(s, n));
            g_assert_false(qtest_get_irq(s, 48 + n));
            qtest_writel(s, addr + 0x3000, 12);
            qtest_writel(s, addr + 0x2000, 0x24);
            if (!bank) {
                /* Bank0 stores DRIVE and applies the digital pull control. */
                g_assert_cmphex(qtest_readl(s, addr), ==, base | 0x24);
                g_assert_false(qtest_get_irq(s, n));
                g_assert_true(qtest_get_irq(s, 48 + n));
                qtest_writel(s, addr + 0x3000, 0x24);
            }
            /* QSPI still rejects; Bank0 has restored its prior setup. */
            g_assert_cmphex(qtest_readl(s, addr), ==, base);
            g_assert_false(qtest_get_irq(s, n));
            g_assert_false(qtest_get_irq(s, 48 + n));
            qtest_set_irq_in(s, path, "input-fixture", n, 0);
            qtest_writel(s, addr + 0x2000, 12);
            g_assert_false(qtest_get_irq(s, n));
            g_assert_true(qtest_get_irq(s, 48 + n));
            qtest_set_irq_in(s, path, "input-fixture", n, 1);
            g_assert_true(qtest_get_irq(s, n));
            g_assert_false(qtest_get_irq(s, 48 + n));
            qtest_writel(s, addr + 0x2000, 0x100);
            qtest_set_irq_in(s, path, "input-fixture", n, 0);
            qtest_writel(s, addr + 0x3000, 8);
            g_assert_true(qtest_get_irq(s, n)); /* ISO freezes keeper controls. */
            g_assert_false(qtest_get_irq(s, 48 + n));
            qtest_writel(s, 0x40022000, 0x200 << bank);
            g_assert_true(qtest_get_irq(s, n));
            qtest_writel(s, 0x40023000, 0x200 << bank);
            qtest_writel(s, addr + 0x3000, 0x100);
            g_assert_cmpint(qtest_get_irq(s, n), ==, default_up);
            g_assert_cmpint(qtest_get_irq(s, 48 + n), ==, !default_up);
            qtest_writel(s, addr, base | 12);
            qtest_writel(s, addr + 0x2000, 0x100);
            qtest_set_irq_in(s, path, "input-fixture", n, 1);
            g_assert_false(qtest_get_irq(s, n));
            g_assert_true(qtest_get_irq(s, 48 + n));
            qtest_system_reset(s);
            g_assert_cmpint(qtest_get_irq(s, n), ==, default_up);
            g_assert_cmpint(qtest_get_irq(s, 48 + n), ==, !default_up);
        }
        qtest_quit(s);
    }
}

static void test_io_overrides(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    unsigned bank, n, out, oe;

    qtest_irq_intercept_out_named(s, "/machine/io0", "out-to-pad");
    for (bank = 0; bank < 2; bank++) {
        uint32_t base = 0x40028000 + bank * 0x8000;
        g_autofree char *path = g_strdup_printf("/machine/io%u", bank);

        g_assert_cmphex(qtest_readl(s, 0x40060068 + bank * 4), ==, 0xfc);
        qtest_writel(s, 0x40023000, 0x40 << bank);
        for (n = 0; n < (bank ? 6 : 48); n++) {
            uint32_t addr = base + (bank ? 16 : 0) + n * 8;

            g_assert_cmphex(qtest_readl(s, addr + 4), ==, 31);
            for (out = 0; out < 4; out++) {
                for (oe = 0; oe < 4; oe++) {
                    uint32_t ctrl = 31 | out << 12 | oe << 14;
                    uint32_t expected = ((out & 1) << 9) | ((oe & 1) << 13);

                    qtest_writel(s, addr + 4, ctrl);
                    g_assert_cmphex(qtest_readl(s, addr), ==, expected);
                    if (!bank) {
                        g_assert_cmpint(qtest_get_irq(s, n), ==, out & 1);
                    }
                    qtest_set_irq_in(s, path, "pad-input", n, 1);
                    g_assert_cmphex(qtest_readl(s, addr), ==,
                                    expected | 0x04020000);
                    qtest_set_irq_in(s, path, "pad-input", n, 0);
                }
            }
            qtest_writel(s, addr + 0x3004, 0xf000);
            g_assert_cmphex(qtest_readl(s, addr + 4), ==, 31);
            qtest_writel(s, addr + 0x2004, 0x3000);
            g_assert_cmphex(qtest_readl(s, addr), ==, 0x200);
            qtest_writel(s, addr + 0x1004, 0xf000);
            g_assert_cmphex(qtest_readl(s, addr), ==, 0x2000);
        }
    }
    qtest_set_irq_in(s, "/machine/io1", "pad-input", 1, 1);
    qtest_writel(s, 0x40060068, 0xacce00b8);
    qtest_writel(s, 0x4006006c, 0xacce00f8);
    qtest_writel(s, 0x40060008, 0xacce0001);
    g_assert_cmphex(qtest_readl(s, 0x40060068), ==, 0xfc);
    g_assert_cmphex(qtest_readl(s, 0x4006006c), ==, 0xfc);
    g_assert_cmphex(qtest_readl(s, 0x40028000), ==, 0x2000);
    qtest_writel(s, 0x40022000, 0x40);
    qtest_writel(s, 0x40023000, 0x40);
    g_assert_cmphex(qtest_readl(s, 0x40028004), ==, 31);
    g_assert_cmphex(qtest_readl(s, 0x40030014), ==, 0xc01f);
    qtest_system_reset(s);
    qtest_writel(s, 0x40023000, 0xc0);
    g_assert_cmphex(qtest_readl(s, 0x40030014), ==, 31);
    g_assert_cmphex(qtest_readl(s, 0x40030018), ==, 0x04020000);
    qtest_quit(s);
}

static void test_sio_spinlocks(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    unsigned bank, n;

    for (bank = 0; bank < 2; bank++) {
        uint32_t base = 0xd0000000 + bank * 0x20000;
        uint32_t claimed = 0;

        g_assert_cmphex(qtest_readl(s, base + 0x5c), ==, 0);
        for (n = 0; n < 32; n++) {
            uint32_t lock = base + 0x100 + n * 4;
            uint32_t bit = UINT32_C(1) << n;

            g_assert_cmphex(qtest_readl(s, lock), ==, bit);
            claimed |= bit;
            g_assert_cmphex(qtest_readl(s, lock), ==, 0);
            g_assert_cmphex(qtest_readl(s, base + 0x5c), ==, claimed);
            qtest_writel(s, lock, n & 1 ? 0 : 0x9a65);
            g_assert_cmphex(qtest_readl(s, base + 0x5c), ==, claimed & ~bit);
            g_assert_cmphex(qtest_readl(s, lock), ==, bit);
            g_assert_cmphex(qtest_readl(s, (base ^ 0x20000) + 0x5c), ==,
                            bank ? UINT32_MAX : 0);
        }
    }
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0xd000005c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xd002005c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xd000017c), ==, 0x80000000);
    g_assert_cmphex(qtest_readl(s, 0xd002011c), ==, 0x80);
    qtest_quit(s);
}

static void test_sio_inputs(void)
{
    QTestState *s = qtest_init("-machine rp2350,digital-inputs=0");
    unsigned bank, n;

    for (bank = 0; bank < 2; bank++) {
        g_autofree char *path = g_strdup_printf("/machine/io%u", bank);

        for (n = 0; n < (bank ? 6 : 48); n++) {
            unsigned bit = bank ? 58 + n : n;
            uint32_t word = 0xd0000004 + (bit / 32) * 4;
            uint32_t mask = 1u << (bit % 32);

            qtest_set_irq_in(s, path, "pad-input", n, 1);
            g_assert_cmphex(qtest_readl(s, word), ==, mask);
            g_assert_cmphex(qtest_readl(s, word + 0x20000), ==, 0);
            qtest_writel(s, 0x4006000c + (bit / 32) * 4, mask);
            g_assert_cmphex(qtest_readl(s, word + 0x20000), ==, mask);
            qtest_set_irq_in(s, path, "pad-input", n, 0);
            g_assert_cmphex(qtest_readl(s, word), ==, 0);
            qtest_writel(s, 0x4006000c + (bit / 32) * 4, 0);
        }
    }
    qtest_writel(s, 0x40060010, 0xffffffff);
    g_assert_cmphex(qtest_readl(s, 0x40060010), ==, 0xff00ffff);
    qtest_set_irq_in(s, "/machine/io1", "pad-input", 5, 1);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0xd0000008), ==, 0x80000000);
    g_assert_cmphex(qtest_readl(s, 0xd0020008), ==, 0);
    qtest_quit(s);
}

static void sio_core1_debug_word(QTestState *s, uint32_t address,
                                uint32_t expected)
{
    g_autofree char *command = g_strdup_printf("xp /1wx 0x%x", address);
    g_autofree char *value = g_strdup_printf(": 0x%08x", expected);
    QDict *response = qtest_qmp(s,
        "{'execute':'human-monitor-command','arguments':"
        "{'command-line':%s,'cpu-index':1}}", command);

    g_assert(qdict_haskey(response, "return"));
    g_assert_nonnull(strstr(qdict_get_str(response, "return"), value));
    qobject_unref(response);
}

static void test_sio_routing(gconstpointer profile)
{
    static const uint64_t inputs[] = {
        UINT64_C(0x9400b6298d53a1c7), UINT64_C(0x68004bd261a8573e),
    };
    static const uint32_t masks[][2] = {
        { 0x90010082, 0x54000121 }, { 0x5ca08d19, 0xa8004c12 },
    };
    static const uint32_t offsets[] = {
        0, 4, 8, 0x50, 0x54, 0x58, 0x5c, 0x11c, 0x174,
    };
    static const unsigned channels[] = { 0, 5, 10, 15 };
    static const uint32_t words[][4] = {
        { 0x17c349a5, 0x8ef026db, 0x6294b1e7, 0xd5037ac9 },
        { 0x48bf620d, 0xa6071bd3, 0x93e85c42, 0x0f42a6e1 },
    };
    QTestState *s = qtest_initf(
        "-machine rp2350,digital-inputs=0,silicon-profile=%s",
        (const char *)profile);

    for (unsigned phase = 0; phase < G_N_ELEMENTS(inputs); phase++) {
        qtest_system_reset(s);
        for (unsigned bank = 0; bank < 2; bank++) {
            g_autofree char *path = g_strdup_printf("/machine/io%u", bank);

            for (unsigned pin = 0; pin < (bank ? 6 : 48); pin++) {
                unsigned bit = bank ? 58 + pin : pin;

                qtest_set_irq_in(s, path, "pad-input", pin,
                                 !!(inputs[phase] & (UINT64_C(1) << bit)));
            }
            qtest_writel(s, 0x4006000c + bank * 4, masks[phase][bank]);
            uint32_t base = 0xd0000000 + bank * 0x20000;

            /* Debug through core0 fills core1's FIFO; its own empty read sets
             * ROE, and a fifth write sets WOF. Both errors must survive DMA.
             * Separate banks have different ordered data and held locks. */
            for (unsigned i = 0; i < 4; i++) {
                qtest_writel(s, base + 0x54, words[bank][i]);
            }
            qtest_writel(s, base + 0x54, 0xdeadbeef);
            qtest_readl(s, base + 0x58); /* Undefined empty data not asserted. */
            g_assert_cmphex(qtest_readl(s, base + 0x50), ==, 12);
            g_assert_cmphex(qtest_readl(s, base + (bank ? 0x178 : 0x11c)),
                            ==, bank ? 0x40000000 : 0x80);
        }
        for (unsigned context = 0; context < 4; context++) {
            unsigned n = channels[context];
            uint32_t ch = 0x50000000 + n * 64;
            uint32_t ctrl = 0x007e0009 | n << 13;

            /* One RAM endpoint plus every selected SIO endpoint in both banks.
             * Read and write controls use the same real channel and attributes.
             * All acceptance accesses are aligned32; narrow fault rules are
             * not established by the primary accessibility contract. */
            for (unsigned target = 0; target <= 2 * G_N_ELEMENTS(offsets);
                 target++) {
                uint32_t endpoint = target ? 0xd0000000 +
                    ((target - 1) / G_N_ELEMENTS(offsets)) * 0x20000 +
                    offsets[(target - 1) % G_N_ELEMENTS(offsets)] : 0x20080024;
                bool allowed = !target;

                for (unsigned write = 0; write < 2; write++) {
                    qtest_writel(s, 0x40022000, 4);
                    qtest_writel(s, 0x40023000, 4);
                    qtest_writel(s, 0x20080000, 0x71c3a95e);
                    qtest_writel(s, 0x20080004, 0x6294b1e7);
                    qtest_writel(s, 0x20080008, 0x8ef026db);
                    qtest_writel(s, 0x20080024, 0xb5317ea9);
                    qtest_writel(s, 0x20081000, 0x48bf620d);
                    qtest_writel(s, 0x20081004, 0xa6071bd3);
                    qtest_writel(s, 0x20081008, 0x93e85c42);
                    qtest_writel(s, 0x50000480 + n * 4, 3 - context);
                    qtest_writel(s, ch, write ? 0x20080004 : endpoint);
                    qtest_writel(s, ch + 4, write ? endpoint : 0x20081004);
                    qtest_writel(s, ch + 8, 1);
                    qtest_writel(s, ch + 12, ctrl);
                    qtest_clock_step(s, 1000);
                    g_assert_cmphex(qtest_readl(s, ch + 12), ==, ctrl |
                        (allowed ? 0 : write ? 0xa0000000 : 0xc0000000));
                    g_assert_cmphex(qtest_readl(s, ch + 8), ==, !allowed);
                    g_assert_cmphex(qtest_readl(s, 0x50000400), ==, 1u << n);
                    g_assert_cmphex(qtest_readl(s, 0x20081004), ==,
                                    allowed && !write ? 0xb5317ea9 : 0xa6071bd3);
                    g_assert_cmphex(qtest_readl(s, 0x20080024), ==,
                                    allowed && write ? 0x6294b1e7 : 0xb5317ea9);
                    g_assert_cmphex(qtest_readl(s, 0x20080004), ==, 0x6294b1e7);
                    g_assert_cmphex(qtest_readl(s, 0x20080000), ==, 0x71c3a95e);
                    g_assert_cmphex(qtest_readl(s, 0x20080008), ==, 0x8ef026db);
                    g_assert_cmphex(qtest_readl(s, 0x20081000), ==, 0x48bf620d);
                    g_assert_cmphex(qtest_readl(s, 0x20081008), ==, 0x93e85c42);
                    for (unsigned bank = 0; bank < 2; bank++) {
                        uint32_t base = 0xd0000000 + bank * 0x20000;

                        g_assert_cmphex(qtest_readl(s, base + 0x50), ==, 12);
                        g_assert_cmphex(qtest_readl(s, base + 0x5c), ==,
                                        bank ? 0x40000000 : 0x80);
                        for (unsigned hi = 0; hi < 2; hi++) {
                            uint32_t expected = inputs[phase] >> (hi * 32);

                            if (bank) {
                                expected &= masks[phase][hi];
                            }
                            g_assert_cmphex(qtest_readl(s, base + 4 + hi * 4),
                                            ==, expected);
                        }
                        g_assert_cmphex(qtest_readl(s, 0x4006000c + bank * 4),
                                        ==, masks[phase][bank]);
                    }
                }
            }
        }
        /* Explicit per-command cpu-index selects core1's port, unlike QTest's
         * fixed first_cpu port. No numeric debugger CPUID is asserted. */
        for (unsigned bank = 0; bank < 2; bank++) {
            uint32_t base = 0xd0000000 + bank * 0x20000;

            sio_core1_debug_word(s, base + 0x50, 3);
            for (unsigned hi = 0; hi < 2; hi++) {
                uint32_t expected = inputs[phase] >> (hi * 32);

                sio_core1_debug_word(s, base + 4 + hi * 4,
                                     bank ? expected & masks[phase][hi] : expected);
            }
            for (unsigned i = 0; i < 4; i++) {
                sio_core1_debug_word(s, base + 0x58, words[bank][i]);
            }
            g_assert_cmphex(qtest_readl(s, base + 0x50), ==, 14);
        }
    }
    qtest_quit(s);
}

static uint32_t qmi_frame(QTestState *s, uint32_t record)
{
    qtest_writel(s, 0x400d0004, record);
    qtest_clock_step(s, 500000);
    g_assert_cmphex(qtest_readl(s, 0x400d0000) & 0x1c02, ==, 0x800);
    return record & 0x100000 ? 0 : qtest_readl(s, 0x400d0008);
}

static void test_qmi_rv_lanes(void)
{
    g_autofree char *directory = g_dir_make_tmp("rp2350-rv-XXXXXX", NULL);
    char *path[2];
    g_autofree uint8_t *image = g_malloc(4 * MiB);
    QTestState *s;
    unsigned cs;

    g_assert_nonnull(directory);
    for (cs = 0; cs < 2; cs++) {
        path[cs] = g_strdup_printf("%s/flash%u.bin", directory, cs);
        memset(image, 0xff, 4 * MiB);
        stl_le_p(image, cs ? 0x195b7da3 : 0x82e4a6c1);
        image[4 * MiB - 1] = 0x39 + cs;
        g_assert_true(g_file_set_contents(path[cs], (char *)image, 4 * MiB, NULL));
    }
    s = qtest_initf("-machine rp2350 "
        "-drive if=none,id=f0,format=raw,readonly=on,file=%s "
        "-drive if=none,id=f1,format=raw,readonly=on,file=%s "
        "-device w25q32rv-jq-ro,bus=qmi0,drive=f0 "
        "-device w25q32rv-jq-ro,bus=qmi1,drive=f1", path[0], path[1]);
    for (cs = 0; cs < 2; cs++) {
        uint32_t select = 4 << cs;
        uint32_t csr = 0x01800001 | select;
        uint32_t window = 0x1c000000 + cs * 0x1000000;

        g_assert_cmphex(qtest_readl(s, window), ==,
                       cs ? 0x195b7da3 : 0x82e4a6c1);
        g_assert_cmphex(qtest_readw(s, window + 4 * MiB - 1), ==,
                       cs ? 0xa33a : 0xc139);
        qtest_writel(s, 0x400d0000, csr);
        /* Two clocks in SPI mode: NOT an F5 opcode and not a mode change. */
        qtest_writel(s, 0x400d0004, 0x1a00f5);
        qtest_clock_step(s, 1000);
        g_assert_cmphex(qtest_readl(s, 0x400d0000) & 2, ==, 2);
        qtest_clock_step(s, 500);
        g_assert_cmphex(qtest_readl(s, 0x400d0000) & 2, ==, 0);
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        qmi_frame(s, 0x10009f);
        g_assert_cmphex(qmi_frame(s, 0), ==, 0xef);
        g_assert_cmphex(qmi_frame(s, 0x40000), ==, 0x1640);
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        /* Four quad records clock eight DI bits: 00 11 01 01 = SPI35.
         * This rejects byte-NOP and per-record parser-reset implementations. */
        qmi_frame(s, 0x1a0000);
        qmi_frame(s, 0x1a0011);
        qmi_frame(s, 0x1a0001);
        qmi_frame(s, 0x1a0001);
        g_assert_cmphex(qmi_frame(s, 0), ==, 2); /* JQ factory QE. */
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        /* Dual records contribute four DI clocks each, not eight. */
        qmi_frame(s, 0x190005);
        qmi_frame(s, 0x190011);
        g_assert_cmphex(qmi_frame(s, 0), ==, 2);
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        /* 16-bit quad frames retain low-byte-first order. */
        qmi_frame(s, 0x1e1100);
        qmi_frame(s, 0x1e0101);
        g_assert_cmphex(qmi_frame(s, 0), ==, 2);
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        qmi_frame(s, 0x100038); /* Actual SPI Enter QPI, commits at CS rise. */
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        qmi_frame(s, 0x1a009f);
        g_assert_cmphex(qmi_frame(s, 0x20000), ==, 0xef);
        g_assert_cmphex(qmi_frame(s, 0x60000), ==, 0x1640);
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        qmi_frame(s, 0x1a00ff); /* QPI Exit is FF, not F5. */
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        qmi_frame(s, 0x100003);
        qmi_frame(s, 0x140040); /* Address 40,00,00 wraps at 4 MiB. */
        qmi_frame(s, 0x100000);
        g_assert_cmphex(qmi_frame(s, 0x40000), ==, cs ? 0x7da3 : 0xa6c1);
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        qmi_frame(s, 0x100038);
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        qmi_frame(s, 0x1a0099); /* No 66: must remain in QPI. */
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        qmi_frame(s, 0x1a0035);
        g_assert_cmphex(qmi_frame(s, 0x20000), ==, 2);
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        qmi_frame(s, 0x1a0066);
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        qmi_frame(s, 0x1a0099);
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_writel(s, 0x400d0000, csr);
        /* Commands within the explicit 30 us reset interval are ignored. */
        qtest_writel(s, 0x400d0004, 0x10009f);
        qtest_clock_step(s, 5000);
        qtest_writel(s, 0x400d0004, 0);
        qtest_clock_step(s, 5000);
        g_assert_cmphex(qtest_readl(s, 0x400d0008), ==, 0);
        qtest_writel(s, 0x400d0000, csr & ~select);
        qtest_clock_step(s, 30000);
        qtest_writel(s, 0x400d0000, csr);
        qmi_frame(s, 0x10009f); /* Reset returned to SPI, not forced QPI. */
        g_assert_cmphex(qmi_frame(s, 0), ==, 0xef);
        qtest_writel(s, 0x400d0000, 0x01800000);
        /* Independent opcode/phase contracts, not receiver format echoing.
         * BB: four dual mode clocks, no dummy. EB: two quad mode + four
         * dummy clocks. 0B/3B/6B: eight serial dummy clocks. */
        const struct {
            uint32_t format;
            uint8_t command;
        } modes[] = {
            {0x00001000, 0x03}, {0x00021000, 0x0b},
            {0x00021100, 0x3b}, {0x00021200, 0x6b},
            {0x00009154, 0xbb}, {0x000492a8, 0xeb},
        };
        uint32_t config = 0x400d000c + cs * 20;
        uint32_t expected = cs ? 0x195b7da3 : 0x82e4a6c1;

        for (unsigned n = 0; n < ARRAY_SIZE(modes); n++) {
            qtest_writel(s, config + 4, modes[n].format);
            qtest_writel(s, config + 8, modes[n].command);
            g_assert_cmphex(qtest_readl(s, config + 4), ==, modes[n].format);
            g_assert_cmphex(qtest_readl(s, config + 8), ==, modes[n].command);
            g_assert_cmphex(qtest_readl(s, window), ==, expected);
            g_assert_cmphex(qtest_readb(s, window + 1), ==,
                            (expected >> 8) & 255);
            g_assert_cmphex(qtest_readw(s, window + 4 * MiB - 1), ==,
                            cs ? 0xa33a : 0xc139);
            /* Retained multi-lane reads continue data, not opcode/address. */
            qtest_writel(s, config, 0xc0000004);
            g_assert_cmphex(qtest_readb(s, window), ==, expected & 255);
            g_assert_cmphex(qtest_readb(s, window + 1), ==,
                            (expected >> 8) & 255);
            qtest_writel(s, config, 0x00000004);
        }
        /* Four, rather than eight, dummy clocks leave half a byte pending;
         * this discriminates clock counts from byte-record counts. */
        qtest_writel(s, config + 4, 0x00011000);
        qtest_writel(s, config + 8, 0x0b);
        g_assert_cmphex(qtest_readb(s, window), ==, (expected & 255) >> 4);
        qtest_writel(s, config + 4, 0x00031000);
        g_assert_cmphex(qtest_readb(s, window), ==,
                        ((expected & 15) << 4) | ((expected >> 12) & 15));
        qtest_writel(s, config + 4, 0x000492a8);
        qtest_writel(s, config + 8, 0xeb);
        /* Unsupported DTR/width/suffix/prefix/opcode writes are atomic. */
        qtest_writel(s, config + 0x2004, 0x10000000);
        qtest_writel(s, config + 0x2004, 3);
        qtest_writel(s, config + 0x1004, 0xc000);
        qtest_writel(s, config + 0x3004, 0x1000);
        g_assert_cmphex(qtest_readl(s, config + 4), ==, 0x000492a8);
        qtest_writel(s, config + 8, 0x9f);
        g_assert_cmphex(qtest_readl(s, config + 8), ==, 0xeb);
        g_assert_cmphex(qtest_readl(s, window), ==, expected);
    }
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x1c000000), ==, 0x82e4a6c1);
    g_assert_cmphex(qtest_readl(s, 0x1d000000), ==, 0x195b7da3);
    qtest_quit(s);
    for (cs = 0; cs < 2; cs++) {
        unlink(path[cs]);
        g_free(path[cs]);
    }
    rmdir(directory);
}

static QTestState *xip_gate_start(const char *profile)
{
    g_autofree char *directory = g_dir_make_tmp("rp2350-xip-gate-XXXXXX", NULL);
    g_autofree char *path = g_strdup_printf("%s/flash.bin", directory);
    g_autofree uint8_t *image = g_malloc0(4 * MiB);
    QTestState *s;

    stl_le_p(image + 256, 0x17c349a5);
    stl_le_p(image + 260, 0x8ef026db);
    stl_le_p(image + 264, 0x6294b1e7);
    g_assert_true(g_file_set_contents(path, (char *)image, 4 * MiB, NULL));
    s = qtest_initf("-machine rp2350,silicon-profile=%s "
        "-drive if=none,id=f0,format=raw,readonly=on,file=%s "
        "-device w25q32rv-jq-ro,bus=qmi0,drive=f0", profile, path);
    /* The already-open read-only backend retains its file descriptor. */
    unlink(path);
    rmdir(directory);
    return s;
}

static void test_xip_wake_gate(gconstpointer profile)
{
    QTestState *s = xip_gate_start(profile);
    uint64_t sys = clock_period(s, "/machine/clocks/sys");
    uint64_t ref = clock_period(s, "/machine/clocks/ref");

    g_assert_cmphex(qtest_readl(s, 0x10000100), ==, 0x17c349a5);
    qtest_writel(s, 0x400c8014, 0x10000100);
    qtest_writel(s, 0x400c8018, 3);
    qtest_readl(s, 0x10000800); /* Nine-cycle miss cooldown, nominal750ns. */
    qtest_clock_step(s, 200);
    qtest_writel(s, 0x400130b0, 0x30000000); /* Mixed held WATCHDOG rejects. */
    g_assert_cmphex(qtest_readl(s, 0x400100b0), ==, 0x7fffffff);
    qtest_writel(s, 0x400130b0, 0x20000000);
    /* No XIP/QMI MMIO or memory-window access while the destination is closed. */
    qtest_writel(s, 0x40023000, 0x800004);
    qtest_writel(s, 0x4010801c, 12);
    qtest_writel(s, 0x40108018, 1);
    qtest_writel(s, 0x400b0004, 10);
    qtest_writel(s, 0x400b0000, 0);
    qtest_writel(s, 0x20080100, 0x9d432e61);
    qtest_writel(s, 0x20080104, 0x51a7c03d);
    qtest_writel(s, 0x50000000, 0x20080100);
    qtest_writel(s, 0x50000004, 0x20080104);
    qtest_writel(s, 0x50000008, 1);
    qtest_writel(s, 0x5000000c, 0x007e0059);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x20080104), ==, 0x9d432e61);
    g_assert_cmphex(qtest_readl(s, 0x400b0028), ==, 110);
    g_assert_cmpuint(clock_period(s, "/machine/clocks/sys"), ==, sys);
    g_assert_cmpuint(clock_period(s, "/machine/clocks/ref"), ==, ref);
    g_assert_cmpuint(clock_period(s, "/machine/core0/cpuclk"), ==, sys);
    g_assert_cmpuint(clock_period(s, "/machine/core1/cpuclk"), ==, sys);
    qtest_writel(s, 0x400120b0, 0x20000000);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 3);
    g_assert_cmphex(qtest_readl(s, 0x400c8014), ==, 0x10000100);
    g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 2);
    qtest_clock_step(s, 549);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 3);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x50500000), ==, 0x17c349a5);
    qtest_clock_step(s, 1000);
    qtest_writel(s, 0x400110b0, 0x20000000); /* Retain a completed full FIFO. */
    qtest_clock_step(s, 100000);
    qtest_writel(s, 0x400110b0, 0x20000000);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 4);
    g_assert_cmphex(qtest_readl(s, 0x400c801c), ==, 0x8ef026db);
    g_assert_cmphex(qtest_readl(s, 0x50500000), ==, 0x6294b1e7);
    uint32_t hits = qtest_readl(s, 0x400c800c);
    g_assert_cmphex(qtest_readl(s, 0x10000100), ==, 0x17c349a5);
    g_assert_cmphex(qtest_readl(s, 0x400c800c), ==, hits + 1);

    /* Cancel both pending streaming and the backend CS hold on fixture reset. */
    qtest_writel(s, 0x400c8014, 0x10000100);
    qtest_writel(s, 0x400c8018, 3);
    qtest_readl(s, 0x10001000);
    qtest_clock_step(s, 200);
    qtest_writel(s, 0x400130b0, 0x20000000);
    qtest_system_reset(s);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x400100b0), ==, 0x7fffffff);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400c8014), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x01810800);
    qtest_quit(s);
}

static void test_qmi_wake_gate(gconstpointer profile)
{
    QTestState *s = xip_gate_start(profile);

    /* Reuse READ03 and the existing direct-frame scheduler, not new protocol.
     * Four discarded prefix/address bytes, then two queued16-bit data frames. */
    qtest_writel(s, 0x400d0004, 0x100003);
    qtest_writel(s, 0x400d0004, 0x100000);
    qtest_writel(s, 0x400d0004, 0x100001);
    qtest_writel(s, 0x400d0004, 0x100000);
    qtest_writel(s, 0x400d0000, 0x01800005);
    qtest_clock_step(s, 20000);
    qtest_writel(s, 0x400d0004, 0x40000);
    qtest_writel(s, 0x400d0004, 0x40000);
    qtest_clock_step(s, 3000); /*99-cycle functional frame:8250ns total. */
    qtest_writel(s, 0x400100b0, 0x5fffffff);
    qtest_clock_step(s, 100000);
    qtest_writel(s, 0x400100b0, 0x7fffffff);
    uint32_t csr = qtest_readl(s, 0x400d0000);
    g_assert_cmphex(csr & 2, ==, 2);
    g_assert_cmphex((csr >> 18) & 7, ==, 0);
    g_assert_cmphex((csr >> 12) & 7, ==, 1);
    qtest_clock_step(s, 5249);
    g_assert_cmphex((qtest_readl(s, 0x400d0000) >> 18) & 7, ==, 0);
    qtest_clock_step(s, 1);
    g_assert_cmphex(qtest_readl(s, 0x400d0008), ==, 0x49a5);
    g_assert_cmphex(qtest_readl(s, 0x400d0000) & 2, ==, 2);
    qtest_clock_step(s, 8250);
    g_assert_cmphex(qtest_readl(s, 0x400d0008), ==, 0x17c3);
    g_assert_cmphex(qtest_readl(s, 0x400d0000) & 2, ==, 0);

    qtest_writel(s, 0x400d0000, 0x01800000);
    qtest_irq_intercept_out_named(s, "/machine/io1", "out-to-pad");
    qtest_writel(s, 0x40023000, 0x80);
    qtest_writel(s, 0x4003001c, 0);
    g_assert_cmphex(qtest_readl(s, 0x14000100), ==, 0x17c349a5);
    qtest_clock_step(s, 2000); /*66-cycle CS cooldown:5500ns total. */
    qtest_writel(s, 0x400110b0, 0x20000000);
    qtest_clock_step(s, 100000);
    g_assert_false(qtest_get_irq(s, 1)); /* Independent IO observation only. */
    qtest_writel(s, 0x400110b0, 0x20000000);
    g_assert_false(qtest_get_irq(s, 1));
    qtest_clock_step(s, 3499);
    g_assert_false(qtest_get_irq(s, 1));
    qtest_clock_step(s, 1);
    g_assert_true(qtest_get_irq(s, 1));

    /* A sequential access restarts cooldown, NOT the retained MAX_SELECT age. */
    qtest_writel(s, 0x400d000c, 0xc0020004);
    qtest_readl(s, 0x14000100);
    qtest_clock_step(s, 2000);
    qtest_writel(s, 0x400130b0, 0x20000000);
    qtest_clock_step(s, 100000);
    qtest_writel(s, 0x400120b0, 0x20000000);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, 0x14000104), ==, 0x8ef026db);
    qtest_clock_step(s, 2333);
    g_assert_false(qtest_get_irq(s, 1));
    qtest_clock_step(s, 1);
    g_assert_true(qtest_get_irq(s, 1));

    qtest_writel(s, 0x400d0000, 0x01800005);
    qtest_writel(s, 0x400d0004, 0x40000);
    qtest_clock_step(s, 1);
    qtest_writel(s, 0x400130b0, 0x20000000);
    qtest_system_reset(s);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x400100b0), ==, 0x7fffffff);
    g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x01810800);
    /* An unrepresentable completion deadline must not publish early. */
    qtest_clock_set(s, INT64_MAX - 1000);
    qtest_writel(s, 0x400d0000, 0x01800005);
    qtest_writel(s, 0x400d0004, 0x40000);
    qtest_clock_set(s, INT64_MAX);
    qtest_writel(s, 0x400130b0, 0x20000000);
    qtest_writel(s, 0x400120b0, 0x20000000);
    g_assert_cmphex(qtest_readl(s, 0x400d0000) & 2, ==, 2);
    g_assert_cmphex((qtest_readl(s, 0x400d0000) >> 18) & 7, ==, 0);
    qtest_quit(s);
}

static void test_xip_stream(gconstpointer profile)
{
    g_autofree char *directory = g_dir_make_tmp("rp2350-stream-XXXXXX", NULL);
    g_autofree char *path = g_strdup_printf("%s/flash.bin", directory);
    g_autofree uint8_t *image = g_malloc0(4 * MiB);
    const uint32_t words[] = { 0x17c349a5, 0x8ef026db, 0x6294b1e7,
                               0xd5037ac9, 0x48bf620d };
    QTestState *s;

    for (unsigned i = 0; i < G_N_ELEMENTS(words); i++) {
        stl_le_p(image + 256 + 4 * i, words[i]);
        stl_le_p(image + 512 + 4 * i, words[i] ^ 0x75c20a96);
    }
    g_assert_true(g_file_set_contents(path, (char *)image, 4 * MiB, NULL));
    s = qtest_initf("-machine rp2350,silicon-profile=%s "
        "-drive if=none,id=f0,format=raw,readonly=on,file=%s "
        "-device w25q32rv-jq-ro,bus=qmi0,drive=f0", (const char *)profile, path);
    g_assert_cmphex(qtest_readl(s, 0x400600e8), ==, 0xf8);
    qtest_writel(s, 0x400c8014, 0x10000103); /* Word alignment, not byte stream. */
    g_assert_cmphex(qtest_readl(s, 0x400c8014), ==, 0x10000100);
    qtest_writel(s, 0x400c8018, 5);
    /* Register polling cannot produce data without virtual-time progress. */
    for (unsigned i = 0; i < 8; i++) {
        g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 2);
        g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 5);
    }
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 4);
    uint32_t remaining = qtest_readl(s, 0x400c8018);
    uint32_t next = qtest_readl(s, 0x400c8014);
    g_assert_cmpuint(remaining, <, 5);
    g_assert_cmphex(next, ==, 0x10000100 + 4 * (5 - remaining));
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x400c8014), ==, next);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, remaining);
    qtest_writel(s, 0x400600e0, 0xacce007f);
    qtest_writel(s, 0x400c8018, 0); /* Denied stop must not halt producer. */
    qtest_writel(s, 0x400600e0, 0xacce00ff);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, remaining);
    for (unsigned i = 0; i < G_N_ELEMENTS(words); i++) {
        g_assert_cmphex(qtest_readl(s, i & 1 ? 0x50500000 : 0x400c801c),
                        ==, words[i]);
        /* A pop does not decrement the programmed count. */
        g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, remaining);
        qtest_clock_step(s, 10000);
        remaining = qtest_readl(s, 0x400c8018);
    }
    g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400c8014), ==, 0x10000114);
    g_assert_cmphex(qtest_readl(s, 0x400c800c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400c8010), ==, 0);

    /* A completed count can retain one word: settled partial, not EMPTY/FULL. */
    qtest_writel(s, 0x400c8014, 0x10000200);
    qtest_writel(s, 0x400c8018, 1);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 0);
    qtest_writel(s, 0x400600e8, 0xacce007f);
    g_assert_cmphex(qtest_readl(s, 0x50500000), ==, 0); /* DBG denied, no pop. */
    qtest_writel(s, 0x400600e8, 0xacce00ff);
    qtest_writel(s, 0x400600e0, 0xacce007f);
    g_assert_cmphex(qtest_readl(s, 0x400c801c), ==, 0);
    qtest_writel(s, 0x400c8014, 0x10000300); /* Denied redirect/start. */
    qtest_writel(s, 0x400c8018, 5);
    qtest_writel(s, 0x400600e0, 0xacce00ff);
    g_assert_cmphex(qtest_readl(s, 0x400c8014), ==, 0x10000204);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x50500000), ==, words[0] ^ 0x75c20a96);

    /* Stop before first completion, then stop while refill is pending. */
    qtest_writel(s, 0x400c8014, 0x10000100);
    qtest_writel(s, 0x400c8018, 5);
    qtest_writel(s, 0x400c8018, 0);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x400c8014), ==, 0x10000100);
    qtest_writel(s, 0x400c8018, 5);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x400c801c), ==, words[0]);
    qtest_writel(s, 0x400c8018, 0);
    next = qtest_readl(s, 0x400c8014);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x400c8014), ==, next);
    /* Drain the observed retained prefix, without making its instantaneous
     * length a silicon stop oracle. No old completion may arrive afterwards. */
    g_assert_false(qtest_readl(s, 0x400c8008) & 2); /* Buffered data survives. */
    unsigned prefix = 1;
    while (!(qtest_readl(s, 0x400c8008) & 2)) {
        g_assert_cmpuint(prefix, <, G_N_ELEMENTS(words));
        g_assert_cmphex(qtest_readl(s, 0x50500000), ==, words[prefix++]);
    }
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 2);
    qtest_writel(s, 0x400c8014, 0x10000200);
    qtest_writel(s, 0x400c8018, 2);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 4);
    g_assert_cmphex(qtest_readl(s, 0x50500000), ==, words[0] ^ 0x75c20a96);
    g_assert_cmphex(qtest_readl(s, 0x400c801c), ==, words[1] ^ 0x75c20a96);

    /* Nine-cycle minimum cooldown after a cache miss; no bandwidth oracle. */
    uint64_t period = clock_period(s, "/machine/core0/cpuclk");
    qtest_writel(s, 0x400c8014, 0x10000100);
    qtest_writel(s, 0x400c8018, 1);
    g_assert_cmphex(qtest_readl(s, 0x10000800), ==, 0);
    qtest_clock_step(s, period * 8 >> 32);
    g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 1);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x50500000), ==, words[0]);

    /* A miss that bypasses a pinned victim is still a cache miss. Both ways
     * pinned makes the non-split replacement choice deterministic; SPLIT
     * additionally exercises the single Secure-eligible way. */
    qtest_writeb(s, 0x1a000807, 0);
    qtest_writeb(s, 0x1a002807, 0);
    for (unsigned split = 0; split < 2; split++) {
        qtest_writel(s, 0x400c8000, 0x83 | (split ? 0x200 : 0));
        qtest_writel(s, 0x400c8014, 0x10000100);
        qtest_writel(s, 0x400c8018, 1);
        g_assert_cmphex(qtest_readl(s, 0x10004800), ==, 0);
        qtest_clock_step(s, period * 8 >> 32);
        g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 2);
        g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 1);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x50500000), ==, words[0]);
    }
    qtest_writel(s, 0x400c8000, 0x83);

    /* True block/global reset cancels pending work and discards buffered data. */
    qtest_writel(s, 0x400c8014, 0x10000100);
    qtest_writel(s, 0x400c8018, 5);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x400c801c), ==, words[0]);
    qtest_system_reset(s);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==, 2);
    g_assert_cmphex(qtest_readl(s, 0x400c8014), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400c8018), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400600e8), ==, 0xf8);

    /* AUX TX/RX are aliases of QMI's queues, not copies or a second engine. */
    qtest_writel(s, 0x400d0000, 0x01800005);
    qtest_writel(s, 0x400600e8, 0xacce007f);
    qtest_writel(s, 0x50500004, 0x10009f);
    g_assert_cmphex(qtest_readl(s, 0x400d0000) & 2, ==, 0);
    qtest_writel(s, 0x400600e8, 0xacce00ff);
    qtest_writel(s, 0x50500004, 0x10009f);
    qtest_clock_step(s, 10000);
    qtest_writel(s, 0x50500004, 0);
    qtest_clock_step(s, 10000);
    qtest_writel(s, 0x400600e8, 0xacce007f);
    g_assert_cmphex(qtest_readl(s, 0x50500008), ==, 0);
    g_assert_cmphex((qtest_readl(s, 0x400d0000) >> 18) & 7, ==, 1);
    qtest_writel(s, 0x400600e8, 0xacce00ff);
    g_assert_cmphex(qtest_readl(s, 0x400d0008), ==, 0xef);
    qtest_writel(s, 0x400d0004, 0);
    qtest_clock_step(s, 10000);
    g_assert_cmphex(qtest_readl(s, 0x50500008), ==, 0x40);
    qtest_writel(s, 0x400d0000, 0x01800000);

    /* Actual DMA beats: both FIFO routes, every channel attribute and eight
     * independent literal policies. A denied beat must leave the word queued. */
    const uint8_t policies[] = {0xff, 0xf8, 0xfc, 0xfa, 0xfb, 0xf4, 0xf1, 0xbf};
    const uint8_t allowed[] = {15, 1, 3, 5, 13, 0, 0, 0};
    for (unsigned route = 0; route < 2; route++) {
        uint32_t fifo = route ? 0x50500000 : 0x400c801c;
        uint32_t policy = route ? 0x400600e8 : 0x400600e0;

        for (unsigned p = 0; p < G_N_ELEMENTS(policies); p++) {
            for (unsigned context = 0; context < 4; context++) {
                bool admit = allowed[p] & (1u << context);

                qtest_writel(s, 0x400c8014, 0x10000100);
                qtest_writel(s, 0x400c8018, 1);
                qtest_clock_step(s, 10000);
                qtest_writel(s, 0x40022000, 4);
                qtest_writel(s, 0x40023000, 4);
                qtest_writel(s, 0x50000480, 3 - context);
                qtest_writel(s, 0x20081000, 0x51a7c03d);
                qtest_writel(s, 0x20081004, 0x9d432e61);
                qtest_writel(s, 0x50000000, fifo);
                qtest_writel(s, 0x50000004, 0x20081000);
                qtest_writel(s, 0x50000008, 1);
                qtest_writel(s, 0x5000000c, 0x007e0009);
                qtest_writel(s, policy, 0xacce0000 | policies[p]);
                qtest_clock_step(s, 10000);
                qtest_writel(s, policy, 0xacce00ff);
                g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                                0x007e0009 | (admit ? 0 : 0xc0000000));
                g_assert_cmphex(qtest_readl(s, 0x50000008), ==, !admit);
                g_assert_cmphex(qtest_readl(s, 0x20081000), ==,
                                admit ? words[0] : 0x51a7c03d);
                g_assert_cmphex(qtest_readl(s, 0x20081004), ==, 0x9d432e61);
                g_assert_cmphex(qtest_readl(s, 0x400c8008) & 6, ==,
                                admit ? 2 : 0);
                if (!admit) {
                    g_assert_cmphex(qtest_readl(s, fifo), ==, words[0]);
                }
            }
        }
    }
    qtest_quit(s);
    unlink(path);
    rmdir(directory);
}

static void test_xip_cache(void)
{
    g_autofree char *directory = g_dir_make_tmp("rp2350-cache-XXXXXX", NULL);
    g_autofree char *path = g_strdup_printf("%s/flash.bin", directory);
    g_autofree uint8_t *image = g_malloc0(4 * MiB);
    QTestState *s;

    stl_le_p(image, 0x17c349a5);
    stl_le_p(image + 4, 0x8ef026db);
    stl_le_p(image + 4096, 0xb5317ea9);
    stl_le_p(image + 8192, 0x6ac89523);
    g_assert_true(g_file_set_contents(path, (char *)image, 4 * MiB, NULL));
    s = qtest_initf("-machine rp2350 "
        "-drive if=none,id=f0,format=raw,readonly=on,file=%s "
        "-device w25q32rv-jq-ro,bus=qmi0,drive=f0", path);
    g_assert_cmphex(qtest_readl(s, 0x400c8000), ==, 0x83);
    for (unsigned alias = 0; alias < 4; alias++) {
        uint32_t stat = 0x400c8008 + alias * 4096;

        /* Table451: assert only defined FULL/EMPTY bits, not reserved bit0. */
        g_assert_cmphex(qtest_readl(s, stat) & 6, ==, 2);
        qtest_writel(s, stat, 0xffffffff);
        g_assert_cmphex(qtest_readl(s, stat) & 6, ==, 2);
        qtest_writel(s, 0x400600e0, 0xacce007f); /* Deny DBG, not CPU/DMA. */
        g_assert_cmphex(qtest_readl(s, stat), ==, 0); /* QTest cannot report fault. */
        qtest_writel(s, 0x400600e0, 0xacce00ff);
        g_assert_cmphex(qtest_readl(s, stat) & 6, ==, 2);
    }
    g_assert_cmphex(qtest_readl(s, 0x400c800c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0x17c349a5);
    g_assert_cmphex(qtest_readl(s, 0x400c800c), ==, 0); /* First miss. */
    g_assert_cmphex(qtest_readl(s, 0x10000004), ==, 0x8ef026db);
    g_assert_cmphex(qtest_readl(s, 0x400c800c), ==, 1); /* Full 8-byte fill. */
    g_assert_cmphex(qtest_readl(s, 0x400c8010), ==, 2);
    qtest_writel(s, 0x10001000, 0xdeadbeef); /* Read-only store allocates. */
    qtest_writel(s, 0x400d2000, 1); /* Direct EN disconnects downstream. */
    qtest_writeb(s, 0x18001001, 0xff); /* Clean set/way retains clean data. */
    qtest_writeb(s, 0x18001003, 0); /* Clean address neither fills nor evicts. */
    g_assert_cmphex(qtest_readl(s, 0x10001000), ==, 0xb5317ea9);
    g_assert_cmphex(qtest_readl(s, 0x10001004), ==, 0); /* Full store fill. */
    g_assert_cmphex(qtest_readw(s, 0x10000002), ==, 0x17c3); /* True hit. */
    g_assert_cmphex(qtest_readl(s, 0x14000000), ==, 0); /* Alias bypass. */
    qtest_writeb(s, 0x18000004, 0); /* Reserved operation cannot invalidate. */
    qtest_writeb(s, 0x1800000a, 0); /* Different address cannot invalidate. */
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0x17c349a5);
    qtest_writeb(s, 0x18000002, 0xff); /* Data ignored, address op2. */
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0); /* Miss now fails. */
    qtest_writel(s, 0x400d3000, 1);
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0x17c349a5);
    g_assert_cmphex(qtest_readl(s, 0x10002000), ==, 0x6ac89523);
    qtest_writel(s, 0x400d2000, 1);
    qtest_writeb(s, 0x1bffc000, 0xf8); /* ROM: high address, set0/way0. */
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x10002000), ==, 0x6ac89523);
    qtest_writeb(s, 0x18002000, 0); /* Only way1. */
    g_assert_cmphex(qtest_readl(s, 0x10002000), ==, 0);
    qtest_writel(s, 0x400d3000, 1);
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0x17c349a5);
    qtest_writel(s, 0x400d0034, 0x4000001); /* Translate to flash page1. */
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0x17c349a5);
    g_assert_cmphex(qtest_readl(s, 0x14000000), ==, 0xb5317ea9);
    qtest_writeb(s, 0x18000002, 0);
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0xb5317ea9);
    /* Disable bypasses retained data; aliases and POWER_DOWN preserve it. */
    qtest_writel(s, 0x400c8000, 0x80);
    g_assert_cmphex(qtest_readl(s, 0x400c8000), ==, 0x80);
    qtest_writel(s, 0x400d2000, 1);
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0);
    qtest_writel(s, 0x400ca000, 1);
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0xb5317ea9);
    qtest_writel(s, 0x400c9000, 1);
    g_assert_cmphex(qtest_readl(s, 0x400c8000), ==, 0x80);
    qtest_writel(s, 0x400ca000, 0xb);
    g_assert_cmphex(qtest_readl(s, 0x400c8000), ==, 0x88);
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0);
    qtest_writel(s, 0x400cb000, 8);
    g_assert_cmphex(qtest_readl(s, 0x400c8000), ==, 0x80);
    qtest_writel(s, 0x400ca000, 3);
    g_assert_cmphex(qtest_readl(s, 0x400c8000), ==, 0x83);
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0xb5317ea9);
    qtest_writel(s, 0x400ca000, 0x400); /* Writable memory still unsupported. */
    g_assert_cmphex(qtest_readl(s, 0x400c8000), ==, 0x83);
    qtest_writel(s, 0x400c800c, 0x1234);
    qtest_writel(s, 0x400c8010, 0x5678);
    g_assert_cmphex(qtest_readl(s, 0x400c800c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x400c8010), ==, 0);
    qtest_system_reset(s);
    /* Tags/data retain through fixture reset; QMI mapping resets separately. */
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0xb5317ea9);
    qtest_writeb(s, 0x18000002, 0);
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0x17c349a5);
    /* §4.4.1.3: pin all 16 KiB outside QMI. Neither pin nor clean copies
     * data; initialize every word independently before checking retention.
     */
    for (unsigned i = 0; i < 0x4000; i += 8) {
        qtest_writeb(s, 0x1bffc007 + i, 0);
    }
    qtest_writel(s, 0x400c800c, 0);
    qtest_writel(s, 0x400c8010, 0);
    for (unsigned i = 0; i < 0x4000; i += 4) {
        qtest_writel(s, 0x13ffc000 + i, 0xa72b9e53 ^ (i * 0x10203));
    }
    qtest_writeb(s, 0x13ffc001, 0x6d);
    qtest_writew(s, 0x13ffc002, 0x19c4);
    g_assert_cmphex(qtest_readl(s, 0x400c800c), ==, 4098);
    g_assert_cmphex(qtest_readl(s, 0x400c8010), ==, 4098);
    /* Both victim ways pinned: miss must bypass, never steal either line. */
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0x17c349a5);
    qtest_writeb(s, 0x1bffc001, 0); /* Clean set/way preserves pinned state. */
    qtest_writeb(s, 0x1bffe003, 0); /* Clean address likewise. */
    qtest_system_reset(s);
    for (unsigned i = 0; i < 0x4000; i += 4) {
        uint32_t expected = i ? 0xa72b9e53 ^ (i * 0x10203) : 0x19c46d53;

        g_assert_cmphex(qtest_readl(s, 0x13ffc000 + i), ==, expected);
    }
    /* Re-pin changes only tags, not bytes; lower flash remains read-only. */
    qtest_writeb(s, 0x18000007, 0);
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0x19c46d53);
    qtest_writel(s, 0x10000000, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0x19c46d53);
    qtest_writeb(s, 0x1bffc007, 0);
    qtest_writel(s, 0x400cb000, 1);
    g_assert_cmphex(qtest_readl(s, 0x13ffc000), ==, 0); /* Disabled pin bypass. */
    qtest_writel(s, 0x400ca000, 1);
    g_assert_cmphex(qtest_readl(s, 0x13ffc000), ==, 0x19c46d53);
    qtest_writeb(s, 0x1bffc002, 0); /* Address invalidate unpins selected tag. */
    g_assert_cmphex(qtest_readl(s, 0x13ffc000), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x13ffe000), ==, 0xa72b9e53 ^ (0x2000 * 0x10203));
    qtest_quit(s);
    unlink(path);
    rmdir(directory);
}

static void test_qmi_translation(void)
{
    const uint32_t words[] = {
        0x10234567, 0x89abcdef, 0x13579bdf, 0x2468ace0,
        0x71620394, 0xa85f12d3, 0xce024681, 0x59b7e03a,
    };
    g_autofree char *directory = g_dir_make_tmp("rp2350-qmi-XXXXXX", NULL);
    char *path[2] = {NULL, NULL};
    g_autofree uint8_t *bytes = g_malloc(4 * MiB);
    QTestState *s;
    unsigned cs, n;

    g_assert_nonnull(directory);
    for (cs = 0; cs < 2; cs++) {
        path[cs] = g_strdup_printf("%s/flash%u.bin", directory, cs);
        memset(bytes, 0xff, 4 * MiB);
        for (n = 0; n < 8; n++) {
            stl_le_p(bytes + n * 4096, words[n] ^ (cs ? UINT32_MAX : 0));
            stl_le_p(bytes + n * 4096 + 4092, 0xe75a3901 ^ n);
        }
        stl_le_p(bytes + 0x3ff000, 0xface2468);
        g_assert_true(g_file_set_contents(path[cs], (char *)bytes, 4 * MiB, NULL));
    }
    /* Generic upstream w25q32 is only a transport fixture, not exact RV silicon. */
    s = qtest_initf("-machine rp2350 "
        "-drive if=none,id=f0,format=raw,readonly=on,file=%s "
        "-drive if=none,id=f1,format=raw,readonly=on,file=%s "
        "-device w25q32,bus=qmi0,drive=f0 "
        "-device w25q32,bus=qmi1,drive=f1", path[0], path[1]);
    g_assert_cmphex(qtest_readl(s, 0x400600e4), ==, 0xb8);
    g_assert_cmphex(qtest_readl(s, 0x40060018), ==, 0xff);
    for (n = 0; n < 8; n++) {
        uint32_t reg = 0x400d0034 + n * 4;
        uint32_t address = 0x14000000 + n * 0x400000;
        uint32_t expected = words[n] ^ (n >= 4 ? UINT32_MAX : 0);

        g_assert_cmphex(qtest_readl(s, reg), ==, 0x04000000 | ((n & 3) << 10));
        qtest_writel(s, reg, 0xf801f000 | n); /* Reserved bits ignored. */
        g_assert_cmphex(qtest_readl(s, reg), ==, 0x10000 | n);
        g_assert_cmphex(qtest_readl(s, address), ==, expected);
        g_assert_cmphex(qtest_readb(s, address + 1), ==, (expected >> 8) & 0xff);
        g_assert_cmphex(qtest_readw(s, address + 2), ==, expected >> 16);
        g_assert_cmphex(qtest_readl(s, address + 4092), ==, 0xe75a3901 ^ n);
        g_assert_cmphex(qtest_readl(s, address + 4096), ==, 0);
        qtest_writel(s, reg + 0x3000, 0x7ff0000);
        g_assert_cmphex(qtest_readl(s, address), ==, 0); /* SIZE=0. */
        qtest_writel(s, reg + 0x2000, 0x10000);
        g_assert_cmphex(qtest_readl(s, address), ==, expected);
        qtest_writel(s, reg + 0x1000, 1);
        g_assert_cmphex(qtest_readl(s, address), ==,
                        words[n ^ 1] ^ (n >= 4 ? UINT32_MAX : 0));
    }
    /* BASE wraps modulo 16 MiB, preserving the chip select. */
    qtest_writel(s, 0x400d0034, 0x20fff);
    g_assert_cmphex(qtest_readl(s, 0x14000000), ==, 0xface2468);
    g_assert_cmphex(qtest_readl(s, 0x14001000), ==, words[0]);
    g_assert_cmphex(qtest_readl(s, 0x1c000000), ==, words[0]);
    g_assert_cmphex(qtest_readl(s, 0x1d000000), ==, ~words[0]);
    /* Cached reads translate too; maintenance reads/reserved views fail. */
    g_assert_cmphex(qtest_readl(s, 0x10000000), ==, 0xface2468);
    g_assert_cmphex(qtest_readl(s, 0x18000000), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x16000000), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x1e000000), ==, 0);
    qtest_writel(s, 0x1c000000, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(s, 0x1c000000), ==, words[0]);
    qtest_irq_intercept_out_named(s, "/machine/io1", "out-to-pad");
    qtest_writel(s, 0x40023000, 0x80);
    qtest_writel(s, 0x4003001c, 0);
    for (cs = 0; cs < 2; cs++) {
        uint32_t timing = 0x400d000c + cs * 20;
        uint32_t window = 0x1c000000 + cs * 0x1000000;
        uint32_t expected = words[0] ^ (cs ? UINT32_MAX : 0);

        g_assert_cmphex(qtest_readl(s, timing), ==, 0x40000004);
        g_assert_cmphex(qtest_readl(s, timing + 4), ==, 0x1000);
        g_assert_cmphex(qtest_readl(s, timing + 8), ==, 0xa003);
        /* Reject unsupported fast-read atomically, not eight fake SSI bytes. */
        qtest_writel(s, timing + 0x1008, 8);
        g_assert_cmphex(qtest_readl(s, timing + 8), ==, 0xa003);
        /* READ03 still clocks out a byte during a configured dummy phase. */
        qtest_writel(s, timing + 0x2004, 0x20000);
        g_assert_cmphex(qtest_readl(s, window), ==, 0xff000000 | (expected >> 8));
        qtest_writel(s, timing + 0x2004, 0x200); /* Quad data is unsupported. */
        g_assert_cmphex(qtest_readl(s, timing + 4), ==, 0x21000);
        qtest_writel(s, timing + 0x3004, 0x20000);
        qtest_writel(s, timing + 0x3004, 0x1000); /* Prefixless unsupported. */
        g_assert_cmphex(qtest_readl(s, timing + 4), ==, 0x1000);
        qtest_writel(s, timing + 4, 0x9000); /* Suffix clocks discard one byte. */
        g_assert_cmphex(qtest_readl(s, window), ==, 0xff000000 | (expected >> 8));
        qtest_writel(s, timing + 4, 0x1000);
    }
    /* Observe real burst retention, expiry and page-break boundaries. */
    qtest_writel(s, 0x400d000c, 0x40000004);
    g_assert_cmphex(qtest_readl(s, 0x1c000000), ==, words[0]);
    g_assert_false(qtest_get_irq(s, 1));
    qtest_clock_step(s, 5000);
    g_assert_cmphex(qtest_readl(s, 0x1c000004), ==, UINT32_MAX);
    qtest_clock_step(s, 5000);
    g_assert_false(qtest_get_irq(s, 1));
    qtest_clock_step(s, 1000);
    g_assert_true(qtest_get_irq(s, 1));
    qtest_writel(s, 0x400d000c, 0x50000004);
    qtest_readl(s, 0x1c0000f8);
    g_assert_false(qtest_get_irq(s, 1));
    qtest_readl(s, 0x1c0000fc);
    g_assert_true(qtest_get_irq(s, 1));
    qtest_writel(s, 0x400d000c, 0x60000004);
    qtest_readl(s, 0x1c0000fc);
    g_assert_false(qtest_get_irq(s, 1));
    qtest_readl(s, 0x1c0003fc);
    g_assert_true(qtest_get_irq(s, 1));
    qtest_writel(s, 0x400d000c, 0x70000004);
    qtest_readl(s, 0x1c0003fc);
    g_assert_false(qtest_get_irq(s, 1));
    qtest_readl(s, 0x1c000ffc);
    g_assert_true(qtest_get_irq(s, 1));
    qtest_writel(s, 0x400d000c, 0xc0020004); /* MAX_SELECT=64 clocks. */
    qtest_readl(s, 0x1c000000);
    qtest_clock_step(s, 5000);
    qtest_readl(s, 0x1c000004);
    qtest_clock_step(s, 1000);
    g_assert_true(qtest_get_irq(s, 1));
    qtest_writel(s, 0x400d000c, 4); /* No retention with COOLDOWN=0. */
    qtest_readl(s, 0x1c000000);
    g_assert_true(qtest_get_irq(s, 1));
    qtest_writel(s, 0x400d000c, 0x40000000); /* CLKDIV=0 means256. */
    qtest_readl(s, 0x1c000000);
    qtest_clock_step(s, 15000);
    g_assert_false(qtest_get_irq(s, 1));
    qtest_clock_step(s, 2000);
    g_assert_true(qtest_get_irq(s, 1));
    for (cs = 0; cs < 2; cs++) {
        uint32_t select = 4 << cs;
        uint32_t expected = words[0] ^ (cs ? UINT32_MAX : 0);

        g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x01810800);
        /* Queue while disabled; a fifth write is ignored, not overwritten. */
        qtest_writel(s, 0x400d0004, 0x100003);
        for (n = 0; n < 3; n++) {
            qtest_writel(s, 0x400d0004, 0x100000);
        }
        qtest_writel(s, 0x400d0004, 0x77);
        g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x01814400);
        /* ASSERT works even with EN clear. */
        qtest_writel(s, 0x400d2000, select);
        g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x01814400 | select);
        qtest_writel(s, 0x400d2000, 1);
        g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x01813003 | select);
        qtest_writel(s, 0x400d0000, 0); /* In-flight change rejects atomically. */
        g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x01813003 | select);
        g_assert_cmphex(qtest_readl(s, 0x14000000), ==, 0);
        qtest_clock_step(s, 50000);
        g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x01810801 | select);
        /* 8/16/8-bit frames; OE is ignored in single-width mode. */
        qtest_writel(s, 0x400d0004, 0x80000);
        qtest_writel(s, 0x400d0004, 0xc0000);
        qtest_writel(s, 0x400d0004, 0);
        qtest_clock_step(s, 50000);
        g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x018c0801 | select);
        g_assert_cmphex(qtest_readl(s, 0x400d0008), ==, expected & 255);
        g_assert_cmphex(qtest_readl(s, 0x400d0008), ==, (expected >> 8) & 65535);
        g_assert_cmphex(qtest_readl(s, 0x400d0008), ==, expected >> 24);
        qtest_writel(s, 0x400d3000, select | 1);
    }
    /* RX-full stalls even NOPUSH; TX-full drops only the excess entry. */
    qtest_writel(s, 0x400d0004, 0x140003);
    qtest_writel(s, 0x400d0004, 0x140000);
    qtest_writel(s, 0x400d0000, 0x01800005);
    qtest_clock_step(s, 50000);
    for (n = 0; n < 4; n++) {
        qtest_writel(s, 0x400d0004, 0);
    }
    qtest_clock_step(s, 50000);
    g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x01920805);
    qtest_writel(s, 0x400d0004, 0x100000);
    qtest_clock_step(s, 50000);
    g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x01921007);
    g_assert_cmphex(qtest_readl(s, 0x400d0008), ==, 0x67);
    qtest_clock_step(s, 50000);
    g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x018c0805);
    for (n = 0; n < 3; n++) {
        g_assert_cmphex(qtest_readl(s, 0x400d0008), ==,
                       (words[0] >> ((n + 1) * 8)) & 255);
    }
    /* Divisor256 differs from /6; unsupported IWIDTH cannot fill the FIFO. */
    qtest_writel(s, 0x400d0000, 5);
    qtest_writel(s, 0x400d0004, 0x1200f5);
    g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x10805);
    qtest_writel(s, 0x400d0004, 0);
    qtest_clock_step(s, 180000);
    g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x10807);
    qtest_clock_step(s, 2000);
    g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x40805);
    /* Reset cancels pending transfer and restores CS, divisor and FIFOs. */
    qtest_writel(s, 0x400d0004, 0);
    qtest_system_reset(s);
    qtest_clock_step(s, 500000);
    g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x01810800);
    /* AUTO CS0 holds a command/address/data sequence through RX backpressure. */
    qtest_writel(s, 0x400d0004, 0x140003);
    qtest_writel(s, 0x400d0004, 0x140000);
    qtest_writel(s, 0x400d0004, 0x40000);
    qtest_writel(s, 0x400d0004, 0x40000);
    qtest_writel(s, 0x400d0000, 0x01800041);
    qtest_clock_step(s, 100000);
    g_assert_cmphex(qtest_readl(s, 0x400d0000), ==, 0x01880841);
    g_assert_cmphex(qtest_readl(s, 0x400d0008), ==, 0x4567);
    g_assert_cmphex(qtest_readl(s, 0x400d0008), ==, 0x1023);
    qtest_writel(s, 0x400d0000, 0x01800000);
    qtest_writel(s, 0x40060008, 0xacce0001);
    g_assert_cmphex(qtest_readl(s, 0x400d0034), ==, 0x04000000);
    qtest_system_reset(s);
    for (n = 0; n < 8; n++) {
        g_assert_cmphex(qtest_readl(s, 0x400d0034 + n * 4), ==,
                        0x04000000 | ((n & 3) << 10));
    }
    qtest_quit(s);
    for (cs = 0; cs < 2; cs++) {
        unlink(path[cs]);
        g_free(path[cs]);
    }
    rmdir(directory);
}

static void test_qspi_mux(void)
{
    const unsigned truth[4][2] = {{0, 1}, {1, 0}, {0, 0}, {1, 1}};
    QTestState *s = qtest_init("-machine rp2350");
    unsigned pin, source, out, oe;

    qtest_irq_intercept_out_named(s, "/machine/io1", "out-to-pad");
    qtest_writel(s, 0x40023000, 0x80);
    for (pin = 0; pin < 6; pin++) {
        uint32_t ctrl = 0x40030014 + pin * 8;

        for (source = 0; source < 4; source++) {
            unsigned from_out = source & 1, from_oe = source >> 1;

            qtest_set_irq_in(s, "/machine/io1", "from-peri", pin, from_out);
            qtest_set_irq_in(s, "/machine/io1", "from-peri", 48 + pin, from_oe);
            for (out = 0; out < 4; out++) {
                for (oe = 0; oe < 4; oe++) {
                    qtest_writel(s, ctrl, out << 12 | oe << 14);
                    g_assert_cmphex(qtest_readl(s, ctrl - 4), ==,
                        truth[out][from_out] << 9 | truth[oe][from_oe] << 13);
                    g_assert_cmphex(qtest_readl(s, ctrl - 4) & ~0x04022200u,
                                    ==, 0);
                    g_assert_cmpint(qtest_get_irq(s, pin), ==, truth[out][from_out]);
                }
            }
        }
        qtest_writel(s, ctrl, 0x1000); /* Invert live input1 -> output0. */
        qtest_writel(s, ctrl + 0x1000, 0x1000);
        g_assert_cmphex(qtest_readl(s, ctrl), ==, 0);
        qtest_writel(s, ctrl + 0x2000, 0x1f); /* NULL ignores the provider. */
        g_assert_cmphex(qtest_readl(s, ctrl - 4), ==, 0);
        qtest_writel(s, ctrl + 0x3000, 0x1f);
        g_assert_cmphex(qtest_readl(s, ctrl - 4), ==, 0x2200);
        qtest_writel(s, ctrl, 0x6002); /* Unsupported UART + override change. */
        g_assert_cmphex(qtest_readl(s, ctrl), ==, 0);
        g_assert_cmphex(qtest_readl(s, ctrl - 4), ==, 0x2200);
    }
    qtest_writel(s, 0x40022000, 0x80);
    qtest_writel(s, 0x40023000, 0x80);
    g_assert_cmphex(qtest_readl(s, 0x4003001c), ==, 31);
    qtest_writel(s, 0x4003001c, 0);
    g_assert_cmphex(qtest_readl(s, 0x40030018), ==, 0x2200);
    /* Function0 remains unsupported on bank0, even though QSPI supports it. */
    qtest_writel(s, 0x40023000, 0x40);
    qtest_writel(s, 0x40028004, 0);
    g_assert_cmphex(qtest_readl(s, 0x40028004), ==, 31);
    qtest_system_reset(s);
    qtest_writel(s, 0x40023000, 0x80);
    g_assert_cmphex(qtest_readl(s, 0x4003001c), ==, 31);
    qtest_writel(s, 0x4003001c, 0);
    g_assert_cmphex(qtest_readl(s, 0x40030018), ==, 0x2200);
    qtest_quit(s);
}

static void test_usb_dpram(gconstpointer profile)
{
    QTestState *s = qtest_initf(
        "-machine rp2350,silicon-profile=%s",
        (const char *)profile);
    unsigned n;

    g_assert_cmphex(qtest_readl(s, 0x40060048), ==, 0xfc);
    qtest_writel(s, 0x40023000, 0x10000000);
    g_assert_cmphex(qtest_readl(s, 0x40020000) & 0x10000000, ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x40020008) & 0x10000000, ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x5011004c), ==, 0x8000);
    g_assert_cmphex(qtest_readl(s, 0x50110040), ==, 4);
    g_assert_cmphex(qtest_readl(s, 0x50110090), ==, 0);
    for (unsigned context = 0; context < 4; context++) {
        qtest_writel(s, 0x40060048, 0xacce0080); /* DBG only. */
        bootram_dma_word(s, context, 0x50110040, false, 4, false);
        bootram_dma_word(s, context, 0x50110040, true, 0, false);
        bootram_dma_word(s, context, 0x50110090, true, 0, false);
        qtest_writel(s, 0x40060048, 0xacce00ff);
        bootram_dma_word(s, context, 0x50110040, true, 0, true);
        bootram_dma_word(s, context, 0x50110040, false, 0, true);
        bootram_dma_word(s, context, 0x50110040, true, 4, true);
        bootram_dma_word(s, context, 0x50110090, false, 0, true);
    }
    qtest_writel(s, 0x5011004c, 0x48000);
    qtest_writel(s, 0x50100ffc, 0x9362a7c1);
    for (unsigned alias = 0; alias < 4; alias++) {
        uint32_t main = 0x50110040 + alias * 0x1000;
        uint32_t inte = 0x50110090 + alias * 0x1000;
        static const uint32_t unsupported[] = { 1, 2, 0x80000000 };
        unsigned expected = alias == 0 || alias == 2 ? 4 : 0;

        qtest_writel(s, 0x50110040, 4);
        bootram_dma_word(s, 0, main, false, 4, true);
        bootram_dma_word(s, 0, main, true, 0x7ffffff8, true);
        /* Canonical reserved-only write also clears PHY_ISO. */
        g_assert_cmphex(qtest_readl(s, 0x50110040), ==, alias ? 4 : 0);
        qtest_writel(s, 0x50110040, 4);
        bootram_dma_word(s, 0, main, true, 4, true);
        for (unsigned t = 0; t < G_N_ELEMENTS(unsupported); t++) {
            bootram_dma_word(s, 0, main, true, unsupported[t], alias == 3);
            g_assert_cmphex(qtest_readl(s, 0x50110040), ==, expected);
        }
        bootram_dma_word(s, 0, inte, false, 0, true);
        bootram_dma_word(s, 0, inte, true, 0xff000000, true);
        bootram_dma_word(s, 0, inte, true, 0, true);
        for (unsigned bit = 0; bit < 24; bit++) {
            bootram_dma_word(s, 0, inte, true, 1u << bit, alias == 3);
            g_assert_cmphex(qtest_readl(s, 0x50110090), ==, 0);
        }
        g_assert_cmphex(qtest_readl(s, 0x5011004c), ==, 0x48000);
        g_assert_cmphex(qtest_readl(s, 0x50100ffc), ==, 0x9362a7c1);
    }
    bootram_dma_word(s, 0, 0x50110050, false, 0, false); /* SIE_STATUS. */
    bootram_dma_word(s, 0, 0x5011008c, false, 0, false); /* INTR. */
    bootram_dma_word(s, 0, 0x50110094, true, 0, false); /* INTF. */
    qtest_writel(s, 0x50110040, 4);
    for (unsigned width = 0; width < 2; width++) {
        for (unsigned write = 0; write < 2; write++) {
            uint32_t ctrl = 0x007e0001 | width * 4;

            qtest_writel(s, 0x40022000, 4);
            qtest_writel(s, 0x40023000, 4);
            qtest_writel(s, 0x50000480, 3);
            qtest_writel(s, 0x20080004, 0);
            qtest_writel(s, 0x50000000, write ? 0x20080004 : 0x50110040);
            qtest_writel(s, 0x50000004, write ? 0x50110040 : 0x20080004);
            qtest_writel(s, 0x50000008, 1);
            qtest_writel(s, 0x5000000c, ctrl);
            qtest_clock_step(s, 1000);
            g_assert_cmphex(qtest_readl(s, 0x5000000c), ==,
                            ctrl | (write ? 0xa0000000 : 0xc0000000));
            g_assert_cmphex(qtest_readl(s, 0x50110040), ==, 4);
            g_assert_cmphex(qtest_readl(s, 0x20080004), ==, 0);
        }
    }
    qtest_writel(s, 0x50110040, 0);
    qtest_writel(s, 0x40022000, 0x10000000);
    bootram_dma_word(s, 0, 0x50110040, true, 0, false);
    bootram_dma_word(s, 0, 0x50110090, true, 0, false);
    qtest_writel(s, 0x40023000, 0x10000000);
    g_assert_cmphex(qtest_readl(s, 0x50110040), ==, 4);
    g_assert_cmphex(qtest_readl(s, 0x50110090), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x5011004c), ==, 0x8000);
    qtest_writel(s, 0x40060048, 0xacce00fc);
    qtest_writel(s, 0x5011204c, 0x40000);
    g_assert_cmphex(qtest_readl(s, 0x5011004c), ==, 0x48000);
    qtest_writel(s, 0x5011004c, 0x48001); /* START_TRANS remains unsupported. */
    g_assert_cmphex(qtest_readl(s, 0x5011004c), ==, 0x48000);
    qtest_writel(s, 0x5011304c, 0x40000);
    g_assert_cmphex(qtest_readl(s, 0x5011004c), ==, 0x8000);
    /* All 4 KiB, including each end: asymmetric adjacent lane patterns. */
    for (n = 0; n < 4096; n += 4) {
        qtest_writel(s, 0x50100000 + n, 0x39a512e7 ^ n);
    }
    for (n = 0; n < 4096; n += 4) {
        g_assert_cmphex(qtest_readl(s, 0x50100000 + n), ==, 0x39a512e7 ^ n);
        g_assert_cmphex(qtest_readb(s, 0x50100003 + n), ==, 0x39);
        qtest_writeb(s, 0x50100001 + n, 0x64);
        qtest_writew(s, 0x50100002 + n, 0xbd80);
        g_assert_cmphex(qtest_readl(s, 0x50100000 + n), ==,
                        0xbd806400 | ((0xe7 ^ n) & 0xff));
    }
    qtest_writel(s, 0x40060048, 0xacce00f8);
    qtest_writel(s, 0x40060008, 0xacce0001);
    g_assert_cmphex(qtest_readl(s, 0x40060048), ==, 0xfc);
    g_assert_cmphex(qtest_readl(s, 0x50100ffc), ==, 0xbd80641b);
    /* Reset gates the RAM port and rejected writes must not alter it. */
    qtest_writel(s, 0x40022000, 0x10000000);
    qtest_writel(s, 0x50100ffc, 0xdeadbeef);
    qtest_writel(s, 0x40023000, 0x10000000);
    g_assert_cmphex(qtest_readl(s, 0x50100ffc), ==, 0xbd80641b);
    qtest_writel(s, 0x50110040, 0);
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, 0x50110040), ==, 4);
    g_assert_cmphex(qtest_readl(s, 0x50110090), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x5011004c), ==, 0x8000);
    qtest_quit(s);
}

static void test_idle_warp_property(void)
{
    /* Opt-in, startup-only and off by default. */
    const char *args[] = { "", ",idle-warp=off", ",idle-warp=on" };

    for (unsigned i = 0; i < ARRAY_SIZE(args); i++) {
        QTestState *s = qtest_initf("-S -machine rp2350%s "
            "-accel tcg,thread=single -icount shift=3,sleep=off", args[i]);
        QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
            "{'path':'/machine','property':'idle-warp'}}");

        g_assert_cmpint(qdict_get_bool(r, "return"), ==, i == 2);
        qobject_unref(r);
        r = qtest_qmp(s, "{'execute':'qom-set','arguments':"
            "{'path':'/machine','property':'idle-warp','value':%i}}",
            i != 2);
        g_assert_nonnull(strstr(qdict_get_str(qdict_get_qdict(r, "error"),
                                              "desc"), "startup-only"));
        qobject_unref(r);
        qtest_quit(s);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp2350/soc/idle-clock", test_idle_clock);
    qtest_add_func("/rp2350/soc/idle-warp-property",
                   test_idle_warp_property);
    qtest_add_data_func("/rp2350/soc/profile-default", "",
                       test_execution_profile);
    qtest_add_data_func("/rp2350/soc/profile-accurate", ",quick-mode=off",
                       test_execution_profile);
    qtest_add_data_func("/rp2350/soc/profile-quick", ",quick-mode=on",
                       test_execution_profile);
    qtest_add_data_func("/rp2350/soc/profile-accurate-wake-main-expired",
                       ",quick-mode=off,icount-wake=main-expired",
                       test_execution_profile);
    qtest_add_data_func("/rp2350/soc/profile-fast",
                        ",quick-mode=on,fast-mode=on", test_execution_profile);
    qtest_add_data_func("/rp2350/soc/profile-global-overrides",
        ",quick-mode=off -global rp2350-xosc.quick-mode=on "
        "-global rp2350-pll.quick-mode=on -global rp2350-i2c.quick-mode=on "
        "-global rp2350-spi.quick-mode=on -global rp2350-dma.quick-mode=on "
        "-global rp2350-pio-fabric.serial-fast-forward=on",
        test_execution_profile);
    qtest_add_func("/rp2350/soc/quick-pll-eligibility",
                   test_quick_pll_eligibility);
    qtest_add_func("/rp2350/soc/reset-and-dma-port",
                   test_reset_and_dma_port);
    qtest_add_data_func("/rp2350/soc/spi-native-core0", "/machine/core0",
                        test_spi_native);
    qtest_add_data_func("/rp2350/soc/spi-native-core1", "/machine/core1",
                        test_spi_native);
    qtest_add_func("/rp2350/soc/bootram", test_bootram);
    qtest_add_func("/rp2350/soc/bootram-callers", test_bootram_callers);
    qtest_add_func("/rp2350/soc/memory-permissions", test_memory_permissions);
    qtest_add_func("/rp2350/soc/sram-debug-banks", test_sram_debug_banks);
    qtest_add_func("/rp2350/soc/sram-boundary-beats", test_sram_boundary_beats);
    qtest_add_func("/rp2350/soc/dma-transfers", test_dma_transfers);
    qtest_add_func("/rp2350/soc/dma-protection", test_dma_protection);
    qtest_add_data_func("/rp2350/soc/dma-scratch-policy", "a4-control",
                        test_dma_scratch_policy);
    qtest_add_data_func("/rp2350/soc/dma-scratch-policy-a2", "a2",
                        test_dma_scratch_policy);
    qtest_add_func("/rp2350/soc/dma-endpoint-reads", test_dma_endpoint_reads);
    qtest_add_func("/rp2350/soc/dma-scratch-live-policy",
                   test_dma_scratch_live_policy);
    qtest_add_func("/rp2350/soc/psm-processor-selection",
                   test_psm_processor_selection);
    qtest_add_func("/rp2350/soc/psm-sio-stage", test_psm_sio_stage);
    qtest_add_func("/rp2350/soc/dma-mpu", test_dma_mpu);
    qtest_add_func("/rp2350/soc/dma-triggers", test_dma_triggers);
    qtest_add_func("/rp2350/soc/dma-atomic-storage", test_dma_atomic_storage);
    qtest_add_func("/rp2350/soc/dma-sniffer-disabled",
                   test_dma_sniffer_disabled);
    qtest_add_func("/rp2350/soc/dma-pacing", test_dma_pacing);
    qtest_add_data_func("/rp2350/soc/dma-wake-gate", "a4-control",
                        test_dma_wake_gate);
    qtest_add_data_func("/rp2350/soc/dma-wake-gate-a2", "a2",
                        test_dma_wake_gate);
    qtest_add_func("/rp2350/soc/dma-transitions", test_dma_transitions);
    qtest_add_func("/rp2350/soc/hostile-mmio", test_hostile_mmio);
    qtest_add_func("/rp2350/soc/dma-concurrent-policy",
                   test_dma_concurrent_policy);
    qtest_add_func("/rp2350/soc/qmi-translation", test_qmi_translation);
    qtest_add_func("/rp2350/soc/qmi-rv-lanes", test_qmi_rv_lanes);
    qtest_add_func("/rp2350/soc/xip-cache", test_xip_cache);
    qtest_add_data_func("/rp2350/soc/xip-wake-gate", "a4-control",
                        test_xip_wake_gate);
    qtest_add_data_func("/rp2350/soc/xip-wake-gate-a2", "a2",
                        test_xip_wake_gate);
    qtest_add_data_func("/rp2350/soc/qmi-wake-gate", "a4-control",
                        test_qmi_wake_gate);
    qtest_add_data_func("/rp2350/soc/qmi-wake-gate-a2", "a2",
                        test_qmi_wake_gate);
    qtest_add_data_func("/rp2350/soc/xip-stream", "a4-control",
                        test_xip_stream);
    qtest_add_data_func("/rp2350/soc/xip-stream-a2", "a2", test_xip_stream);
    qtest_add_func("/rp2350/soc/qspi-mux", test_qspi_mux);
    qtest_add_data_func("/rp2350/soc/powman", "a4-control", test_powman);
    qtest_add_data_func("/rp2350/soc/powman-a2", "a2", test_powman);
    qtest_add_func("/rp2350/soc/watchdog-scratch", test_watchdog_scratch);
    qtest_add_func("/rp2350/soc/watchdog-countdown", test_watchdog_countdown);
    qtest_add_func("/rp2350/soc/watchdog-idempotent",
                   test_watchdog_idempotent);
    qtest_add_func("/rp2350/soc/watchdog-deadline-reload",
                   test_watchdog_deadline_reload);
    qtest_add_func("/rp2350/soc/watchdog-subsystems", test_watchdog_subsystems);
    qtest_add_data_func("/rp2350/soc/clocks-profile", "a4-control",
                        test_clocks_profile);
    qtest_add_data_func("/rp2350/soc/clocks-profile-a2", "a2",
                        test_clocks_profile);
    qtest_add_func("/rp2350/soc/reset-requests", test_reset_requests);
    qtest_add_func("/rp2350/soc/syscfg-registers",
                   test_syscfg_registers);
    qtest_add_func("/rp2350/soc/syscfg-gate", test_syscfg_gate);
    qtest_add_func("/rp2350/soc/syscfg-policy", test_syscfg_policy);
    qtest_add_data_func("/rp2350/soc/sysinfo-a2", "a2",
                        test_sysinfo_identity);
    qtest_add_data_func("/rp2350/soc/sysinfo-a4-control", "a4-control",
                        test_sysinfo_identity);
    qtest_add_func("/rp2350/soc/clock-dividers", test_clock_dividers);
    qtest_add_data_func("/rp2350/soc/rosc-init", "a4-control",
                        test_rosc_init);
    qtest_add_data_func("/rp2350/soc/rosc-init-a2", "a2",
                        test_rosc_init);
    qtest_add_func("/rp2350/soc/sdk-clock-tree", test_sdk_clock_tree);
    qtest_add_data_func("/rp2350/soc/pll-fbdiv-held-accurate", "off",
                        test_pll_fbdiv_held);
    qtest_add_data_func("/rp2350/soc/pll-fbdiv-held-quick", "on",
                        test_pll_fbdiv_held);
    qtest_add_func("/rp2350/soc/pll-usb-held", test_pll_usb_held);
    qtest_add_func("/rp2350/soc/pll-lifecycle", test_pll_lifecycle);
    qtest_add_func("/rp2350/soc/tick-timebases", test_tick_timebases);
    qtest_add_data_func("/rp2350/soc/ticks-ref-gate", "a4-control",
                        test_ticks_ref_gate);
    qtest_add_data_func("/rp2350/soc/ticks-ref-gate-a2", "a2",
                        test_ticks_ref_gate);
    qtest_add_func("/rp2350/soc/timer-counter", test_timer_counter);
    qtest_add_data_func("/rp2350/soc/dma-external-requests", "a4-control",
                        test_dma_external_requests);
    qtest_add_data_func("/rp2350/soc/dma-external-requests-a2", "a2",
                        test_dma_external_requests);
    qtest_add_data_func("/rp2350/soc/dma-request-policy", "a4-control",
                       test_dma_request_policy);
    qtest_add_data_func("/rp2350/soc/dma-request-policy-a2", "a2",
                       test_dma_request_policy);
    qtest_add_func("/rp2350/soc/dma-request-self-reset",
                   test_dma_request_self_reset);
    qtest_add_func("/rp2350/soc/timer-alarms", test_timer_alarms);
    qtest_add_data_func("/rp2350/soc/timer-wake-gate", "a4-control",
                        test_timer_wake_gate);
    qtest_add_data_func("/rp2350/soc/timer-wake-gate-a2", "a2",
                        test_timer_wake_gate);
    qtest_add_func("/rp2350/soc/sha256", test_sha256);
    qtest_add_data_func("/rp2350/soc/sha-wake-gate", "a4-control",
                        test_sha_wake_gate);
    qtest_add_data_func("/rp2350/soc/sha-wake-gate-a2", "a2",
                        test_sha_wake_gate);
    qtest_add_func("/rp2350/soc/trng-raw", test_trng_raw);
    qtest_add_data_func("/rp2350/soc/trng-wake-gate", "a4-control",
                        test_trng_wake_gate);
    qtest_add_data_func("/rp2350/soc/trng-wake-gate-a2", "a2",
                        test_trng_wake_gate);
    qtest_add_func("/rp2350/soc/trng-deadline-horizon",
                   test_trng_deadline_horizon);
    qtest_add_func("/rp2350/soc/trng-held", test_trng_held);
    qtest_add_func("/rp2350/soc/trng-generation-time",
                   test_trng_generation_time);
    qtest_add_func("/rp2350/soc/otp-fixture", test_otp_fixture);
    qtest_add_func("/rp2350/soc/otp-hard-locks", test_otp_hard_locks);
    qtest_add_func("/rp2350/soc/bootdis-byte-reads",
                   test_bootdis_byte_reads);
    qtest_add_func("/rp2350/soc/otp-fixture-rows",
                   test_otp_fixture_rows);
    qtest_add_data_func("/rp2350/soc/pio-native-wiring", "a4-control",
                        test_pio_native_wiring);
    qtest_add_data_func("/rp2350/soc/pio-native-wiring-a2", "a2",
                        test_pio_native_wiring);
    qtest_add_data_func("/rp2350/soc/pio-native-dma", "a4-control",
                        test_pio_native_dma);
    qtest_add_data_func("/rp2350/soc/pio-native-dma-a2", "a2",
                        test_pio_native_dma);
    qtest_add_data_func("/rp2350/soc/pio-native-policy", "a4-control",
                        test_pio_native_policy);
    qtest_add_data_func("/rp2350/soc/pio-native-policy-a2", "a2",
                        test_pio_native_policy);
    qtest_add_data_func("/rp2350/soc/otp-ecc-halfwords", "a4-control",
                        test_otp_ecc_halfwords);
    qtest_add_data_func("/rp2350/soc/otp-ecc-halfwords-a2", "a2",
                        test_otp_ecc_halfwords);
    qtest_add_func("/rp2350/soc/pad-isolation", test_pad_isolation);
    qtest_add_func("/rp2350/soc/pad-drive-enable", test_pad_drive_enable);
    qtest_add_func("/rp2350/soc/pad-pulls", test_pad_pulls);
    qtest_add_func("/rp2350/soc/io-overrides", test_io_overrides);
    qtest_add_data_func("/rp2350/soc/usb-dpram", "a4-control",
                        test_usb_dpram);
    qtest_add_data_func("/rp2350/soc/usb-dpram-a2", "a2",
                        test_usb_dpram);
    qtest_add_func("/rp2350/soc/sio-inputs", test_sio_inputs);
    qtest_add_func("/rp2350/soc/sio-spinlocks", test_sio_spinlocks);
    qtest_add_data_func("/rp2350/soc/sio-routing", "a4-control",
                        test_sio_routing);
    qtest_add_data_func("/rp2350/soc/sio-routing-a2", "a2",
                        test_sio_routing);
    return g_test_run();
}
