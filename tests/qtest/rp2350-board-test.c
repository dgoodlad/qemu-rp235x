/*
 * RP2350 boards, packages and silicon steppings. Every stepping difference
 * the model implements is checked here against its source: the RP2350
 * datasheet (Appendix C, p1349-1350; erratum RP2350-E3, D.1.1, p1351) or the
 * A2 measurements in docs/specs/rp2350-measurements.rst. The exception is
 * the RCP salt rule, which tests/rp2350/test_rcp_salt_reset.py covers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <sys/wait.h>
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qemu/bswap.h"

#define SYSINFO         0x40000000u
#define CLOCKS          0x40010000u
#define RESETS          0x40020000u
#define PADS_BANK0      0x40038000u
#define ACCESSCTRL      0x40060000u
#define POWMAN          0x40100000u
#define DMA             0x50000000u
#define CLR_ALIAS       0x3000u
#define SCRATCH         0x20081000u

static void release_reset(QTestState *s, unsigned bit)
{
    qtest_writel(s, RESETS + CLR_ALIAS, 1u << bit);
}

static char *qom_get_str(QTestState *s, const char *path, const char *prop)
{
    QDict *response = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                                "{'path':%s,'property':%s}}", path, prop);
    char *value = g_strdup(qdict_get_str(response, "return"));

    qobject_unref(response);
    return value;
}

static bool qom_exists(QTestState *s, const char *path)
{
    QDict *response = qtest_qmp(s, "{'execute':'qom-list','arguments':"
                                "{'path':%s}}", path);
    bool exists = qdict_haskey(response, "return");

    qobject_unref(response);
    return exists;
}

/*
 * The board selects the package unless package= overrides it; a named
 * machine is rp2350 with its board fixed. SYSINFO.PACKAGE_SEL
 * reads 0 for QFN-80 and 1 for QFN-60 (datasheet 12.15.1, Table 1426).
 */
static void test_board_properties(void)
{
    static const struct {
        const char *machine, *type, *board, *package, *profile;
        bool camera_peers, no_parts;
    } cases[] = {
        { "rp2350", "rp2350-machine",
          "touch-lcd-2", "qfn60", "a4-control", true },
        { "rp2350,board=touch-lcd-3-5", "rp2350-machine",
          "touch-lcd-3-5", "qfn80", "a4-control", false },
        { "rp2350,package=qfn80", "rp2350-machine",
          "touch-lcd-2", "qfn80", "a4-control", true },
        { "rp2350,board=touch-lcd-3-5,package=qfn60,"
          "silicon-profile=a2", "rp2350-machine",
          "touch-lcd-3-5", "qfn60", "a2", false },
        { "rp2350-touch-lcd-2", "rp2350-touch-lcd-2-machine",
          "touch-lcd-2", "qfn60", "a4-control", true },
        { "rp2350-touch-lcd-3-5,silicon-profile=a2",
          "rp2350-touch-lcd-3-5-machine", "touch-lcd-3-5", "qfn80", "a2",
          false },
        { "rp2350-touch-lcd-3-5,board=touch-lcd-3-5,package=qfn60",
          "rp2350-touch-lcd-3-5-machine", "touch-lcd-3-5", "qfn60",
          "a4-control", false },
        { "rp2350-pico2", "rp2350-pico2-machine",
          "pico2", "qfn60", "a4-control", false, true },
        { "rp2350,board=pico2", "rp2350-machine",
          "pico2", "qfn60", "a4-control", false, true },
    };

    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        QTestState *s = qtest_initf("-machine %s", cases[i].machine);
        g_autofree char *type = qom_get_str(s, "/machine", "type");
        g_autofree char *board = qom_get_str(s, "/machine", "board");
        g_autofree char *package = qom_get_str(s, "/machine", "package");
        g_autofree char *profile = qom_get_str(s, "/machine",
                                               "silicon-profile");
        QDict *response;

        g_assert_cmpstr(type, ==, cases[i].type);
        g_assert_cmpstr(board, ==, cases[i].board);
        g_assert_cmpstr(package, ==, cases[i].package);
        g_assert_cmpstr(profile, ==, cases[i].profile);
        g_assert_cmpint(qom_exists(s, "/machine/camera-peers"), ==,
                        cases[i].camera_peers);
        g_assert_cmpint(qom_exists(s, "/machine/i2c-peers"), ==,
                        !cases[i].no_parts);
        release_reset(s, 21); /* SYSINFO */
        g_assert_cmphex(qtest_readl(s, SYSINFO + 4), ==,
                        !strcmp(cases[i].package, "qfn60"));

        response = qtest_qmp(s, "{'execute':'qom-set','arguments':"
                             "{'path':'/machine','property':'package',"
                             "'value':'qfn80'}}");
        g_assert_cmpstr(qdict_get_str(qdict_get_qdict(response, "error"),
                                      "desc"), ==, "package is startup-only");
        qobject_unref(response);
        qtest_quit(s);
    }
}

