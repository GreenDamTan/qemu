/*
 * USB4 fabric: emulated pre-OS (platform firmware) connection manager
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project from the USB4 Connection
 * Manager Guide 2.0 ("Guide") and the USB4 Specification 2.0 ("Spec").
 *
 * With preos-cm=on (docs/USB4-HOSTS.md) the platform firmware runs a
 * software CM before the OS, the way a USB4 BIOS does: it enumerates the
 * host router and every connected device router, bonds the lanes and
 * brings up a PCIe tunnel to each device router, then hands over without
 * cleaning up. The OS CM finds a configured fabric, no pending hot plug
 * events, and the endpoints already on the PCI bus (cold plugged).
 * With preos-usb3=on it also builds a USB3 tunnel to each device router
 * with a USB3 Gen X Upstream adapter (Guide 5.5.1), as a BIOS that boots
 * from USB behind a dock does; the OS CM finds it with the PCIe tunnel
 * (Guide 4.2, discovery of existing tunnels).
 *
 * Like the emulated ICM it programs the same router state a guest CM
 * writes, through the routers' own register semantics, so the tunnel
 * evaluator needs nothing special. Capabilities are found by walking the
 * capability chains, so it works on every host model.
 */

#include "qemu/osdep.h"
#include "usb4-fabric-int.h"
#include "trace.h"

static uint32_t rd(USB4Router *r, unsigned cs, unsigned adp, unsigned off)
{
    uint32_t v = 0;

    usb4_router_read(r, cs, adp, off, 1, &v);
    return v;
}

static void rmw(USB4Router *r, unsigned cs, unsigned adp, unsigned off,
                uint32_t clr, uint32_t set)
{
    uint32_t v = (rd(r, cs, adp, off) & ~clr) | set;

    usb4_router_write(r, cs, adp, off, 1, &v);
}

/* Adapter capability @id by walking the chain from ADP_CS_1 (8.2.2). */
static unsigned find_cap(USB4Router *r, unsigned adp, unsigned id)
{
    unsigned off = rd(r, USB4_CS_ADAPTER, adp, 1) & 0xff;

    for (unsigned n = 0; off && n < 16; n++) {
        uint32_t v = rd(r, USB4_CS_ADAPTER, adp, off);

        if (((v >> 8) & 0xff) == id) {
            return off;
        }
        off = v & 0xff;
    }
    return 0;
}

/*
 * Guide 5.2.1: one path entry, single read then single write. Priority 3
 * and IFC/EFC per segment for both kinds; weight 1 for PCIe (Table 5-2),
 * 2 for USB3 (Table 5-4, as Linux tunnel.c tb_usb3_init_path).
 */
static void program_path_w(USB4Router *r, unsigned adp, unsigned hop,
                           unsigned out_adp, unsigned out_hop,
                           unsigned credits, bool lane_ingress,
                           unsigned weight)
{
    uint32_t e[2];

    usb4_router_read(r, USB4_CS_PATH, adp, 2 * hop, 2, e);
    e[0] = (e[0] & ~(0x7fu | 0x3fu << 11 | 0x7fu << 17)) | out_hop |
           (out_adp << 11) | (1u << 31);
    if (lane_ingress) {
        e[0] |= credits << 17;
    }
    e[1] = (e[1] & ~0x0f000f0fu) | weight | (3 << 8) |
           (lane_ingress ? (1u << 24) : (1u << 25 | 1u << 27));
    usb4_router_write(r, USB4_CS_PATH, adp, 2 * hop, 2, e);
}

static void program_path(USB4Router *r, unsigned adp, unsigned hop,
                         unsigned out_adp, unsigned out_hop, unsigned credits,
                         bool lane_ingress)
{
    program_path_w(r, adp, hop, out_adp, out_hop, credits, lane_ingress, 1);
}

/* Guide 3.2.1 step 4: one write of ROUTER_CS_1-4. */
static void enumerate(USB4Router *r, uint64_t route, unsigned depth)
{
    uint32_t v[4];

    usb4_router_read(r, USB4_CS_ROUTER, 0, 1, 4, v);
    v[0] = (v[0] & ~(7u << 20)) | (depth << 20);
    v[1] = (uint32_t)route;
    v[2] = (uint32_t)(route >> 32) | (1u << 31);
    v[3] = (v[3] & ~0xff00u) | (0x10 << 8);      /* CMUV 1.0 */
    usb4_router_write(r, USB4_CS_ROUTER, 0, 1, 4, v);
}

static void bond(USB4Router *p, USB4Port *dfp, USB4Router *d)
{
    USB4Port *ufp = d->up_port;

    /* Guide 7.1: Target Link Width x2 on all four lanes, then LB */
    for (unsigned l = 0; l < 2; l++) {
        unsigned pl = find_cap(p, dfp->lane[l]->num, USB4_CAP_LANE);
        unsigned dl = find_cap(d, ufp->lane[l]->num, USB4_CAP_LANE);

        if (!pl || !dl) {
            return;
        }
        rmw(p, USB4_CS_ADAPTER, dfp->lane[l]->num, pl + 1, 3u << 4, 3u << 4);
        rmw(d, USB4_CS_ADAPTER, ufp->lane[l]->num, dl + 1, 3u << 4, 3u << 4);
    }
    rmw(p, USB4_CS_ADAPTER, dfp->lane[0]->num,
        find_cap(p, dfp->lane[0]->num, USB4_CAP_LANE) + 1, 0, 1u << 15);
}

