/*
 * Thunderbolt 3 (tb3 dialect) router model: the Alpine Ridge or Titan
 * Ridge host router and a TB3 device router as a firmware connection
 * manager presents them to the operating system
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project from
 * docs/ICM-PROTOCOL.md section 5 (requirements R17-R21) and the register
 * values captured on the ThinkPad P14s Gen 1 (usb4-tb3-data.h). The
 * dialect shares the fabric, the path configuration space format and
 * the tunnel evaluator with the usb4 dialect (docs/ARCHITECTURE.md 4.2):
 * only the register images, the capability layout and the EEPROM
 * bit-bang interface differ.
 *
 * Storage model: every accessible dword is stored and initialised from
 * the captured image. Only the dwords a connection manager writes are
 * writable: route and depth (router dwords 1-3), the EEPROM control
 * dword and PCIe Path Enable. Other writes are traced and ignored. Live
 * state (link state, PCIe tunnel state, EEPROM data line) is overlaid on
 * read. Accesses beyond the accessible range fail with error code 2
 * (docs/ICM-PROTOCOL.md 5).
 *
 * A TB3 device router on a USB4 host (usb4-generic profile) is enumerated
 * by a software CM, as on the Framework 13 with the TS3 Plus
 * (tests/captures/framework13-12th/linux-ts3plus, docs/CAPTURE-VS-LINUX.md
 * ADL-38..ADL-54, observed). There it starts from its power-on state
 * (usb4-tb3-sw-data.h overlays the P14s image), and the registers that
 * software CM writes are writable as well: the Upstream Port Number, the
 * Notification Timeout (router dword 4), the plug events enables (Linux
 * switch.c tb_plug_events_active), the link controller SX_CTRL dwords
 * (lc.c tb_lc_configure_port) and the lane adapters' Target Link Width
 * (switch.c tb_port_set_link_width). Lane state then follows the USB4
 * host's lane bonding instead of the firmware CM's fixed x2 link. Its
 * Host Interface adapter 5 carries the read-only DMA port (R20), as on
 * the real dock: Linux reads the NVM version through it, and Windows'
 * built-in CM also the DROM and the eGPU configuration, without which it
 * fails the router with Code 10 (docs/USB4-HOSTS.md 8).
 */
#include "qemu/osdep.h"
#include "usb4-fabric-int.h"
#include "trace.h"
#include "usb4-tb3-data.h"
#include "usb4-tb3-sw-data.h"

/* Router dwords, docs/ICM-PROTOCOL.md 5.1 */
#define TB3_RTR_CS_SIZE     0x1ed   /* accessible dwords (P14s capture) */
#define TB3_RTR_PE_CS1      0x29    /* plug events capability + 1 */
#define TB3_RTR_EEPROM_CTL  0x2c    /* plug events capability + 4 */
#define TB3_RTR_DROM_OFF    0x34    /* plug events capability + 12 */
#define TB3_RTR_LC_LONG     0x100   /* link controller long header dw1 */
#define TB3_RTR_LC_UUID     0x102   /* link controller UUID, 4 dwords */
#define TB3_RTR_LC_UUID2    0x118   /* copy of UUID dwords 2-3 */
/*
 * Link controller port blocks: the capability at 0xff, its descriptor
 * (0x101 = 0x01001402) puts the port blocks at +0x14, 0x100 dwords each
 * (Linux lc.c find_port_lc_cap, tb_regs.h TB_LC_DESC); SX_CTRL is +0x96
 * in a block (tb_regs.h TB_LC_SX_CTRL). Block 0 serves lane adapters 1-2
 * (Upstream Facing Port), block 1 lane adapters 3-4.
 */
#define TB3_RTR_LC_SX_CTRL0 0x1a9
#define TB3_RTR_LC_SX_CTRL1 0x2a9
/*
 * SX_CTRL bits a software CM sets (tb_regs.h): wake enables WOC..WOP
 * (6:1), L1C/L1D/L2C/L2D (16, 17, 20, 21), SLI, UPSTREAM, SLP (31:29).
 * Observed: 0x160 at power-on, 0x40010160 after tb_lc_configure_port.
 */
#define TB3_LC_SX_CTRL_RW   0xe033007e
/*
 * Plug events dword 1: the enables Linux tb_plug_events_active clears
 * (active) or sets (inactive), bits 6:2. Observed: 0x4e05 at power-on,
 * 0x4e01 written and read back; the other bits change on their own.
 * Per Linux tb_regs.h (TB_PLUG_EVENTS_*): bit 2 disables USB events, 3
 * lane adapter events, 4 DP OUT, 5 low and 6 high DP IN [inferred: names
 * only, no capture shows a disabled event].
 */
#define TB3_PE_CS1_RW       0x0000007c
#define TB3_PE_LANE_DIS     (1u << 3)
#define TB3_PE_DPOUT_DIS    (1u << 4)
#define TB3_PE_LOW_DPIN_DIS (1u << 5)
#define TB3_PE_HIGH_DPIN_DIS (1u << 6)

/* EEPROM control bits, docs/ICM-PROTOCOL.md 5.4 */
#define TB3_EE_CLK          (1u << 0)
#define TB3_EE_CS           (1u << 1)   /* 0 = selected */
#define TB3_EE_DO           (1u << 2)   /* data to the EEPROM */
#define TB3_EE_DI           (1u << 3)   /* data from the EEPROM */
#define TB3_EE_EN           (1u << 4)
#define TB3_EE_SPI_READ     0x03

/*
 * DMA port mailbox (R20, docs/ICM-PROTOCOL.md 5.2) at fixed dwords of the
 * Host Interface adapter: data window, inbound and outbound words.
 * Observed on the TS3 Plus's adapter 5 under both CMs (P14s, Framework).
 */
