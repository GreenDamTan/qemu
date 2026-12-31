/*
 * USB4 / Thunderbolt 3 device router on the usb4 bus
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. A usb4-device stands for
 * one device router (an enclosure) plugged into a downstream USB4 port of
 * a usb4-host. Its router state (config spaces, DROM) lives in the fabric;
 * this object only carries the user's configuration and the attach/detach
 * lifecycle. It is hot-pluggable:
 *
 *   device_add usb4-device,bus=u4.0,port=1,drive=disk0,serial=S1
 *   device_del <id>
 *
 * Daisy chaining: a device router with downstream-ports=N has N
 * downstream USB4 ports; another usb4-device on the same bus names it
 * with parent=<id> and picks one with port=<1..N>:
 *
 *   -device usb4-device,id=enc0,bus=u4.0,port=1,downstream-ports=1,...
 *   -device usb4-device,id=enc1,bus=u4.0,parent=enc0,port=1,...
 *
 * Removing the parent unplugs the whole chain below it (the children
 * stay as objects and plug back in when a usb4-device with the parent's
 * id is added again).
 *
 * The NVMe endpoint behind the tunnel is created later by the tunnel port
 * from the "drive" id; this device never attaches the block backend
 * itself (docs/ARCHITECTURE.md section 4.5).
 *
 * device-model selects the router: "default" is the spec-derived router
 * of usb4-router.c; "asm2464" is the ASMedia ASM2464PD captured in an
 * ORICO AAGM2-U4 enclosure (docs/captures/ORICO-ASM2464.md): captured
 * router ID 174c:2463, DROM ("ASMedia" / "246x"), adapter layout,
 * register images and quirks, and on q35 the ASM2464's PCIe switch
 * (1b21:2463 upstream and downstream port) in front of the NVMe. Every
 * asm2464 router has the captured router UID unless "uid" is set (give
 * a second enclosure its own).
 *
 * dialect=tb3 on a usb4-generic host is the CalDigit TS3 Plus as a
 * software CM finds it (docs/USB4-HOSTS.md 8). Its link controller UUID,
 * which Linux shows as unique_id, is derived per device by default, so
 * two docks never share one; lc-uuid=captured gives the captured value
 * instead (one dock that looks like the real one, as in the replay).
 */

#include "qemu/osdep.h"
#include "hw/block/storage-health.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "qom/object.h"
#include "net/net.h"
#include "usb4-internal.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(USB4Device, USB4_DEVICE)

/* Downstream USB4 ports of one device router (fabric: USB4_MAX_PORTS-1) */
#define USB4_DEV_MAX_DFP 3

struct USB4Device {
    DeviceState parent_obj;

    /* properties */
    uint32_t port;          /* 1-based host USB4 port */
    char *dialect_str;      /* "usb4" or "tb3" */
    char *drive;            /* -drive / -blockdev id for the NVMe */
    char *serial;
    char *nvme_model;
    char *nvme_firmware;
    OnOffAuto nvme_use_intel_id;
    bool dock_nvme_hotplug;
    bool nvme_disconnected;
    char *nvme_namespaces;  /* "nsid:drive[;...]", docs/HARNESS.md */
    uint32_t nvme_nn;       /* NVMe Identify NN (0: default) */
    char *vendor_name;      /* DROM strings */
    char *model_name;
    char *pcie_slot[2];
    bool dock;              /* PCIe switch with several endpoints */
    char *nic_netdev;       /* dock NIC backend, -netdev id */
    char *nic_mac;
    bool nic_link_down;
    char *usb_drive;        /* dock USB storage, -blockdev node name */
    char *usb3_devs;        /* USB devices behind the USB3 Up adapter */
    char *model_str;        /* "default" or "asm2464" */
    uint64_t uid;           /* router UID, 0: the preset's default */
    char *lc_uuid_str;      /* tb3: "derived" (default) or "captured" */
    bool lc_uuid_captured;
    USB4DeviceModel model;

    USB4Dialect dialect;
    USB4Host *host;
    uint32_t downstream_ports;  /* daisy chain: downstream USB4 ports */
    char *parent;               /* daisy chain: id of the parent device */

