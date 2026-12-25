/*
 * USB4 router model: Router, Adapter and Path configuration spaces,
 * Router Operations and USB4 Port sideband (Port Operations)
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project from the USB4
 * Specification 2.0 ("Spec") chapter 8 and section 4.1.1.3, and the USB4
 * Connection Manager Guide 2.0 ("Guide"). Register layouts were
 * cross-checked against tbtools registers.json (MIT).
 *
 * Storage model: every supported dword is stored. A write merges the
 * writable bits given by reg_mask() into the stored value; registers
 * with no known definition inside the supported range are stored as
 * written and traced as unhandled, so read-back always works. Live
 * state (adapter state, link width, LTSSM, cable bits, TMU time) is
 * overlaid on read.
 */
#include "qemu/osdep.h"
#include "usb4-fabric-int.h"
#include "trace.h"

/* ------------------------------------------------------------------ */
/* Layout                                                               */
/* ------------------------------------------------------------------ */

/*
 * Router layouts. This is the single place that decides adapter
 * numbering; change it here to try a different layout.
 *
 * Host router with N USB4 ports (generic profile):
 *   0                control adapter (no config space)
 *   2p-1, 2p         lane 0 / lane 1 adapters of USB4 port p (1..N)
 *   2N+1             host interface adapter (Upstream Adapter)
 *   2N+1+p           PCIe Downstream adapter paired with USB4 port p
 *   3N+1+p           USB3 Gen X Downstream adapter paired with port p
 * USB4 ports and PCIe adapters are ordered in pairs in increasing
 * adapter numbers (Guide 3.2.2), so the CM maps PCIe down adapter p to
 * USB4 port p, and likewise USB3 down adapter p. Only port 1's PCIe
 * adapter is backed by a tunnel port. The USB3 adapters exist because the
 * Windows CM rejects a host router without one USB3 Gen X Downstream
 * adapter per USB4 port (observed: "Unexpected number of USB3 down
 * adapters" assertion, PcieUsbSegmentManager::ValidateAdapters). What
 * sits behind them is QEMU USB devices on a qemu-xhci, named on the
 * device router (usb3-dev) and attached while its USB3 tunnel is up
 * (usb4-usb3.c); no xHCI register reflects the tunnel.
 *
 * Device router with D downstream USB4 ports (D = 0 for a plain
 * enclosure, D >= 1 for a daisy-chainable one):
 *   0                control adapter
 *   1, 2             lane 0 / lane 1 of the Upstream Facing Port
 *                    (adapter 1 is the Upstream Adapter, Spec 5.2.1)
 *   2k+1, 2k+2       lane 0 / lane 1 of downstream USB4 port k (1..D)
 *   2D+3             PCIe Upstream adapter (lowest PCIe adapter, 5.2.1)
 *   2D+4             USB3 Gen X Upstream adapter (lowest USB3 adapter)
 *   2D+4+k           PCIe Downstream adapter paired with downstream
 *                    port k
 *   3D+4+k           USB3 Gen X Downstream adapter paired with
 *                    downstream port k
 * USB4 ports and PCIe adapters pair in increasing adapter numbers (Spec
 * 5.2.3): the UFP with the PCIe Upstream adapter, downstream port k with
 * the k-th PCIe Downstream adapter. As on the host router, the Windows
 * CM rejects a router whose USB3 Gen X Downstream adapters do not match
 * its downstream USB4 ports (observed with a daisy-chainable device:
 * "Unexpected number of USB3 down adapters", and "No Usb3 Up adapter
 * found on device router with Usb3 Down adapters present"), so each
 * downstream port gets one; nothing sits behind them. Internally the
 * UFP is ports[0] (index 1) and downstream port k is ports[k] (index
 * k + 1).
 */
static void layout_host(USB4Router *r, unsigned nports)
{
    unsigned p;

    r->nports = nports;
    for (p = 1; p <= nports; p++) {
        USB4Port *port = &r->ports[p - 1];

        port->index = p;
        port->dfp = true;
        for (int l = 0; l < 2; l++) {
            USB4Adapter *a = &r->adp[2 * p - 1 + l];
            a->kind = USB4_ADP_LANE;
            a->lane = l;
            a->port = port;
            a->max_hop = USB4_LANE_MAX_HOPID;
            port->lane[l] = a;
        }
    }
    r->upstream_adapter = 2 * nports + 1;
    r->adp[r->upstream_adapter].kind = USB4_ADP_HI;
    r->adp[r->upstream_adapter].max_hop = USB4_HOST_IF_TOTAL_PATHS - 1;
    for (p = 1; p <= nports; p++) {
        USB4Adapter *a = &r->adp[2 * nports + 1 + p];
        a->kind = USB4_ADP_PCIE_DOWN;
        a->usb4_port = p;
        a->max_hop = USB4_PCIE_MAX_HOPID;
    }
    for (p = 1; p <= nports; p++) {
        USB4Adapter *a = &r->adp[3 * nports + 1 + p];
        a->kind = USB4_ADP_USB3_DOWN;
        a->usb4_port = p;
        a->max_hop = USB4_USB3_MAX_HOPID;
    }
    r->max_adapter = 4 * nports + 1;
}

static void layout_device(USB4Router *r, unsigned ndfp)
{
    unsigned p, up;

    r->nports = 1 + ndfp;
    r->ndfp = ndfp;
    for (p = 1; p <= r->nports; p++) {
        USB4Port *port = &r->ports[p - 1];

        port->index = p;
        port->dfp = p > 1;
        for (int l = 0; l < 2; l++) {
            USB4Adapter *a = &r->adp[2 * p - 1 + l];
            a->kind = USB4_ADP_LANE;
            a->lane = l;
            a->port = port;
            a->max_hop = USB4_LANE_MAX_HOPID;
            port->lane[l] = a;
        }
    }
    r->up_port = &r->ports[0];
    r->upstream_adapter = 1;
    up = 2 * r->nports + 1;
    r->adp[up].kind = USB4_ADP_PCIE_UP;
    r->adp[up].usb4_port = 1;
    r->adp[up].max_hop = USB4_PCIE_MAX_HOPID;
    r->adp[up + 1].kind = USB4_ADP_USB3_UP;
    r->adp[up + 1].usb4_port = 1;
    r->adp[up + 1].max_hop = USB4_USB3_MAX_HOPID;
    for (p = 2; p <= r->nports; p++) {
        USB4Adapter *a = &r->adp[up + p];
        a->kind = USB4_ADP_PCIE_DOWN;
        a->usb4_port = p;
        a->max_hop = USB4_PCIE_MAX_HOPID;
    }
    for (p = 2; p <= r->nports; p++) {
        USB4Adapter *a = &r->adp[up + ndfp + p];
        a->kind = USB4_ADP_USB3_DOWN;
        a->usb4_port = p;
        a->max_hop = USB4_USB3_MAX_HOPID;
    }
    r->max_adapter = up + 1 + 2 * ndfp;
}

/*
 * Buffer figures (vendor defined). Reported by Buffer Allocation
 * Request (Spec 8.3.1.3.4) and ADP_CS_4.Total Buffers.
 */
#define USB4_TOTAL_BUFFERS   120
#define USB4_PATH0_CREDITS   7
#define USB4_BA_USB3         32
#define USB4_BA_DP_AUX       1
#define USB4_BA_DP_MAIN      18
#define USB4_BA_PCIE         32
#define USB4_BA_HI           14

/* ------------------------------------------------------------------ */
/* Reset values                                                         */
/* ------------------------------------------------------------------ */

static uint64_t rt_route(USB4Router *r)
{
    return usb4_router_topology(r);
}

static void sb_init(USB4Router *r, USB4Port *p)
{
    static const struct { uint8_t reg, size; bool ro; } defs[] = {
        { 0, 4, true },   /* Vendor ID */
        { 1, 4, true },   /* Product ID */
        { 5, 4, false },  /* Debug Configuration */
        { 6, 54, false }, /* Debug */
        { 7, 4, false },  /* LRD Tuning */
        { 8, 4, false },  /* Opcode */
        { 9, 4, false },  /* Metadata */
        { 12, 3, false }, /* Link Configuration */
        { 13, 4, false }, /* Gen 2/3 TxFFE */
        { 14, 4, false }, /* Gen 4 TxFFE */
        { 15, 4, true },  /* Sideband Channel Version */
        { 18, 64, false },/* Data */
    };

    memset(p->sb, 0, sizeof(p->sb));
    for (unsigned i = 0; i < ARRAY_SIZE(defs); i++) {
        p->sb[defs[i].reg].size = defs[i].size;
        p->sb[defs[i].reg].ro = defs[i].ro;
    }
    /* Spec Table 4-20: same values as Router Configuration Space. */
    p->sb[0].data[0] = r->vendor_id & 0xff;
    p->sb[0].data[1] = r->vendor_id >> 8;
    p->sb[1].data[0] = r->product_id & 0xff;
    p->sb[1].data[1] = r->product_id >> 8;
    p->sb[15].data[0] = 1;
}

