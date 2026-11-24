/*
 * Alpine Ridge PCI topology: the controller's PCIe switch and xHCI
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. The Alpine Ridge LP
 * controller presents, below its PCH root port, a PCIe switch: upstream
 * port 8086:15c0 with three downstream ports 8086:15c0, one each for the
 * NHI, the Thunderbolt PCIe tunnel (a hot-plug slot) and the integrated
 * xHCI 8086:15c1; all functions revision 1, subsystem 17aa:22b0 where
 * the header has one (docs/ICM-PROTOCOL.md section 1, Windows 98
 * PCIDUMP captures in tests/captures/p14s-gen1/win98/).
 *
 * These types only change identity. They are composed on the command
 * line (scripts/run-linux.sh, scripts/run-win98.sh, TOPOLOGY=switch):
 *
 *   q35:    pcie-root-port -> usb4-tb3-usp -> usb4-tb3-dsp (usb4-host),
 *           usb4-tb3-tunnel-dsp (tunnel slot), usb4-tb3-dsp (usb4-tb3-xhci)
 *   i440FX: usb4-tb3-pci-bridge (upstream) -> usb4-tb3-pci-bridge
 *           (usb4-host), usb4-tb3-tunnel-bridge (tunnel slot),
 *           usb4-tb3-pci-bridge (usb4-tb3-xhci)
 *
 * The usb4-generic profile never uses them (no Intel IDs there).
 *
 * Titan Ridge 4C (JHL7540) gets the same set as usb4-tr-* types: switch
 * ports 8086:15ea and xHCI 8086:15ec, revision 6 (docs/ICM-TITAN-RIDGE.md
 * 1; the bridge ID is the one the Linux driver lists, the xHCI ID and
 * the revision are public PCI ID data, not captured). The 2C part
 * (bridge 15e7, xHCI 15e9) is not provided as a switch topology.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pcie.h"
#include "qapi/visitor.h"
#include "hw/core/qdev.h"
#include "hw/usb/xhci.h"
#include "hw/usb/hcd-xhci-pci.h"
#include "hw/pci-bridge/pci_bridge_dev.h"
#include "hw/pci-bridge/xio3130_downstream.h"
#include "usb4-internal.h"

#define TB3_AR_VENDOR           0x8086
#define TB3_AR_SWITCH_DEVICE    0x15c0  /* upstream and downstream ports */
#define TB3_AR_XHCI_DEVICE      0x15c1
#define TB3_AR_REVISION         0x01
#define TB3_AR_SUBSYS_VENDOR    0x17aa
#define TB3_AR_SUBSYS_DEVICE    0x22b0

/* Identity of one controller generation's switch and xHCI functions */
typedef struct Tb3SwitchIds {
    uint16_t port_device;       /* upstream and downstream ports */
    uint16_t xhci_device;
    uint8_t revision;
    const char *port_desc;
    const char *xhci_desc;
} Tb3SwitchIds;

static const Tb3SwitchIds tb3_ar_ids = {
    TB3_AR_SWITCH_DEVICE, TB3_AR_XHCI_DEVICE, TB3_AR_REVISION,
    "Alpine Ridge PCIe switch port (8086:15c0)",
    "Alpine Ridge integrated xHCI (8086:15c1)",
};

static const Tb3SwitchIds tb3_tr_ids = {
    0x15ea, 0x15ec, 6,
    "Titan Ridge 4C PCIe switch port (8086:15ea)",
    "Titan Ridge 4C integrated xHCI (8086:15ec)",
};

static void tb3_switch_ids(ObjectClass *klass, uint16_t device,
                           uint8_t revision)
{
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->vendor_id = TB3_AR_VENDOR;
    k->device_id = device;
    k->revision = revision;
}

static void tb3_port_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    const Tb3SwitchIds *ids = data;

    tb3_switch_ids(klass, ids->port_device, ids->revision);
    dc->desc = ids->port_desc;
    dc->user_creatable = true;
}

/*
 * R29 (docs/ICM-PROTOCOL.md 1, 10.1): every function of the captured
 * controller carries a PCIe Device Serial Number capability, the switch
 * ports and the NHI the same value (Windows reports it as each one's
 * serial and parent serial and builds the instance IDs from it, e.g.
 * PCI\VEN_8086&DEV_15C0...\<serial><devfn>). On the PCIe port types,
 * dsn-value adds it (0, the default: none, the behaviour before
 * 2026-10-22); a launcher passes the usb4-host's dsn-value. Captured at
 * offset 0x100; QEMU's XIO3130 ports have AER there, so the model puts
 * it at 0x200 (an emulator choice; Windows and Linux walk the list).
 */
#define TB3_PORT_DSN_OFFSET     0x200

static void tb3_port_dsn_get(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    visit_type_uint64(v, name, opaque, errp);
}

