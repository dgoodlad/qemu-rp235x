/*
 * Explicitly synthetic external Y8 DVP fixture, not OV5640 ISP/PLL emulation.
 * Drives only the existing digital pad input path; never accesses guest memory.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/i2c/rp2350-ov5640.h"
#include "migration/vmstate.h"

#define TYPE_RP2350_DVP "rp2350-dvp"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350DVP, RP2350_DVP)

enum DVPPhase { STOPPED, READY_WAIT, FRAME_WAIT, VSYNC_RISE, ROW_START,
                PIXEL_RISE, PIXEL_FALL };

struct RP2350DVP {
    SysBusDevice parent_obj;
    DeviceState *sensor, *pads;
    char *source, *file;
    uint32_t pclk_hz;
    uint8_t *raw;
    uint8_t *pending;
    char *active_sha256;
    uint64_t generation, pending_generation, applied_generation;
    gsize raw_size;
    qemu_irq pins[11];
    Notifier changed;
    QEMUTimer *timer;
    RP2350OV5640Snapshot config;
    enum DVPPhase phase;
    unsigned x, y, edge;
    int64_t frame_start, line_start;
    uint64_t callbacks, rises, frames;
    bool subscribed, in_tick, dirty;
};

static void dvp_refresh(RP2350DVP *s);

static void dvp_park(RP2350DVP *s)
{
    /* Low is driven/stored low, NOT high impedance or pin release. */
    qemu_set_irq(s->pins[10], 0);
    for (unsigned i = 0; i < 10; i++) {
        qemu_set_irq(s->pins[i], 0);
    }
}

static void dvp_data(RP2350DVP *s)
{
    uint8_t value = s->raw ? s->raw[s->y * s->config.width + s->x] :
        (37 * s->x + 17 * s->y + s->x * s->y / 8 +
         29 * (uint8_t)s->frames + 3);

    for (unsigned i = 0; i < 8; i++) {
        qemu_set_irq(s->pins[i], (value >> i) & 1);
    }
}

static void dvp_next_edge(RP2350DVP *s)
{
    /* Per-line absolute rational deadlines: no accumulated ceil(period) drift.
     * At most 5184 half edges per line, so this product cannot overflow. */
    int64_t delta = DIV_ROUND_UP((uint64_t)s->edge * NANOSECONDS_PER_SECOND,
                                2ull * s->pclk_hz);

    timer_mod_ns(s->timer, s->line_start + delta);
}

static void dvp_begin(RP2350DVP *s, int64_t now)
{
    dvp_park(s);
    if (s->pending) {
        g_free(s->raw);
        s->raw = g_steal_pointer(&s->pending);
        s->applied_generation = s->pending_generation;
        s->pending_generation = 0;
        g_free(s->active_sha256);
        s->active_sha256 = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                                                       s->raw, s->raw_size);
    }
    s->x = s->y = 0;
    s->frame_start = now;
    s->phase = VSYNC_RISE;
    timer_mod_ns(s->timer, now + 1000); /* VSYNC low prologue. */
}

static void dvp_tick(void *opaque)
{
    RP2350DVP *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->callbacks++;
    s->in_tick = true;
    switch (s->phase) {
    case READY_WAIT:
        s->dirty = true;
        break;
    case FRAME_WAIT:
        dvp_begin(s, now);
        break;
    case VSYNC_RISE:
        qemu_set_irq(s->pins[8], 1);
        s->phase = ROW_START;
        timer_mod_ns(s->timer, now + 1000);
        break;
    case ROW_START:
        qemu_set_irq(s->pins[8], 0);
        qemu_set_irq(s->pins[9], 1);
        s->x = 0;
        dvp_data(s);
        s->line_start = now;
        s->edge = 1;
        s->phase = PIXEL_RISE;
        dvp_next_edge(s);
        break;
    case PIXEL_RISE:
        /* All data/control were established with PCLK low. */
        qemu_set_irq(s->pins[10], 1);
        s->rises++;
        s->edge++;
        s->phase = PIXEL_FALL;
        dvp_next_edge(s);
        break;
    case PIXEL_FALL:
        qemu_set_irq(s->pins[10], 0);
        if (++s->x < s->config.width) {
            dvp_data(s);
            s->edge++;
            s->phase = PIXEL_RISE;
            dvp_next_edge(s);
        } else {
            qemu_set_irq(s->pins[9], 0);
            if (++s->y < s->config.height) {
                s->phase = ROW_START;
                timer_mod_ns(s->timer, now + 1000);
            } else {
                s->frames++;
                s->phase = FRAME_WAIT;
                /* Synthetic 30fps ceiling, never catch up by bursting frames. */
                timer_mod_ns(s->timer, MAX(now + 1000,
                                          s->frame_start + 33333334));
            }
        }
        break;
    case STOPPED:
        g_assert_not_reached();
    }
    s->in_tick = false;
    if (s->dirty) {
        s->dirty = false;
        dvp_refresh(s);
    }
}

