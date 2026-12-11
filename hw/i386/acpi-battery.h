/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_I386_ACPI_BATTERY_H
#define HW_I386_ACPI_BATTERY_H

#include "hw/acpi/aml-build.h"

void pc_acpi_battery_build_aml(Aml *table, DeviceState *dev);

#endif