    USB4Device *parent_dev;     /* resolved parent, NULL if orphaned */
    USB4Device *child[USB4_DEV_MAX_DFP + 1];  /* by downstream port */
    /* PCI side of each downstream port's PCIe Down adapter */
    USB4TunnelPort *dfp_target[USB4_DEV_MAX_DFP + 1];
    void *router;           /* fabric-owned router state, NULL = detached */
    bool cable_out;         /* x-cable off: pulled, stays unplugged */
    /* USB3 tunnel as last reported by the fabric (x-usb3-tunnel) */
    bool usb3_up;
    USB4TunnelReason usb3_reason;
    uint32_t usb3_ups, usb3_downs;
};

USB4DeviceModel usb4_device_model(USB4Device *d)
{
    return d->model;
}

uint64_t usb4_device_uid(USB4Device *d)
{
    return d->uid;
}

bool usb4_device_lc_uuid_captured(USB4Device *d)
{
    return d->lc_uuid_captured;
}

const char *usb4_device_usb3_devs(USB4Device *d)
{
    return d->usb3_devs;
}

void usb4_device_note_usb3(USB4Device *d, bool up, USB4TunnelReason why)
{
    if (up != d->usb3_up) {
        if (up) {
            d->usb3_ups++;
        } else {
            d->usb3_downs++;
        }
    }
    d->usb3_up = up;
    d->usb3_reason = why;
}

USB4Dialect usb4_device_dialect(USB4Device *d)
{
    return d->dialect;
}

const char *usb4_device_nvme_drive(USB4Device *d)
{
    return d->drive;
}

bool usb4_device_dock_nvme_hotplug(USB4Device *d)
{
    return d->dock_nvme_hotplug;
}

bool usb4_device_nvme_disconnected(USB4Device *d)
{
    return d->nvme_disconnected;
}

const char *usb4_device_nvme_serial(USB4Device *d)
{
    return d->serial;
}

const char *usb4_device_nvme_model(USB4Device *d)
{
    return d->nvme_model;
}

const char *usb4_device_nvme_firmware(USB4Device *d)
{
    return d->nvme_firmware;
}

OnOffAuto usb4_device_nvme_use_intel_id(USB4Device *d)
{
    return d->nvme_use_intel_id;
}

const char *usb4_device_nvme_namespaces(USB4Device *d)
{
    return d->nvme_namespaces;
}

uint32_t usb4_device_nvme_nn(USB4Device *d)
{
    return d->nvme_nn;
}

void *usb4_device_get_router(USB4Device *d)
{
    return d->router;
}

void usb4_device_set_router(USB4Device *d, void *router)
{
    d->router = router;
}

unsigned usb4_device_port(USB4Device *d)
{
    return d->port;
}

USB4Host *usb4_device_host(USB4Device *d)
{
    return d->host;
}

unsigned usb4_device_root_port(USB4Device *d)
{
    while (d->parent_dev) {
        d = d->parent_dev;
    }
    return d->port;
}

const char *usb4_device_vendor_name(USB4Device *d)
{
    return d->vendor_name ? d->vendor_name : "QEMU";
}

const char *usb4_device_model_name(USB4Device *d)
{
    if (d->model_name) {
        return d->model_name;
    }
    return d->dock ? "USB4 Dock" : "USB4 NVMe Enclosure";
}

/* Only one child dock can own this switch depth on a tunnel. */
unsigned usb4_device_card_branch(USB4Device *d, bool *connected)
{
    for (unsigned k = 1; k <= d->downstream_ports; k++) {
        USB4Device *child = d->child[k];

        if (child && (child->pcie_slot[0] || child->pcie_slot[1])) {
            *connected = !child->cable_out;
            return k;
        }
    }
    return 0;
}

const char *usb4_device_pcie_slot(USB4Device *d, unsigned index)
{
    return d->pcie_slot[index];
}

bool usb4_device_dock(USB4Device *d)
{
    return d->dock;
}

const char *usb4_device_nic_netdev(USB4Device *d)
{
    return d->nic_netdev;
}

const char *usb4_device_usb_drive(USB4Device *d)
{
    return d->usb_drive;
}

