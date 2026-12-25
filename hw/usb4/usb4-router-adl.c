/*
 * USB4 router model: the intel-adl host model, a host router that
 * reproduces the Intel Alder Lake-P integrated USB4 host router captured
 * on a Framework Laptop 13 (12th gen), docs/USB4-HOSTS.md.
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. Register semantics are
 * the shared ones of usb4-router.c (USB4 Specification 2.0 chapter 8);
 * this file supplies the captured adapter layout, the captured reset
 * values (usb4-adl-data.h, generated from observed data), and the
 * router operation, sideband and retimer behaviour observed in the
 * capture's trace (tests/captures/framework13-12th/linux-ts3plus).
 */

#include "qemu/osdep.h"
#include "usb4-fabric-int.h"
#include "trace.h"
#include "usb4-adl-data.h"

/* ------------------------------------------------------------------ */
/* Layout and images                                                    */
/* ------------------------------------------------------------------ */

/*
 * The captured image (usb4-router-img.c). Router CS dwords 0-0x34
 * (ROUTER_CS_0-26 and the TMU Router Configuration Capability at 0x1b,
 * Spec Table 8-3/8-4) are at the model's offsets; everything above is
 * vendor-specific capabilities, kept as captured storage.
 */
static const USB4Image adl_image = {
    .rtr = adl_rtr_regs,
    .nrtr = ARRAY_SIZE(adl_rtr_regs),
    .rtr_cs_size = ADL_RTR_CS_SIZE,
    .rtr_tmu = { USB4_RTR_CAP_TMU, USB4_RTR_CAP_TMU_LEN },
    .adp = adl_adapters,
    .max_adapter = ADL_MAX_ADAPTER,
};

void usb4_router_adl_layout(USB4Router *r, unsigned domain)
{
    unsigned i;

    domain = MIN(domain, 1);
    r->adl = true;
    r->sb_delay = true;
    r->nports = 2;
    for (i = 0; i < r->nports; i++) {
        r->ports[i].index = i + 1;
        r->ports[i].dfp = true;
        /* Every Type-C port of the platform has an on-board retimer. */
        r->ports[i].has_retimer = true;
    }
    /* 10, 11: not implemented (ERR_ADDR, observed) */
    usb4_router_img_layout(r, &adl_image);
    r->upstream_adapter = ADL_UPSTREAM_ADAPTER;
    r->vendor_id = adl_ident[domain].cs0 & 0xffff;
    r->product_id = adl_ident[domain].cs0 >> 16;
    r->uuid = ((uint64_t)adl_ident[domain].cs7 << 32) | adl_ident[domain].cs8;
    r->drom = g_memdup2(adl_host_drom, sizeof(adl_host_drom));
    r->drom_len = sizeof(adl_host_drom);
}

/*
 * Sideband registers. Response lengths differ from the register sizes
 * of Spec Table 4-18 for a few registers (observed in the trace: a read
 * of Debug Configuration (5) and Debug (6) answers 16 bytes, LRD Tuning
 * (7) one byte); a read of any other register answers its full size.
 */
static void sb_load(USB4SBReg *sb, const USB4AdlSB *img, unsigned n)
{
    memset(sb, 0, sizeof(USB4SBReg) * USB4_SB_REGS);
    for (unsigned i = 0; i < n; i++) {
        USB4SBReg *s = &sb[img[i].reg];

        s->size = img[i].len;
        memcpy(s->data, img[i].data, img[i].len);
    }
    sb[0].ro = sb[1].ro = sb[2].ro = sb[15].ro = true;
}

void usb4_router_adl_sb_image(USB4Router *r, USB4Port *p)
{
    if (p->index == 1) {
        sb_load(p->sb, adl_port1_sb, ARRAY_SIZE(adl_port1_sb));
    } else {
        sb_load(p->sb, adl_port2_sb, ARRAY_SIZE(adl_port2_sb));
    }
    /* Spec Table 4-20: same values as Router Configuration Space. */
    p->sb[1].data[0] = r->product_id & 0xff;
    p->sb[1].data[1] = r->product_id >> 8;
    sb_load(p->rt_sb, adl_retimer_sb, ARRAY_SIZE(adl_retimer_sb));
    g_clear_pointer(&p->rt_staged, g_free);
    p->rt_length = 0;
    p->rt_dirty = false;
    p->sb_adapter = NULL;
    if (p->sb_timer) {
        usb4_timer_del(p->sb_timer);
    }
}

/* ------------------------------------------------------------------ */
/* Router operations (Spec 8.3.1), as observed                          */
/* ------------------------------------------------------------------ */

enum {
    ROP_QUERY_DP_RESOURCE = 0x10,
    ROP_ALLOC_DP_RESOURCE = 0x11,
    ROP_DEALLOC_DP_RESOURCE = 0x12,
    ROP_GET_PCIE_DS_MAPPING = 0x30,
    ROP_BUFFER_ALLOC = 0x33,
};