static void adapter_reset(USB4Router *r, USB4Adapter *a)
{
    uint32_t *cs = a->cs;
    bool lane0;

    memset(cs, 0, sizeof(a->cs));
    if (a->path) {
        memset(a->path, 0, 8 * (a->max_hop + 1));
    }
    a->reported_plugged = false;
    if (a->kind == USB4_ADP_NONE) {
        return;
    }

    /* ADP_CS_2 Adapter Type (Spec Table 8-9, 8-10), bits 31:24 = 01h. */
    switch (a->kind) {
    case USB4_ADP_LANE:
        cs[2] = 0x01000001;
        break;
    case USB4_ADP_HI:
        cs[2] = 0x01000002;
        break;
    case USB4_ADP_PCIE_DOWN:
        cs[2] = 0x01100101;
        break;
    case USB4_ADP_PCIE_UP:
        cs[2] = 0x01100102;
        break;
    case USB4_ADP_USB3_DOWN:
        cs[2] = 0x01200101;
        break;
    case USB4_ADP_USB3_UP:
        cs[2] = 0x01200102;
        break;
    case USB4_ADP_DP_IN:
    case USB4_ADP_DP_OUT:
        cs[2] = a->kind == USB4_ADP_DP_IN ? 0x010e0101 : 0x010e0102;
        cs[1] = 0x10;
        cs[0x10] = USB4_CAP_PROTO << 8;
        /* Two HBR lanes, DPCD 1.4, enough for the fixed 1080p monitor. */
        cs[0x14] = 0x1141;
        cs[0x17] = 0x80001141;
        if (a->kind == USB4_ADP_DP_OUT && r->phys_depth == 1 &&
            r->phys_route == 2 * r->fabric->cfg.display_port - 1) {
            cs[0x12] |= 1u << 6;
        }
        break;
    default:
        break;
    }
    cs[3] = (uint32_t)a->num << 20;
    /* ADP_CS_5 Max Input / Output HopID */
    cs[5] = a->max_hop | ((uint32_t)a->max_hop << 11);

    switch (a->kind) {
    case USB4_ADP_LANE:
        lane0 = a->lane == 0;
        cs[1] = USB4_ADP_CAP_LANE;
        cs[4] = (uint32_t)USB4_TOTAL_BUFFERS << 20;
        if (a->port->dfp) {
            /* Lock set on reset and after disconnect, Spec 6.7, 8-9 */
            cs[4] |= 1u << 31;
        }
        /* Gen 2 + Gen 3, x1 + x2. Model CLx negotiation on USB4 links. */
        cs[USB4_ADP_CAP_LANE] = USB4_ADP_CAP_TMU | (USB4_CAP_LANE << 8) |
                                0x000c0000 | 0x00300000;
        if (r->dialect != USB4_DIALECT_TB3 && !r->adl && !r->asm2464 &&
            !r->asm4242) {
            cs[USB4_ADP_CAP_LANE] |= 7u << 26; /* CL0s, CL1, CL2 */
        }
        /*
         * LANE_ADP_CS_1: Target Link Speed Gen 3, Target Link Width
         * two single lanes (01b), PM Secondary 1b (Table 8-12).
         */
        cs[USB4_ADP_CAP_LANE + 1] = 0xc | (1 << 4) | (1u << 30);
        /* TMU_ADP_CS_0..9 (Table 8-11); TimeToWire 10 ns * 2^16 */
        cs[USB4_ADP_CAP_TMU] = (lane0 ? USB4_ADP_CAP_PORT : 0) |
                               (USB4_CAP_TMU << 8);
        cs[USB4_ADP_CAP_TMU + 1] = 10 << 16;
        cs[USB4_ADP_CAP_TMU + 2] = 10 << 16;
        if (lane0) {
            /* USB4 Port Capability (Table 8-13): RS2 = RS3 = 1b */
            cs[USB4_ADP_CAP_PORT] = USB4_CAP_PORT << 8;
            cs[USB4_ADP_CAP_PORT + 19] = 0x6;
        }
        break;
    case USB4_ADP_PCIE_DOWN:
    case USB4_ADP_PCIE_UP:
        cs[1] = USB4_ADP_CAP_PCIE;
        cs[USB4_ADP_CAP_PCIE] = USB4_CAP_PROTO << 8;
        break;
    case USB4_ADP_USB3_DOWN:
    case USB4_ADP_USB3_UP:
        /*
         * ADP_USB3_GX_CS_0..4 (Table 8-14): Max Supported Link Rate
         * 20 Gbps, no link valid. ULV, Actual Link Rate and PLS are
         * overlaid on read from the USB3 tunnel state (Spec 9.1.2).
         */
        cs[1] = USB4_ADP_CAP_USB3;
        cs[USB4_ADP_CAP_USB3] = USB4_CAP_PROTO << 8;
        cs[USB4_ADP_CAP_USB3 + 4] = 1u << 12;
        break;
    case USB4_ADP_HI:
    default:
        break;
    }

    /* Path 0 entry: Path Credits Allocated (Table 8-21, minimum 2) */
    if (a->kind == USB4_ADP_LANE || a->kind == USB4_ADP_HI) {
        a->path[0] = (uint32_t)USB4_PATH0_CREDITS << 17;
    }
}

void usb4_router_reset(USB4Router *r)
{
    uint32_t *cs = r->cs;
    uint32_t keep[USB4_MAX_ADAPTERS][2];
    unsigned i;

    if (r->dialect == USB4_DIALECT_TB3) {
        usb4_router_tb3_reset(r);
        return;
    }

    /*
     * Spec 6.10: Target Link Speed and RS-FEC requests survive a Host
     * Router reset.
     */
    for (i = 0; i <= r->max_adapter; i++) {
        keep[i][0] = r->adp[i].cs[USB4_ADP_CAP_LANE + 1] & 0xf;
        keep[i][1] = r->adp[i].cs[USB4_ADP_CAP_PORT + 19] & 0x6;
    }

    memset(cs, 0, sizeof(r->cs));
    cs[0] = r->vendor_id | ((uint32_t)r->product_id << 16);
    cs[1] = USB4_RTR_CAP_TMU | ((uint32_t)r->upstream_adapter << 8) |
            ((uint32_t)r->max_adapter << 14) | (1u << 24);
    /* ROUTER_CS_4: Notification Timeout 0Ah, USB4 Version 1.0 */
    cs[4] = 0x0a | ((uint32_t)USB4_VERSION_1_0 << 24);
    cs[7] = r->uuid >> 32;
    cs[8] = (uint32_t)r->uuid;
    /*
     * TMU Router Configuration Capability (Table 8-4): Freq Measurement
     * Window 800, uni-directional capable, avg constants 8.
     */
    cs[USB4_RTR_CAP_TMU] = (USB4_CAP_TMU << 8) | (800u << 16) | (1u << 30);
    cs[USB4_RTR_CAP_TMU + 15] = 8 | (8 << 6) | (8 << 12) | (8 << 18);
    if (r->is_host) {
        cs[USB4_RTR_CAP_TMU + 18] = 1u << 31;   /* no Inter-Domain time */
    }
    if (r->img) {
        usb4_router_img_router_image(r);
    }

    for (i = 0; i <= r->max_adapter; i++) {
        adapter_reset(r, &r->adp[i]);
        if (r->img) {
            usb4_router_img_adapter_image(r, &r->adp[i]);
            if (r->fabric->cfg.display_port && r->adp[i].kind == USB4_ADP_DP_IN) {
                /* Preserve the image's capability chain, attach a live receiver. */
                r->adp[i].cs[0x14] = 0x1141;
                r->adp[i].cs[0x17] = 0x80001141;
            }
        }
        if (r->asm4242) {
            usb4_router_asm_adapter_reset(r, &r->adp[i]);
        }
        if (r->is_host && r->adp[i].kind == USB4_ADP_LANE &&
            !(r->adl && !keep[i][0])) {
            /* intel-adl: before any CM write the captured values stand */
            r->adp[i].cs[USB4_ADP_CAP_LANE + 1] =
                (r->adp[i].cs[USB4_ADP_CAP_LANE + 1] & ~0xfu) | keep[i][0];
            if (r->adp[i].lane == 0) {
                r->adp[i].cs[USB4_ADP_CAP_PORT + 19] =
                    (r->adp[i].cs[USB4_ADP_CAP_PORT + 19] & ~0x6u) |
                    keep[i][1];
            }
        }
    }
    for (i = 0; i < r->nports; i++) {
        sb_init(r, &r->ports[i]);
        if (r->adl) {
            usb4_router_adl_sb_image(r, &r->ports[i]);
        }
        if (r->asm2464) {
            usb4_router_asm2464_sb_image(r, &r->ports[i]);
        }
        r->ports[i].sb_adapter = NULL;
        if (r->ports[i].sb_timer) {
            usb4_timer_del(r->ports[i].sb_timer);
        }
        r->ports[i].bonded = false;
        r->ports[i].bond_reported = false;
    }
    r->pcie_entry_index = 0;
    r->caps_enabled = 0;
    r->tmu_locked_time = 0;
    r->hpq_len = 0;
    r->hp_outstanding = false;
    if (r->hp_timer) {
        usb4_timer_del(r->hp_timer);
    }
    if (r->asm2464) {
        usb4_router_asm2464_reset(r);
    }
    trace_usb4_router_reset(rt_route(r), r->is_host);
}