/* Start QEMU with ARGS, expect it to refuse, and return its stderr. */
static char *refusal(const char *args)
{
    g_autofree char *command = g_strdup_printf(
        "%s %s -display none -nodefaults -S",
        qtest_qemu_binary(NULL), args);
    g_auto(GStrv) argv = NULL;
    char *err = NULL;
    gint status;

    g_assert_true(g_shell_parse_argv(command, NULL, &argv, NULL));
    g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL,
                               NULL, NULL, NULL, &err, &status, NULL));
    g_assert_true(WIFEXITED(status));
    g_assert_cmpint(WEXITSTATUS(status), !=, 0);
    return err;
}

static void test_board_refusals(void)
{
    g_autofree char *fixed = refusal(
        "-machine rp2350-touch-lcd-2,board=touch-lcd-3-5");
    g_autofree char *package = refusal(
        "-machine rp2350,package=qfn100");
    g_autofree char *board = refusal("-machine rp2350,board=pico");
    g_autofree char *camera = refusal(
        "-machine rp2350-pico2,camera-dvp-source=pattern "
        "-accel tcg,thread=single -icount shift=3");

    g_assert_nonnull(strstr(fixed, "machine rp2350-touch-lcd-2-machine is "
                                   "fixed to board touch-lcd-2"));
    g_assert_nonnull(strstr(package, "package must be qfn60 or qfn80"));
    g_assert_nonnull(strstr(board, "board must be pico2, touch-lcd-2 or "
                                   "touch-lcd-3-5"));
    g_assert_nonnull(strstr(camera, "camera-dvp-source needs a board with a "
                                    "camera"));
}

/*
 * CHIP_ID.REVISION is 2 on A2 (datasheet C.1, p1349) and 3 on A3 and A4
 * (C.2, p1349; C.3, p1350). GITREF_RP2350 0x5a09d5a2 is the A2 value
 * measured on silicon (docs/specs/rp2350-measurements.rst). The model has no A4 GITREF value.
 */
static void test_stepping_identity(const void *data)
{
    bool a2 = !strcmp(data, "a2");
    QTestState *s = qtest_initf("-machine rp2350,"
                                "silicon-profile=%s", (const char *)data);

    release_reset(s, 21); /* SYSINFO */
    g_assert_cmphex(qtest_readl(s, SYSINFO), ==, a2 ? 0x20004927 : 0x30004927);
    if (a2) {
        g_assert_cmphex(qtest_readl(s, SYSINFO + 0x14), ==, 0x5a09d5a2);
    }
    qtest_quit(s);
}

/*
 * A3 changed the reset of CLK_SYS_CTRL.SRC from 0 to 1 and AUXSRC from 0 to
 * 2, selecting ROSC through AUX (datasheet C.2.1, p1349). CLK_SYS_SELECTED
 * has one decoded bit per SRC value (8.1.7, Table 593, p490).
 */
static void test_stepping_clk_sys_reset(const void *data)
{
    bool a2 = !strcmp(data, "a2");
    QTestState *s = qtest_initf("-machine rp2350,"
                                "silicon-profile=%s", (const char *)data);

    g_assert_cmphex(qtest_readl(s, CLOCKS + 0x3c) & 0xe1, ==,
                    a2 ? 0 : (2u << 5) | 1);
    g_assert_cmphex(qtest_readl(s, CLOCKS + 0x44) & 3, ==, a2 ? 1 : 2);
    qtest_quit(s);
}

/* One word through DMA channel 0 as Non-secure, privileged. */
static uint32_t ns_read(QTestState *s, uint32_t addr)
{
    qtest_writel(s, SCRATCH, 0);
    qtest_writel(s, DMA + 0x480, 1); /* SECCFG_CH0: Non-secure, privileged. */
    qtest_writel(s, DMA + 0x0, addr);
    qtest_writel(s, DMA + 0x4, SCRATCH);
    qtest_writel(s, DMA + 0x8, 1);
    qtest_writel(s, DMA + 0xc, 0x607e0009);
    qtest_clock_step(s, 1000);
    g_assert_cmphex(qtest_readl(s, DMA + 0xc) & 0xe0000000, ==, 0);
    return qtest_readl(s, SCRATCH);
}

/*
 * RP2350-E3 (datasheet D.1.1, p1351; fixed in A3, C.2.1): on A2 in QFN-60
 * only, PADS_BANK0 registers 29..0 follow GPIO_NSMASK bits 47..44, 39..33,
 * 30..28, 24..17 and 15..8, so GPIO0's pad follows bit 8. Otherwise pad
 * register n follows bit n (10.6.1, p740). The package, not the board,
 * decides.
 */
