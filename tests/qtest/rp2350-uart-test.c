/*
 * RP2350 UART0: pin functions, atomic addresses, reset, interrupt and
 * -serial. Sources: RP2350 datasheet Table 677 (p540), 2.1.3 (p23), 7.5 and
 * 12.1.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/sockets.h"

#define RESETS          0x40020000u
#define IO              0x40028000u
#define ACCESSCTRL      0x40060000u
#define UART0           0x40070000u
#define XOR             0x1000u
#define SET             0x2000u
#define CLR             0x3000u

#define DR              0x00
#define FR              0x18
#define IBRD            0x24
#define FBRD            0x28
#define LCR_H           0x2c
#define CR              0x30
#define IMSC            0x38
#define RIS             0x3c

#define RXFE            (1u << 4)
#define RXIM            (1u << 4)
#define UART0_IRQ       33
#define RESET_UART0     (1u << 26)

/* The pins that Table 677 gives to UART0; the rest are UART1's. */
#define UART0_PINS      0xf00ff00ff00full

static uint32_t select_function(QTestState *s, unsigned pin, uint32_t ctrl)
{
    qtest_writel(s, IO + 8 * pin + 4, 31);
    qtest_writel(s, IO + 8 * pin + 4, ctrl);
    return qtest_readl(s, IO + 8 * pin + 4);
}

static void test_select(void)
{
    QTestState *s = qtest_init("-machine rp2350-pico2");

    qtest_writel(s, RESETS + CLR, 0x240); /* IO_BANK0 and PADS_BANK0. */
    for (unsigned pin = 0; pin < 48; pin++) {
        bool aux = pin % 4 >= 2; /* TX or RX on a CTS or RTS pin. */

        g_assert_cmphex(select_function(s, pin, 0x6002), ==, 0x6002);
        g_assert_cmphex(select_function(s, pin, 11), ==, aux ? 11 : 31);
        g_assert_cmphex(select_function(s, pin, 10), ==, 31);
    }
    qtest_quit(s);
}

/* A Non-secure pin loses the function of a peripheral that is Secure. */
static void test_select_security(void)
{
    QTestState *s = qtest_init("-machine rp2350-pico2");

    qtest_writel(s, RESETS + CLR, 0x240);
    qtest_writel(s, ACCESSCTRL + 0x0c, UINT32_MAX);
    qtest_writel(s, ACCESSCTRL + 0x10, 0xffff);
    for (unsigned open = 0; open < 2; open++) {
        /* Let Non-secure code use one of the two UARTs. */
        qtest_writel(s, ACCESSCTRL + 0xa0, open ? 0xacce00fc : 0xacce00fe);
        qtest_writel(s, ACCESSCTRL + 0xa4, open ? 0xacce00fe : 0xacce00fc);
        for (unsigned pin = 0; pin < 48; pin++) {
            unsigned instance = (UART0_PINS >> pin) & 1 ? 0 : 1;

            g_assert_cmphex(select_function(s, pin, 2), ==,
                            instance == open ? 2 : 31);
        }
    }
    /* Revoking the UART revokes a function that is already selected. */
    g_assert_cmphex(select_function(s, 4, 2), ==, 2);
    qtest_writel(s, ACCESSCTRL + 0xa4, 0xacce00fc);
    g_assert_cmphex(qtest_readl(s, IO + 8 * 4 + 4), ==, 31);
    qtest_quit(s);
}

static void test_atomic(void)
{
    QTestState *s = qtest_init("-machine rp2350-pico2");

    qtest_writel(s, RESETS + CLR, RESET_UART0);
    qtest_writel(s, UART0 + IBRD, 0x1234);
    qtest_writel(s, UART0 + XOR + IBRD, 0x00ff);
    g_assert_cmphex(qtest_readl(s, UART0 + IBRD), ==, 0x12cb);
    qtest_writel(s, UART0 + SET + IBRD, 0x0124);
    g_assert_cmphex(qtest_readl(s, UART0 + IBRD), ==, 0x13ef);
    qtest_writel(s, UART0 + CLR + IBRD, 0x1003);
    g_assert_cmphex(qtest_readl(s, UART0 + IBRD), ==, 0x03ec);
    for (unsigned alias = XOR; alias <= CLR; alias += 0x1000) {
        g_assert_cmphex(qtest_readl(s, UART0 + alias + IBRD), ==, 0x03ec);
    }
    g_assert_cmphex(qtest_readl(s, UART0 + FBRD), ==, 0);

    /* RESETS returns the registers to their reset values. */
    qtest_writel(s, UART0 + CR, 0x301);
    qtest_writel(s, RESETS + SET, RESET_UART0);
    qtest_writel(s, RESETS + CLR, RESET_UART0);
    g_assert_cmphex(qtest_readl(s, UART0 + IBRD), ==, 0);
    g_assert_cmphex(qtest_readl(s, UART0 + CR), ==, 0x300);
    qtest_quit(s);
}

