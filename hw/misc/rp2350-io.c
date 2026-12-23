/*
 * RP2350 settled digital mux subset and Bank0 GPIO interrupts.
 * Contracts: pinned io_bank0.h/io_qspi.h; datasheet release 8 section 9.
 * Inputs are explicit digital fixture signals, not an electrical pad model.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/misc/rp2350-io.h"
#include "hw/misc/rp2350-pwm.h"
#include "hw/ssi/rp2350-spi.h"

#define TYPE_RP2350_IO "rp2350-io"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350IO, RP2350_IO)

typedef struct RP2350IOInputs {
    bool spi[6], i2c[2][2], pwm[12];
} RP2350IOInputs;

struct RP2350IO {
    SysBusDevice parent;
    MemoryRegion mmio;
    bool qspi, held_reset;
    uint32_t ctrl[48];
    bool input[48], peri_out[48], peri_oe[48];
    bool sio_out[48], sio_oe[48];
    bool pwm_out[24], pwm_oe[24], pwm_nonsecure;
    qemu_irq pwm_in[12];
    DeviceState *pwm, *spi[2];
    ObjectPropertyAccessor *wire_set;
    bool edge_demand[48], pwm_demand[24];
    qemu_irq pwm_edge_demand[24];
    bool pio_out[3][48], pio_oe[3][48], pio_nonsecure[3], gpio_nonsecure[48];
    bool spi_out[2][3], spi_oe[2][3], spi_nonsecure[2];
    bool i2c_low[2][2], i2c_nonsecure[2], uart_nonsecure[2];
    qemu_irq out[48], oe[48], in[48];
    qemu_irq spi_in[6];
    qemu_irq i2c_in[2][2];
    qemu_irq state[48];
    bool irq_input[48];
    uint32_t edges[6], enable[3][6], force[3][6];
    qemu_irq irq[6]; /* proc0 S/NS, proc1 S/NS, dormant-wake S/NS. */
    RP2350IOInputs inputs;
    bool inputs_dirty;
};

static void io_set_ctrl(RP2350IO *s, unsigned pin, uint32_t value)
{
    uint32_t changed = s->ctrl[pin] ^ value;

    if (changed) {
        rp2350_io_invalidate(DEVICE(s));
    }
    s->inputs_dirty |= (changed & 0x3001f) != 0;
    s->ctrl[pin] = value;
}

static bool io_override(bool source, unsigned value)
{
    return value < 2 ? source ^ value : value == 3;
}

/*
 * Table 677: function 2 is a UART on every pin; function 11 is the same UART's
 * TX and RX on the pins where function 2 is CTS and RTS.
 */
static bool io_is_uart(unsigned pin, unsigned function)
{
    return function == 2 || (function == 11 && (pin & 2));
}

/* Pins 0-3 are UART0, then the instance changes every eight pins. */
static unsigned io_uart_instance(unsigned pin)
{
    return ((pin + 4) >> 3) & 1;
}

static unsigned io_pwm_channel(unsigned pin)
{
    return pin < 32 ? pin % 16 : 16 + (pin - 32) % 8;
}

void rp2350_io_bind_pwm(DeviceState *io, DeviceState *pwm)
{
    RP2350_IO(io)->pwm = pwm;
}

void rp2350_io_bind_spi(DeviceState *io, unsigned instance, DeviceState *spi)
{
    assert(instance < 2);
    RP2350_IO(io)->spi[instance] = spi;
}

void rp2350_io_invalidate(DeviceState *io)
{
    RP2350IO *s = RP2350_IO(io);

    for (unsigned i = 0; i < 2; i++) {
        if (s->spi[i]) {
            rp2350_spi_invalidate(s->spi[i]);
        }
    }
}

static void io_wire_set(Object *obj, Visitor *v, const char *name,
                        void *opaque, Error **errp)
{
    RP2350IO *s = RP2350_IO(obj);

    rp2350_io_invalidate(DEVICE(s));
    s->wire_set(obj, v, name, opaque, errp);
}

