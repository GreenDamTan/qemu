/*
 * USB4 / Thunderbolt 3 host emulation - internal interfaces
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. See docs/ARCHITECTURE.md
 * in the usb4-emu repository for the component split:
 *
 *   [1] host interface (usb4-host.c)  <-- ring 0 frames -->  [2] fabric
 *   (usb4-fabric.c, usb4-ctl.c)  -->  [3] tunnel evaluator (usb4-tunnel.c)
 *   -->  [4] PCI integration (usb4-tunnel-port.c)
 *
 * Each component only talks to its neighbours through the functions
 * declared here.
 */

#ifndef HW_USB4_INTERNAL_H
#define HW_USB4_INTERNAL_H

#include "qapi/qapi-types-common.h"
#include "hw/usb4/usb4.h"

/* ------------------------------------------------------------------ */
/* Profiles (docs/ARCHITECTURE.md section 2)                           */
/* ------------------------------------------------------------------ */

typedef enum USB4Profile {
    USB4_PROFILE_USB4_GENERIC = 0,
    /*
     * Intel Thunderbolt 3 controller impersonation with the firmware CM
     * (ICM-PROTOCOL.md). One profile for every TB3 controller: the
     * controller variant (USB4Tb3Host) only selects the PCI identity,
     * the host router layout and the ICM message dialect. Profile names
     * tb3-alpine-ridge, tb3-titan-ridge (ICM-TITAN-RIDGE.md) and
     * tb3-ice-lake (ICM-ICE-LAKE.md).
     */
    USB4_PROFILE_TB3_ALPINE_RIDGE = 1,
} USB4Profile;

/*
 * Controller variant of the TB3 firmware-CM profile: host router layout
 * (usb4-router-tb3.c) and identity. Alpine Ridge LP is the captured
 * P14s controller (ICM-PROTOCOL.md 1, 5.1); the Titan Ridge variants
 * are inferred (docs/ICM-TITAN-RIDGE.md).
 */
typedef enum USB4Tb3Host {
    USB4_TB3_HOST_AR_LP = 0,    /* JHL6240, one port */
    USB4_TB3_HOST_TR_2C = 1,    /* JHL7340, one port */
    USB4_TB3_HOST_TR_4C = 2,    /* JHL7540, two ports */
    /*
     * Ice Lake integrated Thunderbolt (docs/ICM-ICE-LAKE.md, inferred):
     * two ports, the Titan Ridge 4C host router layout.
     */
    USB4_TB3_HOST_ICL = 3,
} USB4Tb3Host;

/* A TB3 host router variant with two Thunderbolt ports (4C layout). */
static inline bool usb4_tb3_host_two_ports(USB4Tb3Host h)
{
    return h == USB4_TB3_HOST_TR_4C || h == USB4_TB3_HOST_ICL;
}

/* ICM message dialect (docs/ICM-TITAN-RIDGE.md 2) */
typedef enum USB4ICMDialect {
    USB4_ICM_DIALECT_AR = 0,    /* Alpine Ridge, ICM-PROTOCOL.md 4 */
    USB4_ICM_DIALECT_TR = 1,    /* Titan Ridge, ICM-TITAN-RIDGE.md 3 */
    /* Ice Lake: the Titan Ridge layouts, ICM-ICE-LAKE.md 3 */
    USB4_ICM_DIALECT_ICL = 2,
} USB4ICMDialect;

typedef enum USB4Dialect {
    USB4_DIALECT_USB4 = 0,
    USB4_DIALECT_TB3 = 1,
} USB4Dialect;

/*
 * Host router preset of the usb4-generic profile (docs/USB4-HOSTS.md):
 * the spec-derived minimal router, the captured Intel Alder Lake-P
 * integrated host router (usb4-router-adl.c), the ASMedia ASM4242
 * discrete host router of AM5 X870 boards, built from public sources
 * only (usb4-router-asm.c, docs/research/AM5-USB4.md 7), or an AMD
 * integrated USB4 host router (Yellow Carp / Pink Sardine), public
 * sources only: the minimal router with AMD's router identity
 * (docs/USB4-HOSTS.md 7, inferred).
 */
