/*
 * USB4 router model: the asm4242 host model, an ASMedia ASM4242 discrete
 * USB4 host router as found on AM5 X870 / X870E boards, built from
 * public sources only (docs/research/AM5-USB4.md, docs/USB4-HOSTS.md 5).
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. There is no capture of
 * this chip: no register image, no trace. The router is therefore the
 * spec-derived router of usb4-router.c (USB4 Specification 2.0 chapter
 * 8) with:
 *
 *  - the router identity 174c:2428 published with the Linux quirk patch
 *    for this host (AM5-USB4.md 2.3, [lkml], confidence high);
 *  - two USB4 ports with an inferred adapter layout (lanes 1-4, then DP
 *    IN, Host Interface, PCIe Down and USB3 Gen X Down adapters at
 *    configurable numbers; AM5-USB4.md 8 "adapter numbers [unk]");
 *  - two DP IN adapters without a DP source (M11, [vendor] two DP sink
 *    inputs), answering the DP resource router operations;
 *  - an NVM readable through the NVM Sector Size and NVM Read router
 *    operations, holding only the version and date dwords at the
 *    ASMedia offsets, so a CM reports the published NVM version
 *    (200011.250708 [lkml][pub], medium);
 *  - the vendor quirks of AM5-USB4.md 2.3 / M6 as options: a Host
 *    Interface adapter path whose Pending Packets bit never clears once
 *    the path is torn down (quirk a), and 174 lane adapter buffers with a
 *    baMaxHI of 32 (quirk c). Quirk b (Tx E2E credits) is a host
 *    interface behaviour, in usb4-host.c.
 *
 * Everything else (TMU, CLx, sideband, DROM content, router operations
 * not listed) is the minimal router's behaviour and is [unk] for the
 * real chip.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "usb4-fabric-int.h"
#include "trace.h"

#define ASM_LANE_BUFFERS        174     /* quirk c, [lkml] */
#define ASM_BA_MAX_HI           32      /* quirk c, [lkml] */
#define ASM_DEF_LANE_BUFFERS    120     /* minimal router figures */
#define ASM_DEF_BA_MAX_HI       14
#define ASM_DP_MAX_HOPID        9       /* [inf] same as captured ADL DP IN */
#define ASM_ADP_CAP_DP          0x10    /* ADP_DP_CS_0 */
#define ASM_ADP_CAP_DP_LEN      9       /* ADP_DP_CS_0..8, USB4 v1 */
#define ASM_NVM_SECTOR_SIZE     0x1000  /* [inf] 4 KiB */
#define ASM_NVM_DATE_OFF        0x1c    /* byte offsets, AM5-USB4.md 3 */
#define ASM_NVM_VERSION_OFF     0x28
#define ASM_NVM_SIZE            (512 * 1024)

/* PATH_CS_1 Pending Packets (Spec Table 8-22/8-23) */
#define PATH_PENDING            (1u << 28)
#define PATH_VALID              (1u << 31)

enum {
    ROP_QUERY_DP_RESOURCE = 0x10,
    ROP_ALLOC_DP_RESOURCE = 0x11,
    ROP_DEALLOC_DP_RESOURCE = 0x12,
    ROP_NVM_READ = 0x22,
    ROP_NVM_SECTOR_SIZE = 0x25,
    ROP_BUFFER_ALLOC = 0x33,
};

/* ------------------------------------------------------------------ */
/* Configuration                                                        */
/* ------------------------------------------------------------------ */

