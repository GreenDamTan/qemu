/*
 * USB4 router model: captured register images
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. A router preset built
 * from a hardware capture (USB4Image: the intel-adl host router of
 * docs/USB4-HOSTS.md, the asm2464 device router of
 * docs/captures/ORICO-ASM2464.md) keeps the captured configuration
 * space layout and reset values. Register semantics stay those of
 * usb4-router.c (USB4 Specification 2.0 chapter 8): the dwords of the
 * capabilities the model implements (ROUTER_CS_0-26 and the TMU Router
 * Configuration Capability, Spec Table 8-3/8-4; ADP_CS_0-8, Lane
 * Adapter, TMU Adapter, USB4 Port and protocol adapter capabilities,
 * Table 8-9 and following) are mapped from their captured offsets onto
 * the model's own offsets. Every other dword (vendor-specific
 * capabilities, gaps) is plain storage holding the captured value.
 */

#include "qemu/osdep.h"
#include "usb4-fabric-int.h"

void usb4_router_img_layout(USB4Router *r, const USB4Image *img)
{
    r->img = img;
    for (unsigned i = 1; i <= img->max_adapter; i++) {
        const USB4ImgAdapter *d = &img->adp[i];
        USB4Adapter *a = &r->adp[i];

        if (d->kind == USB4_ADP_NONE) {
            continue;       /* not implemented: ERR_ADDR */
        }
        a->kind = d->kind;
        a->max_hop = d->max_hop;
        a->usb4_port = d->usb4_port;
        a->cs_size = d->cs_size;
        a->img = d;
        if (d->cs_size) {
            a->xcs = g_new0(uint32_t, d->cs_size);
        }
        if (d->kind == USB4_ADP_LANE) {
            USB4Port *p = &r->ports[d->usb4_port - 1];

            a->lane = d->lane;
            a->port = p;
            p->lane[d->lane] = a;
            a->usb4_port = 0;
        }
    }
    r->max_adapter = img->max_adapter;
    r->xcs_size = img->rtr_cs_size;
    r->xcs = g_new0(uint32_t, img->rtr_cs_size);
}

void usb4_router_img_free(USB4Router *r)
{
    for (unsigned i = 0; i < USB4_MAX_ADAPTERS; i++) {
        g_free(r->adp[i].xcs);
    }
    g_free(r->xcs);
}

static bool in_cap(const USB4ImgCap *c, unsigned off, unsigned *rel)
{
    if (c->off && off >= c->off && off < c->off + c->len) {
        *rel = off - c->off;
        return true;
    }
    return false;
}

/* ROUTER_CS_0-26 (Spec Table 8-3) are at fixed offsets. */
#define IMG_RTR_BASIC   27

bool usb4_router_img_rtr_map(USB4Router *r, unsigned off, unsigned *ioff)
{
    unsigned rel;

    if (off < IMG_RTR_BASIC) {
        *ioff = off;
        return true;
    }
    if (in_cap(&r->img->rtr_tmu, off, &rel) && rel < USB4_RTR_CAP_TMU_LEN) {
        *ioff = USB4_RTR_CAP_TMU + rel;
        return true;
    }
    return false;
}