bool rp2350_io_panel_route(DeviceState *io)
{
    RP2350IO *s = RP2350_IO(io);

    if (s->qspi || s->held_reset || s->ctrl[18] != 1 || s->ctrl[19] != 1) {
        return false;
    }
    for (unsigned n = 0; n < 48; n++) {
        /* No other SPI0 route, including RX, FSS and duplicate outputs. */
        if (n != 18 && n != 19 && (s->ctrl[n] & 31) == 1 &&
            !((n >> 3) & 1)) {
            return false;
        }
    }
    for (unsigned n = 18; n <= 19; n++) {
        if (s->edge_demand[n]) {
            return false;
        }
        for (unsigned dest = 0; dest < 3; dest++) {
            if (s->enable[dest][n / 8] & (15u << (4 * (n % 8)))) {
                return false;
            }
        }
    }
    return true;
}

bool rp2350_io_pio_panel_route(DeviceState *io)
{
    RP2350IO *s = RP2350_IO(io);

    /* Both pins on PIO0 with no overrides, edge demand or interrupt enable. */
    if (s->qspi || s->held_reset || s->ctrl[18] != 6 || s->ctrl[19] != 6) {
        return false;
    }
    for (unsigned n = 18; n <= 19; n++) {
        if (s->edge_demand[n]) {
            return false;
        }
        for (unsigned dest = 0; dest < 3; dest++) {
            if (s->enable[dest][n / 8] & (15u << (4 * (n % 8)))) {
                return false;
            }
        }
    }
    return true;
}

void rp2350_io_refresh_pin(DeviceState *io, unsigned pin)
{
    RP2350IO *s = RP2350_IO(io);

    assert(pin < 48);
    if (!s->qspi && (s->ctrl[pin] & 31) == 1 &&
        s->spi[(pin >> 3) & 1]) {
        rp2350_spi_observe(s->spi[(pin >> 3) & 1]);
    }
    if (!s->qspi && s->pwm && (s->ctrl[pin] & 31) == 4) {
        rp2350_pwm_refresh(s->pwm, io_pwm_channel(pin));
    }
}

static void io_pwm_demand(RP2350IO *s)
{
    bool demand[24] = { false };

    for (unsigned pin = 0; pin < 48; pin++) {
        if ((s->ctrl[pin] & 31) == 4 && s->edge_demand[pin]) {
            demand[io_pwm_channel(pin)] = true;
        }
    }
    for (unsigned ch = 0; ch < 24; ch++) {
        if (s->pwm_demand[ch] != demand[ch]) {
            s->pwm_demand[ch] = demand[ch];
            qemu_set_irq(s->pwm_edge_demand[ch], demand[ch]);
        }
    }
}

static uint32_t io_irq_raw(RP2350IO *s, unsigned word)
{
    uint32_t value = s->edges[word];

    for (unsigned bit = 0; bit < 8; bit++) {
        value |= (s->irq_input[8 * word + bit] ? 2u : 1u) << (4 * bit);
    }
    return value;
}

static uint32_t io_irq_visible(RP2350IO *s, unsigned word, bool secure)
{
    uint32_t mask = 0;

    for (unsigned bit = 0; bit < 8; bit++) {
        if (secure || s->gpio_nonsecure[8 * word + bit]) {
            mask |= 15u << (4 * bit);
        }
    }
    return mask;
}

static uint32_t io_irq_pending(RP2350IO *s, unsigned dest, unsigned word)
{
    return (io_irq_raw(s, word) & s->enable[dest][word]) | s->force[dest][word];
}

static uint32_t io_irq_summary(RP2350IO *s, unsigned dest, bool nonsecure,
                               unsigned hi)
{
    uint32_t summary = 0;

    for (unsigned word = 4 * hi; word < MIN(4 * hi + 4, 6); word++) {
        uint32_t pending = io_irq_pending(s, dest, word);

        for (unsigned bit = 0; bit < 8; bit++) {
            unsigned pin = 8 * word + bit;

            if (s->gpio_nonsecure[pin] == nonsecure &&
                ((pending >> (4 * bit)) & 15)) {
                summary |= 1u << (pin % 32);
            }
        }
    }
    return summary;
}

