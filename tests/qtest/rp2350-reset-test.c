/*
 * RP2350 reset domains. Datasheet references use printed page numbers.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define MSP 0x20040000
#define MAILBOX 0x20000000
#define ROM_ACCESS 0x40060014
#define PSM_WDSEL 0x40018008
#define WD_CTRL 0x400d8000
#define WD_REASON 0x400d8008
#define WD_SCRATCH 0x400d800c
#define CHIP_RESET 0x4010002c
#define POWMAN_WDSEL 0x40100030
#define AON_SCRATCH 0x401000b0
#define TICK_CTRL 0x40108030
#define TICK_CYCLES 0x40108034

static void wait_for_rom(QTestState *s, unsigned core)
{
    gint64 limit = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

    while (qtest_readl(s, MAILBOX + core * 4) != MSP) {
        g_assert_cmpint(g_get_monotonic_time(), <, limit);
        g_usleep(1000);
    }
    qtest_writel(s, MAILBOX + core * 4, 0);
    /*
     * Core 1 publishes before its idle loop's first fetch from ROM. A caller
     * that then seals or resets would fault that fetch (IBUSERR, lockup), and
     * a slow host makes that likely. Wait until its WFI has retired.
     */
    while (core == 1) {
        QDict *reply = qtest_qmp(s,
            "{'execute':'human-monitor-command','arguments':"
            "{'command-line':'info registers','cpu-index':1}}");
        bool idle = strstr(qdict_get_str(reply, "return"), "R15=00000062");

        qobject_unref(reply);
        if (idle) {
            break;
        }
        g_assert_cmpint(g_get_monotonic_time(), <, limit);
        g_usleep(1000);
    }
}

static QTestState *boot_rom(void)
{
    /*
     * Thumb ROM, not -kernel: exercise the real vector reads at 0 and 4.
     * Both cores publish their incoming SP, then run with a different SP.
     * Core 0 performs one commanded MMIO write; core 1 waits for reset.
     */
    static const uint16_t code[] = {
        0xf04f, 0x4050, 0x6800, /* r0 = SIO.CPUID */
        0xf04f, 0x5100,         /* r1 = MAILBOX */
        0x466a, 0xb088,         /* mov r2, sp; sub sp, #32 */
        0xf841, 0x2020, 0xb928, /* str r2, [r1, r0, lsl #2]; cbnz r0, idle */
        0x688a, 0x2a00, 0xd0fc, /* poll until r2 = [r1, #8] is nonzero */
        0x68cb, 0x6088, 0x6013, /* load data; clear command; str r3, [r2] */
        0xbf30, 0xe7fd,         /* idle: wfi; b idle */
    };
    uint8_t image[32768] = { 0 };
    g_autofree char *path = NULL;
    int fd = g_file_open_tmp("rp2350-reset-XXXXXX.bin", &path, NULL);
    QTestState *s;

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    stl_le_p(image, MSP);
    stl_le_p(image + 4, 0x41);
    for (unsigned i = 0; i < ARRAY_SIZE(code); i++) {
        stw_le_p(image + 64 + i * 2, code[i]);
    }
    g_assert_true(g_file_set_contents(path, (char *)image, sizeof(image),
                                      NULL));
    s = qtest_initf("-M rp2350 -accel tcg,thread=single "
                    "-icount shift=0,sleep=off -bios %s "
                    "-global rp2350-otp.synthetic-fixture=on", path);
    unlink(path);
    wait_for_rom(s, 0);
    wait_for_rom(s, 1);
    return s;
}

static void core0_write(QTestState *s, uint32_t addr, uint32_t value)
{
    qtest_writel(s, MAILBOX + 12, value);
    qtest_writel(s, MAILBOX + 8, addr);
}