#define TB3_DMA_DATA        0x3f    /* 16 dwords */
#define TB3_DMA_IN          0x4f
#define TB3_DMA_OUT         0x50
#define TB3_DMA_IN_REQ      (1u << 0)
#define TB3_DMA_IN_ADDR     0x00fffffcu     /* bits 23:2, dword address */
#define TB3_DMA_OUT_VALID   (1u << 29)
#define TB3_DMA_CMD_READ    2               /* flash read */
#define TB3_DMA_ST_ACCESS   2               /* access error */

/* Adapter dwords, docs/ICM-PROTOCOL.md 5.1, 5.3 */
#define TB3_ADP_PCIE_CAP    0x39
#define TB3_ADP_LANE_CS1    0x37    /* lane capability (0x36) + 1 */
#define TB3_ADP_HDR_DWORDS  9

/* Max HopIDs from the captured ADP_CS_5 values */
#define TB3_LANE_MAX_HOPID  15
#define TB3_NHI_MAX_HOPID   11
#define TB3_PCIE_MAX_HOPID  8
#define TB3_DP_MAX_HOPID    9

/* Router revision byte (router dword 1 bits 31:24, adapter dword 1). */
#define TB3_HOST_REV        0x01
#define TB3_DEV_REV         0x06

/*
 * ADP_PCIE_CS_0 of a tb3 PCIe adapter (captured): with the tunnel up,
 * idle, and idle at power-on under a software CM (Framework 13: bit 19
 * set until a PCIe tunnel to the router first came up, then clear on
 * both PCIe adapters).
 */
#define TB3_PCIE_CAP_UP     0x46210400
#define TB3_PCIE_CAP_IDLE   0x01260400
#define TB3_PCIE_CAP_RESET  0x012e0400

/*
 * Host Interface adapter 5 of the TS3 Plus with its DMA port, as a
 * software CM finds it on a USB4 host. Observed (Framework 13,
 * linux-ts3plus, the only dwords Linux reads): dword 0 0x15788086, not
 * the router's ID, type 0x01000002 (Host Interface) in dword 2, and the
 * mailbox below. The other header dwords and the capability chain (DMA
 * port VSEC at 0x3e, VSEC at 0x52) are the P14s host NHI adapter's with
 * the dock's revision and adapter number [inferred: no capture reads
 * them on the dock].
 */
static const USB4Tb3Reg tb3_adp_dev_sw_dma_regs[] = {
    { 0x000, 0x15788086 }, { 0x001, 0x0608103e }, { 0x002, 0x01000002 },
    { 0x003, 0x80500010 }, { 0x004, 0x01000000 }, { 0x005, 0x0000580b },
    { 0x03e, 0x13010552 }, { 0x052, 0x04000500 }, { 0x053, 0xaa900820 },
    { 0x055, 0x00003e80 },
};
static const USB4Tb3Image tb3_adp_dev_sw_dma = {
    tb3_adp_dev_sw_dma_regs, ARRAY_SIZE(tb3_adp_dev_sw_dma_regs), 0x56,
};

static uint64_t rt_route(USB4Router *r)
{
    return usb4_router_topology(r);
}

bool usb4_router_tb3_sw_cm(USB4Router *r)
{
    return r->dialect == USB4_DIALECT_TB3 && !r->is_host &&
           r->fabric->cfg.dialect == USB4_DIALECT_USB4;
}

bool usb4_router_tb3_hp_enabled(USB4Router *r, USB4Adapter *a)
{
    uint32_t pe = r->cs[TB3_RTR_PE_CS1];
    USB4Adapter *low;

    /*
     * Under the firmware CM the ICM consumes every event; only a software
     * CM can turn the Plug Events enables off (TB3_PE_* above).
     */
    if (!usb4_router_tb3_sw_cm(r)) {
        return true;
    }
    switch (a->kind) {
    case USB4_ADP_LANE:
        return !(pe & TB3_PE_LANE_DIS);
    case USB4_ADP_DP_OUT:
        return !(pe & TB3_PE_DPOUT_DIS);
    case USB4_ADP_DP_IN:
        /* the lowest-numbered DP IN adapter is the "low" one */
        low = usb4_router_find_kind(r, USB4_ADP_DP_IN, 0);
        return !(pe & (a == low ? TB3_PE_LOW_DPIN_DIS
                                : TB3_PE_HIGH_DPIN_DIS));
    default:
        return true;
    }
}

/* Queue a hot plug event unless the Plug Events enables suppress it */
static void tb3_hp_event(USB4Router *r, USB4Adapter *a, bool unplug)
{
    if (!usb4_router_tb3_hp_enabled(r, a)) {
        trace_usb4_hotplug_suppressed(usb4_router_topology(r), a->num,
                                      unplug);
        return;
    }
    usb4_fabric_hp_event(r, a->num, unplug);
}

/* ------------------------------------------------------------------ */
/* Layout                                                               */
/* ------------------------------------------------------------------ */

static void set_adp(USB4Router *r, unsigned num, USB4AdpKind kind,
                    unsigned usb4_port, unsigned max_hop)
{
    USB4Adapter *a = &r->adp[num];

    a->kind = kind;
    a->usb4_port = usb4_port;
    a->max_hop = max_hop;
}

static void set_lanes(USB4Router *r, unsigned port_index, bool dfp)
{
    USB4Port *port = &r->ports[port_index - 1];

    port->index = port_index;
    port->dfp = dfp;
    for (int l = 0; l < 2; l++) {
        USB4Adapter *a = &r->adp[2 * port_index - 1 + l];

        a->kind = USB4_ADP_LANE;
        a->lane = l;
        a->port = port;
        a->max_hop = TB3_LANE_MAX_HOPID;
        port->lane[l] = a;
    }
}

/*
 * Titan Ridge host router (docs/ICM-TITAN-RIDGE.md 4, inferred): 1-2
 * lane (port A), 3-4 lane (port B, 4C only), 5 NHI and Upstream
 * Adapter, 6-7 not present to the CM, 8 PCIe Down for port A and 9 for
 * port B (the per-port PCIe Down numbers the Linux software CM hard-codes
 * for Titan Ridge), 10-11 DP IN (11 on 4C only). No USB3 adapters: a
 * Thunderbolt 3 router tunnels USB as PCIe to an xHCI in the device.
 * The Ice Lake host router reuses the 4C layout (docs/ICM-ICE-LAKE.md 4,
 * an emulator choice: Linux hard-codes no Ice Lake adapter numbers).
 */
