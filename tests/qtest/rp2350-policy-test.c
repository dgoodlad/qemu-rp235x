/*
 * RP2350 Non-secure policy and startup checks. Non-secure bus accesses come
 * from a DMA channel configured Non-secure and privileged: libqtest accesses
 * carry no security attributes and always count as Secure.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qemu/bswap.h"

#define ACCESSCTRL      0x40060000u
#define RESETS          0x40020000u
#define DMA             0x50000000u
#define SCRATCH         0x20081000u

/* ACCESSCTRL word: all masters, Secure, and Non-secure privileged. */
#define NS_OPEN         0xacce00feu
/* All masters, Secure only. */
#define NS_CLOSED       0xacce00fcu

static void release_reset(QTestState *s, unsigned bit)
{
    qtest_writel(s, RESETS + 0x3000, 1u << bit);
}

/*
 * One word through DMA channel 0 as Non-secure, privileged. Returns the
 * channel's busy and AHB, read and write error bits: zero if it was admitted.
 */
static uint32_t ns_dma(QTestState *s, uint32_t src, uint32_t dst)
{
    qtest_writel(s, DMA + 0x480, 1); /* SECCFG_CH0: Non-secure, privileged. */
    qtest_writel(s, DMA + 0x0, src);
    qtest_writel(s, DMA + 0x4, dst);
    qtest_writel(s, DMA + 0x8, 1);
    /* EN, word, unpaced; the write-one-to-clear read and write error bits
     * keep a faulted earlier access from blocking this one. */
    qtest_writel(s, DMA + 0xc, 0x607e0009);
    qtest_clock_step(s, 1000);
    return qtest_readl(s, DMA + 0xc) & 0xe4000000;
}

/* A read that may fault; *value is zero unless it completed. */
static uint32_t ns_try_read(QTestState *s, uint32_t addr, uint32_t *value)
{
    uint32_t faults;

    qtest_writel(s, SCRATCH + 4, 0);
    faults = ns_dma(s, addr, SCRATCH + 4);
    *value = qtest_readl(s, SCRATCH + 4);
    return faults;
}

static uint32_t ns_read(QTestState *s, uint32_t addr)
{
    uint32_t value;

    g_assert_cmphex(ns_try_read(s, addr, &value), ==, 0);
    return value;
}

static void ns_write(QTestState *s, uint32_t addr, uint32_t value)
{
    qtest_writel(s, SCRATCH, value);
    g_assert_cmphex(ns_dma(s, SCRATCH, addr), ==, 0);
}

/*
 * Datasheet 10.6.2.2 (p742): the reset controls for a peripheral are
 * Non-secure-accessible if and only if the peripheral is. RESETS bit order
 * is 7.5.3 (p459) RESETS.RESET; each peripheral's policy word is its
 * ACCESSCTRL register (10.6.3, p743 onwards).
 */