static void port_sb_timer(void *opaque);
static void router_op(USB4Router *r);

static void router_op_timer(void *opaque)
{
    USB4Router *r = opaque;

    if (r->cs[26] & (1u << 31)) {
        router_op(r);
    }
}

USB4Router *usb4_router_new(USB4Fabric *f, bool is_host, unsigned nports,
                            USB4Device *dev)
{
    USB4Router *r = g_new0(USB4Router, 1);
    unsigned i;

    r->fabric = f;
    r->is_host = is_host;
    r->dev = dev;
    if (is_host && f->cfg.host_model == USB4_HOST_MODEL_INTEL_ADL) {
        usb4_router_adl_layout(r, f->cfg.host_domain);
    } else if (is_host && f->cfg.host_model == USB4_HOST_MODEL_ASM4242) {
        usb4_router_asm_layout(r, &f->cfg.asm4242);
    } else if (is_host) {
        layout_host(r, nports);
    } else if (dev && usb4_device_model(dev) == USB4_DEVICE_MODEL_ASM2464) {
        usb4_router_asm2464_layout(r);
    } else {
        layout_device(r, MIN(nports, USB4_MAX_PORTS - 1));
    }
    if (f->cfg.display_port && !r->adl && !r->asm4242 && !r->asm2464 &&
        (is_host || (dev && usb4_device_dock(dev))) &&
        r->max_adapter + 1 < USB4_MAX_ADAPTERS) {
        USB4Adapter *dp = &r->adp[++r->max_adapter];

        dp->kind = is_host ? USB4_ADP_DP_IN : USB4_ADP_DP_OUT;
        dp->max_hop = 9;
    }
    for (i = 0; i < r->nports; i++) {
        r->ports[i].router = r;
        if (r->sb_delay) {
            r->ports[i].sb_timer = usb4_timer_new(port_sb_timer, &r->ports[i]);
        }
    }
    for (i = 0; i <= r->max_adapter; i++) {
        USB4Adapter *a = &r->adp[i];
        a->num = i;
        if (i > 0 && a->kind != USB4_ADP_NONE) {
            a->path = g_new0(uint32_t, 2 * (a->max_hop + 1));
        }
    }
    r->hp_timer = usb4_timer_new(usb4_fabric_hp_timer, r);
    if (r->adl) {
        r->op_timer = usb4_timer_new(router_op_timer, r);
    }
    return r;
}

void usb4_router_free(USB4Router *r)
{
    if (!r) {
        return;
    }
    if (r->img) {
        usb4_router_img_free(r);
    }
    for (unsigned i = 0; i < r->nports; i++) {
        usb4_timer_free(r->ports[i].sb_timer);
        g_free(r->ports[i].rt_active);
        g_free(r->ports[i].rt_staged);
    }
    for (unsigned i = 0; i < USB4_MAX_ADAPTERS; i++) {
        g_free(r->adp[i].path);
    }
    usb4_timer_free(r->op_timer);
    usb4_timer_free(r->rr_timer);
    usb4_timer_free(r->link_timer);
    usb4_timer_free(r->hp_timer);
    g_free(r->drom);
    g_free(r);
}

/* ------------------------------------------------------------------ */
/* State helpers                                                        */
/* ------------------------------------------------------------------ */

uint64_t usb4_router_topology(USB4Router *r)
{
    return (((uint64_t)(r->cs[3] & 0xffffff)) << 32) | r->cs[2];
}

bool usb4_router_enumerated(USB4Router *r)
{
    return r->cs[3] & (1u << 31);
}

unsigned usb4_router_depth(USB4Router *r)
{
    return (r->cs[1] >> 20) & 7;
}

/* docs/ARCHITECTURE.md 4.3: ready_for_pcie, Spec Table 8-3. */
bool usb4_router_ready_for_pcie(USB4Router *r)
{
    if (!usb4_router_enumerated(r)) {
        return false;
    }
    if (r->is_host || r->dialect == USB4_DIALECT_TB3) {
        /*
         * CV, CR and PTO do not apply to a host router. A tb3 router has
         * no Configuration Valid handshake (docs/ICM-PROTOCOL.md R21).
         */
        return true;
    }
    return (r->cs[5] & (1u << 31)) &&          /* CV */
           (r->cs[5] & (1u << 24)) &&          /* PTO */
           (r->cs[6] & (1u << 25));            /* CR */
}

USB4Adapter *usb4_router_adapter(USB4Router *r, unsigned num)
{
    if (num == 0 || num > r->max_adapter ||
        r->adp[num].kind == USB4_ADP_NONE) {
        return NULL;
    }
    return &r->adp[num];
}

USB4Adapter *usb4_router_find_kind(USB4Router *r, USB4AdpKind kind,
                                   unsigned usb4_port)
{
    for (unsigned i = 1; i <= r->max_adapter; i++) {
        if (r->adp[i].kind == kind && r->adp[i].usb4_port == usb4_port) {
            return &r->adp[i];
        }
    }
    return NULL;
}

static bool lane_disabled(USB4Adapter *a)
{
    if (a && a->port && a->port->router->dialect == USB4_DIALECT_TB3) {
        return false;   /* no lane disable in the tb3 dialect model */
    }
    return a && (a->cs[USB4_ADP_CAP_LANE + 1] & (1u << 14));
}

bool usb4_link_gen2(USB4Port *p)
{
    return p->gen2_only || (p->partner && p->partner->gen2_only);
}

bool usb4_link_single(USB4Port *p)
{
    return p->single_lane || (p->partner && p->partner->single_lane);
}

/*
 * Physical link of a USB4 port: cable present, no Downstream Port Reset
 * and lane 0 enabled on both sides (Spec 4.4.5, 4.4.6, 6.9). A device
 * router keeps its downstream lane adapters in CLd while its Upstream
 * Facing Port is disconnected (Spec 6.3.1), so a link below a device
 * router also needs that router's upstream link.
 */
bool usb4_port_link_up(USB4Port *p)
{
    USB4Port *q = p->partner;
    USB4Port *dfp;

    if (p->link_fault || (q && q->link_fault)) {
        return false;
    }

    if (p->peer) {
        return p->peer_connected && !p->dpr && !p->link_hold &&
               !p->usb_mode && !lane_disabled(p->lane[0]);
    }
    if (!q || p->dpr || q->dpr || p->link_hold || q->link_hold ||
        p->usb_mode || q->usb_mode) {
        return false;
    }
    if (lane_disabled(p->lane[0]) || lane_disabled(q->lane[0])) {
        return false;
    }
    dfp = p->dfp ? p : q;
    return dfp->router->is_host || usb4_port_link_up(dfp->router->up_port);
}

bool usb4_lane_up(USB4Adapter *a)
{
    USB4Port *p = a->port;

    if (a->kind != USB4_ADP_LANE || !usb4_port_link_up(p)) {
        return false;
    }
    if (a->lane == 0) {
        return true;
    }
    if (usb4_link_single(p)) {
        return false;
    }
    return !lane_disabled(a) &&
           (p->peer || !lane_disabled(p->partner->lane[1]));
}

unsigned usb4_lane_state(USB4Adapter *a)
{
    if (lane_disabled(a)) {
        return USB4_LANE_DISABLED;
    }
    return usb4_lane_up(a) ? USB4_LANE_CL0 : USB4_LANE_CLD;
}

static bool router_is_v2(USB4Router *r)
{
    return ((r->cs[4] >> 24) & 0xff) >= USB4_VERSION_2_0 &&
           ((r->cs[4] >> 8) & 0xff) >= 0x20;
}

/* ------------------------------------------------------------------ */
/* Register masks                                                       */
/* ------------------------------------------------------------------ */

/*
 * Return the writable bits of a dword and whether the dword has a
 * definition. Unknown dwords are fully writable storage.
 */