static void tb3_host_tr(USB4Router *r, bool four_c)
{
    r->nports = four_c ? 2 : 1;
    set_lanes(r, 1, true);
    if (four_c) {
        set_lanes(r, 2, true);
    }
    set_adp(r, 5, USB4_ADP_HI, 0, TB3_NHI_MAX_HOPID);
    set_adp(r, 8, USB4_ADP_PCIE_DOWN, 1, TB3_PCIE_MAX_HOPID);
    set_adp(r, 10, USB4_ADP_DP_IN, 0, TB3_DP_MAX_HOPID);
    if (four_c) {
        set_adp(r, 9, USB4_ADP_PCIE_DOWN, 2, TB3_PCIE_MAX_HOPID);
        set_adp(r, 11, USB4_ADP_DP_IN, 0, TB3_DP_MAX_HOPID);
    }
    r->upstream_adapter = 5;
    r->max_adapter = 11;
}

/*
 * Host router, R17/R18: 1-2 lane (USB4 port 1), 3 NHI and Upstream
 * Adapter, 4 PCIe Down, 5 DP IN (Alpine Ridge LP), or the Titan Ridge
 * layout above. Device router, R21 (as the captured dock): 1-2 lane
 * (UFP), 3-4 lane (DFP), 5 NHI slot, 6 PCIe Up, 7 PCIe Down, 8-11 DP
 * OUT (9 and 10 disabled by the DROM). The DFP exists in the layout
 * even when daisy chaining is off (@ndfp 0).
 */
USB4Router *usb4_router_new_tb3(USB4Fabric *f, bool is_host, unsigned ndfp,
                                USB4Device *dev)
{
    USB4Router *r = g_new0(USB4Router, 1);
    unsigned i;

    r->fabric = f;
    r->is_host = is_host;
    r->dev = dev;
    r->dialect = USB4_DIALECT_TB3;
    r->rtd3 = true;
    if (is_host && f->cfg.tb3_host != USB4_TB3_HOST_AR_LP) {
        tb3_host_tr(r, usb4_tb3_host_two_ports(f->cfg.tb3_host));
    } else if (is_host) {
        r->nports = 1;
        set_lanes(r, 1, true);
        set_adp(r, 3, USB4_ADP_HI, 0, TB3_NHI_MAX_HOPID);
        set_adp(r, 4, USB4_ADP_PCIE_DOWN, 1, TB3_PCIE_MAX_HOPID);
        set_adp(r, 5, USB4_ADP_DP_IN, 0, TB3_DP_MAX_HOPID);
        r->upstream_adapter = 3;
        r->max_adapter = 5;
    } else {
        r->nports = 2;
        r->ndfp = MIN(ndfp, 1);
        set_lanes(r, 1, false);
        set_lanes(r, 2, true);
        r->up_port = &r->ports[0];
        set_adp(r, 5, USB4_ADP_HI, 0, TB3_NHI_MAX_HOPID);
        set_adp(r, 6, USB4_ADP_PCIE_UP, 1, TB3_PCIE_MAX_HOPID);
        set_adp(r, 7, USB4_ADP_PCIE_DOWN, 2, TB3_PCIE_MAX_HOPID);
        for (i = 8; i <= 11; i++) {
            set_adp(r, i, USB4_ADP_DP_OUT, 0, TB3_DP_MAX_HOPID);
        }
        r->upstream_adapter = 1;
        r->max_adapter = 11;
    }
    for (i = 0; i < r->nports; i++) {
        r->ports[i].router = r;
    }
    for (i = 0; i <= r->max_adapter; i++) {
        USB4Adapter *a = &r->adp[i];

        a->num = i;
        if (i > 0 && a->kind != USB4_ADP_NONE) {
            a->path = g_new0(uint32_t, 2 * (a->max_hop + 1));
        }
    }
    r->hp_timer = usb4_timer_new(usb4_fabric_hp_timer, r);
    return r;
}

/* ------------------------------------------------------------------ */
/* Reset values                                                         */
/* ------------------------------------------------------------------ */

static void load_image(uint32_t *cs, size_t store, const USB4Tb3Image *img)
{
    memset(cs, 0, store * sizeof(uint32_t));
    for (unsigned i = 0; i < img->nregs; i++) {
        cs[img->regs[i].off] = img->regs[i].val;
    }
}

static const USB4Tb3Image *adp_image(USB4Router *r, USB4Adapter *a)
{
    if (r->is_host && r->fabric->cfg.tb3_host != USB4_TB3_HOST_AR_LP) {
        /*
         * Titan Ridge: no capture, so every adapter reuses the captured
         * Alpine Ridge LP image of its kind (ICM-TITAN-RIDGE.md 4).
         */
        switch (a->kind) {
        case USB4_ADP_LANE:
            return a->lane ? &tb3_adp_host_lane1 : &tb3_adp_host_lane0;
        case USB4_ADP_HI: return &tb3_adp_host_nhi;
        case USB4_ADP_PCIE_DOWN: return &tb3_adp_host_pcie_down;
        case USB4_ADP_DP_IN: return &tb3_adp_host_dp_in;
        default: return NULL;
        }
    }
    if (r->is_host) {
        switch (a->num) {
        case 1: return &tb3_adp_host_lane0;
        case 2: return &tb3_adp_host_lane1;
        case 3: return &tb3_adp_host_nhi;
        case 4: return &tb3_adp_host_pcie_down;
        case 5: return &tb3_adp_host_dp_in;
        }
        return NULL;
    }
    switch (a->num) {
    case 1: return &tb3_adp_dev_lane0;
    case 2: return &tb3_adp_dev_lane1;
    case 3: return &tb3_adp_dev_dfp_lane0;
    case 4: return &tb3_adp_dev_dfp_lane1;
    case 5:
        return r->dma_port ? &tb3_adp_dev_sw_dma : NULL;
    case 6: return &tb3_adp_dev_pcie_up;
    case 7: return &tb3_adp_dev_pcie_down;
    case 11: return &tb3_adp_dev_dp_out11;
    case 8: case 9: case 10: return &tb3_adp_dev_dp_out;
    }
    return NULL;
}