unsigned usb4_device_downstream_ports(USB4Device *d)
{
    return d->downstream_ports;
}

/*
 * Tunnel target behind the PCIe Downstream adapter of downstream port
 * @dport: a hot-plug downstream port (usb4-tunnel-dsp) of the PCIe switch
 * that exists while this device's own PCIe tunnel is up, else NULL.
 */
USB4TunnelPort *usb4_device_get_pcie_down_target(USB4Device *d,
                                                 unsigned dport)
{
    return dport >= 1 && dport <= USB4_DEV_MAX_DFP ? d->dfp_target[dport]
                                                   : NULL;
}

void usb4_device_set_pcie_down_target(USB4Device *d, unsigned dport,
                                      USB4TunnelPort *tp)
{
    USB4Fabric *f = d->host ? usb4_host_get_fabric(d->host) : NULL;
    USB4Device *child = NULL;

    if (dport < 1 || dport > USB4_DEV_MAX_DFP) {
        return;
    }
    if (!tp) {
        d->dfp_target[dport] = NULL;
        return;
    }
    d->dfp_target[dport] = tp;
    /* The chained tunnel may be up already: replay it. */
    if (f && usb4_fabric_chained_tunnel(f, d, dport, &child) ==
             USB4_TUNNEL_UP && child) {
        usb4_tunnel_port_set_state(tp, child, USB4_TUNNEL_UP,
                                   USB4_TUNNEL_REASON_UP);
    }
}

uint16_t usb4_device_pcie_down_rid(USB4Device *d, unsigned dport)
{
    return usb4_tunnel_port_rid(usb4_device_get_pcie_down_target(d, dport));
}

static const char *dev_id(USB4Device *d)
{
    return DEVICE(d)->id ? DEVICE(d)->id : "(anon)";
}

/* Plug @c into its parent's downstream port, if the parent is plugged. */
static void attach_child(USB4Device *c)
{
    USB4Fabric *f = usb4_host_get_fabric(c->host);
    Error *err = NULL;

    if (!f || c->router || c->cable_out || !c->parent_dev ||
        !c->parent_dev->router) {
        return;
    }
    if (!usb4_fabric_attach_chained(f, c->parent_dev, c->port, c, &err)) {
        warn_reportf_err(err, "usb4-device %s: ", dev_id(c));
        return;
    }
    trace_usb4_device_chain(dev_id(c), c->parent, c->port, "plugged");
}

/*
 * Bound on the depth of the device tree below one router. The fabric
 * refuses chains deeper than its route string allows (Spec 6.4.2.2), and
 * claim_child() refuses cycles; the bound keeps the recursion finite
 * even if an unattached orphan subtree were malformed.
 */
#define USB4_DEV_MAX_TREE_DEPTH 8

/* After @d was plugged in: plug in the routers below it, depth first. */
static void attach_children(USB4Device *d, unsigned depth)
{
    if (depth >= USB4_DEV_MAX_TREE_DEPTH) {
        return;
    }
    for (unsigned p = 1; p <= USB4_DEV_MAX_DFP; p++) {
        USB4Device *c = d->child[p];

        if (c) {
            attach_child(c);
            attach_children(c, depth + 1);
        }
    }
}

/* True if @a is @d or one of @d's (resolved) ancestors. */
static bool is_ancestor_or_self(USB4Device *a, USB4Device *d)
{
    for (unsigned i = 0; d && i <= USB4_DEV_MAX_TREE_DEPTH; i++) {
        if (d == a) {
            return true;
        }
        d = d->parent_dev;
    }
    return d != NULL;   /* too deep to be a tree: treat as a cycle */
}

