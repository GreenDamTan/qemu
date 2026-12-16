/* SPDX-License-Identifier: GPL-2.0-or-later */
/* IT5570 Super I/O, hwmon and firmware mailbox transports. */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/hardware-events.h"
#include "hw/core/qdev-properties.h"
#include "hw/isa/isa.h"
#include "migration/vmstate.h"

#define TYPE_IT5570 "it5570"
OBJECT_DECLARE_SIMPLE_TYPE(IT5570State, IT5570)

struct IT5570State {
    ISADevice parent;
    MemoryRegion sio_io;
    uint16_t sio, target, rpm[3], mv[8];
    uint8_t key, reg, d2, ldn;
    MemoryRegion cmd_io, data_io, bram_io;
    uint8_t ram[65536], bram[256];
    uint8_t index, cmd, result, status, address;
    bool mailbox;
    uint16_t sensor, input;
};

/*
 * IT5570 7.11.4 and 7.12.4. Tachometers count 9.2 MHz / 128,
 * with two pulses per revolution. PWM duty is independent of tach input.
 */
static const uint16_t tach[] = { 0x181e, 0x1820, 0x1845 };
static const uint16_t adc[] = {
    0x1918, 0x1907, 0x190a, 0x190d, 0x1939, 0x193c, 0x193f, 0x1942
};

static void update_samples(IT5570State *s)
{
    for (int i = 0; i < ARRAY_SIZE(tach); i++) {
        unsigned rpm = s->rpm[i];
        unsigned count = rpm ? (2156250 + rpm / 2) / rpm : 0;

        stw_le_p(s->ram + tach[i], MIN(count, UINT16_MAX));
    }
    for (int i = 0; i < ARRAY_SIZE(adc); i++) {
        uint16_t raw = (s->mv[i] * 1023 + 1500) / 3000;

        if (i < 4) {
            stw_le_p(s->ram + adc[i], raw);
        } else {
            stw_be_p(s->ram + adc[i], raw);
        }
    }
    s->ram[0x1944] = 0xff;
    if (s->mailbox) {
        stw_be_p(s->ram + s->sensor, s->rpm[1]);
    }
}

static void ec_store(IT5570State *s, uint16_t addr, uint8_t value)
{
    if (addr >= 0x1900 && addr <= 0x1944) {
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(tach); i++) {
        if (addr == tach[i] || addr == tach[i] + 1) {
            return;
        }
    }
    if (s->mailbox) {
        if (addr == s->sensor || addr == s->sensor + 1) {
            return;
        }
        /* Firmware manual duty request updates DCR1. */
        if (addr == 0x9133) {
            ec_store(s, 0x1803, value);
        }
    } else if (addr == s->sensor) {
        s->input = value;
    }
    hardware_sample(DEVICE(s)->id, "register", addr, s->ram[addr], value,
                    "guest");
    s->ram[addr] = value;
}

static uint64_t ec_status(void *opaque, hwaddr off, unsigned size)
{
    IT5570State *s = opaque;

    return s->status;
}

static void ec_command(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    IT5570State *s = opaque;
    uint16_t addr = (s->bram[6] << 8) | s->bram[7];

    s->cmd = value;
    s->status = s->result = 0;
    if (s->mailbox) {
        if (value == 1) {
            s->bram[8] = s->ram[addr];
        } else if (value == 2) {
            ec_store(s, addr, s->bram[8]);
        } else {
            return;
        }
        s->result = 0xfa;
        s->status = 1;
    } else if (value == 0x84) {
        s->status = 1; /* No queued ACPI event. */
    }
}

static uint64_t ec_data_read(void *opaque, hwaddr off, unsigned size)
{
    IT5570State *s = opaque;

    s->status = 0;
    return s->result;
}

static void ec_data_write(void *opaque, hwaddr off, uint64_t value,
                          unsigned size)
{
    IT5570State *s = opaque;

    if (s->mailbox) {
        return;
    }
    switch (s->cmd) {
    case 0x80:
        s->result = s->ram[(uint8_t)value];
        s->status = 1;
        s->cmd = 0;
        break;
    case 0x81:
        s->address = value;
        s->cmd = 1;
        break;
    case 1:
        ec_store(s, s->address, value);
        s->cmd = 0;
        break;
    }
}