static void adapter_reset(USB4Router *r, USB4Adapter *a)
{
    const USB4Tb3Image *img = adp_image(r, a);
    uint32_t *cs = a->cs;

    if (a->path) {
        memset(a->path, 0, 8 * (a->max_hop + 1));
        if (usb4_router_tb3_sw_cm(r)) {
            /* Power-on Path CS (usb4-tb3-sw-data.h, observed) */
            for (unsigned i = 0; i < ARRAY_SIZE(tb3_dev_sw_path); i++) {
                unsigned off = tb3_dev_sw_path[i].off & 0xff;

                if (tb3_dev_sw_path[i].off >> 8 == a->num &&
                    off < 2 * (a->max_hop + 1)) {
                    a->path[off] = tb3_dev_sw_path[i].val;
                }
            }
        }
    }
    a->reported_plugged = false;
    if (img) {
        load_image(cs, USB4_ADP_CS_STORE, img);
        a->cs_size = img->size;
    } else {
        /* Device NHI slot: header only, values as the host's NHI */
        memset(cs, 0, sizeof(a->cs));
        cs[1] = ((uint32_t)TB3_DEV_REV << 24) | 0x00081000;
        cs[3] = 1u << 31;
        cs[5] = TB3_NHI_MAX_HOPID | (TB3_NHI_MAX_HOPID << 11);
        a->cs_size = TB3_ADP_HDR_DWORDS;
    }
    if (a->kind != USB4_ADP_HI || !r->dma_port) {
        cs[0] = r->vendor_id | ((uint32_t)r->product_id << 16);
    }
    /* Adapter dword 3 bits 25:20: adapter number (all captured headers) */
    cs[3] = (cs[3] & ~(0x3fu << 20)) | ((uint32_t)a->num << 20);
    if (a->kind == USB4_ADP_HI && !r->dma_port) {
        /*
         * docs/ARCHITECTURE.md 4.2 deviation (ICM-PROTOCOL R18): without
         * the optional DMA port (R20) the NHI adapter is not NHI-typed,
         * so the client's DMA port probe of adapters 3, 5 and 7 finds
         * nothing. It reads as an inactive adapter with no capabilities.
         */
        cs[1] &= ~0xffu;
        cs[2] = 0;
        a->cs_size = TB3_ADP_HDR_DWORDS;
    }
    if (a->kind == USB4_ADP_PCIE_DOWN || a->kind == USB4_ADP_PCIE_UP) {
        cs[TB3_ADP_PCIE_CAP] &= ~(1u << 31);  /* Path Enable off */
    }
    if (a->kind == USB4_ADP_LANE && usb4_router_tb3_sw_cm(r)) {
        /*
         * Power-on Target Link Width single (observed 0x0814001c; the
         * P14s image holds the firmware CM's dual setting, 0x3c).
         */
        cs[TB3_ADP_LANE_CS1] = (cs[TB3_ADP_LANE_CS1] & ~0xffffu) | 0x001c;
    }
}

static void lc_uuid_init(USB4Router *r)
{
    uint32_t *cs = r->cs;

    if (r->is_host) {
        /* Host UUID: the fabric's configured UUID (5.1, R17) */
        for (unsigned i = 0; i < 4; i++) {
            cs[TB3_RTR_LC_UUID + i] =
                usb4_ld_le32(r->fabric->cfg.uuid.data + 4 * i);
        }
    } else if (usb4_router_tb3_sw_cm(r)) {
        /*
         * Software CM (docs/CAPTURE-VS-LINUX.md ADL-41, C3): the link
         * controller UUID is a fused one, unrelated to the DROM UID;
         * Linux reads it as the router's UUID (lc.c tb_lc_read_uuid) and
         * bolt identifies the device by it. By default each device gets
         * its own, derived from its DROM UID (unique per position and
         * serial within a host, stable across re-plugs) and the host's
         * discriminator (cfg.host_salt: two hosts with a default dock on
         * the same port differ) by a mixing function, so it is unrelated
         * to the DROM UID in form as on the real dock;
         * lc-uuid=captured gives the captured value. A uid replaces
         * dwords 0-1 either way.
         */
        uint64_t uid = r->dev ? usb4_device_uid(r->dev) : 0;
        bool captured = r->dev && usb4_device_lc_uuid_captured(r->dev);

        for (unsigned i = 0; i < 4; i++) {
            uint64_t x = (r->uuid ^ r->fabric->cfg.host_salt) +
                         0x9e3779b97f4a7c15ULL * (i + 1);

            /* splitmix64 finaliser */
            x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
            x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
            x ^= x >> 31;
            cs[TB3_RTR_LC_UUID + i] = captured ? tb3_sw_lc_uuid[i]
                                               : (uint32_t)x;
        }
        if (uid) {
            cs[TB3_RTR_LC_UUID] = (uint32_t)uid;
            cs[TB3_RTR_LC_UUID + 1] = uid >> 32;
        }
    } else {
        /*
         * Identity consistency rule (docs/ARCHITECTURE.md 4.2): the link
         * controller UUID is the DROM UID followed by all ones, as the
         * ICM reports it (ICM-PROTOCOL 4.4).
         */
        cs[TB3_RTR_LC_UUID] = (uint32_t)r->uuid;
        cs[TB3_RTR_LC_UUID + 1] = r->uuid >> 32;
        cs[TB3_RTR_LC_UUID + 2] = 0xffffffff;
        cs[TB3_RTR_LC_UUID + 3] = 0xffffffff;
    }
    cs[TB3_RTR_LC_UUID2] = cs[TB3_RTR_LC_UUID + 2];
    cs[TB3_RTR_LC_UUID2 + 1] = cs[TB3_RTR_LC_UUID + 3];
}