/* Claim downstream port @c->port of @parent for @c. */
static bool claim_child(USB4Device *parent, USB4Device *c, Error **errp)
{
    if (c->port < 1 || c->port > parent->downstream_ports) {
        error_setg(errp, "usb4-device %s: port %u out of range, %s has %u "
                   "downstream ports", dev_id(c), c->port, dev_id(parent),
                   parent->downstream_ports);
        return false;
    }
    if (parent->child[c->port]) {
        error_setg(errp, "usb4-device %s: port %u of %s is already in use",
                   dev_id(c), c->port, dev_id(parent));
        return false;
    }
    /*
     * A device cannot sit below itself. Re-adding a deleted router with
     * parent= naming one of its own orphaned descendants would otherwise
     * make each the other's parent once the orphans are adopted.
     */
    if (is_ancestor_or_self(c, parent)) {
        error_setg(errp, "usb4-device %s: parent %s is below it: the daisy "
                   "chain would form a cycle", dev_id(c), dev_id(parent));
        return false;
    }
    parent->child[c->port] = c;
    c->parent_dev = parent;
    return true;
}

/*
 * A device was (re)added: adopt orphaned devices on the same bus that
 * name it as their parent.
 */
static void adopt_orphans(USB4Device *d, BusState *bus)
{
    BusChild *kid;

    if (!DEVICE(d)->id) {
        return;
    }
    QTAILQ_FOREACH(kid, &bus->children, sibling) {
        USB4Device *c = (USB4Device *)object_dynamic_cast(OBJECT(kid->child),
                                                          TYPE_USB4_DEVICE);

        if (c && c != d && c->host && !c->parent_dev && c->parent &&
            !strcmp(c->parent, DEVICE(d)->id)) {
            Error *err = NULL;

            if (!claim_child(d, c, &err)) {
                warn_report_err(err);
            }
        }
    }
}

/*
 * True if adopt_orphans(@d) would adopt an ancestor of @parent, i.e. the
 * root of @parent's (detached) subtree is an orphan waiting for @d's id.
 */
static bool would_adopt_ancestor(USB4Device *d, USB4Device *parent)
{
    USB4Device *root = parent;

    for (unsigned i = 0; root->parent_dev; i++) {
        if (i > USB4_DEV_MAX_TREE_DEPTH) {
            return true;
        }
        root = root->parent_dev;
    }
    return DEVICE(d)->id && root->parent &&
           !strcmp(root->parent, DEVICE(d)->id);
}