bool usb4_router_adl_op(USB4Router *r, unsigned op, uint32_t *meta,
                        uint32_t *data, unsigned *status, bool *ons)
{
    switch (op) {
    case ROP_QUERY_DP_RESOURCE:
    case ROP_ALLOC_DP_RESOURCE:
    case ROP_DEALLOC_DP_RESOURCE: {
        /*
         * Spec 8.3.1.2: Metadata is the DP IN adapter number. The capture
         * shows Query DP Resource Availability succeeding for adapters 5
         * and 6 with Metadata unchanged; allocation is not modelled
         * (there is no DP source behind the adapters) and succeeds.
         */
        USB4Adapter *a = usb4_router_adapter(r, *meta & 0x3f);

        *status = a && a->kind == USB4_ADP_DP_IN ? 0 : 1;
        return true;
    }
    case ROP_BUFFER_ALLOC:
        /*
         * Buffer Allocation Request (Spec 8.3.1.3.4), captured answer:
         * USB3 32, DP AUX 1, DP main 0, PCIe 64, HI 14 buffers. Only the
         * five entries are written; the rest of the Data registers keep
         * what an earlier operation left there (observed).
         */
        data[0] = 0x00200001;
        data[1] = 0x00010002;
        data[2] = 0x00000003;
        data[3] = 0x00400004;
        data[4] = 0x000e0005;
        *meta = 5;
        return true;
    case ROP_GET_PCIE_DS_MAPPING:
        /*
         * Get PCIe Downstream Entry Mapping (Spec 8.3.1.3, Tables 8-47,
         * 8-48), optional for a Host Router. The real host's answer is
         * unknown. The Linux CM never issues it (it maps
         * PCIe Down adapters by position, usb4.c usb4_switch_map_pcie_down),
         * and the Framework 13 traces (linux-ts3plus, linux-orico) hold
         * only opcodes 0x10, 0x24, 0x25 and 0x33. Without an observed
         * answer the preset reports Not Supported, as for 0x25, so a CM
         * cannot come to depend on a made-up mapping (docs/USB4-HOSTS.md 1).
         */
        *ons = true;
        return true;
    default:
        return false;
    }
}

void usb4_router_adl_enumerated(USB4Router *r)
{
    /*
     * Observed: setting ROUTER_CS_3.Enumerated makes the host router send
     * a hot plug (plug) event for each DP IN adapter, every time.
     */
    for (unsigned i = 1; i <= r->max_adapter; i++) {
        if (r->adp[i].kind == USB4_ADP_DP_IN && !(r->adp[i].cs[5] >> 31)) {
            usb4_fabric_hp_event(r, i, false);
        }
    }
}

/* ------------------------------------------------------------------ */
/* On-board retimer (Spec 4.1.1.3, 8.3.2.3), as observed                */
/* ------------------------------------------------------------------ */

#define FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | \
     ((uint32_t)(d) << 24))
#define RT_OP_LAST    FOURCC('L', 'A', 'S', 'T')  /* Query Last Retimer */
#define RT_OP_CBLR    FOURCC('C', 'B', 'L', 'R')  /* Query Cable Retimer */
#define RT_OP_GNSS    FOURCC('G', 'N', 'S', 'S')  /* NVM Sector Size */
#define RT_OP_NVM_RD  FOURCC('A', 'F', 'R', 'R')  /* NVM Read */
#define RT_OP_SET     FOURCC('B', 'O', 'P', 'S')
#define RT_OP_WRITE   FOURCC('B', 'L', 'K', 'W')
#define RT_OP_COMMIT  FOURCC('A', 'U', 'T', 'H')
#define RT_OP_ERR     FOURCC('E', 'R', 'R', ' ')
#define RT_NVM_SIZE   (1024 * 1024)
#define RT_OP_BAD     FOURCC('!', 'C', 'M', 'D')

/*
 * Retimer NVM dwords the Linux CM read (observed): byte offset 0x08 and
 * 0x44-0x4b. The rest of the NVM reads as 0.
 */
static const struct { uint32_t off, val; } adl_rt_nvm[] = {
    { 0x08, 0x10100003 }, { 0x44, 0xaaaa2b2d }, { 0x48, 0x0428a800 },
};

static uint32_t rt_nvm_dw(uint32_t off)
{
    for (unsigned i = 0; i < ARRAY_SIZE(adl_rt_nvm); i++) {
        if (adl_rt_nvm[i].off == off) {
            return adl_rt_nvm[i].val;
        }
    }
    return 0;
}

/*
 * @hp: the host port that holds the retimer state, @p the port the
 * request came through (@hp, or the device router's Upstream Facing
 * Port on the other side of the link).
 */