static void test_stepping_e3(void)
{
    static const struct {
        const char *args;
        unsigned bit; /* GPIO_NSMASK0 bit that grants GPIO0's pad register */
    } cases[] = {
        { "silicon-profile=a2", 8 },
        { "silicon-profile=a2,package=qfn60,board=touch-lcd-3-5", 8 },
        { "silicon-profile=a2,package=qfn80", 0 },
        { "silicon-profile=a4-control,package=qfn60", 0 },
    };
    const uint32_t gpio0_pad = PADS_BANK0 + 4;

    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        QTestState *s = qtest_initf("-machine rp2350,%s",
                                    cases[i].args);
        uint32_t value;

        release_reset(s, 2); /* DMA */
        release_reset(s, 9); /* PADS_BANK0 */
        qtest_writel(s, ACCESSCTRL + 0x70, 0xacce00fe); /* PADS_BANK0: NSP */
        value = qtest_readl(s, gpio0_pad);
        g_assert_cmphex(value, !=, 0);
        for (unsigned bit = 0; bit < 16; bit++) {
            qtest_writel(s, ACCESSCTRL + 0xc, 1u << bit);
            g_assert_cmphex(ns_read(s, gpio0_pad), ==,
                            bit == cases[i].bit ? value : 0);
        }
        qtest_quit(s);
    }
}

/*
 * The guest's core 1 stores 0xa5a5a5a5 to POWMAN SCRATCH0 and records 1 at
 * 0x20000084 if the store completed, or 2 from its fault handler.
 */
static char *powman_probe_image(void)
{
    static const uint32_t code[] = {
        0x4050f04f, /* mov.w r0, #0xd0000000 */
        0xb1406800, /* ldr r0, [r0] (SIO CPUID); cbz r0, spin */
        0xf04f4804, /* ldr r0, =0x401000b0 */
        0x600131a5, /* mov.w r1, #0xa5a5a5a5; str r1, [r0] */
        0xe0002101, /* movs r1, #1; b record */
        0x48022102, /* handler: movs r1, #2; record: ldr r0, =0x20000084 */
        0xe7fe6001, /* str r1, [r0]; spin: b spin */
        0x401000b0, 0x20000084,
    };
    uint8_t image[64 + sizeof(code)];
    char *path = NULL;
    int fd = g_file_open_tmp("rp2350-powman-XXXXXX.bin", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    stl_le_p(image, 0x20040000);
    stl_le_p(image + 4, 0x20000041);
    for (unsigned n = 2; n < 16; n++) {
        stl_le_p(image + n * 4, 0x20000055);
    }
    for (unsigned n = 0; n < ARRAY_SIZE(code); n++) {
        stl_le_p(image + 64 + n * 4, code[n]);
    }
    g_assert_true(g_file_set_contents(path, (char *)image, sizeof(image), NULL));
    return path;
}

/*
 * A2 ignores a CPU's Non-secure privileged write to SCRATCH0 without a bus
 * fault (docs/specs/rp2350-measurements.rst); a4-control keeps the fault. FORCE_CORE_NS
 * makes core 1's privileged stores Non-secure privileged at the bus
 * (datasheet 10.6.2, p741), and ACCESSCTRL.POWMAN must grant NSP first.
 */
static void test_stepping_powman_nsp_scratch(void)
{
    static const struct {
        const char *profile;
        bool force_ns;
        uint32_t outcome, scratch;
    } cases[] = {
        { "a2", true, 1, 0x5a5a5a5a },
        { "a4-control", true, 2, 0x5a5a5a5a },
        { "a2", false, 1, 0xa5a5a5a5 },         /* Control: a Secure store. */
        { "a4-control", false, 1, 0xa5a5a5a5 },
    };
    g_autofree char *path = powman_probe_image();

    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        QTestState *s = qtest_initf("-machine rp2350,"
            "silicon-profile=%s -accel tcg,thread=single "
            "-icount shift=0,sleep=off -S -kernel %s", cases[i].profile, path);
        gint64 limit = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

        qtest_writel(s, POWMAN + 0xb0, 0x5a5a5a5a);
        qtest_writel(s, ACCESSCTRL + 0xb0, 0xacce00ba); /* POWMAN: + NSP */
        qtest_writel(s, ACCESSCTRL + 4, 0xacce0000 | (cases[i].force_ns << 1));
        qtest_qmp_assert_success(s, "{'execute':'cont'}");
        while (qtest_readl(s, 0x20000084) == 0) {
            g_assert_cmpint(g_get_monotonic_time(), <, limit);
            g_usleep(1000);
        }
        g_assert_cmphex(qtest_readl(s, 0x20000084), ==, cases[i].outcome);
        g_assert_cmphex(qtest_readl(s, POWMAN + 0xb0), ==, cases[i].scratch);
        qtest_quit(s);
    }
    unlink(path);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp2350/board/properties", test_board_properties);
    qtest_add_func("/rp2350/board/refusals", test_board_refusals);
    qtest_add_data_func("/rp2350/stepping/identity-a2", "a2",
                        test_stepping_identity);
    qtest_add_data_func("/rp2350/stepping/identity-a4-control", "a4-control",
                        test_stepping_identity);
    qtest_add_data_func("/rp2350/stepping/clk-sys-reset-a2", "a2",
                        test_stepping_clk_sys_reset);
    qtest_add_data_func("/rp2350/stepping/clk-sys-reset-a4-control",
                        "a4-control", test_stepping_clk_sys_reset);
    qtest_add_func("/rp2350/stepping/e3", test_stepping_e3);
    qtest_add_func("/rp2350/stepping/powman-nsp-scratch",
                   test_stepping_powman_nsp_scratch);
    return g_test_run();
}