typedef enum USB4HostModel {
    USB4_HOST_MODEL_MINIMAL = 0,
    USB4_HOST_MODEL_INTEL_ADL = 1,
    USB4_HOST_MODEL_ASM4242 = 2,
    USB4_HOST_MODEL_AMD = 3,
} USB4HostModel;

/*
 * asm4242 host model options (docs/USB4-HOSTS.md 5). Adapter numbers are
 * inferred, not observed, so they are configurable: lanes are always
 * 1-4 (USB4 ports 1 and 2); @adp_dp is the first of two DP IN adapters
 * (0: none), @adp_hi the Host Interface adapter, @adp_pcie and @adp_usb3
 * the first of two PCIe / USB3 Gen X Downstream adapters.
 */
typedef struct USB4AsmConfig {
    uint8_t adp_dp;
    uint8_t adp_hi;
    uint8_t adp_pcie;
    uint8_t adp_usb3;
    /* Host Interface adapter path Pending Packets latches (quirk a) */
    bool quirk_pending;
    /* 174 lane buffers and baMaxHI 32 (quirk c, 7-bit credit overflow) */
    bool quirk_credits;
    /* NVM version and date as Linux shows them (hex); version 0: no NVM */
    uint32_t nvm_version;
    uint32_t nvm_date;
} USB4AsmConfig;

/* Validate an asm4242 adapter layout; false with @errp set if invalid. */
bool usb4_asm_config_check(const USB4AsmConfig *c, Error **errp);

/* ------------------------------------------------------------------ */
/* Control packets (Spec 2.0 section 6.4, ring framing section 12.3)   */
/* ------------------------------------------------------------------ */

/*
 * Protocol Defined Field values carried in the SOF/EOF descriptor
 * fields of a ring 0 frame (Spec Table 6-? "Control Packet Types").
 */
enum {
    USB4_PDF_READ = 0x1,        /* Read Request / Read Response */
    USB4_PDF_WRITE = 0x2,       /* Write Request / Write Response */
    USB4_PDF_NOTIFY = 0x3,      /* Notification Packet (errors) */
    USB4_PDF_NOTIFY_ACK = 0x4,  /* Notification Acknowledgment */
    USB4_PDF_HOTPLUG = 0x5,     /* Hot Plug Event */
    USB4_PDF_XDOMAIN_REQ = 0x6, /* Inter-Domain Request */
    USB4_PDF_XDOMAIN_RESP = 0x7,/* Inter-Domain Response */
    USB4_PDF_NOTIFY_ACK_ENH = 0x8, /* Enhanced Notification Ack (v2) */
    USB4_PDF_ICM_EVENT = 0xa,   /* TB3 firmware CM only */
    USB4_PDF_ICM_REQ = 0xb,
    USB4_PDF_ICM_RESP = 0xc,
};

/* Config space selector (Spec Table 6-? "Configuration Space" field). */
enum {
    USB4_CS_PATH = 0,
    USB4_CS_ADAPTER = 1,
    USB4_CS_ROUTER = 2,
    USB4_CS_COUNTERS = 3,
};

/* Max control packet payload incl. header and CRC (Spec 6.4). */
#define USB4_CTL_MAX_FRAME 256
#define USB4_PEER_MAX_DATA 4096

/* CRC32C (Castagnoli) as used by control packets, Spec 6.4.1.x. */
uint32_t usb4_crc32c(const uint8_t *data, size_t len);

/*
 * Control packets on the wire are big-endian dwords. A frame as stored in
 * a ring buffer is the packet followed by its CRC32C (big-endian).
 * Returns true when the trailing CRC matches.
 */
bool usb4_ctl_frame_crc_ok(const uint8_t *frame, size_t len);
/* Append the CRC to a frame of len bytes; buffer must have len + 4. */
size_t usb4_ctl_frame_seal(uint8_t *frame, size_t len);

/* ------------------------------------------------------------------ */
/* Host interface <-> fabric                                           */
/* ------------------------------------------------------------------ */

typedef struct USB4Host USB4Host;     /* the PCI function (usb4-host.c) */
typedef struct USB4Fabric USB4Fabric; /* router tree (usb4-fabric.c) */
void usb4_fabric_peer_tx(USB4Fabric *f, unsigned ring, uint8_t pdf,
                         const uint8_t *data, size_t len);
