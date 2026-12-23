/* SPDX-License-Identifier: GPL-2.0-or-later */
/* External synthetic pins -> native pads/IO/PIO0 RX0/DREQ4/DMA0 -> SRAM. */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "rp2350-dvp-oracle.h"

#define PIO 0x50200000u
#define DMA 0x50000000u
#define RAM 0x20010004u
#define I2C 0x40098000u
#define SIO 0xd0000000u

static uint64_t counter(QTestState *s, const char *name)
{
    QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                        "{'path':'/machine/camera-dvp','property':%s}}", name);
    uint64_t value = qdict_get_int(r, "return");

    qobject_unref(r);
    return value;
}

static void sensor_write(QTestState *s, unsigned reg, unsigned value)
{
    qtest_writel(s, I2C + 0x10, reg >> 8);
    qtest_writel(s, I2C + 0x10, reg & 255);
    qtest_writel(s, I2C + 0x10, value | 0x200);
    qtest_clock_step(s, 2000000);
    g_assert_cmphex(qtest_readl(s, I2C + 0x80), ==, 0);
    qtest_readl(s, I2C + 0x60);
}

static void setup(QTestState *s, unsigned width, unsigned height)
{
    /* 150MHz SYS, as in native PWM tests; no source-clock overrides. */
    qtest_writel(s, 0x4004800c, 3);
    qtest_writel(s, 0x40048000, 0xfabaa0);
    qtest_clock_step(s, 1000000);
    qtest_writel(s, 0x40023000, 0x4000);
    qtest_writel(s, 0x40050000, 1);
    qtest_writel(s, 0x40050008, 125);
    qtest_writel(s, 0x4005000c, 5 << 16 | 2 << 12);
    qtest_writel(s, 0x40050004, 0);
    qtest_clock_step(s, 10000);
    qtest_writel(s, 0x4001003c, 1);
    qtest_writel(s, 0x40023000, 0x10a64); /* PADS/IO/I2C1/PIO0/PWM/DMA. */
    for (unsigned p = 0; p <= 10; p++) {
        qtest_writel(s, 0x40038004 + 4 * p, 0xd6); /* IE, OD, no ISO. */
        qtest_writel(s, 0x40028004 + 8 * p, 6);
    }
    for (unsigned p = 22; p <= 23; p++) {
        qtest_writel(s, 0x40038004 + 4 * p, 0x5a);
        qtest_writel(s, 0x40028004 + 8 * p, 3);
    }
    qtest_writel(s, 0x40038058, 0x16); /* GP21 PWDN. */
    qtest_writel(s, 0x400280ac, 5);
    qtest_writel(s, SIO + 0x38, 1u << 21);
    qtest_writel(s, SIO + 0x20, 1u << 21);
    qtest_writel(s, 0x40038030, 0x16); /* GP11 PWM5B XCLK-valid. */
    qtest_writel(s, 0x4002805c, 4);
    qtest_writel(s, 0x400a8068, 16);
    qtest_writel(s, 0x400a8074, 5);
    qtest_writel(s, 0x400a8070, 3u << 16);
    qtest_writel(s, 0x400a8064, 1);
    qtest_clock_step(s, 2000000);
    qtest_writel(s, I2C, 0x65);
    qtest_writel(s, I2C + 0x1c, 30);
    qtest_writel(s, I2C + 0x20, 30);
    qtest_writel(s, I2C + 4, 0x3c);
    qtest_writel(s, I2C + 0x6c, 1);
    sensor_write(s, 0x3008, 0x42);
    sensor_write(s, 0x3808, width >> 8);
    sensor_write(s, 0x3809, width & 255);
    sensor_write(s, 0x380a, height >> 8);
    sensor_write(s, 0x380b, height & 255);
    sensor_write(s, 0x4300, 0x10);
    sensor_write(s, 0x501f, 0);
}