static void test_sealed_rom(void)
{
    QTestState *s = boot_rom();

    /*
     * Sections 3.7.5 p170, 10.6.3 p752 and 12.9.7 p1109. Only core 0
     * may read ROM. SYSRESETREQ clears REASON, not the seal or peer.
     */
    qtest_writel(s, WD_CTRL, 1u << 31);
    g_assert_cmphex(qtest_readl(s, WD_REASON), ==, 2);
    qtest_writel(s, ROM_ACCESS, 0xacce0018);
    g_assert_cmphex(qtest_readl(s, ROM_ACCESS), ==, 0x18);
    core0_write(s, 0xe000ed0c, 0x05fa0004);
    wait_for_rom(s, 0);
    g_assert_cmphex(qtest_readl(s, MAILBOX + 4), ==, 0);
    g_assert_cmphex(qtest_readl(s, WD_REASON), ==, 0);
    g_assert_cmphex(qtest_readl(s, ROM_ACCESS), ==, 0x18);
    qtest_quit(s);
}

static void test_core1_vectors(void)
{
    QTestState *s = boot_rom();
    /* Sections 7.4.4 p456 and 10.6.3 pp750-752. Stop execution so we
     * can observe denied vector reads before the first instruction faults. */
    static const struct {
        unsigned force_ns, access;
        bool allowed;
    } cases[] = {
        { 0, 0x28, true },  /* Only Secure privileged core 1. */
        { 2, 0x28, false }, /* FORCE_CORE_NS loses that grant. */
        { 2, 0x22, true },  /* Non-secure privileged core 1. */
        { 0, 0x88, false }, /* Debugger access cannot authorize core 1. */
    };

    qtest_qmp_assert_success(s, "{'execute':'stop'}");
    qtest_writel(s, PSM_WDSEL, 1u << 24);
    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        gint64 limit = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

        qtest_writel(s, 0x40060004, 0xacce0000 | cases[i].force_ns);
        qtest_writel(s, ROM_ACCESS, 0xacce0000 | cases[i].access);
        qtest_writel(s, WD_CTRL, 1u << 31);
        for (;;) {
            QDict *reply = qtest_qmp(s,
                "{'execute':'human-monitor-command','arguments':"
                "{'command-line':'info registers','cpu-index':1}}");
            const char *regs = qdict_get_str(reply, "return");
            bool match = cases[i].allowed ?
                strstr(regs, "R13=20040000") && strstr(regs, "R15=00000040") :
                strstr(regs, "R13=00000000") && strstr(regs, "R15=00000000");

            qobject_unref(reply);
            if (match) {
                break;
            }
            g_assert_cmpint(g_get_monotonic_time(), <, limit);
            g_usleep(1000);
        }
    }
    qtest_quit(s);
}

/* A display transfer: CH1, word, INCR_READ, CHAIN_TO=self, PIO0_TX1, quiet.
 * Leave SM1 stopped so FLEVEL and unused credits are observable. */
static void display_tx(QTestState *s, uint32_t word)
{
    gint64 limit = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

    qtest_writel(s, 0x40023000, 0x804); /* release PIO0 and DMA */
    g_assert_cmphex(qtest_readl(s, 0x5020000c), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x50000840), ==, 0);
    qtest_writel(s, 0x20081000, word);
    qtest_writel(s, 0x50000040, 0x20081000);
    qtest_writel(s, 0x50000044, 0x50200014);
    qtest_writel(s, 0x50000048, 1);
    qtest_writel(s, 0x5000004c, 0x822019);
    while (qtest_readl(s, 0x5000004c) & (1u << 26)) {
        g_assert_cmpint(g_get_monotonic_time(), <, limit);
    }
    g_assert_cmphex(qtest_readl(s, 0x5000004c), ==, 0x822019);
    g_assert_cmphex(qtest_readl(s, 0x5020000c), ==, 0x100);
    g_assert_cmpuint(qtest_readl(s, 0x50000840), >, 0);
}

/*
 * RP2350 sections 7.4.1 pp453-454, 7.4.4 p456: start at PROC_COLD.
 * Check non-default values first, including an OTP page with factory locks.
 * Section 7.4.1 resets memory controllers, not a documented SRAM wipe.
 * Keep RAM in this model; physical retention is unmeasured. The ROM must overwrite each cleared mailbox after reset.
 */