void usb4_host_peer_rx(USB4Host *h, unsigned ring, uint8_t pdf,
                       const uint8_t *data, size_t len);
typedef struct USB4Device USB4Device; /* a device router (usb4-device.c) */
typedef struct USB4TunnelPort USB4TunnelPort; /* usb4-tunnel-port.c */

/*
 * Host interface -> fabric. Called when the guest completes a TX
 * descriptor on ring 0 (EOF set). @pdf is the descriptor's EOF PDF,
 * @frame/@len the gathered frame including trailing CRC. The fabric
 * validates the CRC itself and silently drops bad frames. May be called
 * from MMIO context: the fabric must not hot-plug from here, only change
 * state and queue replies (usb4_host_rx_frame()).
 */
void usb4_fabric_tx_frame(USB4Fabric *f, uint8_t pdf,
                          const uint8_t *frame, size_t len);

/*
 * Fabric -> host interface. Queue a frame (already sealed with CRC)
 * for delivery on RX ring 0 with SOF and EOF PDF = @pdf. The host keeps
 * an internal FIFO and delivers as soon as the guest supplies RX
 * descriptors; it never drops frames unless the FIFO (>= 64 frames)
 * overflows or the host interface is reset.
 */
void usb4_host_rx_frame(USB4Host *h, uint8_t pdf,
                        const uint8_t *frame, size_t len);
/* The RX path of usb4_host_rx_frame() after the fault rules. */
void usb4_host_rx_deliver(USB4Host *h, uint8_t pdf,
                          const uint8_t *frame, size_t len);

/*
 * Test-only QMP fault injection on usb4-host (usb4-fault.c,
 * docs/FAULTS.md): x-reply-faults, x-reply-fault-state, x-host-reset,
 * x-icm-mode. usb4_faults_new() adds the properties to @h.
 */
typedef struct USB4Faults USB4Faults;
USB4Faults *usb4_faults_new(USB4Host *h);
void usb4_faults_free(USB4Faults *fl);
/* True if the frame was consumed (dropped or delayed). */
bool usb4_faults_rx(USB4Faults *fl, uint8_t pdf, const uint8_t *frame,
                    size_t len);
/* Host interface reset: delayed frames are discarded. */
void usb4_faults_hi_reset(USB4Faults *fl);
/* Operating mode for the outbound mailbox bits 11:8 (default 3). */
uint8_t usb4_faults_icm_mode(USB4Faults *fl);
/* A reset the guest did not ask for: host router or host interface. */
void usb4_host_inject_reset(USB4Host *h, bool router);

/* Host interface reset / guest driver gone: drop fabric-side pending
 * state such as unacknowledged hot-plug retransmits. */
void usb4_fabric_host_reset(USB4Fabric *f);
/*
 * Firmware CM: hold config requests (@on) or serve the held ones and
 * stop holding (ICM-PROTOCOL.md 6.2, R8: delayed, never dropped).
 */
void usb4_fabric_cfg_hold(USB4Fabric *f, bool on);
/*
 * Can the fabric take a frame with @pdf now? False while config
 * requests are held and the hold queue is full: the host then leaves the
 * TX descriptor pending (backpressure) until usb4_host_tx_resume().
 */
bool usb4_fabric_tx_ready(USB4Fabric *f, uint8_t pdf);
void usb4_host_tx_resume(USB4Host *h);

/* ------------------------------------------------------------------ */
/* Fabric construction                                                  */
/* ------------------------------------------------------------------ */

