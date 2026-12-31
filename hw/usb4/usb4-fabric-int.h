/*
 * USB4 fabric - private definitions shared by the fabric source files
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project from the USB4
 * Specification 2.0 ("Spec") and the USB4 Connection Manager Guide 2.0
 * ("Guide"). Register layouts were cross-checked against tbtools
 * registers.json (MIT).
 *
 * Only usb4-ctl.c, usb4-router.c, usb4-drom.c, usb4-fabric.c and
 * usb4-tunnel.c include this header. None of them depend on QOM, so the
 * standalone test harness in tests/usb4/ can link them with stubs.
 */

#ifndef HW_USB4_FABRIC_INT_H
#define HW_USB4_FABRIC_INT_H

#include "usb4-internal.h"

/* ------------------------------------------------------------------ */
/* Timer and clock abstraction (usb4-timer.c in QEMU, faked in tests)   */
/* ------------------------------------------------------------------ */

typedef struct USB4Timer USB4Timer;
typedef void USB4TimerCB(void *opaque);

USB4Timer *usb4_timer_new(USB4TimerCB *cb, void *opaque);
void usb4_timer_mod_ms(USB4Timer *t, int64_t ms_from_now);
void usb4_timer_del(USB4Timer *t);
void usb4_timer_free(USB4Timer *t);
/* Virtual time in ns, used for TMU LocalTime. */
int64_t usb4_clock_ns(void);

/* ------------------------------------------------------------------ */
/* Big-endian helpers and control packet encoding (usb4-ctl.c)          */
/* ------------------------------------------------------------------ */

static inline uint32_t usb4_get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static inline void usb4_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