static void test_all_stages(gconstpointer data)
{
    bool timed = GPOINTER_TO_INT(data) & 1;
    bool chip = GPOINTER_TO_INT(data) & 2;
    QTestState *s = boot_rom();
    static const struct {
        uint32_t addr, before, after;
    } regs[] = {
        { 0x40010040, 0x20000, 0x10000 }, /* SYS_DIV, 8.1.7 p490 */
        { 0x40020000, 0, 0x1fffffff },    /* RESET, 7.5.3 pp459-460 */
        { 0x40020004, 4, 0 },             /* RESETS.WDSEL */
        { 0x40120000, 0xf, 5 },           /* SW_LOCK0, 13.9 p1197 */
        { 0xd0000190, 0x21, 0 },          /* PERI_NONSEC, 3.1.11 p74 */
        { TICK_CYCLES, 12, 0 },           /* TICKS, 8.5.2 p526 */
    };

    for (unsigned i = 0; i < ARRAY_SIZE(regs); i++) {
        qtest_writel(s, regs[i].addr, regs[i].before);
        g_assert_cmphex(qtest_readl(s, regs[i].addr), ==, regs[i].before);
    }
    /* SIO spinlock 30 (3.1.11 p63), ACCESSCTRL (10.6.3 pp743-752). */
    g_assert_cmphex(qtest_readl(s, 0xd0000178), ==, 1u << 30);
    qtest_writel(s, ROM_ACCESS, 0xacce0018);
    qtest_writel(s, 0x40060000, 0xacce0008);
    g_assert_cmphex(qtest_readl(s, ROM_ACCESS), ==, 0x18);
    g_assert_cmphex(qtest_readl(s, 0x40060000), ==, 0xc);
    for (unsigned i = 0; i < 8; i++) {
        qtest_writel(s, WD_SCRATCH + 4 * i, 0x12340000 + i);
    }
    for (unsigned i = 0; i < 12; i++) {
        qtest_writel(s, AON_SCRATCH + 4 * i, 0xabcd0000 + i);
    }
    if (timed && chip) {
        display_tx(s, 0x12345678);
        /* Firmware can hold PROC1 and DMA through reset (7.4.4 pp455-457,
         * 7.5.3 p459). Disable without changing TREQ_SEL so this test
         * keeps credits even on models with rebind-clears-dreq enabled. */
        qtest_writel(s, WD_CTRL, 0);
        qtest_writel(s, 0x40018004, 1u << 24);
        g_assert_cmphex(qtest_readl(s, 0x4001800c), ==, 0xffffff);
        qtest_writel(s, 0x50000050, 0x822018);
        qtest_writel(s, 0x50000464, 0xffff);
        g_assert_cmphex(qtest_readl(s, 0x50000464), ==, 0);
        g_assert_cmpuint(qtest_readl(s, 0x50000840), >, 0);
        qtest_writel(s, 0x40022000, 4);
        g_assert_cmphex(qtest_readl(s, 0x40020008) & 4, ==, 0);
    }
    qtest_writel(s, CHIP_RESET, 0x5afe0001); /* DOUBLE_TAP */
    qtest_writel(s, PSM_WDSEL, 0x01ffffff);
    qtest_writel(s, POWMAN_WDSEL, chip ? 0x5afe1000 : 0x5afe0000);
    g_assert_cmphex(qtest_readl(s, PSM_WDSEL), ==, 0x01ffffff);
    g_assert_cmphex(qtest_readl(s, POWMAN_WDSEL), ==, chip ? 0x1000 : 0);
    if (timed) {
        /*
         * A timed reset: remove boot overrides, start tick4, LOAD 1000,
         * then ENABLE without TRIGGER. Sections 8.5.2 pp525-526,
         * 12.15.2.3 p1169 and 12.9.7 pp1108-1109.
         */
        qtest_writel(s, WD_CTRL, 0);
        qtest_writel(s, WD_SCRATCH + 16, 0);
        for (unsigned i = 8; i < 12; i++) {
            qtest_writel(s, AON_SCRATCH + 4 * i, 0);
        }
        qtest_writel(s, TICK_CTRL, 1);
        g_assert_cmphex(qtest_readl(s, TICK_CTRL), ==, 3);
        qtest_writel(s, 0x4000a014, 1); /* SYSCFG.AUXCTRL SET */
        qtest_writel(s, WD_CTRL + 4, 1000);
        core0_write(s, WD_CTRL, 1u << 30);
    } else {
        core0_write(s, WD_CTRL, 1u << 31);
    }
    if (chip) {
        QDict *event = qtest_qmp_eventwait_ref(s, "RESET");
        QDict *info = qdict_get_qdict(event, "data");

        g_assert_true(qdict_get_bool(info, "guest"));
        g_assert_cmpstr(qdict_get_str(info, "reason"), ==, "guest-reset");
        qobject_unref(event);
    }
    wait_for_rom(s, 0);
    wait_for_rom(s, 1);
    g_assert_cmphex(qtest_readl(s, 0x40018004), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0x4001800c), ==, 0x1ffffff);
    for (unsigned i = 0; i < ARRAY_SIZE(regs); i++) {
        g_assert_cmphex(qtest_readl(s, regs[i].addr), ==, regs[i].after);
    }
    g_assert_cmphex(qtest_readl(s, TICK_CTRL), ==, 0);
    g_assert_cmphex(qtest_readl(s, 0xd000005c), ==, 0);
    g_assert_cmphex(qtest_readl(s, ROM_ACCESS), ==, 0xff);
    g_assert_cmphex(qtest_readl(s, 0x40060000), ==, 4);

    /*
     * Sections 7.2-7.3.1 pp450-451 (Table 560), 12.9.4-5 p1106 and
     * 12.9.7 pp1108-9: only a chip reset resets the watchdog itself.
     * A PSM restart retains FORCE/TIMER and watchdog scratch. A hardware
     * reset clears REASON; the chip cause lives in POWMAN instead.
     */
    g_assert_cmphex(qtest_readl(s, WD_CTRL), ==,
                    chip ? 0x07000000 : timed ? 0x40000000 : 0);
    g_assert_cmphex(qtest_readl(s, WD_REASON), ==, chip ? 0 : timed ? 1 : 2);
    g_assert_cmphex(qtest_readl(s, PSM_WDSEL), ==, chip ? 0 : 0x01ffffff);
    for (unsigned i = 0; i < 8; i++) {
        g_assert_cmphex(qtest_readl(s, WD_SCRATCH + 4 * i), ==,
                        chip || (timed && i == 4) ? 0 : 0x12340000 + i);
    }
    /*
     * Section 6.4 pp426-429,443-444; Table 560 p451. RESET_PSM leaves
     * POWMAN (including WDSEL), DOUBLE_TAP and all AON words intact.
     * PSM alone leaves the previous debugger chip cause unchanged.
     */
    g_assert_cmphex(qtest_readl(s, CHIP_RESET), ==,
                    chip ? 0x10000001 : 0x80001);
    g_assert_cmphex(qtest_readl(s, POWMAN_WDSEL), ==, chip ? 0x1000 : 0);
    for (unsigned i = 0; i < 12; i++) {
        g_assert_cmphex(qtest_readl(s, AON_SCRATCH + 4 * i), ==,
                        timed && i >= 8 ? 0 : 0xabcd0000 + i);
    }
    if (timed && chip) {
        display_tx(s, 0x89abcdef);
    }
    qtest_quit(s);
}