static bool rtr_mask(USB4Router *r, unsigned off, uint32_t *mask)
{
    unsigned t = USB4_RTR_CAP_TMU;

    switch (off) {
    case 0: case 6: case 7: case 8:
        *mask = 0;
        return true;
    case 1:
        *mask = 0x00700000;                    /* Depth */
        return true;
    case 2:
        *mask = 0xffffffff;                    /* TopologyID Low */
        return true;
    case 3:
        *mask = 0x80ffffff;                    /* TopologyID High, V */
        return true;
    case 4:
        *mask = 0x0000ffff;                    /* Notif Timeout, CMUV */
        return true;
    case 5:
        /*
         * Table 8-3: wake bits are hardwired 0 and CNS/PTO/UTO/HCO/SWM/
         * HSGT/CV do not apply in a host router.
         */
        *mask = r->is_host ? 0x00000001 : 0x9f80001f;
        return true;
    case 26:
        *mask = 0xff00ffff;
        return true;
    default:
        break;
    }
    if (off >= 9 && off <= 25) {
        *mask = 0xffffffff;                    /* Data[], Metadata */
        return true;
    }
    if (off >= t && off < t + USB4_RTR_CAP_TMU_LEN) {
        switch (off - t) {
        case 0:   /* FMW, TD, IDE (host only) */
            *mask = r->is_host ? 0x8fff0000 : 0x0fff0000;
            break;
        case 3:   /* TSPacketInterval */
            *mask = 0xffff0000;
            break;
        case 15:
            *mask = 0xffffffff;
            break;
        case 18:  /* DeltaAvgConst */
            *mask = 0x00ff0000;
            break;
        case 22: case 23: case 24: case 25:
            *mask = 0xffffffff;                /* Post Local Time/Time */
            break;
        default:
            *mask = 0;
            break;
        }
        return true;
    }
    *mask = 0xffffffff;
    return false;
}

static bool adp_mask(USB4Adapter *a, unsigned off, uint32_t *mask)
{
    bool lane = a->kind == USB4_ADP_LANE;

    switch (off) {
    case 0: case 2: case 3: case 6: case 7: case 8:
        *mask = 0;      /* VD, RO, W/Clr counters (no counting) */
        return true;
    case 1:
        *mask = 0;      /* RBE/LBE need Bytes Counter Supported (0) */
        return true;
    case 4:
        *mask = lane ? (0x3ff | (a->port->dfp ? (1u << 31) : 0)) : 0;
        return true;
    case 5:
        *mask = lane ? 0xffc00000 : 0;
        return true;
    default:
        break;
    }
    if (lane) {
        unsigned l = USB4_ADP_CAP_LANE, t = USB4_ADP_CAP_TMU;
        unsigned p = USB4_ADP_CAP_PORT;

        if (off >= l && off < l + USB4_ADP_CAP_LANE_LEN) {
            static const uint32_t m[] = { 0, 0x4000dcff, 0x007f0000 };
            *mask = m[off - l];
            return true;
        }
        if (off >= t && off < t + USB4_ADP_CAP_TMU_LEN) {
            static const uint32_t m[] = {
                0, 0, 0, 0xe0000000, 0, 0, 0x00000002, 0, 0x03ffffff,
                0xffffffff,
            };
            *mask = m[off - t];
            return true;
        }
        if (a->lane == 0 && off >= p && off < p + USB4_ADP_CAP_PORT_LEN) {
            if (off == p) {
                *mask = 0;
            } else if (off == p + 1) {
                *mask = 0x87f7ffff;
            } else if (off == p + 18) {
                *mask = 0;
            } else if (off == p + 19) {
                *mask = a->port->dfp ? 0xc10fff1f : 0xc10fff1e;
            } else {
                *mask = 0xffffffff;            /* Data[15:0] */
            }
            return true;
        }
    }
    if (a->kind == USB4_ADP_USB3_DOWN &&
        off >= USB4_ADP_CAP_USB3 && off < USB4_ADP_CAP_USB3 + 5) {
        static const uint32_t m[] = {
            0xc0000000, 0, 0x80ffffff, 0x0000003f, 0,
        };
        *mask = m[off - USB4_ADP_CAP_USB3];
        return true;
    }
    if (a->kind == USB4_ADP_USB3_UP &&
        off >= USB4_ADP_CAP_USB3 && off < USB4_ADP_CAP_USB3 + 5) {
        /* Table 8-14: bandwidth fields are hardwired 0 in a Device Router */
        *mask = off == USB4_ADP_CAP_USB3 ? 0xc0000000 : 0;
        return true;
    }
    if (a->kind == USB4_ADP_DP_OUT && off >= 0x10 && off <= 0x18) {
        static const uint32_t dp_mask[] = {
            0xc7ff0000, 0x003fffff, 0, 0, 0, 0xffffffff, 0, 0, 0,
        };
        *mask = dp_mask[off - 0x10];
        return true;
    }
    if (a->kind == USB4_ADP_DP_IN && usb4_router_asm_adp_mask(a, off, mask)) {
        return true;        /* asm4242 DP IN adapter capability */
    }
    if (a->kind == USB4_ADP_PCIE_DOWN || a->kind == USB4_ADP_PCIE_UP) {
        if (off == USB4_ADP_CAP_PCIE) {
            *mask = 0x80000000;                /* Path Enable */
            return true;
        }
        if (off == USB4_ADP_CAP_PCIE + 1) {
            *mask = 0x00000001;                /* Extended Encapsulation */
            return true;
        }
    }
    *mask = 0xffffffff;
    return false;
}

static bool path_mask(USB4Router *r, USB4Adapter *a, unsigned off,
                      uint32_t *mask)
{
    unsigned hop = off / 2, dw = off & 1;
    /*
     * tb3 protocol adapters take credits and flow control bits too: the
     * captured PCIe adapter HopID 8 entry is 0x800e0808 0x03800301
     * (docs/ICM-PROTOCOL.md 5.5 fabric state under the firmware CM).
     */
    bool lane = a->kind == USB4_ADP_LANE || r->dialect == USB4_DIALECT_TB3 ||
                r->asm2464;
    unsigned first = a->kind == USB4_ADP_HI ? 1 : 8;

    if (hop == 0) {
        /* Path 0 (Table 8-21): only Counter ID and Counter Enable. */
        *mask = dw ? 0x00fff000 : 0;
        return true;
    }
    if (hop < first) {
        *mask = 0xffffffff;                    /* reserved entries */
        return false;
    }
    if (lane) {
        /* Table 8-22 */
        *mask = dw ? 0x0ffff70f : 0x81fff87f;
    } else {
        /* Table 8-23: credits, IFC and ISE are vendor defined (0) */
        *mask = dw ? 0x0afff70f : 0x8001f87f;
    }
    return true;
}

unsigned usb4_router_cs_size(USB4Router *r, unsigned cs, unsigned adp)
{
    USB4Adapter *a;

    a = cs == USB4_CS_ROUTER ? NULL : usb4_router_adapter(r, adp);
    if (r->dialect == USB4_DIALECT_TB3) {
        return cs == USB4_CS_ROUTER || a ? usb4_router_tb3_cs_size(r, cs, a)
                                         : 0;
    }
    if (r->img) {
        return cs == USB4_CS_ROUTER || a ? usb4_router_img_cs_size(r, cs, a)
                                         : 0;
    }
    if (cs == USB4_CS_ROUTER) {
        return USB4_RTR_CS_DWORDS;
    }
    if (!a) {
        return 0;
    }
    switch (cs) {
    case USB4_CS_ADAPTER:
        return USB4_ADP_CS_DWORDS;
    case USB4_CS_PATH:
        return 2 * (a->max_hop + 1);
    default:
        return 0;       /* Counters CS not implemented (CCS flag 0) */
    }
}

/* ------------------------------------------------------------------ */
/* Reads                                                                */
/* ------------------------------------------------------------------ */

static uint32_t rtr_read_dw(USB4Router *r, unsigned off)
{
    unsigned t = USB4_RTR_CAP_TMU;

    if (off == t + 1) {
        /* Register Locking Mechanism, Spec 8.2.1.2.1 */
        /* Latch whole ns. Only the wire format has 16 fractional bits. */
        r->tmu_locked_time = usb4_clock_ns();
        return (uint32_t)r->tmu_locked_time << 16;
    }
    if (off == t + 2) {
        return r->tmu_locked_time >> 16;
    }
    if (off == t + 3) {
        return (r->cs[off] & 0xffff0000) | (r->tmu_locked_time >> 48);
    }
    return r->cs[off];
}