static void test_resets_follow_peripheral_policy(void)
{
    /* RESETS bit, ACCESSCTRL offset; JTAG has no bus peripheral. */
    static const struct { unsigned bit; uint32_t policy; } peripheral[] = {
        { 0, 0x7c },  /* ADC */      { 1, 0x78 },  /* BUSCTRL */
        { 2, 0x44 },  /* DMA */      { 3, 0x80 },  /* HSTX */
        { 4, 0x84 },  /* I2C0 */     { 5, 0x88 },  /* I2C1 */
        { 6, 0x68 },  /* IO_BANK0 */ { 7, 0x6c },  /* IO_QSPI: IO_BANK1 */
        { 9, 0x70 },  /* PADS_BANK0 */ { 10, 0x74 }, /* PADS_QSPI */
        { 11, 0x4c }, /* PIO0 */     { 12, 0x50 }, /* PIO1 */
        { 13, 0x54 }, /* PIO2 */     { 14, 0xcc }, /* PLL_SYS */
        { 15, 0xd0 }, /* PLL_USB */  { 16, 0x8c }, /* PWM */
        { 17, 0xb8 }, /* SHA256 */   { 18, 0x90 }, /* SPI0 */
        { 19, 0x94 }, /* SPI1 */     { 20, 0xbc }, /* SYSCFG */
        { 21, 0x60 }, /* SYSINFO */  { 22, 0xac }, /* TBMAN */
        { 23, 0x98 }, /* TIMER0 */   { 24, 0x9c }, /* TIMER1 */
        { 25, 0xb4 }, /* TRNG */     { 26, 0xa0 }, /* UART0 */
        { 27, 0xa4 }, /* UART1 */    { 28, 0x48 }, /* USBCTRL */
    };
    QTestState *s = qtest_init("-machine rp2350");

    release_reset(s, 2); /* DMA carries the Non-secure accesses. */
    qtest_writel(s, ACCESSCTRL + 0x64, NS_OPEN); /* RESETS itself. */
    for (unsigned i = 0; i < ARRAY_SIZE(peripheral); i++) {
        qtest_writel(s, ACCESSCTRL + peripheral[i].policy, NS_CLOSED);
    }

    /* Every peripheral is Secure-only, so Non-secure sees no reset bits. */
    g_assert_cmphex(ns_read(s, RESETS), ==, 0);

    /* Granting one peripheral exposes exactly its reset bit. */
    for (unsigned i = 0; i < ARRAY_SIZE(peripheral); i++) {
        uint32_t policy = ACCESSCTRL + peripheral[i].policy;

        qtest_writel(s, policy, NS_OPEN);
        /* DMA was released above to carry these reads, so it reads as 0. */
        g_assert_cmphex(ns_read(s, RESETS), ==,
                        peripheral[i].bit == 2 ? 0 : 1u << peripheral[i].bit);
        qtest_writel(s, policy, NS_CLOSED);
    }
    g_assert_cmphex(ns_read(s, RESETS), ==, 0);

    /*
     * A Non-secure write to a hidden bit is ignored; a granted bit works.
     * Everything starts in reset: TIMER0 is granted, TRNG is not.
     */
    qtest_writel(s, ACCESSCTRL + 0x98, NS_OPEN);
    ns_write(s, RESETS + 0x3000, (1u << 25) | (1u << 23)); /* Clear. */
    g_assert_cmphex(qtest_readl(s, RESETS) & ((1u << 25) | (1u << 23)), ==,
                    1u << 25);
    g_assert_cmphex(ns_read(s, RESETS), ==, 0); /* TIMER0 out, TRNG hidden. */

    /* RESET_DONE: TRNG is out of reset for Secure code, hidden from Non-secure. */
    release_reset(s, 25);
    g_assert_cmphex(qtest_readl(s, RESETS + 8) & (1u << 25), ==, 1u << 25);
    g_assert_cmphex(ns_read(s, RESETS + 8), ==, 1u << 23);

    /*
     * The DMA bit carries the accesses above, so the request register could
     * not tell it hidden from granted. RESET_DONE can: DMA is out of reset
     * and ready, and visible exactly when its policy word grants Non-secure.
     */
    g_assert_cmphex(qtest_readl(s, RESETS + 8) & (1u << 2), ==, 1u << 2);
    g_assert_cmphex(ns_read(s, RESETS + 8) & (1u << 2), ==, 0);
    qtest_writel(s, ACCESSCTRL + 0x44, NS_OPEN);
    g_assert_cmphex(ns_read(s, RESETS + 8), ==, (1u << 23) | (1u << 2));
    qtest_writel(s, ACCESSCTRL + 0x44, NS_CLOSED);

    /*
     * WDSEL (offset 4) is masked the same way: Non-secure code reads and
     * writes only the bits of peripherals it can reach. TIMER0 and DMA are
     * granted; TRNG is not.
     */
    qtest_writel(s, ACCESSCTRL + 0x44, NS_OPEN);
    g_assert_cmphex(qtest_readl(s, RESETS + 4), ==, 0);
    ns_write(s, RESETS + 4, 0x1fffffff);
    g_assert_cmphex(qtest_readl(s, RESETS + 4), ==, (1u << 23) | (1u << 2));
    /* Secure sets more through the SET alias, keeping bits 23 and 2. */
    qtest_writel(s, RESETS + 0x2004, 1u << 25 | 1u << 9);
    g_assert_cmphex(qtest_readl(s, RESETS + 4), ==,
                    1u << 25 | 1u << 23 | 1u << 9 | 1u << 2);
    /* Non-secure reads only the granted bits, TIMER0 and DMA. */
    g_assert_cmphex(ns_read(s, RESETS + 4), ==, 1u << 23 | 1u << 2);
    /* With DMA hidden again, a Non-secure write of 0 clears only TIMER0. */
    qtest_writel(s, ACCESSCTRL + 0x44, NS_CLOSED);
    ns_write(s, RESETS + 4, 0);
    g_assert_cmphex(qtest_readl(s, RESETS + 4), ==,
                    1u << 25 | 1u << 9 | 1u << 2);
    qtest_quit(s);
}