static void usb4_device_realize(DeviceState *dev, Error **errp)
{
    USB4Device *d = USB4_DEVICE(dev);
    BusState *bus = qdev_get_parent_bus(dev);
    USB4Host *h = usb4_host_from_bus(bus);
    USB4Device *parent = NULL;
    USB4Fabric *f;

    if (!h) {
        error_setg(errp, "usb4-device must sit on a usb4-host bus");
        return;
    }
    if (!d->dialect_str || !strcmp(d->dialect_str, "usb4")) {
        d->dialect = USB4_DIALECT_USB4;
    } else if (!strcmp(d->dialect_str, "tb3")) {
        d->dialect = USB4_DIALECT_TB3;
    } else {
        error_setg(errp, "usb4-device: dialect must be usb4 or tb3");
        return;
    }
    if (!d->lc_uuid_str || !strcmp(d->lc_uuid_str, "derived")) {
        d->lc_uuid_captured = false;
    } else if (!strcmp(d->lc_uuid_str, "captured") &&
               d->dialect == USB4_DIALECT_TB3) {
        d->lc_uuid_captured = true;
    } else {
        error_setg(errp, "usb4-device: lc-uuid must be derived or captured "
                   "(dialect=tb3 only)");
        return;
    }
    if (d->lc_uuid_captured &&
        usb4_host_profile(h) != USB4_PROFILE_USB4_GENERIC) {
        /* Under a firmware CM no CM reads it (ICM-PROTOCOL.md 5.1) */
        error_setg(errp, "usb4-device: lc-uuid=captured needs a "
                   "profile=usb4-generic host");
        return;
    }
    if (d->downstream_ports > USB4_DEV_MAX_DFP) {
        error_setg(errp, "usb4-device: downstream-ports must be 0..%u",
                   USB4_DEV_MAX_DFP);
        return;
    }
    if (!d->model_str || !strcmp(d->model_str, "default")) {
        d->model = USB4_DEVICE_MODEL_DEFAULT;
    } else if (!strcmp(d->model_str, "asm2464")) {
        d->model = USB4_DEVICE_MODEL_ASM2464;
    } else {
        error_setg(errp, "usb4-device: device-model must be default or "
                   "asm2464");
        return;
    }
    if (d->model == USB4_DEVICE_MODEL_ASM2464 &&
        (d->dialect != USB4_DIALECT_USB4 || d->downstream_ports || d->dock)) {
        /*
         * The ASM2464 is a USB4 device router with no downstream USB4
         * port and one NVMe behind its PCIe switch, as captured on a
         * USB4 host (software CM, docs/captures/ORICO-ASM2464.md) and
         * behind the Alpine Ridge firmware CM
         * (docs/captures/P14S-ORICO-2026-10-15.md).
         */
        error_setg(errp, "usb4-device: device-model=asm2464 needs "
                   "dialect=usb4, downstream-ports=0 and dock=off");
        return;
    }
    if (!d->dock && (d->pcie_slot[0] || d->pcie_slot[1])) {
        error_setg(errp, "PCIe slots require dock=on");
        return;
    }
    if (d->dock_nvme_hotplug &&
        (!d->dock || !d->drive || !*d->drive || d->nvme_namespaces)) {
        error_setg(errp, "usb4-device: x-dock-nvme-hotplug needs a dock with "
                   "drive= and no explicit namespace layout");
        return;
    }
    if (d->nvme_disconnected && !d->dock_nvme_hotplug) {
        error_setg(errp, "usb4-device: x-nvme-disconnected needs "
                   "x-dock-nvme-hotplug");
        return;
    }
    if (d->usb3_devs && *d->usb3_devs) {
        /*
         * A USB3 tunnel needs a USB3 Gen X Upstream adapter here and a
         * USB3 Gen X Downstream adapter on the host router (Guide 5.5).
         * A Thunderbolt 3 router has neither: USB reaches a TB3 dock
         * through the PCIe tunnel to the dock's own xHCI (dock=on,
         * usb-drive=). The ASM2464's DROM marks its adapter 4 unused
         * (docs/captures/ORICO-ASM2464.md), and the firmware-CM hosts
         * modelled here are Thunderbolt 3 host routers.
         */
        if (d->dialect != USB4_DIALECT_USB4 ||
            d->model == USB4_DEVICE_MODEL_ASM2464) {
            error_setg(errp, "usb4-device: usb3-dev needs a dialect=usb4 "
                       "device router other than device-model=asm2464 "
                       "(a TB3 dock carries USB in its PCIe tunnel: dock=on, "
                       "usb-drive=)");
            return;
        }
        if (usb4_host_profile(h) != USB4_PROFILE_USB4_GENERIC) {
            error_setg(errp, "usb4-device: usb3-dev needs a "
                       "profile=usb4-generic host (a Thunderbolt 3 host "
                       "router has no USB3 adapters)");
            return;
        }
    }
    if (d->parent) {
        Object *o = object_resolve_path_component(
            object_resolve_path("/machine/peripheral", NULL), d->parent);

        parent = o ? (USB4Device *)object_dynamic_cast(o, TYPE_USB4_DEVICE)
                   : NULL;
        if (!parent || parent->host != h) {
            error_setg(errp, "usb4-device: parent '%s' is not a usb4-device "
                       "on the same usb4-host", d->parent);
            return;
        }
        if (d->usb3_devs && *d->usb3_devs &&
            parent->dialect != USB4_DIALECT_USB4) {
            error_setg(errp, "usb4-device %s: usb3-dev behind parent '%s', "
                       "a dialect=tb3 router with no USB3 Downstream "
                       "adapter", dev_id(d), d->parent);
            return;
        }
        if (would_adopt_ancestor(d, parent)) {
            error_setg(errp, "usb4-device %s: parent '%s' is one of its "
                       "orphaned descendants: the daisy chain would form a "
                       "cycle", dev_id(d), d->parent);
            return;
        }
        if (!claim_child(parent, d, errp)) {
            return;
        }
    } else if (!usb4_host_claim_port(h, d->port, d, errp)) {
        return;
    }
    d->host = h;
    trace_usb4_device_realize(dev->id ? dev->id : "(anon)", d->port,
                              d->dialect == USB4_DIALECT_TB3 ? "tb3" : "usb4",
                              d->drive ? d->drive : "(none)");

    /*
     * Its USB devices start detached, before the router is plugged in:
     * a firmware CM (preos-cm) may bring the USB3 tunnel up inside the
     * attach below.
     */
    usb4_usb3_device_realized(d);
    f = usb4_host_get_fabric(h);
    if (!f) {
        /* Stub build without a fabric: keep the object, no link. */
        trace_usb4_host_no_fabric("usb4-device not attached to a fabric");
        adopt_orphans(d, bus);
        return;
    }
    if (parent) {
        /* Plugged now if the parent is; else when the parent is. */
        attach_child(d);
    } else if (!d->cable_out && !usb4_fabric_attach(f, d->port, d, errp)) {
        usb4_host_release_port(h, d->port, d);
        d->host = NULL;
        return;
    }
    /*
     * Adopt orphans only once realize can no longer fail: a failed
     * realize frees @d, and an orphan adopted before would keep a
     * dangling parent pointer.
     */
    adopt_orphans(d, bus);
    attach_children(d, 0);
}