static void test_watchdog_levels(void)
{
    QTestState *s = boot_rom();
    /*
     * Sections 6.4 pp426-429 (Tables 521-522), 7.3.1 p451 and 7.4.4 p456.
     * CLOCKS qualifies, PSM_READY does not. Use successive resets to check
     * replacement of last cause and that POWMAN resets its own registers
     * only for RESET_POWMAN[_ASYNC].
     */
    static const struct {
        unsigned first, selection, cause, remaining;
    } cases[] = {
        { 20, 0x1000, 19, 0x1000 }, /* XIP */
        { 6,  0x1000, 19, 0x1000 }, /* PSM_READY */
        { 5,  0x1000, 28, 0x1000 }, /* CLOCKS */
        { 5,  0x0100, 24, 0x0100 },
        { 5,  0x0010, 23, 0 },
        { 5,  0x0001, 22, 0 },
    };

    qtest_writel(s, AON_SCRATCH + 44, 0x76543210);
    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        unsigned first = cases[i].first;

        /* Sections 4.3.1 p314, 4.4.5 p320, 8.1.7 p490, 13.9 p1197. */
        qtest_writel(s, 0x400e0800, 1);
        qtest_writel(s, 0x400c8000, 0x80);
        qtest_writel(s, 0x40010040, 0x20000);
        qtest_writel(s, 0x40120000, 0xf);
        qtest_writel(s, POWMAN_WDSEL, 0x5afe0000 | cases[i].selection);
        qtest_writel(s, PSM_WDSEL, 1u << first);
        core0_write(s, WD_CTRL, 1u << 31);
        wait_for_rom(s, 0);
        wait_for_rom(s, 1);
        g_assert_cmphex(qtest_readl(s, CHIP_RESET), ==, 1u << cases[i].cause);
        g_assert_cmphex(qtest_readl(s, POWMAN_WDSEL), ==, cases[i].remaining);
        g_assert_cmphex(qtest_readl(s, AON_SCRATCH + 44), ==, 0x76543210);
        g_assert_cmphex(qtest_readl(s, 0x400e0800), ==, first == 20);
        g_assert_cmphex(qtest_readl(s, 0x400c8000), ==, 0x83);
        g_assert_cmphex(qtest_readl(s, 0x40010040), ==,
                        first > 5 ? 0x20000 : 0x10000);
        g_assert_cmphex(qtest_readl(s, 0x40120000), ==, first > 5 ? 0xf : 5);
    }
    qtest_quit(s);
}