void usb4_router_tb3_reset(USB4Router *r)
{
    uint32_t *cs = r->cs;
    bool sw = usb4_router_tb3_sw_cm(r);

    /*
     * The TS3 Plus answers on its DMA port under a software CM (observed,
     * Framework 13: Linux reads the NVM version 44.0 through it). Under
     * the firmware CM the port stays off, the deviation of
     * docs/ARCHITECTURE.md 4.2 (ICM-PROTOCOL R18/R20).
     */
    r->dma_port = sw;
    load_image(cs, USB4_RTR_CS_STORE,
               r->is_host ? &tb3_rtr_host : &tb3_rtr_dev);
    if (sw) {
        /* Power-on values (usb4-tb3-sw-data.h, observed) */
        for (unsigned i = 0; i < ARRAY_SIZE(tb3_rtr_dev_sw_regs); i++) {
            cs[tb3_rtr_dev_sw_regs[i].off] = tb3_rtr_dev_sw_regs[i].val;
        }
    }
    cs[0] = r->vendor_id | ((uint32_t)r->product_id << 16);
    /*
     * Router dword 1 (5.1, 5.3): capability pointer, Upstream Adapter,
     * highest adapter, depth (written by the CM), revision. At power-on
     * the Upstream Port Number reads 0 until a software CM writes it
     * (observed: 0x0602c005, then 0x0612c105 as written).
     */
    cs[1] = (cs[1] & 0xff0000ffu) |
            ((uint32_t)(sw ? 0 : r->upstream_adapter) << 8) |
            ((uint32_t)r->max_adapter << 14);
    cs[2] = 0;
    /*
     * Route and configured bit. The firmware CM has configured the host
     * router before the OS driver loads (R17, captured 0x80000000); a
     * device router is configured by the CM that enumerates it.
     */
    cs[3] = r->is_host ? 1u << 31 : 0;
    /*
     * The link controller capability ends the chain (5.1 table). The
     * captured long header points further, at vendor registers this
     * model does not have under the firmware CM; under a software CM
     * they are there, read-only (usb4-tb3-sw-data.h).
     */
    if (!sw) {
        cs[TB3_RTR_LC_LONG] &= 0xffff0000u;
    }
    cs[TB3_RTR_EEPROM_CTL] &= ~(TB3_EE_CLK | TB3_EE_EN);
    cs[TB3_RTR_EEPROM_CTL] |= TB3_EE_CS | TB3_EE_DI;
    lc_uuid_init(r);

    memset(&r->eeprom, 0, sizeof(r->eeprom));
    r->eeprom.data_out = true;
    for (unsigned i = 0; i <= r->max_adapter; i++) {
        if (r->adp[i].kind != USB4_ADP_NONE) {
            adapter_reset(r, &r->adp[i]);
        }
    }
    for (unsigned i = 0; i < r->nports; i++) {
        r->ports[i].bonded = false;
        r->ports[i].bond_reported = false;
    }
    r->hpq_len = 0;
    r->hp_outstanding = false;
    r->pcie_trained = false;
    if (r->hp_timer) {
        usb4_timer_del(r->hp_timer);
    }
    trace_usb4_router_reset(rt_route(r), r->is_host);
}

/* ------------------------------------------------------------------ */
/* Access                                                               */
/* ------------------------------------------------------------------ */

unsigned usb4_router_tb3_cs_size(USB4Router *r, unsigned cs, USB4Adapter *a)
{
    switch (cs) {
    case USB4_CS_ROUTER:
        return usb4_router_tb3_sw_cm(r) ? TB3_SW_RTR_CS_SIZE
                                        : TB3_RTR_CS_SIZE;
    case USB4_CS_ADAPTER:
        return a->cs_size;
    case USB4_CS_PATH:
        return 2 * (a->max_hop + 1);
    default:
        return 0;
    }
}

bool usb4_router_tb3_range_ok(USB4Router *r, unsigned cs, unsigned addr,
                              unsigned n)
{
    /*
     * Under a software CM the Router CS has gaps (observed: 0x1ed-0x212,
     * 0x2ed-0x3ff, 0x402-0x43e are not accessible). An access must fall
     * inside one window.
     */
    if (cs != USB4_CS_ROUTER || !usb4_router_tb3_sw_cm(r) ||
        addr + n <= TB3_SW_RTR_WIN0_END ||
        (addr >= TB3_SW_RTR_WIN1_START && addr + n <= TB3_SW_RTR_WIN1_END)) {
        return true;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(tb3_sw_xwin); i++) {
        if (addr >= tb3_sw_xwin[i].start && addr + n <= tb3_sw_xwin[i].end) {
            return true;
        }
    }
    return false;
}

static int xreg_cmp(const void *key, const void *elem)
{
    unsigned off = *(const unsigned *)key;
    const USB4Tb3Reg *e = elem;

    return off < e->off ? -1 : off > e->off;
}

/*
 * Read-only captured vendor capabilities above the stored range (VSEC 7,
 * 9 and 10 after the link controller, usb4-tb3-sw-data.h).
 */
static uint32_t xreg_read(unsigned off)
{
    const USB4Tb3Reg *e = bsearch(&off, tb3_rtr_dev_sw_xregs,
                                  ARRAY_SIZE(tb3_rtr_dev_sw_xregs),
                                  sizeof(tb3_rtr_dev_sw_xregs[0]), xreg_cmp);

    return e ? e->val : 0;
}