static void receive(QTestState *s, int fd, char c)
{
    g_assert_cmpint(send(fd, &c, 1, 0), ==, 1);
    for (unsigned i = 0; qtest_readl(s, UART0 + FR) & RXFE; i++) {
        g_assert_cmpuint(i, <, 5000);
        g_usleep(1000);
    }
}

/* 7.5.1: a component works only once its reset is released. */
static void test_held(void)
{
    char c;
    int fd;
    QTestState *s = qtest_init_with_serial("-machine rp2350-pico2", &fd);

    qtest_writel(s, UART0 + LCR_H, 0x70);
    qtest_writel(s, UART0 + CR, 0x301);
    qtest_writel(s, UART0 + IBRD, 0x1234);
    qtest_writel(s, UART0 + SET + IBRD, 0x1234);
    qtest_writel(s, UART0 + DR, 'X');
    g_assert_cmphex(qtest_readl(s, UART0 + IBRD), ==, 0);
    receive(s, fd, 'o');

    qtest_writel(s, RESETS + CLR, RESET_UART0);
    g_assert_cmphex(qtest_readl(s, UART0 + FR) & RXFE, ==, RXFE);
    g_assert_cmphex(qtest_readl(s, UART0 + IBRD), ==, 0);
    g_assert_cmphex(qtest_readl(s, UART0 + CR), ==, 0x300);
    /* Writing RESETS again does not disturb a released UART. */
    qtest_writel(s, UART0 + IBRD, 0x1234);
    qtest_writel(s, RESETS + CLR, RESET_UART0);
    g_assert_cmphex(qtest_readl(s, UART0 + IBRD), ==, 0x1234);
    /* The first byte to leave is not the one written while held. */
    qtest_writel(s, UART0 + DR, 'Y');
    g_assert_cmpint(recv(fd, &c, 1, 0), ==, 1);
    g_assert_cmpint(c, ==, 'Y');

    close(fd);
    qtest_quit(s);
}

static void test_serial(const void *core)
{
    char text[2];
    int fd;
    QTestState *s = qtest_init_with_serial("-machine rp2350-pico2", &fd);

    qtest_irq_intercept_in(s, core);
    qtest_writel(s, RESETS + CLR, RESET_UART0);
    qtest_writel(s, UART0 + LCR_H, 0x70); /* 8 bits, FIFOs on. */
    qtest_writel(s, UART0 + CR, 0x301);
    qtest_writel(s, UART0 + DR, 'H');
    qtest_writel(s, UART0 + DR, 'i');
    g_assert_cmpint(recv(fd, text, 2, MSG_WAITALL), ==, 2);
    g_assert_cmpmem(text, 2, "Hi", 2);

    g_assert_cmphex(qtest_readl(s, UART0 + FR) & RXFE, ==, RXFE);
    receive(s, fd, 'o');
    g_assert_false(qtest_get_irq(s, UART0_IRQ));
    qtest_writel(s, UART0 + SET + IMSC, RXIM);
    g_assert_true(qtest_get_irq(s, UART0_IRQ));
    g_assert_false(qtest_get_irq(s, UART0_IRQ + 1));
    g_assert_cmphex(qtest_readl(s, UART0 + DR), ==, 'o');
    g_assert_false(qtest_get_irq(s, UART0_IRQ));

    /* Holding the UART in reset drops a pending interrupt. */
    receive(s, fd, 'k');
    g_assert_true(qtest_get_irq(s, UART0_IRQ));
    qtest_writel(s, RESETS + SET, RESET_UART0);
    g_assert_false(qtest_get_irq(s, UART0_IRQ));
    qtest_writel(s, RESETS + CLR, RESET_UART0);
    g_assert_cmphex(qtest_readl(s, UART0 + RIS) & RXIM, ==, 0);
    g_assert_cmphex(qtest_readl(s, UART0 + FR) & RXFE, ==, RXFE);

    close(fd);
    qtest_quit(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp2350/uart/select", test_select);
    qtest_add_func("/rp2350/uart/select-security", test_select_security);
    qtest_add_func("/rp2350/uart/atomic", test_atomic);
    qtest_add_func("/rp2350/uart/held", test_held);
    qtest_add_data_func("/rp2350/uart/serial-core0", "/machine/core0",
                        test_serial);
    qtest_add_data_func("/rp2350/uart/serial-core1", "/machine/core1",
                        test_serial);
    return g_test_run();
}