static void io_irq_update(RP2350IO *s)
{
    if (s->qspi) {
        return;
    }
    for (unsigned dest = 0; dest < 3; dest++) {
        for (unsigned ns = 0; ns < 2; ns++) {
            bool pending = !s->held_reset &&
                (io_irq_summary(s, dest, ns, 0) ||
                 io_irq_summary(s, dest, ns, 1));

            qemu_set_irq(s->irq[2 * dest + ns], pending);
        }
    }
}

static void io_irq_sample(RP2350IO *s, unsigned pin)
{
    bool value;

    if (s->qspi) {
        return;
    }
    value = io_override(s->input[pin], s->ctrl[pin] >> 28);
    if (value == s->irq_input[pin]) {
        return; /* No level/edge change; control writes update separately. */
    }
    if (!s->held_reset) {
        s->edges[pin / 8] |= (value ? 8u : 4u) << (4 * (pin % 8));
    }
    s->irq_input[pin] = value;
    io_irq_update(s);
}

static MemTxResult io_irq_read(RP2350IO *s, unsigned reg, uint64_t *data,
                              MemTxAttrs attrs)
{
    if (reg < 0x230) {
        unsigned index = reg - 0x200;
        bool ns = index & 8;

        *data = !attrs.secure && !ns ? 0 :
            io_irq_summary(s, index / 16, ns, (index >> 2) & 1);
    } else if (reg < 0x248) {
        unsigned word = (reg - 0x230) / 4;

        *data = io_irq_raw(s, word) & io_irq_visible(s, word, attrs.secure);
    } else {
        unsigned dest = (reg - 0x248) / 0x48;
        unsigned index = (reg - 0x248) % 0x48;
        unsigned word = (index % 0x18) / 4;
        uint32_t value = index < 0x18 ? s->enable[dest][word] :
            index < 0x30 ? s->force[dest][word] : io_irq_pending(s, dest, word);

        *data = value & io_irq_visible(s, word, attrs.secure);
    }
    return MEMTX_OK;
}

static void io_irq_write(RP2350IO *s, unsigned reg, unsigned alias,
                         uint32_t data, MemTxAttrs attrs)
{
    if (reg >= 0x230 && reg < 0x248) {
        unsigned word = (reg - 0x230) / 4;

        s->edges[word] &= ~(data & io_irq_visible(s, word, attrs.secure));
    } else if (reg >= 0x248) {
        unsigned dest = (reg - 0x248) / 0x48;
        unsigned index = (reg - 0x248) % 0x48;
        unsigned word = (index % 0x18) / 4;
        uint32_t mask = io_irq_visible(s, word, attrs.secure);
        uint32_t *value;

        if (index >= 0x30) {
            return; /* INTS is read-only. */
        }
        value = index < 0x18 ? &s->enable[dest][word] : &s->force[dest][word];
        data &= mask;
        switch (alias) {
        case 0:
            *value = (*value & ~mask) | data;
            break;
        case 1:
            *value ^= data;
            break;
        case 2:
            *value |= data;
            break;
        case 3:
            *value &= ~data;
            break;
        }
    }
    io_irq_update(s);
}