static uint64_t ec_bram_read(void *opaque, hwaddr off, unsigned size)
{
    IT5570State *s = opaque;

    return off ? s->bram[s->index] : s->index;
}

static void ec_bram_write(void *opaque, hwaddr off, uint64_t value,
                          unsigned size)
{
    IT5570State *s = opaque;

    if (off) {
        s->bram[s->index] = value;
    } else {
        s->index = value;
    }
}

#define EC_OPS(r, w) { .read = (r), .write = (w), \
    .endianness = DEVICE_LITTLE_ENDIAN, \
    .valid.min_access_size = 1, .valid.max_access_size = 1 }

static const MemoryRegionOps cmd_ops = EC_OPS(ec_status, ec_command);
static const MemoryRegionOps data_ops = EC_OPS(ec_data_read, ec_data_write);
static const MemoryRegionOps bram_ops = EC_OPS(ec_bram_read, ec_bram_write);

static uint64_t sio_read(void *opaque, hwaddr off, unsigned size)
{
    IT5570State *s = opaque;

    if (s->key != 4) {
        return 0xff;
    }
    if (!off) {
        return s->reg;
    }
    switch (s->reg) {
    case 0x07: return s->ldn;
    case 0x20: return 0x55;
    case 0x21: return 0x70;
    case 0x22: return 1;
    case 0x23: return 1;
    case 0x2e: return s->d2;
    case 0x2f:
        switch (s->d2) {
        case 0x10: return s->target & 0xff;
        case 0x11: return s->target >> 8;
        case 0x12: return s->ram[s->target];
        }
    }
    return 0;
}

static void sio_write(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    IT5570State *s = opaque;
    const uint8_t key[] = { 0x87, 1, 0x55, s->sio == 0x4e ? 0xaa : 0x55 };

    if (s->key < ARRAY_SIZE(key)) {
        s->key = !off && value == key[s->key] ? s->key + 1 :
                 !off && value == 0x87;
    } else if (!off) {
        s->reg = value;
    } else if (s->reg == 2 && value == 2) {
        s->key = 0;
    } else if (s->reg == 7) {
        s->ldn = value;
    } else if (s->reg == 0x2e) {
        s->d2 = value;
    } else if (s->reg == 0x2f) {
        switch (s->d2) {
        case 0x10:
            s->target = deposit32(s->target, 0, 8, value);
            break;
        case 0x11:
            s->target = deposit32(s->target, 8, 8, value);
            break;
        case 0x12:
            ec_store(s, s->target, value);
            break;
        }
    }
}

static const MemoryRegionOps sio_ops = EC_OPS(sio_read, sio_write);

static void ec_get(Object *obj, Visitor *v, const char *name, void *opaque,
                   Error **errp)
{
    uint16_t value = *(uint16_t *)opaque;

    visit_type_uint16(v, name, &value, errp);
}

static void ec_set(Object *obj, Visitor *v, const char *name, void *opaque,
                   Error **errp)
{
    IT5570State *s = IT5570(obj);
    uint16_t *sample = opaque;
    uint16_t value;

    if (!visit_type_uint16(v, name, &value, errp)) {
        return;
    }
    if ((name[0] == 'v' && value > 3000) ||
        (name[0] == 'f' && value && value < 33) ||
        (sample == &s->input && value > UINT8_MAX)) {
        error_setg(errp, "Invalid IT5570 input for %s", name);
        return;
    }
    if (DEVICE(s)->realized) {
        hardware_sample(DEVICE(s)->id, name, 0, *sample, value, "external");
    }
    *sample = value;
    if (sample == &s->input && !s->mailbox) {
        s->ram[s->sensor] = value;
    }
    update_samples(s);
}

static void ec_snapshot(Object *obj, Visitor *v, const char *name,
                        void *opaque, Error **errp)
{
    IT5570State *s = IT5570(obj);
    g_autofree char *data = g_base64_encode(s->ram, sizeof(s->ram));

    visit_type_str(v, name, &data, errp);
}