/*
 * Erratum RP2350-E3 (datasheet D.1.1, p1351): "RP2350 A2, QFN-60 package
 * only". In that package GPIO_NSMASK reaches PADS_BANK0 through a remap, and
 * GPIO8's pad register follows GPIO_NSMASK0 bit 17. Everywhere else
 * (10.6.1, p740) pad register n follows bit n.
 */
static void test_gpio_nsmask_e3_scope(void)
{
    static const struct {
        const char *args;
        unsigned bit; /* GPIO_NSMASK0 bit that unlocks GPIO8's pad register */
    } cases[] = {
        { "-machine rp2350,silicon-profile=a2", 17 }, /* QFN-60 */
        { "-machine rp2350,silicon-profile=a2,"
          "board=touch-lcd-3-5", 8 },                              /* QFN-80 */
        { "-machine rp2350,board=touch-lcd-3-5", 8 },
        { "-machine rp2350", 8 },                      /* QFN-60 */
    };
    const uint32_t gpio8_pad = 0x40038000 + 4 * (8 + 1);

    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        QTestState *s = qtest_init(cases[i].args);
        uint32_t reset_value;

        release_reset(s, 2); /* DMA */
        release_reset(s, 9); /* PADS_BANK0 */
        qtest_writel(s, ACCESSCTRL + 0x70, NS_OPEN);
        reset_value = qtest_readl(s, gpio8_pad);
        g_assert_cmphex(reset_value, !=, 0);
        for (unsigned bit = 0; bit < 32; bit++) {
            qtest_writel(s, ACCESSCTRL + 0xc, 1u << bit);
            g_assert_cmphex(ns_read(s, gpio8_pad), ==,
                            bit == cases[i].bit ? reset_value : 0);
        }
        qtest_quit(s);
    }
}

/*
 * Datasheet 10.6.1 (p740): GPIO_NSMASK layout matches SIO, and
 * GPIO_NSMASK1 (10.6.3, p751) holds USB_DP 24, USB_DM 25, QSPI_SCK 26,
 * QSPI_CSN 27 and QSPI_SD0..3 28..31. The IO_QSPI STATUS and CTRL registers
 * of each (9.11.2, p682) are Non-secure-accessible only if its bit is set;
 * otherwise they read as zero. The model does not implement the USBPHY
 * registers, so an admitted access to them faults at the device while a
 * hidden one reads zero without a fault.
 */
static void test_gpio_nsmask_qspi_usb(void)
{
    QTestState *s = qtest_init("-machine rp2350");

    release_reset(s, 2); /* DMA */
    release_reset(s, 7); /* IO_QSPI */
    qtest_writel(s, ACCESSCTRL + 0x6c, NS_OPEN); /* IO_BANK1 */
    /* IO_QSPI: DP, DM, SCLK, SS, SD0..SD3, each a STATUS and CTRL pair. */
    for (unsigned granted = 0; granted < 8; granted++) {
        qtest_writel(s, ACCESSCTRL + 0x10, 1u << (24 + granted));
        for (unsigned reg = 0; reg < 16; reg++) {
            unsigned pin = reg / 2;
            uint32_t value;
            uint32_t faults = ns_try_read(s, 0x40030000 + 4 * reg, &value);

            if (pin != granted) {
                g_assert_cmphex(faults, ==, 0);
                g_assert_cmphex(value, ==, 0);
            } else if (pin < 2) {
                g_assert_cmphex(faults, !=, 0); /* USBPHY is unmodelled. */
            } else {
                g_assert_cmphex(faults, ==, 0);
                if (reg & 1) {
                    g_assert_cmphex(value, ==, 0x1f);
                }
            }
        }
    }
    qtest_quit(s);
}