static void io_update_inputs(RP2350IO *s, unsigned n)
{
    RP2350IOInputs inputs;

    /* Common peripheral fanout uses INOVER; STATUS INFROMPAD stays raw. */
    qemu_set_irq(s->in[n], io_override(s->input[n], (s->ctrl[n] >> 16) & 3));
    if (s->qspi) {
        return;
    }
    if (s->inputs_dirty) {
        memset(&s->inputs, 0, sizeof(s->inputs));
        s->inputs_dirty = false;
        for (unsigned pin = 0; pin < 48; pin++) {
            unsigned role = pin & 3;

            if ((s->ctrl[pin] & 31) == 1 && role != 3) {
                unsigned signal = role == 0 ? 0 : role == 2 ? 1 : 2;
                unsigned index = 3 * ((pin >> 3) & 1) + signal;

                s->inputs.spi[index] |= io_override(s->input[pin],
                                                   (s->ctrl[pin] >> 16) & 3);
            }
            /* Table677: alternating I2C0/I2C1 SDA/SCL pairs. */
            if ((s->ctrl[pin] & 31) == 3) {
                s->inputs.i2c[(pin >> 1) & 1][!(pin & 1)] |=
                    io_override(s->input[pin], (s->ctrl[pin] >> 16) & 3);
            }
            if ((s->ctrl[pin] & 31) == 4 && (pin & 1)) {
                s->inputs.pwm[io_pwm_channel(pin) / 2] |=
                    io_override(s->input[pin], (s->ctrl[pin] >> 16) & 3);
            }
        }
    }
    /* Preserve this invocation's values if a consumer calls back into IO. */
    inputs = s->inputs;
    /* Empty-set zero is a model convention, not a physical idle guarantee. */
    for (unsigned i = 0; i < 6; i++) {
        qemu_set_irq(s->spi_in[i], inputs.spi[i]);
    }
    /* Present settled data before the clock edge that samples it. */
    for (unsigned i = 0; i < 2; i++) {
        qemu_set_irq(s->i2c_in[i][1], inputs.i2c[i][1]);
        qemu_set_irq(s->i2c_in[i][0], inputs.i2c[i][0]);
    }
    for (unsigned i = 0; i < 12; i++) {
        qemu_set_irq(s->pwm_in[i], inputs.pwm[i]);
    }
}

static bool io_source(RP2350IO *s, unsigned n, bool oe)
{
    unsigned function = s->ctrl[n] & 31;

    if (!s->qspi && function == 4) {
        unsigned channel = io_pwm_channel(n);

        return oe ? s->pwm_oe[channel] : s->pwm_out[channel];
    }
    if (!s->qspi && function == 5) {
        return oe ? s->sio_oe[n] : s->sio_out[n];
    }
    if (!s->qspi && function == 3) {
        /* Open drain: OUT is always zero; OE asserts the low intention. */
        return oe && s->i2c_low[(n >> 1) & 1][!(n & 1)];
    }
    if (s->qspi && !function) {
        return oe ? s->peri_oe[n] : s->peri_out[n];
    }
    if (!s->qspi && function == 1 && (n & 3)) {
        /* Table677: RX, CSn, SCK, TX; producer order is SCK, FSS, TX. */
        unsigned instance = (n >> 3) & 1;
        unsigned signal = (n & 3) == 2 ? 0 : (n & 3) == 1 ? 1 : 2;

        return oe ? s->spi_oe[instance][signal] : s->spi_out[instance][signal];
    }
    if (!s->qspi && function >= 6 && function <= 8) {
        return oe ? s->pio_oe[function - 6][n] : s->pio_out[function - 6][n];
    }
    return false;
}

static void io_update(RP2350IO *s, unsigned n)
{
    unsigned function = s->ctrl[n] & 31;
    bool pio = !s->qspi && function >= 6 && function <= 8;
    bool spi = !s->qspi && function == 1;
    bool i2c = !s->qspi && function == 3;
    bool uart = !s->qspi && io_is_uart(n, function);
    bool out, oe;

    /* Security changes permanently coerce the selected function to NULL. */
    if (s->gpio_nonsecure[n] &&
        ((pio && !s->pio_nonsecure[function - 6]) ||
         (spi && !s->spi_nonsecure[(n >> 3) & 1]) ||
         (i2c && !s->i2c_nonsecure[(n >> 1) & 1]) ||
         (uart && !s->uart_nonsecure[io_uart_instance(n)]) ||
         (!s->qspi && function == 4 && !s->pwm_nonsecure))) {
        io_set_ctrl(s, n, s->ctrl[n] | 31);
    }
    /* Unselected producers may also trigger this common publication path. */
    rp2350_io_refresh_pin(DEVICE(s), n);
    out = io_source(s, n, false);
    oe = io_source(s, n, true);
    /* One packed publication: source, overrides and selected function agree. */
    qemu_set_irq(s->state[n], (out << 8) | (oe << 9) |
        (io_override(out, (s->ctrl[n] >> 12) & 3) << 10) |
        (io_override(oe, (s->ctrl[n] >> 14) & 3) << 11) |
        ((s->ctrl[n] & 31) << 16) |
        (((s->ctrl[n] >> 12) & 63) << 21));
    qemu_set_irq(s->out[n], io_override(out, (s->ctrl[n] >> 12) & 3));
    qemu_set_irq(s->oe[n], io_override(oe, (s->ctrl[n] >> 14) & 3));
    io_update_inputs(s, n);
    if (!s->qspi) {
        io_pwm_demand(s);
    }
}