static void tb3_port_dsn_set(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    if (DEVICE(obj)->realized) {
        error_setg(errp, "dsn-value cannot change after realize");
        return;
    }
    visit_type_uint64(v, name, opaque, errp);
}

static void tb3_port_dsn_release(Object *obj, const char *name, void *opaque)
{
    g_free(opaque);
}

static void tb3_port_express_init(Object *obj)
{
    object_property_add(obj, "dsn-value", "uint64", tb3_port_dsn_get,
                        tb3_port_dsn_set, tb3_port_dsn_release,
                        g_new0(uint64_t, 1));
}

static void tb3_port_express_realize(DeviceState *dev, Error **errp)
{
    ERRP_GUARD();
    DeviceClass *parent = DEVICE_CLASS(
        object_class_get_parent(object_get_class(OBJECT(dev))));
    uint64_t dsn = object_property_get_uint(OBJECT(dev), "dsn-value",
                                            &error_abort);

    parent->realize(dev, errp);
    if (*errp || !dsn) {
        return;
    }
    pcie_dev_ser_num_init(PCI_DEVICE(dev), TB3_PORT_DSN_OFFSET, dsn);
}

static void tb3_port_express_class_init(ObjectClass *klass, const void *data)
{
    tb3_port_class_init(klass, data);
    DEVICE_CLASS(klass)->realize = tb3_port_express_realize;
}

/*
 * Every Alpine Ridge switch port reports Interrupt Pin INTA#, including
 * the ones without a hot-plug controller (Windows 98 PCIDUMP captures in
 * tests/captures/p14s-gen1/win98/, register 0x3d of 03:00.0, 04:00.0,
 * 04:01.0 and 04:02.0 is 01, and the P14s BIOS writes an Interrupt Line
 * for each). QEMU's pci-bridge only sets the pin with SHPC on, so the
 * i440FX stand-ins set it themselves. The pin is never asserted.
 */
static DeviceRealize tb3_pci_bridge_parent_realize;

static void tb3_pci_bridge_realize(DeviceState *dev, Error **errp)
{
    ERRP_GUARD();

    tb3_pci_bridge_parent_realize(dev, errp);
    if (*errp) {
        return;
    }
    PCI_DEVICE(dev)->config[PCI_INTERRUPT_PIN] = 1;
}

static void tb3_pci_bridge_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    tb3_port_class_init(klass, data);
    device_class_set_parent_realize(dc, tb3_pci_bridge_realize,
                                    &tb3_pci_bridge_parent_realize);
}

/*
 * The integrated xHCI as the firmware presents it (usb4-host, R30, R33):
 * normal; hidden (BIOS Assist with a Thunderbolt link or nothing: config
 * space reads all-ones, ICM-PROTOCOL.md 12.3); or present without
 * resources (BIOS Assist after a USB4 device fell back to USB during
 * POST, 13.1: Windows 98 A1P0_OR reads command 0, BARs 0, line 0xff; Linux
 * R3-D:1.148 cannot assign its BAR and the driver fails). Stand-in for the
 * latter: the BARs read as unimplemented and memory, I/O and bus master
 * enable cannot be set, so no OS can use the function, as on the P14s.
 */
typedef struct Tb3XhciState {
    XHCIPciState parent_obj;
    USB4XhciMode mode;
} Tb3XhciState;

static bool tb3_xhci_masked(uint32_t addr, int len, uint32_t lo,
                            uint32_t hi)
{
    return addr < hi && addr + len > lo;
}

static uint32_t tb3_xhci_read_config(PCIDevice *d, uint32_t addr, int len)
{
    Tb3XhciState *s = (Tb3XhciState *)d;
    uint32_t v;

    if (s->mode == USB4_XHCI_HIDDEN) {
        return len == 4 ? 0xffffffffu : (1u << (8 * len)) - 1;
    }
    v = pci_default_read_config(d, addr, len);
    if (s->mode == USB4_XHCI_NO_RESOURCES) {
        for (int i = 0; i < len; i++) {
            uint32_t a = addr + i;

            if (tb3_xhci_masked(a, 1, PCI_BASE_ADDRESS_0, PCI_CARDBUS_CIS) ||
                tb3_xhci_masked(a, 1, PCI_ROM_ADDRESS, PCI_ROM_ADDRESS + 4) ||
                a == PCI_COMMAND) {
                v &= ~(0xffu << (8 * i));
            } else if (a == PCI_INTERRUPT_LINE) {
                v |= 0xffu << (8 * i);
            }
        }
    }
    return v;
}