/* A guest that stores PPB.CPUID at 0x20000080, then spins. */
static char *cpuid_image(void)
{
    /* ldr r0,=0xe000ed00; ldr r1,[r0]; ldr r2,=0x20000080; str r1,[r2]; b . */
    const uint32_t code[] = { 0x68014802, 0x60114a02, 0xbf00e7fe,
                              0xe000ed00, 0x20000080 };
    uint8_t image[64 + sizeof(code)];
    char *path = NULL;
    int fd = g_file_open_tmp("rp2350-cpuid-XXXXXX.bin", &path, NULL);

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
    return path;
}

static uint32_t wait_for_cpuid(QTestState *s)
{
    gint64 limit = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

    while (qtest_readl(s, 0x20000080) == 0) {
        g_assert_cmpint(g_get_monotonic_time(), <, limit);
        g_usleep(1000);
    }
    return qtest_readl(s, 0x20000080);
}

/*
 * PPB.CPUID reset value 0x411fd210 for the RP2350's Cortex-M33 (datasheet
 * 3.7.5 List of registers, p169). Appendix C.2.1 and C.3.1 (p1349-1350) list
 * no change for A3 or A4. The guest reads it as a Secure Arm core would:
 * the PPB is core-private, so libqtest cannot reach it.
 */
static void test_cpuid_all_profiles(void)
{
    const char *profiles[] = { "", ",silicon-profile=a2",
                               ",silicon-profile=a4-control",
                               ",board=touch-lcd-3-5" };
    g_autofree char *path = cpuid_image();

    for (unsigned i = 0; i < ARRAY_SIZE(profiles); i++) {
        QTestState *s = qtest_initf("-machine rp2350%s "
            "-accel tcg,thread=single -icount shift=0,sleep=off -kernel %s",
            profiles[i], path);

        g_assert_cmphex(wait_for_cpuid(s), ==, 0x411fd210);
        qtest_quit(s);
    }
    unlink(path);
}

/*
 * Run QEMU with the machine and ARGS and return its stderr. A machine that
 * starts instead of refusing never exits (-S), so wait up to ten seconds, then
 * kill it and fail rather than hang.
 */
static char *run_to_exit(const char *args, int *exit_status)
{
    g_autofree char *binary = g_shell_quote(qtest_qemu_binary(NULL));
    g_autofree char *command = g_strdup_printf(
        "%s -machine rp2350 %s -display none -nodefaults -S",
        binary, args);
    g_auto(GStrv) argv = NULL;
    GPid pid;
    gint err_fd, status = 0;
    gint64 limit = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    GString *err = g_string_new(NULL);
    char buf[4096];
    ssize_t n;

    g_assert_true(g_shell_parse_argv(command, NULL, &argv, NULL));
    g_assert_true(g_spawn_async_with_pipes(NULL, argv, NULL,
                      G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDOUT_TO_DEV_NULL,
                      NULL, NULL, &pid, NULL, NULL, &err_fd, NULL));
    for (;;) {
        pid_t done = waitpid(pid, &status, WNOHANG);

        if (done == pid) {
            break;
        }
        /* 0 means still running; EINTR is a retry. Anything else is a bug. */
        g_assert_true(done == 0 || (done == -1 && errno == EINTR));
        if (g_get_monotonic_time() > limit) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            g_error("QEMU started instead of exiting: %s", args);
        }
        g_usleep(10000);
    }
    /* The refusal is a few lines, well inside the pipe buffer. */
    fcntl(err_fd, F_SETFL, O_NONBLOCK);
    while ((n = read(err_fd, buf, sizeof(buf))) > 0) {
        g_string_append_len(err, buf, n);
    }
    close(err_fd);
    g_spawn_close_pid(pid);
    /* An orderly exit, not a guest lockup, abort or signal. */
    g_assert_true(WIFEXITED(status));
    *exit_status = WEXITSTATUS(status);
    g_assert_null(strstr(err->str, "Lockup"));
    return g_string_free(err, false);
}

