/*
 * Virtual PC battery and AC adapter
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qapi/error.h"
#include "hw/acpi/acpi.h"
#include "hw/core/qdev-properties.h"
#include "hw/i386/pc.h"
#include "hw/isa/isa.h"
#include "migration/vmstate.h"
#include "acpi-battery.h"

#define TYPE_ISA_ACPI_BATTERY "isa-acpi-battery"
OBJECT_DECLARE_SIMPLE_TYPE(PCAcpiBattery, ISA_ACPI_BATTERY)

#define BATTERY_IO_BASE 0x560
#define BATTERY_REG_SIZE 4
#define SBS_EC_DATA 0x62
#define SBS_EC_COMMAND 0x66
#define SBS_EC_OFFSET 0x10
#define SBS_EC_QUERY 0x80
#define SBS_EC_OBF 0x01
#define SBS_EC_BURST 0x10
#define SBS_EC_SCI 0x20

/* ACPI EC SMBus Host Controller Interface registers. */
enum {
    SBS_PROTOCOL = 0,
    SBS_STATUS = 1,
    SBS_ADDRESS = 2,
    SBS_COMMAND = 3,
    SBS_DATA = 4,
    SBS_COUNT = 0x24,
    SBS_ALARM_ADDRESS = 0x25,
    SBS_REGS = 0x28,
};

enum {
    SBS_NACK = 0x10,
    SBS_UNSUPPORTED = 0x19,
    SBS_ALARM = 0x40,
    SBS_DONE = 0x80,
    SBS_WRITE_WORD = 0x08,
    SBS_READ_WORD = 0x09,
    SBS_READ_BLOCK = 0x0b,
    SBS_CHARGER = 0x09,
    SBS_MANAGER = 0x0a,
    SBS_BATTERY = 0x0b,
};

enum {
    BAT_PRESENT,
    BAT_DESIGN,
    BAT_FULL,
    BAT_REMAINING,
    BAT_STATE,
    BAT_RATE,
    BAT_VOLTAGE,
    BAT_STATE_FIELDS,
    BAT_ONLINE = BAT_STATE_FIELDS,
    BAT_WARNING,
    BAT_LOW,
    BAT_REGS,
};

enum {
    BAT_IDLE,
    BAT_DISCHARGING,
    BAT_CHARGING,
};

static const char * const battery_reg_names[BAT_REGS] = {
    "BSTA", "BDES", "BFUL", "BREM", "BMOD", "BRAT", "BVOL", "ACON",
    "BWRN", "BLOW",
};

struct PCAcpiBattery {
    ISADevice parent_obj;
    MemoryRegion io;
    MemoryRegion ec_data;
    MemoryRegion ec_command;
    uint32_t state[BAT_STATE_FIELDS];
    char *interface;
    char *manufacturer;
    char *model;
    char *serial;
    char *chemistry;
    bool sbs;
    uint16_t sbs_serial;
    uint16_t sbs_alarm_capacity;
    uint16_t sbs_selected;
    uint16_t sbs_mode;
    uint8_t sbs_regs[SBS_REGS];
    uint8_t ec_status;
    uint8_t ec_output;
    uint8_t ec_op;
    uint8_t ec_phase;
    uint8_t ec_address;
};

static void battery_signal(void)
{
    X86MachineState *x86ms = X86_MACHINE(qdev_get_machine());

    acpi_send_event(DEVICE(x86ms->acpi_dev), ACPI_BATTERY_STATUS);
}

static bool battery_state_valid(const uint32_t *state)
{
    return state[BAT_PRESENT] <= 1 &&
           state[BAT_DESIGN] <= INT32_MAX &&
           state[BAT_FULL] > 0 && state[BAT_FULL] <= state[BAT_DESIGN] &&
           state[BAT_REMAINING] <= state[BAT_FULL] &&
           state[BAT_STATE] <= BAT_CHARGING &&
           state[BAT_RATE] <= INT32_MAX &&
           state[BAT_VOLTAGE] > 0 && state[BAT_VOLTAGE] <= UINT16_MAX;
}