static void port_cs18(USB4Adapter *a, uint32_t *v)
{
    USB4Port *p = a->port;
    bool present = !p->dpr && (p->peer_connected ||
                               (p->partner && !p->partner->dpr));
    bool up = usb4_port_link_up(p);
    uint32_t rs3 = a->cs[USB4_ADP_CAP_PORT + 19] & 0x4;
    bool tbt = present && p->partner &&
               p->partner->router->dialect == USB4_DIALECT_TB3;

    /*
     * PORT_CS_18 (Table 8-13): Cable USB4 Version 10h, bonding enabled
     * once the link is active, RS-FEC on at Gen 3, Router Detected and
     * Cable Gen 3 Support while a cable/partner is present.
     */
    *v = 0x10;
    if (p->router->img) {
        /* captured static bits (CLx Protocol Support, cable version) */
        *v = a->cs[USB4_ADP_CAP_PORT + 18] &
             ~((1u << 8) | (1u << 12) | (1u << 13) | (1u << 20));
    } else if (present && (a->cs[USB4_ADP_CAP_LANE] & (7u << 26))) {
        *v |= 1u << 10; /* PORT_CS_18.CPS */
    }
    if (up) {
        *v |= 1u << 8;
        if (rs3) {
            *v |= 1u << 12;
        }
    }
    if (present) {
        *v |= 1u << 13;
        /*
         * Cable Gen 3 Support: the Upstream Facing Port of the asm2464
         * never sets it, also on a Gen 3 link (observed: 0x00003110).
         */
        if (!p->router->asm2464 && !tbt) {
            *v |= 1u << 20;
        }
    }
    if (tbt) {
        /*
         * Thunderbolt 3 link partner: TBT3-Compatible Mode (TCM, bit 9,
         * Spec Table 8-13) set. Observed on intel-adl with the TS3 Plus:
         * 0x00003301, i.e. Cable USB4 Version 01h, no CLx Protocol
         * Support and no Cable Gen 3 Support; applied to every host model.
         */
        *v = (*v & ~(0xffu | 1u << 10)) | 0x01 | (1u << 9);
    }
}

static uint32_t lane_cs1(USB4Adapter *a, uint32_t v)
{
    unsigned st = usb4_lane_state(a);

    if (a->port->router->adl && st != USB4_LANE_CL0) {
        /* observed: speed and width keep their last values in CLd */
        v &= ~(0xfu << 26 | 1u << 31);
    } else {
        v &= ~(0x3fu << 20 | 0xfu << 16 | 0xfu << 26 | 1u << 31);
    }
    v |= (uint32_t)st << 26;
    if (st == USB4_LANE_CL0) {
        /* Linux tb_port_get_link_speed() reads the per-lane speed. */
        v |= (usb4_link_gen2(a->port) ? 8u : 4u) << 16;
        v |= (a->port->bonded ? 2u : 1u) << 20; /* Negotiated width */
    }
    return v;
}

static uint32_t adp_read_dw(USB4Router *r, USB4Adapter *a, unsigned off)
{
    uint32_t v = a->cs[off];

    if (off == 4 && a->kind == USB4_ADP_LANE) {
        /* Plugged (Spec 4.2.1.x): set on Training -> CL0 */
        v &= ~(1u << 30);
        if (usb4_lane_up(a)) {
            v |= 1u << 30;
        }
        if (r->adl && usb4_lane_up(a)) {
            /*
             * intel-adl, observed: Total Buffers 120 on a lane in CL0,
             * 0 on lane 1 of a bonded port (60 while disconnected). With
             * a Thunderbolt 3 partner both lanes have 60 until bonded
             * (CAPTURE-VS-LINUX.md ADL-44: "credits changed 120 -> 60").
             */
            bool tbt = a->port->partner &&
                       a->port->partner->router->dialect == USB4_DIALECT_TB3;

            v &= ~(0x3ffu << 20);
            v |= (a->lane && a->port->bonded ? 0u :
                  tbt && !a->port->bonded ? 60u : 120u) << 20;
        }
    } else if (a->kind == USB4_ADP_LANE && off == USB4_ADP_CAP_LANE &&
               a->port->peer && usb4_link_single(a->port)) {
        /* Linux xdomain.c uses the remote adapter's supported widths
         * to decide whether to initiate bonding. The second lane is
         * unavailable while this virtual cable is limited to x1. */
        v = (v & ~(0x3fu << 20)) | (1u << 20);
    } else if (a->kind == USB4_ADP_LANE &&
               off == USB4_ADP_CAP_LANE + 1) {
        v = lane_cs1(a, v);
    } else if (a->kind == USB4_ADP_LANE && a->lane == 0 &&
               off == USB4_ADP_CAP_PORT + 18) {
        port_cs18(a, &v);
    } else if ((a->kind == USB4_ADP_PCIE_DOWN ||
                a->kind == USB4_ADP_PCIE_UP) && off == USB4_ADP_CAP_PCIE) {
        bool l0 = usb4_fabric_adapter_up(r, a);

        /*
         * ADP_PCIE_CS_0 (Table 8-19): LTSSM Detect -> L0 once the
         * tunnel is up (docs/ARCHITECTURE.md 4.3 item 5). RST 0: the
         * internal PCIe port is out of PERST#.
         */
        v &= ~(0xfu << 25 | 0xfu << 16);
        if (l0) {
            v |= (1u << 16) | (6u << 25);
        } else {
            v |= (1u << 17) | (1u << 18);
            if (r->asm2464) {
                /*
                 * asm2464, observed: RST is set while the tunnel is down
                 * (0x000e0400), clear in L0 (0x8c010400).
                 */
                v |= 1u << 19;
            }
        }
    } else if ((a->kind == USB4_ADP_USB3_DOWN ||
                a->kind == USB4_ADP_USB3_UP) &&
               off == USB4_ADP_CAP_USB3 + 4) {
        /*
         * ADP_USB3_GX_CS_4 (Table 8-14, Spec 9.1.2): once the USB3 tunnel
         * is up the USB3 link trains to U0 at 10 Gbps (Actual Link Rate
         * 0h) and USB3 Link Valid is set.
         */
        if (r->adl && !usb4_fabric_adapter_up(r, a)) {
            return v;   /* intel-adl: captured idle value (observed) */
        }
        v &= ~(0x7fu | 1u << 7 | 0xfu << 8);
        if (usb4_fabric_adapter_up(r, a)) {
            v |= 1u << 7;
        }
    }
    return v;
}