typedef struct USB4FabricConfig {
    USB4Profile profile;
    USB4Dialect dialect;        /* host router dialect */
    uint16_t router_vendor_id;  /* ROUTER_CS_0 vendor/product */
    uint16_t router_device_id;
    uint8_t num_usb4_ports;     /* downstream USB4 ports on the host */
    uint8_t display_port;
    USB4Tb3Host tb3_host;       /* tb3 dialect: host router layout */
    QemuUUID uuid;              /* host router UUID / unique id */
    USB4HostModel host_model;   /* usb4 dialect host router preset */
    uint8_t host_domain;        /* intel-adl: domain 0-1; amd: 0-3 */
    USB4AsmConfig asm4242;      /* asm4242 host model options */
    /*
     * Stable per-host discriminator (usb4-host: a hash of its QOM path and
     * host-domain), for identities that must differ between hosts whose
     * device routers are otherwise configured alike.
     */
    uint64_t host_salt;
    /*
     * Emulated platform firmware runs a software CM before the OS at every
     * power-on and for devices attached before the OS takes over
     * (docs/USB4-HOSTS.md, usb4-preos.c).
     */
    bool preos_cm;
    /*
     * preos-usb3: that firmware CM also builds a USB3 tunnel to every
     * device router with a USB3 Gen X Upstream adapter (usb4-preos.c).
     */
    bool preos_usb3;
} USB4FabricConfig;

USB4Fabric *usb4_fabric_new(USB4Host *h, const USB4FabricConfig *cfg);
void usb4_fabric_free(USB4Fabric *f);
/*
 * preos-cm: the OS has taken over the host interface (first guest BAR
 * access after reset); the firmware CM stops handling new devices.
 */
void usb4_fabric_preos_end(USB4Fabric *f);
/* Power-on / system reset of the whole fabric (all config spaces). */
void usb4_fabric_reset(USB4Fabric *f);
/* The same reset from the machine's S3 wakeup (attachments kept). */
void usb4_fabric_wakeup_reset(USB4Fabric *f);

/*
 * Device router attach/detach on host USB4 port @port (1-based).
 * Attach makes the lane adapters of that port report link up and queues
 * a hot-plug event towards the CM; detach does the reverse and runs
 * the tunnel evaluator (surprise removal if a tunnel was up).
 */
bool usb4_fabric_attach(USB4Fabric *f, unsigned port, USB4Device *d,
                        Error **errp);
void usb4_fabric_detach(USB4Fabric *f, unsigned port);

/*
 * Number of paths (rings) of the host interface. The host router's
 * Host Interface Adapter reports Max Input/Output HopID = this - 1
 * (Spec Table 8-9), so usb4-host.c must report the same Total Paths in
 * its Host Interface Capabilities register (Spec 12.6.3.1.1).
 */
#define USB4_HOST_IF_TOTAL_PATHS 16

/*
 * Routing ID (bus << 8 | devfn, non-FPB scheme) of the PCIe downstream
 * port backing host USB4 port @port. Reported by the Get PCIe
 * Downstream Entry Mapping router operation (Spec 8.3.1.3.1). Optional:
 * the default 0 means "not known".
 */
void usb4_fabric_set_pcie_down_rid(USB4Fabric *f, unsigned port,
                                   uint16_t rid);

/* ------------------------------------------------------------------ */
/* Tunnel evaluator (docs/ARCHITECTURE.md section 4.3)                  */
/* ------------------------------------------------------------------ */

typedef enum USB4TunnelState {
    USB4_TUNNEL_DOWN = 0,
    USB4_TUNNEL_UP,
} USB4TunnelState;

typedef enum USB4TunnelReason {
    USB4_TUNNEL_REASON_UP = 0,
    USB4_TUNNEL_REASON_ADMIN_DOWN, /* CM cleared a path / enable */
    USB4_TUNNEL_REASON_EJECT,      /* orderly unplug */
    USB4_TUNNEL_REASON_SURPRISE,   /* device gone while tunnel up */
} USB4TunnelReason;

/*
 * Pure input snapshot of fabric state for one host PCIe down adapter
 * to device PCIe up adapter pair. Filled by the fabric, evaluated by
 * usb4_tunnel_evaluate() which has no side effects.
 */
typedef struct USB4TunnelInputs {
    bool device_attached;
    bool lanes_up;
    bool host_ready_for_pcie;
    bool device_ready_for_pcie;
    bool path_down_valid;   /* host PCIe down -> device PCIe up, all hops */
    bool path_up_valid;     /* device PCIe up -> host PCIe down */
    bool host_pcie_enabled; /* Path Enable on host PCIe down adapter */
    bool dev_pcie_enabled;  /* Path Enable on device PCIe up adapter */
    /*
     * Daisy chain: the PCIe tunnel of the parent device router is up, so
     * the PCIe switch holding the parent's PCIe Down adapter is
     * reachable. Always true below the host router.
     */
    bool upstream_tunnel_up;
} USB4TunnelInputs;