bool usb4_router_tb3_mask(USB4Router *r, USB4Adapter *a, unsigned cs,
                          unsigned off, uint32_t *mask)
{
    bool sw = usb4_router_tb3_sw_cm(r);

    *mask = 0;
    if (cs == USB4_CS_ROUTER) {
        switch (off) {
        case 1:
            /* Depth; a software CM also writes the Upstream Port Number */
            *mask = sw ? 0x00703f00 : 0x00700000;
            break;
        case 2:
            *mask = 0xffffffff;                /* Route low */
            break;
        case 3:
            *mask = 0x80ffffff;                /* Route high, configured */
            break;
        case 4:
            /*
             * Notification Timeout (Linux switch.c tb_switch_configure
             * writes 0xff; observed 0x0200000a, then 0x020000ff).
             */
            *mask = sw ? 0x000000ff : 0;
            break;
        case TB3_RTR_PE_CS1:
            *mask = sw ? TB3_PE_CS1_RW : 0;
            break;
        case TB3_RTR_EEPROM_CTL:
            /* 5.4: clock, chip select, data out, enable */
            *mask = TB3_EE_CLK | TB3_EE_CS | TB3_EE_DO | TB3_EE_EN;
            break;
        case TB3_RTR_LC_SX_CTRL0:
        case TB3_RTR_LC_SX_CTRL1:
            *mask = sw ? TB3_LC_SX_CTRL_RW : 0;
            break;
        }
        return true;
    }
    if ((a->kind == USB4_ADP_PCIE_DOWN || a->kind == USB4_ADP_PCIE_UP) &&
        off == TB3_ADP_PCIE_CAP) {
        *mask = 1u << 31;                      /* Path Enable */
    }
    if (a->kind == USB4_ADP_HI && r->dma_port && off == TB3_DMA_IN) {
        *mask = 0xffffffff;                    /* DMA port inbound word */
    }
    if (sw && a->kind == USB4_ADP_LANE && off == TB3_ADP_LANE_CS1) {
        /*
         * Target Link Width, bits 5:4 as in LANE_ADP_CS_1 (Spec Table
         * 8-12). Observed: 0x0814001c, 0x0814003c written for bonding.
         * On lane 0 of the downstream port also Lane Bonding, bit 15:
         * the CM bonds the link to a chained router there (observed,
         * linux-ts3plus-orico: 0x0814803c on 3:3, then 3:4 unplugged).
         */
        *mask = 0x00000030 |
                (a->port->dfp && a->lane == 0 ? 1u << 15 : 0);
    }
    return true;
}

/*
 * Lane adapter link state, captured linked (snapshot 6) and unlinked
 * (snapshot 7) values: adapter dword 3 bits 7:0, dword 4, and lane
 * capability dword 1, whose state (31:26), width (25:20) and speed
 * (19:16) fields read 2 / dual / 4 when linked and 7 / single / 4 when
 * not. Under the firmware CM the two lanes of a link are always bonded.
 */
static uint32_t lane_read(USB4Adapter *a, unsigned off, uint32_t v)
{
    bool up = usb4_lane_up(a);

    /* Firmware-managed peers do not negotiate bonding through XDomain. */
    if (a->port->peer_connected) {
        if (off == TB3_ADP_LANE_CS1 - 1) {
            return (v & ~(0x3fu << 20)) | (1u << 20);
        }
        if (off == TB3_ADP_LANE_CS1) {
            return up ? 0x0814001c : 0x1c14001c;
        }
    }

    if (usb4_router_tb3_sw_cm(a->port->router)) {
        /*
         * Software CM (observed on the Framework 13): the link comes up
         * as two single lanes of 60 credits each (dword 3 bits 7:0 0x3c,
         * dword 4 0x03c00000, state 2 / single / speed 4). Once the USB4
         * host bonds them, lane 0 reads 0x78 / 0x07800000 / dual and
         * lane 1 0 / 0. Unlinked lanes read state 7 / single / speed 8
         * (0x1c18001c). The low half of the lane capability dword keeps
         * Target Link Width.
         */
        bool x2 = up && a->port->bonded;

        switch (off) {
        case 3:
            return (v & ~0xffu) | (x2 ? (a->lane ? 0x00 : 0x78) : 0x3c);
        case 4:
            return x2 ? (a->lane ? 0 : 0x07800000) : 0x03c00000;
        case TB3_ADP_LANE_CS1:
            return (v & 0xffff) |
                   (up ? (x2 ? 0x08240000 : 0x08140000) : 0x1c180000);
        }
        return v;
    }
    switch (off) {
    case 3:
        return (v & ~0xffu) | (up ? (a->lane ? 0x00 : 0x78) : 0x3c);
    case 4:
        return up ? (a->lane ? 0 : 0x07800000) : 0x03c00000;
    case TB3_ADP_LANE_CS1:
        return up ? 0x0824003c : 0x1c14001c;
    }
    return v;
}

uint32_t usb4_router_tb3_read_dw(USB4Router *r, USB4Adapter *a, unsigned cs,
                                 unsigned off)
{
    uint32_t v;

    if (cs == USB4_CS_ROUTER) {
        if (off >= USB4_RTR_CS_STORE) {
            return xreg_read(off);
        }
        v = r->cs[off];
        if (off == TB3_RTR_EEPROM_CTL && (v & TB3_EE_EN)) {
            /*
             * Observed under the software CM (Framework) and the
             * firmware CM (P14s trace, host and dock: 0x0002218e, then
             * 0x14, 0x11, 0x19 ... after enabling, 0x0002218a after
             * disabling; tests/usb4/run-ar-conformance.sh): while
             * bit-banging is enabled the dword reads only the CM's
             * control bits and the data line; the idle value is back
             * once it is disabled.
             */
            v = (v & (TB3_EE_CLK | TB3_EE_CS | TB3_EE_DO | TB3_EE_EN)) |
                (r->eeprom.data_out ? TB3_EE_DI : 0);
        } else if (off == TB3_RTR_EEPROM_CTL) {
            v = (v & ~TB3_EE_DI) | (r->eeprom.data_out ? TB3_EE_DI : 0);
        }
        return v;
    }
    v = a->cs[off];
    if (a->kind == USB4_ADP_LANE) {
        v = lane_read(a, off, v);
        if (off == TB3_ADP_LANE_CS1 && usb4_lane_up(a)) {
            if (usb4_link_gen2(a->port)) {
                v = (v & ~(15u << 16)) | (8u << 16);
            }
            if (usb4_link_single(a->port)) {
                v = (v & ~(63u << 20)) | (1u << 20);
            }
        }
    } else if ((a->kind == USB4_ADP_PCIE_DOWN ||
                a->kind == USB4_ADP_PCIE_UP) && off == TB3_ADP_PCIE_CAP) {
        /*
         * Captured: 0xc6210400 with the tunnel up (both ends), 0x01260400
         * on an idle PCIe adapter. Bit 31 is the stored Path Enable.
         */
        v = (v & (1u << 31)) |
            (usb4_fabric_adapter_up(r, a) ? TB3_PCIE_CAP_UP :
             usb4_router_tb3_sw_cm(r) && !r->pcie_trained ?
             TB3_PCIE_CAP_RESET : TB3_PCIE_CAP_IDLE);
    }
    return v;
}

