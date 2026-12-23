/*
 * RP2350 machines: the chip, and the parts of the boards that carry it.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Register/attribution contracts: RP2350 datasheet release 8, sections
 * 3.6.3, 10.2.2 and 10.6; SDK 079c6f39023649b154152db30f1d781e884879bc.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "exec/icount.h"
#include "exec/translation-block.h"
#include "elf.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/irq.h"
#include "hw/core/split-irq.h"
#include "hw/misc/rp2350-pio.h"
#include "hw/misc/rp2350-reset.h"
#include "migration/vmstate.h"
#include "hw/misc/rp2350-sio-gpio.h"
#include "hw/misc/rp2350-pads.h"
#include "hw/misc/rp2350-io.h"
#include "hw/misc/rp2350-pwm.h"
#include "hw/misc/rp2350-xip-image.h"
#include "qemu/units.h"
#include "hw/ssi/rp2350-spi.h"
#include "hw/arm/armv7m.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "system/address-spaces.h"
#include "system/cpus.h"
#include "system/reset.h"
#include "system/system.h"
#include "system/runstate.h"
#include "system/tcg.h"
#include "target/arm/m-profile-cp.h"

#define TYPE_RP2350_MACHINE MACHINE_TYPE_NAME("rp2350")
#define TYPE_RP2350_MEMORY_IOMMU "rp2350-memory-iommu"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350MachineState, RP2350_MACHINE)

typedef struct RP2350Port RP2350Port;

typedef struct RP2350Image {
    MemoryRegion mr;
    RP2350Port *port;
    unsigned pane;
    unsigned length;
} RP2350Image;

struct RP2350Port {
    MemoryRegion mr, view, shared, cpuid, xip, memory;
    IOMMUMemoryRegion memory_iommu;
    AddressSpace checked_memory;
    RP2350MachineState *soc;
    unsigned master;
    bool loading_vectors;
    MemoryRegion image_view;
    AddressSpace image_bus;
    RP2350Image image[8];
};

typedef struct RP2350CoreReset {
    RP2350MachineState *soc;
    bool debugger;
    bool watchdog;
} RP2350CoreReset;

typedef enum RP2350Package {
    RP2350_PACKAGE_BOARD,   /* Not set: the board's package */
    RP2350_QFN60,
    RP2350_QFN80,
} RP2350Package;

static const char *const rp2350_package_names[] = {
    [RP2350_QFN60] = "qfn60",
    [RP2350_QFN80] = "qfn80",
};

/* The I2C devices and camera a board connects to the chip. */
typedef enum RP2350BoardParts {
    RP2350_NO_PARTS,
    /* CST816D/QMI8658C on GPIO12/13 plus a separate camera-peers bus on
     * GPIO22/23 for the OV5640 SCCB. */
    RP2350_TOUCH_LCD_2_PARTS,
    /* One I2C1 bus on GPIO34/35 carries FT6336U touch, the OV5640 SCCB,
     * QMI8658C and ES8311 (rp2350-i2c-peers board35). */
    RP2350_TOUCH_LCD_3_5_PARTS,
} RP2350BoardParts;

/*
 * The supported boards. Each also names a machine, rp2350-<name>. Everything
 * not listed here is the chip and is the same on every board.
 */
typedef struct RP2350Board {
    const char *name;           /* board= value */
    const char *desc;
    RP2350Package package;      /* Default for the package property */
    RP2350BoardParts parts;
} RP2350Board;

static const RP2350Board rp2350_boards[] = {
    { "touch-lcd-2", "Waveshare RP2350-Touch-LCD-2", RP2350_QFN60,
      RP2350_TOUCH_LCD_2_PARTS },
    { "touch-lcd-3-5", "Waveshare RP2350-Touch-LCD-3.5", RP2350_QFN80,
      RP2350_TOUCH_LCD_3_5_PARTS },
    { "pico2", "Raspberry Pi Pico 2", RP2350_QFN60, RP2350_NO_PARTS },
};

/*
 * Silicon steppings the model distinguishes. Each flag is one observable
 * difference from a4-control; the comment gives its source.
 */
typedef struct RP2350Stepping {
    const char *name;           /* silicon-profile= value */
    /* SYSINFO CHIP_ID.REVISION 2 (datasheet C.1, p1349) and GITREF_RP2350
     * 0x5a09d5a2 (docs/specs/rp2350-measurements.rst). */
    bool a2_identity;
    /* CLK_SYS_CTRL resets to clk_ref; A3 changed it to AUX/ROSC (C.2.1). */
    bool clk_sys_ref_reset;
    /* CPU NSP writes to POWMAN SCRATCH0/BOOT3 are ignored without a fault
     * (docs/specs/rp2350-measurements.rst). */
    bool powman_nsp_scratch_ignored;
    /* RP2350-E3 (D.1.1, p1351): in QFN-60, GPIO_NSMASK guards the wrong
     * PADS_BANK0 registers. Fixed in A3 (C.2.1). */
    bool erratum_e3;
    /* Unmeasured on A2, so a convention: see rp2350_core_reset_salts(). */
    bool core_reset_clears_own_salt;
} RP2350Stepping;

static const RP2350Stepping rp2350_steppings[] = {
    { "a4-control" },
    { "a2", .a2_identity = true, .clk_sys_ref_reset = true,
      .powman_nsp_scratch_ignored = true, .erratum_e3 = true,
      .core_reset_clears_own_salt = true },
};

struct RP2350MachineState {
    MachineState parent;
    ARMv7MState core[2];
    RP2350Port port[3];
    MemoryRegion sram, rom, control, xip_aux_qmi, uart_atomic;
    AddressSpace bus, dma_bus;
    uint8_t uart_access, powman_access, watchdog_access, clocks_access, lock;
    uint8_t resets_access, rosc_access, trng_access, sha_access, sysinfo_access;
    uint8_t xosc_access, pll_access[2];
    uint8_t otp_access, psm_access;
    uint8_t pads_access[2], io_access[2];
    uint8_t ticks_access, timer_access, usb_access;
    uint8_t qmi_access, xip_access, xip_ctrl_access, xip_aux_access;
    uint8_t rom_access, sram_access[10], dma_access;
    uint8_t pio_access[3];
    uint8_t spi_access[2];
    uint8_t i2c_access[2];
    /* Policy words for endpoints that have no functional model yet. */
    uint8_t absent_access[9];
    uint8_t force_core_ns;
    DeviceState *i2c[2], *spi[2], *uart;
    bool uart_held; /* by RESETS */
    uint8_t pwm_access;
    RP2350PIOFabric *pio;
    DeviceState *dma, *bank0, *resets, *sio_gpio, *bank0_pads;
    DeviceState *qmi, *xip;
    bool xip_checked, images_ready;
    unsigned image_allowed;
    uint32_t gpio_nsmask[2];
    uint64_t digital_inputs, qspi_inputs, gpio_in;
    const RP2350Stepping *stepping;
    const RP2350Board *board;
    RP2350Package package;
    bool quick_mode, fast_mode, profile_locked;
    /* Opt-in accurate idle warp (idle-warp=on); startup-only, default off. */
    bool idle_warp, idle_warp_set;
    Notifier idle_warp_exit;
    const char *icount_wake; /* explicit icount-wake value, or NULL */
    /* Opt-in PIO deadline coalescing; see rp2350-pio.h. Startup-only. */
    uint8_t pio_coalesce;
    bool pio_skip_backoff;
    uint32_t pio_coalesce_cap, pio_coalesce_mutant;
    bool dma_request_fixture;
    char *dvp_source, *dvp_file;
    uint32_t dvp_pclk_hz;
    qemu_irq *gpio_input;
    DeviceState *powman, *watchdog;
    uint32_t watchdog_cause;
    DeviceState *otp, *rosc, *xosc, *clocks, *ticks, *bootram;
    qemu_irq watchdog_core_reset;
    qemu_irq proc1_ready;
    bool proc1_held;
    /* SYSRESETREQ, PSM watchdog, PSM.FRCE_OFF.PROC1. */
    RP2350CoreReset core_reset[3];
    bool external_irq[2][52];
    /*
     * Cached qdev input handles. Named-GPIO lookup hashes and compares
     * strings; these sit on per-edge and per-IRQ paths. The handles are
     * stable once the children are initialized, so this is a lookup cache,
     * not a behavior change.
     */
    qemu_irq core_irq[2][52];
    qemu_irq core_nmi[2];
    qemu_irq pio_gpio_in[3][48];
    /* Datasheet3.1.5: four entries per direction, independently banked S/NS.
     * The pinned SDK comment says eight; silicon depth remains unqualified. */
    uint32_t fifo[2][2][4];
    uint8_t fifo_count[2][2], fifo_errors[2][2];
    uint32_t spinlocks[2];
    /* SIO table78: per-core Secure policy; INTERP/TMDS remain unsupported.
     * Bit4 is documented reserved but A2 stores it (measured). */
    uint32_t peri_nonsec[2];
    bool salt_valid[2];
    uint64_t salt[2];
    uint8_t rcp_count[2];
    bool rcp_fault[2], rcp_panic_wait[2];
    /* Limited DCP control subset: core, security bank, X/Y mantissa. */
    uint64_t dcp_mantissa[2][2][2];
    bool dcp_engaged[2][2];
};

static inline qemu_irq rp2350_core_irq(RP2350MachineState *s, unsigned core,
                                       unsigned irq)
{
    assert(irq < ARRAY_SIZE(s->core_irq[core]) && s->core_irq[core][irq]);
    return s->core_irq[core][irq];
}

static inline qemu_irq rp2350_core_nmi(RP2350MachineState *s, unsigned core)
{
    assert(s->core_nmi[core]);
    return s->core_nmi[core];
}

static void rp2350_idau_access(IDAUInterface *ii, uint32_t address,
                             bool fetch, int *region, bool *exempt,
                             bool *ns, bool *nsc,
                             uint32_t *base, uint32_t *limit)
{
    unsigned top = address >> 28;
    unsigned rom = address & 0x7fff;

    *region = IREGION_NOTVALID;
    *exempt = top == 4 || top == 5 || top == 13;
    *ns = true;
    *nsc = false;
    *base = address & 0xf0000000;
    *limit = *base | 0x0fffffff;
    if (top == 0) {
        uint32_t block = address & ~0x7fff;

        *exempt = rom < 0x4300 || (!fetch && rom < 0x7e00);
        *ns = rom < 0x7e00;
        *nsc = rom >= 0x7e00;
        *base = block;
        if (rom >= 0x7e00) {
            /* A4 ROM initial_sau_value requires TT.IRVALID and IREGION=2. */
            *region = 2;
            *base += 0x7e00;
            *limit = block + 0x7fff;
        } else if (fetch && rom >= 0x4300) {
            *base += 0x4300;
            *limit = block + 0x7dff;
        } else {
            *limit = block + (fetch ? 0x42ff : 0x7dff);
        }
    }
}

static void rp2350_idau(IDAUInterface *ii, uint32_t address, int *region,
                        bool *exempt, bool *ns, bool *nsc)
{
    uint32_t base, limit;

    rp2350_idau_access(ii, address, false, region, exempt, ns, nsc,
                       &base, &limit);
}

static bool rp2350_allowed(uint8_t access, MemTxAttrs attrs)
{
    unsigned master;

    if (attrs.unspecified || attrs.requester_id > 3) {
        return false;
    }
    master = 1u << (4 + attrs.requester_id);
    if (!(access & master)) {
        return false;
    }
    if (attrs.secure) {
        return (access & 8) && (!attrs.user || (access & 4));
    }
    return (access & 2) && (!attrs.user || (access & 1));
}

/* FORCE_CORE_NS affects system-bus transactions, not local SIO/EPPB. */
static MemTxAttrs rp2350_bus_attrs(RP2350Port *p, MemTxAttrs attrs)
{
    if (attrs.unspecified) {
        attrs.requester_id = 3;
        attrs.secure = true;
        attrs.user = false;
    } else {
        attrs.requester_id = p->master;
        if (p->master == 1 && p->soc->force_core_ns) {
            attrs.secure = false;
        }
    }
    attrs.unspecified = false;
    return attrs;
}

static void rp2350_spi_policy_changed(RP2350MachineState *s)
{
    for (unsigned i = 0; i < 2; i++) {
        bool nonsecure = s->spi_access[i] & 2;

        qemu_set_irq(qdev_get_gpio_in_named(s->bank0, "spi-nsp", i), nonsecure);
    }
}

static void rp2350_spi_wire_observe(RP2350MachineState *s, bool changed)
{
    for (unsigned i = 0; i < 2; i++) {
        if (s->spi[i]) {
            if (changed) {
                rp2350_spi_invalidate(s->spi[i]);
            } else {
                rp2350_spi_observe(s->spi[i]);
            }
        }
    }
}

static void rp2350_i2c_policy_changed(RP2350MachineState *s)
{
    for (unsigned i = 0; i < 2; i++) {
        bool nonsecure = s->i2c_access[i] & 2;
        g_autofree char *io = g_strdup_printf("i2c%u-nsp", i);

        qemu_set_irq(qdev_get_gpio_in_named(s->bank0, io, 0), nonsecure);
    }
}

static uint8_t *rp2350_absent_policy_word(RP2350MachineState *s, hwaddr addr);

static void rp2350_uart_policy_changed(RP2350MachineState *s)
{
    qemu_set_irq(qdev_get_gpio_in_named(s->bank0, "uart-nsp", 0),
                 s->uart_access & 2);
    qemu_set_irq(qdev_get_gpio_in_named(s->bank0, "uart-nsp", 1),
                 *rp2350_absent_policy_word(s, 0xa4) & 2);
}

static void rp2350_pwm_policy_changed(RP2350MachineState *s)
{
    bool nonsecure = s->pwm_access & 2;

    qemu_set_irq(qdev_get_gpio_in_named(s->bank0, "pwm-nsp", 0), nonsecure);
}

static void rp2350_pio_policy_changed(RP2350MachineState *s)
{
    uint64_t mask = s->gpio_nsmask[0] |
                    ((uint64_t)(s->gpio_nsmask[1] & 0xffff) << 32);

    if (!s->pio) {
        return;
    }
    for (unsigned i = 0; i < 3; i++) {
        bool nonsecure = s->pio_access[i] & 2;

        rp2350_pio_set_security(&s->pio->pio[i], nonsecure, mask);
        qemu_set_irq(qdev_get_gpio_in_named(s->bank0, "security", i), nonsecure);
        if (!s->dma_request_fixture) {
            for (unsigned n = 0; n < 8; n++) {
                rp2350_dma_request_set_access(s->dma, 8 * i + n,
                                              s->pio_access[i]);
            }
        }
    }
    for (unsigned n = 0; n < 48; n++) {
        qemu_set_irq(qdev_get_gpio_in_named(s->bank0, "security", 3 + n),
                      (mask >> n) & 1);
    }
}

static MemTxResult rp2350_xip_read(void *, hwaddr, uint64_t *, unsigned,
                                  MemTxAttrs);
static MemTxResult rp2350_xip_write(void *, hwaddr, uint64_t, unsigned,
                                   MemTxAttrs);

