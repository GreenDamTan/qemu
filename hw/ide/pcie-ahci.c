/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/core/hotplug.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/board-identity.h"
#include "hw/pci/msi.h"
#include "hw/pci/pci.h"
#include "hw/pci/pcie.h"
#include "migration/vmstate.h"
#include "ahci-internal.h"

#define TYPE_PCIE_AHCI "pcie-ahci"
OBJECT_DECLARE_SIMPLE_TYPE(PcieAHCIState, PCIE_AHCI)

struct PcieAHCIState {
    PCIDevice parent_obj;
    AHCIState ahci;
    IRQState irq;
    uint32_t ports;
    BoardPCIIdentity identity;
};

static void pcie_ahci_update_irq(void *opaque, int irq_num, int level)
{
    PcieAHCIState *s = opaque;
    PCIDevice *dev = PCI_DEVICE(s);

    if (msi_enabled(dev)) {
        if (level) {
            msi_notify(dev, 0);
        }
    } else {
        pci_set_irq(dev, level);
    }
}

static unsigned pcie_ahci_device_port(PcieAHCIState *s, DeviceState *dev)
{
    IDEBus *bus = IDE_BUS(dev->parent_bus);
    unsigned port = bus->bus_id;

    assert(port < s->ahci.ports);
    assert(dev->parent_bus == BUS(&s->ahci.dev[port].port));
    return port;
}

static void pcie_ahci_plug(HotplugHandler *handler, DeviceState *dev,
                            Error **errp)
{
    PcieAHCIState *s = PCIE_AHCI(handler);
    unsigned port = pcie_ahci_device_port(s, dev);

    if (dev->hotplugged) {
        ahci_port_device_changed(&s->ahci, port, true);
    }
}

static void pcie_ahci_unplug(HotplugHandler *handler, DeviceState *dev,
                              Error **errp)
{
    PcieAHCIState *s = PCIE_AHCI(handler);
    unsigned port = pcie_ahci_device_port(s, dev);

    ahci_port_device_changed(&s->ahci, port, false);
    qdev_simple_device_unplug_cb(handler, dev, errp);
}

static void pcie_ahci_reset(DeviceState *dev)
{
    PcieAHCIState *s = PCIE_AHCI(dev);

    ahci_reset(&s->ahci);
}

static void pcie_ahci_init(Object *obj)
{
    PcieAHCIState *s = PCIE_AHCI(obj);

    qemu_init_irq_child(obj, "update-irq", &s->irq,
                        pcie_ahci_update_irq, s, 0);
    ahci_init(&s->ahci, DEVICE(obj));
    s->ahci.irq = &s->irq;
}

static void pcie_ahci_realize(PCIDevice *dev, Error **errp)
{
    PcieAHCIState *s = PCIE_AHCI(dev);
    int ret;
    unsigned i;

    /* A 4 KiB ABAR holds 256 global bytes and 30 port windows. */
    if (!s->ports || s->ports > 30) {
        error_setg(errp, "ports must be between 1 and 30");
        return;
    }
    if (pcie_endpoint_cap_init(dev, 0x80) < 0) {
        error_setg(errp, "PCIe capability initialization failed");
        return;
    }
    ret = msi_init(dev, 0x50, 1, true, false, NULL);
    assert(!ret || ret == -ENOTSUP);
    board_pci_identity(dev, &s->identity);
    pci_config_set_prog_interface(dev->config, AHCI_PROGMODE_MAJOR_REV_1);
    dev->config[PCI_CACHE_LINE_SIZE] = 0x10;
    pci_config_set_interrupt_pin(dev->config, 1);

    s->ahci.ports = s->ports;
    ahci_realize(&s->ahci, DEVICE(dev), pci_get_address_space(dev));
    for (i = 0; i < s->ahci.ports; i++) {
        s->ahci.dev[i].port_regs.cmd |= PORT_CMD_HPCP;
        qbus_set_hotplug_handler(BUS(&s->ahci.dev[i].port), OBJECT(s));
    }

    pci_register_bar(dev, 5, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->ahci.mem);
}

static void pcie_ahci_exit(PCIDevice *dev)
{
    PcieAHCIState *s = PCIE_AHCI(dev);
    unsigned i;

    for (i = 0; i < s->ahci.ports; i++) {
        qbus_set_hotplug_handler(BUS(&s->ahci.dev[i].port), NULL);
    }
    s->ahci.control_regs.ghc &= ~HOST_CTL_IRQ_EN;
    ahci_uninit(&s->ahci);
    msi_uninit(dev);
    pcie_cap_exit(dev);
}

static const Property pcie_ahci_properties[] = {
    DEFINE_PROP_UINT16("board-vendor", PcieAHCIState, identity.vendor, 0),
    DEFINE_PROP_UINT16("board-device", PcieAHCIState, identity.device,
                       UINT16_MAX),
    DEFINE_PROP_UINT8("board-revision", PcieAHCIState, identity.revision, 0),
    DEFINE_PROP_UINT32("ports", PcieAHCIState, ports, 4),
};

static const VMStateDescription vmstate_pcie_ahci = {
    .name = TYPE_PCIE_AHCI,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, PcieAHCIState),
        VMSTATE_AHCI(ahci, PcieAHCIState),
        VMSTATE_END_OF_LIST()
    },
};

static void pcie_ahci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(klass);
    HotplugHandlerClass *hc = HOTPLUG_HANDLER_CLASS(klass);

    pc->realize = pcie_ahci_realize;
    pc->exit = pcie_ahci_exit;
    pc->vendor_id = PCI_VENDOR_ID_REDHAT;
    pc->device_id = 0x10fa; /* Local virtual controller, no physical model. */
    pc->revision = 1;
    pc->class_id = PCI_CLASS_STORAGE_SATA;
    dc->desc = "Virtual PCIe AHCI controller";
    device_class_set_props(dc, pcie_ahci_properties);
    dc->vmsd = &vmstate_pcie_ahci;
    device_class_set_legacy_reset(dc, pcie_ahci_reset);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    hc->plug = pcie_ahci_plug;
    hc->unplug = pcie_ahci_unplug;
}

static const TypeInfo pcie_ahci_info = {
    .name = TYPE_PCIE_AHCI,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(PcieAHCIState),
    .instance_init = pcie_ahci_init,
    .class_init = pcie_ahci_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { TYPE_HOTPLUG_HANDLER },
        { },
    },
};

static void pcie_ahci_register_types(void)
{
    type_register_static(&pcie_ahci_info);
}

type_init(pcie_ahci_register_types)