/*
 * The machine is qualified only with single-threaded TCG (its two cores,
 * ACCESSCTRL policy and TB flushes assume one host thread), so it refuses
 * multi-threaded TCG at startup, which is also what a bare "-accel tcg"
 * selects without -icount. thread=single, or any icount mode, starts, and so
 * does QTest.
 */
static void test_tcg_threading(void)
{
    static const char *const refused[] = {
        "-accel tcg,thread=multi",
        "-accel tcg",
    };
    static const char *const accepted[] = {
        "-accel tcg,thread=single -icount shift=0,sleep=off",
        "-accel tcg -icount shift=0,sleep=off",
    };
    g_autofree char *path = cpuid_image();
    int status;

    for (unsigned i = 0; i < ARRAY_SIZE(refused); i++) {
        g_autofree char *err = run_to_exit(refused[i], &status);

        g_assert_cmpint(status, !=, 0);
        g_assert_nonnull(strstr(err, "rp2350"));
        g_assert_nonnull(strstr(err, "thread=single"));
        /* A bare tcg never said thread=multi, so the message must not. */
        g_assert_null(strstr(err, "instead of thread=multi"));
    }
    for (unsigned i = 0; i < ARRAY_SIZE(accepted); i++) {
        QTestState *s = qtest_initf("-machine rp2350 %s -kernel %s",
                                    accepted[i], path);

        g_assert_cmphex(wait_for_cpuid(s), ==, 0x411fd210);
        qtest_quit(s);
    }
    unlink(path);
}

/*
 * The machine keeps most of its state outside VMState, so savevm and migrate
 * must refuse, and say which machine is the reason: QEMU reports the first
 * non-migratable device, and the I2C controller is not the cause. So must
 * -only-migratable at startup, from the machine and not from a child device.
 */
static void test_migration_blocked_by_machine(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    QDict *r = qtest_qmp(s, "{'execute':'human-monitor-command',"
                         "'arguments':{'command-line':'savevm snap'}}");
    int status;

    g_assert_nonnull(strstr(qdict_get_str(r, "return"), "Error:"));
    g_assert_nonnull(strstr(qdict_get_str(r, "return"), "rp2350"));
    qobject_unref(r);
    r = qtest_qmp(s, "{'execute':'migrate',"
                  "'arguments':{'uri':'exec:cat >/dev/null'}}");
    g_assert_nonnull(strstr(qdict_get_str(qdict_get_qdict(r, "error"), "desc"),
                            "rp2350"));
    qobject_unref(r);
    qtest_quit(s);

    g_autofree char *err = run_to_exit(
        "-accel tcg,thread=single -icount shift=0,sleep=off -only-migratable",
        &status);
    g_assert_cmpint(status, !=, 0);
    g_assert_nonnull(strstr(err, "rp2350"));
    g_assert_nonnull(strstr(err, "migratable"));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp2350/policy/resets-follow-peripheral",
                   test_resets_follow_peripheral_policy);
    qtest_add_func("/rp2350/policy/nsmask-e3-scope", test_gpio_nsmask_e3_scope);
    qtest_add_func("/rp2350/policy/nsmask-qspi-usb", test_gpio_nsmask_qspi_usb);
    qtest_add_func("/rp2350/policy/cpuid", test_cpuid_all_profiles);
    qtest_add_func("/rp2350/policy/tcg-threading", test_tcg_threading);
    qtest_add_func("/rp2350/policy/migration-blocker",
                   test_migration_blocked_by_machine);
    return g_test_run();
}