static void usb4_device_unrealize(DeviceState *dev)
{
    USB4Device *d = USB4_DEVICE(dev);
    USB4Fabric *f;

    if (!d->host) {
        return;
    }
    trace_usb4_device_unrealize(dev->id ? dev->id : "(anon)", d->port);
    /* Unplugs this router and every router below it (surprise). */
    f = usb4_host_get_fabric(d->host);
    if (f && d->router) {
        usb4_fabric_detach_device(f, d);
    }
    for (unsigned p = 1; p <= USB4_DEV_MAX_DFP; p++) {
        if (d->child[p]) {
            trace_usb4_device_chain(dev_id(d->child[p]), d->child[p]->parent,
                                    p, "orphaned");
            d->child[p]->parent_dev = NULL;
            d->child[p] = NULL;
        }
    }
    if (d->parent_dev) {
        d->parent_dev->child[d->port] = NULL;
        d->parent_dev = NULL;
    } else if (!d->parent) {
        usb4_host_release_port(d->host, d->port, d);
    }
    usb4_usb3_device_unrealized(d);
    d->host = NULL;
}

static const Property usb4_device_properties[] = {
    /* Host USB4 port, or with "parent" the parent's downstream port */
    DEFINE_PROP_UINT32("port", USB4Device, port, 1),
    DEFINE_PROP_UINT32("downstream-ports", USB4Device, downstream_ports, 0),
    DEFINE_PROP_STRING("parent", USB4Device, parent),
    DEFINE_PROP_STRING("dialect", USB4Device, dialect_str),
    /* A string on purpose: DEFINE_PROP_DRIVE would attach the backend. */
    DEFINE_PROP_STRING("drive", USB4Device, drive),
    DEFINE_PROP_STRING("serial", USB4Device, serial),
    DEFINE_PROP_STRING("nvme-model", USB4Device, nvme_model),
    DEFINE_PROP_STRING("nvme-firmware-version", USB4Device, nvme_firmware),
    DEFINE_PROP_ON_OFF_AUTO("nvme-use-intel-id", USB4Device, nvme_use_intel_id,
                           ON_OFF_AUTO_AUTO),
    DEFINE_PROP_BOOL("x-dock-nvme-hotplug", USB4Device, dock_nvme_hotplug,
                     false),
    DEFINE_PROP_STRING("nvme-namespaces", USB4Device, nvme_namespaces),
    DEFINE_PROP_UINT32("nvme-nn", USB4Device, nvme_nn, 0),
    DEFINE_PROP_STRING("vendor-name", USB4Device, vendor_name),
    DEFINE_PROP_STRING("model-name", USB4Device, model_name),
    /*
     * Dock mode (q35 usb4-tunnel-port only): the tunnel exposes a PCIe
     * switch with the NVMe, an e1000e NIC and a qemu-xhci with one USB
     * device. Ids only; the backends are attached by the endpoints the
     * tunnel port creates on every tunnel up.
     */
    DEFINE_PROP_STRING("x-pcie-slot1", USB4Device, pcie_slot[0]),
    DEFINE_PROP_STRING("x-pcie-slot2", USB4Device, pcie_slot[1]),
    DEFINE_PROP_BOOL("dock", USB4Device, dock, false),
    DEFINE_PROP_STRING("nic-netdev", USB4Device, nic_netdev),
    DEFINE_PROP_STRING("nic-mac", USB4Device, nic_mac),
    DEFINE_PROP_STRING("usb-drive", USB4Device, usb_drive),
    /* ':'-separated ids of USB devices behind the USB3 tunnel */
    DEFINE_PROP_STRING("usb3-dev", USB4Device, usb3_devs),
    /* Router preset: default (spec-derived) or asm2464 (captured) */
    DEFINE_PROP_STRING("device-model", USB4Device, model_str),
    DEFINE_PROP_UINT64("uid", USB4Device, uid, 0),
    /* tb3 link controller UUID on a USB4 host: derived or captured */
    DEFINE_PROP_STRING("lc-uuid", USB4Device, lc_uuid_str),
};

