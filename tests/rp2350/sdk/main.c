/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pico/stdlib.h"
#include "hardware/clocks.h"

static volatile uint32_t initialized = 0x72a91c53;
static volatile uint32_t zero;
static volatile uint32_t constructor;

static void __attribute__((constructor)) observe_startup(void)
{
    constructor = initialized == 0x72a91c53 && !zero ? 0xc1a04e57 : 0xbad05253;
}

int main(void)
{
    volatile uint32_t *out = (volatile uint32_t *)0x2007f000;

    out[1] = initialized;
    out[2] = zero;
    out[3] = constructor;
    out[4] = clock_get_hz(clk_sys);
    out[0] = 0x53444b30;
    __asm__ volatile("dsb\n.global sdk_wait\nsdk_wait: wfe\nb sdk_wait" ::: "memory");
    __builtin_unreachable();
}