static void rt_op(USB4Port *hp, USB4Port *p)
{
    uint32_t op = usb4_ld_le32(hp->rt_sb[8].data);
    uint32_t meta = usb4_ld_le32(hp->rt_sb[9].data);
    uint32_t res = 0;

    switch (op) {
    case RT_OP_LAST:
        /*
         * Observed: from the host port the only retimer is the last one
         * (Metadata 1); from the ASM2464's Upstream Facing Port the same
         * retimer, at index 1 there too, answers 0.
         */
        meta = p == hp ? 1 : 0;
        break;
    case RT_OP_CBLR:
        meta = 0;                   /* on-board, not a cable retimer */
        break;
    case RT_OP_GNSS:
        meta = 0x1000;              /* observed: 4 KiB sectors */
        break;
    case RT_OP_SET:
        hp->rt_offset = meta & 0x00fffffc;
        hp->rt_length = 0;
        if (hp->rt_offset >= RT_NVM_SIZE) {
            res = RT_OP_ERR;
            break;
        }
        if (!hp->rt_staged) {
            hp->rt_staged = g_malloc0(RT_NVM_SIZE);
            if (hp->rt_active) {
                memcpy(hp->rt_staged, hp->rt_active, RT_NVM_SIZE);
            } else {
                for (unsigned i = 0; i < ARRAY_SIZE(adl_rt_nvm); i++) {
                    usb4_st_le32(hp->rt_staged + adl_rt_nvm[i].off,
                                 adl_rt_nvm[i].val);
                }
            }
        }
        break;
    case RT_OP_WRITE:
        if (!hp->rt_staged || !hp->rt_length || hp->rt_length % 4 ||
            hp->rt_offset > RT_NVM_SIZE - hp->rt_length) {
            res = RT_OP_ERR;
            break;
        }
        memcpy(hp->rt_staged + hp->rt_offset, hp->rt_sb[18].data,
               hp->rt_length);
        hp->rt_offset += hp->rt_length;
        hp->rt_length = 0;
        hp->rt_dirty = true;
        break;
    case RT_OP_COMMIT:
        /* Virtual bank switch only, no physical flash or vendor validation. */
        if (!hp->rt_dirty) {
            res = RT_OP_ERR;
            break;
        }
        g_free(hp->rt_active);
        hp->rt_active = g_steal_pointer(&hp->rt_staged);
        hp->rt_dirty = false;
        meta = 0;
        break;
    case RT_OP_NVM_RD: {
        /* Metadata: byte address [23:0], dword count [27:24] (0: 16) */
        uint32_t addr = meta & 0x00fffffc;
        unsigned n = (meta >> 24) & 0xf;

        n = n ? n : 16;
        hp->rt_length = 0;
        if (addr > RT_NVM_SIZE - 4 * n) {
            res = RT_OP_ERR;
            break;
        }
        if (hp->rt_active) {
            memcpy(hp->rt_sb[18].data, hp->rt_active + addr, 4 * n);
            break;
        }
        memset(hp->rt_sb[18].data, 0, sizeof(hp->rt_sb[18].data));
        for (unsigned i = 0; i < n; i++) {
            usb4_st_le32(hp->rt_sb[18].data + 4 * i,
                         rt_nvm_dw(addr + 4 * i));
        }
        break;
    }
    case 0:
        return;
    default:
        /* Sideband TX enable/disable and other ops: accepted. */
        if ((op & 0xff) < 'A' || (op & 0xff) > 'Z') {
            res = RT_OP_BAD;
        }
        break;
    }
    usb4_st_le32(hp->rt_sb[9].data, meta);
    usb4_st_le32(hp->rt_sb[8].data, res);
    trace_usb4_port_op(usb4_router_topology(p->router), p->lane[0]->num, op,
                       res, false);
}

/* The host port whose on-board retimer sits on @p's link, or NULL. */
static USB4Port *rt_host_port(USB4Port *p)
{
    USB4Port *hp = p->dfp ? p : p->partner;

    return hp && hp->has_retimer ? hp : NULL;
}

bool usb4_router_adl_rt_present(USB4Port *p, unsigned index)
{
    USB4Port *hp = rt_host_port(p);

    return hp && index == 1 && hp->partner && !hp->dpr && !hp->partner->dpr;
}

unsigned usb4_router_adl_rt_access(USB4Port *p, unsigned index, unsigned reg,
                                   unsigned len, bool wnr, uint8_t *buf,
                                   bool *rc, bool *nr)
{
    USB4Port *hp = rt_host_port(p);
    USB4SBReg *s;

    *rc = false;
    *nr = !usb4_router_adl_rt_present(p, index);
    if (*nr) {
        return 0;
    }
    s = reg < USB4_SB_REGS ? &hp->rt_sb[reg] : NULL;
    if (!s || !s->size || len == 0) {
        *rc = true;
        return 0;
    }
    if (!wnr) {
        unsigned rlen = reg == 7 ? 1 : s->size;

        /* every advertised byte is register data (see sb_access) */
        memcpy(buf, s->data, MIN(MAX(rlen, len), sizeof(s->data)));
        return rlen;
    }
    if (s->ro || len > s->size) {
        *rc = true;
        return 0;
    }
    memcpy(s->data, buf, len);
    if (reg == 8) {
        rt_op(hp, p);
    } else if (reg == 18) {
        hp->rt_length = len;
    }
    return len;
}