static const struct DreqReset {
    const char *name;
    uint32_t wdsel;
    bool chip, rx;
} dreq_resets[] = {
    { "/rp2350-reset/chip-dreq", 0x01ffffff, true, false },
    { "/rp2350-reset/psm-cold-tx", 1, false, false },
    { "/rp2350-reset/psm-cold-rx", 1, false, true },
    { "/rp2350-reset/psm-resets-tx", 1u << 4, false, false },
    { "/rp2350-reset/psm-resets-rx", 1u << 4, false, true },
};

/*
 * RP2350 sections 7.3.1 p451, 7.4.1 pp453-454, 7.5.3 p459 and
 * 12.6.10 Table 1301 p1057. Chip reset and PSM RESETS or earlier reset
 * both sides of the handshake. Neither endpoint may do that alone.
 */
static void test_dreq_reset(gconstpointer data)
{
    const struct DreqReset *reset = data;
    uint32_t ctrl = reset->rx ? 0x80009 : 9;
    QTestState *s = qtest_init("-M rp2350");

    for (unsigned i = 0; i < 3; i++) {
        uint32_t word = 0xb62d84a1 + 2 * i;

        if (i) {
            qtest_writel(s, PSM_WDSEL, reset->wdsel);
            qtest_writel(s, POWMAN_WDSEL, reset->chip ? 0x5afe1000 : 0x5afe0000);
            qtest_writel(s, WD_CTRL, 1u << 31);
            if (reset->chip) {
                qtest_qmp_eventwait(s, "RESET");
                g_assert_cmphex(qtest_readl(s, CHIP_RESET), ==, 1u << 28);
            } else {
                g_assert_cmphex(qtest_readl(s, CHIP_RESET), ==, 1u << 19);
                g_assert_cmphex(qtest_readl(s, WD_REASON), ==, 2);
                g_assert_cmphex(qtest_readl(s, PSM_WDSEL), ==, reset->wdsel);
            }
        }
        qtest_writel(s, 0x40023000, 0x3804); /* Release DMA and PIO. */
        g_assert_cmphex(qtest_readl(s, 0x40020008), ==, 0x3804);
        g_assert_cmphex(qtest_readl(s, 0x50000800), ==, 0);
        g_assert_cmphex(qtest_readl(s, 0x5020000c), ==, 0);
        if (reset->rx) {
            /* PULL; MOV ISR, OSR; PUSH. DMA takes only the first word. */
            static const uint16_t insns[] = { 0x80a0, 0xa0c7, 0x8020 };

            for (unsigned n = 0; n < 2; n++) {
                qtest_writel(s, 0x50200010, word + n);
                for (unsigned k = 0; k < ARRAY_SIZE(insns); k++) {
                    qtest_writel(s, 0x502000d8, insns[k]);
                    qtest_clock_step(s, 1000);
                }
            }
            g_assert_cmphex(qtest_readl(s, 0x5020000c), ==, 0x20);
            qtest_writel(s, 0x50000000, 0x50200020); /* PIO0 RX0 */
            qtest_writel(s, 0x50000004, 0x20081000);
        } else {
            qtest_writel(s, 0x20081000, word);
            qtest_writel(s, 0x50000000, 0x20081000);
            qtest_writel(s, 0x50000004, 0x50200010); /* PIO0 TX0 */
        }
        qtest_writel(s, 0x50000008, 1);
        qtest_writel(s, 0x5000000c, ctrl);
        qtest_clock_step(s, 10000);
        g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, ctrl);
        g_assert_cmphex(qtest_readl(s, 0x5020000c), ==, reset->rx ? 0x10 : 1);
        g_assert_cmpuint(qtest_readl(s, 0x50000800), ==, reset->rx ? 1 : 3);
        if (reset->rx) {
            g_assert_cmphex(qtest_readl(s, 0x20081000), ==, word);
        }
        if (i == 1) {
            /* Also recover a previously blocked, now unbound DMA source. */
            qtest_writel(s, 0x40022000, 4);
            qtest_writel(s, 0x40023000, 4);
            qtest_writel(s, 0x5000000c, ctrl);
            g_assert_cmphex(qtest_readl(s, 0x5000000c), ==, 0);
        }
    }
    /* PIO alone invalidates the live offers. DMA must refuse reconciliation. */
    qtest_writel(s, 0x40022000, 0x800);
    qtest_writel(s, 0x40023000, 0x800);
    qtest_writel(s, 0x50000800, 0);
    g_assert_cmpuint(qtest_readl(s, 0x50000800), ==, reset->rx ? 1 : 3);
    qtest_quit(s);
}