static void capture(QTestState *s, unsigned bytes)
{
    g_autofree uint8_t *canary = g_malloc(bytes + 8);

    qtest_writel(s, DMA + 0x464, 1); /* Cancel any abandoned partial capture. */
    qtest_writel(s, DMA + 0x400, 1);
    memset(canary, 0xa5, bytes + 8);
    qtest_memwrite(s, RAM - 4, canary, bytes + 8);
    qtest_writel(s, PIO, 0);
    qtest_writel(s, PIO + 0x2000, 1u << 4); /* Restart SM0. */
    qtest_writel(s, PIO + 0xd0, 0); /* Clear retained RX storage on rearm. */
    for (unsigned i = 0; i < G_N_ELEMENTS(dvp_oracle_capture_program); i++) {
        qtest_writel(s, PIO + 0x48 + 4 * i, dvp_oracle_capture_program[i]);
    }
    qtest_writel(s, PIO + 0xc8, 1u << 16);
    qtest_writel(s, PIO + 0xcc, (5u << 12) | (2u << 7));
    qtest_writel(s, PIO + 0xd0, (1u << 31) | (1u << 18) | (1u << 16) | 11);
    qtest_writel(s, PIO + 0xdc, 0); /* IN_BASE0. */
    qtest_writel(s, PIO + 0xd8, 0); /* Forced JMP0. */
    qtest_writel(s, DMA + 0x480, 3);
    qtest_writel(s, DMA, PIO + 0x20);
    qtest_writel(s, DMA + 4, RAM);
    qtest_writel(s, DMA + 8, bytes / 4);
    qtest_writel(s, DMA + 12, (4u << 17) | (1u << 6) | 9);
    qtest_writel(s, PIO, 1);
}

static void check_plane(QTestState *s, const uint8_t *expected, unsigned bytes)
{
    g_autofree uint8_t *actual = g_malloc(bytes);

    g_assert_cmphex(qtest_readl(s, DMA + 8), ==, 0);
    g_assert_cmphex(qtest_readl(s, DMA + 4), ==, RAM + bytes);
    g_assert_cmphex(qtest_readl(s, DMA + 0x400) & 1, ==, 1);
    g_assert_cmphex(qtest_readl(s, RAM - 4), ==, 0xa5a5a5a5);
    g_assert_cmphex(qtest_readl(s, RAM + bytes), ==, 0xa5a5a5a5);
    qtest_memread(s, RAM, actual, bytes);
    for (unsigned i = 0; i < bytes; i++) {
        if (actual[i] != expected[i]) {
            g_test_message("First byte mismatch at %u: actual=%02x expected=%02x",
                           i, actual[i], expected[i]);
            break;
        }
    }
    g_assert_cmpmem(actual, bytes, expected, bytes);
}

static void test_pattern(void)
{
    QTestState *s = qtest_init("-machine rp2350,qspi-inputs=2,"
                               "camera-dvp-source=pattern");
    g_autofree uint8_t *expected = g_malloc(DVP_ORACLE_BYTES);
    g_autofree char *digest = NULL;

    dvp_oracle_pattern_fill(expected, 240, 180, 0);
    digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256, expected,
                                         DVP_ORACLE_BYTES);
    g_assert_cmpstr(digest, ==, DVP_ORACLE_FRAME0_SHA256);
    setup(s, 240, 180);
    capture(s, DVP_ORACLE_BYTES);
    sensor_write(s, 0x3008, 2);
    qtest_clock_step(s, 5000000);
    check_plane(s, expected, DVP_ORACLE_BYTES);
    g_assert_cmpuint(counter(s, "frames"), ==, 1);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, DVP_ORACLE_BYTES);
    g_assert_cmpuint(counter(s, "timer-callbacks"), ==, 86581);
    qtest_clock_step(s, 1000000); /* Blank interval has no pixel timers. */
    g_assert_cmpuint(counter(s, "timer-callbacks"), ==, 86581);
    capture(s, DVP_ORACLE_BYTES);
    dvp_oracle_pattern_fill(expected, 240, 180, 1);
    g_clear_pointer(&digest, g_free);
    digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256, expected,
                                         DVP_ORACLE_BYTES);
    g_assert_cmpstr(digest, ==, DVP_ORACLE_FRAME1_SHA256);
    qtest_clock_step(s, 34000000);
    check_plane(s, expected, DVP_ORACLE_BYTES);
    g_assert_cmpuint(counter(s, "frames"), ==, 2);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 86400);
    g_assert_cmpuint(counter(s, "timer-callbacks"), ==, 173163);
    g_test_message("Two complete Y8 frames: 86400 bytes, 173163 source "
                   "callbacks; zero pixel callbacks during blank interval");
    qtest_quit(s);
}

static void idle(QTestState *s)
{
    uint64_t callbacks = counter(s, "timer-callbacks");
    uint64_t rises = counter(s, "pclk-rises");

    qtest_clock_step(s, 100000000);
    g_assert_cmpuint(counter(s, "timer-callbacks"), ==, callbacks);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, rises);
}

