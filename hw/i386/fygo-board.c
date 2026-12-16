/*
 * Optional PC resource reservations for independently configured devices.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/core/hardware-events.h"
#include "qemu/error-report.h"
#include "hw/acpi/piix4.h"
#include "hw/southbridge/ich9.h"
#include "system/address-spaces.h"
#include "e820_memory_layout.h"
#include "fygo-board.h"

#include "qapi/error.h"
#include "qapi/visitor.h"
#include "cpu.h"
#include "qobject/qdict.h"
#include "qobject/qnum.h"
#include "hw/rtc/mc146818rtc_regs.h"

static ACPIREGS *fygo_pm_regs(void)
{
    Object *pm = object_resolve_type_unambiguous(TYPE_ICH9_LPC_DEVICE, NULL);

    if (pm) {
        return &ICH9_LPC_DEVICE(pm)->pm.acpi_regs;
    }
    pm = object_resolve_type_unambiguous(TYPE_PIIX4_PM, NULL);
    return pm ? &PIIX4_PM(pm)->ar : NULL;
}

static QDict *fygo_alarm_component(uint8_t raw, bool binary, bool hour_12,
                                 bool day)
{
    QDict *result = qdict_new();
    bool wildcard = day ? !(raw & 0x3f) :
                    (raw & RTC_ALARM_DONT_CARE) == RTC_ALARM_DONT_CARE;
    unsigned encoded = day ? raw & 0x3f : hour_12 ? raw & 0x7f : raw;
    unsigned value = binary ? encoded : (encoded >> 4) * 10 + (encoded & 15);
    unsigned min = day || hour_12 ? 1 : 0;
    unsigned max = day ? 31 : hour_12 ? 12 : 59;
    bool valid = wildcard || ((binary || ((encoded & 15) <= 9 &&
                                          (encoded >> 4) <= 9)) &&
                              value >= min && value <= max);

    if (valid && !wildcard && hour_12) {
        value = value % 12 + ((raw & 0x80) ? 12 : 0);
    }
    qdict_put_int(result, "raw", raw);
    qdict_put_bool(result, "wildcard", wildcard);
    qdict_put_bool(result, "valid", valid);
    if (valid && !wildcard) {
        qdict_put_int(result, "value", value);
    }
    return result;
}

static void fygo_get_rtc_alarm(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    ACPIREGS *regs = fygo_pm_regs();
    MC146818RtcState *rtc;
    uint8_t reg_b, hour;
    bool binary, hour_24;
    QDict *alarm, *hour_value;
    QObject *result;

    if (!X86_MACHINE(obj)->rtc) {
        error_setg(errp, "RTC is not initialized");
        return;
    }
    rtc = MC146818_RTC(X86_MACHINE(obj)->rtc);
    reg_b = mc146818rtc_get_cmos_data(rtc, RTC_REG_B);
    binary = reg_b & REG_B_DM;
    hour_24 = reg_b & REG_B_24H;
    hour = mc146818rtc_get_cmos_data(rtc, RTC_HOURS_ALARM);
    alarm = qdict_new();
    if (hardware_events_active()) {
        g_autofree char *upper = g_base64_encode(rtc->cmos_data + 64, 64);

        qdict_put_str(alarm, "extended-cmos", upper);
    }
    qdict_put_bool(alarm, "enabled", reg_b & REG_B_AIE);
    qdict_put_bool(alarm, "pm1-enabled", regs && (regs->pm1.evt.en &
                   ACPI_BITMASK_RT_CLOCK_ENABLE));
    qdict_put_bool(alarm, "binary", binary);
    qdict_put_bool(alarm, "hour-24", hour_24);
    qdict_put(alarm, "day", fygo_alarm_component(
                  mc146818rtc_get_cmos_data(rtc, RTC_REG_D), binary, false,
                  true));
    qdict_put(alarm, "second", fygo_alarm_component(
                  mc146818rtc_get_cmos_data(rtc, RTC_SECONDS_ALARM), binary,
                  false, false));
    qdict_put(alarm, "minute", fygo_alarm_component(
                  mc146818rtc_get_cmos_data(rtc, RTC_MINUTES_ALARM), binary,
                  false, false));
    hour_value = fygo_alarm_component(hour, binary, !hour_24, false);
    if (hour_24 && qdict_haskey(hour_value, "value") &&
        qdict_get_int(hour_value, "value") > 23) {
        qdict_put_bool(hour_value, "valid", false);
        qdict_del(hour_value, "value");
    }
    qdict_put(alarm, "hour", hour_value);
    result = QOBJECT(alarm);
    visit_type_any(v, name, &result, errp);
    qobject_unref(result);
}

static bool get_coretemp(Object *obj, Error **errp)
{
    return X86_MACHINE(obj)->coretemp;
}

static void set_coretemp(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_ACCEL_CREATED)) {
        error_setg(errp, "coretemp must be configured before startup");
        return;
    }
    X86_MACHINE(obj)->coretemp = enabled;
}

static void get_cpu_temperature(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    int32_t value = qatomic_read(&X86_MACHINE(obj)->cpu_temperature);

    visit_type_int32(v, name, &value, errp);
}

static void set_cpu_temperature(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    X86MachineState *ms = X86_MACHINE(obj);
    int32_t value;
    int previous;

    if (!visit_type_int32(v, name, &value, errp)) {
        return;
    }
    if (value < 0 || value > X86_CORETEMP_TJMAX) {
        error_setg(errp, "CPU temperature must be between 0 and %d C",
                   X86_CORETEMP_TJMAX);
        return;
    }
    previous = qatomic_xchg(&ms->cpu_temperature, value);
    if (value != previous) {
        hardware_sample("cpu", "temperature", 0, previous, value, "external");
    }
}

void fygo_board_properties(PCMachineState *pcms)
{
    Object *obj = OBJECT(pcms);

    X86_MACHINE(obj)->cpu_temperature = 40;
    object_property_add_bool(obj, "coretemp", get_coretemp, set_coretemp);
    if (pcms->pcspk) {
        object_property_add_alias(obj, "speaker-hz", OBJECT(pcms->pcspk),
                                  "frequency");
        object_property_add_alias(obj, "speaker-status", OBJECT(pcms->pcspk),
                                  "speaker-status");
    }
    object_property_add(obj, "rtc-alarm", "any", fygo_get_rtc_alarm,
                        NULL, NULL, NULL);
    for (size_t i = 0; i < ARRAY_SIZE(pcms->fygo_gpio_page); i++) {
        g_autofree char *name = i ? g_strdup_printf("fygo-gpio-page%zu", i)
                                  : g_strdup("fygo-gpio-page");

        object_property_add_uint64_ptr(obj, name, &pcms->fygo_gpio_page[i],
                                       OBJ_PROP_FLAG_READWRITE);
    }
    object_property_add_uint16_ptr(obj, "fygo-hwm",
                                   &pcms->fygo_hwm, OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint16_ptr(obj, "fygo-sio",
                                   &pcms->fygo_sio, OBJ_PROP_FLAG_READWRITE);
    object_property_add_uint16_ptr(obj, "fygo-pm1",
                                   &pcms->fygo_pm1, OBJ_PROP_FLAG_READWRITE);
}

void fygo_board_finalize_resources(PCMachineState *pcms)
{
    ACPIREGS *regs;

    if (X86_MACHINE(pcms)->coretemp) {
        hardware_events_enable();
        object_property_add(OBJECT(pcms), "cpu-temperature", "int",
                            get_cpu_temperature, set_cpu_temperature,
                            NULL, NULL);
    }
    for (size_t i = 0; i < ARRAY_SIZE(pcms->fygo_gpio_page); i++) {
        uint64_t page = pcms->fygo_gpio_page[i];

        if (!page) {
            continue;
        }
        if (page & 4095) {
            error_report("fygo-gpio-page must be page aligned");
            exit(EXIT_FAILURE);
        }
        e820_add_entry(page, 4096, E820_RESERVED);
    }
    if (pcms->fygo_pm1 || pcms->fygo_hwm || pcms->fygo_gpio_page[0]) {
        hardware_events_enable();
    }
    if (!pcms->fygo_pm1) {
        return;
    }
    regs = fygo_pm_regs();
    if (!regs) {
        error_report("fygo-pm1 requires ICH9 or PIIX4 PM");
        exit(EXIT_FAILURE);
    }
    memory_region_init_alias(&pcms->fygo_pm1_alias, OBJECT(pcms), "fygo-pm1",
                             &regs->pm1.evt.io, 0, 4);
    memory_region_add_subregion(get_system_io(), pcms->fygo_pm1,
                                &pcms->fygo_pm1_alias);
}
