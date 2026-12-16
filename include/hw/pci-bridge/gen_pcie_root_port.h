/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Generic PCI Express Root Port emulation
 *
 * Copyright (C) 2017 Red Hat Inc
 *
 * Authors:
 *   Marcel Apfelbaum <marcel@redhat.com>
 */

#ifndef HW_PCI_BRIDGE_GEN_PCIE_ROOT_PORT_H
#define HW_PCI_BRIDGE_GEN_PCIE_ROOT_PORT_H

#include "hw/pci/pcie_port.h"
#include "hw/pci/board-identity.h"
#include "qom/object.h"

#define TYPE_GEN_PCIE_ROOT_PORT                "pcie-root-port"
OBJECT_DECLARE_SIMPLE_TYPE(GenPCIERootPort, GEN_PCIE_ROOT_PORT)

struct GenPCIERootPort {
    /*< private >*/
    PCIESlot parent_obj;
    /*< public >*/

    /* additional resources to reserve */
    PCIResReserve res_reserve;
    BoardPCIIdentity identity;
};

#endif
