/*
 * USB4 fabric - USB3 Gen X tunnel evaluation
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project from the USB4
 * Connection Manager Guide 2.0 ("Guide") section 5.5 and the USB4
 * Specification 2.0 ("Spec") Table 8-14 and section 9.1.2.
 *
 * Each device router's USB3 tunnel runs from the USB3 Gen X Down adapter
 * its parent router (host, or a device router in a daisy chain) pairs
 * with the port the router hangs off, to its own USB3 Gen X Up adapter.
 * It is up when the conditions the PCIe tunnel evaluator checks hold for
 * that pair (usb4_tunnel_evaluate()):
 *
 *  1. router connected to the host, lane 0 of its upstream link in CL0;
 *  2. parent ready (host router: enumerated; device router: as below);
 *     the router itself Configuration Valid, Configuration Ready and
 *     USB3 Tunneling On (ROUTER_CS_5.UTO, Guide 3.2.3: "must set USB3
 *     Tunneling");
 *  3. HopID 8 paths both ways with buffers at each lane ingress (Guide
 *     5.5.1 steps 2-3, Table 5-4);
 *  4. ADP_USB3_GX_CS_0.Path Enable on both adapters (Guide 5.5.1 steps
 *     4-5; teardown clears it first, Guide 5.5.2);
 *  5. in a daisy chain, the parent's own USB3 tunnel is up (its internal
 *     USB3 hub is reachable).
 *
 * The fabric evaluates it together with the PCIe tunnel
 * (usb4_fabric_reevaluate()).
 * Transitions are reported to the device router object
 * (usb4_device_usb3_tunnel()), which attaches or detaches the QEMU USB
 * devices behind the enclosure from a bottom half.
 */
#include "qemu/osdep.h"
#include "usb4-fabric-int.h"
#include "trace.h"

/* CV, CR and UTO set: the router may carry a USB3 tunnel. */
static bool usb3_ready(USB4Router *r)
{
    return usb4_router_enumerated(r) &&
           (r->cs[5] & (1u << 31)) &&          /* CV */
           (r->cs[5] & (1u << 25)) &&          /* UTO */
           (r->cs[6] & (1u << 25));            /* CR */
}

void usb4_fabric_usb3_inputs(USB4Router *r, USB4TunnelInputs *in,
                             const char **why_down, const char **why_up)
{
    USB4Port *dfp = r->up_port->partner;
    USB4Router *pr = dfp ? dfp->router : NULL;
    USB4Adapter *pdown = pr ? usb4_router_find_kind(pr, USB4_ADP_USB3_DOWN,
                                                    dfp->index) : NULL;
    USB4Adapter *dup = usb4_router_find_kind(r, USB4_ADP_USB3_UP, 1);

    memset(in, 0, sizeof(*in));
    *why_down = *why_up = "not connected";
    in->device_attached = usb4_fabric_router_connected(r);
    in->lanes_up = usb4_lane_up(r->up_port->lane[0]);
    in->device_ready_for_pcie = usb3_ready(r);
    in->dev_pcie_enabled = dup && (dup->cs[USB4_ADP_CAP_USB3] & (1u << 31));
    if (!pr) {
        return;
    }
    in->host_ready_for_pcie = pr->is_host ? usb4_router_enumerated(pr)
                                          : usb3_ready(pr);
    in->host_pcie_enabled = pdown &&
        (pdown->cs[USB4_ADP_CAP_USB3] & (1u << 31));
    in->upstream_tunnel_up = pr->is_host ||
                             pr->usb3.state == USB4_TUNNEL_UP;
    if (!dup) {
        *why_down = *why_up = "device router has no USB3 Up adapter";
    } else if (pdown) {
        *why_down = usb4_fabric_hop8_path_check(pr, pdown, dup);
        *why_up = usb4_fabric_hop8_path_check(r, dup, pdown);
        in->path_down_valid = !*why_down;
        in->path_up_valid = !*why_up;
    }
}