static void test_gates(void)
{
    QTestState *s = qtest_init("-machine rp2350,"
                               "camera-dvp-source=pattern");

    setup(s, 12, 4);
    idle(s); /* Stream stopped: not even a readiness poll. */
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 0);
    sensor_write(s, 0x3008, 2);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 48);
    qtest_writel(s, SIO + 0x18, 1u << 21); /* PWDN high. */
    idle(s);
    qtest_writel(s, SIO + 0x20, 1u << 21);
    qtest_clock_step(s, 100000);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 96);
    qtest_writel(s, 0x400a8064, 0); /* XCLK config invalid. */
    idle(s);
    qtest_writel(s, 0x400a8064, 1);
    uint64_t callbacks = counter(s, "timer-callbacks");

    qtest_clock_step(s, 999999);
    g_assert_cmpuint(counter(s, "timer-callbacks"), ==, callbacks);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 96);
    qtest_clock_step(s, 1); /* Exactly one readiness deadline, no PCLK yet. */
    g_assert_cmpuint(counter(s, "timer-callbacks"), ==, callbacks + 1);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 96);
    qtest_clock_step(s, 100000);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 144);
    sensor_write(s, 0x3008, 0x42);
    idle(s);
    sensor_write(s, 0x3008, 2);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 192);
    qtest_system_reset(s);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 0);
    idle(s);
    qtest_quit(s);
}

static void test_configuration(void)
{
    QTestState *s = qtest_init("-machine rp2350,"
                               "camera-dvp-source=pattern");

    setup(s, 12, 4);
    sensor_write(s, 0x4300, 0x30); /* Not Y8. */
    sensor_write(s, 0x3008, 2);
    idle(s);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 0);
    sensor_write(s, 0x4300, 0x10);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 48);
    sensor_write(s, 0x501f, 1);
    idle(s);
    sensor_write(s, 0x3809, 0); /* Zero width. */
    sensor_write(s, 0x501f, 0);
    idle(s);
    sensor_write(s, 0x3808, 0x10); /* Width beyond declared fixture bound. */
    idle(s);
    sensor_write(s, 0x3808, 0);
    sensor_write(s, 0x3809, 16); /* New supported geometry. */
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 112);
    qtest_quit(s);
}

static void test_pad_path(void)
{
    QTestState *s = qtest_init("-machine rp2350,"
                               "camera-dvp-source=pattern");
    uint8_t expected[48];

    setup(s, 12, 4);
    capture(s, sizeof(expected));
    qtest_writel(s, 0x4003802c, 0x96); /* GP10 IE off, no direct PIO injection. */
    sensor_write(s, 0x3008, 2);
    g_assert_cmpuint(counter(s, "frames"), ==, 1);
    g_assert_cmphex(qtest_readl(s, DMA + 8), ==, 12);
    g_assert_cmphex(qtest_readl(s, RAM), ==, 0xa5a5a5a5);
    qtest_writel(s, 0x4003802c, 0xd6);
    capture(s, sizeof(expected));
    dvp_oracle_pattern_fill(expected, 12, 4, 1);
    qtest_clock_step(s, 34000000);
    check_plane(s, expected, sizeof(expected));
    qtest_quit(s);
}

static void test_abort(void)
{
    QTestState *s = qtest_init("-machine rp2350,"
                               "camera-dvp-source=pattern");
    g_autofree uint8_t *expected = g_malloc(DVP_ORACLE_BYTES);

    setup(s, 240, 180);
    capture(s, DVP_ORACLE_BYTES);
    sensor_write(s, 0x3008, 2); /* Active for 2ms, less than a full plane. */
    unsigned remaining = qtest_readl(s, DMA + 8);

    g_assert_cmpuint(remaining, >, 0);
    g_assert_cmpuint(remaining, <, DVP_ORACLE_WORDS);
    qtest_writel(s, SIO + 0x18, 1u << 21);
    idle(s);
    g_assert_cmphex(qtest_readl(s, DMA + 8), ==, remaining);
    g_assert_cmpuint(counter(s, "frames"), ==, 0);
    capture(s, DVP_ORACLE_BYTES);
    qtest_writel(s, SIO + 0x20, 1u << 21);
    qtest_clock_step(s, 5000000);
    dvp_oracle_pattern_fill(expected, 240, 180, 0);
    check_plane(s, expected, DVP_ORACLE_BYTES);
    g_assert_cmpuint(counter(s, "frames"), ==, 1);
    qtest_quit(s);
}

