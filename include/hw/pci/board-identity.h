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

static inline void board_pci_identity(PCIDevice *dev,
                                      const BoardPCIIdentity *id)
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