USB4TunnelState usb4_tunnel_evaluate(const USB4TunnelInputs *in);

/*
 * Fabric -> PCI integration. Called synchronously whenever the
 * evaluated state of the tunnel to @dev changes. On a down transition
 * the tunnel port closes its gate before returning (Gate before you
 * unplug, AGENTS.md); realise/unplug work is deferred to a bottom half.
 */
/*
 * A device router started a new attachment life: tunnel targets holding
 * an endpoint for a link retrain re-check that its router is still the
 * one they hold it for.
 */
void usb4_tunnel_retrain_recheck(void);
/*
 * The fabric's tunnel to @dev stayed up through a host router reset (a
 * firmware CM rebuilt it within the reset, so no transition fired): a
 * live endpoint inserted for @dev's router now stands for it in the
 * attachment life the reset began.
 */
void usb4_tunnel_port_reattach(USB4TunnelPort *p, USB4Device *dev);
bool usb4_tunnel_port_set_dock_nvme(USB4TunnelPort *p, USB4Device *dev,
                                   bool disconnected, Error **errp);
void usb4_tunnel_port_set_state(USB4TunnelPort *p, USB4Device *dev,
                                USB4TunnelState st, USB4TunnelReason why);

/* Current evaluated PCIe tunnel state of host USB4 port @port. */
USB4TunnelState usb4_fabric_tunnel_state(USB4Fabric *f, unsigned port);
/* Is the device router on host USB4 port @port in USB mode (R33)? */
bool usb4_fabric_port_usb_mode(USB4Fabric *f, unsigned port);
/*
 * Added by the PCI-integration worker. PCIe requester ID (bus << 8 |
 * devfn) of the tunnel root port, for the "Get PCIe Downstream Entry
 * Mapping" router operation (usb4_fabric_set_pcie_down_rid()). The port
 * sits on the root bus, so the value is stable once realised. Returns
 * 0 for NULL.
 */
uint16_t usb4_tunnel_port_rid(USB4TunnelPort *p);
/*
 * tb3-alpine-ridge (usb4-host): gate @p as the power domain of the
 * controller below it (R27), and give a tunnel that is up at machine
 * reset its endpoint as a cold insertion (R25).
 */
void usb4_tunnel_port_power_domain(USB4TunnelPort *p, bool powered);
/*
 * True while the bridge itself resets the domain below it as a
 * controller power-up (root-bus usb4-tunnel-bridge arrival, ARCHITECTURE.md
 * 4.4a), so a reset hold phase below does not take it for machine
 * power-on.
 */
bool usb4_tunnel_port_power_cycling(USB4TunnelPort *p);
void usb4_tunnel_port_cold_reconcile(USB4TunnelPort *p, USB4Device *dev);
/*
 * usb4-acpi.c: the usb4-host whose tunnel port is @port, or the only
 * usb4-host in the machine when that is unambiguous; NULL otherwise.
 */
PCIDevice *usb4_host_for_tunnel_port(PCIDevice *port);

/*
 * Daisy chaining. Attach device router @d to downstream USB4 port
 * @dport (1-based, counting downstream ports only) of the attached
 * device router @parent. Detach works at any depth; detaching a router
 * also detaches every router below it (surprise removal of the whole
 * subtree). usb4_fabric_detach() is the host port shorthand.
 */
bool usb4_fabric_attach_chained(USB4Fabric *f, USB4Device *parent,
                                unsigned dport, USB4Device *d, Error **errp);
void usb4_fabric_detach_device(USB4Fabric *f, USB4Device *d);

/*
 * In-emulator configuration access, for code that manages the fabric
 * the way a connection manager does (the emulated ICM, docs/
 * ARCHITECTURE.md 4.2b) without ring 0 frames. @route is a Route String
 * (Spec 6.4.2.2), followed like a control packet; @cs a USB4_CS_* value;
 * @adp is ignored for USB4_CS_ROUTER; @n is 1..60 dwords. Same register
 * semantics and side effects (including tunnel re-evaluation) as a
 * Read/Write Request from the guest. Returns false, with nothing sent to
 * the guest, where the wire would give an error notification or no
 * response: unreachable router, link down, uninitialized router and not
 * router CS, missing adapter, or an out-of-range offset (a write stores
 * the in-range part first, like the wire).
 */