static void test_raw(void)
{
    g_autofree char *path = NULL;
    uint8_t expected[52];
    GError *error = NULL;
    int fd = g_file_open_tmp("rp2350-dvp-XXXXXX", &path, &error);

    g_assert_no_error(error);
    close(fd);
    for (unsigned i = 0; i < sizeof(expected); i++) {
        expected[i] = (i * 71 + i * i * 13) & 255;
    }
    g_assert_true(g_file_set_contents(path, (char *)expected, sizeof(expected),
                                      &error));
    g_assert_no_error(error);
    QTestState *s = qtest_initf("-machine rp2350,"
                                "camera-dvp-source=raw,camera-dvp-file=%s,"
                                "camera-dvp-pclk-hz=1000000", path);

    unlink(path); /* Loaded once, not reopened/replaced during frames. */
    setup(s, 12, 4); /* 48 != 52: reject mismatched frame size, no truncation. */
    sensor_write(s, 0x3008, 2);
    idle(s);
    g_assert_cmpuint(counter(s, "pclk-rises"), ==, 0);
    sensor_write(s, 0x3008, 0x42);
    sensor_write(s, 0x3809, 13);
    capture(s, sizeof(expected));
    sensor_write(s, 0x3008, 2);
    check_plane(s, expected, sizeof(expected));
    capture(s, sizeof(expected));
    qtest_clock_step(s, 34000000);
    check_plane(s, expected, sizeof(expected));
    g_assert_cmpuint(counter(s, "frames"), ==, 2);
    qtest_quit(s);
}

static void stage(QTestState *s, const char *path, bool success)
{
    QDict *r = qtest_qmp(s, "{'execute':'qom-set','arguments':"
                        "{'path':'/machine/camera-dvp',"
                        "'property':'next-frame-file','value':%s}}", path);

    g_assert_cmpint(qdict_haskey(r, "return"), ==, success);
    g_assert_cmpint(qdict_haskey(r, "error"), ==, !success);
    qobject_unref(r);
}

static void check_digest(QTestState *s, const uint8_t *plane, size_t size)
{
    g_autofree char *expected = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                                                           plane, size);
    QDict *r = qtest_qmp(s, "{'execute':'qom-get','arguments':"
                        "{'path':'/machine/camera-dvp',"
                        "'property':'active-sha256'}}");

    g_assert_true(qdict_haskey(r, "return"));
    g_assert_cmpstr(qdict_get_str(r, "return"), ==, expected);
    qobject_unref(r);
}