/* ------------------------------------------------------------------ */
/* EEPROM bit-bang, docs/ICM-PROTOCOL.md 5.4, R19                       */
/* ------------------------------------------------------------------ */

static uint8_t eeprom_byte(USB4Router *r, uint32_t addr)
{
    uint32_t base = r->cs[TB3_RTR_DROM_OFF];

    if (r->drom && addr >= base && addr - base < r->drom_len) {
        return r->drom[addr - base];
    }
    return 0xff;            /* erased */
}

/*
 * A 25-series SPI EEPROM: after chip select, 8 command bits and 16
 * address bits are sampled MSB first on rising clock edges; for the
 * read command each further rising edge puts the next data bit, MSB
 * first, on the data-in line, and the address auto-increments.
 */
static void eeprom_ctl(USB4Router *r, uint32_t old, uint32_t new)
{
    bool was = (old & TB3_EE_EN) && !(old & TB3_EE_CS);
    bool on = (new & TB3_EE_EN) && !(new & TB3_EE_CS);

    if (!on) {
        if (was) {
            trace_usb4_tb3_eeprom(rt_route(r), "deselect", r->eeprom.cmd,
                                  r->eeprom.addr);
        }
        r->eeprom.active = false;
        r->eeprom.data_out = true;
        return;
    }
    if (!was || !r->eeprom.active) {
        memset(&r->eeprom, 0, sizeof(r->eeprom));
        r->eeprom.active = true;
        /*
         * The data line while the command is clocked in: low (observed
         * on the dock under the software CM and on the P14s host and
         * dock under the firmware CM: 0x14, 0x10 and 0x11 read back
         * until the first data bit).
         */
        r->eeprom.data_out = false;
    }
    if ((old & TB3_EE_CLK) || !(new & TB3_EE_CLK)) {
        return;             /* not a rising edge */
    }
    if (r->eeprom.nbits < 24) {
        r->eeprom.shift_in = (r->eeprom.shift_in << 1) |
                             !!(new & TB3_EE_DO);
        if (++r->eeprom.nbits == 24) {
            r->eeprom.cmd = r->eeprom.shift_in >> 16;
            r->eeprom.addr = r->eeprom.shift_in & 0xffff;
            r->eeprom.out_byte = r->eeprom.cmd == TB3_EE_SPI_READ ?
                                 eeprom_byte(r, r->eeprom.addr) : 0xff;
            r->eeprom.out_bit = 0;
            trace_usb4_tb3_eeprom(rt_route(r), "command", r->eeprom.cmd,
                                  r->eeprom.addr);
        }
        return;
    }
    r->eeprom.data_out = (r->eeprom.out_byte >> (7 - r->eeprom.out_bit)) & 1;
    if (++r->eeprom.out_bit == 8) {
        r->eeprom.addr++;
        r->eeprom.out_byte = r->eeprom.cmd == TB3_EE_SPI_READ ?
                             eeprom_byte(r, r->eeprom.addr) : 0xff;
        r->eeprom.out_bit = 0;
    }
}

/* ------------------------------------------------------------------ */
/* DMA port, docs/ICM-PROTOCOL.md 5.2, R20                              */
/* ------------------------------------------------------------------ */

/*
 * The router's flash as the DMA port reads it. The dwords a CM reads on
 * the real dock are observed (NVM version 44.0 at 0x08, the flash size
 * dwords at 0x44): 0x10440000, 0xaaaa2b2d, 0x0428a804 (Framework and
 * P14s captures). Everything else is the SPI part the EEPROM bit-bang
 * interface reads, so the DROM sits at the same offset (router dword
 * 0x34) as there [inferred: on the P14s host the DMA port's flash holds
 * the DROM at 0x210, which is that offset; no capture reads the dock's
 * DROM through its DMA port].
 *
 * The dword at 0x734 is the eGPU configuration Windows' built-in CM reads
 * from every Thunderbolt 3 router (DMA port flash read 0x21000734): bit 8
 * set means a GPU sits behind the router, and bits 11:9, the downstream
 * bridge the GPU is behind, must be 0-6 or the router fails to start
 * (Code 10). An erased dword (0xffffffff) fails that check. The TS3
 * Plus is a dock, not an eGPU enclosure, so bit 8 is clear and the dword
 * reads 0 [inferred: from the Windows driver, no capture reads it; the
 * other bits are unknown].
 */
static uint8_t dma_flash_byte(USB4Router *r, uint32_t addr)
{
    static const struct {
        uint32_t addr, val;
    } fixed[] = {
        { 0x08, 0x10440000 }, { 0x44, 0xaaaa2b2d }, { 0x48, 0x0428a804 },
        { 0x734, 0x00000000 },
    };

    for (unsigned i = 0; i < ARRAY_SIZE(fixed); i++) {
        if (addr >= fixed[i].addr && addr < fixed[i].addr + 4) {
            return fixed[i].val >> (8 * (addr - fixed[i].addr));
        }
    }
    return eeprom_byte(r, addr);
}

