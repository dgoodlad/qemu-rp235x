/*
 * RP2350 OTP synthetic fixture. By default it is read-only, with no keys
 * or flags. A public test fixture file may supply data rows and the latched
 * CRITICAL flags, so the real boot ROM can run its secure-boot checks. With
 * a fixture file, the SBPI port accepts the A4 ROM's otp_access programming
 * sequence and ORs the row into the in-memory fixture. This mirrors that
 * sequence from the published ROM source; it does not model the OTP macro.
 * Contract: datasheet release8 sections13.1,13.4-6 and otp.h/otp_data.h.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"

#define TYPE_RP2350_OTP "rp2350-otp"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350OTP, RP2350_OTP)

struct RP2350OTP {
    SysBusDevice parent;
    MemoryRegion mmio;
    uint8_t locks[64];
    uint32_t usr, intr;
    bool synthetic_fixture;
    char *fixture_rows;     /* data rows, optionally followed by lock rows */
    uint32_t critical;      /* OTP.CRITICAL as latched from CRIT0/CRIT1 */
    uint32_t *rows;
    uint8_t dap[64];        /* SBPI DAP registers the ROM writes */
    uint32_t sbpi_status, sbpi_rdata;
};

static uint8_t fixture_lock(unsigned page)
{
    /* Documented factory lock policy; no physical factory contents claimed. */
    return page == 0 ? 0x15 : page == 63 ? 0x14 :
           page == 1 || page == 2 || page == 62 ? 4 : 0;
}

static RP2350OTP *fixture;

static uint32_t fixture_row(unsigned row)
{
    /* Public synthetic CHIPID fedcba9876543210, valid ECC, not a device ID. */
    static const uint32_t id[4] = {0x063210, 0x307654, 0x09ba98, 0x3ffedc};

    if (row < 4) {
        return id[row];
    }
    if (fixture && fixture->rows) {
        return fixture->rows[row];
    }
    if (row >= 0xf80 && (row & 1)) {
        return fixture_lock((row - 0xf80) / 2) * 0x010101u;
    }
    /* No keys, critical flags, user data or calibration values enrolled. */
    return 0;
}

static bool fixture_ecc(unsigned row, uint16_t *value)
{
    /* Section13.6.2 parity matrix. Only error-free fixture rows supported. */
    static const uint32_t parity[6] = {
        0xad5b, 0x366d, 0xc78e, 0x7f0, 0xf800, 0x1fffff
    };
    uint32_t raw = fixture_row(row), encoded;
    unsigned i;

    if ((raw >> 22) == 3) {
        raw ^= 0xffffff;
    }
    encoded = raw & 0xffff;
    for (i = 0; i < 6; i++) {
        encoded |= (ctpop32(encoded & parity[i]) & 1) << (16 + i);
    }
    if (encoded != (raw & 0x3fffff)) {
        return false;
    }
    *value = raw;
    return true;
}

static MemTxResult otp_read(void *opaque, hwaddr offset, uint64_t *data,
                           unsigned size, MemTxAttrs attrs)
{
    RP2350OTP *s = opaque;
    bool secure = attrs.secure || attrs.unspecified;

    if (!s->synthetic_fixture) {
        goto unsupported;
    }
    if (offset >= 0x10000) {
        bool raw = offset & 0x4000, guarded = offset & 0x8000;
        /*
         * Section13.3.2: even a narrow ECC read checks the enclosing pair.
         * Lane selection happens only after the existing paired operation.
         */
        unsigned within = (offset & 0x3fff) & ~3u;
        unsigned row = within / (raw ? 4 : 2), page = row / 64;
        uint16_t lo, hi;

        if ((!raw && within >= 0x2000) || attrs.fetch) {
            goto unsupported;
        }
        if (!(s->usr & 1)) {
            s->intr |= 4;
            return MEMTX_ACCESS_ERROR;
        }
        /* Lock words are world-readable, independent of soft page locks. */
        if (page < 62 &&
            ((s->locks[page] >> (secure ? 0 : 2)) & 2)) {
            s->intr |= secure ? 8 : 16;
            if (guarded) {
                return MEMTX_ACCESS_ERROR;
            }
            *data = size == 2 ? UINT16_MAX : UINT32_MAX;
            return MEMTX_OK;
        }
        if (raw) {
            *data = fixture_row(row);
        } else if (fixture_ecc(row, &lo) && fixture_ecc(row + 1, &hi)) {
            *data = lo | (uint32_t)hi << 16;
        } else {
            /* ECC error/correction behavior is not modeled. Never fake data. */
            goto unsupported;
        }
        if (size == 2) {
            *data = (*data >> ((offset & 2) * 8)) & UINT16_MAX;
        }
        return MEMTX_OK;
    }
    offset &= 0xfff;
    if (offset < 0x100) {
        *data = s->locks[offset / 4];
        return MEMTX_OK;
    }
    if (!secure) {
        return MEMTX_ACCESS_ERROR;
    }
    switch (offset) {
    case 0x128:
        *data = s->usr;
        return MEMTX_OK;
    case 0x148: /* CRITICAL: zero, or as supplied with fixture-rows. */
        *data = s->critical;
        return MEMTX_OK;
    case 0x14c: /* KEY_VALID */
    case 0x158: /* ARCHSEL */
    case 0x15c: /* ARCHSEL_STATUS: Arm only */
    case 0x160: /* BOOTDIS: no power-cycle transitions supported */
    case 0x168: /* INTE: IRQ output deliberately unsupported */
        *data = 0;
        return MEMTX_OK;
    case 0x164:
        *data = s->intr;
        return MEMTX_OK;
    case 0x114: /* SBPI_RDATA_0 */
        if (s->rows) {
            *data = s->sbpi_rdata;
            return MEMTX_OK;
        }
        break;
    case 0x124: /* SBPI_STATUS */
        if (s->rows) {
            *data = s->sbpi_status;
            return MEMTX_OK;
        }
        break;
    }
unsupported:
    qemu_log_mask(LOG_UNIMP, "rp2350-otp: unsupported read at 0x%"
                  HWADDR_PRIx "\n", offset);
    return MEMTX_DECODE_ERROR;
}