bool usb4_fabric_cfg_read(USB4Fabric *f, uint64_t route, unsigned cs,
                          unsigned adp, unsigned off, unsigned n,
                          uint32_t *out);
bool usb4_fabric_cfg_write(USB4Fabric *f, uint64_t route, unsigned cs,
                           unsigned adp, unsigned off, unsigned n,
                           const uint32_t *in);

/* ------------------------------------------------------------------ */
/* Device router (usb4-device.c)                                        */
/* ------------------------------------------------------------------ */

/* Accessors the fabric uses on a device router object. */
USB4Dialect usb4_device_dialect(USB4Device *d);
const char *usb4_device_nvme_drive(USB4Device *d);  /* blockdev id */
bool usb4_device_dock_nvme_hotplug(USB4Device *d);
bool usb4_device_nvme_disconnected(USB4Device *d);
const char *usb4_device_nvme_serial(USB4Device *d);
const char *usb4_device_nvme_model(USB4Device *d);
const char *usb4_device_nvme_firmware(USB4Device *d);
OnOffAuto usb4_device_nvme_use_intel_id(USB4Device *d);
/* nvme-ns layout "nsid:drive[;...]" and Identify NN (docs/HARNESS.md) */
const char *usb4_device_nvme_namespaces(USB4Device *d);
uint32_t usb4_device_nvme_nn(USB4Device *d);
/* Per-device router state lives in the fabric; this is its handle. */
void *usb4_device_get_router(USB4Device *d);
/*
 * The attachment life of @d's router (usb4-fabric.c): 0 when @d has no
 * router linked to the host router, else a number that changes whenever
 * the router is plugged in, loses its upstream link or goes through a
 * host router reset other than the machine's S3 wakeup.
 */
uint64_t usb4_device_router_life(USB4Device *d);
void usb4_device_set_router(USB4Device *d, void *router);

/* Host accessors used by usb4-device.c and the tunnel port. */
USB4Fabric *usb4_host_get_fabric(USB4Host *h);
USB4TunnelPort *usb4_host_get_tunnel_port(USB4Host *h); /* USB4 port 1 */
/* Tunnel target backing the PCIe Down adapter of USB4 port @port (1-2). */
USB4TunnelPort *usb4_host_get_port_tunnel(USB4Host *h, unsigned port);

/* Added by the host-interface worker. */
USB4Profile usb4_host_profile(USB4Host *h);
/* The usb4-host that owns a usb4-bus, or NULL. */
USB4Host *usb4_host_from_bus(BusState *bus);
unsigned usb4_host_num_ports(USB4Host *h);
/* Port occupancy bookkeeping done by usb4-device realize/unrealize. */
bool usb4_host_claim_port(USB4Host *h, unsigned port, USB4Device *d,
                          Error **errp);
void usb4_host_release_port(USB4Host *h, unsigned port, USB4Device *d);
/* The device router on host USB4 port @port (1-based), or NULL. */
USB4Device *usb4_host_port_device(USB4Host *h, unsigned port);

/*
 * Daisy chaining: number of downstream USB4 ports of a device router
 * (each with a PCIe Downstream adapter), and the tunnel target behind
 * the PCIe Downstream adapter of downstream port @dport (1-based). The
 * fabric passes that target to usb4_tunnel_port_set_state() for the
 * PCIe tunnel of the router attached to @dport. NULL: no PCI side yet.
 */
unsigned usb4_device_downstream_ports(USB4Device *d);
USB4TunnelPort *usb4_device_get_pcie_down_target(USB4Device *d,
                                                 unsigned dport);
/*
 * The PCI side (usb4-tunnel-dsp) registers (@tp) or withdraws (NULL) the
 * target of downstream port @dport. Registering replays the current
 * state of the chained router's PCIe tunnel to it.
 */
void usb4_device_set_pcie_down_target(USB4Device *d, unsigned dport,
                                      USB4TunnelPort *tp);