static inline uint32_t usb4_ld_le32(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline void usb4_st_le32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

/* Route String (Spec 6.4.2.2, Figure 6-5): 7 levels of 8 bits. */
#define USB4_ROUTE_CM_BIT      (1ULL << 63)
#define USB4_ROUTE_TOPO_MASK   0x00ffffffffffffffULL
#define USB4_MAX_DEPTH         5

static inline unsigned usb4_route_level(uint64_t route, unsigned level)
{
    return (route >> (8 * level)) & 0x3f;
}

/* Request DW3 fields, Spec Table 6-2 / 6-4. */
#define USB4_REQ_ADDR(dw)   ((dw) & 0x1fff)
#define USB4_REQ_SIZE(dw)   (((dw) >> 13) & 0x3f)
#define USB4_REQ_ADP(dw)    (((dw) >> 19) & 0x3f)
#define USB4_REQ_CS(dw)     (((dw) >> 25) & 0x3)
#define USB4_REQ_SEQ(dw)    (((dw) >> 27) & 0x3)

static inline uint32_t usb4_req_dw3(unsigned addr, unsigned size,
                                    unsigned adp, unsigned cs, unsigned seq)
{
    return (addr & 0x1fff) | ((size & 0x3f) << 13) | ((adp & 0x3f) << 19) |
           ((cs & 3) << 25) | ((seq & 3) << 27);
}

/* Notification event codes, Spec Table 6-12. */
enum {
    USB4_ERR_CONN = 0,
    USB4_ERR_LINK = 1,
    USB4_ERR_ADDR = 2,
    USB4_ERR_ADP = 4,
    USB4_HP_ACK = 7,
    USB4_ERR_ENUM = 8,
    USB4_ERR_NUA = 9,
    USB4_ERR_LEN = 11,
    USB4_ERR_HEC = 12,
    USB4_ERR_FC = 13,
    USB4_ERR_PLUG = 14,
    USB4_ERR_LOCK = 15,
    USB4_EV_DP_BW = 32,
    USB4_EV_ROP_CMPLT = 33,
    USB4_EV_POP_CMPLT = 34,
};

/* Notification DW3 PG field, Spec Table 6-6. */
#define USB4_PG_NONE    0
#define USB4_PG_PLUG    2
#define USB4_PG_UNPLUG  3

const char *usb4_ctl_cs_name(unsigned cs);
const char *usb4_ctl_pdf_name(unsigned pdf);
const char *usb4_ctl_event_name(unsigned ev);
/* Format up to n dwords as hex into buf (size >= n * 9 + 1). */
void usb4_ctl_hexdump(char *buf, size_t bufsz, const uint32_t *dw, unsigned n);

/*
 * Build a frame (big-endian dwords + CRC) from host-order dwords and
 * deliver it to the host interface. @ndw excludes the CRC.
 */
void usb4_ctl_send(USB4Host *h, uint8_t pdf, const uint32_t *dw,
                   unsigned ndw);

/* ------------------------------------------------------------------ */
/* Router model                                                         */
/* ------------------------------------------------------------------ */

/* Adapter kinds. Encodings for ADP_CS_2 are in Spec Table 8-10. */
typedef enum USB4AdpKind {
    USB4_ADP_NONE = 0,      /* not implemented: reads give ERR_ADDR */
    USB4_ADP_LANE,
    USB4_ADP_HI,            /* host interface adapter */
    USB4_ADP_PCIE_DOWN,
    USB4_ADP_PCIE_UP,
    USB4_ADP_USB3_DOWN,     /* USB3 Gen X Downstream adapter */
    USB4_ADP_USB3_UP,       /* USB3 Gen X Upstream adapter */
    USB4_ADP_DP_IN,         /* DP IN adapter (tb3 routers, no function) */
    USB4_ADP_DP_OUT,        /* DP OUT adapter (tb3 routers, no function) */
} USB4AdpKind;

#define USB4_MAX_ADAPTERS     64
#define USB4_RTR_CS_DWORDS    64   /* supported Router CS address range */
#define USB4_ADP_CS_DWORDS    64   /* supported Adapter CS address range */
/*
 * Storage for the tb3 dialect, whose captured config spaces are larger
 * (docs/ICM-PROTOCOL.md 5.1: router dwords up to 0x1ec, DP IN adapter
 * dwords up to 0xce; a tb3 device router under a software CM also has
 * its second link controller port block at 0x213-0x2ec, observed on the
 * Framework 13 with the TS3 Plus, usb4-tb3-sw-data.h).
 */
#define USB4_RTR_CS_STORE     0x2ed
#define USB4_ADP_CS_STORE     0xd0
#define USB4_MAX_PORTS        4    /* USB4 ports per router */
#define USB4_LANE_MAX_HOPID   31
#define USB4_PCIE_MAX_HOPID   8
#define USB4_PCIE_HOPID       8    /* Guide Table 5-2 */

/* Capability IDs, Spec Table 8-2 and Table 8-8. */
#define USB4_CAP_LANE   0x01
#define USB4_CAP_TMU    0x03
#define USB4_CAP_PROTO  0x04
#define USB4_CAP_VS     0x05
#define USB4_CAP_PORT   0x06

/*
 * Capability placement (DW offsets). Kept in one place so a different
 * layout can be tried quickly. The chain is followed by CMs (Spec 8.2.2,
 * Guide 3.2.2), so the exact offsets are not part of the contract.
 */
#define USB4_RTR_CAP_TMU      0x1b  /* 26 DWs, after ROUTER_CS_26 */
#define USB4_RTR_CAP_TMU_LEN  26
#define USB4_ADP_CAP_LANE     0x10  /* LANE_ADP_CS_0..2 */
#define USB4_ADP_CAP_LANE_LEN 3
#define USB4_ADP_CAP_TMU      0x13  /* TMU_ADP_CS_0..9 */
#define USB4_ADP_CAP_TMU_LEN  10
#define USB4_ADP_CAP_PORT     0x20  /* PORT_CS_0..19, lane 0 only */
#define USB4_ADP_CAP_PORT_LEN 20
#define USB4_ADP_CAP_PCIE     0x10  /* ADP_PCIE_CS_0..1 */
#define USB4_ADP_CAP_PCIE_LEN 2
#define USB4_ADP_CAP_USB3     0x10  /* ADP_USB3_GX_CS_0..4 */
#define USB4_ADP_CAP_USB3_LEN 5
#define USB4_USB3_MAX_HOPID   8
#define USB4_USB3_HOPID       8    /* Guide Table 5-4 */

typedef struct USB4Router USB4Router;
typedef struct USB4Port USB4Port;

/*
 * Captured register images (usb4-router-img.c). A router preset built
 * from a hardware capture (the intel-adl host router, the asm2464 device
 * router) keeps the captured configuration space layout. Image offsets
 * are the captured dword offsets; dwords inside a capability the model
 * implements are mapped onto the model's own offsets (so the register
 * semantics stay shared), every other dword is stored as captured.
 * The images are generated from observed data (tests/usb4/gen-*-data.py).
 */
typedef struct USB4ImgReg {
    uint16_t off;
    uint32_t val;
} USB4ImgReg;

typedef struct USB4ImgCap {
    uint16_t off;           /* captured dword offset, 0: none */
    uint16_t len;
} USB4ImgCap;

typedef struct USB4ImgAdapter {
    USB4AdpKind kind;
    uint8_t usb4_port;      /* lane: USB4 port; PCIe/USB3/DP: paired port */
    uint8_t lane;
    uint8_t max_hop;        /* ADP_CS_5 Max Input HopID */
    uint16_t cs_size;       /* accessible Adapter CS dwords, 0: no image */
    uint16_t counter_sets;  /* ADP_CS_1 Max Counter Sets */
    USB4ImgCap lane_cap, tmu_cap, port_cap, proto_cap;
    const USB4ImgReg *cs;
    unsigned ncs;
    const USB4ImgReg *path;
    unsigned npath;
} USB4ImgAdapter;

typedef struct USB4ImgSB {
    uint8_t reg;
    uint8_t len;
    uint8_t data[64];
} USB4ImgSB;

typedef struct USB4Image {
    const USB4ImgReg *rtr;  /* Router CS, non-zero dwords */
    unsigned nrtr;
    unsigned rtr_cs_size;   /* accessible Router CS dwords */
    USB4ImgCap rtr_tmu;     /* TMU Router Configuration Capability */
    const USB4ImgAdapter *adp;  /* indexed by adapter number */
    unsigned max_adapter;
} USB4Image;

typedef struct USB4Adapter {
    uint8_t num;
    USB4AdpKind kind;
    uint8_t lane;            /* 0 or 1 for lane adapters */
    USB4Port *port;          /* owning USB4 port for lane adapters */
    uint8_t usb4_port;       /* PCIe down: USB4 port index it pairs with */
    uint8_t max_hop;         /* Max Input HopID = Max Output HopID */
    uint32_t cs[USB4_ADP_CS_STORE];
    unsigned cs_size;        /* tb3: accessible Adapter CS dwords */
    uint32_t *path;          /* 2 * (max_hop + 1) dwords */
    bool reported_plugged;   /* last hot plug event sent was a plug */
    /*
     * Captured image (r->img): Adapter CS in the captured layout (cs_size
     * dwords). Dwords that map to a capability this model implements
     * live in cs[] at the model's offsets; the rest are stored here.
     * NULL for an adapter the capture has no image of (model layout).
     */
    uint32_t *xcs;
    const USB4ImgAdapter *img;
} USB4Adapter;

/* SB register space of a USB4 port, Spec Table 4-18 / 4-20. */
#define USB4_SB_REGS 19
typedef struct USB4SBReg {
    uint8_t size;            /* 0: undefined register */
    bool ro;
    uint8_t data[64];
} USB4SBReg;

struct USB4Port {
    USB4Router *router;
    unsigned index;          /* 1-based USB4 port index in the router */
    USB4Adapter *lane[2];
    bool dfp;                /* downstream facing port */
    USB4Port *partner;       /* port on the other side of the cable */
    struct USB4Peer *peer;   /* reserved inter-domain cable endpoint */
    bool peer_connected;
    uint8_t peer_uuid[16];
    uint8_t retired_peer_uuid[16]; /* unplug pending in the guest */
    uint8_t peer_route;
    bool dpr;                /* Downstream Port Reset asserted */
    bool link_cached;        /* DFP: link state last acted upon */
    bool gen2_only;
    bool single_lane;
    bool link_fault;
    int64_t available_ns[2];
    uint64_t transferred[2];
    unsigned display_mbps;
    bool bonded;
    bool bond_reported;      /* lane 1 hot unplug sent after bonding */
    /*
     * The router behind this port is still coming up after it lost the
     * link (asm2464: about 590 ms, usb4-router-asm2464.c): no link yet.
     */
    bool link_hold;
    /*
     * Upstream Facing Port of a USB4 device router that gave up on the
     * USB4 link and runs as a USB 3 device (docs/ICM-PROTOCOL.md 13.1):
     * no USB4 link until it is plugged in again or powered on.
     */
    bool usb_mode;
    USB4SBReg sb[USB4_SB_REGS];
    /*
     * intel-adl host model: one on-board retimer (index 1) between the
     * port and the connector, with its own SB register space, and
     * sideband transactions that complete after a delay.
     */
    bool has_retimer;
    USB4SBReg rt_sb[USB4_SB_REGS];
    uint8_t *rt_active;
    uint8_t *rt_staged;
    unsigned rt_offset;
    unsigned rt_length;
    bool rt_dirty;
    USB4Timer *sb_timer;
    USB4Adapter *sb_adapter;  /* lane 0 adapter with a pending request */
};

/* One pending Hot Plug Event (Spec 6.8). */
typedef struct USB4HPEvent {
    uint8_t adapter;
    bool unplug;
} USB4HPEvent;

#define USB4_HP_QUEUE 16

/*
 * PCIe tunnel bookkeeping of a device router: the tunnel from the PCIe
 * Downstream adapter of its parent router (host or device) to its own
 * PCIe Upstream adapter.
 */
typedef struct USB4TunnelTrack {
    bool boot_path;
    bool resume_path;
    bool handing_over;
    USB4TunnelState state;
    USB4TunnelState prev;     /* during usb4_fabric_reevaluate() */
    USB4TunnelReason reason;
    USB4Device *dev;          /* device the current state refers to */
    USB4TunnelInputs last;    /* last inputs traced */
    const char *why_down, *why_up;
} USB4TunnelTrack;

struct USB4Router {
    USB4Fabric *fabric;
    bool is_host;
    USB4Dialect dialect;
    USB4Device *dev;          /* device routers only */
    USB4Port *up_port;        /* UFP of a device router */
    unsigned ndfp;            /* downstream USB4 ports of a device router */
    uint64_t phys_route;      /* Route String by position, for traces */
    unsigned phys_depth;      /* depth by position (host 0) */
    USB4TunnelTrack tunnel;   /* device routers: PCIe tunnel to PCIe Up */
    USB4TunnelTrack usb3;     /* device routers: USB3 tunnel to USB3 Up */
    USB4Port *tunnel_dfp;     /* parent DFP the tunnel came up through */
    /*
     * Attachment life: a fresh number when the router is plugged in, when
     * its upstream link is lost, and when the host router is reset other
     * than by the machine's S3 wakeup; equal lives mean the router was
     * never unplugged in between (link retrain, ARCHITECTURE.md 4.4).
     */
    uint64_t life;
    uint32_t cs[USB4_RTR_CS_STORE];
    /*
     * Captured image (usb4-router-img.c), NULL for a spec-derived router.
     * xcs holds the Router CS dwords that are not mapped to the model.
     */
    const USB4Image *img;
    /* intel-adl host model (usb4-router-adl.c) */
    bool adl;
    /* asm2464 device model (usb4-router-asm2464.c), captured */
    bool asm2464;
    USB4Timer *rr_timer;      /* asm2464: Router Ready after Enumerated */
    USB4Timer *link_timer;    /* asm2464: link back after a link loss */
    /* sideband transactions complete after a delay (port_sb_post) */
    bool sb_delay;
    /* asm4242 host model (usb4-router-asm.c), public-source preset */
    bool asm4242;
    USB4Timer *op_timer;      /* Router Operation completion delay */
    uint32_t *xcs;
    unsigned xcs_size;
    unsigned max_adapter;
    uint8_t upstream_adapter;
    USB4Adapter adp[USB4_MAX_ADAPTERS];
    unsigned nports;
    USB4Port ports[USB4_MAX_PORTS];
    /* Hot plug event machine (Spec 6.8) */
    USB4HPEvent hpq[USB4_HP_QUEUE];
    unsigned hpq_len;
    bool hp_outstanding;      /* hpq[0] sent and awaiting HP_ACK */
    unsigned hp_retries;
    USB4Timer *hp_timer;
    /* Router operation state */
    unsigned pcie_entry_index;  /* Get PCIe Downstream Entry Mapping */
    uint32_t caps_enabled;      /* Set Capabilities bitmap */
    /* TMU register lock (Spec 8.2.1.2.1) */
    uint64_t tmu_locked_time;
    /* DROM image */
    uint8_t *drom;
    size_t drom_len;
    /* Identity */
    uint16_t vendor_id;
    uint16_t product_id;
    uint64_t uuid;
    const char *vendor_name;
    const char *model_name;
    /*
     * tb3 dialect (docs/ICM-PROTOCOL.md 5.3, 5.4, R19): DROM header
     * vendor and model IDs (the ICM's endpoint name block repeats them),
     * device RTD3 support flag, and the EEPROM bit-bang state. The DROM
     * sits at EEPROM byte offset 0x210; r->uuid is the DROM UID.
     */
    uint16_t drom_vendor_id;
    uint16_t drom_model_id;
    bool rtd3;
    /*
     * R20 read-only DMA port on the Host Interface adapter. Only the tb3
     * device router under a software CM has it (usb4-router-tb3.c).
     */
    bool dma_port;
    /*
     * tb3 device router under a software CM: a PCIe tunnel to this
     * router came up since its last reset (the PCIe adapters' bit 19
     * clears then, observed: usb4-router-tb3.c).
     */
    bool pcie_trained;
    struct {
        bool active;          /* enabled and chip selected */
        unsigned nbits;       /* bits clocked since chip select */
        uint32_t shift_in;    /* command and address bits */
        uint8_t cmd;
        uint16_t addr;        /* next byte to send */
        uint8_t out_byte;
        unsigned out_bit;     /* bits of out_byte already sent */
        bool data_out;        /* level on control bit 3 */
    } eeprom;
};

/* Device routers in one fabric, at any depth. */
#define USB4_MAX_ROUTERS 16

struct USB4Fabric {
    void (*display_changed)(USB4Host *host);
    uint64_t event_seq;
    struct {
        int64_t ms;
        unsigned port;
        bool up;
    } link_events[64];
    USB4Host *host;
    USB4FabricConfig cfg;
    USB4Router *hr;                          /* host router */
    /*
     * Device routers in attach order. A router is attached only below
     * an attached parent, so a parent always precedes its children.
     */
    USB4Router *dr[USB4_MAX_ROUTERS];
    unsigned ndr;
    uint16_t pcie_rid[USB4_MAX_PORTS + 1];   /* Get PCIe DS Entry Mapping */
    bool in_tx;                              /* inside usb4_fabric_tx_frame */
    USB4ICM *icm;                            /* tb3-alpine-ridge firmware CM */
    bool eval_hold;                          /* inside usb4_fabric_reset */
    /*
     * Firmware CM busy announcing (ICM-PROTOCOL.md 6.2): config requests
     * wait here and are served, in order, when the hold ends.
     */
    bool cfg_hold;
    unsigned nheld;
    struct {
        uint8_t pdf;
        uint16_t len;
        uint8_t data[USB4_CTL_MAX_FRAME];
    } held[16];
    bool preos_window;                       /* firmware CM still in charge */
    USB4Timer *handoff_timer;
    USB4Timer *dp_resume_timer;
};

/*
 * Advertised USB4 version (ROUTER_CS_4[31:24], Spec Table 8-3).
 * Windows 11's first CM implements Guide 1.0, so routers report 1.0.
 */
#define USB4_VERSION_1_0  0x20
#define USB4_VERSION_2_0  0x40

/* Lane adapter states, Spec Table 8-12 LANE_ADP_CS_1.Adapter State. */
enum {
    USB4_LANE_DISABLED = 0,
    USB4_LANE_TRAINING = 1,
    USB4_LANE_CL0 = 2,
    USB4_LANE_CLD = 7,
};

/* usb4-router.c */
/*
 * Host router: @nports downstream USB4 ports. Device router: one
 * Upstream Facing Port plus @nports downstream USB4 ports.
 */
USB4Router *usb4_router_new(USB4Fabric *f, bool is_host, unsigned nports,
                            USB4Device *dev);
void usb4_router_free(USB4Router *r);
void usb4_router_reset(USB4Router *r);
uint64_t usb4_router_topology(USB4Router *r);
bool usb4_router_enumerated(USB4Router *r);
unsigned usb4_router_depth(USB4Router *r);
bool usb4_router_ready_for_pcie(USB4Router *r);
USB4Adapter *usb4_router_adapter(USB4Router *r, unsigned num);
USB4Adapter *usb4_router_find_kind(USB4Router *r, USB4AdpKind kind,
                                   unsigned usb4_port);
unsigned usb4_router_cs_size(USB4Router *r, unsigned cs, unsigned adp);
/* Read @n dwords; returns false on an out-of-range access. */
bool usb4_router_read(USB4Router *r, unsigned cs, unsigned adp,
                      unsigned addr, unsigned n, uint32_t *out);
/*
 * Write @n dwords; writes the in-range part, returns false if any of
 * the access was out of range. Side effects run after all dwords.
 */
bool usb4_router_write(USB4Router *r, unsigned cs, unsigned adp,
                       unsigned addr, unsigned n, const uint32_t *in);
unsigned usb4_lane_state(USB4Adapter *a);
/*
 * Lane Bonding (LB) set on lane 0 adapter @a of a downstream facing port
 * (Spec 4.1.2.3): bond the link if both ends are ready.
 */
void usb4_router_lane_bond(USB4Router *r, USB4Adapter *a);
bool usb4_port_link_up(USB4Port *p);
bool usb4_link_gen2(USB4Port *p);
bool usb4_link_single(USB4Port *p);
bool usb4_lane_up(USB4Adapter *a);

/*
 * usb4-router-tb3.c: the tb3 dialect (docs/ICM-PROTOCOL.md 5, R17-R21).
 * A tb3 router has the captured Alpine Ridge layout: host router
 * adapters 1-2 lane, 3 NHI (Upstream Adapter), 4 PCIe Down, 5 DP IN;
 * device router 1-2 lane (UFP), 3-4 lane (DFP), 5 NHI slot, 6 PCIe Up,
 * 7 PCIe Down, 8-11 DP OUT. Path CS uses the USB4 PATH_CS_0/1 format.
 */
USB4Router *usb4_router_new_tb3(USB4Fabric *f, bool is_host, unsigned ndfp,
                                USB4Device *dev);
void usb4_router_tb3_reset(USB4Router *r);
unsigned usb4_router_tb3_cs_size(USB4Router *r, unsigned cs, USB4Adapter *a);
bool usb4_router_tb3_mask(USB4Router *r, USB4Adapter *a, unsigned cs,
                          unsigned off, uint32_t *mask);
uint32_t usb4_router_tb3_read_dw(USB4Router *r, USB4Adapter *a, unsigned cs,
                                 unsigned off);
void usb4_router_tb3_side_effect(USB4Router *r, USB4Adapter *a, unsigned cs,
                                 unsigned off, uint32_t old, uint32_t new);
/*
 * Is [@addr, @addr + @n) of @cs accessible? A tb3 device router under a
 * software CM has a gap in its Router CS (usb4-tb3-sw-data.h).
 */
bool usb4_router_tb3_range_ok(USB4Router *r, unsigned cs, unsigned addr,
                              unsigned n);
/*
 * A tb3 device router below a USB4 host router (usb4-generic profile):
 * enumerated by a software CM from its power-on state, not by the ICM.
 */
bool usb4_router_tb3_sw_cm(USB4Router *r);
/*
 * May the tb3 device router @r send a hot plug event for adapter @a? A
 * software CM disables them by adapter type in Plug Events dword 1.
 */
bool usb4_router_tb3_hp_enabled(USB4Router *r, USB4Adapter *a);
/* Dword offset of the lane adapter's LANE_ADP_CS_1 (either dialect) */
unsigned usb4_adapter_lane_cs1(USB4Adapter *a);
/*
 * Lanes of the tb3 device router @r were bonded by a software CM: lane 1
 * of its Upstream Facing Port reports a hot unplug (observed).
 */
void usb4_router_tb3_bonded(USB4Router *r);
/*
 * DROM vendor and model IDs of the tb3 routers: QEMU's USB vendor ID, as
 * the usb4 dialect device router uses for its router ID.
 */
#define USB4_TB3_DROM_VENDOR        0x46f4
#define USB4_TB3_DROM_MODEL_HOST    0x0003
#define USB4_TB3_DROM_MODEL_DEVICE  0x0004
/* Build the TB3 DROM (with UID r->uuid) into r->drom. */
void usb4_drom_build_tb3(USB4Router *r);

/*
 * Dword offset of the PCIe adapter capability (Path Enable in bit 31 of
 * its first dword): ADP_PCIE_CS_0 at 0x10 (usb4), 0x39 (tb3, captured,
 * docs/ICM-PROTOCOL.md 5.1).
 */
unsigned usb4_adapter_pcie_cap(USB4Adapter *a);

/*
 * Identity accessors for the emulated ICM (docs/ICM-PROTOCOL.md 4.4).
 * usb4_router_tb3_uuid(): the 16 UUID bytes in event byte order. Device
 * router: the DROM UID little-endian then eight 0xff bytes (R11). Host
 * router: the link controller UUID (router dwords 0x102-0x105, each
 * dword little-endian, 5.1).
 * usb4_router_link_info(): link (the host lane adapter the router's
 * upstream connection hangs off, bits 2:0) | depth << 4. The ICM adds
 * the approved, rejected and boot bits.
 */
void usb4_router_tb3_uuid(USB4Router *r, uint8_t out[16]);
uint16_t usb4_router_link_info(USB4Router *r);

/*
 * usb4-router-img.c: captured register images (USB4Image). Layout sets
 * the adapters of @img (kind, HopIDs, lane wiring, storage); the caller
 * sets the ports, Upstream Adapter, identity and DROM. The image loaders
 * run from usb4_router_reset() after the model's own reset values.
 */
void usb4_router_img_layout(USB4Router *r, const USB4Image *img);
void usb4_router_img_free(USB4Router *r);
void usb4_router_img_router_image(USB4Router *r);
void usb4_router_img_adapter_image(USB4Router *r, USB4Adapter *a);
unsigned usb4_router_img_cs_size(USB4Router *r, unsigned cs, USB4Adapter *a);
/* Router CS: captured offset -> model offset; false: stored in r->xcs */
bool usb4_router_img_rtr_map(USB4Router *r, unsigned off, unsigned *ioff);
/* Adapter CS: captured offset -> model offset; false: stored in a->xcs */
bool usb4_router_img_map(USB4Adapter *a, unsigned off, unsigned *ioff);

/*
 * usb4-router-adl.c: the intel-adl host model (docs/USB4-HOSTS.md), the
 * captured Alder Lake-P host router: adapters 1-4 lane (USB4 ports 1-2),
 * 5-6 DP IN, 7 host interface, 8-9 PCIe Down, 12-13 USB3 Down, as a
 * captured image (usb4-router-img.c).
 */
void usb4_router_adl_layout(USB4Router *r, unsigned domain);
void usb4_router_adl_sb_image(USB4Router *r, USB4Port *p);
/* Router operation the capture shows; returns false if not handled. */
bool usb4_router_adl_op(USB4Router *r, unsigned op, uint32_t *meta,
                        uint32_t *data, unsigned *status, bool *ons);
/*
 * Sideband transaction to the on-board retimer of @p's link at @index.
 * @p is the host's USB4 port, or the Upstream Facing Port of an asm2464
 * device router (which reaches the same retimer from the other side).
 * Returns the response length; *rc / *nr as for an SB access.
 */
unsigned usb4_router_adl_rt_access(USB4Port *p, unsigned index, unsigned reg,
                                   unsigned len, bool wnr, uint8_t *buf,
                                   bool *rc, bool *nr);
/* Does a retimer answer at @index on @p's link (see rt_access)? */
bool usb4_router_adl_rt_present(USB4Port *p, unsigned index);
void usb4_router_adl_enumerated(USB4Router *r);

/*
 * usb4-router-asm2464.c: the asm2464 device router model
 * (docs/captures/ORICO-ASM2464.md), the ASMedia ASM2464PD of an ORICO
 * AAGM2-U4 NVMe enclosure as captured: adapters 1-2 lane (Upstream
 * Facing Port), 3 PCIe Up, 4 USB3 Up (disabled in the DROM, no image).
 */
void usb4_router_asm2464_layout(USB4Router *r);
void usb4_router_asm2464_reset(USB4Router *r);
void usb4_router_asm2464_sb_image(USB4Router *r, USB4Port *p);
bool usb4_router_asm2464_op(USB4Router *r, unsigned op, uint32_t *meta,
                            uint32_t *data, unsigned *status, bool *ons);
void usb4_router_asm2464_enumerated(USB4Router *r);
/* The link to @r dropped and @r was reset: hold its link a while */
void usb4_router_asm2464_link_lost(USB4Router *r);
/* Captured router UID (ROUTER_CS_7/8) and the DROM with UID @uid */
uint64_t usb4_router_asm2464_uid(void);
void usb4_router_asm2464_drom(USB4Router *r);

/*
 * usb4-router-asm.c: the asm4242 host model (docs/USB4-HOSTS.md 5), the
 * ASMedia ASM4242 host router of AM5 X870 boards from public sources
 * (docs/research/AM5-USB4.md 7, M2/M6/M11). It is the spec-derived router
 * of usb4-router.c with an inferred adapter layout, the published router
 * identity, NVM version, buffer figures and vendor quirks; no register
 * image exists.
 */
void usb4_router_asm_layout(USB4Router *r, const USB4AsmConfig *c);
/* After adapter_reset(): DP IN adapters and buffer figures */
void usb4_router_asm_adapter_reset(USB4Router *r, USB4Adapter *a);
/* Router operation; returns false if the shared code handles it. */
bool usb4_router_asm_op(USB4Router *r, unsigned op, uint32_t *meta,
                        uint32_t *data, unsigned *status, bool *ons);
/* Path CS dword @off of @a was written (side effect, quirk a) */
void usb4_router_asm_path_written(USB4Router *r, USB4Adapter *a,
                                  unsigned off, uint32_t old, uint32_t new);
/* DP IN adapter capability writable bits; false: no definition */
bool usb4_router_asm_adp_mask(USB4Adapter *a, unsigned off, uint32_t *mask);

/*
 * usb4-preos.c: the emulated pre-OS firmware CM (preos-cm=on): enumerate,
 * bond and tunnel every connected device router, then drop the events.
 */
void usb4_fabric_preos_cm(USB4Fabric *f);

/* usb4-drom.c */
uint8_t usb4_drom_crc8(const uint8_t *data, size_t len);
uint32_t usb4_drom_crc32(const uint8_t *data, size_t len);
void usb4_drom_build(USB4Router *r);
/*
 * Read back r->drom: the data of generic entry @type (NULL if absent),
 * and the vendor and model IDs (TBT3-compatible header bytes 16-19, or
 * the Product Descriptor of a version 3 DROM). False if not found.
 */
const uint8_t *usb4_drom_entry(USB4Router *r, unsigned type, unsigned *len);
bool usb4_drom_ids(USB4Router *r, uint16_t *vendor, uint16_t *model);

/* usb4-fabric.c, services used by the router model */
void usb4_fabric_hp_event(USB4Router *r, unsigned adapter, bool unplug);
void usb4_fabric_hp_enumerated(USB4Router *r);
void usb4_fabric_hp_timer(void *opaque);
void usb4_fabric_port_changed(USB4Port *p);
void usb4_peer_bond(struct USB4Peer *s);
void usb4_peer_clear(struct USB4Peer *s);
void usb4_icm_peer_event(USB4Port *p, bool connected);
void usb4_peer_send(struct USB4Peer *s, unsigned hop, uint8_t pdf,
                    const uint8_t *data, size_t len);
void usb4_fabric_peer_rx(USB4Port *p, unsigned hop, uint8_t pdf,
                         const uint8_t *data, size_t len);
void usb4_peer_control(USB4Router *hr, uint64_t route, uint8_t pdf,
                       const uint8_t *frame, size_t len);
int64_t usb4_link_reserve(void *opaque, bool upstream, uint64_t bytes);
/*
 * Device router @r leaves (@on) or re-enters its USB4 link for USB mode.
 * @quiet: inside a fabric reset, before the host router reports its
 * ports; only the cached link state is updated, no events.
 */
void usb4_fabric_set_usb_mode(USB4Router *r, bool on, bool quiet);
void usb4_fabric_reevaluate(USB4Fabric *f, USB4TunnelReason why);
void usb4_fabric_notify(USB4Router *r, unsigned event, unsigned info);
/*
 * ADP_PCIE_CS_0 LTSSM / ADP_USB3_GX_CS_4 link: is the tunnel through
 * this PCIe or USB3 adapter up?
 */
bool usb4_fabric_adapter_up(USB4Router *r, USB4Adapter *a);
USB4Router *usb4_fabric_parent_router(USB4Router *r);
bool usb4_fabric_router_connected(USB4Router *r);
/*
 * Follow a HopID 8 path (Guide Table 5-2 for PCIe, Table 5-4 for USB3
 * Gen X) from protocol adapter @src of @sr to protocol adapter @dst.
 * Returns NULL if valid, else why not.
 */
const char *usb4_fabric_hop8_path_check(USB4Router *sr, USB4Adapter *src,
                                        USB4Adapter *dst);

/*
 * usb4-icm.c, called by the fabric when an ICM is attached
 * (docs/ARCHITECTURE.md 4.2: in the AR profile the ICM consumes hot
 * plug events internally, no native hot plug packet reaches the guest).
 */
void usb4_icm_hotplug(USB4ICM *icm, USB4Router *r, unsigned adapter,
                      bool unplug);
/*
 * Power-on / host router reset: the firmware re-enumerates the fabric.
 * @wakeup: the machine's S3 wakeup reset (R34: saved devices restored).
 */
void usb4_icm_reset(USB4ICM *icm, bool wakeup);

/* usb4-fabric-usb3.c: inputs of the USB3 Gen X tunnel of router @r */
void usb4_fabric_usb3_inputs(USB4Router *r, USB4TunnelInputs *in,
                             const char **why_down, const char **why_up);

#endif /* HW_USB4_FABRIC_INT_H */