bool usb4_asm_config_check(const USB4AsmConfig *c, Error **errp)
{
    /* adapter -> owner, 0 free; lanes 1-4 are fixed */
    uint8_t used[USB4_MAX_ADAPTERS] = { [1] = 1, [2] = 1, [3] = 1, [4] = 1 };
    const struct { const char *name; uint8_t first, count; } blk[] = {
        { "asm-adp-dp", c->adp_dp, c->adp_dp ? 2 : 0 },
        { "asm-adp-hi", c->adp_hi, 1 },
        { "asm-adp-pcie", c->adp_pcie, 2 },
        { "asm-adp-usb3", c->adp_usb3, 2 },
    };

    for (unsigned i = 0; i < ARRAY_SIZE(blk); i++) {
        if (!blk[i].count) {
            continue;
        }
        if (blk[i].first < 5 ||
            blk[i].first + blk[i].count - 1 >= USB4_MAX_ADAPTERS) {
            error_setg(errp, "usb4-host: %s=%u: adapters 5..%u only (1-4 "
                       "are the lane adapters)", blk[i].name, blk[i].first,
                       USB4_MAX_ADAPTERS - blk[i].count);
            return false;
        }
        for (unsigned k = 0; k < blk[i].count; k++) {
            if (used[blk[i].first + k]) {
                error_setg(errp, "usb4-host: %s=%u overlaps another adapter",
                           blk[i].name, blk[i].first);
                return false;
            }
            used[blk[i].first + k] = 1;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Layout                                                               */
/* ------------------------------------------------------------------ */

static void asm_adapter(USB4Router *r, unsigned num, USB4AdpKind kind,
                        unsigned usb4_port, unsigned max_hop)
{
    USB4Adapter *a = &r->adp[num];

    a->kind = kind;
    a->usb4_port = usb4_port;
    a->max_hop = max_hop;
    r->max_adapter = MAX(r->max_adapter, num);
}

/*
 * Inferred layout (AM5-USB4.md 8): Spec 5.2.x only requires lane
 * adapters of a port to be consecutive and PCIe / USB3 adapters to pair
 * with USB4 ports in increasing order (Guide 3.2.2). The default puts
 * them in the order the captured Intel integrated host uses (lanes, DP
 * IN, Host Interface, PCIe Down, USB3 Down), without its unused
 * adapters 10-11. A CM must discover them, never hard-code them.
 */
void usb4_router_asm_layout(USB4Router *r, const USB4AsmConfig *c)
{
    r->asm4242 = true;
    r->nports = 2;
    r->max_adapter = 4;
    for (unsigned p = 1; p <= 2; p++) {
        USB4Port *port = &r->ports[p - 1];

        port->index = p;
        port->dfp = true;
        for (unsigned l = 0; l < 2; l++) {
            USB4Adapter *a = &r->adp[2 * p - 1 + l];

            a->kind = USB4_ADP_LANE;
            a->lane = l;
            a->port = port;
            a->max_hop = USB4_LANE_MAX_HOPID;
            port->lane[l] = a;
        }
    }
    if (c->adp_dp) {
        asm_adapter(r, c->adp_dp, USB4_ADP_DP_IN, 0, ASM_DP_MAX_HOPID);
        asm_adapter(r, c->adp_dp + 1, USB4_ADP_DP_IN, 0, ASM_DP_MAX_HOPID);
    }
    asm_adapter(r, c->adp_hi, USB4_ADP_HI, 0, USB4_HOST_IF_TOTAL_PATHS - 1);
    r->upstream_adapter = c->adp_hi;
    for (unsigned p = 1; p <= 2; p++) {
        asm_adapter(r, c->adp_pcie + p - 1, USB4_ADP_PCIE_DOWN, p,
                    USB4_PCIE_MAX_HOPID);
        asm_adapter(r, c->adp_usb3 + p - 1, USB4_ADP_USB3_DOWN, p,
                    USB4_USB3_MAX_HOPID);
    }
}

/*
 * Reset values on top of the shared adapter_reset(): DP IN adapters
 * (Spec Table 8-10 type 0E0101h, DP Adapter Capability Table 8-17 with
 * ADP_DP_CS_0..8 as a USB4 1.0 router has) and the lane buffer figure.
 */
void usb4_router_asm_adapter_reset(USB4Router *r, USB4Adapter *a)
{
    const USB4AsmConfig *c = &r->fabric->cfg.asm4242;
    uint32_t *cs = a->cs;

    switch (a->kind) {
    case USB4_ADP_LANE:
        cs[4] = (cs[4] & ~(0x3ffu << 20)) |
                (uint32_t)(c->quirk_credits ? ASM_LANE_BUFFERS
                                            : ASM_DEF_LANE_BUFFERS) << 20;
        break;
    case USB4_ADP_DP_IN:
        cs[1] = ASM_ADP_CAP_DP;
        cs[2] = 0x010e0101;
        cs[ASM_ADP_CAP_DP] = USB4_CAP_PROTO << 8;
        /*
         * DP_LOCAL_CAP: protocol adapter version 1, DPCD 1.4, HBR3,
         * 4 lanes, MST ([vendor] DP 1.4a, HBR3, 4 lanes per sink).
         */
        cs[ASM_ADP_CAP_DP + 4] = 0x1 | (0x4 << 4) | (0x3 << 8) | (0x2 << 12) |
                                 (1u << 15);
        break;
    default:
        break;
    }
}

bool usb4_router_asm_adp_mask(USB4Adapter *a, unsigned off, uint32_t *mask)
{
    static const uint32_t dp[ASM_ADP_CAP_DP_LEN] = {
        0xc07f0000,     /* ADP_DP_CS_0: VE, AE, Video HopID */
        0x0003f87f,     /* ADP_DP_CS_1: AUX HopIDs */
        0x00000408,     /* ADP_DP_CS_2: SW Link Init, CM Ack */
        0x00000600,     /* ADP_DP_CS_3: HPD Output Clear/Set */
        0,              /* DP_LOCAL_CAP */
        0xffffffff,     /* DP_REMOTE_CAP, written by the CM */
        0,              /* DP_STATUS */
        0,              /* DP_COMMON_CAP */
        0,              /* ADP_DP_CS_8 */
    };

    if (a->kind != USB4_ADP_DP_IN || off < ASM_ADP_CAP_DP ||
        off >= ASM_ADP_CAP_DP + ASM_ADP_CAP_DP_LEN) {
        return false;
    }
    *mask = dp[off - ASM_ADP_CAP_DP];
    return true;
}

/* ------------------------------------------------------------------ */
/* Router operations (Spec 8.3.1)                                       */
/* ------------------------------------------------------------------ */

/*
 * NVM dword at byte offset @off. Only the two dwords the ASMedia NVM
 * version format uses are populated (AM5-USB4.md 3, [code] nvm.c
 * behaviour: version and date each a 24-bit value stored with its first
 * and last byte swapped); everything else reads 0.
 */
static uint32_t asm_nvm_swap24(uint32_t v)
{
    return ((v >> 16) & 0xff) | (v & 0xff00) | ((v & 0xff) << 16);
}

static uint32_t asm_nvm_dw(const USB4AsmConfig *c, uint32_t off)
{
    switch (off) {
    case ASM_NVM_VERSION_OFF:
        return asm_nvm_swap24(c->nvm_version);
    case ASM_NVM_DATE_OFF:
        return asm_nvm_swap24(c->nvm_date);
    default:
        return 0;
    }
}

bool usb4_router_asm_op(USB4Router *r, unsigned op, uint32_t *meta,
                        uint32_t *data, unsigned *status, bool *ons)
{
    const USB4AsmConfig *c = &r->fabric->cfg.asm4242;

    switch (op) {
    case ROP_QUERY_DP_RESOURCE:
    case ROP_ALLOC_DP_RESOURCE:
    case ROP_DEALLOC_DP_RESOURCE: {
        /*
         * Spec 8.3.1.2: Metadata is the DP IN adapter number. No DP
         * source exists, so availability is always granted. [inf]
         */
        USB4Adapter *a = usb4_router_adapter(r, *meta & 0x3f);

        *status = a && a->kind == USB4_ADP_DP_IN ? 0 : 1;
        return true;
    }
    case ROP_NVM_SECTOR_SIZE:
        if (!c->nvm_version) {
            *ons = true;
            return true;
        }
        *meta = ASM_NVM_SECTOR_SIZE;
        return true;
    case ROP_NVM_READ: {
        /*
         * Spec 8.3.1.2.3: Metadata [23:2] dword address, [27:24] dword
         * count (0: 16). Data[] receives the dwords.
         */
        uint32_t addr = *meta & 0x00fffffc;
        unsigned n = (*meta >> 24) & 0xf;

        if (!c->nvm_version) {
            *ons = true;
            return true;
        }
        n = n ? n : 16;
        if (addr + 4 * n > ASM_NVM_SIZE) {
            *status = 1;
            return true;
        }
        for (unsigned i = 0; i < n; i++) {
            data[i] = asm_nvm_dw(c, addr + 4 * i);
        }
        return true;
    }
    case ROP_BUFFER_ALLOC: {
        /*
         * Spec 8.3.1.3.4, Table 8-58: USB3 32, DP AUX 1, DP main 18,
         * PCIe 32 as on the minimal router [unk]; baMaxHI 32 with quirk c
         * ([lkml] credit-clamp patch), else the minimal router's 14.
         */
        unsigned lane = (r->caps_enabled & (1u << 3)) ? *meta & 0x3f : 0;
        unsigned hi = c->quirk_credits ? ASM_BA_MAX_HI : ASM_DEF_BA_MAX_HI;

        memset(data, 0, 16 * 4);
        data[0] = 0x00200001;
        data[1] = 0x00010002;
        data[2] = 0x00120003;
        data[3] = 0x00200004;
        data[4] = 0x0005 | (hi << 16);
        *meta = 5 | (lane << 8);
        return true;
    }
    default:
        return false;
    }
}

/* ------------------------------------------------------------------ */
/* Path configuration space                                             */
/* ------------------------------------------------------------------ */

/*
 * Quirk a ([lkml] Fan Ye v3, AM5-USB4.md 2.3): on the Host Interface
 * adapter, Pending Packets (PATH_CS_1 bit 28) is set when a CM clears
 * Valid on a path that was valid, and never clears again, so a CM that
 * waits for it to drain (Guide 5.x path teardown) waits out its whole
 * timeout. The model latches it until the entry is made valid again or
 * the router is reset [inf: the patch only says it never clears]. Without
 * the quirk the model drains at once, like the minimal router.
 */
void usb4_router_asm_path_written(USB4Router *r, USB4Adapter *a,
                                  unsigned off, uint32_t old, uint32_t new)
{
    unsigned hop = off / 2;

    if (a->kind != USB4_ADP_HI || (off & 1) || hop == 0 ||
        !r->fabric->cfg.asm4242.quirk_pending) {
        return;
    }
    if ((old & PATH_VALID) && !(new & PATH_VALID)) {
        a->path[off + 1] |= PATH_PENDING;
        trace_usb4_router_state(usb4_router_topology(r), "asm-pending-stuck",
                                hop);
    } else if (!(old & PATH_VALID) && (new & PATH_VALID)) {
        a->path[off + 1] &= ~PATH_PENDING;
    }
}