static void ec_reset(DeviceState *dev)
{
    IT5570State *s = IT5570(dev);

    memset(s->ram, 0, sizeof(s->ram));
    memset(s->bram, 0, sizeof(s->bram));
    s->index = s->cmd = s->result = s->status = s->address = 0;
    s->key = s->reg = s->d2 = s->ldn = s->target = 0;
    s->ram[0x1801] = 255;
    if (!s->mailbox) {
        s->ram[s->sensor] = s->input;
    }
    update_samples(s);
}

static void ec_realize(DeviceState *dev, Error **errp)
{
    IT5570State *s = IT5570(dev);
    ISADevice *isa = ISA_DEVICE(dev);

    if (s->sio != 0x2e && s->sio != 0x4e) {
        error_setg(errp, "IT5570 requires port 0x2e or 0x4e");
        return;
    }
    s->sensor = s->mailbox ? 0x90f3 : 0x50;
    memory_region_init_io(&s->sio_io, OBJECT(dev), &sio_ops, s, "it5570", 2);
    isa_register_ioport(isa, &s->sio_io, s->sio);
    hardware_events_enable();
    memory_region_init_io(&s->cmd_io, OBJECT(dev), &cmd_ops, s, "ec-cmd", 1);
    memory_region_init_io(&s->data_io, OBJECT(dev), &data_ops, s, "ec-data", 1);
    isa_register_ioport(isa, &s->cmd_io, s->mailbox ? 0x6c : 0x66);
    isa_register_ioport(isa, &s->data_io, s->mailbox ? 0x68 : 0x62);
    if (s->mailbox) {
        memory_region_init_io(&s->bram_io, OBJECT(dev), &bram_ops, s,
                              "ec-bram", 2);
        isa_register_ioport(isa, &s->bram_io, 0x360);
    }
}

static const VMStateDescription ec_state = {
    .name = TYPE_IT5570,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(ram, IT5570State, 65536),
        VMSTATE_UINT8_ARRAY(bram, IT5570State, 256),
        VMSTATE_UINT8(index, IT5570State),
        VMSTATE_UINT8(cmd, IT5570State),
        VMSTATE_UINT8(result, IT5570State),
        VMSTATE_UINT8(status, IT5570State),
        VMSTATE_UINT8(address, IT5570State),
        VMSTATE_UINT8(key, IT5570State),
        VMSTATE_UINT8(reg, IT5570State),
        VMSTATE_UINT8(d2, IT5570State),
        VMSTATE_UINT8(ldn, IT5570State),
        VMSTATE_UINT16(target, IT5570State),
        VMSTATE_UINT16_ARRAY(rpm, IT5570State, 3),
        VMSTATE_UINT16_ARRAY(mv, IT5570State, 8),
        VMSTATE_UINT16(input, IT5570State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property ec_props[] = {
    DEFINE_PROP_BOOL("mailbox", IT5570State, mailbox, false),
    DEFINE_PROP_UINT16("sio-addr", IT5570State, sio, 0x2e),
};

static void ec_init(Object *obj)
{
    IT5570State *s = IT5570(obj);

    for (int i = 0; i < ARRAY_SIZE(s->rpm); i++) {
        g_autofree char *prop = g_strdup_printf("fan%d-rpm", i + 1);

        s->rpm[i] = 1200;
        object_property_add(obj, prop, "uint16", ec_get, ec_set, NULL,
                            &s->rpm[i]);
    }
    for (int i = 0; i < ARRAY_SIZE(s->mv); i++) {
        g_autofree char *prop = g_strdup_printf("vin%d-mv", i);

        s->mv[i] = 1500;
        object_property_add(obj, prop, "uint16", ec_get, ec_set, NULL,
                            &s->mv[i]);
    }
    object_property_add(obj, "input", "uint16", ec_get, ec_set, NULL,
                        &s->input);
    object_property_add(obj, "registers", "string", ec_snapshot, NULL,
                        NULL, NULL);
}

static void ec_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ec_realize;
    dc->vmsd = &ec_state;
    dc->user_creatable = true;
    dc->hotpluggable = false;
    device_class_set_legacy_reset(dc, ec_reset);
    device_class_set_props(dc, ec_props);
}

static const TypeInfo ec_type = {
    .name = TYPE_IT5570,
    .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(IT5570State),
    .instance_init = ec_init,
    .class_init = ec_class_init,
};
static void ec_register_types(void)
{
    type_register_static(&ec_type);
}
type_init(ec_register_types)