/*
 * One SBPI instruction as the A4 ROM issues them in varm_otp.c: DAP
 * register writes (target 0x02, 0xc0|reg) set the row address CQ0/CQ1 and
 * data DR0/DR1/ECC; PMC command 0x01 (START, target 0x3a) programs that row;
 * PMC reads return 0 (not busy). OTP bits only ever change from 0 to 1.
 * The lock shim treats SBPI as Secure (section13.3.1): a page whose Secure
 * lock is not read/write refuses programming and raises SBPI_WR_FAIL.
 * Only LOCK1 permissions are modeled, not access keys or decommissioning.
 */
static bool otp_sbpi(RP2350OTP *s, uint32_t instr)
{
    unsigned target = extract32(instr, 16, 8), cmd = extract32(instr, 8, 8);
    bool write = instr & BIT(29), payload = instr & BIT(28);

    if (extract32(instr, 24, 4)) {
        return false; /* The ROM sends one-byte payloads only. */
    }
    s->sbpi_rdata = 0;
    if (target == 0x02 && write && payload && (cmd & 0xc0) == 0xc0) {
        s->dap[cmd & 0x3f] = instr & 0xff;
    } else if (target == 0x3a && write && !payload && cmd == 0x01) {
        unsigned row = s->dap[0x3c] | s->dap[0x3d] << 8;
        uint32_t value = s->dap[0x00] | s->dap[0x01] << 8 | s->dap[0x20] << 16;

        /* Section 13.5.4: a lock word protects itself. */
        unsigned page = row < 0xf80 ? row / 64 : (row - 0xf80) / 2;

        if (page >= 64) {
            return false;
        }
        if (s->locks[page] & 3) {
            s->intr |= 2; /* SBPI_WR_FAIL */
        } else if (row >= 0xf80 && (!(row & 1) || (value & 0xc0c0c0))) {
            return false;
        } else {
            s->rows[row] |= value;
        }
    } else if (!(target == 0x3a && (write || (cmd & 0xc0) == 0x80))) {
        qemu_log_mask(LOG_UNIMP, "rp2350-otp: SBPI 0x%08x\n", instr);
        return false;
    }
    s->sbpi_status |= BIT(4); /* INSTR_DONE */
    return true;
}

static MemTxResult otp_write(void *opaque, hwaddr offset, uint64_t data,
                            unsigned size, MemTxAttrs attrs)
{
    RP2350OTP *s = opaque;
    bool secure = attrs.secure || attrs.unspecified;
    unsigned alias = (offset >> 12) & 3;

    if (!s->synthetic_fixture || offset >= 0x10000) {
        goto unsupported;
    }
    /* Higher control-region address mirrors are not qualified. */
    if (offset >= 0x4000) {
        goto unsupported;
    }
    offset &= 0xfff;
    if (alias && offset == 0x128 && secure && s->rows) {
        /* USR only: the ROM toggles DCTRL through the XOR alias (2.1.3). */
        data = alias == 1 ? s->usr ^ data : alias == 2 ? s->usr | data :
               s->usr & ~data;
        if (data & 0x10) {
            goto unsupported; /* Power-down sequencing is not modeled. */
        }
        s->usr = data & 1;
        return MEMTX_OK;
    }
    if (alias) {
        goto unsupported; /* No invented alias semantics for OR/WC fields. */
    }
    if (offset < 0x100) {
        s->locks[offset / 4] |= data & (secure ? 0xf : 0xc);
        return MEMTX_OK;
    }
    if (!secure) {
        return MEMTX_ACCESS_ERROR;
    }
    switch (offset) {
    case 0x128:
        if (data & 0x10) {
            goto unsupported; /* Power-down sequencing is not modeled. */
        }
        s->usr = data & 1;
        return MEMTX_OK;
    case 0x158:
        if (!(data & 3)) {
            return MEMTX_OK; /* Idempotent Arm selection only. */
        }
        break;
    case 0x160:
        if (!(data & 2)) {
            return MEMTX_OK; /* NOW is already clear; no NEXT transitions. */
        }
        break;
    case 0x164:
        s->intr &= ~(data & 0x1e);
        return MEMTX_OK;
    case 0x100: /* SBPI_INSTR */
        if (s->rows && !s->usr && (data & BIT(30)) && otp_sbpi(s, data)) {
            return MEMTX_OK;
        }
        break;
    case 0x124: /* SBPI_STATUS, write 1 to clear */
        if (s->rows) {
            s->sbpi_status &= ~data;
            return MEMTX_OK;
        }
        break;
    case 0x168:
        if (!(data & 0x1f)) {
            return MEMTX_OK;
        }
        break;
    }
unsupported:
    qemu_log_mask(LOG_UNIMP, "rp2350-otp: unsupported write at 0x%"
                  HWADDR_PRIx "\n", offset);
    return MEMTX_DECODE_ERROR;
}

