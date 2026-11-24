/*
 * usb4-debug-port: test-only ISA I/O port for guest driver stage codes
 * and clock-correlation markers (usb4-emu test harness).
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. Interface:
 * docs/HARNESS.md in the usb4-emu repository. Works on every machine
 * with an ISA bus (i440FX and q35).
 *
 * Registers (32-bit, little-endian; offsets from iobase):
 *   0x0  STAGE   W: a stage code. Traced with a timestamp, and the
 *                   harness rules "at=stage" of every tunnel slot fire
 *                   synchronously before the write returns.
 *                R: the magic 0x42443455 ("U4DB").
 *   0x4  ARG     W: an argument recorded with the next STAGE write.
 *   0x8  MARKLO  W: low 32 bits of a marker value (e.g. the guest TSC).
 *   0xC  MARKHI  W: high 32 bits; records the marker with a timestamp.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "hw/isa/isa.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "usb4-harness.h"
#include "trace.h"

#define TYPE_USB4_DEBUG_PORT "usb4-debug-port"
OBJECT_DECLARE_SIMPLE_TYPE(USB4DebugPort, USB4_DEBUG_PORT)

#define DBG_MAGIC   0x42443455u
#define DBG_SIZE    16

struct USB4DebugPort {
    ISADevice parent_obj;
    MemoryRegion io;
    uint32_t iobase;
    uint32_t arg;
    uint32_t mark_lo;
    uint64_t stages;
    uint64_t markers;
};

static uint64_t dbg_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t v = addr < 4 ? DBG_MAGIC : 0;

    return (v >> ((addr & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void dbg_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    USB4DebugPort *s = opaque;
    int64_t host = qemu_clock_get_ns(QEMU_CLOCK_HOST);
    int64_t vm = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    switch (addr) {
    case 0x0:
        s->stages++;
        trace_usb4_dbg_stage(s->stages, val, s->arg, host, vm);
        usb4_harness_stage(val, s->arg);
        s->arg = 0;
        break;
    case 0x4:
        s->arg = val;
        break;
    case 0x8:
        s->mark_lo = val;
        break;
    case 0xc:
        s->markers++;
        trace_usb4_dbg_marker(s->markers, (val << 32) | s->mark_lo, host, vm);
        s->mark_lo = 0;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps dbg_ops = {
    .read = dbg_read,
    .write = dbg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void dbg_realize(DeviceState *dev, Error **errp)
{
    USB4DebugPort *s = USB4_DEBUG_PORT(dev);

    if (s->iobase > 0x10000 - DBG_SIZE) {
        error_setg(errp, "iobase 0x%x out of range", s->iobase);
        return;
    }
    memory_region_init_io(&s->io, OBJECT(dev), &dbg_ops, s,
                          TYPE_USB4_DEBUG_PORT, DBG_SIZE);
    isa_register_ioport(ISA_DEVICE(dev), &s->io, s->iobase);
}

/*
 * Default I/O base 0x5a0 (0x5a0-0x5af): clear of every ISA device QEMU's
 * pc and q35 machines can carry at its default address (among them
 * cs4231a at 0x534, fw_cfg 0x510, pvpanic 0x505, isa-debug-exit 0x501,
 * ib700 0x441/0x443, ne2000 0x300, sb16/adlib 0x220/0x388, gus 0x240),
 * of the firmware's PM and SMBus blocks (0x600, 0x700) and of the PCI
 * I/O windows (0x1000 up). Its 10-bit ISA alias 0x1a0 is free as well.
 */
static const Property dbg_props[] = {
    DEFINE_PROP_UINT32("iobase", USB4DebugPort, iobase, 0x5a0),
};

static char *dbg_get_counts(Object *obj, Error **errp)
{
    USB4DebugPort *s = USB4_DEBUG_PORT(obj);

    return g_strdup_printf("stages=%" PRIu64 " markers=%" PRIu64,
                           s->stages, s->markers);
}

/* Test-only and not migratable, like the tunnel bridges it serves. */
static const VMStateDescription dbg_vmstate = {
    .name = TYPE_USB4_DEBUG_PORT,
    .unmigratable = 1,
};

static void dbg_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = dbg_realize;
    dc->vmsd = &dbg_vmstate;
    dc->desc = "usb4-emu test harness debug port (stage codes, markers)";
    device_class_set_props(dc, dbg_props);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    object_class_property_add_str(klass, "counts", dbg_get_counts, NULL);
}

static const TypeInfo dbg_info = {
    .name = TYPE_USB4_DEBUG_PORT,
    .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(USB4DebugPort),
    .class_init = dbg_class_init,
};

static void dbg_register_types(void)
{
    type_register_static(&dbg_info);
}

type_init(dbg_register_types)