static void test_staging(void)
{
    g_autofree char *path = NULL;
    g_autofree uint8_t *old = g_malloc(DVP_ORACLE_BYTES);
    g_autofree uint8_t *next = g_malloc(DVP_ORACLE_BYTES);
    int fd = g_file_open_tmp("rp2350-stage-XXXXXX", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    for (unsigned i = 0; i < DVP_ORACLE_BYTES; i++) {
        old[i] = (i * 71 + i / 239 + 3) & 255;
        next[i] = (i * 13 + i / 241 + 91) & 255;
    }
    g_assert_true(g_file_set_contents(path, (char *)old, DVP_ORACLE_BYTES,
                                      NULL));
    QTestState *s = qtest_initf("-machine rp2350,"
                                "camera-dvp-source=raw,camera-dvp-file=%s",
                                path);

    setup(s, 240, 180);
    check_digest(s, old, DVP_ORACLE_BYTES);
    stage(s, "/does/not/exist", false);
    g_assert_true(g_file_set_contents(path, "bad", 3, NULL));
    stage(s, path, false);
    g_assert_true(g_file_set_contents(path, "", 0, NULL));
    stage(s, path, false);
    stage(s, g_get_tmp_dir(), false);
    unlink(path);
    g_assert_cmpint(mkfifo(path, 0600), ==, 0);
    stage(s, path, false);
    unlink(path);
    g_assert_true(g_file_set_contents(path, (char *)old, DVP_ORACLE_BYTES,
                                      NULL));
    fd = open(path, O_WRONLY | O_APPEND);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, "x", 1), ==, 1);
    close(fd);
    stage(s, path, false);
    g_assert_cmpuint(counter(s, "pending-generation"), ==, 0);
    check_digest(s, old, DVP_ORACLE_BYTES);
    capture(s, DVP_ORACLE_BYTES);
    sensor_write(s, 0x3008, 2); /* Mid-frame: old prefix already sampled. */
    g_assert_cmpuint(counter(s, "frames"), ==, 0);
    g_assert_true(g_file_set_contents(path, (char *)next, DVP_ORACLE_BYTES,
                                      NULL));
    stage(s, path, true);
    g_assert_cmpuint(counter(s, "pending-generation"), ==, 1);
    g_assert_cmpuint(counter(s, "applied-generation"), ==, 0);
    check_digest(s, old, DVP_ORACLE_BYTES);
    g_assert_true(g_file_set_contents(path, (char *)old, DVP_ORACLE_BYTES,
                                      NULL));
    stage(s, path, false); /* Busy must not replace the accepted plane. */
    g_assert_cmpuint(counter(s, "pending-generation"), ==, 1);
    unlink(path); /* Pending storage is immutable, independent of host file. */
    qtest_clock_step(s, 5000000);
    check_plane(s, old, DVP_ORACLE_BYTES);
    g_assert_cmpuint(counter(s, "applied-generation"), ==, 0);
    capture(s, DVP_ORACLE_BYTES);
    qtest_clock_step(s, 34000000);
    check_plane(s, next, DVP_ORACLE_BYTES);
    check_digest(s, next, DVP_ORACLE_BYTES);
    g_assert_cmpuint(counter(s, "pending-generation"), ==, 0);
    g_assert_cmpuint(counter(s, "applied-generation"), ==, 1);

    sensor_write(s, 0x3008, 0x42);
    g_assert_true(g_file_set_contents(path, (char *)old, DVP_ORACLE_BYTES,
                                      NULL));
    stage(s, path, true);
    idle(s); /* Gated staging does not start PCLK or apply the plane. */
    g_assert_cmpuint(counter(s, "pending-generation"), ==, 2);
    g_assert_cmpuint(counter(s, "applied-generation"), ==, 1);
    qtest_system_reset(s);
    g_assert_cmpuint(counter(s, "pending-generation"), ==, 0);
    g_assert_cmpuint(counter(s, "applied-generation"), ==, 1);
    check_digest(s, next, DVP_ORACLE_BYTES);
    setup(s, 240, 180);
    capture(s, DVP_ORACLE_BYTES);
    sensor_write(s, 0x3008, 2);
    qtest_clock_step(s, 5000000);
    check_plane(s, next, DVP_ORACLE_BYTES);
    sensor_write(s, 0x3008, 0x42);
    stage(s, path, true);
    g_assert_cmpuint(counter(s, "pending-generation"), ==, 3);
    capture(s, DVP_ORACLE_BYTES);
    sensor_write(s, 0x3008, 2); /* Fresh eligible restart applies pending. */
    qtest_clock_step(s, 5000000);
    check_plane(s, old, DVP_ORACLE_BYTES);
    g_assert_cmpuint(counter(s, "applied-generation"), ==, 3);
    sensor_write(s, 0x3008, 0x42);
    capture(s, DVP_ORACLE_BYTES);
    sensor_write(s, 0x3008, 2);
    unsigned remaining = qtest_readl(s, DMA + 8);

    g_assert_cmpuint(remaining, >, 0);
    g_assert_cmpuint(remaining, <, DVP_ORACLE_WORDS);
    g_assert_true(g_file_set_contents(path, (char *)next, DVP_ORACLE_BYTES,
                                      NULL));
    stage(s, path, true);
    qtest_writel(s, SIO + 0x18, 1u << 21); /* Abort with pending plane. */
    idle(s);
    g_assert_cmpuint(qtest_readl(s, DMA + 8), ==, remaining);
    g_assert_cmpuint(counter(s, "pending-generation"), ==, 4);
    g_assert_cmpuint(counter(s, "applied-generation"), ==, 3);
    check_digest(s, old, DVP_ORACLE_BYTES);
    capture(s, DVP_ORACLE_BYTES);
    qtest_writel(s, SIO + 0x20, 1u << 21);
    qtest_clock_step(s, 5000000);
    check_plane(s, next, DVP_ORACLE_BYTES);
    g_assert_cmpuint(counter(s, "pending-generation"), ==, 0);
    g_assert_cmpuint(counter(s, "applied-generation"), ==, 4);
    qtest_quit(s);
    unlink(path);

    s = qtest_init("-machine rp2350,camera-dvp-source=pattern");
    stage(s, "/does/not/exist", false); /* Raw-only, never change mode. */
    qtest_quit(s);
}

