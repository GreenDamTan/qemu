/*
 * USB4 / Thunderbolt 3 host emulation - ACPI hooks
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef HW_USB4_USB4_ACPI_H
#define HW_USB4_USB4_ACPI_H

#include "hw/acpi/aml-build.h"
#include "hw/pci/pci_device.h"

/*
 * Called by the x86 DSDT builder inside Scope(\_SB). Adds \_SB._OSC
 * granting native USB4 (platform-wide UUID) and USB4 tunneling control
 * (USB _OSC UUID) when a usb4-host with profile=usb4-generic exists.
 */
void usb4_acpi_build_sb(Aml *sb_scope);

/* A tb3-alpine-ridge host with BIOS Assist exists (PCI0._OSC grants). */
bool usb4_acpi_tb3_assist_present(void);

/*
 * Append the _DSD of a tunneled PCIe root or switch downstream port to
 * its device scope: usb4-host-interface / usb4-port-number (when the
 * usb4-host has an ACPI node, on the root bus or behind cold-plugged
 * bridges), HotPlugSupportInD3 and ExternalFacingPort.
 */
void usb4_acpi_build_tunnel_port_dsd(Aml *scope, PCIDevice *port,
                                     uint32_t usb4_port, bool hp_d3,
                                     bool external_facing);

/* @port is the tunnel target of a usb4-generic host (usb4-tunnel-dsp). */
bool usb4_acpi_port_has_generic_host(PCIDevice *port);

/*
 * usb4-usb3.c: Scope(<xHCI>) { Device(RHUB) { Device(SSnn) { _DSD } } }
 * mapping the xHCI SuperSpeed root ports named by usb4-host usb3-xhci /
 * usb3-port1 / usb3-port2 to the host interface. Called from
 * usb4_acpi_build_sb().
 */
void usb4_acpi_build_usb3(Aml *sb_scope);

#endif
