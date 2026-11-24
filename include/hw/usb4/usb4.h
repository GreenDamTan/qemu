/*
 * USB4 / Thunderbolt 3 host emulation - public QOM type names
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef HW_USB4_USB4_H
#define HW_USB4_USB4_H

#include "qemu/uuid.h"

#define TYPE_USB4_HOST        "usb4-host"        /* host interface PCI fn */
#define TYPE_USB4_BUS         "usb4-bus"         /* bus for device routers */
#define TYPE_USB4_DEVICE      "usb4-device"      /* a device router */
#define TYPE_USB4_TUNNEL_PORT "usb4-tunnel-port" /* gated pcie-root-port */

/* Emulator-specific identity for profile=usb4-generic (never Intel). */
#define PCI_DEVICE_ID_REDHAT_USB4_HOST 0x00f4
/* PCI class code for a USB4 host interface: serial bus, USB, prog-if 0x40 */
#define PCI_CLASS_SERIAL_USB4 0x0c03
#define PCI_PROGIF_USB4       0x40

#endif