bool usb4_router_read(USB4Router *r, unsigned cs, unsigned adp,
                      unsigned addr, unsigned n, uint32_t *out)
{
    unsigned size = usb4_router_cs_size(r, cs, adp);
    USB4Adapter *a = cs == USB4_CS_ROUTER ? NULL : usb4_router_adapter(r, adp);
    uint32_t mask;

    if (addr + n > size || (r->dialect == USB4_DIALECT_TB3 &&
                            !usb4_router_tb3_range_ok(r, cs, addr, n))) {
        return false;
    }
    for (unsigned i = 0; i < n; i++) {
        unsigned off = addr + i;
        bool known = true;

        if (r->dialect == USB4_DIALECT_TB3 && cs != USB4_CS_PATH) {
            known = usb4_router_tb3_mask(r, a, cs, off, &mask);
            out[i] = usb4_router_tb3_read_dw(r, a, cs, off);
            goto traced;
        }
        if (r->img && cs == USB4_CS_ROUTER) {
            unsigned ioff;

            if (!usb4_router_img_rtr_map(r, off, &ioff)) {
                out[i] = r->xcs[off];   /* captured vendor capabilities */
                continue;
            }
            off = ioff;
        }
        if (r->img && cs == USB4_CS_ADAPTER) {
            unsigned ioff;

            if (!usb4_router_img_map(a, off, &ioff)) {
                out[i] = a->xcs[off];
                continue;
            }
            off = ioff;
        }
        switch (cs) {
        case USB4_CS_ROUTER:
            known = rtr_mask(r, off, &mask);
            out[i] = rtr_read_dw(r, off);
            break;
        case USB4_CS_ADAPTER:
            known = adp_mask(a, off, &mask);
            out[i] = adp_read_dw(r, a, off);
            break;
        case USB4_CS_COUNTERS:
            out[i] = 0;                 /* no counting (Spec 8.2.4) */
            break;
        case USB4_CS_PATH:
            known = path_mask(r, a, off, &mask);
            out[i] = a->path[off];
            break;
        default:
            out[i] = 0;
            break;
        }
traced:
        if (!known) {
            trace_usb4_unhandled_read(rt_route(r), usb4_ctl_cs_name(cs),
                                      adp, off, out[i]);
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Router Operations, Spec 8.3.1, Guide 9.1                             */
/* ------------------------------------------------------------------ */

enum {
    ROP_DROM_READ = 0x24,
    ROP_GET_PCIE_DS_MAPPING = 0x30,
    ROP_GET_CAPS = 0x31,
    ROP_SET_CAPS = 0x32,
    ROP_BUFFER_ALLOC = 0x33,
    ROP_BLOCK_SB = 0x34,
    ROP_UNBLOCK_SB = 0x35,
};

/*
 * Get/Set Capabilities, Table 8-51: we support Hot Plug Failure
 * Indication (1), Sequence bit in Notification (2) and Buffer Allocation
 * Per USB4 Port (3). None changes what this model sends.
 */
#define ROP_MAX_CAP_INDEX   5
#define ROP_CAPS_SUPPORTED  ((1u << 1) | (1u << 2) | (1u << 3))

static void router_op(USB4Router *r)
{
    uint32_t *cs = r->cs;
    unsigned op = cs[26] & 0xffff;
    uint32_t meta = cs[25];
    uint32_t *data = &cs[9];
    unsigned status = 0;
    bool ons = false;

    if (r->adl && usb4_router_adl_op(r, op, &meta, data, &status, &ons)) {
        goto done;
    }
    if (r->asm4242 &&
        usb4_router_asm_op(r, op, &meta, data, &status, &ons)) {
        goto done;
    }
    if (r->asm2464 &&
        usb4_router_asm2464_op(r, op, &meta, data, &status, &ons)) {
        goto done;
    }
    switch (op) {
    case 0x10: /* Query, allocate or release a DP input. */
    case 0x11:
    case 0x12:
        if (r->fabric->cfg.display_port) {
            USB4Adapter *dp = usb4_router_adapter(r, meta & 0x3f);

            status = !dp || dp->kind != USB4_ADP_DP_IN;
        } else {
            ons = true;
        }
        break;
    case ROP_DROM_READ: {
        /* Table 8-43..8-45 */
        unsigned dwaddr = (meta >> 2) & 0x1fff;
        unsigned n = (meta >> 15) & 0x1f;

        if (!r->drom || n == 0 || n > 16) {
            status = 1;
            break;
        }
        for (unsigned i = 0; i < n; i++) {
            uint32_t v = 0;
            for (unsigned b = 0; b < 4; b++) {
                size_t idx = 4 * (size_t)(dwaddr + i) + b;
                if (idx < r->drom_len) {
                    v |= (uint32_t)r->drom[idx] << (8 * b);
                }
            }
            data[i] = v;
        }
        break;
    }
    case ROP_GET_PCIE_DS_MAPPING: {
        /*
         * Tables 8-47, 8-48: one entry per Downstream PCIe Adapter. A
         * plain device router has none (the endpoint sits directly
         * behind the PCIe Upstream adapter). A daisy-chainable one has
         * one per downstream USB4 port, whose Routing ID is the switch
         * downstream port standing for it while the device's own tunnel
         * is up (0 otherwise).
         */
        unsigned total = r->is_host ? r->nports : r->ndfp;

        memset(data, 0, 16 * 4);
        if (total) {
            unsigned idx = r->pcie_entry_index % total;
            unsigned port = r->is_host ? idx + 1 : idx + 2;
            USB4Adapter *a = usb4_router_find_kind(r, USB4_ADP_PCIE_DOWN,
                                                   port);
            data[0] = a ? (uint32_t)a->num << 1 : 0;
            /* non-FPB RID */
            data[1] = r->is_host ? r->fabric->pcie_rid[idx + 1] :
                      r->dev ? usb4_device_pcie_down_rid(r->dev, idx + 1) : 0;
            meta = total | (idx << 8);
            r->pcie_entry_index = (idx + 1) % total;
        } else {
            meta = 0;
        }
        break;
    }
    case ROP_GET_CAPS: {
        unsigned idx = meta & 0xff;

        if (idx > ROP_MAX_CAP_INDEX) {
            status = 1;
            break;
        }
        meta = ROP_MAX_CAP_INDEX | (idx << 8);
        if (idx == 0) {
            memset(data, 0, 16 * 4);
            for (unsigned c = 1; c <= ROP_MAX_CAP_INDEX; c++) {
                if (ROP_CAPS_SUPPORTED & (1u << c)) {
                    data[0] |= 1u << (2 * c);
                }
                if (r->caps_enabled & (1u << c)) {
                    data[0] |= 1u << (2 * c + 1);
                }
            }
        } else {
            if (ROP_CAPS_SUPPORTED & (1u << idx)) {
                meta |= 1u << 30;
            }
            if (r->caps_enabled & (1u << idx)) {
                meta |= 1u << 31;
            }
        }
        break;
    }
    case ROP_SET_CAPS: {
        unsigned idx = meta & 0xff;

        if (idx == 0 || idx > ROP_MAX_CAP_INDEX ||
            !(ROP_CAPS_SUPPORTED & (1u << idx))) {
            status = 1;
            break;
        }
        if (meta & (1u << 8)) {
            r->caps_enabled |= 1u << idx;
        } else {
            r->caps_enabled &= ~(1u << idx);
        }
        break;
    }
    case ROP_BUFFER_ALLOC: {
        /* Table 8-56..8-58 */
        static const uint16_t ba[][2] = {
            { 1, USB4_BA_USB3 }, { 2, USB4_BA_DP_AUX },
            { 3, USB4_BA_DP_MAIN }, { 4, USB4_BA_PCIE }, { 5, USB4_BA_HI },
        };
        unsigned lane = (r->caps_enabled & (1u << 3)) ? meta & 0x3f : 0;

        memset(data, 0, 16 * 4);
        for (unsigned i = 0; i < ARRAY_SIZE(ba); i++) {
            data[i] = ba[i][0] | ((uint32_t)ba[i][1] << 16);
        }
        meta = ARRAY_SIZE(ba) | (lane << 8);
        break;
    }
    case ROP_BLOCK_SB:
    case ROP_UNBLOCK_SB:
        break;
    default:
        /*
         * DP resource ops (no DP IN adapters), NVM ops (no NVM),
         * Get Container-ID, Get Connectors Information, vendor ops.
         */
        ons = true;
        break;
    }

done:
    cs[25] = meta;
    cs[26] = (cs[26] & 0xffff) | ((uint32_t)status << 24) |
             (ons ? 1u << 30 : 0);       /* Operation Valid -> 0 */
    trace_usb4_router_op(rt_route(r), op, meta, status, ons);
    if (router_is_v2(r)) {
        usb4_fabric_notify(r, USB4_EV_ROP_CMPLT, 0);
    }
}

/* ------------------------------------------------------------------ */
/* USB4 Port sideband register access and Port Operations               */
/* ------------------------------------------------------------------ */

#define FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | \
     ((uint32_t)(d) << 24))
#define POP_NOT_SUPPORTED FOURCC('!', 'C', 'M', 'D')
#define POP_ERROR         FOURCC('E', 'R', 'R', ' ')
#define POP_ENUM_RETIMERS FOURCC('E', 'N', 'U', 'M')
#define POP_OFFLINE_MODE  FOURCC('L', 'S', 'E', 'N')

/*
 * Spec 8.3.2.1. @local: issued through the USB4 Port Capability rather
 * than over the sideband channel.
 */
static void port_op(USB4Port *p, bool local)
{
    USB4SBReg *opc = &p->sb[8];
    uint32_t op = usb4_ld_le32(opc->data);
    uint32_t res;

    switch (op) {
    case 0:
        return;         /* completion value written back, nothing to do */
    case POP_ENUM_RETIMERS:
        /*
         * Spec 8.3.2.3.2: broadcast RT transaction; there are no
         * retimers on an emulated link, so later RT accesses get no
         * response. Rejected when delivered over the sideband.
         */
        res = local ? 0 : POP_ERROR;
        break;
    case POP_OFFLINE_MODE:
        res = local ? 0 : POP_ERROR;
        break;
    default:
        res = POP_NOT_SUPPORTED;
        break;
    }
    usb4_st_le32(opc->data, res);
    trace_usb4_port_op(rt_route(p->router), p->lane[0]->num, op, res, local);
    if (router_is_v2(p->router)) {
        usb4_fabric_notify(p->router, USB4_EV_POP_CMPLT, p->lane[0]->num);
    }
}

/*
 * Access the SB register space of @p (Spec 4.1.1.3.1 Table 4-17).
 * Returns the LEN value of the response; *rc is the Result Code bit.
 */
static unsigned sb_access(USB4Port *p, unsigned reg, unsigned len, bool wnr,
                          uint8_t *buf, bool *rc, bool local)
{
    USB4SBReg *s = reg < USB4_SB_REGS ? &p->sb[reg] : NULL;

    if (!s || !s->size || len == 0) {
        *rc = true;
        return 0;
    }
    if (!wnr) {
        unsigned n = MIN(len, s->size);
        memcpy(buf, s->data, n);
        *rc = false;
        if (p->router->adl) {
            /*
             * Observed on the intel-adl host: a read answers the register
             * size, except Debug Configuration and Debug (16 bytes) and
             * LRD Tuning (1 byte).
             */
            unsigned rlen = reg == 5 || reg == 6 ? 16 : reg == 7 ? 1
                                                                 : s->size;

            /*
             * Every advertised byte is register data (zero past the
             * register's size), whatever Length the CM asked for.
             */
            memcpy(buf, s->data, MIN(rlen, sizeof(s->data)));
            return rlen;
        }
        return n;
    }
    if (s->ro || len > s->size) {
        *rc = true;
        return 0;
    }
    memcpy(s->data, buf, len);
    *rc = false;
    if (reg == 8) {
        port_op(p, local);
    }
    return s->size;
}

/*
 * PORT_CS_1.Pending set by the CM (Spec 4.1.1.3.2). Completes at once,
 * except on the intel-adl host (port_sb_post).
 */
static void port_sb_request(USB4Router *r, USB4Adapter *a)
{
    uint32_t *pc = &a->cs[USB4_ADP_CAP_PORT];
    uint32_t c1 = pc[1];
    unsigned reg = c1 & 0xff, len = (c1 >> 8) & 0xff;
    unsigned target = (c1 >> 16) & 7, index = (c1 >> 20) & 0xf;
    bool wnr = c1 & (1u << 24), nr = false, rc = false;
    uint8_t buf[64];
    unsigned rlen = 0;

    memset(buf, 0, sizeof(buf));
    if (len > 64) {
        len = 64;
    }
    for (unsigned i = 0; i < 16; i++) {
        usb4_st_le32(buf + 4 * i, pc[2 + i]);
    }

    switch (target) {
    case 0:     /* Router, local access */
        rlen = sb_access(a->port, reg, len, wnr, buf, &rc, true);
        break;
    case 1: {   /* Link Partner, AT transaction */
        USB4Port *q = a->port->partner;

        if (q && !a->port->dpr && !q->dpr) {
            rlen = sb_access(q, reg, len, wnr, buf, &rc, false);
        } else {
            nr = true;
        }
        break;
    }
    case 2:     /* Re-timer, RT transaction */
        if (r->adl || r->asm2464) {
            rlen = usb4_router_adl_rt_access(a->port, index, reg, len, wnr,
                                             buf, &rc, &nr);
            break;
        }
        nr = true;      /* no re-timers on an emulated link */
        break;
    default:
        nr = true;
        break;
    }

    if (!wnr && !nr && !rc) {
        for (unsigned i = 0; i < 16; i++) {
            pc[2 + i] = usb4_ld_le32(buf + 4 * i);
        }
    }
    c1 &= ~((0xffu << 8) | (1u << 25) | (1u << 26) | (1u << 31));
    c1 |= (rlen & 0xff) << 8;
    if (nr) {
        c1 |= 1u << 25;
        /*
         * Observed on the captured routers: No Response comes without the
         * Result Code bit (intel-adl 0x02220008, asm2464 0x02220408); the
         * asm2464 leaves the requested Length in place.
         */
        if (r->asm2464) {
            c1 |= (len & 0xff) << 8;
        }
        rc = !r->img;
    }
    if (rc) {
        c1 |= 1u << 26;
    }
    pc[1] = c1;
    trace_usb4_port_sb(rt_route(r), a->num, target, index, reg, len, wnr,
                       rlen, (nr ? 2 : 0) | (rc ? 1 : 0));
}

/*
 * intel-adl host: a sideband transaction stays Pending for a while
 * (observed: about 2 ms when answered, about 100 ms before No Response
 * when no retimer answers at that index).
 */
static void port_sb_timer(void *opaque)
{
    USB4Port *p = opaque;
    USB4Adapter *a = p->sb_adapter;

    if (a) {
        p->sb_adapter = NULL;
        port_sb_request(p->router, a);
    }
}

static void port_sb_post(USB4Router *r, USB4Adapter *a)
{
    USB4Port *p = a->port;
    uint32_t c1 = a->cs[USB4_ADP_CAP_PORT + 1];
    unsigned target = (c1 >> 16) & 7, index = (c1 >> 20) & 0xf;
    bool answered;

    if (!r->sb_delay || (r->asm2464 && target == 0)) {
        /* asm2464, observed: local accesses complete at once */
        port_sb_request(r, a);
        return;
    }
    switch (target) {
    case 0:
        answered = true;
        break;
    case 1:
        answered = p->partner && !p->dpr && !p->partner->dpr;
        break;
    case 2:
        answered = usb4_router_adl_rt_present(p, index);
        break;
    default:
        answered = false;
        break;
    }
    p->sb_adapter = a;
    usb4_timer_mod_ms(p->sb_timer, answered ? 1 : 100);
}

/* ------------------------------------------------------------------ */
/* Writes and side effects                                              */
/* ------------------------------------------------------------------ */

static void tmu_post_time(USB4Router *r, unsigned off)
{
    unsigned t = USB4_RTR_CAP_TMU;

    /*
     * Spec 8.2.1.2 / Guide 7.4.3.1: writing Post Time High activates the
     * mechanism; a zero Post Time updates Local Time immediately. The
     * model's Local Time is the virtual clock, so the update is a
     * no-op, and Post Time reads back as 0 once done.
     */
    if (off == t + 25 && r->cs[t + 24] <= 1 && r->cs[t + 25] == 0) {
        r->cs[t + 24] = 0;
        trace_usb4_router_state(rt_route(r), "post-time", 0);
    }
}

static void rtr_side_effect(USB4Router *r, unsigned off, uint32_t old,
                            uint32_t new)
{
    uint64_t route = rt_route(r);

    switch (off) {
    case 3:
        if (!(old & (1u << 31)) && (new & (1u << 31))) {
            /* Enumerated (Spec 6.3.4, 6.7): Router Ready within tSetRR */
            trace_usb4_router_state(route, "enumerated", 1);
            if (r->asm2464) {
                usb4_router_asm2464_enumerated(r);  /* RR a bit later */
            } else {
                r->cs[6] |= 1u << 24;
                trace_usb4_router_state(route, "router-ready", 1);
            }
            if (router_is_v2(r)) {
                usb4_fabric_notify(r, USB4_EV_ROP_CMPLT, 1);
            }
            usb4_fabric_hp_enumerated(r);
            if (r->adl) {
                usb4_router_adl_enumerated(r);
            }
        } else if ((old ^ new) & (1u << 31)) {
            trace_usb4_router_state(route, "enumerated", 0);
        }
        break;
    case 5:
        if (r->is_host) {
            break;
        }
        if ((new & (1u << 31)) && !(old & (1u << 31))) {
            /*
             * Configuration Valid -> Configuration Ready within tSetCR
             * (Spec 6.7). PTO/UTO take effect here.
             */
            r->cs[6] |= 1u << 25;
            trace_usb4_router_state(route, "config-ready", 1);
            if (router_is_v2(r)) {
                usb4_fabric_notify(r, USB4_EV_ROP_CMPLT, 2);
            }
        } else if (!(new & (1u << 31)) && (old & (1u << 31))) {
            r->cs[6] &= ~(1u << 25);
            trace_usb4_router_state(route, "config-ready", 0);
        }
        /* fall through: Enter Sleep */
        if ((new ^ old) & 1) {
            if (new & 1) {
                r->cs[6] |= 1;      /* Sleep Ready */
            } else {
                r->cs[6] &= ~1u;
            }
            trace_usb4_router_state(route, "sleep-ready", new & 1);
        }
        break;
    case 26:
        if ((new & (1u << 31)) && !(old & (1u << 31))) {
            if (r->adl) {
                /*
                 * intel-adl: Operation Valid stays set for about 1 ms
                 * (observed: one or two CM polls see it set).
                 */
                usb4_timer_mod_ms(r->op_timer, 1);
            } else {
                router_op(r);
            }
        }
        break;
    default:
        if (off == USB4_RTR_CAP_TMU + 25) {
            tmu_post_time(r, off);
        }
        break;
    }
    if (off == 5 && r->is_host && ((new ^ old) & 1)) {
        if (new & 1) {
            r->cs[6] |= 1;
        } else {
            r->cs[6] &= ~1u;
        }
        trace_usb4_router_state(route, "sleep-ready", new & 1);
    }
}

/*
 * LB written on lane adapter @a (lane 0 of a downstream facing port). A
 * tb3 router keeps its lane capability at 0x36 (usb4_adapter_lane_cs1()):
 * the TS3 Plus bonds its downstream link to a chained router this way
 * (observed, linux-ts3plus-orico 34.387 s).
 */
void usb4_router_lane_bond(USB4Router *r, USB4Adapter *a)
{
    USB4Port *p = a->port, *q = p->partner;
    bool ok;

    /* LB is R/W self-clearing (Table 8-12). */
    a->cs[usb4_adapter_lane_cs1(a)] &= ~(1u << 15);
    if (p->bonded) {
        trace_usb4_lane_bond(rt_route(r), a->num, 1, "already bonded");
        return;
    }
    /*
     * Spec 4.1.2.3: both ports' lanes in CL0 with Target Link Width =
     * Symmetric (11b) on both adapters of both ports.
     */
    ok = (q || p->peer_connected) && usb4_lane_up(p->lane[0]) &&
         usb4_lane_up(p->lane[1]);
    for (int l = 0; ok && l < 2; l++) {
        /* A tb3 partner keeps its lane capability at 0x36 */
        USB4Adapter *ql = q ? q->lane[l] : NULL;

        if (((p->lane[l]->cs[usb4_adapter_lane_cs1(p->lane[l])] >> 4) & 3) !=
            3 ||
            (ql && ((ql->cs[usb4_adapter_lane_cs1(ql)] >> 4) & 3) != 3)) {
            ok = false;
        }
    }
    if (!ok) {
        trace_usb4_lane_bond(rt_route(r), a->num, 0,
                             "lanes not in CL0 or target width not x2");
        return;
    }
    p->bonded = true;
    if (q) {
        q->bonded = true;
    } else {
        usb4_peer_bond(p->peer);
    }
    trace_usb4_lane_bond(rt_route(r), a->num, 1, "bonded x2");
    /* Lane 1 of the DFP reports a hot unplug (Spec 4.1.2.3). */
    usb4_fabric_port_changed(p);
    if (q && q->router->dialect == USB4_DIALECT_TB3) {
        usb4_router_tb3_bonded(q->router);
    }
}

static void adp_side_effect(USB4Router *r, USB4Adapter *a, unsigned off,
                            uint32_t old, uint32_t new)
{
    if (a->kind == USB4_ADP_DP_OUT && off == 0x10 &&
        r->fabric->display_changed) {
        r->fabric->display_changed(r->fabric->host);
    }
    if (a->kind == USB4_ADP_USB3_DOWN && off == USB4_ADP_CAP_USB3 + 2 &&
        ((old ^ new) & (1u << 31))) {
        /*
         * Connection Manager Request -> Host Controller Ack (Table 8-14).
         * No USB3 host controller consumes bandwidth, so the ack follows
         * the request at once and Consumed Bandwidth stays 0.
         */
        if (new & (1u << 31)) {
            a->cs[USB4_ADP_CAP_USB3 + 1] |= 1u << 31;
        } else {
            a->cs[USB4_ADP_CAP_USB3 + 1] &= ~(1u << 31);
        }
        trace_usb4_router_state(rt_route(r), "usb3-hc-ack", new >> 31);
    }
    if (a->kind == USB4_ADP_LANE) {
        unsigned l = USB4_ADP_CAP_LANE, t = USB4_ADP_CAP_TMU;
        unsigned p = USB4_ADP_CAP_PORT;

        if (off == l + 1) {
            if ((new ^ old) & (1u << 14)) {
                trace_usb4_lane_state(rt_route(r), a->num,
                                      (new & (1u << 14)) ? "disable" :
                                      "enable");
                if (a->lane == 0 || !(new & (1u << 14))) {
                    a->port->bonded = false;
                    if (a->port->partner) {
                        a->port->partner->bonded = false;
                    }
                }
                usb4_fabric_port_changed(a->port);
            }
            if (new & (1u << 15)) {
                usb4_router_lane_bond(r, a);
            }
        } else if (off >= t && off < t + USB4_ADP_CAP_TMU_LEN) {
            /* Both lanes of a port hold identical TMU values (8.2.2.2) */
            USB4Adapter *o = a->port->lane[a->lane ^ 1];
            o->cs[off] = new;
        } else if (a->lane == 0 && off == p + 1) {
            if ((new & (1u << 31)) && !(old & (1u << 31))) {
                port_sb_post(r, a);
            }
        } else if (a->lane == 0 && off == p + 19 && a->port->dfp) {
            bool dpr = new & 1;
            if (dpr != a->port->dpr) {
                a->port->dpr = dpr;
                trace_usb4_port_dpr(rt_route(r), a->num, dpr);
                usb4_fabric_port_changed(a->port);
            }
        }
    }
}

bool usb4_router_write(USB4Router *r, unsigned cs, unsigned adp,
                       unsigned addr, unsigned n, const uint32_t *in)
{
    unsigned size = usb4_router_cs_size(r, cs, adp);
    USB4Adapter *a = cs == USB4_CS_ROUTER ? NULL : usb4_router_adapter(r, adp);
    unsigned cnt = addr >= size ? 0 : MIN(n, size - addr);
    uint32_t old[60], mask;
    int ioffs[60];      /* model offset of each dword, -1: no semantics */
    bool path_changed = false;

    if (r->dialect == USB4_DIALECT_TB3 &&
        !usb4_router_tb3_range_ok(r, cs, addr, n)) {
        cnt = 0;            /* touches the inaccessible gap: no effect */
    }

    assert(n <= 60);
    /*
     * Store first, then run side effects in address order (a Router
     * Operation is posted by the last dword of the same request).
     */
    for (unsigned i = 0; i < cnt; i++) {
        unsigned off = addr + i;
        uint32_t *p;
        bool known;

        ioffs[i] = -1;
        if (r->dialect == USB4_DIALECT_TB3 && cs != USB4_CS_PATH) {
            static uint32_t ro_dummy;

            known = usb4_router_tb3_mask(r, a, cs, off, &mask);
            if (cs == USB4_CS_ROUTER && off >= USB4_RTR_CS_STORE) {
                /* read-only captured vendor registers (tb3, software CM) */
                ro_dummy = usb4_router_tb3_read_dw(r, a, cs, off);
                p = &ro_dummy;
                mask = 0;
            } else {
                p = cs == USB4_CS_ROUTER ? &r->cs[off] : &a->cs[off];
            }
            goto store;
        }
        if (cs == USB4_CS_COUNTERS) {
            /* Counters are W/Clr and never count here (Spec 8.2.4) */
            static uint32_t dummy;
            known = true;
            mask = 0;
            p = &dummy;
            goto store;
        }
        if (r->img && cs == USB4_CS_ROUTER) {
            unsigned ioff;

            if (!usb4_router_img_rtr_map(r, off, &ioff)) {
                known = false;
                mask = 0xffffffff;
                p = &r->xcs[off];
                goto store;
            }
            off = ioff;
        }
        if (r->img && cs == USB4_CS_ADAPTER) {
            unsigned ioff;

            if (!usb4_router_img_map(a, off, &ioff)) {
                known = false;
                mask = 0xffffffff;
                p = &a->xcs[off];
                goto store;
            }
            off = ioff;
        }
        ioffs[i] = off;
        switch (cs) {
        case USB4_CS_ROUTER:
            known = rtr_mask(r, off, &mask);
            p = &r->cs[off];
            break;
        case USB4_CS_ADAPTER:
            known = adp_mask(a, off, &mask);
            p = &a->cs[off];
            break;
        case USB4_CS_PATH:
        default:
            known = path_mask(r, a, off, &mask);
            p = &a->path[off];
            break;
        }
store:
        old[i] = *p;
        *p = (*p & ~mask) | (in[i] & mask);
        if (!known) {
            trace_usb4_unhandled_write(rt_route(r), usb4_ctl_cs_name(cs),
                                       adp, off, in[i]);
        } else if ((in[i] & ~mask) != (old[i] & ~mask) &&
                   cs != USB4_CS_PATH) {
            trace_usb4_ro_write(rt_route(r), usb4_ctl_cs_name(cs), adp, off,
                                in[i], *p);
        }
        trace_usb4_cs_write(rt_route(r), usb4_ctl_cs_name(cs), adp, off,
                            old[i], *p);
    }
    for (unsigned i = 0; i < cnt; i++) {
        unsigned off = addr + i;

        if (r->dialect != USB4_DIALECT_TB3 || cs == USB4_CS_PATH) {
            if (ioffs[i] < 0) {
                continue;       /* captured storage, counters */
            }
            off = ioffs[i];
        }
        if (r->dialect == USB4_DIALECT_TB3 && cs != USB4_CS_PATH) {
            if (cs == USB4_CS_ROUTER && off >= USB4_RTR_CS_STORE) {
                continue;       /* read-only, no side effects */
            }
            usb4_router_tb3_side_effect(r, a, cs, off, old[i],
                                        cs == USB4_CS_ROUTER ? r->cs[off]
                                                             : a->cs[off]);
            continue;
        }
        switch (cs) {
        case USB4_CS_ROUTER:
            rtr_side_effect(r, off, old[i], r->cs[off]);
            break;
        case USB4_CS_ADAPTER:
            adp_side_effect(r, a, off, old[i], a->cs[off]);
            break;
        case USB4_CS_PATH:
            if (old[i] != a->path[off]) {
                path_changed = true;
            }
            if (r->asm4242) {
                usb4_router_asm_path_written(r, a, off, old[i], a->path[off]);
            }
            if (off & 1) {
                trace_usb4_path(rt_route(r), adp, off / 2, a->path[off - 1],
                                a->path[off]);
            } else if (i + 1 == cnt) {
                /* Version 1 CM teardown may write only DW0 (8.2.3.4) */
                trace_usb4_path(rt_route(r), adp, off / 2, a->path[off],
                                a->path[off + 1]);
            }
            break;
        }
    }
    if (cnt && (cs != USB4_CS_PATH || path_changed)) {
        usb4_fabric_reevaluate(r->fabric, USB4_TUNNEL_REASON_ADMIN_DOWN);
    }
    return cnt == n;
}