static bool otp_accepts(void *opaque, hwaddr offset, unsigned size,
                        bool write, MemTxAttrs attrs)
{
    /*
     * Retain word-only control/raw interfaces and all write restrictions.
     * Only aligned halfword reads in the populated ECC DATA windows are new.
     * MemoryRegion's alignment check rejects odd halfword addresses.
     * The A4 ROM reads the low byte of BOOTDIS before it takes a scratch
     * boot vector (sonly_varm_step_safe_crit_try_vector); nothing else is
     * byte-readable.
     */
    return size == 4 || (!write && size == 1 && offset == 0x160) ||
           (!write && size == 2 && offset >= 0x10000 &&
            !(offset & 0x4000) && (offset & 0x3fff) < 0x2000);
}

static const MemoryRegionOps otp_ops = {
    .read_with_attrs = otp_read,
    .write_with_attrs = otp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
        .accepts = otp_accepts,
    },
};

static void otp_reset(Object *obj, ResetType type)
{
    RP2350OTP *s = RP2350_OTP(obj);
    unsigned i;

    for (i = 0; i < 64; i++) {
        /* Three redundant bytes per LOCK1. BL permissions are ROM policy. */
        uint32_t v = fixture_row(0xf81 + 2 * i);
        uint32_t a = v, b = v >> 8, c = v >> 16;

        s->locks[i] = ((a & b) | (b & c) | (a & c)) & 0xf;
    }
    s->usr = 1;
    s->intr = 0;
    s->sbpi_status = s->sbpi_rdata = 0;
    memset(s->dap, 0, sizeof(s->dap));
}

static void otp_init(Object *obj)
{
    RP2350OTP *s = RP2350_OTP(obj);

    memory_region_init_io(&s->mmio, obj, &otp_ops, s, TYPE_RP2350_OTP, 0x20000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void otp_realize(DeviceState *dev, Error **errp)
{
    RP2350OTP *s = RP2350_OTP(dev);
    g_autofree char *contents = NULL;
    gsize length;
    unsigned i;

    if (!s->fixture_rows) {
        if (s->critical) {
            error_setg(errp, "rp2350-otp: critical needs fixture-rows");
        }
        return;
    }
    if (!s->synthetic_fixture || fixture) {
        error_setg(errp, "rp2350-otp: fixture-rows needs one synthetic fixture");
        return;
    }
    if (!g_file_get_contents(s->fixture_rows, &contents, &length, NULL) ||
        (length != 0xf80 * 4 && length != 0x1000 * 4)) {
        error_setg(errp, "rp2350-otp: %s must hold 0xf80 or 0x1000 32-bit rows",
                   s->fixture_rows);
        return;
    }
    s->rows = g_new0(uint32_t, 0x1000);
    for (i = 0; i < length / 4; i++) {
        s->rows[i] = ldl_le_p(contents + i * 4);
        if (i >= 0xf80 && (s->rows[i] & ((i & 1) ? 0xc0c0c0 : 0xffffff))) {
            error_setg(errp, "rp2350-otp: unsupported lock row 0x%x", i);
            return;
        }
        if (s->rows[i] >> 24) {
            error_setg(errp, "rp2350-otp: row 0x%x exceeds 24 bits", i);
            return;
        }
    }
    for (i = 0; i < 64; i++) {
        s->rows[0xf81 + 2 * i] |= fixture_lock(i) * 0x010101u;
    }
    fixture = s;
}

static const Property otp_props[] = {
    DEFINE_PROP_BOOL("synthetic-fixture", RP2350OTP, synthetic_fixture, false),
    DEFINE_PROP_STRING("fixture-rows", RP2350OTP, fixture_rows),
    DEFINE_PROP_UINT32("critical", RP2350OTP, critical, 0),
};

static void otp_class_init(ObjectClass *oc, const void *data)
{
    RESETTABLE_CLASS(oc)->phases.hold = otp_reset;
    DEVICE_CLASS(oc)->realize = otp_realize;
    device_class_set_props(DEVICE_CLASS(oc), otp_props);
}

static const TypeInfo otp_info = {
    .name = TYPE_RP2350_OTP,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350OTP),
    .instance_init = otp_init,
    .class_init = otp_class_init,
};

static void otp_register_types(void)
{
    type_register_static(&otp_info);
}

type_init(otp_register_types)