/* Routing ID of that target, 0 if none (Get PCIe DS Entry Mapping). */
uint16_t usb4_device_pcie_down_rid(USB4Device *d, unsigned dport);
/*
 * State of the PCIe tunnel of the router on downstream port @dport of
 * device router @parent; *child is that router's device (or NULL).
 */
USB4TunnelState usb4_fabric_chained_tunnel(USB4Fabric *f, USB4Device *parent,
                                           unsigned dport,
                                           USB4Device **child);

/*
 * Device router preset (usb4-device "device-model"): the spec-derived
 * router of usb4-router.c, or the captured ASMedia ASM2464PD
 * (usb4-router-asm2464.c, docs/captures/ORICO-ASM2464.md).
 */
typedef enum USB4DeviceModel {
    USB4_DEVICE_MODEL_DEFAULT = 0,
    USB4_DEVICE_MODEL_ASM2464 = 1,
} USB4DeviceModel;
USB4DeviceModel usb4_device_model(USB4Device *d);
/* Router UID ("uid" property); 0: the preset's default */
uint64_t usb4_device_uid(USB4Device *d);
/*
 * dialect=tb3 on a USB4 host: lc-uuid=captured gives the link controller
 * the UUID captured from the real dock (a fixture for one dock), the
 * default (derived) a stable one of its own per device.
 */
bool usb4_device_lc_uuid_captured(USB4Device *d);

/* More device router accessors (DROM strings, 1-based host port). */
unsigned usb4_device_port(USB4Device *d);
USB4Host *usb4_device_host(USB4Device *d);
unsigned usb4_device_root_port(USB4Device *d);
/*
 * Test-only (x-cable, docs/FAULTS.md): pull (@in false) or put back the
 * cable of @d. Pulling is the surprise removal of device_del without
 * destroying the object. Never from MMIO context.
 */
bool usb4_device_set_cable(USB4Device *d, bool in, Error **errp);
const char *usb4_device_vendor_name(USB4Device *d);
const char *usb4_device_model_name(USB4Device *d);
/* Dock mode: a PCIe switch with NVMe, NIC and xHCI behind the tunnel. */
unsigned usb4_device_card_branch(USB4Device *d, bool *connected);
const char *usb4_device_pcie_slot(USB4Device *d, unsigned index);
bool usb4_device_dock(USB4Device *d);
const char *usb4_device_nic_netdev(USB4Device *d);  /* netdev id */
const char *usb4_device_usb_drive(USB4Device *d);   /* blockdev id */

/*
 * USB3 tunneling (usb4-usb3.c). Fabric -> device router: the USB3 Gen X
 * tunnel to @d changed state. Called synchronously from the fabric (may
 * be MMIO context): going down detaches the USB devices behind the
 * enclosure in this call (the gate), coming up attaches them from a
 * bottom half.
 */
void usb4_device_usb3_tunnel(USB4Device *d, USB4TunnelState st,
                             USB4TunnelReason why);
/* ':'-separated ids of the USB devices behind @d ("usb3-dev"), or NULL */
const char *usb4_device_usb3_devs(USB4Device *d);
/* usb4-device.c: record a USB3 tunnel transition (x-usb3-tunnel) */
void usb4_device_note_usb3(USB4Device *d, bool up, USB4TunnelReason why);
/* "id:1 id2:0 ..." attached state of @d's usb3-dev devices (g_free) */
char *usb4_usb3_attached_str(USB4Device *d);
/* usb4-device realize/unrealize: register / forget @d's USB devices */
void usb4_usb3_device_realized(USB4Device *d);
void usb4_usb3_device_unrealized(USB4Device *d);

/* ------------------------------------------------------------------ */
/* Emulated firmware connection manager (usb4-icm.c), TB3 profile only. */
/* Wire contract: docs/ICM-PROTOCOL.md (Alpine Ridge, R1-R31) and      */
/* docs/ICM-TITAN-RIDGE.md (Titan Ridge dialect, T1-T12).              */
/* ------------------------------------------------------------------ */

typedef struct USB4ICM USB4ICM;