/* Debug/test: the router is plugged into the fabric. */
static bool usb4_device_get_attached(Object *obj, Error **errp)
{
    return USB4_DEVICE(obj)->router != NULL;
}

/*
 * Test-only (docs/FAULTS.md): the cable. Pulling it unplugs this router
 * and every router below it exactly as device_del does (surprise: the
 * parent reports the hot unplug, or the firmware CM device
 * disconnected, and every tunnel in the subtree goes down with its gate
 * closed in this call), but the object stays, with its configuration.
 * Putting it back plugs the same router in again, with the routers
 * below it whose own cable is in. Before realize it only records the
 * state, so x-cable=off on -device starts unplugged.
 */
bool usb4_device_set_cable(USB4Device *d, bool in, Error **errp)
{
    USB4Fabric *f;

    if (in == !d->cable_out) {
        return true;
    }
    d->cable_out = !in;
    trace_usb4_device_cable(dev_id(d), in);
    f = d->host ? usb4_host_get_fabric(d->host) : NULL;
    if (!f) {
        return true;
    }
    if (!in) {
        if (d->router) {
            usb4_fabric_detach_device(f, d);
        }
        usb4_usb3_device_unrealized(d);
        return true;
    }
    usb4_usb3_device_realized(d);   /* before a firmware CM can act */
    if (d->parent_dev) {
        attach_child(d);
    } else if (!d->parent) {
        if (!usb4_fabric_attach(f, d->port, d, errp)) {
            d->cable_out = true;
            return false;
        }
    }
    if (d->router) {
        attach_children(d, 0);
    }
    return true;
}

static bool usb4_device_get_cable(Object *obj, Error **errp)
{
    return !USB4_DEVICE(obj)->cable_out;
}

static void usb4_device_set_cable_prop(Object *obj, bool in, Error **errp)
{
    usb4_device_set_cable(USB4_DEVICE(obj), in, errp);
}

/*
 * Debug/test: the registered tunnel target of each downstream port, as
 * canonical QOM paths separated by commas ("-" for none).
 */
static char *usb4_device_get_pcie_down(Object *obj, Error **errp)
{
    USB4Device *d = USB4_DEVICE(obj);
    GString *s = g_string_new("");

    for (unsigned p = 1; p <= d->downstream_ports; p++) {
        g_autofree char *path = d->dfp_target[p] ?
            object_get_canonical_path(OBJECT(d->dfp_target[p])) : NULL;

        g_string_append_printf(s, "%s%s", p > 1 ? "," : "",
                               path ? path : "-");
    }
    return g_string_free(s, false);
}

/*
 * Debug/test: the USB3 tunnel to this router as the fabric last reported
 * it, the transitions seen, and whether the usb3-dev devices are on
 * their xHCI ports now: "up reason=up ups=1 downs=0 attached=stor0:1".
 */