static bool battery_sbs_state_valid(const uint32_t *state)
{
    return state[BAT_DESIGN] <= 655340 && !(state[BAT_DESIGN] % 10) &&
           !(state[BAT_FULL] % 10) && !(state[BAT_REMAINING] % 10) &&
           ((uint64_t)state[BAT_DESIGN] * 1000 + state[BAT_VOLTAGE] / 2) /
               state[BAT_VOLTAGE] <= 65534 &&
           (uint64_t)state[BAT_RATE] * 1000 / state[BAT_VOLTAGE] <= INT16_MAX;
}

static char *battery_get_state(Object *obj, Error **errp)
{
    const uint32_t *state = ISA_ACPI_BATTERY(obj)->state;

    return g_strdup_printf("%u:%u:%u:%u:%u:%u:%u",
                           state[BAT_PRESENT], state[BAT_DESIGN],
                           state[BAT_FULL], state[BAT_REMAINING],
                           state[BAT_STATE], state[BAT_RATE],
                           state[BAT_VOLTAGE]);
}

static void battery_set_state(Object *obj, const char *value, Error **errp)
{
    PCAcpiBattery *s = ISA_ACPI_BATTERY(obj);
    DeviceState *dev = DEVICE(obj);
    uint32_t next[BAT_STATE_FIELDS];
    const char *p = value;
    const char *end;

    for (unsigned int i = 0; i < BAT_STATE_FIELDS; i++) {
        char delimiter = i + 1 == BAT_STATE_FIELDS ? '\0' : ':';

        if (!g_ascii_isdigit(*p) ||
            qemu_strtoui(p, &end, 10, &next[i]) || *end != delimiter) {
            error_setg(errp, "expected present:design:full:remaining:"
                             "status:rate:voltage as decimal integers");
            return;
        }
        p = end + 1;
    }

    if (!battery_state_valid(next) ||
        (s->sbs && !battery_sbs_state_valid(next))) {
        error_setg(errp, "invalid battery state or capacity");
        return;
    }

    if (memcmp(s->state, next, sizeof(next))) {
        memcpy(s->state, next, sizeof(next));
        if (qdev_is_realized(dev)) {
            if (s->sbs) {
                s->sbs_regs[SBS_STATUS] |= SBS_ALARM;
                s->sbs_regs[SBS_ALARM_ADDRESS] = SBS_MANAGER << 1;
                s->ec_status |= SBS_EC_SCI;
            }
            battery_signal();
        }
    }
}

static bool battery_online(const PCAcpiBattery *s)
{
    return !s->state[BAT_PRESENT] || s->state[BAT_STATE] != BAT_DISCHARGING;
}

static uint16_t sbs_capacity(const PCAcpiBattery *s, uint32_t capacity)
{
    uint32_t voltage = s->state[BAT_VOLTAGE];

    /* BatteryMode bit 15 selects 10 mWh. Power-on units are mAh. */
    return s->sbs_mode ? capacity / 10 :
           ((uint64_t)capacity * 1000 + voltage / 2) / voltage;
}

