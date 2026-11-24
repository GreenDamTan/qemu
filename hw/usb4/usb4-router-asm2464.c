/*
 * USB4 router model: the asm2464 device router model, the ASMedia
 * ASM2464PD of an ORICO AAGM2-U4 USB4 NVMe enclosure as captured on a
 * Framework Laptop 13 (12th gen), docs/captures/ORICO-ASM2464.md.
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. Register semantics are
 * the shared ones of usb4-router.c (USB4 Specification 2.0 chapter 8);
 * this file supplies the captured adapter layout, reset values and DROM
 * (usb4-asm2464-data.h, generated from observed data), and the router
 * operation, sideband and Router Ready behaviour observed in the
 * capture's trace (tests/captures/framework13-12th/linux-orico). Every
 * statement below is observed unless it says inferred.
 */

#include "qemu/osdep.h"
#include "usb4-fabric-int.h"
#include "trace.h"
#include "usb4-asm2464-data.h"

static const USB4Image asm2464_image = {
    .rtr = asm2464_rtr_regs,
    .nrtr = ARRAY_SIZE(asm2464_rtr_regs),
    .rtr_cs_size = ASM2464_RTR_CS_SIZE,
    .rtr_tmu = ASM2464_RTR_TMU,     /* TMU capability at 0xc0, not 0x1b */
    .adp = asm2464_adapters,
    .max_adapter = ASM2464_MAX_ADAPTER,
};

/*
 * Router Ready (ROUTER_CS_6 bit 24) after ROUTER_CS_3.Enumerated is set:
 * the capture reads 0 0.4 ms after the write and 1 with Configuration
 * Ready about 400 ms later (Spec 6.7 tSetRR). The delay is inferred
 * inside that window.
 */
#define ASM2464_RR_DELAY_MS 5

static void rr_timer(void *opaque)
{
    USB4Router *r = opaque;

    if (usb4_router_enumerated(r) && !(r->cs[6] & (1u << 24))) {
        r->cs[6] |= 1u << 24;
        trace_usb4_router_state(usb4_router_topology(r), "router-ready", 1);
    }
}

/*
 * After the link to the router drops while it stays connected (a
 * Downstream Port Reset), the ASM2464 comes back about 590 ms later:
 * Linux released DPR at 74.639 s and the host router reported the plug
 * at 75.233 s, and the router answered as freshly reset. The model holds
 * the link that long from the link loss.
 */
#define ASM2464_LINK_DELAY_MS 590

static void link_timer(void *opaque)
{
    USB4Router *r = opaque;
    USB4Port *ufp = &r->ports[0];

    if (ufp->link_hold) {
        ufp->link_hold = false;
        trace_usb4_router_state(usb4_router_topology(r), "link-hold", 0);
        usb4_fabric_port_changed(ufp);
    }
}

void usb4_router_asm2464_link_lost(USB4Router *r)
{
    r->ports[0].link_hold = true;
    trace_usb4_router_state(usb4_router_topology(r), "link-hold", 1);
    usb4_timer_mod_ms(r->link_timer, ASM2464_LINK_DELAY_MS);
}

uint64_t usb4_router_asm2464_uid(void)
{
    return ((uint64_t)ASM2464_CS7 << 32) | ASM2464_CS8;
}

void usb4_router_asm2464_layout(USB4Router *r)
{
    USB4Port *ufp = &r->ports[0];

    r->asm2464 = true;
    r->sb_delay = true;         /* retimer transactions, port_sb_post() */
    r->nports = 1;              /* the Upstream Facing Port only */
    r->ndfp = 0;
    ufp->index = 1;
    ufp->dfp = false;
    r->up_port = ufp;
    usb4_router_img_layout(r, &asm2464_image);
    r->upstream_adapter = ASM2464_UPSTREAM_ADAPTER;
    r->vendor_id = ASM2464_CS0 & 0xffff;
    r->product_id = ASM2464_CS0 >> 16;
    r->uuid = usb4_router_asm2464_uid();
    r->rr_timer = usb4_timer_new(rr_timer, r);
    r->link_timer = usb4_timer_new(link_timer, r);
}

/*
 * The DROM with router UID @r->uuid. The captured DROM carries the UID
 * in bytes 1-8 as the little-endian value (ROUTER_CS_7 << 32) |
 * ROUTER_CS_8, the order r->uuid has, with its CRC-8 in byte 0 (USB4
 * DROM Specification section 8, TBT3-compatible header). The data CRC-32
 * does not cover the UID, so another UID only changes bytes 0-8.
 */
void usb4_router_asm2464_drom(USB4Router *r)
{
    g_free(r->drom);
    r->drom = g_memdup2(asm2464_drom, sizeof(asm2464_drom));
    r->drom_len = sizeof(asm2464_drom);
    for (unsigned i = 0; i < 8; i++) {
        r->drom[1 + i] = r->uuid >> (8 * i);
    }
    r->drom[0] = usb4_drom_crc8(r->drom + 1, 8);
}

/*
 * A reset ends a link recovery in progress: the hold and its timer go
 * with it, so a power-on reset during Downstream Port Reset recovery
 * brings the link back at once (inferred). On a link loss the caller
 * resets the router first and then starts the hold.
 */
void usb4_router_asm2464_reset(USB4Router *r)
{
    usb4_timer_del(r->rr_timer);
    usb4_timer_del(r->link_timer);
    if (r->ports[0].link_hold) {
        r->ports[0].link_hold = false;
        trace_usb4_router_state(usb4_router_topology(r), "link-hold", 0);
    }
}

void usb4_router_asm2464_enumerated(USB4Router *r)
{
    usb4_timer_mod_ms(r->rr_timer, ASM2464_RR_DELAY_MS);
}

/*
 * Sideband register space of the Upstream Facing Port (Spec Table
 * 4-18/4-20). A local read of Vendor ID and Product ID answers the
 * router's IDs with length 4; a read of Debug Configuration (5) gets
 * the Result Code error bit. The other registers were not read; they
 * keep the model's definitions (inferred).
 */
void usb4_router_asm2464_sb_image(USB4Router *r, USB4Port *p)
{
    p->sb[5].size = 0;
    memset(p->sb[5].data, 0, sizeof(p->sb[5].data));
}

/* ------------------------------------------------------------------ */
/* Router operations (Spec 8.3.1), as observed                          */
/* ------------------------------------------------------------------ */

enum {
    ROP_NVM_SECTOR_SIZE = 0x25,
    ROP_BUFFER_ALLOC = 0x33,
};

bool usb4_router_asm2464_op(USB4Router *r, unsigned op, uint32_t *meta,
                            uint32_t *data, unsigned *status, bool *ons)
{
    switch (op) {
    case ROP_BUFFER_ALLOC:
        /*
         * Buffer Allocation Request (Spec 8.3.1.3.4): one entry, PCIe 64
         * buffers (Linux: "credit allocation parameters: PCIe: 64").
         * Only that Data dword is written; the rest keep what an earlier
         * operation left (observed after DROM reads).
         */
        data[0] = 0x00400004;
        *meta = 1;
        return true;
    case ROP_NVM_SECTOR_SIZE:
        /*
         * NVM Sector Size: completes with Status 2, not with Operation
         * Not Supported (ROUTER_CS_26 reads 0x02000025, three tries), so
         * a CM sees an NVM it cannot use.
         */
        *status = 2;
        return true;
    default:
        /*
         * DROM Read (0x24) behaves as in the model over the captured
         * DROM. Other operations were not issued; the model's
         * spec-derived answers stand (inferred).
         */
        return false;
    }
}