static void dvp_refresh(RP2350DVP *s)
{
    RP2350OV5640Snapshot c;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool eligible, same;

    if (s->in_tick) {
        s->dirty = true;
        return;
    }
    c = rp2350_ov5640_snapshot(s->sensor);
    eligible = c.stream_enabled && !c.pwdn && c.xclk_valid &&
        c.width && c.width <= 2592 && c.height && c.height <= 1944 &&
        c.format_control == 0x10 && c.isp_format == 0 &&
        (!s->raw || s->raw_size == (size_t)c.width * c.height);
    same = c.width == s->config.width && c.height == s->config.height &&
           c.format_control == s->config.format_control &&
           c.isp_format == s->config.isp_format;
    s->config = c;
    if (eligible && c.ready && same && s->phase >= FRAME_WAIT) {
        return;
    }
    timer_del(s->timer);
    s->phase = STOPPED;
    dvp_park(s);
    if (!eligible) {
        return; /* No periodic polling and no PCLK callbacks. */
    }
    if (!c.ready) {
        if (c.ready_at_ns > now) {
            s->phase = READY_WAIT;
            timer_mod_ns(s->timer, c.ready_at_ns);
        }
        return;
    }
    dvp_begin(s, now);
}

static void dvp_changed(Notifier *notifier, void *data)
{
    RP2350DVP *s = container_of(notifier, RP2350DVP, changed);

    dvp_refresh(s);
}

static void dvp_reset(DeviceState *dev)
{
    RP2350DVP *s = RP2350_DVP(dev);

    timer_del(s->timer);
    s->phase = STOPPED;
    s->frames = s->callbacks = s->rises = 0;
    g_clear_pointer(&s->pending, g_free);
    s->pending_generation = 0;
    dvp_refresh(s);
}

static uint8_t *dvp_load(const char *path, gsize *size, gsize expected,
                         Error **errp)
{
    struct stat st;
    int fd = path ? qemu_open_old(path, O_RDONLY | O_BINARY | O_NONBLOCK) : -1;
    g_autofree uint8_t *plane = NULL;
    size_t done = 0;
    uint8_t extra;

    if (fd < 0) {
        error_setg(errp, "rp2350-dvp cannot open raw frame file");
        return NULL;
    }
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || st.st_size > 2592 * 1944 ||
        (expected && st.st_size != expected)) {
        error_setg(errp, "rp2350-dvp requires a regular raw file containing "
                   "1..5038848 bytes, matching the active size when staging");
        close(fd);
        return NULL;
    }
    plane = g_malloc(st.st_size);
    while (done < st.st_size) {
        ssize_t count = read(fd, plane + done, st.st_size - done);

        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            error_setg(errp, "rp2350-dvp raw frame read failed/shortened");
            close(fd);
            return NULL;
        }
        done += count;
    }
    if (read(fd, &extra, 1) != 0) {
        error_setg(errp, "rp2350-dvp raw frame changed size while loading");
        close(fd);
        return NULL;
    }
    close(fd);
    *size = done;
    return g_steal_pointer(&plane);
}

static void dvp_stage(Object *obj, const char *path, Error **errp)
{
    RP2350DVP *s = RP2350_DVP(obj);
    gsize size;
    uint8_t *plane;

    if (!DEVICE(s)->realized || !s->raw || s->pending ||
        s->generation == UINT64_MAX) {
        error_setg(errp, "rp2350-dvp staging requires a realized raw source "
                   "with no pending plane and an available generation");
        return;
    }
    plane = dvp_load(path, &size, s->raw_size, errp);
    if (!plane) {
        return;
    }
    s->pending = plane;
    s->pending_generation = ++s->generation;
    /* No timer or refresh: only a fresh dvp_begin() can activate this plane. */
}

