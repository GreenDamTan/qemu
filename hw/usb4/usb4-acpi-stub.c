/*
 * USB4 ACPI hooks: stubs for builds without CONFIG_USB4
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include "qemu/osdep.h"
#include "hw/usb4/usb4-acpi.h"

void usb4_acpi_build_sb(Aml *sb_scope)
{
}

void usb4_acpi_build_tunnel_port_dsd(Aml *scope, PCIDevice *port,
                                     uint32_t usb4_port, bool hp_d3,
                                     bool external_facing)
{
}

bool usb4_acpi_port_has_generic_host(PCIDevice *port)
{
    return false;
}

bool usb4_acpi_tb3_assist_present(void)
{
    return false;
}