/* Checked canonical memory, including fetches and each striped word beat. */
static MemTxResult rp2350_memory_access(RP2350Port *p, hwaddr addr,
                                       uint64_t *data, unsigned size,
                                       MemTxAttrs attrs, bool write)
{
    bool ram = addr >= 0x20000000 && addr < 0x20082000;
    uint8_t access, bytes[4];
    MemTxResult result;

    if (addr >= 0x10000000 && addr < 0x20000000) {
        return write ? rp2350_xip_write(p, addr - 0x10000000, *data, size, attrs) :
                       rp2350_xip_read(p, addr - 0x10000000, data, size, attrs);
    }
    if (!ram && addr >= 0x8000) {
        return MEMTX_DECODE_ERROR;
    }
    attrs = rp2350_bus_attrs(p, attrs);
    if (ram) {
        hwaddr off = addr - 0x20000000;
        unsigned bank = off < 0x80000 ? 4 * (off >> 18) + ((off >> 2) & 3) :
                                       8 + ((off >> 12) & 1);

        access = p->soc->sram_access[bank];
    } else {
        access = p->soc->rom_access;
    }
    if (!rp2350_allowed(access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (write) {
        /* Datasheet4.1: allowed ROM writes are ignored without a bus fault. */
        if (!ram) {
            return MEMTX_OK;
        }
        for (unsigned i = 0; i < size; i++) {
            bytes[i] = *data >> (8 * i);
        }
        return address_space_write(&p->soc->bus, addr, attrs, bytes, size);
    }
    result = address_space_read(&p->soc->bus, addr, attrs, bytes, size);
    *data = 0;
    for (unsigned i = 0; i < size; i++) {
        *data |= (uint64_t)bytes[i] << (8 * i);
    }
    return result;
}

static MemTxResult rp2350_memory_read(void *opaque, hwaddr addr, uint64_t *data,
                                     unsigned size, MemTxAttrs attrs)
{
    RP2350Port *p = opaque;

    /*
     * M-profile cpu_reset uses ldl_phys (unspecified) for SP and PC. These
     * are privileged vector reads by this core, subject to FORCE_CORE_NS
     * and ACCESSCTRL like any other transaction on its port.
     */
    if (attrs.unspecified && p->loading_vectors) {
        attrs = (MemTxAttrs) { .secure = true };
    }
    return rp2350_memory_access(p, addr, data, size, attrs, false);
}

static MemTxResult rp2350_memory_write(void *opaque, hwaddr addr, uint64_t data,
                                      unsigned size, MemTxAttrs attrs)
{
    return rp2350_memory_access(opaque, addr, &data, size, attrs, true);
}

static const MemoryRegionOps rp2350_memory_ops = {
    .read_with_attrs = rp2350_memory_read,
    .write_with_attrs = rp2350_memory_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* Each port supplies the master; indexes separate NSP, NSU, SP, SU and
 * unspecified debugger accesses. Never reuse a CPU grant for a debugger.
 */
static int rp2350_memory_index(IOMMUMemoryRegion *iommu, MemTxAttrs attrs)
{
    return attrs.unspecified ? 4 : 2 * attrs.secure + attrs.user;
}

static int rp2350_memory_num_indexes(IOMMUMemoryRegion *iommu)
{
    return 5;
}

static IOMMUTLBEntry rp2350_memory_translate(IOMMUMemoryRegion *iommu,
                                            hwaddr addr, IOMMUAccessFlags flags,
                                            int index)
{
    RP2350Port *p = container_of(iommu, RP2350Port, memory_iommu);
    RP2350MachineState *s = p->soc;
    MemTxAttrs attrs = { .requester_id = p->master,
                        .secure = index / 2, .user = index & 1 };
    bool allowed = false;
    IOMMUTLBEntry entry = {
        .iova = addr & ~UINT64_C(0xfff),
        .translated_addr = addr & ~UINT64_C(0xfff),
        .addr_mask = 0xfff,
        .perm = IOMMU_RW,
        .target_as = &p->checked_memory,
    };

    /* DMA and debugger retain beat-by-beat checked transactions. CPU pages
     * may expose the SAME backing RAM only when the entire page is allowed.
     * Main SRAM stripes across four banks every four bytes: a single allowed
     * addressed word is insufficient to grant the page.
     */
    /* Outside the release's icount mode, MMIO need not end the current TB.
     * Keep the original checked path there instead of permitting stale
     * instruction execution after a same-TB policy mutation.
     */
    if (icount_enabled() && p->master < 2 && index < 4 &&
        !(p->master == 1 && s->force_core_ns)) {
        if (!s->xip_checked && addr >= 0x10000000 && addr < 0x12000000 &&
            rp2350_allowed(qatomic_read(&s->xip_access), attrs) &&
            (qatomic_load_acquire(&s->image_allowed) & (1u << attrs.secure))) {
            unsigned pane = (addr - 0x10000000) >> 22;
            RP2350Image *image = &p->image[pane];
            unsigned length = qatomic_load_acquire(&image->length);

            if ((addr & 0x3fffff) < length) {
                entry.target_as = &p->image_bus;
                entry.translated_addr -= 0x10000000;
                return entry;
            }
        }
        if (addr < 0x8000) {
            allowed = rp2350_allowed(s->rom_access, attrs);
        } else if (addr >= 0x20000000 && addr < 0x20080000) {
            unsigned bank = 4 * ((addr - 0x20000000) >> 18);

            allowed = true;
            for (unsigned i = 0; i < 4; i++) {
                allowed &= rp2350_allowed(s->sram_access[bank + i], attrs);
            }
        } else if (addr >= 0x20080000 && addr < 0x20082000) {
            unsigned bank = 8 + ((addr >> 12) & 1);

            allowed = rp2350_allowed(s->sram_access[bank], attrs);
        }
    }
    if (allowed) {
        entry.target_as = &s->bus;
    }
    return entry;
}

static void rp2350_memory_policy_work(CPUState *cpu, run_on_cpu_data data)
{
    RP2350MachineState *s = data.host_ptr;
    IOMMUTLBEvent event = {
        .type = IOMMU_NOTIFIER_UNMAP,
        .entry = { .iova = 0, .addr_mask = UINT32_MAX, .perm = IOMMU_NONE },
    };

    /* Only controller/reset/policy callbacks prepare images, under BQL.
     * Translation consumes published metadata: it never copies bytes or
     * acquires BQL while TCG may hold translation-page locks. This also
     * serializes QTest/debugger writes with first publication.
     */
    if (s->images_ready) {
        unsigned mask;

        assert(bql_locked());
        qatomic_store_release(&s->image_allowed, 0);
        mask = rp2350_xip_image_allowed(s->xip, false) |
               (rp2350_xip_image_allowed(s->xip, true) << 1);
        for (unsigned port = 0; port < 2; port++) {
            for (unsigned pane = 0; pane < 8; pane++) {
                RP2350Image *image = &s->port[port].image[pane];
                unsigned length = 0;

                qatomic_store_release(&image->length, 0);
                if (mask) {
                    length = rp2350_qmi_image(s->qmi, pane,
                                         memory_region_get_ram_ptr(&image->mr));
                }
                memory_region_flush_rom_device(&image->mr, 0, 4 * MiB);
                /* Dirty tracking can skip a first TB still being generated.
                 * Unconditionally take the image page locks before publishing
                 * replacement bytes, including that in-flight translation.
                 */
                ram_addr_t base = memory_region_get_ram_addr(&image->mr);

                if (tcg_enabled()) {
                    tb_invalidate_phys_range(NULL, base, base + 4 * MiB - 1);
                }
                qatomic_store_release(&image->length, length);
            }
        }
        qatomic_store_release(&s->image_allowed, mask);
    }
    for (unsigned port = 0; port < 3; port++) {
        for (unsigned index = 0; index < 5; index++) {
            memory_region_notify_iommu(&s->port[port].memory_iommu, index, event);
        }
    }
    /* A TLB flush alone leaves directly chained TBs executable. Unlink them
     * synchronously, including translations shared between cores/contexts.
     * Use RAM-block addresses, not guest physical addresses. The supported
     * single-threaded/icount execution ends its TB at the policy MMIO write.
     */
    tb_invalidate_phys_range(NULL, memory_region_get_ram_addr(&s->rom),
                             memory_region_get_ram_addr(&s->rom) + 0x7fff);
    tb_invalidate_phys_range(NULL, memory_region_get_ram_addr(&s->sram),
                             memory_region_get_ram_addr(&s->sram) + 0x81fff);
}

static void rp2350_memory_policy_changed(RP2350MachineState *s)
{
    if (s->images_ready && icount_enabled()) {
        /* IOMMU notifications flush CPU TLBs synchronously. A host controller
         * write must not flush them during a running translated MMIO access.
         * Single-threaded TCG shares this thread between both cores; wait for
         * it to finish the current access before publishing or invalidating.
         */
        run_on_cpu(CPU(s->core[0].cpu), rp2350_memory_policy_work,
                   RUN_ON_CPU_HOST_PTR(s));
    } else {
        rp2350_memory_policy_work(NULL, RUN_ON_CPU_HOST_PTR(s));
    }
}

static RP2350Package rp2350_package(RP2350MachineState *s)
{
    return s->package ? s->package : s->board->package;
}

/* NSMASK filtering is additional to the endpoint's ACCESSCTRL bus filter. */
static bool rp2350_gpio_hidden(RP2350MachineState *s, hwaddr addr,
                               MemTxAttrs attrs)
{
    unsigned n, bit;
    static const uint8_t pad_qspi[] = { 26, 28, 29, 30, 31, 27 };
    /*
     * RP2350-E3 (datasheet D.1.1, p1351) affects A2 in QFN-60 only: pad
     * registers use physical, not logical masks. The 3.5-inch board is QFN-80.
     */
    static const uint8_t pad_a2_qfn60[] = {
        8, 9, 10, 11, 12, 13, 14, 15, 17, 18, 19, 20, 21, 22, 23,
        24, 28, 29, 30, 33, 34, 35, 36, 37, 38, 39, 44, 45, 46, 47,
    };

    if (attrs.secure) {
        return false;
    }
    if (addr >= 0x40038000 && addr < 0x4003c000) {
        n = (addr & 0xfff) / 4;
        if (!n || n > 48) {
            return false;
        }
        bit = s->stepping->erratum_e3 && rp2350_package(s) == RP2350_QFN60 &&
              n <= ARRAY_SIZE(pad_a2_qfn60) ? pad_a2_qfn60[n - 1] : n - 1;
    } else if (addr >= 0x40040000 && addr < 0x40044000) {
        n = (addr & 0xfff) / 4;
        if (!n || n > 6) {
            return false;
        }
        bit = 32 + pad_qspi[n - 1];
    } else if (addr >= 0x40028000 && addr < 0x4002c000) {
        n = (addr & 0xfff) / 8;
        if (n >= 48) {
            return false;
        }
        bit = n;
    } else if (addr >= 0x40030000 && addr < 0x40034000) {
        /* IO_QSPI: USB DP, USB DM, SCK, CSN, SD0..3 are GPIO_NSMASK1 bits
         * 24..31 (datasheet 10.6.1, p740), eight bytes of registers each. */
        n = (addr & 0xfff);
        if (n >= 64) {
            return false;
        }
        bit = 56 + n / 8;
    } else {
        return false;
    }
    return !(s->gpio_nsmask[bit / 32] & (1u << (bit % 32)));
}

/*
 * Peripheral accesses cross this checked, attribute-preserving port.
 * SRAM ACCESSCTRL policy is not implemented by this fixture.
 */
/*
 * Datasheet 10.6.2.2: a peripheral's RESETS bit is Non-secure-accessible if
 * and only if the peripheral is. JTAG has no bus peripheral, so Non-secure
 * code never sees its bit.
 */
static void rp2350_resets_policy_changed(RP2350MachineState *s)
{
    /* Indexed by RESETS bit (datasheet 7.5.3); absent_access order is
     * rp2350_absent_policy. */
    const uint8_t *access[29] = {
        [0] = &s->absent_access[3],  /* ADC */
        [1] = &s->absent_access[2],  /* BUSCTRL */
        [2] = &s->dma_access,
        [3] = &s->absent_access[4],  /* HSTX */
        [4] = &s->i2c_access[0],
        [5] = &s->i2c_access[1],
        [6] = &s->io_access[0],      /* IO_BANK0 */
        [7] = &s->io_access[1],      /* IO_QSPI is ACCESSCTRL IO_BANK1 */
        [9] = &s->pads_access[0],
        [10] = &s->pads_access[1],
        [11] = &s->pio_access[0],
        [12] = &s->pio_access[1],
        [13] = &s->pio_access[2],
        [14] = &s->pll_access[0],
        [15] = &s->pll_access[1],
        [16] = &s->pwm_access,
        [17] = &s->sha_access,
        [18] = &s->spi_access[0],
        [19] = &s->spi_access[1],
        [20] = &s->absent_access[8], /* SYSCFG */
        [21] = &s->sysinfo_access,
        [22] = &s->absent_access[7], /* TBMAN */
        [23] = &s->timer_access,
        [24] = &s->absent_access[5], /* TIMER1 */
        [25] = &s->trng_access,
        [26] = &s->uart_access,
        [27] = &s->absent_access[6], /* UART1 */
        [28] = &s->usb_access,
    };

    for (unsigned bit = 0; bit < ARRAY_SIZE(access); bit++) {
        qemu_set_irq(qdev_get_gpio_in_named(s->resets, "nonsecure", bit),
                     access[bit] && (*access[bit] & 2));
    }
}

static MemTxResult rp2350_port_read(void *opaque, hwaddr addr, uint64_t *data,
                                  unsigned size, MemTxAttrs attrs)
{
    RP2350Port *p = opaque;
    uint8_t bytes[8] = {};
    MemTxResult result;
    unsigned i;

    addr += 0x40000000;
    attrs = rp2350_bus_attrs(p, attrs);
    if (attrs.fetch) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x50200000 && addr < 0x50500000 &&
        !rp2350_allowed(p->soc->pio_access[(addr - 0x50200000) >> 20], attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x50000000 && addr < 0x50004000 &&
        !rp2350_allowed(p->soc->dma_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400c8000 && addr < 0x400cc000 &&
        !rp2350_allowed(p->soc->xip_ctrl_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x50500000 && addr < 0x50501000 &&
        !rp2350_allowed(p->soc->xip_aux_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400d0000 && addr < 0x400d4000 &&
        !rp2350_allowed(p->soc->qmi_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x50100000 && addr < 0x50114000 &&
        !rp2350_allowed(p->soc->usb_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40000000 && addr < 0x40004000 &&
        !rp2350_allowed(p->soc->sysinfo_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40008000 && addr < 0x4000c000 &&
        !rp2350_allowed(*rp2350_absent_policy_word(p->soc, 0xbc), attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40120000 && addr < 0x40140000 &&
        !rp2350_allowed(p->soc->otp_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40108000 && addr < 0x4010c000 &&
        !rp2350_allowed(p->soc->ticks_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400b0000 && addr < 0x400b4000 &&
        !rp2350_allowed(p->soc->timer_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40010000 && addr < 0x40014000 &&
        !rp2350_allowed(p->soc->clocks_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40018000 && addr < 0x4001c000 &&
        !rp2350_allowed(p->soc->psm_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40020000 && addr < 0x40024000 &&
        !rp2350_allowed(p->soc->resets_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (((addr >= 0x40038000 && addr < 0x4003c000) ||
         (addr >= 0x40040000 && addr < 0x40044000)) &&
        !rp2350_allowed(p->soc->pads_access[(addr - 0x40038000) / 0x8000],
                        attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (((addr >= 0x40028000 && addr < 0x4002c000) ||
         (addr >= 0x40030000 && addr < 0x40034000)) &&
        !rp2350_allowed(p->soc->io_access[(addr - 0x40028000) / 0x8000],
                        attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40048000 && addr < 0x4004c000 &&
        !rp2350_allowed(p->soc->xosc_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (((addr >= 0x40050000 && addr < 0x40054000) ||
         (addr >= 0x40058000 && addr < 0x4005c000)) &&
        !rp2350_allowed(p->soc->pll_access[(addr - 0x40050000) / 0x8000],
                        attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400e8000 && addr < 0x400ec000 &&
        !rp2350_allowed(p->soc->rosc_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400f0000 && addr < 0x400f4000 &&
        !rp2350_allowed(p->soc->trng_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400f8000 && addr < 0x400fc000 &&
        !rp2350_allowed(p->soc->sha_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40070000 && addr < 0x40074000 &&
        !rp2350_allowed(p->soc->uart_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40080000 && addr < 0x40090000 &&
        !rp2350_allowed(p->soc->spi_access[(addr - 0x40080000) / 0x8000],
                        attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40090000 && addr < 0x400a0000 &&
        !rp2350_allowed(p->soc->i2c_access[(addr - 0x40090000) / 0x8000],
                        attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400a8000 && addr < 0x400ac000 &&
        !rp2350_allowed(p->soc->pwm_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40100000 && addr < 0x40104000 &&
        !rp2350_allowed(p->soc->powman_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400d8000 && addr < 0x400dc000 &&
        !rp2350_allowed(p->soc->watchdog_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (size == 4 && !(addr & 3) && rp2350_gpio_hidden(p->soc, addr, attrs)) {
        *data = 0;
        return MEMTX_OK;
    }
    /* CPU, DMA and debugger all cross this checked port. SPI polling is
     * independent of the wire; other observations materialize elapsed edges.
     */
    if (addr < 0x40080000 || addr >= 0x40090000) {
        rp2350_spi_wire_observe(p->soc, false);
    }
    result = address_space_read(&p->soc->bus, addr, attrs, bytes, size);
    *data = 0;
    for (i = 0; i < size; i++) {
        *data |= (uint64_t)bytes[i] << (8 * i);
    }
    return result;
}

static MemTxResult rp2350_port_write(void *opaque, hwaddr addr, uint64_t data,
                                   unsigned size, MemTxAttrs attrs)
{
    RP2350Port *p = opaque;
    uint8_t bytes[8];
    unsigned i;

    addr += 0x40000000;
    attrs = rp2350_bus_attrs(p, attrs);
    if (attrs.fetch) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x50200000 && addr < 0x50500000 &&
        !rp2350_allowed(p->soc->pio_access[(addr - 0x50200000) >> 20], attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x50000000 && addr < 0x50004000 &&
        !rp2350_allowed(p->soc->dma_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400c8000 && addr < 0x400cc000 &&
        !rp2350_allowed(p->soc->xip_ctrl_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x50500000 && addr < 0x50501000 &&
        !rp2350_allowed(p->soc->xip_aux_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400d0000 && addr < 0x400d4000 &&
        !rp2350_allowed(p->soc->qmi_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x50100000 && addr < 0x50114000 &&
        !rp2350_allowed(p->soc->usb_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40000000 && addr < 0x40004000 &&
        !rp2350_allowed(p->soc->sysinfo_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40008000 && addr < 0x4000c000 &&
        !rp2350_allowed(*rp2350_absent_policy_word(p->soc, 0xbc), attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40120000 && addr < 0x40140000 &&
        !rp2350_allowed(p->soc->otp_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40108000 && addr < 0x4010c000 &&
        !rp2350_allowed(p->soc->ticks_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400b0000 && addr < 0x400b4000 &&
        !rp2350_allowed(p->soc->timer_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40010000 && addr < 0x40014000 &&
        !rp2350_allowed(p->soc->clocks_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40018000 && addr < 0x4001c000 &&
        !rp2350_allowed(p->soc->psm_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40020000 && addr < 0x40024000 &&
        !rp2350_allowed(p->soc->resets_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (((addr >= 0x40038000 && addr < 0x4003c000) ||
         (addr >= 0x40040000 && addr < 0x40044000)) &&
        !rp2350_allowed(p->soc->pads_access[(addr - 0x40038000) / 0x8000],
                        attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (((addr >= 0x40028000 && addr < 0x4002c000) ||
         (addr >= 0x40030000 && addr < 0x40034000)) &&
        !rp2350_allowed(p->soc->io_access[(addr - 0x40028000) / 0x8000],
                        attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40048000 && addr < 0x4004c000 &&
        !rp2350_allowed(p->soc->xosc_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (((addr >= 0x40050000 && addr < 0x40054000) ||
         (addr >= 0x40058000 && addr < 0x4005c000)) &&
        !rp2350_allowed(p->soc->pll_access[(addr - 0x40050000) / 0x8000],
                        attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400e8000 && addr < 0x400ec000 &&
        !rp2350_allowed(p->soc->rosc_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400f0000 && addr < 0x400f4000 &&
        !rp2350_allowed(p->soc->trng_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400f8000 && addr < 0x400fc000 &&
        !rp2350_allowed(p->soc->sha_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40070000 && addr < 0x40074000 &&
        !rp2350_allowed(p->soc->uart_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40070000 && addr < 0x40074000 && p->soc->uart_held) {
        return MEMTX_OK;
    }
    if (addr >= 0x40080000 && addr < 0x40090000 &&
        !rp2350_allowed(p->soc->spi_access[(addr - 0x40080000) / 0x8000],
                        attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40090000 && addr < 0x400a0000 &&
        !rp2350_allowed(p->soc->i2c_access[(addr - 0x40090000) / 0x8000],
                        attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400a8000 && addr < 0x400ac000 &&
        !rp2350_allowed(p->soc->pwm_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x40100000 && addr < 0x40104000 &&
        !rp2350_allowed(p->soc->powman_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (addr >= 0x400d8000 && addr < 0x400dc000 &&
        !rp2350_allowed(p->soc->watchdog_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (size == 4 && !(addr & 3) && rp2350_gpio_hidden(p->soc, addr, attrs)) {
        return MEMTX_OK;
    }
    if (addr < 0x40080000 || addr >= 0x40090000) {
        rp2350_spi_wire_observe(p->soc, true);
    }
    for (i = 0; i < size; i++) {
        bytes[i] = data >> (8 * i);
    }
    return address_space_write(&p->soc->bus, addr, attrs, bytes, size);
}

static const MemoryRegionOps rp2350_port_ops = {
    .read_with_attrs = rp2350_port_read,
    .write_with_attrs = rp2350_port_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    /* TCG may present LDRD/STRD as one access; the RP bus carries two beats. */
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static MemTxResult rp2350_xip_read(void *opaque, hwaddr addr, uint64_t *data,
                                 unsigned size, MemTxAttrs attrs)
{
    RP2350Port *p = opaque;
    uint8_t bytes[4] = {};
    MemTxResult result;
    unsigned i;

    attrs = rp2350_bus_attrs(p, attrs);
    if (!rp2350_allowed(p->soc->xip_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    result = address_space_read(&p->soc->bus, addr + 0x10000000,
                                attrs, bytes, size);
    *data = 0;
    for (i = 0; i < size; i++) {
        *data |= (uint64_t)bytes[i] << (i * 8);
    }
    return result;
}

static MemTxResult rp2350_xip_write(void *opaque, hwaddr addr, uint64_t data,
                                  unsigned size, MemTxAttrs attrs)
{
    RP2350Port *p = opaque;
    uint8_t bytes[4];

    attrs = rp2350_bus_attrs(p, attrs);
    if (attrs.fetch || !rp2350_allowed(p->soc->xip_access, attrs)) {
        return MEMTX_ACCESS_ERROR;
    }
    for (unsigned i = 0; i < size; i++) {
        bytes[i] = data >> (8 * i);
    }
    return address_space_write(&p->soc->bus, addr + 0x10000000,
                                attrs, bytes, size);
}

static const MemoryRegionOps rp2350_xip_ops = {
    .read_with_attrs = rp2350_xip_read,
    .write_with_attrs = rp2350_xip_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static MemTxResult rp2350_image_read(void *opaque, hwaddr addr, uint64_t *data,
                                    unsigned size, MemTxAttrs attrs)
{
    RP2350Image *image = opaque;

    return rp2350_xip_read(image->port, image->pane * 4 * MiB + addr,
                            data, size, attrs);
}

static MemTxResult rp2350_image_write(void *opaque, hwaddr addr, uint64_t data,
                                     unsigned size, MemTxAttrs attrs)
{
    RP2350Image *image = opaque;

    return rp2350_xip_write(image->port, image->pane * 4 * MiB + addr,
                             data, size, attrs);
}

static const MemoryRegionOps rp2350_image_ops = {
    .read_with_attrs = rp2350_image_read,
    .write_with_attrs = rp2350_image_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void rp2350_image_changed(void *opaque, int n, int level)
{
    if (level) {
        rp2350_memory_policy_changed(opaque);
    }
}

/*
 * Test-only initiator, deliberately NOT a DMA channel engine or guest MMIO.
 * Four real bus reads: SP, SU, NSP, NSU. Nibbles 0..3 hold MemTxResult;
 * bytes 2..5 hold the returned UART peripheral ID bytes (zero on error).
 */
static void rp2350_dma_probe(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);
    uint64_t packed = 0;
    unsigned i;

    for (i = 0; i < 4; i++) {
        MemTxAttrs attrs = { .secure = i < 2, .user = i & 1 };
        MemTxResult res;
        uint32_t value = address_space_ldl_le(&s->dma_bus, 0x40070fe0,
                                              attrs, &res);

        packed |= (uint64_t)(res & 0xf) << (4 * i);
        if (res == MEMTX_OK) {
            packed |= (uint64_t)(value & 0xff) << (16 + 8 * i);
        }
    }
    visit_type_uint64(v, name, &packed, errp);
}

/* Test initiator only: read/write pairs, bank0..9 then ROM, SP/SU/NSP/NSU. */
static void rp2350_dma_memory_probe(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);
    g_autofree char *value = g_malloc0(89);
    unsigned pos = 0;

    for (unsigned bank = 0; bank < 11; bank++) {
        hwaddr addr = bank < 8 ?
                      0x20000000 + (bank / 4) * 0x40000 + (bank % 4) * 4 :
                      bank < 10 ? 0x20080000 + (bank - 8) * 0x1000 : 0x7d00;

        for (unsigned mode = 0; mode < 4; mode++) {
            MemTxAttrs attrs = { .secure = mode < 2, .user = mode & 1,
                                 .requester_id = 2 };
            uint8_t bytes[4];
            MemTxResult read, write;
            uint32_t data = 0x925af000 | bank * 16 | mode;

            read = address_space_read(&s->dma_bus, addr, attrs, bytes, 4);
            stl_le_p(bytes, data);
            write = address_space_write(&s->dma_bus, addr, attrs, bytes, 4);
            value[pos++] = "0123456789abcdef"[read];
            value[pos++] = "0123456789abcdef"[write];
        }
    }
    visit_type_str(v, name, &value, errp);
}

/* Release8 table944 / SDK079c6f3: retain policy even for absent endpoints.
 * Opening their policy does not create a device or turn decode faults into
 * successful accesses. SYSCFG now consumes its retained word below; keep
 * the policy's reset/lock/update path and existing live-device owners.
 */
static const struct {
    hwaddr offset;
    uint8_t reset;
} rp2350_absent_policy[] = {
    { 0x58, 0xb8 }, /* CORESIGHT_TRACE */
    { 0x5c, 0xb8 }, /* CORESIGHT_PERIPH */
    { 0x78, 0xfc }, /* BUSCTRL */
    { 0x7c, 0xfc }, /* ADC */
    { 0x80, 0xfc }, /* HSTX */
    { 0x9c, 0xfc }, /* TIMER1 */
    { 0xa4, 0xfc }, /* UART1 */
    { 0xac, 0xfc }, /* TBMAN */
    { 0xbc, 0xb8 }, /* SYSCFG (implemented endpoint) */
};

static uint8_t *rp2350_absent_policy_word(RP2350MachineState *s, hwaddr addr)
{
    for (unsigned i = 0; i < ARRAY_SIZE(rp2350_absent_policy); i++) {
        if (addr == rp2350_absent_policy[i].offset) {
            return &s->absent_access[i];
        }
    }
    return NULL;
}

static void rp2350_absent_policy_reset(RP2350MachineState *s)
{
    for (unsigned i = 0; i < ARRAY_SIZE(rp2350_absent_policy); i++) {
        s->absent_access[i] = rp2350_absent_policy[i].reset;
    }
}

static MemTxResult rp2350_control_read(void *opaque, hwaddr addr,
                                     uint64_t *data, unsigned size,
                                     MemTxAttrs attrs)
{
    RP2350MachineState *s = opaque;
    uint8_t *absent;

    addr &= 0xfff; /* All APB atomic aliases read the canonical word. */
    switch (addr) {
    case 0:
        *data = s->lock;
        return MEMTX_OK;
    case 4:
        *data = s->force_core_ns;
        return MEMTX_OK;
    case 0xc:
    case 0x10:
        *data = s->gpio_nsmask[(addr - 0xc) / 4];
        return MEMTX_OK;
    case 0x14:
        *data = s->rom_access;
        return MEMTX_OK;
    case 0x18:
        *data = s->xip_access;
        return MEMTX_OK;
    case 0x44:
        *data = s->dma_access;
        return MEMTX_OK;
    case 0x48:
        *data = s->usb_access;
        return MEMTX_OK;
    case 0x4c:
    case 0x50:
    case 0x54:
        *data = s->pio_access[(addr - 0x4c) / 4];
        return MEMTX_OK;
    case 0x60:
        *data = s->sysinfo_access;
        return MEMTX_OK;
    case 0x64:
        *data = s->resets_access;
        return MEMTX_OK;
    case 0x68:
    case 0x6c:
        *data = s->io_access[(addr - 0x68) / 4];
        return MEMTX_OK;
    case 0x70:
    case 0x74:
        *data = s->pads_access[(addr - 0x70) / 4];
        return MEMTX_OK;
    case 0x8c:
        *data = s->pwm_access;
        return MEMTX_OK;
    case 0x90:
    case 0x94:
        *data = s->spi_access[(addr - 0x90) / 4];
        return MEMTX_OK;
    case 0x84:
    case 0x88:
        *data = s->i2c_access[(addr - 0x84) / 4];
        return MEMTX_OK;
    case 0x98:
        *data = s->timer_access;
        return MEMTX_OK;
    case 0xa0:
        *data = s->uart_access;
        return MEMTX_OK;
    case 0xa8:
        *data = s->otp_access;
        return MEMTX_OK;
    case 0xb0:
        *data = s->powman_access;
        return MEMTX_OK;
    case 0xb4:
        *data = s->trng_access;
        return MEMTX_OK;
    case 0xb8:
        *data = s->sha_access;
        return MEMTX_OK;
    case 0xc0:
        *data = s->clocks_access;
        return MEMTX_OK;
    case 0xc4:
        *data = s->xosc_access;
        return MEMTX_OK;
    case 0xc8:
        *data = s->rosc_access;
        return MEMTX_OK;
    case 0xcc:
    case 0xd0:
        *data = s->pll_access[(addr - 0xcc) / 4];
        return MEMTX_OK;
    case 0xd4:
        *data = s->ticks_access;
        return MEMTX_OK;
    case 0xd8:
        *data = s->watchdog_access;
        return MEMTX_OK;
    case 0xdc:
        *data = s->psm_access;
        return MEMTX_OK;
    case 0xe0:
        *data = s->xip_ctrl_access;
        return MEMTX_OK;
    case 0xe4:
        *data = s->qmi_access;
        return MEMTX_OK;
    case 0xe8:
        *data = s->xip_aux_access;
        return MEMTX_OK;
    case 8: /* CFGRESET is self-clearing. */
        *data = 0;
        return MEMTX_OK;
    default:
        if (addr >= 0x1c && addr <= 0x40) {
            *data = s->sram_access[(addr - 0x1c) / 4];
            return MEMTX_OK;
        }
        absent = rp2350_absent_policy_word(s, addr);
        if (absent) {
            *data = *absent;
            return MEMTX_OK;
        }
        return MEMTX_DECODE_ERROR;
    }
}

static MemTxResult rp2350_control_write(void *opaque, hwaddr addr,
                                      uint64_t data, unsigned size,
                                      MemTxAttrs attrs)
{
    RP2350MachineState *s = opaque;
    unsigned alias = addr >> 12;
    bool gpio_mask;
    uint8_t *absent;

    addr &= 0xfff;
    gpio_mask = addr == 0xc || addr == 0x10;
    absent = rp2350_absent_policy_word(s, addr);
    if (attrs.unspecified || attrs.requester_id > 3 ||
        attrs.requester_id == 2 || attrs.user ||
        (!gpio_mask && data >> 16 != 0xacce)) {
        return MEMTX_ACCESS_ERROR;
    }
    if (s->lock & (1u << attrs.requester_id)) {
        return MEMTX_OK;
    }
    if (alias) {
        uint64_t old;
        MemTxResult result = rp2350_control_read(s, addr, &old, size, attrs);

        if (result != MEMTX_OK) {
            return result;
        }
        /* Validate the original password before the atomic transformation.
         * Only the register payload participates, never the password bits. */
        data = gpio_mask ? data : data & 0xffff;
        data = alias == 1 ? old ^ data :
               alias == 2 ? old | data : old & ~data;
    }
    if (gpio_mask) {
        if (attrs.secure) {
            s->gpio_nsmask[(addr - 0xc) / 4] =
                data & (addr == 0xc ? UINT32_MAX : 0xff00ffff);
            rp2350_pio_policy_changed(s);
        }
        return MEMTX_OK;
    }
    if (addr == 0 && attrs.secure) {
        s->lock |= data & 0xb;
        return MEMTX_OK;
    }
    if (addr == 0 && !attrs.secure) {
        return MEMTX_OK;
    }
    if (addr == 4) {
        if (attrs.secure && s->force_core_ns != (data & 2)) {
            s->force_core_ns = data & 2;
            /* Revoke cached Secure pages and chained TBs for core1. */
            rp2350_memory_policy_changed(s);
        }
        return MEMTX_OK;
    }
    if (addr == 8) {
        if (attrs.secure && (data & 1)) {
            /* LOCK and FORCE_CORE_NS are outside CFGRESET. */
            rp2350_absent_policy_reset(s);
            s->uart_access = 0xfc;
            s->powman_access = 0xb8;
            s->watchdog_access = 0xb8;
            s->clocks_access = 0xb8;
            s->resets_access = 0xfc;
            s->sysinfo_access = 0xff;
            s->otp_access = 0xfc;
            s->psm_access = 0xb8;
            s->pads_access[0] = s->pads_access[1] = 0xfc;
            s->io_access[0] = s->io_access[1] = 0xfc;
            s->ticks_access = 0xb8;
            s->timer_access = 0xfc;
            s->usb_access = 0xfc;
            s->qmi_access = 0xb8;
            s->xip_access = 0xff;
            s->xip_ctrl_access = 0xb8;
            s->xip_aux_access = 0xf8;
            s->rom_access = 0xff;
            s->dma_access = 0xfc;
            memset(s->pio_access, 0xfc, sizeof(s->pio_access));
            memset(s->spi_access, 0xfc, sizeof(s->spi_access));
            rp2350_spi_policy_changed(s);
            memset(s->i2c_access, 0xfc, sizeof(s->i2c_access));
            rp2350_i2c_policy_changed(s);
            rp2350_uart_policy_changed(s);
            s->pwm_access = 0xfc;
            rp2350_pwm_policy_changed(s);
            memset(s->sram_access, 0xff, sizeof(s->sram_access));
            s->gpio_nsmask[0] = s->gpio_nsmask[1] = 0;
            s->rosc_access = 0xb8;
            s->xosc_access = s->pll_access[0] = s->pll_access[1] = 0xb8;
            s->trng_access = 0xb8;
            s->sha_access = 0xf8;
            rp2350_memory_policy_changed(s);
            rp2350_pio_policy_changed(s);
            rp2350_resets_policy_changed(s);
        }
        return MEMTX_OK;
    }
    if (absent || addr == 0x14 || (addr >= 0x1c && addr <= 0x40) ||
        addr == 0x18 || addr == 0xe0 || addr == 0xe4 || addr == 0xe8 ||
        addr == 0x44 || addr == 0x48 ||
        addr == 0x4c || addr == 0x50 || addr == 0x54 ||
        addr == 0x60 || addr == 0x64 ||
        addr == 0x68 || addr == 0x6c ||
        addr == 0x70 || addr == 0x74 ||
        addr == 0x84 || addr == 0x88 ||
        addr == 0x8c || addr == 0x90 || addr == 0x94 ||
        addr == 0x98 || addr == 0xa0 || addr == 0xa8 ||
        addr == 0xb0 ||
        addr == 0xb4 || addr == 0xb8 ||
        addr == 0xc0 || addr == 0xc4 || addr == 0xc8 ||
        addr == 0xcc || addr == 0xd0 || addr == 0xd4 ||
        addr == 0xd8 || addr == 0xdc) {
        uint8_t *access = absent ? absent :
                          addr == 0x14 ? &s->rom_access :
                          addr >= 0x1c && addr <= 0x40 ?
                              &s->sram_access[(addr - 0x1c) / 4] :
                          addr == 0x18 ? &s->xip_access :
                          addr == 0xe0 ? &s->xip_ctrl_access :
                          addr == 0xe4 ? &s->qmi_access :
                          addr == 0xe8 ? &s->xip_aux_access :
                          addr == 0x44 ? &s->dma_access :
                          addr == 0x48 ? &s->usb_access :
                          addr >= 0x4c && addr <= 0x54 ?
                              &s->pio_access[(addr - 0x4c) / 4] :
                          addr == 0x60 ? &s->sysinfo_access :
                          addr == 0x64 ? &s->resets_access :
                          addr == 0x68 ? &s->io_access[0] :
                          addr == 0x6c ? &s->io_access[1] :
                          addr == 0x70 ? &s->pads_access[0] :
                          addr == 0x74 ? &s->pads_access[1] :
                          addr == 0x84 ? &s->i2c_access[0] :
                          addr == 0x88 ? &s->i2c_access[1] :
                          addr == 0x8c ? &s->pwm_access :
                          addr == 0x90 ? &s->spi_access[0] :
                          addr == 0x94 ? &s->spi_access[1] :
                          addr == 0x98 ? &s->timer_access :
                          addr == 0xa0 ? &s->uart_access :
                          addr == 0xa8 ? &s->otp_access :
                          addr == 0xb0 ? &s->powman_access :
                          addr == 0xb4 ? &s->trng_access :
                          addr == 0xb8 ? &s->sha_access :
                          addr == 0xc0 ? &s->clocks_access :
                          addr == 0xc4 ? &s->xosc_access :
                          addr == 0xc8 ? &s->rosc_access :
                          addr == 0xcc ? &s->pll_access[0] :
                          addr == 0xd0 ? &s->pll_access[1] :
                          addr == 0xd4 ? &s->ticks_access :
                          addr == 0xdc ? &s->psm_access : &s->watchdog_access;

        uint8_t old_access = *access;

        if (attrs.secure) {
            *access = data;
        } else if (*access & 2) {
            *access = (*access & ~1) | (data & 1);
        }
        if (*access != old_access &&
            (addr == 0x14 || addr == 0x18 ||
             (addr >= 0x1c && addr <= 0x40))) {
            rp2350_memory_policy_changed(s);
        }
        if (*access != old_access) {
            rp2350_resets_policy_changed(s);
        }
        if (*access != old_access && addr >= 0x4c && addr <= 0x54) {
            rp2350_pio_policy_changed(s);
        }
        if (*access != old_access && (addr == 0x90 || addr == 0x94)) {
            rp2350_spi_policy_changed(s);
        }
        if (*access != old_access && (addr == 0x84 || addr == 0x88)) {
            rp2350_i2c_policy_changed(s);
        }
        if (*access != old_access && (addr == 0xa0 || addr == 0xa4)) {
            rp2350_uart_policy_changed(s);
        }
        if (*access != old_access && addr == 0x8c) {
            rp2350_pwm_policy_changed(s);
        }
        return MEMTX_OK;
    }
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps rp2350_control_ops = {
    .read_with_attrs = rp2350_control_read,
    .write_with_attrs = rp2350_control_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rp2350_fifo_update(RP2350MachineState *s)
{
    unsigned bank, core;

    for (bank = 0; bank < 2; bank++) {
        for (core = 0; core < 2; core++) {
            s->external_irq[core][25 + bank * 2] =
                s->fifo_count[bank][core] || s->fifo_errors[bank][core];
            qemu_set_irq(rp2350_core_irq(s, core, 25 + bank * 2),
                          s->external_irq[core][25 + bank * 2]);
        }
    }
}

static MemTxResult rp2350_cpuid_read(void *opaque, hwaddr addr, uint64_t *data,
                                   unsigned size, MemTxAttrs attrs)
{
    RP2350Port *p = opaque;
    bool nonsecure = !attrs.unspecified && !attrs.secure;

    /* §9.8 excludes DMA from all SIO registers, including CPUID and inputs.
     * Debug accesses still use the selected CPU's dedicated SIO port; they
     * are not requester2 DMA or a peripheral ACCESSCTRL grant. */
    if (p->master >= 2 || attrs.fetch || ((addr & 0x20000) && nonsecure)) {
        return MEMTX_ACCESS_ERROR;
    }
    nonsecure |= !!(addr & 0x20000);
    if ((addr & ~0x20000) >= 4 && (addr & ~0x20000) < 0x50) {
        rp2350_spi_wire_observe(p->soc, false);
    }
    if ((addr & ~0x20000) >= 0x10 && (addr & ~0x20000) < 0x50) {
        return rp2350_sio_gpio_read(p->soc->sio_gpio, addr & ~0x20000,
            data, nonsecure ? p->soc->gpio_nsmask[(addr >> 2) & 1] :
                              UINT32_MAX);
    }
    if ((addr & ~0x20000) >= 0x100 && (addr & ~0x20000) < 0x180) {
        uint32_t bit = UINT32_C(1) << ((addr & 0x7f) / 4);

        *data = p->soc->spinlocks[nonsecure] & bit ? 0 : bit;
        p->soc->spinlocks[nonsecure] |= bit;
        return MEMTX_OK;
    }
    switch (addr & ~0x20000) {
    case 0x190:
        if (nonsecure) {
            return MEMTX_ACCESS_ERROR; /* Present only in Secure SIO. */
        }
        *data = p->soc->peri_nonsec[p->master];
        return MEMTX_OK;
    case 0:
        *data = p->master;
        return MEMTX_OK;
    case 0x5c:
        *data = p->soc->spinlocks[nonsecure];
        return MEMTX_OK;
    case 4:
    case 8:
        if (p->soc->digital_inputs == UINT64_MAX) {
            /* The high word has the QSPI pins, whose pulls set no level. */
            bool sample = addr & 8 ? p->soc->qspi_inputs != UINT64_MAX :
                          p->soc->board->parts == RP2350_NO_PARTS;
            unsigned first = addr & 8 ? 32 : 0;
            unsigned end = addr & 8 ? 48 : 32;

            for (unsigned n = first; n < end; n++) {
                sample |= !!(rp2350_pad_snapshot(p->soc->bank0_pads, n).state & 8);
            }
            if (!sample) {
                return MEMTX_DECODE_ERROR;
            }
        }
        *data = p->soc->gpio_in >> (addr & 8 ? 32 : 0);
        *data &= nonsecure ? p->soc->gpio_nsmask[(addr & 8) / 8] :
                            (addr & 8 ? 0xff00ffff : UINT32_MAX);
        return MEMTX_OK;
    case 0x50:
    case 0x58:
        if ((addr & 0xff) == 0x50) {
            *data = (!!p->soc->fifo_count[nonsecure][p->master]) |
                ((p->soc->fifo_count[nonsecure][p->master ^ 1] < 4) << 1) |
                p->soc->fifo_errors[nonsecure][p->master];
        } else {
            uint8_t *count = &p->soc->fifo_count[nonsecure][p->master];
            uint32_t *fifo = p->soc->fifo[nonsecure][p->master];

            /* Empty data is undefined; zero is a fixture convention. */
            *data = *count ? fifo[0] : 0;
            if (*count) {
                memmove(fifo, fifo + 1, --*count * sizeof(*fifo));
            } else {
                p->soc->fifo_errors[nonsecure][p->master] |= 8;
            }
            rp2350_fifo_update(p->soc);
        }
        return MEMTX_OK;
    default:
        return MEMTX_DECODE_ERROR;
    }
}

static MemTxResult rp2350_sio_write(void *opaque, hwaddr addr, uint64_t data,
                                   unsigned size, MemTxAttrs attrs)
{
    RP2350Port *p = opaque;
    bool nonsecure = !attrs.unspecified && !attrs.secure;

    if (p->master >= 2 || attrs.fetch || ((addr & 0x20000) && nonsecure)) {
        return MEMTX_ACCESS_ERROR;
    }
    rp2350_spi_wire_observe(p->soc, true);
    nonsecure |= !!(addr & 0x20000);
    if ((addr & ~0x20000) >= 0x10 && (addr & ~0x20000) < 0x50) {
        return rp2350_sio_gpio_write(p->soc->sio_gpio, addr & ~0x20000,
            data, nonsecure ? p->soc->gpio_nsmask[(addr >> 2) & 1] :
                              UINT32_MAX);
    }
    if ((addr & ~0x20000) >= 0x100 && (addr & ~0x20000) < 0x180) {
        p->soc->spinlocks[nonsecure] &= ~(UINT32_C(1) << ((addr & 0x7f) / 4));
        return MEMTX_OK;
    }
    switch (addr & ~0x20000) {
    case 0x190:
        if (nonsecure) {
            return MEMTX_ACCESS_ERROR;
        }
        p->soc->peri_nonsec[p->master] = data & 0x33;
        return MEMTX_OK;
    case 0x50:
        /* Datasheet3.1.5: any FIFO_ST write clears both sticky errors. */
        p->soc->fifo_errors[nonsecure][p->master] = 0;
        break;
    case 0x54: {
        uint8_t *count = &p->soc->fifo_count[nonsecure][p->master ^ 1];

        if (*count == 4) {
            p->soc->fifo_errors[nonsecure][p->master] |= 4;
        } else {
            p->soc->fifo[nonsecure][p->master ^ 1][(*count)++] = data;
        }
        break;
    }
    default:
        return MEMTX_DECODE_ERROR;
    }
    rp2350_fifo_update(p->soc);
    return MEMTX_OK;
}

static const MemoryRegionOps rp2350_cpuid_ops = {
    .read_with_attrs = rp2350_cpuid_read,
    .write_with_attrs = rp2350_sio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rp2350_rcp_fault(RP2350MachineState *s, unsigned core)
{
    s->rcp_fault[core] = true;
    qemu_set_irq(rp2350_core_nmi(s, core), 1);
}

static int rp2350_rcp_invalid(RP2350MachineState *s, bool secure)
{
    if (!secure) {
        return EXCP_UDEF;
    }
    rp2350_rcp_fault(s, 0);
    rp2350_rcp_fault(s, 1);
    return 0;
}

static bool rp2350_rcp_bool(uint32_t v)
{
    return v == 0xa500a500 || v == 0x00c300c3;
}

static uint8_t rp2350_rcp_random(RP2350MachineState *s, unsigned core)
{
    /* Datasheet3.6.3.6 table119; output from current state, then step. */
    static const uint8_t xor_taps[8][6] = {
        {11, 3, 4, 19, 10, 14}, {4, 16, 11, 18, 9, 6},
        {15, 13, 20, 21, 8, 12}, {23, 12, 7, 16, 14, 5},
        {4, 19, 17, 0, 18, 7}, {7, 5, 2, 18, 11, 1},
        {14, 21, 19, 6, 16, 13}, {7, 17, 6, 16, 13, 8}
    };
    static const uint8_t maj_taps[8][3] = {
        {1, 2, 9}, {14, 21, 16}, {7, 22, 9}, {17, 3, 15},
        {18, 11, 3}, {18, 14, 7}, {4, 14, 6}, {9, 12, 21}
    };
    static const uint8_t width[4] = {8, 7, 5, 4};
    static const uint8_t taps[4] = {0xb4, 0x60, 0x14, 0xc};
    uint32_t state = s->salt[core] >> 40, next = 0;
    unsigned bit, i, shift = 0;
    uint8_t output = 0;

    for (bit = 0; bit < 8; bit++) {
        unsigned parity = 0, majority = 0;

        for (i = 0; i < 6; i++) {
            parity ^= (state >> xor_taps[bit][i]) & 1;
        }
        for (i = 0; i < 3; i++) {
            majority += (state >> maj_taps[bit][i]) & 1;
        }
        output |= (parity ^ (majority >= 2)) << bit;
    }
    for (i = 0; i < 4; i++) {
        uint32_t part = extract32(state, shift, width[i]);
        unsigned feedback = (ctpop32(part & taps[i]) & 1) | (part == 0);

        next |= (((part << 1) | feedback) & ((1u << width[i]) - 1)) << shift;
        shift += width[i];
    }
    s->salt[core] = (s->salt[core] & MAKE_64BIT_MASK(0, 40)) |
                    (uint64_t)next << 40;
    return output;
}

static void rp2350_rcp_abandon(MProfileCP *cp, ARMCPU *cpu)
{
    RP2350MachineState *s = RP2350_MACHINE(cp);
    unsigned core = cpu == s->core[1].cpu;

    if (s->rcp_panic_wait[core]) {
        rp2350_rcp_fault(s, core);
    }
}

static int rp2350_dcp(RP2350MachineState *s, ARMCPU *cpu, uint32_t insn)
{
    CPUARMState *env = &cpu->env;
    unsigned core = cpu == s->core[1].cpu;
    unsigned cp = extract32(insn, 8, 4);
    unsigned bank = cp == 5 ? M_REG_NS : env->v7m.secure;
    unsigned rt = extract32(insn, 12, 4), rt2 = extract32(insn, 16, 4);
    unsigned crm = insn & 15;
    bool read = insn & (1u << 20), peek = insn & (1u << 28);

    if (cp == 5 && !env->v7m.secure) {
        return EXCP_NOCP;
    }
    if ((insn & 0x0fe00000) == 0x0c400000 &&
        !extract32(insn, 4, 4) && (read || !peek) &&
        (read ? crm == 8 || crm == 9 : crm <= 1)) {
        unsigned operand = crm & 1;

        /* SP operands are outside this deliberately limited transfer model. */
        if (rt == 13 || rt2 == 13 || rt == 15 || rt2 == 15 ||
            (read && rt == rt2)) {
            return EXCP_UDEF;
        }
        if (read) {
            uint64_t value = s->dcp_mantissa[core][bank][operand];

            env->regs[rt] = value;
            env->regs[rt2] = value >> 32;
            /* RXMD=PXMD; only RYMD consumes among these direct reads. */
            if (operand && !peek) {
                s->dcp_engaged[core][bank] = false;
            }
        } else {
            s->dcp_mantissa[core][bank][operand] =
                env->regs[rt] | (uint64_t)env->regs[rt2] << 32;
            s->dcp_engaged[core][bank] = true;
        }
        return 0;
    }
    if ((insn & 0x0fff00ff) == 0x0e100030) {
        if (rt == 13) {
            return EXCP_UDEF;
        }
        /* RCMP/PCMP: only engaged=N is qualified. All other returned bits
         * are model-zero, NOT comparison results. ADD0/unpack/arithmetic and
         * raw exponent/status frames remain unsupported and fault below.
         */
        uint32_t value = s->dcp_engaged[core][bank] ? 1u << 31 : 0;

        if (!peek) {
            s->dcp_engaged[core][bank] = false;
        }
        if (rt == 15) {
            xpsr_write(env, value, CPSR_NZCV);
        } else {
            env->regs[rt] = value;
        }
        return 0;
    }
    return EXCP_NOCP;
}

/* Datasheet 3.6.1.1 to 3.6.1.4, Tables 109 to 112. */
static void rp2350_gpioc_write(RP2350MachineState *s, bool secure, bool pair,
                               unsigned op, unsigned crm, uint32_t rt,
                               uint32_t rt2)
{
    static const RP2350SIOWrite ops[] = {
        RP2350_SIO_PUT, RP2350_SIO_XOR, RP2350_SIO_SET, RP2350_SIO_CLR
    };
    RP2350SIOWrite write = ops[op & 3];
    uint64_t data = 0, written = 0;
    uint64_t allowed = secure ? UINT64_MAX :
        s->gpio_nsmask[0] | (uint64_t)s->gpio_nsmask[1] << 32;

    if (op < 4) {
        /* Whole registers: one half, or both together. */
        unsigned shift = crm & 1 ? 32 : 0;

        data = pair ? rt | (uint64_t)rt2 << 32 : (uint64_t)rt << shift;
        written = pair ? UINT64_MAX : (uint64_t)UINT32_MAX << shift;
    } else if (op < 8) {
        /* Pin number in Rt; pairs take its value or a condition in Rt2. */
        bool value = pair ? rt2 & 1 : true;

        if (rt < 64) {
            written = UINT64_C(1) << rt;
        }
        if (write == RP2350_SIO_PUT) {
            write = value ? RP2350_SIO_SET : RP2350_SIO_CLR;
            value = true;
        }
        data = value ? written : 0;
    } else if (rt2 < 2) {
        /* Rt2 selects the register. */
        data = (uint64_t)rt << (32 * rt2);
        written = (uint64_t)UINT32_MAX << (32 * rt2);
    }
    if (!written) {
        /* The datasheet does not say what these do. */
        qemu_log_mask(LOG_GUEST_ERROR, "rp2350: GPIO coprocessor write to %s "
                      "0x%x ignored\n", op < 8 ? "pin" : "register",
                      op < 8 ? rt : rt2);
        return;
    }
    rp2350_spi_wire_observe(s, true);
    rp2350_sio_gpio_update(s->sio_gpio, crm >> 2, write, data,
                           written & allowed);
}

static int rp2350_gpioc(RP2350MachineState *s, ARMCPU *cpu, uint32_t insn)
{
    /* SIO's OUT, OE and IN registers for the low pins, by CRm[3:2]. */
    static const uint8_t registers[] = { 0x10, 0x30, 0x04 };
    CPUARMState *env = &cpu->env;
    unsigned core = cpu == s->core[1].cpu;
    unsigned rt = extract32(insn, 12, 4), rt2 = extract32(insn, 16, 4);
    unsigned crm = insn & 15, group = crm >> 2;
    bool pair = (insn & 0xffe00000) == 0xec400000; /* MCRR, MRRC */
    bool single = (insn & 0xff0f00f0) == 0xee000010; /* MCR, MRC: CRn, opc2 0 */
    bool read = insn & (1u << 20);
    unsigned op = pair ? extract32(insn, 4, 4) : extract32(insn, 21, 3);
    uint64_t lo, hi;
    MemTxAttrs attrs = { .secure = env->v7m.secure };

    /*
     * Datasheet 3.6.1.6: every combination missing from Tables 109 to 113 is
     * reserved. Only the whole-register forms can name the high pins in CRm.
     */
    if ((!pair && !single) || (crm & 2) || group > (read ? 2 : 1) ||
        ((crm & 1) && (pair || op > 3)) ||
        (read ? op != 0 : pair ? op > 11 : op == 4)) {
        return EXCP_NOCP;
    }
    /*
     * Reject DDI0553A.m C2.4.94/95 UNPREDICTABLE operands rather than
     * giving them a meaning; this is not a required silicon fault.
     */
    if (rt == 13 || (pair && (rt2 == 13 || rt == 15 || rt2 == 15)) ||
        (pair && read && rt == rt2) || (single && !read && rt == 15)) {
        return EXCP_UDEF;
    }
    if (!read) {
        rp2350_gpioc_write(s, env->v7m.secure, pair, op, crm, env->regs[rt],
                           env->regs[rt2]);
        return 0;
    }
    /* Reuse SIO's explicit-input requirement and live GPIO_NSMASK filtering.
     * BQL covers both reads: no pin update may interleave the pair. */
    if (rp2350_cpuid_read(&s->port[core], registers[group] + 4 * (crm & 1),
                         &lo, 4, attrs) != MEMTX_OK ||
        (pair && rp2350_cpuid_read(&s->port[core], registers[group] + 4, &hi,
                                   4, attrs) != MEMTX_OK)) {
        return EXCP_NOCP;
    }
    if (pair) {
        env->regs[rt] = lo;
        env->regs[rt2] = hi;
    } else if (rt == 15) {
        xpsr_write(env, lo, CPSR_NZCV);
    } else {
        env->regs[rt] = lo;
    }
    return 0;
}

static int rp2350_coprocessor(MProfileCP *cp, ARMCPU *cpu, uint32_t insn)
{
    RP2350MachineState *s = RP2350_MACHINE(cp);
    CPUARMState *env = &cpu->env;
    unsigned core = cpu == s->core[1].cpu;
    unsigned rt = extract32(insn, 12, 4);
    unsigned rn = extract32(insn, 16, 4);
    unsigned rm = insn & 15;
    unsigned op1 = extract32(insn, 21, 3);
    unsigned op2 = extract32(insn, 5, 3);
    uint32_t v = 0, tag = rn * 16 + rm;
    bool secure = env->v7m.secure;
    bool pair = (insn & 0x0ff00000) == 0x0c400000;
    bool transfer = (insn & 0x0f000010) == 0x0e000010;
    bool read = insn & (1u << 20);
    bool panic = (insn & 0x0fffffff) == 0x0e000720;

    if (extract32(insn, 8, 4) == 0) {
        return rp2350_gpioc(s, cpu, insn);
    }
    if (extract32(insn, 8, 4) == 4 || extract32(insn, 8, 4) == 5) {
        return rp2350_dcp(s, cpu, insn);
    }
    if (s->rcp_fault[core]) {
        return M_PROFILE_CP_STALL;
    }
    /* Reject unsupported SP transfers before salt/PRNG or destination effects.
     * A previously faulted port still stalls above; no new recovery is added. */
    if ((pair && (rt == 13 || rn == 13)) || (transfer && rt == 13)) {
        return EXCP_UDEF;
    }
    if (secure && s->salt_valid[core] && !(insn & (1u << 28)) &&
        !(transfer && read && op1 == 2)) {
        /* Functional state advance only; delay/stall timing is not modeled. */
        rp2350_rcp_random(s, core);
    }
    /* Explicit listing encodings: the datasheet text swaps the parity. */
    if (pair) {
        unsigned op = extract32(insn, 4, 4);
        static const uint8_t crm[] = {8, 0, 0, 8, 0, 8, 8, 0};

        if (rt == 15 || rn == 15) {
            return EXCP_UDEF;
        }
        if (op > 8 || (op == 8 ? rm > 1 : rm != crm[op])) {
            return rp2350_rcp_invalid(s, secure);
        }
        if (!secure) {
            return 0; /* Non-secure writes never alter RCP state. */
        }
        if (op == 8) {
            /* Only the core0 port can initialize the two salts. */
            if (core != 0) {
                goto unsupported;
            }
            if (s->salt_valid[rm]) {
                return rp2350_rcp_invalid(s, true);
            }
            s->salt[rm] = env->regs[rt] | (uint64_t)env->regs[rn] << 32;
            s->salt_valid[rm] = true;
            return 0;
        }
        if (!s->salt_valid[core]) {
            return rp2350_rcp_invalid(s, true);
        }
        uint32_t a = env->regs[rt], b = env->regs[rn];
        bool pass;

        switch (op) {
        case 0:
            pass = rp2350_rcp_bool(a) && rp2350_rcp_bool(b);
            break;
        case 1:
            pass = a == 0xa500a500 && b == 0xa500a500;
            break;
        case 2:
            pass = rp2350_rcp_bool(a) && rp2350_rcp_bool(b) &&
                   (a == 0xa500a500 || b == 0xa500a500);
            break;
        case 3:
            pass = rp2350_rcp_bool(a ^ b);
            break;
        case 4:
            pass = (a ^ b) == 0xa500a500;
            break;
        case 5:
            pass = (a ^ b) == 0x00c300c3;
            break;
        case 6:
            pass = (a ^ b) == 0x96009600;
            break;
        case 7:
            pass = a == b;
            break;
        default:
            g_assert_not_reached();
        }
        return pass ? 0 : rp2350_rcp_invalid(s, true);
    }
    if (transfer) {
        static const uint8_t parity[] = {1, 0, 0, 1, 0, 1, 1};

        if (op1 > (read ? 2 : 6) || op2 != parity[op1] ||
            ((op1 != 0 && (read || (op1 != 4 && op1 != 5))) && tag)) {
            return rp2350_rcp_invalid(s, secure);
        }
        if (rt == 15 && !read) {
            return EXCP_UDEF;
        }
        if (!secure) {
            v = 0;
        } else if (read && op1 == 1) {
            v = s->salt_valid[core] ? 0xa500a500 : 0x00c300c3;
        } else {
            if (!s->salt_valid[core]) {
                return rp2350_rcp_invalid(s, true);
            }
            uint64_t salt = s->salt[core];
            uint32_t canary = ((salt >> 16 ^ tag) & 0xff) << 24 |
                ((salt >> 8 ^ ((salt >> 32) & ~tag)) & 0xff) << 16 |
                ((salt ^ ((salt >> 24) & tag)) & 0xff) << 8;

            if (read) {
                if (op1 == 2) {
                    v = rp2350_rcp_random(s, core);
                } else {
                    v = canary;
                }
            } else {
                uint32_t a = env->regs[rt];
                bool pass = true;

                switch (op1) {
                case 0:
                    pass = a == canary;
                    break;
                case 1:
                    pass = rp2350_rcp_bool(a);
                    break;
                case 2:
                    pass = a == 0xa500a500;
                    break;
                case 3:
                    pass = a == 0x00c300c3;
                    break;
                case 4:
                    s->rcp_count[core] = tag;
                    break;
                case 5:
                    pass = s->rcp_count[core] == tag;
                    s->rcp_count[core]++;
                    break;
                default:
                    goto unsupported;
                }
                return pass ? 0 : rp2350_rcp_invalid(s, true);
            }
        }
        if (read) {
            if (rt == 15) {
                xpsr_write(env, v, CPSR_NZCV);
            } else {
                env->regs[rt] = v;
            }
        }
        return 0;
    }
    if (panic) {
        if (!secure) {
            return 0;
        }
        if (!s->salt_valid[core]) {
            return rp2350_rcp_invalid(s, true);
        }
        rp2350_rcp_fault(s, core ^ 1);
        s->rcp_panic_wait[core] = true;
        return M_PROFILE_CP_STALL;
    }
    return rp2350_rcp_invalid(s, secure);

unsupported:
    error_report("rp2350: unsupported RCP opcode 0x%08x", insn);
    exit(EXIT_FAILURE);
}

/* PSM ACCESSCTRL stage (section7.4.1): every policy word to its reset. */
static void rp2350_accessctrl_reset(RP2350MachineState *s)
{
    s->force_core_ns = 0;
    rp2350_absent_policy_reset(s);
    s->uart_access = 0xfc;
    s->powman_access = 0xb8;
    s->watchdog_access = 0xb8;
    s->clocks_access = 0xb8;
    s->resets_access = 0xfc;
    s->sysinfo_access = 0xff;
    s->otp_access = 0xfc;
    s->psm_access = 0xb8;
    s->pads_access[0] = s->pads_access[1] = 0xfc;
    s->io_access[0] = s->io_access[1] = 0xfc;
    s->ticks_access = 0xb8;
    s->timer_access = 0xfc;
    s->usb_access = 0xfc;
    s->qmi_access = 0xb8;
    s->xip_access = 0xff;
    s->xip_ctrl_access = 0xb8;
    s->xip_aux_access = 0xf8;
    s->rom_access = 0xff;
    s->dma_access = 0xfc;
    memset(s->pio_access, 0xfc, sizeof(s->pio_access));
    memset(s->spi_access, 0xfc, sizeof(s->spi_access));
    rp2350_spi_policy_changed(s);
    memset(s->i2c_access, 0xfc, sizeof(s->i2c_access));
    rp2350_i2c_policy_changed(s);
    rp2350_uart_policy_changed(s);
    s->pwm_access = 0xfc;
    rp2350_pwm_policy_changed(s);
    memset(s->sram_access, 0xff, sizeof(s->sram_access));
    rp2350_memory_policy_changed(s);
    s->gpio_nsmask[0] = s->gpio_nsmask[1] = 0;
    rp2350_pio_policy_changed(s);
    s->rosc_access = 0xb8;
    s->xosc_access = s->pll_access[0] = s->pll_access[1] = 0xb8;
    s->trng_access = 0xb8;
    s->sha_access = 0xf8;
    rp2350_resets_policy_changed(s);
    s->lock = 4;
}

/* PSM SIO stage: shared SIO state, not processor-local SIO views. */
static void rp2350_sio_reset(RP2350MachineState *s)
{
    memset(s->fifo_count, 0, sizeof(s->fifo_count));
    memset(s->fifo_errors, 0, sizeof(s->fifo_errors));
    memset(s->spinlocks, 0, sizeof(s->spinlocks));
    /* SIO reset domain, not processor-only warm/PSM reset (sections7.1/7.4). */
    memset(s->peri_nonsec, 0, sizeof(s->peri_nonsec));
    rp2350_fifo_update(s);
}

static void rp2350_fixture_reset(void *opaque)
{
    RP2350MachineState *s = opaque;

    /* This handler precedes sysbus hold. A host reset may have replaced
     * the queued reboot since the watchdog sampled WDSEL. */
    if (s->watchdog_cause &&
        qemu_system_reset_cause() == SHUTDOWN_CAUSE_GUEST_RESET) {
        rp2350_powman_chip_reset(s->powman, s->watchdog_cause);
        rp2350_watchdog_chip_reset(s->watchdog);
    }
    s->watchdog_cause = 0;

    /*
     * A chip reset clears PSM.FRCE_OFF. Release PROC1 before the CPU reset
     * handlers run; the later PSM reset must not queue a second warm boot.
     */
    s->proc1_held = false;
    CPU(s->core[1].cpu)->start_powered_off = false;
    rp2350_accessctrl_reset(s);
    rp2350_sio_reset(s);
    memset(s->salt_valid, 0, sizeof(s->salt_valid));
    memset(s->salt, 0, sizeof(s->salt));
    memset(s->rcp_count, 0, sizeof(s->rcp_count));
    memset(s->rcp_fault, 0, sizeof(s->rcp_fault));
    memset(s->rcp_panic_wait, 0, sizeof(s->rcp_panic_wait));
    memset(s->dcp_mantissa, 0, sizeof(s->dcp_mantissa));
    memset(s->dcp_engaged, 0, sizeof(s->dcp_engaged));
    for (unsigned i = 0; i < 2; i++) {
        qemu_set_irq(rp2350_core_nmi(s, i), 0);
    }
}

static void rp2350_gpio_input(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;
    uint64_t mask = UINT64_C(1) << n;

    s->gpio_in = (s->gpio_in & ~mask) | (level ? mask : 0);
    if (s->pio && n < 48) {
        for (unsigned i = 0; i < 3; i++) {
            qemu_set_irq(s->pio_gpio_in[i][n], level);
        }
    }
}

/*
 * On A4 silicon both salts follow core 0's reset. Two formal runs on one
 * board read both salts invalid after a core 0 SYSRESETREQ, and both valid
 * after a core 1 SYSRESETREQ and after PSM.FRCE_OFF.PROC1. Core 1's result
 * after the core 0 reset is conditional: see
 * docs/specs/rp2350-measurements.rst.
 *
 * Watchdog processor resets and A2 are unmeasured. They keep the older
 * convention that a core's reset clears that core's own salt.
 */
static void rp2350_core_reset_salts(RP2350MachineState *s, unsigned n,
                                    bool watchdog)
{
    if (watchdog || s->stepping->core_reset_clears_own_salt) {
        s->salt_valid[n] = false;
        s->salt[n] = 0;
    } else if (n == 0) {
        memset(s->salt_valid, 0, sizeof(s->salt_valid));
        memset(s->salt, 0, sizeof(s->salt));
    }
}

static void rp2350_core_reset_work(CPUState *cs, run_on_cpu_data data)
{
    RP2350CoreReset *request = data.host_ptr;
    RP2350MachineState *s = request->soc;
    unsigned n = cs == CPU(s->core[1].cpu);

    /* Exclusive CPU work runs outside the BQL. Acquire only after entering it
     * so main-loop devices cannot race reset, without blocking start_exclusive.
     */
    BQL_LOCK_GUARD();
    /* These system-bus children are not reset by resetting their QOM container.
     * Reset both local banks, never shared SIO, policy or peripherals.
     */
    device_cold_reset(DEVICE(&s->core[n].systick[M_REG_NS]));
    device_cold_reset(DEVICE(&s->core[n].systick[M_REG_S]));
    device_cold_reset(DEVICE(&s->core[n].nvic));
    rp2350_core_reset_salts(s, n, request->watchdog);
    s->rcp_count[n] = 0;
    s->rcp_fault[n] = s->rcp_panic_wait[n] = false;
    memset(s->dcp_mantissa[n], 0, sizeof(s->dcp_mantissa[n]));
    memset(s->dcp_engaged[n], 0, sizeof(s->dcp_engaged[n]));
    qemu_set_irq(rp2350_core_nmi(s, n), 0);
    if (request->debugger) {
        qemu_irq_pulse(s->watchdog_core_reset);
    }
    /* Exclusive work under BQL: no debugger transaction can interleave. */
    s->port[n].loading_vectors = true;
    cpu_reset(cs);
    s->port[n].loading_vectors = false;
    /* Shared sources were not reset: sample their still-asserted levels into
     * the fresh NVIC instead of losing an IRQ until its next transition.
     */
    for (unsigned irq = 0; irq < 52; irq++) {
        qemu_set_irq(rp2350_core_irq(s, n, irq),
                      s->external_irq[n][irq]);
    }
    if (n == 1) {
        qemu_set_irq(s->proc1_ready, !s->proc1_held);
    }
}

static void rp2350_proc1_hold(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;
    CPUState *cs = CPU(s->core[1].cpu);

    if (s->proc1_held == !!level) {
        return;
    }
    /* A power transition ends the single-core condition coalescing needs. */
    rp2350_pio_coalesce_enter(s->pio, PIO_ENTRY_PSM);
    s->proc1_held = !!level;
    /* The board owns the reset power condition. Standard ARM/CPU reset reads
     * this flag to enter OFF+halted or normal reset boot, including when a
     * watchdog/SYSRESETREQ reaches this core while force-off stays asserted.
     * Never reset shared SIO, policy, SRAM or peripherals for PROC1 alone. */
    cs->start_powered_off = s->proc1_held;
    async_safe_run_on_cpu(cs, rp2350_core_reset_work,
                          RUN_ON_CPU_HOST_PTR(&s->core_reset[2]));
}

/* Core 1's state for PIO coalescing: off only once reset has powered it off,
 * the hold is still asserted, and no CPU work (reset, release) is queued. */
static unsigned rp2350_pio_peer_state(void *opaque)
{
    RP2350MachineState *s = opaque;
    ARMCPU *cpu = s->core[1].cpu;
    CPUState *cs = CPU(cpu);

    if (cpu->power_state == PSCI_OFF) {
        return s->proc1_held && cs->halted && cpu_work_list_empty(cs) ?
               PIO_PEER_OFF : PIO_PEER_PENDING;
    }
    return cs->halted ? PIO_PEER_HALTED : PIO_PEER_RUNNABLE;
}

static void rp2350_core_reset_request(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;

    if (level) {
        rp2350_pio_coalesce_enter(s->pio, PIO_ENTRY_PSM);
        /* Leave MMIO/TB or the watchdog callback before touching the CPU.
         * n=0/1 is SYSRESETREQ; n=2/3 is the PSM watchdog output.
         */
        async_safe_run_on_cpu(CPU(s->core[n % 2].cpu), rp2350_core_reset_work,
                              RUN_ON_CPU_HOST_PTR(&s->core_reset[n / 2]));
    }
}

static void rp2350_psm_stage_reset(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;

    if (!level) {
        return;
    }
    /*
     * Table 522: POWMAN only sees CLOCKS or earlier. Defer the whole-chip
     * reset until outside the triggering CPU, DMA or timer callback.
     */
    if (n <= PSM_CLOCKS) {
        Clock *ref = qdev_get_clock_out(s->clocks, "ref");
        uint32_t cause = rp2350_powman_watchdog(s->powman, clock_get(ref) != 0);

        if (cause) {
            qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
            /* -no-reboot can divert this request to shutdown instead. */
            if (qemu_reset_requested_get() == SHUTDOWN_CAUSE_GUEST_RESET) {
                s->watchdog_cause = cause;
            }
            return;
        }
    }

    /*
     * Sections 7.4.1-3: restart at the first selected stage. PSM itself,
     * POWMAN and WATCHDOG are upstream. ROM/bus/SRAM have no controller
     * registers here. Neither path scrubs SRAM: retention is unqualified.
     */
    if (n <= PSM_OTP) {
        device_cold_reset(s->otp);
    }
    if (n <= PSM_ROSC) {
        device_cold_reset(s->rosc);
    }
    if (n <= PSM_XOSC) {
        device_cold_reset(s->xosc);
    }
    if (n <= PSM_RESETS) {
        device_cold_reset(s->resets);
        /* RESETS now holds DMA and every PIO, including endpoints already
         * held before the watchdog fired. The test DREQ fixture is separate. */
        if (!s->dma_request_fixture) {
            rp2350_dma_retire_dreq(s->dma);
            for (unsigned i = 0; i < ARRAY_SIZE(s->pio->pio); i++) {
                rp2350_pio_retire_dreq(&s->pio->pio[i]);
            }
        }
    }
    if (n <= PSM_CLOCKS) {
        device_cold_reset(s->clocks);
        device_cold_reset(s->ticks);
    }
    if (n <= PSM_BOOTRAM) {
        device_cold_reset(s->bootram);
    }
    if (n <= PSM_XIP) {
        device_cold_reset(s->qmi);
        device_cold_reset(s->xip);
    }
    /*
     * Measured on A2 with only SIO selected: PERI_NONSEC 0, spinlocks
     * released, both cores reset. Policy/GPIO/FIFO follow the datasheet.
     */
    if (n <= PSM_SIO) {
        rp2350_sio_reset(s);
        device_cold_reset(s->sio_gpio);
    }
    rp2350_accessctrl_reset(s);
    for (unsigned i = 0; i < 2; i++) {
        rp2350_core_reset_request(s, 2 + i, 1);
    }
}

static void rp2350_dma_irq(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;

    for (unsigned i = 0; i < 2; i++) {
        s->external_irq[i][10 + n] = level;
        qemu_set_irq(rp2350_core_irq(s, i, 10 + n), level);
    }
}

static void rp2350_timer_irq(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;

    for (unsigned i = 0; i < 2; i++) {
        s->external_irq[i][n] = level;
        qemu_set_irq(rp2350_core_irq(s, i, n), level);
    }
}

static void rp2350_pwm_irq(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;

    for (unsigned i = 0; i < 2; i++) {
        s->external_irq[i][8 + n] = level;
        qemu_set_irq(rp2350_core_irq(s, i, 8 + n), level);
    }
}

static void rp2350_trng_irq(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;

    for (unsigned i = 0; i < 2; i++) {
        s->external_irq[i][39] = level;
        qemu_set_irq(rp2350_core_irq(s, i, 39), level);
    }
}

static void rp2350_pio_irq(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;

    for (unsigned i = 0; i < 2; i++) {
        s->external_irq[i][15 + n] = level;
        qemu_set_irq(rp2350_core_irq(s, i, 15 + n), level);
    }
}

static void rp2350_spi_irq(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;

    for (unsigned i = 0; i < 2; i++) {
        s->external_irq[i][31 + n] = level;
        qemu_set_irq(rp2350_core_irq(s, i, 31 + n), level);
    }
}

static void rp2350_i2c_irq(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;

    for (unsigned i = 0; i < 2; i++) {
        s->external_irq[i][36 + n] = level;
        qemu_set_irq(rp2350_core_irq(s, i, 36 + n), level);
    }
}

static void rp2350_uart_irq(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;

    for (unsigned i = 0; i < 2; i++) {
        s->external_irq[i][33] = level;
        qemu_set_irq(rp2350_core_irq(s, i, 33), level);
    }
}

static void rp2350_uart_reset(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;

    if (s->uart_held == !!level) {
        return;
    }
    /*
     * The PL011 model does not know that it is held. rp2350_port_write()
     * drops writes meanwhile, and the reset at release drops received bytes.
     */
    s->uart_held = level;
    device_cold_reset(s->uart);
    /* The PL011 model clears its interrupts without lowering the line. */
    rp2350_uart_irq(s, 0, 0);
}

/*
 * Datasheet 2.1.3: the UART has no atomic registers of its own. A bus
 * interposer turns a write to its XOR, SET or CLR address into a read and a
 * write of the register, so the read has its usual side effects.
 */
static MemTxResult rp2350_uart_atomic_read(void *opaque, hwaddr addr,
                                           uint64_t *data, unsigned size,
                                           MemTxAttrs attrs)
{
    RP2350MachineState *s = opaque;
    MemoryRegion *uart = sysbus_mmio_get_region(SYS_BUS_DEVICE(s->uart), 0);

    return memory_region_dispatch_read(uart, addr & 0xfff, data,
                                       MO_32 | MO_LE, attrs);
}

static MemTxResult rp2350_uart_atomic_write(void *opaque, hwaddr addr,
                                            uint64_t data, unsigned size,
                                            MemTxAttrs attrs)
{
    RP2350MachineState *s = opaque;
    MemoryRegion *uart = sysbus_mmio_get_region(SYS_BUS_DEVICE(s->uart), 0);
    uint64_t old;
    MemTxResult result = rp2350_uart_atomic_read(s, addr, &old, size, attrs);

    if (result != MEMTX_OK) {
        return result;
    }
    data = addr < 0x1000 ? old ^ data :
           addr < 0x2000 ? old | data : old & ~data;
    return memory_region_dispatch_write(uart, addr & 0xfff, data,
                                        MO_32 | MO_LE, attrs);
}

static const MemoryRegionOps rp2350_uart_atomic_ops = {
    .read_with_attrs = rp2350_uart_atomic_read,
    .write_with_attrs = rp2350_uart_atomic_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rp2350_gpio_irq(void *opaque, int n, int level)
{
    RP2350MachineState *s = opaque;
    unsigned core = n / 2, irq = 21 + n % 2;

    s->external_irq[core][irq] = level;
    qemu_set_irq(rp2350_core_irq(s, core, irq), level);
}

/*
 * Most of the machine's state (policy words, mailboxes, spinlocks, core and
 * PSM sequencing) has no VMState, so a snapshot would silently drop it.
 * Registered first, this entry is the first one QEMU reports when savevm or
 * migrate refuses, ahead of any non-migratable child device, so the reason
 * names the machine. -only-migratable is checked explicitly below, because
 * vmstate_register_any() does not.
 */
static const VMStateDescription rp2350_machine_vmstate = {
    .name = TYPE_RP2350_MACHINE,
    .unmigratable = true,
};

static void rp2350_idle_warp_exit(Notifier *notifier, void *data)
{
#ifdef CONFIG_TCG
    RP2350MachineState *s = container_of(notifier, RP2350MachineState,
                                        idle_warp_exit);

    fprintf(stderr, "IDLE-WARP {\"idle_warp\":\"%s\",\"effective\":%s,"
            "\"warps\":%" PRIu64 ",\"warped_ns\":%" PRIu64
            ",\"main_loop_waits\":%" PRIu64 ",\"virtual_ns\":%" PRId64 "}\n",
            s->idle_warp ? "on" : "off", icount_batch_idle ? "true" : "false",
            qatomic_read(&icount_idle_warps), qatomic_read(&icount_idle_warped_ns),
            qatomic_read(&icount_idle_main_waits),
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
#endif
}

static const char *rp2350_icount_wake(RP2350MachineState *s)
{
    return s->icount_wake ? s->icount_wake :
           s->quick_mode ? "expired" : "all";
}

static void rp2350_fixture_init(MachineState *machine)
{
    RP2350MachineState *s = RP2350_MACHINE(machine);
    MemoryRegion *mem = get_system_memory();
    DeviceState *rosc, *clocks, *resets, *trng, *sha, *sysinfo, *pads;
    DeviceState *syscfg;
    DeviceState *ticks, *timer, *io, *usbram, *qmi, *xip, *dma;
    DeviceState *spi[2];
    DeviceState *xosc, *pll[2], *watchdog, *psm, *watchdog_split, *powman;
    Clock *source = clock_new(OBJECT(s), "fixture-rosc-source");
    Clock *xin = clock_new(OBJECT(s), "pico2-crystal");
    unsigned i;

#ifdef CONFIG_TCG
    /*
     * Both cores, the policy words and the translation-block flushes assume
     * one host thread. MTTCG is also what -accel tcg gives without -icount.
     */
    if (tcg_enabled() && qemu_tcg_mttcg_enabled()) {
        error_report("rp2350 supports only "
                     "single-threaded TCG: use -accel tcg,thread=single "
                     "with -icount (TCG without -icount runs multi-threaded)");
        exit(1);
    }
#endif
    if (!vmstate_check_only_migratable(&rp2350_machine_vmstate)) {
        error_report("rp2350 is not migratable: its state has "
                     "no VMState, so -only-migratable cannot be used");
        exit(1);
    }
    vmstate_register_any(NULL, &rp2350_machine_vmstate, s);
    s->profile_locked = true;
    if (s->fast_mode && !s->quick_mode) {
        error_report("fast-mode requires quick-mode=on");
        exit(1);
    }
    if (s->pio_skip_backoff && !s->quick_mode) {
        error_report("pio-skip-backoff requires quick-mode=on");
        exit(1);
    }
    if (!s->quick_mode && !g_strcmp0(s->icount_wake, "expired")) {
        /*
         * Expired-only notification drops the main loop's vCPU kick when
         * only an AioContext or REALTIME timer is due, which changes core
         * interleaving. Accurate accepts only wake modes that keep it.
         */
        error_report("icount-wake=expired changes accurate scheduling; "
                     "use all or main-expired");
        exit(1);
    }
#ifdef CONFIG_TCG
    /* Accurate and other machines retain the normal main-loop scheduling. */
    /* idle-warp=on opts accurate into quick's in-thread idle warp. */
    icount_batch_idle = (s->quick_mode || s->idle_warp) &&
                        icount_enabled() == ICOUNT_PRECISE;
    /* idle-warp=on also marks the vCPU kick EXTERNAL, for record/replay. */
    icount_kick_external = s->idle_warp && icount_batch_idle;
    /*
     * Timer lists a reached icount deadline notifies. main-expired keeps the
     * main loop's notification (the running vCPU's kick) and skips only
     * other lists with nothing due, so scheduling matches "all".
     */
    if (icount_enabled() == ICOUNT_PRECISE) {
        const char *wake = rp2350_icount_wake(s);

        icount_wake = !strcmp(wake, "expired") ? ICOUNT_WAKE_EXPIRED :
                      !strcmp(wake, "main-expired") ? ICOUNT_WAKE_MAIN_EXPIRED :
                      ICOUNT_WAKE_ALL;
    }
#endif
    fprintf(stderr, "RP2350 execution-profile=%s security=enforced "
            "icount-wake=%s\n",
            s->fast_mode ? "fast-functional" :
            s->quick_mode ? "quick-functional" : "accurate",
            rp2350_icount_wake(s));
    if (s->pio_skip_backoff) {
        fprintf(stderr, "RP2350 pio-skip-backoff=on\n");
    }
    if (s->idle_warp_set) {
#ifdef CONFIG_TCG
        bool effective = icount_batch_idle;
#else
        bool effective = false;
#endif
        fprintf(stderr, "RP2350 idle-warp=%s effective=%s\n",
                s->idle_warp ? "on" : "off", effective ? "on" : "off");
        s->idle_warp_exit.notify = rp2350_idle_warp_exit;
        qemu_add_exit_notifier(&s->idle_warp_exit);
    }
    if (s->digital_inputs != UINT64_MAX && s->qspi_inputs != UINT64_MAX) {
        error_report("digital-inputs and qspi-inputs are mutually exclusive");
        exit(EXIT_FAILURE);
    }
    if (strcmp(s->dvp_source, "off") && s->digital_inputs != UINT64_MAX) {
        error_report("camera-dvp-source excludes the digital-inputs bypass");
        exit(EXIT_FAILURE);
    }
    if (strcmp(s->dvp_source, "off") && s->board->parts == RP2350_NO_PARTS) {
        error_report("camera-dvp-source needs a board with a camera");
        exit(EXIT_FAILURE);
    }
    if (!strcmp(s->dvp_source, "off") && *s->dvp_file) {
        error_report("camera-dvp-file requires camera-dvp-source=raw");
        exit(EXIT_FAILURE);
    }
    s->gpio_input = qemu_allocate_irqs(rp2350_gpio_input, s, 64);
    s->sio_gpio = qdev_new(TYPE_RP2350_SIO_GPIO);
    object_property_add_child(OBJECT(s), "sio-gpio", OBJECT(s->sio_gpio));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->sio_gpio), &error_fatal);
    s->rom_access = 0xff;
    memset(s->sram_access, 0xff, sizeof(s->sram_access));
    address_space_init(&s->bus, mem, "rp2350-bus");
    memory_region_init_rom(&s->rom, NULL, "rp2350-rom", 0x8000,
                           &error_fatal);
    memory_region_add_subregion(mem, 0, &s->rom);
    memory_region_init_ram(&s->sram, NULL, "rp2350-sram", 0x82000,
                           &error_fatal);
    memory_region_add_subregion(mem, 0x20000000, &s->sram);
    memory_region_init_io(&s->control, OBJECT(s), &rp2350_control_ops, s,
                          "rp2350-accessctrl", 0x4000);
    memory_region_add_subregion(mem, 0x40060000, &s->control);
    s->bootram = sysbus_create_simple("rp2350-bootram", 0x400e0000, NULL);
    powman = qdev_new("rp2350-powman");
    s->powman = powman;
    object_property_add_child(OBJECT(s), "powman", OBJECT(powman));
    qdev_prop_set_bit(powman, "a2-nsp-scratch-response",
                      s->stepping->powman_nsp_scratch_ignored);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(powman), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(powman), 0, 0x40100000);
    s->otp = sysbus_create_simple("rp2350-otp", 0x40120000, NULL);
    psm = qdev_new("rp2350-psm");
    object_property_add_child(OBJECT(s), "psm", OBJECT(psm));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(psm), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(psm), 0, 0x40018000);
    for (i = 0; i < 2; i++) {
        qdev_connect_gpio_out_named(psm, "processor-reset", i,
            qemu_allocate_irq(rp2350_core_reset_request, s, 2 + i));
    }
    s->proc1_ready = qdev_get_gpio_in_named(psm, "proc1-ready", 0);
    qdev_connect_gpio_out_named(psm, "proc1-hold", 0,
                                qemu_allocate_irq(rp2350_proc1_hold, s, 0));
    for (i = 0; i < PSM_PROC0; i++) {
        qdev_connect_gpio_out_named(psm, "stage-reset", i,
            qemu_allocate_irq(rp2350_psm_stage_reset, s, i));
    }
    qmi = qdev_new("rp2350-qmi");
    resets = qdev_new("rp2350-resets");
    s->resets = resets;
    usbram = sysbus_create_simple("rp2350-usbram", 0x50100000, NULL);
    sysbus_mmio_map(SYS_BUS_DEVICE(usbram), 1, 0x50110000);
    qdev_connect_gpio_out_named(resets, "reset", 8,
                                qdev_get_gpio_in_named(usbram, "reset", 0));
    sysinfo = qdev_new("rp2350-sysinfo");
    object_property_add_child(OBJECT(s), "sysinfo", OBJECT(sysinfo));
    qdev_prop_set_bit(sysinfo, "a2-target-identity", s->stepping->a2_identity);
    qdev_prop_set_bit(sysinfo, "package-qfn80",
                      rp2350_package(s) == RP2350_QFN80);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sysinfo), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(sysinfo), 0, 0x40000000);
    qdev_connect_gpio_out_named(resets, "reset", 2,
                                qdev_get_gpio_in_named(sysinfo, "reset", 0));
    for (i = 0; i < 2; i++) {
        g_autofree char *padname = g_strdup_printf("pads%u", i);

        pads = qdev_new("rp2350-pads");
        if (!i) {
            s->bank0_pads = pads;
        }
        object_property_add_child(OBJECT(s), padname, OBJECT(pads));
        qdev_prop_set_bit(pads, "qspi", i);
        /* On the other boards, a part this model lacks may drive the pin. */
        qdev_prop_set_bit(pads, "resolve-undriven",
                          !i && s->board->parts == RP2350_NO_PARTS);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(pads), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(pads), 0, 0x40038000 + i * 0x8000);
        qdev_connect_gpio_out_named(resets, "reset", 3 + i,
                                    qdev_get_gpio_in_named(pads, "reset", 0));
        g_autofree char *ioname = g_strdup_printf("io%u", i);

        io = qdev_new("rp2350-io");
        if (!i) {
            s->bank0 = io;
        }
        object_property_add_child(OBJECT(s), ioname, OBJECT(io));
        qdev_prop_set_bit(io, "qspi", i);
        if (!i) {
            rp2350_pad_bind_io(pads, io);
            for (unsigned pin = 0; pin < 48; pin++) {
                qdev_connect_gpio_out_named(pads, "edge-demand-to-io", pin,
                    qdev_get_gpio_in_named(io, "edge-demand", pin));
            }
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(io), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(io), 0, 0x40028000 + i * 0x8000);
        qdev_connect_gpio_out_named(resets, "reset", 6 + i,
                                    qdev_get_gpio_in_named(io, "reset", 0));
        for (unsigned n = 0; n < (i ? 6 : 48); n++) {
            static const uint8_t qspi_pad[] = { 0, 5, 1, 2, 3, 4 };
            unsigned bit = i ? 58 + n : n;

            qdev_connect_gpio_out_named(io, "in-to-peri", n,
                                        s->gpio_input[bit]);
            qdev_connect_gpio_out_named(io, "oe-to-pad", n,
                qdev_get_gpio_in_named(pads, "oe-from-io", i ? qspi_pad[n] : n));
            if (!i) {
                qdev_connect_gpio_out_named(s->sio_gpio, "out", n,
                    qdev_get_gpio_in_named(io, "from-sio", n));
                qdev_connect_gpio_out_named(s->sio_gpio, "oe", n,
                    qdev_get_gpio_in_named(io, "from-sio", 48 + n));
                qdev_connect_gpio_out_named(io, "digital-state", n,
                    qdev_get_gpio_in_named(pads, "from-io-state", n));
                if (s->digital_inputs == UINT64_MAX) {
                    qdev_connect_gpio_out_named(pads, "input-to-io", n,
                        qdev_get_gpio_in_named(io, "pad-input", n));
                }
            }
            if (i) {
                qdev_connect_gpio_out_named(qmi, "out-to-io", n,
                    qdev_get_gpio_in_named(io, "from-peri", n));
                qdev_connect_gpio_out_named(qmi, "oe-to-io", n,
                    qdev_get_gpio_in_named(io, "from-peri", 48 + n));
            }
            if (s->digital_inputs != UINT64_MAX) {
                /* Retain the legacy post-pad digital-inputs fixture. */
                qemu_set_irq(qdev_get_gpio_in_named(io, "pad-input", n),
                              (s->digital_inputs >> bit) & 1);
                qemu_set_irq(qdev_get_gpio_in_named(pads, "input-fixture",
                                                  i ? qspi_pad[n] : n),
                              (s->digital_inputs >> bit) & 1);
            } else if (i && s->qspi_inputs != UINT64_MAX) {
                /* QSPI-only post-pad fixture; keep Bank0 inward wiring live. */
                qemu_set_irq(qdev_get_gpio_in_named(io, "pad-input", n),
                              (s->qspi_inputs >> n) & 1);
            }
        }
    }
    rosc = qdev_new("rp2350-rosc");
    s->rosc = rosc;
    object_property_add_child(OBJECT(s), "rosc", OBJECT(rosc));
    qdev_connect_clock_in(rosc, "source", source);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(rosc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(rosc), 0, 0x400e8000);
    clock_set_hz(xin, 12000000);
    xosc = qdev_new("rp2350-xosc");
    s->xosc = xosc;
    qdev_prop_set_bit(xosc, "quick-mode", s->quick_mode);
    object_property_add_child(OBJECT(s), "xosc", OBJECT(xosc));
    qdev_connect_clock_in(xosc, "xin", xin);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(xosc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(xosc), 0, 0x40048000);
    for (i = 0; i < 2; i++) {
        pll[i] = qdev_new("rp2350-pll");
        qdev_prop_set_bit(pll[i], "quick-mode", s->quick_mode);
        object_property_add_child(OBJECT(s), i ? "pll-usb" : "pll-sys",
                                  OBJECT(pll[i]));
        qdev_connect_clock_in(pll[i], "ref", qdev_get_clock_out(xosc, "out"));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(pll[i]), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(pll[i]), 0, 0x40050000 + i * 0x8000);
        qdev_connect_gpio_out_named(resets, "reset", 10 + i,
                                    qdev_get_gpio_in_named(pll[i], "reset", 0));
    }
    clocks = qdev_new("rp2350-clocks");
    s->clocks = clocks;
    object_property_add_child(OBJECT(s), "clocks", OBJECT(clocks));
    qdev_prop_set_bit(clocks, "a2-reset", s->stepping->clk_sys_ref_reset);
    qdev_connect_clock_in(clocks, "rosc", qdev_get_clock_out(rosc, "out"));
    qdev_connect_clock_in(clocks, "xosc", qdev_get_clock_out(xosc, "out"));
    qdev_connect_clock_in(clocks, "pll-sys", qdev_get_clock_out(pll[0], "out"));
    qdev_connect_clock_in(clocks, "pll-usb", qdev_get_clock_out(pll[1], "out"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(clocks), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(clocks), 0, 0x40010000);
    const char *reset_clocks[] = { "sys", "peri", "usb", "adc", "hstx" };
    for (i = 0; i < ARRAY_SIZE(reset_clocks); i++) {
        qdev_connect_clock_in(resets, reset_clocks[i],
                               qdev_get_clock_out(clocks, reset_clocks[i]));
    }
    for (i = 0; i < 3; i++) {
        g_autofree char *input = g_strdup_printf("pio%u", i);
        g_autofree char *output = g_strdup_printf("sys-pio%u", i);

        qdev_connect_clock_in(resets, input, qdev_get_clock_out(clocks, output));
    }
    qdev_connect_clock_in(resets, "pwm", qdev_get_clock_out(clocks, "sys-pwm"));
    qdev_connect_clock_in(resets, "syscfg",
                          qdev_get_clock_out(clocks, "sys-syscfg"));
    for (i = 0; i < 2; i++) {
        g_autofree char *name = g_strdup_printf("i2c%u", i);
        g_autofree char *clock = g_strdup_printf("sys-i2c%u", i);

        qdev_connect_clock_in(resets, name, qdev_get_clock_out(clocks, clock));
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(resets), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(resets), 0, 0x40020000);
    syscfg = qdev_new("rp2350-syscfg");
    object_property_add_child(OBJECT(s), "syscfg", OBJECT(syscfg));
    qdev_connect_clock_in(syscfg, "clk",
                          qdev_get_clock_out(clocks, "sys-syscfg"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(syscfg), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(syscfg), 0, 0x40008000);
    qdev_connect_gpio_out_named(resets, "reset", 20,
                                qdev_get_gpio_in_named(syscfg, "reset", 0));
    for (i = 0; i < 2; i++) {
        g_autofree char *name = g_strdup_printf("i2c%u", i);
        g_autofree char *clock = g_strdup_printf("sys-i2c%u", i);
        g_autofree char *from = g_strdup_printf("from-i2c%u", i);
        g_autofree char *to = g_strdup_printf("to-i2c%u", i);

        s->i2c[i] = qdev_new("rp2350-i2c");
        qdev_prop_set_bit(s->i2c[i], "quick-mode", s->quick_mode);
        object_property_add_child(OBJECT(s), name, OBJECT(s->i2c[i]));
        qdev_prop_set_bit(s->i2c[i], "wire-mode", true);
        qdev_connect_clock_in(s->i2c[i], "clk_sys",
                              qdev_get_clock_out(clocks, clock));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(s->i2c[i]), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(s->i2c[i]), 0, 0x40090000 + i * 0x8000);
        qdev_connect_gpio_out_named(resets, "reset", i ? 19 : 17,
                            qdev_get_gpio_in_named(s->i2c[i], "reset-in", 0));
        /* Connections do not replay the reset controller's current level. */
        qemu_set_irq(qdev_get_gpio_in_named(s->i2c[i], "reset-in", 0), 1);
        for (unsigned line = 0; line < 2; line++) {
            qdev_connect_gpio_out_named(s->i2c[i], "drive-low", line,
                qdev_get_gpio_in_named(s->bank0, from, line));
            qdev_connect_gpio_out_named(s->bank0, to, line,
                qdev_get_gpio_in_named(s->i2c[i], "line-in", line));
        }
    }
    DeviceState *camera = NULL;

    if (s->board->parts != RP2350_NO_PARTS) {
        DeviceState *peers = qdev_new("rp2350-i2c-peers");

        object_property_add_child(OBJECT(s), "i2c-peers", OBJECT(peers));
        qdev_prop_set_bit(peers, "board35",
                          s->board->parts == RP2350_TOUCH_LCD_3_5_PARTS);
        object_property_set_link(OBJECT(peers), "pads", OBJECT(s->bank0_pads),
                                 &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(peers), &error_fatal);
        /* The 3.5-inch board shares one bus between touch and camera SCCB. */
        camera = peers;
    }
    if (s->board->parts == RP2350_TOUCH_LCD_2_PARTS) {
        camera = qdev_new("rp2350-i2c-peers");
        object_property_add_child(OBJECT(s), "camera-peers", OBJECT(camera));
        qdev_prop_set_bit(camera, "camera", true);
        object_property_set_link(OBJECT(camera), "pads", OBJECT(s->bank0_pads),
                                 &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(camera), &error_fatal);
    }
    if (strcmp(s->dvp_source, "off")) {
        DeviceState *dvp = qdev_new("rp2350-dvp");
        Object *sensor = object_resolve_path_component(OBJECT(camera), "sensor");

        object_property_add_child(OBJECT(s), "camera-dvp", OBJECT(dvp));
        object_property_set_link(OBJECT(dvp), "sensor", sensor, &error_fatal);
        object_property_set_link(OBJECT(dvp), "pads", OBJECT(s->bank0_pads),
                                 &error_fatal);
        qdev_prop_set_string(dvp, "source", s->dvp_source);
        if (*s->dvp_file) {
            qdev_prop_set_string(dvp, "file", s->dvp_file);
        }
        qdev_prop_set_uint32(dvp, "pclk-hz", s->dvp_pclk_hz);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dvp), &error_fatal);
    }
    memset(s->i2c_access, 0xfc, sizeof(s->i2c_access));
    rp2350_i2c_policy_changed(s);
    for (i = 0; i < 2; i++) {
        static const char *inputs[] = { "rx", "sck", "fss" };
        g_autofree char *name = g_strdup_printf("spi%u", i);

        spi[i] = qdev_new(TYPE_RP2350_SPI);
        qdev_prop_set_bit(spi[i], "quick-mode", s->quick_mode);
        s->spi[i] = spi[i];
        object_property_add_child(OBJECT(s), name, OBJECT(spi[i]));
        qdev_connect_clock_in(spi[i], "clk_peri", qdev_get_clock_out(clocks, "peri"));
        qdev_connect_clock_in(spi[i], "clk_sys", qdev_get_clock_out(clocks, "sys"));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(spi[i]), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(spi[i]), 0, 0x40080000 + i * 0x8000);
        rp2350_io_bind_spi(s->bank0, i, spi[i]);
        qdev_connect_gpio_out_named(resets, "reset", 15 + i,
                                    qdev_get_gpio_in_named(spi[i], "reset", 0));
        for (unsigned n = 0; n < 6; n++) {
            qdev_connect_gpio_out_named(spi[i], "serial", n,
                qdev_get_gpio_in_named(s->bank0, "from-spi", 6 * i + n));
        }
        for (unsigned n = 0; n < ARRAY_SIZE(inputs); n++) {
            qdev_connect_gpio_out_named(s->bank0, "to-spi", 3 * i + n,
                qdev_get_gpio_in_named(spi[i], inputs[n], 0));
        }
    }
    memset(s->spi_access, 0xfc, sizeof(s->spi_access));
    rp2350_spi_policy_changed(s);
    DeviceState *pwm = qdev_new("rp2350-pwm");

    object_property_add_child(OBJECT(s), "pwm", OBJECT(pwm));
    rp2350_io_bind_pwm(s->bank0, pwm);
    qdev_connect_clock_in(pwm, "sys", qdev_get_clock_out(clocks, "sys-pwm"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(pwm), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(pwm), 0, 0x400a8000);
    qdev_connect_gpio_out_named(resets, "reset", 18,
                                qdev_get_gpio_in_named(pwm, "reset", 0));
    if (camera) {
        /* Running-configuration operand only; no camera waveform subscription. */
        qdev_connect_gpio_out_named(pwm, "config-valid", 11,
            qdev_get_gpio_in_named(camera, "xclk-config-valid", 0));
        qemu_set_irq(qdev_get_gpio_in_named(camera, "xclk-config-valid", 0),
                     rp2350_pwm_config_valid(pwm, 11));
    }
    for (i = 0; i < 24; i++) {
        qdev_connect_gpio_out_named(s->bank0, "pwm-edge-demand", i,
            qdev_get_gpio_in_named(pwm, "edge-demand", i));
        qdev_connect_gpio_out_named(pwm, "out", i,
            qdev_get_gpio_in_named(s->bank0, "from-pwm", i));
        qdev_connect_gpio_out_named(pwm, "oe", i,
            qdev_get_gpio_in_named(s->bank0, "from-pwm", 24 + i));
    }
    for (i = 0; i < 12; i++) {
        qdev_connect_gpio_out_named(s->bank0, "to-pwm", i,
            qdev_get_gpio_in_named(pwm, "b-input", i));
    }
    for (i = 0; i < 2; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(pwm), i,
                            qemu_allocate_irq(rp2350_pwm_irq, s, i));
    }
    s->pwm_access = 0xfc;
    rp2350_pwm_policy_changed(s);
    /* QMI is embedded in XIP (§12.14.1), with SYS timing (§12.14.3.4).
     * Table620 endpoint synthesis, not a gate-level fan-out assertion. */
    qdev_connect_clock_in(qmi, "clk", qdev_get_clock_out(clocks, "sys-xip"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(qmi), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(qmi), 0, 0x400d0000);
    xip = qdev_new("rp2350-xip");
    object_property_add_child(OBJECT(s), "xip", OBJECT(xip));
    object_property_set_link(OBJECT(xip), "downstream",
                            OBJECT(sysbus_mmio_get_region(SYS_BUS_DEVICE(qmi), 1)),
                            &error_fatal);
    qdev_connect_clock_in(xip, "clk", qdev_get_clock_out(clocks, "sys-xip"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(xip), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(xip), 0, 0x10000000);
    sysbus_mmio_map(SYS_BUS_DEVICE(xip), 1, 0x400c8000);
    sysbus_mmio_map(SYS_BUS_DEVICE(xip), 2, 0x50500000);
    s->qmi = qmi;
    s->xip = xip;
    /* Table457: the same QMI TX/RX queues, admitted by AUX rather than the
     * APB configuration endpoint. Keep all QMI actions at their owner. */
    memory_region_init_alias(&s->xip_aux_qmi, OBJECT(s), "rp2350-aux-qmi",
                             sysbus_mmio_get_region(SYS_BUS_DEVICE(qmi), 0), 4, 8);
    memory_region_add_subregion(mem, 0x50500004, &s->xip_aux_qmi);
    ticks = qdev_new("rp2350-ticks");
    s->ticks = ticks;
    object_property_add_child(OBJECT(s), "ticks", OBJECT(ticks));
    qdev_connect_clock_in(ticks, "ref", qdev_get_clock_out(clocks, "ref-ticks"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(ticks), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(ticks), 0, 0x40108000);
    watchdog = qdev_new("rp2350-watchdog");
    s->watchdog = watchdog;
    object_property_add_child(OBJECT(s), "watchdog", OBJECT(watchdog));
    qdev_connect_clock_in(watchdog, "tick", qdev_get_clock_out(ticks, "tick4"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(watchdog), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(watchdog), 0, 0x400d8000);
    s->watchdog_core_reset = qdev_get_gpio_in_named(watchdog, "core-reset", 0);
    watchdog_split = qdev_new(TYPE_SPLIT_IRQ);
    object_property_add_child(OBJECT(s), "watchdog-reset-split", OBJECT(watchdog_split));
    qdev_prop_set_uint16(watchdog_split, "num-lines", 2);
    qdev_realize_and_unref(watchdog_split, NULL, &error_fatal);
    qdev_connect_gpio_out(watchdog_split, 0,
                          qdev_get_gpio_in_named(resets, "watchdog", 0));
    qdev_connect_gpio_out(watchdog_split, 1,
                          qdev_get_gpio_in_named(psm, "watchdog", 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(watchdog), 0,
                       qdev_get_gpio_in(watchdog_split, 0));
    timer = qdev_new("rp2350-timer");
    object_property_add_child(OBJECT(s), "timer0", OBJECT(timer));
    qdev_connect_clock_in(timer, "tick", qdev_get_clock_out(ticks, "tick2"));
    qdev_connect_clock_in(timer, "sys", qdev_get_clock_out(clocks, "sys-timer0"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(timer), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(timer), 0, 0x400b0000);
    qdev_connect_gpio_out_named(resets, "reset", 5,
                                qdev_get_gpio_in_named(timer, "reset", 0));
    /* Nominal fixture source: /32 preserves initial 12 MHz, not silicon Hz. */
    clock_update_hz(source, 384000000);
    trng = qdev_new("rp2350-trng");
    object_property_add_child(OBJECT(s), "trng", OBJECT(trng));
    qdev_connect_clock_in(trng, "clk", qdev_get_clock_out(clocks, "sys-trng"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(trng), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(trng), 0, 0x400f0000);
    sysbus_connect_irq(SYS_BUS_DEVICE(trng), 0,
                       qemu_allocate_irq(rp2350_trng_irq, s, 0));
    sha = qdev_new("rp2350-sha256");
    qdev_connect_clock_in(sha, "clk", qdev_get_clock_out(clocks, "sys-sha"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sha), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(sha), 0, 0x400f8000);
    qdev_connect_gpio_out_named(resets, "reset", 0,
                                qdev_get_gpio_in_named(trng, "reset", 0));
    qdev_connect_gpio_out_named(resets, "reset", 1,
                                qdev_get_gpio_in_named(sha, "reset", 0));
    s->uart = qdev_new("pl011");
    object_property_add_child(OBJECT(s), "uart0", OBJECT(s->uart));
    qdev_prop_set_chr(s->uart, "chardev", serial_hd(0));
    qdev_connect_clock_in(s->uart, "clk", qdev_get_clock_out(clocks, "peri"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->uart), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(s->uart), 0, 0x40070000);
    memory_region_init_io(&s->uart_atomic, OBJECT(s), &rp2350_uart_atomic_ops,
                          s, "rp2350-uart0-atomic", 0x3000);
    memory_region_add_subregion(mem, 0x40071000, &s->uart_atomic);

    /* Restore global fixture policy before either CPU's reset-vector reads. */
    qemu_register_reset(rp2350_fixture_reset, s);
    for (i = 0; i < 3; i++) {
        g_autofree char *name = g_strdup_printf("core%u", i);
        g_autofree char *portname = g_strdup_printf("core%u-port", i);
        ARMv7MState *c;

        s->port[i].soc = s;
        s->port[i].master = i;
        memory_region_init(&s->port[i].view, OBJECT(s), name,
                           UINT64_C(1) << 32);
        memory_region_init_alias(&s->port[i].shared, OBJECT(s), "shared-bus",
                                 mem, 0, UINT64_C(1) << 32);
        memory_region_add_subregion(&s->port[i].view, 0, &s->port[i].shared);
        memory_region_init_io(&s->port[i].memory, OBJECT(s), &rp2350_memory_ops,
                              &s->port[i], "rp2350-memory-checked", 0x30000000);
        address_space_init(&s->port[i].checked_memory, &s->port[i].memory,
                           "rp2350-checked-memory");
        memory_region_init_iommu(&s->port[i].memory_iommu,
                                 sizeof(s->port[i].memory_iommu),
                                 TYPE_RP2350_MEMORY_IOMMU, OBJECT(s),
                                 "rp2350-memory-cache", 0x30000000);
        memory_region_add_subregion_overlap(&s->port[i].view, 0,
                            MEMORY_REGION(&s->port[i].memory_iommu), 1);
        memory_region_init_io(&s->port[i].mr, OBJECT(s), &rp2350_port_ops,
                              &s->port[i], portname, 0x20000000);
        memory_region_add_subregion_overlap(&s->port[i].view, 0x40000000,
                                            &s->port[i].mr, 1);
        memory_region_init_io(&s->port[i].xip, OBJECT(s), &rp2350_xip_ops,
                              &s->port[i], "rp2350-xip-checked", 0x10000000);
        if (s->xip_checked || i == 2) {
            memory_region_add_subregion_overlap(&s->port[i].view, 0x10000000,
                                                &s->port[i].xip, 2);
        }
        if (!s->xip_checked && i < 2) {
            RP2350Port *p = &s->port[i];

            memory_region_init(&p->image_view, OBJECT(s), "xip-images", 32 * MiB);
            address_space_init(&p->image_bus, &p->image_view, "xip-images");
            for (unsigned pane = 0; pane < 8; pane++) {
                RP2350Image *image = &p->image[pane];
                g_autofree char *image_name =
                    g_strdup_printf("xip-image-%u-%u", i, pane);

                image->port = p;
                image->pane = pane;
                memory_region_init_rom_device(&image->mr, OBJECT(qmi),
                    &rp2350_image_ops, image, image_name, 4 * MiB, &error_fatal);
                memory_region_add_subregion(&p->image_view, pane * 4 * MiB,
                                             &image->mr);
            }
        }
        memory_region_init_io(&s->port[i].cpuid, OBJECT(s), &rp2350_cpuid_ops,
                              &s->port[i], "rp2350-sio-subset", 0x21000);
        memory_region_add_subregion_overlap(&s->port[i].view, 0xd0000000,
                                            &s->port[i].cpuid, 1);
        if (i == 2) {
            address_space_init(&s->dma_bus, &s->port[i].view, "dma-test-port");
            continue;
        }
        c = &s->core[i];
        object_initialize_child(OBJECT(s), name, c, TYPE_ARMV7M);
        qdev_prop_set_string(DEVICE(c), "cpu-type",
                             ARM_CPU_TYPE_NAME("cortex-m33"));
        qdev_prop_set_uint32(DEVICE(c), "num-irq", 52);
        qdev_prop_set_uint32(DEVICE(c), "num-prio-bits", 4);
        qdev_prop_set_uint32(DEVICE(c), "mpu-ns-regions", 8);
        qdev_prop_set_uint32(DEVICE(c), "mpu-s-regions", 8);
        /* Table210 SCR readback; no deep-sleep or WFI/WFE behavior change. */
        qdev_prop_set_bit(DEVICE(&c->nvic), "scr-deep-sleep-rw", true);
        /* Section8.5 hardwires CALIB; independent of programmable TICKS. */
        qdev_prop_set_uint32(DEVICE(c), "systick-calibration", 100000);
        /* A supplied ELF opts into RAM probes; otherwise enter the real ROM. */
        qdev_prop_set_uint32(DEVICE(c), "init-svtor",
                             machine->kernel_filename ? 0x20000000 : 0);
        object_property_set_link(OBJECT(c), "memory", OBJECT(&s->port[i].view),
                                 &error_fatal);
        object_property_set_link(OBJECT(c), "idau", OBJECT(s), &error_fatal);
        object_property_set_link(OBJECT(c), "m-coprocessor", OBJECT(s),
                                 &error_fatal);
        qdev_connect_clock_in(DEVICE(c), "cpuclk",
                               qdev_get_clock_out(clocks, "sys"));
        g_autofree char *tickname = g_strdup_printf("tick%u", i);

        qdev_connect_clock_in(DEVICE(c), "refclk",
                               qdev_get_clock_out(ticks, tickname));
        sysbus_realize(SYS_BUS_DEVICE(c), &error_fatal);
        for (unsigned irq = 0; irq < ARRAY_SIZE(s->core_irq[i]); irq++) {
            s->core_irq[i][irq] = qdev_get_gpio_in(DEVICE(c), irq);
        }
        s->core_nmi[i] = qdev_get_gpio_in_named(DEVICE(c), "NMI", 0);
        /*
         * PPB.CPUID resets to 0x411fd210 (datasheet 3.7.5, p169): the
         * RP2350's Cortex-M33 is r1p0. Appendix C lists no CPUID change for
         * A3 or A4, so every profile reads it. CPUID reads cpu->midr directly.
         */
        c->cpu->midr = 0x411fd210;
        qdev_connect_gpio_out_named(DEVICE(c), "SYSRESETREQ", 0,
            qemu_allocate_irq(rp2350_core_reset_request, s, i));
        armv7m_load_kernel(c->cpu, NULL, 0x20000000, 0x82000);
    }
    if (!s->xip_checked) {
        s->images_ready = true;
        qdev_connect_gpio_out_named(qmi, "image-changed", 0,
                                     qemu_allocate_irq(rp2350_image_changed, s, 0));
        qdev_connect_gpio_out_named(xip, "image-changed", 0,
                                     qemu_allocate_irq(rp2350_image_changed, s, 0));
    }
    for (i = 0; i < 4; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(timer), i,
                            qemu_allocate_irq(rp2350_timer_irq, s, i));
        qdev_connect_gpio_out_named(s->bank0, "irq", i,
                            qemu_allocate_irq(rp2350_gpio_irq, s, i));
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(s->uart), 0,
                       qemu_allocate_irq(rp2350_uart_irq, s, 0));
    qdev_connect_gpio_out_named(resets, "reset", 21,
                                qemu_allocate_irq(rp2350_uart_reset, s, 0));
    for (i = 0; i < 2; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(spi[i]), 0,
                            qemu_allocate_irq(rp2350_spi_irq, s, i));
    }
    for (i = 0; i < 2; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(s->i2c[i]), 0,
                            qemu_allocate_irq(rp2350_i2c_irq, s, i));
    }
    dma = qdev_new("rp2350-dma");
    qdev_prop_set_bit(dma, "quick-mode", s->quick_mode);
    s->dma = dma;
    object_property_add_child(OBJECT(s), "dma", OBJECT(dma));
    object_property_set_link(OBJECT(dma), "downstream", OBJECT(&s->port[2].view),
                             &error_fatal);
    qdev_connect_clock_in(dma, "clk", qdev_get_clock_out(clocks, "sys-dma"));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dma), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dma), 0, 0x50000000);
    qdev_connect_gpio_out_named(resets, "reset", 9,
                                qdev_get_gpio_in_named(dma, "reset", 0));
    for (i = 0; i < 4; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dma), i,
                            qemu_allocate_irq(rp2350_dma_irq, s, i));
    }
    if (s->dma_request_fixture) {
        for (i = 0; i < 2; i++) {
            DeviceState *fixture = qdev_new("rp2350-dreq-fixture");

            object_property_add_child(OBJECT(s), i ? "dreq-tx" : "dreq-rx",
                                      OBJECT(fixture));
            object_property_set_link(OBJECT(fixture), "dma", OBJECT(dma),
                                      &error_fatal);
            qdev_prop_set_bit(fixture, "tx", i);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(fixture), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(fixture), 0, 0x5f000000 + i * 0x1000);
        }
    }
    DeviceState *fabric = qdev_new(TYPE_RP2350_PIO_FABRIC);
    static const RP2350PIODREQSink sink_ops = {
        .offer = rp2350_dma_request_offer,
        .access = rp2350_dma_request_access,
        .invalidated = rp2350_dma_request_invalidated,
    };

    object_property_add_child(OBJECT(s), "pio", OBJECT(fabric));
    /* Quick profile only: batched PIO edges, see pio_fabric_tick. */
    qdev_prop_set_uint32(fabric, "burst-cycles", s->quick_mode ? 256 : 1);
    /* Fast profile only: see pio_serial_fast_forward. */
    qdev_prop_set_bit(fabric, "serial-fast-forward", s->fast_mode);
    qdev_prop_set_bit(fabric, "skip-backoff", s->pio_skip_backoff);
    qdev_prop_set_uint8(fabric, "coalesce", s->pio_coalesce);
    qdev_prop_set_uint32(fabric, "coalesce-cap", s->pio_coalesce_cap);
    qdev_prop_set_uint32(fabric, "coalesce-mutant", s->pio_coalesce_mutant);
    rp2350_pio_set_peer_state(RP2350_PIO_FABRIC(fabric),
                              rp2350_pio_peer_state, s);
    qdev_connect_clock_in(fabric, "clk_sys", qdev_get_clock_out(clocks, "sys"));
    for (i = 0; i < 3; i++) {
        g_autofree char *input = g_strdup_printf("clk_pio%u", i);
        g_autofree char *output = g_strdup_printf("sys-pio%u", i);

        qdev_connect_clock_in(fabric, input, qdev_get_clock_out(clocks, output));
    }
    qdev_realize_and_unref(fabric, NULL, &error_fatal);
    for (i = 0; i < 3; i++) {
        for (unsigned n = 0; n < 48; n++) {
            s->pio_gpio_in[i][n] = qdev_get_gpio_in_named(
                DEVICE(&RP2350_PIO_FABRIC(fabric)->pio[i]), "gpio-in", n);
        }
    }
    s->pio = RP2350_PIO_FABRIC(fabric);
    for (i = 0; i < 3; i++) {
        RP2350PIO *pio = &s->pio->pio[i];
        uint32_t base = 0x50200000 + 0x100000 * i;

        sysbus_mmio_map(SYS_BUS_DEVICE(pio), 0, base);
        qdev_connect_gpio_out_named(resets, "reset", 12 + i,
                                    qdev_get_gpio_in_named(DEVICE(pio),
                                                           "reset", 0));
        for (unsigned n = 0; n < 48; n++) {
            qdev_connect_gpio_out_named(DEVICE(pio), "pins", n,
                qdev_get_gpio_in_named(s->bank0, "from-pio", 96 * i + n));
            qdev_connect_gpio_out_named(DEVICE(pio), "oe", n,
                qdev_get_gpio_in_named(s->bank0, "from-pio", 96 * i + 48 + n));
            qemu_set_irq(qdev_get_gpio_in_named(DEVICE(pio), "gpio-in", n),
                          (s->gpio_in >> n) & 1);
        }
        for (unsigned n = 0; n < 2; n++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(pio), n,
                qemu_allocate_irq(rp2350_pio_irq, s, 2 * i + n));
        }
        if (!s->dma_request_fixture) {
            for (unsigned n = 0; n < 8; n++) {
                bool tx = n < 4;
                unsigned sm = n % 4;
                RP2350PIODREQ *request = rp2350_pio_request_attach(pio, sm, tx,
                                                                 dma, &sink_ops);

                if (!rp2350_dma_register_request(dma, 8 * i + n,
                        base + (tx ? 0x10 : 0x20) + 4 * sm, tx,
                        &rp2350_pio_request_ops, request)) {
                    error_report("Could not register PIO%u DREQ%u", i, n);
                    exit(EXIT_FAILURE);
                }
            }
        }
    }
    memset(s->pio_access, 0xfc, sizeof(s->pio_access));
    rp2350_pio_policy_changed(s);
    if (machine->kernel_filename) {
        /* Host-only RAM fixture installation, not a guest transaction. */
        ssize_t size = load_elf_as(machine->kernel_filename, NULL, NULL, NULL,
                                   NULL, NULL, NULL, NULL,
                                   ELFDATA2LSB, EM_ARM, 1, 0, &s->bus);

        if (size < 0) {
            size = load_image_targphys_as(machine->kernel_filename, 0x20000000,
                                          0x82000, &s->bus, NULL);
        }
        if (size < 0) {
            error_report("Could not load RAM fixture '%s'",
                          machine->kernel_filename);
            exit(1);
        }
    }
    if (machine->firmware &&
        load_image_targphys_as(machine->firmware, 0, 0x8000,
                               &s->bus, NULL) != 0x8000) {
        error_report("ROM firmware must be a 32768-byte image");
        exit(1);
    }
}

static void rp2350_get_digital_inputs(Object *obj, Visitor *v, const char *name,
                                      void *opaque, Error **errp)
{
    uint64_t value = RP2350_MACHINE(obj)->digital_inputs;

    visit_type_uint64(v, name, &value, errp);
}

static void rp2350_set_digital_inputs(Object *obj, Visitor *v, const char *name,
                                      void *opaque, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);
    uint64_t value;

    if (s->gpio_input) {
        error_setg(errp, "digital-inputs is a startup-only fixture");
        return;
    }
    if (!visit_type_uint64(v, name, &value, errp)) {
        return;
    }
    if (value & ~UINT64_C(0xfc00ffffffffffff)) {
        error_setg(errp, "digital-inputs permits GPIO0..47 and QSPI only");
        return;
    }
    s->digital_inputs = value;
}

static void rp2350_get_qspi_inputs(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    uint64_t value = RP2350_MACHINE(obj)->qspi_inputs;

    visit_type_uint64(v, name, &value, errp);
}

static void rp2350_set_qspi_inputs(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);
    uint64_t value;

    if (s->gpio_input) {
        error_setg(errp, "qspi-inputs is a startup-only fixture");
        return;
    }
    if (!visit_type_uint64(v, name, &value, errp)) {
        return;
    }
    if (value > 0x3f) {
        error_setg(errp, "qspi-inputs permits only six QSPI bits");
        return;
    }
    s->qspi_inputs = value;
}

static char *rp2350_get_silicon_profile(Object *obj, Error **errp)
{
    return g_strdup(RP2350_MACHINE(obj)->stepping->name);
}

static char *rp2350_get_board(Object *obj, Error **errp)
{
    return g_strdup(RP2350_MACHINE(obj)->board->name);
}

/* The board a named machine, rp2350-<board>, is fixed to; NULL otherwise. */
static const RP2350Board *rp2350_named_board(Object *obj)
{
    for (unsigned i = 0; i < ARRAY_SIZE(rp2350_boards); i++) {
        g_autofree char *type = g_strdup_printf(MACHINE_TYPE_NAME("rp2350-%s"),
                                                rp2350_boards[i].name);

        if (!strcmp(object_get_typename(obj), type)) {
            return &rp2350_boards[i];
        }
    }
    return NULL;
}

static void rp2350_set_board(Object *obj, const char *value, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);
    const RP2350Board *named = rp2350_named_board(obj);
    const RP2350Board *board = NULL;

    if (s->gpio_input) {
        error_setg(errp, "board is startup-only");
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(rp2350_boards); i++) {
        if (!strcmp(value, rp2350_boards[i].name)) {
            board = &rp2350_boards[i];
        }
    }
    if (!board) {
        error_setg(errp, "board must be pico2, touch-lcd-2 or touch-lcd-3-5");
        return;
    }
    if (named && board != named) {
        error_setg(errp, "machine %s is fixed to board %s",
                   object_get_typename(obj), named->name);
        return;
    }
    s->board = board;
}

static char *rp2350_get_package(Object *obj, Error **errp)
{
    return g_strdup(rp2350_package_names[rp2350_package(RP2350_MACHINE(obj))]);
}

static void rp2350_set_package(Object *obj, const char *value, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);

    if (s->gpio_input) {
        error_setg(errp, "package is startup-only");
        return;
    }
    if (!strcmp(value, rp2350_package_names[RP2350_QFN60])) {
        s->package = RP2350_QFN60;
    } else if (!strcmp(value, rp2350_package_names[RP2350_QFN80])) {
        s->package = RP2350_QFN80;
    } else {
        error_setg(errp, "package must be qfn60 or qfn80");
    }
}

static bool rp2350_get_quick_mode(Object *obj, Error **errp)
{
    return RP2350_MACHINE(obj)->quick_mode;
}

static void rp2350_set_quick_mode(Object *obj, bool value, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);

    if (s->profile_locked) {
        error_setg(errp, "quick-mode is startup-only");
        return;
    }
    s->quick_mode = value;
}

static bool rp2350_get_fast_mode(Object *obj, Error **errp)
{
    return RP2350_MACHINE(obj)->fast_mode;
}

static void rp2350_set_fast_mode(Object *obj, bool value, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);

    if (s->profile_locked) {
        error_setg(errp, "fast-mode is startup-only");
        return;
    }
    s->fast_mode = value;
}

static bool rp2350_get_idle_warp(Object *obj, Error **errp)
{
    return RP2350_MACHINE(obj)->idle_warp;
}

static void rp2350_set_idle_warp(Object *obj, bool value, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);

    if (s->profile_locked) {
        error_setg(errp, "idle-warp is startup-only");
        return;
    }
    s->idle_warp = value;
    s->idle_warp_set = true;
}

static char *rp2350_get_icount_wake(Object *obj, Error **errp)
{
    return g_strdup(rp2350_icount_wake(RP2350_MACHINE(obj)));
}

static void rp2350_set_icount_wake(Object *obj, const char *value,
                                   Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);
    static const char *const values[] = { "all", "expired", "main-expired" };

    if (s->profile_locked) {
        error_setg(errp, "icount-wake is startup-only");
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(values); i++) {
        if (!strcmp(value, values[i])) {
            s->icount_wake = values[i];
            return;
        }
    }
    error_setg(errp, "icount-wake must be all, expired or main-expired");
}

static char *rp2350_get_pio_coalesce(Object *obj, Error **errp)
{
    return g_strdup(rp2350_pio_coalesce_names[
                    RP2350_MACHINE(obj)->pio_coalesce]);
}

static void rp2350_set_pio_coalesce(Object *obj, const char *value,
                                    Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);

    if (s->profile_locked) {
        error_setg(errp, "pio-coalesce is startup-only");
        return;
    }
    for (unsigned i = 0; i < PIO_COALESCE_MODES; i++) {
        if (!strcmp(value, rp2350_pio_coalesce_names[i])) {
            s->pio_coalesce = i;
            return;
        }
    }
    error_setg(errp, "pio-coalesce must be off, shadow, skip, lookahead or "
               "lookahead-check");
}

static bool rp2350_get_pio_skip_backoff(Object *obj, Error **errp)
{
    return RP2350_MACHINE(obj)->pio_skip_backoff;
}

static void rp2350_set_pio_skip_backoff(Object *obj, bool value, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);

    if (s->profile_locked) {
        error_setg(errp, "pio-skip-backoff is startup-only");
        return;
    }
    s->pio_skip_backoff = value;
}

static uint32_t *rp2350_pio_coalesce_field(Object *obj, void *opaque)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);

    return opaque ? &s->pio_coalesce_mutant : &s->pio_coalesce_cap;
}

static void rp2350_get_pio_coalesce_uint(Object *obj, Visitor *v,
                                         const char *name, void *opaque,
                                         Error **errp)
{
    visit_type_uint32(v, name, rp2350_pio_coalesce_field(obj, opaque), errp);
}

static void rp2350_set_pio_coalesce_uint(Object *obj, Visitor *v,
                                         const char *name, void *opaque,
                                         Error **errp)
{
    uint32_t value;

    if (RP2350_MACHINE(obj)->profile_locked) {
        error_setg(errp, "%s is startup-only", name);
    } else if (visit_type_uint32(v, name, &value, errp)) {
        *rp2350_pio_coalesce_field(obj, opaque) = value;
    }
}

static char *rp2350_get_execution_profile(Object *obj, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);

    return g_strdup(s->fast_mode ? "fast-functional" :
                    s->quick_mode ? "quick-functional" : "accurate");
}

static void rp2350_set_silicon_profile(Object *obj, const char *value,
                                      Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);

    if (s->gpio_input) {
        error_setg(errp, "silicon-profile is startup-only");
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(rp2350_steppings); i++) {
        if (!strcmp(value, rp2350_steppings[i].name)) {
            s->stepping = &rp2350_steppings[i];
            return;
        }
    }
    error_setg(errp, "silicon-profile must be a2 or a4-control");
}

static void rp2350_get_dvp(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);

    if (!strcmp(name, "camera-dvp-pclk-hz")) {
        visit_type_uint32(v, name, &s->dvp_pclk_hz, errp);
    } else {
        char *value = !strcmp(name, "camera-dvp-source") ? s->dvp_source :
                                                          s->dvp_file;
        visit_type_str(v, name, &value, errp);
    }
}

static void rp2350_set_dvp(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);
    g_autofree char *value = NULL;

    if (s->gpio_input) {
        error_setg(errp, "%s is startup-only", name);
        return;
    }
    if (!strcmp(name, "camera-dvp-pclk-hz")) {
        uint32_t hz;

        if (visit_type_uint32(v, name, &hz, errp)) {
            if (!hz || hz > 15000000) {
                error_setg(errp, "synthetic DVP PCLK must be 1..15000000Hz");
            } else {
                s->dvp_pclk_hz = hz;
            }
        }
    } else if (visit_type_str(v, name, &value, errp)) {
        bool source = !strcmp(name, "camera-dvp-source");
        char **field = source ? &s->dvp_source : &s->dvp_file;

        if (source && strcmp(value, "off") && strcmp(value, "pattern") &&
            strcmp(value, "raw")) {
            error_setg(errp, "camera-dvp-source must be off, pattern or raw");
            return;
        }
        g_free(*field);
        *field = g_steal_pointer(&value);
    }
}

static void rp2350_fixture_instance_finalize(Object *obj)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);

    g_free(s->dvp_source);
    g_free(s->dvp_file);
}

#include "exec/replay-core.h"
#include "system/runstate.h"

/*
 * Scenario clock fence. A regular virtual timer disappears on expiry, so
 * sleep=off can warp to another deadline before the main loop handles STOP.
 * Stop both cores in the timer callback, and keep a zero budget on a
 * private (never dispatched) timer list until the main loop stops the VM.
 */
typedef struct RP2350Pause {
    QEMUTimer timer;
    QEMUTimer fence;
    VMChangeStateEntry *handler;
} RP2350Pause;

static void rp2350_pause_fence_notify(void *opaque, QEMUClockType type)
{
    /* No timer consumer to wake; the stop request wakes the main loop. */
}

static void rp2350_pause(void *opaque)
{
    RP2350Pause *p = opaque;
    CPUState *cpu;

    timer_mod_ns(&p->fence, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    CPU_FOREACH(cpu) {
        cpu_pause(cpu);
    }
    qemu_system_vmstop_request_prepare();
    qemu_system_vmstop_request(RUN_STATE_PAUSED);
}

static void rp2350_pause_state(void *opaque, bool running, RunState state)
{
    RP2350Pause *p = opaque;

    if (!running) {
        timer_del(&p->timer);
        timer_del(&p->fence);
    }
}

static void rp2350_pause_set(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    RP2350Pause *p = opaque;
    int64_t ns;

    if (!visit_type_int64(v, name, &ns, errp)) {
        return;
    }
    /* Replay converts already-due timers into CPU work, not fences. */
    if (icount_enabled() != ICOUNT_PRECISE || replay_mode != REPLAY_MODE_NONE ||
        (!runstate_check(RUN_STATE_PRELAUNCH) &&
         !runstate_check(RUN_STATE_PAUSED)) ||
        ns <= qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)) {
        error_setg(errp, "%s requires a paused VM, fixed icount without "
                   "record/replay, and a future time", name);
        return;
    }
    if (!p->handler) {
        QEMUTimerListGroup group = { 0 };

        timer_init_ns(&p->timer, QEMU_CLOCK_VIRTUAL, rp2350_pause, p);
        group.tl[QEMU_CLOCK_VIRTUAL] =
            timerlist_new(QEMU_CLOCK_VIRTUAL, rp2350_pause_fence_notify, p);
        timer_init_full(&p->fence, &group, QEMU_CLOCK_VIRTUAL, SCALE_NS, 0,
                        NULL, NULL);
        p->handler = qemu_add_vm_change_state_handler(rp2350_pause_state, p);
    }
    timer_mod_ns(&p->timer, ns);
}

static void rp2350_pause_free(Object *obj, const char *name, void *opaque)
{
    RP2350Pause *p = opaque;

    if (p->handler) {
        qemu_del_vm_change_state_handler(p->handler);
        timer_del(&p->timer);
        timer_del(&p->fence);
        timerlist_free(p->fence.timer_list);
    }
    g_free(p);
}

static void rp2350_fixture_instance_init(Object *obj)
{
    RP2350MachineState *s = RP2350_MACHINE(obj);
    const RP2350Board *named = rp2350_named_board(obj);

    s->board = named ? named : &rp2350_boards[0];
    s->stepping = &rp2350_steppings[0];

    object_property_add(obj, "pause-at-ns", "int64", NULL, rp2350_pause_set,
                        rp2350_pause_free, g_new0(RP2350Pause, 1));
    object_property_set_description(obj, "pause-at-ns",
        "With sleep=off, pause at the requested guest time or less than "
        "one fixed icount quantum later (0-7 ns late at shift=3). With "
        "sleep=on (default), host wake-up latency can delay the stop "
        "beyond this bound. Read virtual-clock-ns after STOP for the "
        "actual time.");
    s->digital_inputs = UINT64_MAX;
    s->qspi_inputs = UINT64_MAX;
    s->dvp_source = g_strdup("off");
    s->dvp_file = g_strdup("");
    s->dvp_pclk_hz = 15000000;
    s->pio_coalesce_cap = 256;
    s->core_reset[0] = (RP2350CoreReset) { .soc = s, .debugger = true };
    s->core_reset[1] = (RP2350CoreReset) { .soc = s, .watchdog = true };
    s->core_reset[2] = (RP2350CoreReset) { .soc = s };
}

static bool rp2350_get_request_fixture(Object *obj, Error **errp)
{
    return RP2350_MACHINE(obj)->dma_request_fixture;
}

static void rp2350_set_request_fixture(Object *obj, bool value, Error **errp)
{
    RP2350_MACHINE(obj)->dma_request_fixture = value;
}

static bool rp2350_get_xip_checked(Object *obj, Error **errp)
{
    return RP2350_MACHINE(obj)->xip_checked;
}

static void rp2350_set_xip_checked(Object *obj, bool value, Error **errp)
{
    RP2350_MACHINE(obj)->xip_checked = value;
}

static void rp2350_get_virtual_clock(Object *obj, Visitor *v, const char *name,
                                     void *opaque, Error **errp)
{
    uint64_t ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    visit_type_uint64(v, name, &ns, errp);
}

static void rp2350_fixture_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    IDAUInterfaceClass *ic = IDAU_INTERFACE_CLASS(
        object_class_dynamic_cast(oc, TYPE_IDAU_INTERFACE));
    MProfileCPClass *cp = M_PROFILE_CP_CLASS(
        object_class_dynamic_cast(oc, TYPE_M_PROFILE_CP));

    mc->desc = "Raspberry Pi RP2350 (experimental; board= selects the board)";
    mc->init = rp2350_fixture_init;
    mc->min_cpus = mc->max_cpus = mc->default_cpus = 2;
    ic->check = rp2350_idau;
    ic->check_with_access = rp2350_idau_access;
    cp->mask = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 7);
    cp->execute = rp2350_coprocessor;
    cp->abandon = rp2350_rcp_abandon;
    object_class_property_add_bool(oc, "quick-mode", rp2350_get_quick_mode,
                                   rp2350_set_quick_mode);
    object_class_property_set_description(oc, "quick-mode",
        "Opt-in functional timing shortcuts; security remains enforced; "
        "not suitable for silicon comparison (default off)");
    object_class_property_add_bool(oc, "fast-mode", rp2350_get_fast_mode,
                                   rp2350_set_fast_mode);
    object_class_property_set_description(oc, "fast-mode",
        "Opt-in lower-fidelity profile on top of quick-mode: a qualified PIO "
        "serial panel loop is fast-forwarded, so pads, IO and DMA see its "
        "pins and FIFO only at chunk boundaries; security remains enforced "
        "(default off; requires quick-mode)");
    object_class_property_add_bool(oc, "idle-warp", rp2350_get_idle_warp,
                                   rp2350_set_idle_warp);
    object_class_property_set_description(oc, "idle-warp",
        "Opt-in, startup-only: with precise icount and sleep=off, warp idle "
        "time in the vCPU thread as quick does, sending every 64th idle wait "
        "through the main loop (default off; exploratory)");
    object_class_property_add_str(oc, "pio-coalesce", rp2350_get_pio_coalesce,
                                  rp2350_set_pio_coalesce);
    object_class_property_set_description(oc, "pio-coalesce",
        "Opt-in PIO deadline coalescing check. off (default) is the reference "
        "schedule; shadow keeps it and only predicts and verifies which "
        "cycles a coalescing build would defer; skip (exploratory) "
        "defers them and stops QEMU on any misprediction; "
        "lookahead (exploratory) finds the same spans but runs quiet "
        "stretches in one step, so a bug in that step does not stop QEMU; "
        "lookahead-check also replays every skipped cycle and stops QEMU on "
        "a difference (startup-only)");
    object_class_property_add_bool(oc, "pio-skip-backoff",
                                   rp2350_get_pio_skip_backoff,
                                   rp2350_set_pio_skip_backoff);
    object_class_property_set_description(oc, "pio-skip-backoff",
        "Opt-in, startup-only, needs quick-mode=on: try quick's PIO idle "
        "skip less often while pins change on almost every cycle. Changes "
        "host work only (default off)");
    object_class_property_add(oc, "pio-coalesce-cap", "uint32",
                              rp2350_get_pio_coalesce_uint,
                              rp2350_set_pio_coalesce_uint, NULL, NULL);
    object_class_property_set_description(oc, "pio-coalesce-cap",
        "Most cycles in one predicted span (default 256)");
    object_class_property_add(oc, "pio-coalesce-mutant", "uint32",
                              rp2350_get_pio_coalesce_uint,
                              rp2350_set_pio_coalesce_uint, NULL,
                              (void *)1);
    object_class_property_set_description(oc, "pio-coalesce-mutant",
        "Test-only: break one shadow rule to show its check fails (default 0)");
    object_class_property_add_str(oc, "execution-profile",
                                  rp2350_get_execution_profile, NULL);
    object_class_property_add_str(oc, "icount-wake", rp2350_get_icount_wake,
                                  rp2350_set_icount_wake);
    object_class_property_set_description(oc, "icount-wake",
        "Timer lists notified at each icount deadline: all (default for "
        "accurate), expired (default for quick and fast; rejected under "
        "accurate) or main-expired (opt-in: the main loop's list always, "
        "other lists only when a timer is due)");
    object_class_property_add(oc, "virtual-clock-ns", "uint64",
                              rp2350_get_virtual_clock, NULL, NULL, NULL);
    object_class_property_set_description(oc, "virtual-clock-ns",
        "Current QEMU_CLOCK_VIRTUAL time, for host tools that wait in guest "
        "time (read-only)");
    object_class_property_add_bool(oc, "xip-checked",
                                   rp2350_get_xip_checked, rp2350_set_xip_checked);
    object_class_property_set_description(oc, "xip-checked",
        "Opt into beat-by-beat checked XIP instead of CPU ROMD flash images; "
        "see docs/specs/rp2350-xip.rst for fast-path fidelity limits");
    object_class_property_add_bool(oc, "dma-request-fixture",
                                   rp2350_get_request_fixture,
                                   rp2350_set_request_fixture);
    object_class_property_set_description(oc, "dma-request-fixture",
        "Opt-in qtest-only scarce-credit API peer, not PIO or physical DREQ");
    object_class_property_add_str(oc, "silicon-profile",
                                  rp2350_get_silicon_profile,
                                  rp2350_set_silicon_profile);
    object_class_property_set_description(oc, "silicon-profile",
        "Chip stepping: a4-control (default) or a2. a2 changes the chip ID, "
        "the clk_sys reset source, POWMAN scratch writes from Non-secure code, "
        "erratum RP2350-E3 and one RCP reset rule");
    object_class_property_add_str(oc, "board", rp2350_get_board,
                                  rp2350_set_board);
    object_class_property_set_description(oc, "board",
        "touch-lcd-2 (default): QFN-60 package, CST816D/QMI8658C on GPIO12/13 "
        "and OV5640 SCCB on GPIO22/23. touch-lcd-3-5: QFN-80 package and one "
        "GPIO34/35 bus with FT6336U, OV5640, QMI8658C and ES8311. The panel "
        "receiver is a separate -device. pico2: QFN-60 package and no parts");
    object_class_property_add_str(oc, "package", rp2350_get_package,
                                  rp2350_set_package);
    object_class_property_set_description(oc, "package",
        "qfn60 or qfn80; defaults to the board's package. Selects "
        "SYSINFO.PACKAGE_SEL and, with silicon-profile=a2, erratum RP2350-E3");
    object_class_property_add(oc, "dma-probe", "uint64", rp2350_dma_probe,
                              NULL, NULL, NULL);
    object_class_property_add(oc, "dma-memory-probe", "string",
                              rp2350_dma_memory_probe, NULL, NULL, NULL);
    object_class_property_add(oc, "digital-inputs", "uint64",
                              rp2350_get_digital_inputs,
                              rp2350_set_digital_inputs, NULL, NULL);
    object_class_property_set_description(oc, "digital-inputs",
        "Explicit SIO digital input fixture, GPIO0..47 and QSPI bits58..63; "
        "disconnects the board parts. Without it, undriven pins follow their "
        "pulls on board=pico2 and read low or fail on the other boards");
    object_class_property_add(oc, "qspi-inputs", "uint64",
                              rp2350_get_qspi_inputs,
                              rp2350_set_qspi_inputs, NULL, NULL);
    object_class_property_set_description(oc, "qspi-inputs",
        "Explicit QSPI-only post-pad input fixture, bits0..5=SCLK/SS/SD0..3; "
        "keeps bank 0 on the pads; excludes digital-inputs");
    object_class_property_add(oc, "camera-dvp-source", "string",
                              rp2350_get_dvp, rp2350_set_dvp, NULL, NULL);
    object_class_property_add(oc, "camera-dvp-file", "string",
                              rp2350_get_dvp, rp2350_set_dvp, NULL, NULL);
    object_class_property_add(oc, "camera-dvp-pclk-hz", "uint32",
                              rp2350_get_dvp, rp2350_set_dvp, NULL, NULL);
    object_class_property_set_description(oc, "camera-dvp-source",
        "Opt-in synthetic external Y8 pins: off (default), pattern, raw; "
        "not sensor ISP/PLL output; excludes digital-inputs");
    object_class_property_set_description(oc, "camera-dvp-file",
        "One raw row-major Y8 plane, repeated unchanged; only with raw source");
    object_class_property_set_description(oc, "camera-dvp-pclk-hz",
        "Synthetic pixel clock, 1 to 15000000 Hz, default 15000000; "
        "not inferred from the sensor PLL or measured XCLK");
}

static const TypeInfo rp2350_fixture_type = {
    .name = TYPE_RP2350_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(RP2350MachineState),
    .instance_init = rp2350_fixture_instance_init,
    .instance_finalize = rp2350_fixture_instance_finalize,
    .class_init = rp2350_fixture_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_IDAU_INTERFACE },
        { TYPE_M_PROFILE_CP },
        { TYPE_TARGET_ARM_MACHINE },
        { }
    },
};

static void rp2350_memory_iommu_class_init(ObjectClass *oc, const void *data)
{
    IOMMUMemoryRegionClass *imrc = IOMMU_MEMORY_REGION_CLASS(oc);

    imrc->translate = rp2350_memory_translate;
    imrc->attrs_to_index = rp2350_memory_index;
    imrc->num_indexes = rp2350_memory_num_indexes;
}

static const TypeInfo rp2350_memory_iommu_type = {
    .name = TYPE_RP2350_MEMORY_IOMMU,
    .parent = TYPE_IOMMU_MEMORY_REGION,
    .class_init = rp2350_memory_iommu_class_init,
};

/* rp2350-<board>: rp2350 with its board fixed. */
static void rp2350_board_class_init(ObjectClass *oc, const void *data)
{
    const RP2350Board *board = data;

    MACHINE_CLASS(oc)->desc = g_strdup_printf(
        "%s (RP2350, experimental)", board->desc);
}

static const TypeInfo rp2350_board_types[] = {
    {
        .name = MACHINE_TYPE_NAME("rp2350-touch-lcd-2"),
        .parent = TYPE_RP2350_MACHINE,
        .class_init = rp2350_board_class_init,
        .class_data = &rp2350_boards[0],
    }, {
        .name = MACHINE_TYPE_NAME("rp2350-touch-lcd-3-5"),
        .parent = TYPE_RP2350_MACHINE,
        .class_init = rp2350_board_class_init,
        .class_data = &rp2350_boards[1],
    }, {
        .name = MACHINE_TYPE_NAME("rp2350-pico2"),
        .parent = TYPE_RP2350_MACHINE,
        .class_init = rp2350_board_class_init,
        .class_data = &rp2350_boards[2],
    },
};

static void rp2350_fixture_register(void)
{
    type_register_static(&rp2350_memory_iommu_type);
    type_register_static(&rp2350_fixture_type);
    type_register_static_array(rp2350_board_types,
                               ARRAY_SIZE(rp2350_board_types));
}
type_init(rp2350_fixture_register)