static char *usb4_device_get_usb3(Object *obj, Error **errp)
{
    static const char *const why[] = {
        "up", "admin-down", "eject", "surprise",
    };
    USB4Device *d = USB4_DEVICE(obj);
    g_autofree char *att = usb4_usb3_attached_str(d);

    return g_strdup_printf("%s reason=%s ups=%u downs=%u attached=%s",
                           d->usb3_up ? "up" : "down",
                           d->usb3_reason < ARRAY_SIZE(why) ?
                           why[d->usb3_reason] : "?",
                           d->usb3_ups, d->usb3_downs, att);
}

static bool usb4_device_get_nvme_disconnected(Object *obj, Error **errp)
{
    return USB4_DEVICE(obj)->nvme_disconnected;
}

static void usb4_device_set_nvme_disconnected(Object *obj, bool disconnected,
                                             Error **errp)
{
    USB4Device *d = USB4_DEVICE(obj);
    USB4TunnelPort *port;

    if (!DEVICE(d)->realized) {
        d->nvme_disconnected = disconnected;
        return;
    }
    if (!d->dock_nvme_hotplug) {
        error_setg(errp, "The dock was started without x-dock-nvme-hotplug");
        return;
    }
    if (d->nvme_disconnected == disconnected) {
        return;
    }
    if (d->parent_dev) {
        port = d->parent_dev->dfp_target[d->port];
    } else {
        port = d->parent ? NULL :
               usb4_host_get_port_tunnel(d->host, d->port);
    }
    if (!usb4_tunnel_port_set_dock_nvme(port, d, disconnected, errp)) {
        return;
    }
    d->nvme_disconnected = disconnected;
}

static bool dock_get_link_down(Object *obj, Error **errp)
{
    return USB4_DEVICE(obj)->nic_link_down;
}

static void dock_set_link_down(Object *obj, bool down, Error **errp)
{
    USB4Device *d = USB4_DEVICE(obj);

    d->nic_link_down = down;
    if (DEVICE(obj)->realized && d->nic_netdev) {
        NetClientState *nc = qemu_find_netdev(d->nic_netdev);

        if (nc && nc->peer) {
            net_client_set_link(&nc, 1, !down);
        }
    }
}

static void usb4_device_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    object_class_property_add_bool(klass, "nic-link-down", dock_get_link_down,
                                   dock_set_link_down);

    object_class_property_add_bool(klass, "x-nvme-disconnected",
                                   usb4_device_get_nvme_disconnected,
                                   usb4_device_set_nvme_disconnected);
    object_class_property_set_description(klass, "x-nvme-disconnected",
        "Disconnect only the dock's NVMe namespace, retaining the backend "
        "and the other dock devices");
    object_class_property_add_bool(klass, "x-attached",
                                   usb4_device_get_attached, NULL);
    object_class_property_add_str(klass, "x-pcie-down",
                                  usb4_device_get_pcie_down, NULL);
    object_class_property_add_str(klass, "x-usb3-tunnel",
                                  usb4_device_get_usb3, NULL);
    object_class_property_set_description(klass, "x-usb3-tunnel",
        "Debug/test: USB3 tunnel state, transitions and usb3-dev attach "
        "state (docs/USB3-TUNNEL.md)");
    object_class_property_add_bool(klass, "x-cable", usb4_device_get_cable,
                                   usb4_device_set_cable_prop);
    object_class_property_set_description(klass, "x-cable",
        "Test-only: off pulls the cable (surprise removal, the object "
        "stays), on puts it back (docs/FAULTS.md)");

    dc->realize = usb4_device_realize;
    dc->unrealize = usb4_device_unrealize;
    dc->bus_type = TYPE_USB4_BUS;
    dc->hotpluggable = true;
    dc->desc = "USB4 / Thunderbolt 3 device router";
    device_class_set_props(dc, usb4_device_properties);
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
}

static const TypeInfo usb4_device_types[] = {
    {
        .name = TYPE_USB4_BUS,
        .parent = TYPE_BUS,
        .instance_size = sizeof(BusState),
    },
    {
        .name = TYPE_USB4_DEVICE,
        .parent = TYPE_DEVICE,
        .instance_size = sizeof(USB4Device),
        .instance_init = storage_health_init,
        .class_init = usb4_device_class_init,
    },
};

DEFINE_TYPES(usb4_device_types)