static uint16_t sbs_battery_word(PCAcpiBattery *s, uint8_t command)
{
    const uint32_t *b = s->state;
    int32_t current = (uint64_t)b[BAT_RATE] * 1000 / b[BAT_VOLTAGE];
    bool discharging = b[BAT_STATE] == BAT_DISCHARGING;

    switch (command) {
    case 0x01: /* RemainingCapacityAlarm */
        return s->sbs_alarm_capacity;
    case 0x02: /* RemainingTimeAlarm */
        return 0;
    case 0x03: /* BatteryMode */
        return s->sbs_mode;
    case 0x08: /* Temperature, 0.1 Kelvin */
        return 2982;
    case 0x09: /* Voltage */
    case 0x19: /* DesignVoltage */
        return b[BAT_VOLTAGE];
    case 0x0a: /* Current */
    case 0x0b: /* AverageCurrent */
        if (b[BAT_STATE] == BAT_IDLE) {
            return 0;
        }
        return discharging ? -current : current;
    case 0x0c: /* MaxError */
        return 0;
    case 0x0d: /* RelativeStateOfCharge */
    case 0x0e: /* AbsoluteStateOfCharge */
        return b[BAT_REMAINING] * 100 /
               (command == 0x0d ? b[BAT_FULL] : b[BAT_DESIGN]);
    case 0x0f: /* RemainingCapacity */
        return sbs_capacity(s, b[BAT_REMAINING]);
    case 0x10: /* FullChargeCapacity */
        return sbs_capacity(s, b[BAT_FULL]);
    case 0x11: /* RunTimeToEmpty */
    case 0x12: /* AverageTimeToEmpty */
        return discharging && b[BAT_RATE] ?
               MIN(65534, b[BAT_REMAINING] * 60 / b[BAT_RATE]) : 0xffff;
    case 0x13: /* AverageTimeToFull */
        return b[BAT_STATE] == BAT_CHARGING && b[BAT_RATE] ?
               MIN(65534, (b[BAT_FULL] - b[BAT_REMAINING]) * 60 / b[BAT_RATE]) :
               0xffff;
    case 0x14: /* ChargingCurrent */
        return b[BAT_STATE] == BAT_CHARGING ? current : 0;
    case 0x15: /* ChargingVoltage */
        return b[BAT_VOLTAGE];
    case 0x16: /* BatteryStatus */
        return 0x80 | (discharging ? 0x40 : 0) |
               (b[BAT_REMAINING] == b[BAT_FULL] ? 0x20 : 0) |
               (!b[BAT_REMAINING] ? 0x10 : 0);
    case 0x17: /* CycleCount */
        return 0;
    case 0x18: /* DesignCapacity */
        return sbs_capacity(s, b[BAT_DESIGN]);
    case 0x1a: /* SpecificationInfo: SBS v1.1, no VScale/IPScale. */
        return 0x21;
    case 0x1b: /* ManufactureDate: 2020-01-01 */
        return (40 << 9) | (1 << 5) | 1;
    case 0x1c: /* SerialNumber */
        return s->sbs_serial;
    default:
        return 0;
    }
}

static uint8_t sbs_read_block(PCAcpiBattery *s, uint8_t command)
{
    const char *str;
    size_t len;

    switch (command) {
    case 0x20: /* ManufacturerName */
        str = s->manufacturer ?: "QEMU";
        break;
    case 0x21: /* DeviceName */
        str = s->model ?: "Virtual Battery";
        break;
    case 0x22: /* DeviceChemistry */
        str = s->chemistry ?: "LION";
        break;
    default:
        return SBS_UNSUPPORTED;
    }
    len = strlen(str);
    memcpy(&s->sbs_regs[SBS_DATA], str, len);
    s->sbs_regs[SBS_COUNT] = len;
    return 0;
}

static uint8_t sbs_transfer(PCAcpiBattery *s, uint8_t protocol)
{
    uint8_t *regs = s->sbs_regs;
    uint8_t address = regs[SBS_ADDRESS] >> 1;
    uint8_t command = regs[SBS_COMMAND];
    uint16_t word = 0;

    switch (address) {
    case SBS_MANAGER:
        if (protocol == SBS_READ_WORD && command == 0x04) {
            word = 1; /* One supported battery bay. */
        } else if (protocol == SBS_READ_WORD && command == 0x01) {
            word = s->sbs_selected | s->state[BAT_PRESENT];
        } else if (protocol == SBS_WRITE_WORD && command == 0x01) {
            s->sbs_selected = lduw_le_p(&regs[SBS_DATA]) & 0x1000;
            return 0;
        } else {
            return SBS_UNSUPPORTED;
        }
        break;
    case SBS_CHARGER:
        if (protocol != SBS_READ_WORD || command != 0x13) {
            return SBS_UNSUPPORTED;
        }
        word = 0x10 | (battery_online(s) ? 0x8000 : 0);
        break;
    case SBS_BATTERY:
        if (!s->state[BAT_PRESENT]) {
            return SBS_NACK;
        }
        if (protocol == SBS_READ_BLOCK) {
            return sbs_read_block(s, command);
        }
        if (protocol == SBS_WRITE_WORD && command == 0x01) {
            s->sbs_alarm_capacity = lduw_le_p(&regs[SBS_DATA]);
            return 0;
        }
        if (protocol == SBS_WRITE_WORD && command == 0x03) {
            s->sbs_mode = lduw_le_p(&regs[SBS_DATA]) & 0x8000;
            return 0;
        }
        if (protocol != SBS_READ_WORD) {
            return SBS_UNSUPPORTED;
        }
        word = sbs_battery_word(s, command);
        break;
    default:
        return SBS_NACK;
    }
    stw_le_p(&regs[SBS_DATA], word);
    return 0;
}

