/*
 * USB4 PCIe tunnel evaluator
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. A pure function of the
 * normalised fabric state, identical for both host profiles
 * (docs/ARCHITECTURE.md section 4.3, Guide 5.2 and 5.3).
 */
#include "qemu/osdep.h"
#include "usb4-internal.h"

USB4TunnelState usb4_tunnel_evaluate(const USB4TunnelInputs *in)
{
    /* 1. The device router is attached and its lanes report link up. */
    if (!in->device_attached || !in->lanes_up) {
        return USB4_TUNNEL_DOWN;
    }
    /* 2. Both routers are ready_for_pcie (Spec Table 8-3 CV/PTO/CR). */
    if (!in->host_ready_for_pcie || !in->device_ready_for_pcie) {
        return USB4_TUNNEL_DOWN;
    }
    /* 3. A valid path in each direction through every hop (Guide 5.3.1). */
    if (!in->path_down_valid || !in->path_up_valid) {
        return USB4_TUNNEL_DOWN;
    }
    /* 4. Path Enable on both PCIe adapters (ADP_PCIE_CS_0.PE). */
    if (!in->host_pcie_enabled || !in->dev_pcie_enabled) {
        return USB4_TUNNEL_DOWN;
    }
    /*
     * 4a. Daisy chain: the parent device router's own tunnel is up, so
     * its PCIe switch and the PCIe Downstream adapter behind it exist.
     */
    if (!in->upstream_tunnel_up) {
        return USB4_TUNNEL_DOWN;
    }
    /* 5. LTSSM leaves Detect: reported by the fabric once 1-4 hold. */
    return USB4_TUNNEL_UP;
}
