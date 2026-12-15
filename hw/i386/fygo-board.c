/*
 * Fygo PC platform. Device models and wiring are supplied by the VMM.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "hw/acpi/piix4.h"
#include "hw/southbridge/ich9.h"
#include "system/address-spaces.h"
#include "e820_memory_layout.h"
#include "fygo-board.h"

void fygo_board_properties(PCMachineState *pcms)
{
    Object *obj = OBJECT(pcms);

    for (size_t i = 0; i < ARRAY_SIZE(pcms->fygo_gpio_page); i++) {
        g_autofree char *name = i ? g_strdup_printf("fygo-gpio-page%zu", i)
                                  : g_strdup("fygo-gpio-page");

        object_property_add_uint32_ptr(obj, name, &pcms->fygo_gpio_page[i],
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
    Object *pm;
    MemoryRegion *evt;

    for (size_t i = 0; i < ARRAY_SIZE(pcms->fygo_gpio_page); i++) {
        uint32_t page = pcms->fygo_gpio_page[i];

        if (!page) {
            continue;
        }
        if (page & 4095) {
            error_report("fygo-gpio-page must be page aligned");
            exit(EXIT_FAILURE);
        }
        e820_add_entry(page, 4096, E820_RESERVED);
    }
    if (!pcms->fygo_pm1) {
        return;
    }
    pm = object_resolve_type_unambiguous(TYPE_ICH9_LPC_DEVICE, NULL);
    if (pm) {
        evt = &ICH9_LPC_DEVICE(pm)->pm.acpi_regs.pm1.evt.io;
    } else {
        pm = object_resolve_type_unambiguous(TYPE_PIIX4_PM, NULL);
        if (!pm) {
            error_report("fygo-pm1 requires ICH9 or PIIX4 PM");
            exit(EXIT_FAILURE);
        }
        evt = &PIIX4_PM(pm)->ar.pm1.evt.io;
    }
    memory_region_init_alias(&pcms->fygo_pm1_alias, OBJECT(pcms), "fygo-pm1",
                             evt, 0, 4);
    memory_region_add_subregion(get_system_io(), pcms->fygo_pm1,
                                &pcms->fygo_pm1_alias);
}