static void sbs_ec_complete(PCAcpiBattery *s, uint8_t value)
{
    s->ec_output = value;
    s->ec_status |= SBS_EC_OBF;
}

static void sbs_ec_command(void *opaque, hwaddr addr, uint64_t val,
                           unsigned int size)
{
    PCAcpiBattery *s = opaque;

    s->ec_op = val;
    s->ec_phase = 0;
    switch (val) {
    case 0x82: /* Burst enable */
        s->ec_status |= SBS_EC_BURST;
        sbs_ec_complete(s, 0x90);
        break;
    case 0x83: /* Burst disable */
        s->ec_status &= ~SBS_EC_BURST;
        break;
    case 0x84: /* Query */
        sbs_ec_complete(s, s->ec_status & SBS_EC_SCI ? SBS_EC_QUERY : 0);
        s->ec_status &= ~SBS_EC_SCI;
        break;
    }
    /* The command was consumed synchronously, leaving IBF clear. */
    battery_signal();
}

static uint64_t sbs_ec_status(void *opaque, hwaddr addr, unsigned int size)
{
    return ((PCAcpiBattery *)opaque)->ec_status;
}

static uint64_t sbs_ec_read(void *opaque, hwaddr addr, unsigned int size)
{
    PCAcpiBattery *s = opaque;

    s->ec_status &= ~SBS_EC_OBF;
    return s->ec_output;
}

static void sbs_ec_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned int size)
{
    PCAcpiBattery *s = opaque;
    unsigned int reg;

    if (s->ec_op == 0x80) { /* Read EC register */
        reg = (uint8_t)val - SBS_EC_OFFSET;
        sbs_ec_complete(s, reg < SBS_REGS ? s->sbs_regs[reg] : 0);
    } else if (s->ec_op == 0x81) { /* Write EC register */
        if (!s->ec_phase) {
            s->ec_address = val;
            s->ec_phase = 1;
            battery_signal();
            return;
        }
        s->ec_phase = 0;
        reg = s->ec_address - SBS_EC_OFFSET;
        if (reg >= SBS_REGS) {
            return;
        }
        if (reg == SBS_PROTOCOL) {
            uint8_t result = sbs_transfer(s, val & 0x7f);

            s->sbs_regs[SBS_STATUS] =
                (s->sbs_regs[SBS_STATUS] & SBS_ALARM) | SBS_DONE | result;
            s->ec_status |= SBS_EC_SCI;
        } else {
            s->sbs_regs[reg] = val;
        }
    }
    battery_signal();
}