/*
 * A request is posted by writing the inbound word with bit 0 set: bits
 * 31:28 command, 27:24 dword count (0 means 16), 23:2 dword address. The
 * port clears bit 0 and posts the outbound word: bit 29 valid, 7:4 the
 * command, 3:0 status (observed: 0x22000045 written, 0x22000044 and
 * 0x20000020 read back, then the data window). Flash read is the only
 * command (R20); the others complete with an access error [inferred].
 * The answer is there by the next read (the real dock took one extra
 * poll on the P14s, which no CM depends on).
 */
static void dma_port_request(USB4Router *r, USB4Adapter *a, uint32_t in)
{
    unsigned cmd = in >> 28;
    unsigned n = (in >> 24) & 0xf;
    uint32_t addr = in & TB3_DMA_IN_ADDR;
    unsigned status = 0;

    n = n ? n : 16;
    if (cmd == TB3_DMA_CMD_READ) {
        for (unsigned i = 0; i < n; i++) {
            uint32_t v = 0;

            for (unsigned b = 0; b < 4; b++) {
                v |= (uint32_t)dma_flash_byte(r, addr + 4 * i + b) << (8 * b);
            }
            a->cs[TB3_DMA_DATA + i] = v;
        }
    } else {
        status = TB3_DMA_ST_ACCESS;
    }
    a->cs[TB3_DMA_IN] = in & ~TB3_DMA_IN_REQ;
    a->cs[TB3_DMA_OUT] = TB3_DMA_OUT_VALID | (cmd << 4) | status;
    trace_usb4_tb3_dma_port(rt_route(r), cmd, n, addr, status);
}

void usb4_router_tb3_side_effect(USB4Router *r, USB4Adapter *a, unsigned cs,
                                 unsigned off, uint32_t old, uint32_t new)
{
    uint64_t route = rt_route(r);

    if (cs == USB4_CS_ADAPTER && a && a->kind == USB4_ADP_HI &&
        r->dma_port && off == TB3_DMA_IN && (new & TB3_DMA_IN_REQ)) {
        dma_port_request(r, a, new);
        return;
    }

    if (cs == USB4_CS_ADAPTER && a && a->kind == USB4_ADP_LANE &&
        off == TB3_ADP_LANE_CS1 && (new & (1u << 15))) {
        usb4_router_lane_bond(r, a);
        return;
    }
    if (cs != USB4_CS_ROUTER) {
        return;
    }
    switch (off) {
    case 3:
        if (!(old & (1u << 31)) && (new & (1u << 31))) {
            trace_usb4_router_state(route, "enumerated", 1);
            if (usb4_router_tb3_sw_cm(r)) {
                /*
                 * Observed (CAPTURE-VS-LINUX.md ADL-39): a few ms after a
                 * software CM configured it, the TS3 Plus sends plug
                 * events for adapters 9, 2 and 10 (DP OUT, Upstream
                 * Facing Port lane 1, DP OUT). Linux acknowledges and
                 * ignores them. With a router on its downstream port,
                 * the plug events of lanes 3 and 4 come after those
                 * (observed, linux-ts3plus-orico: 9, 2, 10, then 3 and
                 * 4 about 90 ms later).
                 */
                static const uint8_t ev[] = { 9, 2, 10 };

                for (unsigned i = 0; i < ARRAY_SIZE(ev); i++) {
                    if (ev[i] <= r->max_adapter &&
                        r->adp[ev[i]].kind != USB4_ADP_NONE) {
                        tb3_hp_event(r, &r->adp[ev[i]], false);
                    }
                }
            }
            usb4_fabric_hp_enumerated(r);
        } else if ((old ^ new) & (1u << 31)) {
            trace_usb4_router_state(route, "enumerated", 0);
        }
        break;
    case TB3_RTR_EEPROM_CTL:
        eeprom_ctl(r, old, new);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* Accessors                                                            */
/* ------------------------------------------------------------------ */

unsigned usb4_adapter_pcie_cap(USB4Adapter *a)
{
    /* only tb3 and intel-adl adapters set cs_size; intel-adl has xcs */
    bool tb3 = a->cs_size != 0 && !a->xcs;

    return tb3 ? TB3_ADP_PCIE_CAP : USB4_ADP_CAP_PCIE;
}

void usb4_router_tb3_uuid(USB4Router *r, uint8_t out[16])
{
    if (!r->is_host) {
        /* R11: the DROM UID, then all ones (not the link controller's) */
        for (unsigned i = 0; i < 8; i++) {
            out[i] = r->uuid >> (8 * i);
            out[8 + i] = 0xff;
        }
        return;
    }
    for (unsigned i = 0; i < 4; i++) {
        usb4_st_le32(out + 4 * i, r->cs[TB3_RTR_LC_UUID + i]);
    }
}

unsigned usb4_adapter_lane_cs1(USB4Adapter *a)
{
    return a->port && a->port->router->dialect == USB4_DIALECT_TB3 ?
           TB3_ADP_LANE_CS1 : USB4_ADP_CAP_LANE + 1;
}

void usb4_router_tb3_bonded(USB4Router *r)
{
    /*
     * Observed (CAPTURE-VS-LINUX.md ADL-46): after the USB4 host bonded
     * the link, the TS3 Plus reports lane 1 (adapter 2) unplugged.
     */
    if (usb4_router_tb3_sw_cm(r) && r->up_port) {
        tb3_hp_event(r, r->up_port->lane[1], true);
    }
}

uint16_t usb4_router_link_info(USB4Router *r)
{
    USB4Router *x = r;
    USB4Port *dfp = NULL;
    unsigned depth = 0;

    while (x && !x->is_host) {
        dfp = x->up_port->partner;
        x = dfp ? dfp->router : NULL;
        depth++;
    }
    if (!x || !dfp) {
        return 0;
    }
    return (dfp->lane[0]->num & 7) | (depth << 4);
}