static MemTxResult io_read(void *opaque, hwaddr offset, uint64_t *data,
                          unsigned size, MemTxAttrs attrs)
{
    RP2350IO *s = opaque;
    unsigned reg = offset & 0xfff;
    unsigned start = s->qspi ? 16 : 0;
    unsigned n = (reg - start) / 8;

    if (!s->qspi && !s->held_reset && reg >= 0x200 && reg <= 0x31c) {
        return io_irq_read(s, reg, data, attrs);
    }
    if (reg < start || n >= (s->qspi ? 6 : 48) || s->held_reset) {
        return MEMTX_DECODE_ERROR;
    }
    rp2350_io_refresh_pin(DEVICE(s), n);
    if (reg & 4) {
        *data = s->ctrl[n];
    } else {
        bool out = io_source(s, n, false);
        bool oe = io_source(s, n, true);

        /* The model has no input synchronizer/filter timing. */
        *data = (io_override(out, (s->ctrl[n] >> 12) & 3) << 9) |
                (io_override(oe, (s->ctrl[n] >> 14) & 3) << 13) |
                (s->input[n] << 17) |
                (io_override(s->input[n], s->ctrl[n] >> 28) << 26);
    }
    return MEMTX_OK;
}

static MemTxResult io_write(void *opaque, hwaddr offset, uint64_t data,
                           unsigned size, MemTxAttrs attrs)
{
    RP2350IO *s = opaque;
    unsigned reg = offset & 0xfff;
    unsigned start = s->qspi ? 16 : 0;
    unsigned n = (reg - start) / 8;
    uint32_t next, function;

    if (!s->qspi && !s->held_reset && reg >= 0x200 && reg <= 0x31c) {
        io_irq_write(s, reg, offset >> 12, data, attrs);
        return MEMTX_OK;
    }
    if (reg < start || n >= (s->qspi ? 6 : 48) || !(reg & 4) || s->held_reset) {
        return MEMTX_DECODE_ERROR;
    }
    data &= 0x3003f01f;
    switch (offset >> 12) {
    case 0:
        next = data;
        break;
    case 1:
        next = s->ctrl[n] ^ data;
        break;
    case 2:
        next = s->ctrl[n] | data;
        break;
    default:
        next = s->ctrl[n] & ~data;
        break;
    }
    /* Bank0 IRQOVER is independent of function; QSPI scope stays unchanged. */
    function = next & ~(s->qspi ? 0x3f000u : 0x3003f000u);
    if (function != 31 &&
        !(!s->qspi && function == 1) &&
        !(!s->qspi && io_is_uart(n, function)) &&
        !(!s->qspi && function == 3) &&
        !(!s->qspi && function == 4) &&
        !(!s->qspi && function == 5) &&
        !(!s->qspi && function >= 6 && function <= 8) &&
        !(s->qspi && !function)) {
        return MEMTX_DECODE_ERROR;
    }
    rp2350_io_refresh_pin(DEVICE(s), n);
    io_set_ctrl(s, n, next);
    rp2350_io_refresh_pin(DEVICE(s), n);
    io_irq_sample(s, n);
    io_update(s, n);
    return MEMTX_OK;
}