static const MemoryRegionOps sbs_ec_data_ops = {
    .read = sbs_ec_read,
    .write = sbs_ec_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static const MemoryRegionOps sbs_ec_command_ops = {
    .read = sbs_ec_status,
    .write = sbs_ec_command,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static uint64_t battery_read(void *opaque, hwaddr addr, unsigned int size)
{
    PCAcpiBattery *s = opaque;
    unsigned int index = addr / BATTERY_REG_SIZE;

    switch (index) {
    case BAT_PRESENT:
        /* The battery bay remains enabled when the pack is removed. */
        return s->state[BAT_PRESENT] ? 0x1f : 0x0f;
    case BAT_ONLINE:
        return battery_online(s);
    case BAT_WARNING:
        return s->state[BAT_FULL] / 10;
    case BAT_LOW:
        return s->state[BAT_FULL] / 20;
    default:
        return s->state[index];
    }
}

static const MemoryRegionOps battery_io_ops = {
    .read = battery_read,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = BATTERY_REG_SIZE,
    .valid.max_access_size = BATTERY_REG_SIZE,
    .impl.min_access_size = BATTERY_REG_SIZE,
    .impl.max_access_size = BATTERY_REG_SIZE,
};

static Aml *battery_register_method(const char *name, unsigned int index)
{
    Aml *method = aml_method(name, 0, AML_NOTSERIALIZED);

    aml_append(method, aml_return(aml_name("%s", battery_reg_names[index])));
    return method;
}

static void battery_store_register(Aml *method, unsigned int index,
                                   unsigned int reg)
{
    aml_append(method,
               aml_store(aml_name("%s", battery_reg_names[reg]),
                         aml_index(aml_local(0), aml_int(index))));
}

static Aml *battery_information(PCAcpiBattery *s, bool extended)
{
    Aml *method = aml_method(extended ? "_BIX" : "_BIF", 0, AML_SERIALIZED);
    Aml *pkg = aml_package(extended ? 20 : 13);
    unsigned int first = extended ? 1 : 0;
    uint32_t fields[] = {
        0, 0, 0, 1, 0, 0, 0,     /* mWh, design, full, rechargeable, mV */
        0xffffffff, 95000,       /* cycle count, accuracy (_BIX only) */
        0xffffffff, 0xffffffff,  /* maximum and minimum sampling time */
        0xffffffff, 0xffffffff,  /* maximum and minimum averaging interval */
        1, 1,                   /* capacity granularity */
    };

    if (extended) {
        aml_append(pkg, aml_int(0)); /* Revision zero */
    }
    for (size_t i = 0; i < ARRAY_SIZE(fields); i++) {
        if (extended || i < 7 || i >= 13) {
            aml_append(pkg, aml_int(fields[i]));
        }
    }
    aml_append(pkg, aml_string("%s", s->model ?: "Virtual Battery"));
    aml_append(pkg, aml_string("%s", s->serial ?: "0001"));
    aml_append(pkg, aml_string("%s", s->chemistry ?: "LION"));
    aml_append(pkg, aml_string("%s", s->manufacturer ?: "QEMU"));

    aml_append(method, aml_store(pkg, aml_local(0)));
    battery_store_register(method, first + 1, BAT_DESIGN);
    battery_store_register(method, first + 2, BAT_FULL);
    battery_store_register(method, first + 4, BAT_VOLTAGE);
    battery_store_register(method, first + 5, BAT_WARNING);
    battery_store_register(method, first + 6, BAT_LOW);
    aml_append(method, aml_return(aml_local(0)));
    return method;
}

static void battery_sbs_build_aml(Aml *table)
{
    Aml *scope = aml_scope("\\_SB");
    Aml *ec = aml_device("EC0");
    Aml *hc = aml_device("SMB0");
    Aml *sbs = aml_device("SBS0");
    Aml *resources = aml_resource_template();

    aml_append(ec, aml_name_decl("_HID", aml_eisaid("PNP0C09")));
    aml_append(ec, aml_name_decl("_UID", aml_int(0)));
    aml_append(ec, aml_name_decl("_GPE", aml_int(8)));
    aml_append(resources, aml_io(AML_DECODE16, SBS_EC_DATA, SBS_EC_DATA, 1, 1));
    aml_append(resources, aml_io(AML_DECODE16, SBS_EC_COMMAND, SBS_EC_COMMAND,
                                 1, 1));
    aml_append(ec, aml_name_decl("_CRS", resources));
    aml_append(hc, aml_name_decl("_HID", aml_string("ACPI0001")));
    aml_append(hc, aml_name_decl("_EC",
                                 aml_int(SBS_EC_OFFSET << 8 | SBS_EC_QUERY)));
    aml_append(sbs, aml_name_decl("_HID", aml_string("ACPI0002")));
    aml_append(sbs, aml_name_decl("_SBS", aml_int(1)));
    aml_append(hc, sbs);
    aml_append(ec, hc);
    aml_append(scope, ec);
    aml_append(table, scope);
}

void pc_acpi_battery_build_aml(Aml *table, DeviceState *dev)
{
    PCAcpiBattery *s;
    Aml *scope, *battery, *adapter, *resources, *field, *method, *pkg;

    if (!dev) {
        return;
    }
    s = ISA_ACPI_BATTERY(dev);
    if (s->sbs) {
        battery_sbs_build_aml(table);
        return;
    }
    scope = aml_scope("\\_SB");
    battery = aml_device("BAT0");
    aml_append(battery, aml_name_decl("_HID", aml_eisaid("PNP0C0A")));
    aml_append(battery, aml_name_decl("_UID", aml_int(0)));

    resources = aml_resource_template();
    aml_append(resources, aml_io(AML_DECODE16, BATTERY_IO_BASE, BATTERY_IO_BASE,
                                 1, BAT_REGS * BATTERY_REG_SIZE));
    aml_append(battery, aml_name_decl("_CRS", resources));
    aml_append(battery, aml_operation_region("BREG", AML_SYSTEM_IO,
                                            aml_int(BATTERY_IO_BASE),
                                            BAT_REGS * BATTERY_REG_SIZE));
    field = aml_field("BREG", AML_DWORD_ACC, AML_NOLOCK, AML_PRESERVE);
    for (size_t i = 0; i < BAT_REGS; i++) {
        aml_append(field, aml_named_field(battery_reg_names[i],
                                          BATTERY_REG_SIZE * 8));
    }
    aml_append(battery, field);
    aml_append(battery, battery_register_method("_STA", BAT_PRESENT));
    aml_append(battery, battery_information(s, false));
    aml_append(battery, battery_information(s, true));

    method = aml_method("_BST", 0, AML_SERIALIZED);
    pkg = aml_package(4);
    for (size_t i = 0; i < 4; i++) {
        aml_append(pkg, aml_int(0));
    }
    aml_append(method, aml_store(pkg, aml_local(0)));
    battery_store_register(method, 0, BAT_STATE);
    battery_store_register(method, 1, BAT_RATE);
    battery_store_register(method, 2, BAT_REMAINING);
    battery_store_register(method, 3, BAT_VOLTAGE);
    aml_append(method, aml_return(aml_local(0)));
    aml_append(battery, method);
    aml_append(scope, battery);

    adapter = aml_device("ACAD");
    aml_append(adapter, aml_name_decl("_HID", aml_string("ACPI0003")));
    method = aml_method("_PSR", 0, AML_NOTSERIALIZED);
    aml_append(method, aml_return(aml_name("\\_SB.BAT0.ACON")));
    aml_append(adapter, method);
    aml_append(scope, adapter);
    aml_append(table, scope);

    scope = aml_scope("\\_GPE");
    method = aml_method("_E08", 0, AML_NOTSERIALIZED);
    aml_append(method, aml_notify(aml_name("\\_SB.BAT0"), aml_int(0x81)));
    aml_append(method, aml_notify(aml_name("\\_SB.BAT0"), aml_int(0x80)));
    aml_append(method, aml_notify(aml_name("\\_SB.ACAD"), aml_int(0x80)));
    aml_append(scope, method);
    aml_append(table, scope);
}

static bool battery_valid_string(const char *s)
{
    if (!s) {
        return true;
    }
    if (!*s || strlen(s) > 31) {
        return false;
    }
    for (; *s; s++) {
        if (!g_ascii_isprint(*s)) {
            return false;
        }
    }
    return true;
}

static void battery_realize(DeviceState *dev, Error **errp)
{
    PCAcpiBattery *s = ISA_ACPI_BATTERY(dev);
    Object *machine = qdev_get_machine();
    PCMachineState *pcms;
    X86MachineState *x86ms;

    if (!object_dynamic_cast(machine, TYPE_PC_MACHINE)) {
        error_setg(errp, "ACPI battery requires a PC machine");
        return;
    }

    pcms = PC_MACHINE(machine);
    x86ms = X86_MACHINE(machine);
    if (!pcms->acpi_build_enabled || !x86_machine_is_acpi_enabled(x86ms) ||
        !x86ms->acpi_dev) {
        error_setg(errp, "ACPI battery requires machine ACPI");
        return;
    }
    if (pcms->acpi_battery) {
        error_setg(errp, "only one ACPI battery is supported");
        return;
    }
    if (!battery_valid_string(s->manufacturer) ||
        !battery_valid_string(s->model) || !battery_valid_string(s->serial) ||
        !battery_valid_string(s->chemistry)) {
        error_setg(errp, "battery identity must use 1 to 31 printable ASCII "
                         "characters per field");
        return;
    }

    if (!s->interface || !strcmp(s->interface, "acpi")) {
        memory_region_init_io(&s->io, OBJECT(s), &battery_io_ops, s,
                              "acpi-battery", BAT_REGS * BATTERY_REG_SIZE);
        isa_register_ioport(ISA_DEVICE(s), &s->io, BATTERY_IO_BASE);
    } else if (!strcmp(s->interface, "sbs")) {
        unsigned int serial = 1;

        if (!battery_sbs_state_valid(s->state)) {
            error_setg(errp, "SBS capacities must fit in both mAh and 10 mWh, "
                       "and current must be no higher than 32767 mA");
            return;
        }
        if (s->serial && (!g_ascii_isdigit(s->serial[0]) ||
                          qemu_strtoui(s->serial, NULL, 10, &serial) ||
                          serial > UINT16_MAX)) {
            error_setg(errp, "SBS serial must be a decimal number");
            return;
        }
        s->sbs = true;
        s->sbs_serial = serial;
        s->sbs_alarm_capacity = sbs_capacity(s, s->state[BAT_FULL] / 10);
        memory_region_init_io(&s->ec_data, OBJECT(s), &sbs_ec_data_ops, s,
                              "battery-ec-data", 1);
        isa_register_ioport(ISA_DEVICE(s), &s->ec_data, SBS_EC_DATA);
        memory_region_init_io(&s->ec_command, OBJECT(s), &sbs_ec_command_ops, s,
                              "battery-ec-command", 1);
        isa_register_ioport(ISA_DEVICE(s), &s->ec_command, SBS_EC_COMMAND);
    } else {
        error_setg(errp, "battery interface must be acpi or sbs");
        return;
    }
    pcms->acpi_battery = dev;
}

static int battery_post_load(void *opaque, int version_id)
{
    PCAcpiBattery *s = opaque;

    if (!battery_state_valid(s->state) ||
        (s->sbs && !battery_sbs_state_valid(s->state))) {
        return -EINVAL;
    }
    return 0;
}

static bool battery_sbs_needed(void *opaque)
{
    return ((PCAcpiBattery *)opaque)->sbs;
}

static const VMStateDescription battery_sbs_vmstate = {
    .name = TYPE_ISA_ACPI_BATTERY "/sbs",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = battery_sbs_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(sbs_alarm_capacity, PCAcpiBattery),
        VMSTATE_UINT16(sbs_selected, PCAcpiBattery),
        VMSTATE_UINT16(sbs_mode, PCAcpiBattery),
        VMSTATE_UINT8_ARRAY(sbs_regs, PCAcpiBattery, SBS_REGS),
        VMSTATE_UINT8(ec_status, PCAcpiBattery),
        VMSTATE_UINT8(ec_output, PCAcpiBattery),
        VMSTATE_UINT8(ec_op, PCAcpiBattery),
        VMSTATE_UINT8(ec_phase, PCAcpiBattery),
        VMSTATE_UINT8(ec_address, PCAcpiBattery),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription battery_vmstate = {
    .name = TYPE_ISA_ACPI_BATTERY,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = battery_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(state, PCAcpiBattery, BAT_STATE_FIELDS),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &battery_sbs_vmstate,
        NULL,
    },
};

static const Property battery_properties[] = {
    DEFINE_PROP_STRING("interface", PCAcpiBattery, interface),
    DEFINE_PROP_STRING("manufacturer", PCAcpiBattery, manufacturer),
    DEFINE_PROP_STRING("model", PCAcpiBattery, model),
    DEFINE_PROP_STRING("serial", PCAcpiBattery, serial),
    DEFINE_PROP_STRING("chemistry", PCAcpiBattery, chemistry),
};

static void battery_init(Object *obj)
{
    PCAcpiBattery *s = ISA_ACPI_BATTERY(obj);

    s->state[BAT_PRESENT] = 1;
    s->state[BAT_DESIGN] = 50000;
    s->state[BAT_FULL] = 50000;
    s->state[BAT_REMAINING] = 50000;
    s->state[BAT_VOLTAGE] = 11400;
}

static void battery_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "PC ACPI battery";
    dc->hotpluggable = false;
    dc->realize = battery_realize;
    dc->vmsd = &battery_vmstate;
    device_class_set_props(dc, battery_properties);
    object_class_property_add_str(klass, "state", battery_get_state,
                                  battery_set_state);
    object_class_property_set_description(
        klass, "state", "present:design:full:remaining:status:rate:voltage");
}

static const TypeInfo battery_type = {
    .name = TYPE_ISA_ACPI_BATTERY,
    .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(PCAcpiBattery),
    .instance_init = battery_init,
    .class_init = battery_class_init,
};

static void battery_register_types(void)
{
    type_register_static(&battery_type);
}
type_init(battery_register_types)
