/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_PCI_BOARD_IDENTITY_H
#define HW_PCI_BOARD_IDENTITY_H

#include "hw/core/qdev-properties.h"
#include "hw/pci/pci_device.h"

/* Per instance, never modify the shared PCI class of another board port. */
typedef struct BoardPCIIdentity {
    uint16_t vendor;
    uint16_t device;
    uint8_t revision;
} BoardPCIIdentity;

#define DEFINE_BOARD_PCI_IDENTITY(type) \
    DEFINE_PROP_UINT16("board-vendor", type, identity.vendor, 0), \
    DEFINE_PROP_UINT16("board-device", type, identity.device, UINT16_MAX), \
    DEFINE_PROP_UINT8("board-revision", type, identity.revision, 0)

static inline void board_pci_identity(PCIDevice *dev, const BoardPCIIdentity *id)
{
    if (id->vendor) {
        pci_config_set_vendor_id(dev->config, id->vendor);
    }
    if (id->device == UINT16_MAX) {
        return;
    }
    pci_config_set_device_id(dev->config, id->device);
    dev->config[PCI_REVISION_ID] = id->revision;
}
#endif