static char *dvp_digest(Object *obj, Error **errp)
{
    RP2350DVP *s = RP2350_DVP(obj);

    return g_strdup(s->active_sha256 ? s->active_sha256 : "");
}

static void dvp_realize(DeviceState *dev, Error **errp)
{
    RP2350DVP *s = RP2350_DVP(dev);

    if (!s->sensor || !s->pads || !s->pclk_hz || s->pclk_hz > 15000000 ||
        !s->source || (strcmp(s->source, "pattern") &&
                       strcmp(s->source, "raw"))) {
        error_setg(errp, "rp2350-dvp requires sensor/pads, pattern|raw source "
                   "and synthetic PCLK in 1..15000000Hz");
        return;
    }
    if (!strcmp(s->source, "raw")) {
        s->raw = dvp_load(s->file, &s->raw_size, 0, errp);
        if (!s->raw) {
            return;
        }
        s->active_sha256 = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                                                       s->raw, s->raw_size);
    } else if (s->file) {
        error_setg(errp, "camera-dvp-file is only valid with raw source");
        return;
    }
    for (unsigned i = 0; i < 11; i++) {
        s->pins[i] = qdev_get_gpio_in_named(s->pads, "input-fixture", i);
    }
    s->changed.notify = dvp_changed;
    rp2350_ov5640_add_notifier(s->sensor, &s->changed);
    s->subscribed = true;
    dvp_refresh(s); /* Subscribe, then query; no sensor mutation. */
}

static void dvp_unrealize(DeviceState *dev)
{
    RP2350DVP *s = RP2350_DVP(dev);

    if (s->subscribed) {
        notifier_remove(&s->changed);
        s->subscribed = false;
    }
    timer_del(s->timer);
}

static void dvp_counter(Object *obj, Visitor *v, const char *name,
                        void *opaque, Error **errp)
{
    RP2350DVP *s = RP2350_DVP(obj);
    uint64_t value = !strcmp(name, "frames") ? s->frames :
                     !strcmp(name, "pclk-rises") ? s->rises :
                     !strcmp(name, "pending-generation") ?
                         s->pending_generation :
                     !strcmp(name, "applied-generation") ?
                         s->applied_generation : s->callbacks;

    visit_type_uint64(v, name, &value, errp);
}

static void dvp_init(Object *obj)
{
    RP2350DVP *s = RP2350_DVP(obj);
    static const char *const counters[] = {
        "frames", "pclk-rises", "timer-callbacks",
        "pending-generation", "applied-generation",
    };

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dvp_tick, s);
    object_property_add_str(obj, "next-frame-file", NULL, dvp_stage);
    object_property_add_str(obj, "active-sha256", dvp_digest, NULL);
    for (unsigned i = 0; i < ARRAY_SIZE(counters); i++) {
        object_property_add(obj, counters[i], "uint64", dvp_counter,
                            NULL, NULL, NULL);
    }
}

static void dvp_finalize(Object *obj)
{
    RP2350DVP *s = RP2350_DVP(obj);

    timer_free(s->timer);
    g_free(s->raw);
    g_free(s->pending);
    g_free(s->active_sha256);
}

static const Property dvp_properties[] = {
    DEFINE_PROP_LINK("sensor", RP2350DVP, sensor, TYPE_RP2350_OV5640,
                     DeviceState *),
    DEFINE_PROP_LINK("pads", RP2350DVP, pads, "rp2350-pads", DeviceState *),
    DEFINE_PROP_STRING("source", RP2350DVP, source),
    DEFINE_PROP_STRING("file", RP2350DVP, file),
    DEFINE_PROP_UINT32("pclk-hz", RP2350DVP, pclk_hz, 15000000),
};

static const VMStateDescription dvp_vmstate = {
    .name = TYPE_RP2350_DVP,
    .unmigratable = true,
};

static void dvp_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = dvp_realize;
    dc->unrealize = dvp_unrealize;
    device_class_set_legacy_reset(dc, dvp_reset);
    device_class_set_props(dc, dvp_properties);
    dc->vmsd = &dvp_vmstate;
    dc->desc = "Synthetic external RP2350 Y8 DVP frame source (opt-in)";
}

static const TypeInfo dvp_type = {
    .name = TYPE_RP2350_DVP,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350DVP),
    .instance_init = dvp_init,
    .instance_finalize = dvp_finalize,
    .class_init = dvp_class_init,
};

static void dvp_register(void)
{
    type_register_static(&dvp_type);
}
type_init(dvp_register)