static void test_quick_concurrent_sm(void)
{
    QTestState *s = qtest_init("-machine rp2350,quick-mode=on,"
                               "camera-dvp-source=pattern");
    uint8_t expected[48];

    dvp_oracle_pattern_fill(expected, 12, 4, 0);
    setup(s, 12, 4);
    capture(s, sizeof(expected));
    /* SM1 loops forever, so SM0 waiting for PCLK cannot idle the fabric. */
    qtest_writel(s, PIO + 0x48 + 4 * 31, 31); /* JMP 31 */
    qtest_writel(s, PIO + 0xd8 + 0x18, 31);
    qtest_writel(s, PIO, 3);
    sensor_write(s, 0x3008, 2);
    g_assert_cmpuint(counter(s, "frames"), ==, 1);
    check_plane(s, expected, sizeof(expected));
    qtest_quit(s);
}

static void test_no_dma(void)
{
    QTestState *s = qtest_init("-machine rp2350,"
                               "camera-dvp-source=pattern");
    uint8_t actual[48], canary[48];

    setup(s, 12, 4);
    capture(s, sizeof(actual));
    qtest_writel(s, DMA + 12, (4u << 17) | (1u << 6) | 8); /* Pause EN only. */
    sensor_write(s, 0x3008, 2);
    g_assert_cmpuint(counter(s, "frames"), ==, 1);
    g_assert_cmphex(qtest_readl(s, DMA + 8), ==, 12);
    qtest_memread(s, RAM, actual, sizeof(actual));
    memset(canary, 0xa5, sizeof(canary));
    g_assert_cmpmem(actual, sizeof(actual), canary, sizeof(canary));
    qtest_quit(s);
}

static void test_default_off(void)
{
    QTestState *s = qtest_init("-machine rp2350");
    QDict *r = qtest_qmp(s, "{'execute':'qom-list','arguments':"
                        "{'path':'/machine/camera-dvp'}}");
    uint8_t actual[48], canary[48];

    g_assert_true(qdict_haskey(r, "error"));
    qobject_unref(r);
    setup(s, 12, 4);
    capture(s, sizeof(actual));
    sensor_write(s, 0x3008, 2);
    qtest_clock_step(s, 100000000);
    g_assert_cmphex(qtest_readl(s, DMA + 8), ==, 12);
    qtest_memread(s, RAM, actual, sizeof(actual));
    memset(canary, 0xa5, sizeof(canary));
    g_assert_cmpmem(actual, sizeof(actual), canary, sizeof(canary));
    qtest_quit(s);
}

static void test_startup_only(void)
{
    QTestState *s = qtest_init("-machine rp2350,"
                               "camera-dvp-source=pattern");
    static const char *const properties[] = {
        "camera-dvp-source", "camera-dvp-file", "camera-dvp-pclk-hz",
    };

    for (unsigned i = 0; i < ARRAY_SIZE(properties); i++) {
        QDict *r;

        if (i == 2) {
            r = qtest_qmp(s, "{'execute':'qom-set','arguments':"
                         "{'path':'/machine','property':%s,'value':1}}",
                         properties[i]);
        } else {
            r = qtest_qmp(s, "{'execute':'qom-set','arguments':"
                         "{'path':'/machine','property':%s,'value':'raw'}}",
                         properties[i]);
        }
        g_assert_true(qdict_haskey(r, "error"));
        g_assert_nonnull(strstr(qdict_get_str(qdict_get_qdict(r, "error"),
                                             "desc"), "startup-only"));
        qobject_unref(r);
    }
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp2350-dvp/pattern-full", test_pattern);
    qtest_add_func("/rp2350-dvp/gates", test_gates);
    qtest_add_func("/rp2350-dvp/configuration", test_configuration);
    qtest_add_func("/rp2350-dvp/pad-path", test_pad_path);
    qtest_add_func("/rp2350-dvp/abort-restart", test_abort);
    qtest_add_func("/rp2350-dvp/raw-file", test_raw);
    qtest_add_func("/rp2350-dvp/runtime-staging", test_staging);
    qtest_add_func("/rp2350-dvp/quick-concurrent-sm", test_quick_concurrent_sm);
    qtest_add_func("/rp2350-dvp/no-dma", test_no_dma);
    qtest_add_func("/rp2350-dvp/default-off", test_default_off);
    qtest_add_func("/rp2350-dvp/startup-only", test_startup_only);
    return g_test_run();
}