typedef struct USB4ICMConfig {
    USB4ICMDialect dialect;    /* message set, ICM-TITAN-RIDGE.md 3 */
    uint16_t device_id;        /* TR driver-ready word 3 (NHI device ID) */
    uint32_t nvm_version;      /* TR driver-ready word 2 */
    uint8_t security;          /* ICM-PROTOCOL.md 4.1: 0 none, 1 user */
    bool rtd3;                 /* driver-ready flags bit 6 (R8) */
    bool bios_assist;          /* R30: BIOS Assist (driver-ready flags) */
    uint8_t boot_acl_slots;    /* 0 or 16 (R8, R14) */
    bool preboot;              /* R25: tunnel attached devices at power-on */
    bool preboot_acl_only;     /* R25 before 2026-10-15: boot-ACL ones only */
    /*
     * R33: an unapproved USB4 device router falls back to USB this long
     * after the firmware enumerated it (0: never).
     */
    uint32_t usb_fallback_ms;
    /*
     * R8: after driver ready, config requests are held this long while
     * the firmware announces attached devices (ICM-PROTOCOL.md 6.2,
     * 13.5); the first driver ready after power-on and later ones.
     */
    uint32_t first_ready_hold_ms;
    uint32_t ready_hold_ms;
    /*
     * R10: approve timing; 0, 0 = synchronous. Observed PCIe link up
     * 89 ms and response 383 ms after the request (ORICO, 13.3).
     */
    uint32_t approve_link_ms;
    uint32_t approve_resp_ms;
    uint32_t boot_acl[32];     /* R26: initial ACL, 16 x (bytes 0-3, 4-7) */
} USB4ICMConfig;

/* Created by the host for the AR profile, attached to its fabric. */
USB4ICM *usb4_icm_new(USB4Fabric *f, const USB4ICMConfig *cfg);
void usb4_icm_free(USB4ICM *icm);
void usb4_fabric_set_icm(USB4Fabric *f, USB4ICM *icm);
/*
 * Host -> ICM: a ring 0 TX frame with PDF 11 (ICM command, R5).
 * @frame is the payload followed by its CRC-32C trailer.
 */
void usb4_icm_tx_frame(USB4ICM *icm, const uint8_t *frame, size_t len);
/*
 * Host -> ICM: NHI mailbox command (ICM-PROTOCOL.md 2.3, R3). Returns
 * false when the command is not supported (error bit 30).
 */
bool usb4_icm_mailbox(USB4ICM *icm, uint8_t cmd, uint32_t data);
/*
 * Parse a boot-acl property value (R26): UUIDs in the sysfs unique_id
 * form, separated by ';'. Fills @acl (16 slots of two words, empty
 * slots all ones). Returns false with @errp set on a malformed list.
 */
/* The next reset is a controller power-up, not machine power-on (R27). */
void usb4_icm_next_reset_hot(USB4ICM *icm);
/*
 * R32: leave ICM commands unanswered (BIOS Assist, between the last
 * device's departure and the controller's power-off). Events are still
 * sent; a reset of the ICM ends the silence.
 */
void usb4_icm_set_silent(USB4ICM *icm, bool silent);
/*
 * R33: a device router changed between USB4 and USB mode; the host
 * reconciles the USB device on its xHCI from a bottom half.
 */
void usb4_host_usb_mode_changed(USB4Host *h);

/* usb4-tb3-switch.c: how the firmware presents the integrated xHCI */
typedef enum USB4XhciMode {
    USB4_XHCI_NORMAL,
    USB4_XHCI_HIDDEN,           /* BIOS Assist (R30) */
    USB4_XHCI_NO_RESOURCES,     /* BIOS Assist, USB fallback in POST (R33) */
} USB4XhciMode;
struct DeviceState;
void usb4_tb3_xhci_set_mode(struct DeviceState *xhci, USB4XhciMode mode);
bool usb4_icm_parse_boot_acl(const char *list, uint32_t acl[32],
                             Error **errp);

/* ------------------------------------------------------------------ */
/* ACPI (usb4-acpi.c)                                                   */
/* ------------------------------------------------------------------ */

/* True if a usb4-host with profile=usb4-generic exists in the machine,
 * in which case the machine's ACPI builder adds the USB4 _OSC grant
 * and the _DSD port mapping. */
bool usb4_acpi_generic_present(void);

#endif /* HW_USB4_INTERNAL_H */