bool usb4_router_img_map(USB4Adapter *a, unsigned off, unsigned *ioff)
{
    const USB4ImgAdapter *d = a->img;
    unsigned rel;

    if (!a->xcs) {
        *ioff = off;            /* no image: the model's own layout */
        return true;
    }
    if (off <= 8) {
        *ioff = off;            /* ADP_CS_0-8, Spec Table 8-9 */
        return true;
    }
    if (in_cap(&d->lane_cap, off, &rel) && rel < USB4_ADP_CAP_LANE_LEN) {
        *ioff = USB4_ADP_CAP_LANE + rel;
        return true;
    }
    if (in_cap(&d->tmu_cap, off, &rel) && rel < USB4_ADP_CAP_TMU_LEN) {
        *ioff = USB4_ADP_CAP_TMU + rel;
        return true;
    }
    if (in_cap(&d->port_cap, off, &rel) && rel < USB4_ADP_CAP_PORT_LEN) {
        *ioff = USB4_ADP_CAP_PORT + rel;
        return true;
    }
    if (in_cap(&d->proto_cap, off, &rel)) {
        if (a->kind == USB4_ADP_DP_IN && rel < 9) {
            *ioff = 0x10 + rel;
            return true;
        }
        if ((a->kind == USB4_ADP_PCIE_DOWN || a->kind == USB4_ADP_PCIE_UP) &&
            rel < USB4_ADP_CAP_PCIE_LEN) {
            *ioff = USB4_ADP_CAP_PCIE + rel;
            return true;
        }
        if ((a->kind == USB4_ADP_USB3_DOWN || a->kind == USB4_ADP_USB3_UP) &&
            rel < USB4_ADP_CAP_USB3_LEN) {
            *ioff = USB4_ADP_CAP_USB3 + rel;
            return true;
        }
    }
    return false;
}

/*
 * Router CS image. Only the captured values remain in the mapped model
 * dwords; the identity comes from the router (r->vendor_id, product_id,
 * uuid), which the preset sets from the capture or per instance.
 */
void usb4_router_img_router_image(USB4Router *r)
{
    const USB4Image *img = r->img;

    memset(r->xcs, 0, r->xcs_size * 4);
    for (unsigned off = 0; off < img->rtr_cs_size; off++) {
        unsigned ioff;

        if (usb4_router_img_rtr_map(r, off, &ioff)) {
            r->cs[ioff] = 0;
        }
    }
    for (unsigned i = 0; i < img->nrtr; i++) {
        unsigned off = img->rtr[i].off, ioff;

        if (off >= r->xcs_size) {
            continue;
        }
        if (usb4_router_img_rtr_map(r, off, &ioff)) {
            r->cs[ioff] = img->rtr[i].val;
        } else {
            r->xcs[off] = img->rtr[i].val;
        }
    }
    r->cs[0] = r->vendor_id | ((uint32_t)r->product_id << 16);
    r->cs[7] = r->uuid >> 32;
    r->cs[8] = (uint32_t)r->uuid;
}

void usb4_router_img_adapter_image(USB4Router *r, USB4Adapter *a)
{
    const USB4ImgAdapter *d = a->img;

    if (!a->xcs) {
        return;
    }
    memset(a->xcs, 0, a->cs_size * 4);
    for (unsigned off = 0; off < a->cs_size; off++) {
        unsigned ioff;

        if (usb4_router_img_map(a, off, &ioff)) {
            a->cs[ioff] = 0;    /* only the captured values remain */
        }
    }
    for (unsigned i = 0; i < d->ncs; i++) {
        unsigned off = d->cs[i].off, ioff;

        if (off >= a->cs_size) {
            continue;
        }
        if (usb4_router_img_map(a, off, &ioff)) {
            a->cs[ioff] = d->cs[i].val;
        } else {
            a->xcs[off] = d->cs[i].val;
        }
    }
    /* Path CS: adapter_reset() cleared it; captured entries override. */
    for (unsigned i = 0; i < d->npath; i++) {
        if (d->path[i].off < 2u * (a->max_hop + 1)) {
            a->path[d->path[i].off] = d->path[i].val;
        }
    }
}

unsigned usb4_router_img_cs_size(USB4Router *r, unsigned cs, USB4Adapter *a)
{
    switch (cs) {
    case USB4_CS_ROUTER:
        return r->xcs_size;
    case USB4_CS_ADAPTER:
        return a->xcs ? a->cs_size : USB4_ADP_CS_DWORDS;
    case USB4_CS_PATH:
        return 2 * (a->max_hop + 1);
    case USB4_CS_COUNTERS:
        /* Three dwords per counter set (Spec 8.2.4); ADP_CS_1.CCS = 1 */
        return a->xcs ? 3 * a->img->counter_sets : 0;
    default:
        return 0;
    }
}