/* Guide 5.3.1: PCIe tunnel from @p's PCIe Down adapter of @dfp to @d. */
static void pcie_tunnel(USB4Router *p, USB4Port *dfp, USB4Router *d)
{
    USB4Adapter *pd = usb4_router_find_kind(p, USB4_ADP_PCIE_DOWN,
                                            dfp->index);
    USB4Adapter *pu = usb4_router_find_kind(d, USB4_ADP_PCIE_UP, 1);
    unsigned pl = dfp->lane[0]->num, ul = d->up_port->lane[0]->num;
    unsigned cap;

    if (!pd || !pu) {
        return;
    }
    program_path(p, pd->num, 8, pl, 8, 0, false);
    program_path(d, ul, 8, pu->num, 8, 32, true);
    program_path(d, pu->num, 8, ul, 9, 0, false);
    program_path(p, pl, 9, pd->num, 8, 32, true);
    cap = find_cap(d, pu->num, USB4_CAP_PROTO);
    if (cap) {
        rmw(d, USB4_CS_ADAPTER, pu->num, cap, 0, 1u << 31);
    }
    cap = find_cap(p, pd->num, USB4_CAP_PROTO);
    if (cap) {
        rmw(p, USB4_CS_ADAPTER, pd->num, cap, 0, 1u << 31);
    }
}

/*
 * Guide 5.5.1: USB3 tunnel from @p's USB3 Gen X Down adapter of @dfp to
 * @d's USB3 Gen X Up adapter. Bandwidth first (Spec Table 8-14, on the
 * Downstream adapter: Connection Manager Request, Host Controller Ack,
 * scale 0 and 9000 Mb/s each way, which is 275 units of 512 bytes per
 * 125 us, request cleared), then HopID 8 paths both ways with HopIDs 10
 * (down) and 11 (up) on the link, next to the PCIe tunnel's 8 and 9, then
 * Path Enable with Valid on the Down adapter and then the Up adapter.
 */
static void usb3_tunnel(USB4Router *p, USB4Port *dfp, USB4Router *d)
{
    USB4Adapter *ud = usb4_router_find_kind(p, USB4_ADP_USB3_DOWN,
                                            dfp->index);
    USB4Adapter *uu = usb4_router_find_kind(d, USB4_ADP_USB3_UP, 1);
    unsigned pl = dfp->lane[0]->num, ul = d->up_port->lane[0]->num;
    unsigned cd, cu;

    if (!ud || !uu) {
        return;
    }
    cd = find_cap(p, ud->num, USB4_CAP_PROTO);
    cu = find_cap(d, uu->num, USB4_CAP_PROTO);
    if (!cd || !cu) {
        return;
    }
    rmw(p, USB4_CS_ADAPTER, ud->num, cd + 2, 0, 1u << 31);      /* CMR */
    rmw(p, USB4_CS_ADAPTER, ud->num, cd + 3, 0x3f, 0);          /* scale */
    rmw(p, USB4_CS_ADAPTER, ud->num, cd + 2, 0xffffff,
        275 | (275u << 12));
    rmw(p, USB4_CS_ADAPTER, ud->num, cd + 2, 1u << 31, 0);
    program_path_w(p, ud->num, 8, pl, 10, 0, false, 2);
    program_path_w(d, ul, 10, uu->num, 8, 16, true, 2);
    program_path_w(d, uu->num, 8, ul, 11, 0, false, 2);
    program_path_w(p, pl, 11, ud->num, 8, 16, true, 2);
    rmw(p, USB4_CS_ADAPTER, ud->num, cd, 0, 3u << 30);          /* PE, V */
    rmw(d, USB4_CS_ADAPTER, uu->num, cu, 0, 3u << 30);
}

static void bring_up(USB4Router *p, USB4Port *dfp)
{
    USB4Router *d;
    uint64_t route;
    unsigned depth;

    if (!dfp->partner || !usb4_port_link_up(dfp) ||
        dfp->partner->router->dialect != USB4_DIALECT_USB4) {
        return;
    }
    d = dfp->partner->router;
    depth = usb4_router_depth(p) + 1;
    route = usb4_router_topology(p) |
            ((uint64_t)dfp->lane[0]->num << (8 * (depth - 1)));

    /* Guide 3.2.1: clear Lock on the DFP lane adapter, enumerate */
    rmw(p, USB4_CS_ADAPTER, dfp->lane[0]->num, 4, 1u << 31, 0);
    enumerate(d, route, depth);
    /*
     * Guide 3.2.3: PCIe tunneling on (and USB3 tunneling, with
     * preos-usb3), then Configuration Valid
     */
    rmw(d, USB4_CS_ROUTER, 0, 5, 0, 1u << 24 |
        (p->fabric->cfg.preos_usb3 ? 1u << 25 : 0));
    rmw(d, USB4_CS_ROUTER, 0, 5, 0, 1u << 31);
    bond(p, dfp, d);
    pcie_tunnel(p, dfp, d);
    if (p->fabric->cfg.preos_usb3) {
        usb3_tunnel(p, dfp, d);
    }
    trace_usb4_preos_router(route, depth);
    for (unsigned i = 1; i < d->nports; i++) {
        bring_up(d, &d->ports[i]);
    }
}

void usb4_fabric_preos_cm(USB4Fabric *f)
{
    USB4Router *hr = f->hr;

    if (!f->cfg.preos_cm || hr->dialect != USB4_DIALECT_USB4) {
        return;
    }
    trace_usb4_preos_start(f->ndr);
    enumerate(hr, 0, 0);
    for (unsigned i = 0; i < hr->nports; i++) {
        bring_up(hr, &hr->ports[i]);
    }
    /*
     * The firmware consumed (acknowledged) every hot plug event it caused;
     * nothing is left pending for the OS (Spec 6.8).
     */
    usb4_fabric_host_reset(f);
}