static void tb3_xhci_write_config(PCIDevice *d, uint32_t addr, uint32_t val,
                                  int len)
{
    Tb3XhciState *s = (Tb3XhciState *)d;

    if (s->mode == USB4_XHCI_HIDDEN) {
        return;
    }
    if (s->mode == USB4_XHCI_NO_RESOURCES &&
        (tb3_xhci_masked(addr, len, PCI_BASE_ADDRESS_0, PCI_CARDBUS_CIS) ||
         tb3_xhci_masked(addr, len, PCI_ROM_ADDRESS, PCI_ROM_ADDRESS + 4) ||
         tb3_xhci_masked(addr, len, PCI_COMMAND, PCI_COMMAND + 1))) {
        return;
    }
    pci_default_write_config(d, addr, val, len);
}

void usb4_tb3_xhci_set_mode(DeviceState *dev, USB4XhciMode mode)
{
    Tb3XhciState *s;

    if (!dev || (!object_dynamic_cast(OBJECT(dev), "usb4-tb3-xhci") &&
                 !object_dynamic_cast(OBJECT(dev), "usb4-tr-xhci"))) {
        return;
    }
    s = (Tb3XhciState *)dev;
    if (s->mode != mode) {
        s->mode = mode;
        if (mode != USB4_XHCI_NORMAL) {
            /* no decoding, as after the reset that comes with it */
            pci_set_word(PCI_DEVICE(dev)->config + PCI_COMMAND, 0);
            pci_default_write_config(PCI_DEVICE(dev), PCI_COMMAND, 0, 2);
        }
    }
}

static void tb3_xhci_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);
    const Tb3SwitchIds *ids = data;

    tb3_switch_ids(klass, ids->xhci_device, ids->revision);
    k->subsystem_vendor_id = TB3_AR_SUBSYS_VENDOR;
    k->subsystem_id = TB3_AR_SUBSYS_DEVICE;
    k->config_read = tb3_xhci_read_config;
    k->config_write = tb3_xhci_write_config;
    dc->desc = ids->xhci_desc;
}

static const TypeInfo tb3_switch_types[] = {
    {
        .name = "usb4-tb3-usp",
        .parent = "x3130-upstream",
        .instance_init = tb3_port_express_init,
        .class_init = tb3_port_express_class_init,
        .class_data = &tb3_ar_ids,
    }, {
        .name = "usb4-tb3-dsp",
        .parent = TYPE_XIO3130_DOWNSTREAM,
        .instance_init = tb3_port_express_init,
        .class_init = tb3_port_express_class_init,
        .class_data = &tb3_ar_ids,
    }, {
        /* the gated hot-plug downstream port for the tunnel */
        .name = "usb4-tb3-tunnel-dsp",
        .parent = "usb4-tunnel-dsp",
        .instance_init = tb3_port_express_init,
        .class_init = tb3_port_express_class_init,
        .class_data = &tb3_ar_ids,
    }, {
        .name = "usb4-tb3-pci-bridge",
        .parent = TYPE_PCI_BRIDGE_DEV,
        .class_init = tb3_pci_bridge_class_init,
        .class_data = &tb3_ar_ids,
    }, {
        .name = "usb4-tb3-tunnel-bridge",
        .parent = "usb4-tunnel-bridge",
        .class_init = tb3_port_class_init,
        .class_data = &tb3_ar_ids,
    }, {
        .name = "usb4-tb3-xhci",
        .parent = TYPE_QEMU_XHCI,
        .instance_size = sizeof(Tb3XhciState),
        .class_init = tb3_xhci_class_init,
        .class_data = &tb3_ar_ids,
    }, {
        .name = "usb4-tr-usp",
        .parent = "x3130-upstream",
        .instance_init = tb3_port_express_init,
        .class_init = tb3_port_express_class_init,
        .class_data = &tb3_tr_ids,
    }, {
        .name = "usb4-tr-dsp",
        .parent = TYPE_XIO3130_DOWNSTREAM,
        .instance_init = tb3_port_express_init,
        .class_init = tb3_port_express_class_init,
        .class_data = &tb3_tr_ids,
    }, {
        /* the gated hot-plug downstream port for the tunnel */
        .name = "usb4-tr-tunnel-dsp",
        .parent = "usb4-tunnel-dsp",
        .instance_init = tb3_port_express_init,
        .class_init = tb3_port_express_class_init,
        .class_data = &tb3_tr_ids,
    }, {
        .name = "usb4-tr-pci-bridge",
        .parent = TYPE_PCI_BRIDGE_DEV,
        .class_init = tb3_pci_bridge_class_init,
        .class_data = &tb3_tr_ids,
    }, {
        .name = "usb4-tr-tunnel-bridge",
        .parent = "usb4-tunnel-bridge",
        .class_init = tb3_port_class_init,
        .class_data = &tb3_tr_ids,
    }, {
        .name = "usb4-tr-xhci",
        .parent = TYPE_QEMU_XHCI,
        .instance_size = sizeof(Tb3XhciState),
        .class_init = tb3_xhci_class_init,
        .class_data = &tb3_tr_ids,
    },
};

DEFINE_TYPES(tb3_switch_types)