static const MemoryRegionOps io_ops = {
    .read_with_attrs = io_read,
    .write_with_attrs = io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void io_input(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;

    s->inputs_dirty |= s->input[n] != !!level;
    s->input[n] = level;
    io_irq_sample(s, n);
    io_update_inputs(s, n);
}

static void io_peripheral(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;
    unsigned pin = n % 48;

    if (n < 48) {
        s->peri_out[pin] = level;
    } else {
        s->peri_oe[pin] = level;
    }
    io_update(s, pin);
}

static void io_sio(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;
    unsigned pin = n % 48;

    if (n < 48) {
        s->sio_out[pin] = level;
    } else {
        s->sio_oe[pin] = level;
    }
    io_update(s, pin);
}

static void io_reset_input(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;
    unsigned i;

    rp2350_io_invalidate(DEVICE(s));
    s->held_reset = level;
    if (level) {
        memset(s->edges, 0, sizeof(s->edges));
        memset(s->enable, 0, sizeof(s->enable));
        memset(s->force, 0, sizeof(s->force));
        for (i = 0; i < (s->qspi ? 6 : 48); i++) {
            io_set_ctrl(s, i, 31);
            s->irq_input[i] = s->input[i];
            io_update(s, i);
        }
    }
    io_irq_update(s);
}

static void io_pio(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;
    unsigned block = n / 96, pin = n % 48;

    if (n % 96 < 48) {
        s->pio_out[block][pin] = level;
    } else {
        s->pio_oe[block][pin] = level;
    }
    io_update(s, pin);
}

static void io_spi(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;
    unsigned instance = n / 6, signal = n % 3;
    bool *source = n % 6 < 3 ? &s->spi_out[instance][signal] :
                                  &s->spi_oe[instance][signal];

    if (*source == !!level) {
        return;
    }
    *source = level;
    for (unsigned i = 0; i < 48; i++) {
        unsigned role = i & 3;

        if ((s->ctrl[i] & 31) == 1 && ((i >> 3) & 1) == instance &&
            role && (role == 2 ? 0 : role == 1 ? 1 : 2) == signal) {
            io_update(s, i);
        }
    }
}

static void io_spi_security(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;

    rp2350_io_invalidate(DEVICE(s));
    s->spi_nonsecure[n] = level;
    for (unsigned i = 0; i < 48; i++) {
        if (((i >> 3) & 1) == n) {
            io_update(s, i);
        }
    }
}

static void io_i2c(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;

    s->i2c_low[n / 2][n % 2] = level;
    for (unsigned pin = 2 * (n / 2) + !(n % 2); pin < 48; pin += 4) {
        io_update(s, pin);
    }
}

static void io_i2c_security(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;

    s->i2c_nonsecure[n] = level;
    for (unsigned pin = 0; pin < 48; pin++) {
        if (((pin >> 1) & 1) == n) {
            io_update(s, pin);
        }
    }
}

static void io_uart_security(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;

    s->uart_nonsecure[n] = level;
    for (unsigned pin = 0; pin < 48; pin++) {
        if (io_uart_instance(pin) == n) {
            io_update(s, pin);
        }
    }
}

static void io_pwm(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;
    unsigned channel = n % 24;

    if (n < 24) {
        s->pwm_out[channel] = level;
    } else {
        s->pwm_oe[channel] = level;
    }
    for (unsigned pin = 0; pin < 48; pin++) {
        if (io_pwm_channel(pin) == channel && (s->ctrl[pin] & 31) == 4) {
            io_update(s, pin);
        }
    }
}

static void io_pwm_security(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;

    s->pwm_nonsecure = level;
    for (unsigned pin = 0; pin < 48; pin++) {
        io_update(s, pin);
    }
}

static void io_edge_demand(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;

    rp2350_io_invalidate(DEVICE(s));
    rp2350_io_refresh_pin(DEVICE(s), n);
    s->edge_demand[n] = level;
    io_pwm_demand(s);
}

static void io_i2c1(void *opaque, int n, int level)
{
    io_i2c(opaque, 2 + n, level);
}

static void io_i2c1_security(void *opaque, int n, int level)
{
    io_i2c_security(opaque, 1, level);
}

static void io_security(void *opaque, int n, int level)
{
    RP2350IO *s = opaque;

    rp2350_io_invalidate(DEVICE(s));
    if (n < 3) {
        s->pio_nonsecure[n] = level;
        for (unsigned i = 0; i < 48; i++) {
            io_update(s, i);
        }
    } else {
        s->gpio_nonsecure[n - 3] = level;
        io_update(s, n - 3);
    }
    io_irq_update(s);
}

static void io_init(Object *obj)
{
    RP2350IO *s = RP2350_IO(obj);

    s->inputs_dirty = true;
    qdev_init_gpio_in_named(DEVICE(s), io_reset_input, "reset", 1);
    qdev_init_gpio_in_named(DEVICE(s), io_input, "pad-input", 48);
    qdev_init_gpio_in_named(DEVICE(s), io_peripheral, "from-peri", 96);
    qdev_init_gpio_in_named(DEVICE(s), io_sio, "from-sio", 96);
    qdev_init_gpio_in_named(DEVICE(s), io_pio, "from-pio", 288);
    qdev_init_gpio_in_named(DEVICE(s), io_security, "security", 51);
    qdev_init_gpio_in_named(DEVICE(s), io_spi, "from-spi", 12);
    qdev_init_gpio_in_named(DEVICE(s), io_spi_security, "spi-nsp", 2);
    qdev_init_gpio_in_named(DEVICE(s), io_i2c, "from-i2c0", 2);
    qdev_init_gpio_in_named(DEVICE(s), io_i2c_security, "i2c0-nsp", 1);
    qdev_init_gpio_in_named(DEVICE(s), io_pwm, "from-pwm", 48);
    qdev_init_gpio_in_named(DEVICE(s), io_pwm_security, "pwm-nsp", 1);
    qdev_init_gpio_in_named(DEVICE(s), io_edge_demand, "edge-demand", 48);
    qdev_init_gpio_in_named(DEVICE(s), io_i2c1, "from-i2c1", 2);
    qdev_init_gpio_in_named(DEVICE(s), io_i2c1_security, "i2c1-nsp", 1);
    qdev_init_gpio_in_named(DEVICE(s), io_uart_security, "uart-nsp", 2);
    qdev_init_gpio_out_named(DEVICE(s), s->out, "out-to-pad", 48);
    qdev_init_gpio_out_named(DEVICE(s), s->oe, "oe-to-pad", 48);
    qdev_init_gpio_out_named(DEVICE(s), s->in, "in-to-peri", 48);
    qdev_init_gpio_out_named(DEVICE(s), s->state, "digital-state", 48);
    static const char *const wires[] = {
        "out-to-pad", "oe-to-pad", "digital-state"
    };
    for (unsigned i = 0; i < ARRAY_SIZE(wires); i++) {
        s->wire_set = rp2350_spi_watch_gpio(DEVICE(s), wires[i], 48, io_wire_set);
    }
    qdev_init_gpio_out_named(DEVICE(s), s->irq, "irq", 6);
    qdev_init_gpio_out_named(DEVICE(s), s->pwm_in, "to-pwm", 12);
    qdev_init_gpio_out_named(DEVICE(s), s->pwm_edge_demand, "pwm-edge-demand", 24);
    if (!s->qspi) {
        qdev_init_gpio_out_named(DEVICE(s), s->spi_in, "to-spi", 6);
        qdev_init_gpio_out_named(DEVICE(s), s->i2c_in[0], "to-i2c0", 2);
        qdev_init_gpio_out_named(DEVICE(s), s->i2c_in[1], "to-i2c1", 2);
    }
    memory_region_init_io(&s->mmio, obj, &io_ops, s, TYPE_RP2350_IO, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static const Property io_props[] = {
    DEFINE_PROP_BOOL("qspi", RP2350IO, qspi, false),
};

static void io_class_init(ObjectClass *oc, const void *data)
{
    device_class_set_props(DEVICE_CLASS(oc), io_props);
}

static const TypeInfo io_info = {
    .name = TYPE_RP2350_IO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350IO),
    .instance_init = io_init,
    .class_init = io_class_init,
};

static void io_register_types(void)
{
    type_register_static(&io_info);
}

type_init(io_register_types)