static void test_diverted_reset(void)
{
    QTestState *s = qtest_init("-M rp2350");

    qtest_qmp_assert_success(s, "{'execute':'set-action','arguments':"
                             "{'reboot':'shutdown','shutdown':'pause'}}");
    qtest_writel(s, PSM_WDSEL, 0x01ffffff);
    qtest_writel(s, POWMAN_WDSEL, 0x5afe1000);
    qtest_writel(s, WD_SCRATCH, 0x12345678);
    qtest_writel(s, WD_CTRL, 1u << 31);
    qtest_qmp_eventwait(s, "SHUTDOWN");
    g_assert_cmphex(qtest_readl(s, CHIP_RESET), ==, 1u << 19);
    g_assert_cmphex(qtest_readl(s, WD_SCRATCH), ==, 0x12345678);

    /* No chip reset occurred. The next host reset uses the debug fixture. */
    qtest_qmp_assert_success(s, "{'execute':'set-action','arguments':"
                             "{'reboot':'reset'}}");
    qtest_system_reset(s);
    g_assert_cmphex(qtest_readl(s, CHIP_RESET), ==, 1u << 19);
    g_assert_cmphex(qtest_readl(s, WD_SCRATCH), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(s, POWMAN_WDSEL), ==, 0);
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp2350-reset/sealed-rom", test_sealed_rom);
    qtest_add_func("/rp2350-reset/core1-vectors", test_core1_vectors);
    qtest_add_data_func("/rp2350-reset/psm-force", GINT_TO_POINTER(0),
                        test_all_stages);
    qtest_add_data_func("/rp2350-reset/psm-timer", GINT_TO_POINTER(1),
                        test_all_stages);
    qtest_add_data_func("/rp2350-reset/chip-force", GINT_TO_POINTER(2),
                        test_all_stages);
    qtest_add_data_func("/rp2350-reset/firmware-timer", GINT_TO_POINTER(3),
                        test_all_stages);
    qtest_add_func("/rp2350-reset/watchdog-levels", test_watchdog_levels);
    for (unsigned i = 0; i < ARRAY_SIZE(dreq_resets); i++) {
        qtest_add_data_func(dreq_resets[i].name, &dreq_resets[i],
                            test_dreq_reset);
    }
    qtest_add_func("/rp2350-reset/diverted", test_diverted_reset);
    return g_test_run();
}
