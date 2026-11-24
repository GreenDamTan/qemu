/*
 * USB4 USB3 tunneling: QEMU USB devices behind a device router
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project.
 *
 * Model. On real hardware the host router's USB3 Gen X Down adapter for
 * USB4 port p is wired to a SuperSpeed root port of the platform xHCI,
 * and the device router's USB3 Gen X Upstream adapter feeds a USB hub in
 * the enclosure. The USB3 link between the two only exists while the CM
 * has a USB3 tunnel up (Guide 5.5). Here:
 *
 *  - the user creates the USB devices on a qemu-xhci port as usual
 *    (-device usb-storage,bus=xhci.0,port=4,drive=...,id=stor0) and names
 *    them on the device router (usb4-device,...,usb3-dev=stor0[:id2...]);
 *  - those devices are kept detached from their port (usb_device_detach,
 *    port stays claimed) except while the fabric reports the USB3 tunnel
 *    to that device router up (usb4-fabric-usb3.c); a named usb-hub
 *    takes every device behind it along (the enclosure's hub and what
 *    is plugged into it), children detached first and attached last;
 *  - the gate closes at once (AGENTS.md "Gate before you unplug"): a
 *    tunnel going down detaches the devices inside the call that changed
 *    the fabric state, so the xHCI reports the disconnect and no further
 *    transfer reaches them. That is a port-level detach (the xHCI
 *    cancels the device's transfers as for a guest port disable); no
 *    device is realized or removed. Attach, the "insert", runs from a
 *    bottom half, never from the MMIO context that changed the fabric
 *    state, and the state is applied again at system reset (the fabric
 *    is reset at the same time, so every tunnel is down).
 *
 * The desired state is kept per USB device id, not per device router, so
 * a pending bottom half after device_del of the router still converges
 * on the latest state (a re-added router starts with its tunnel down).
 *
 * ACPI. Microsoft "USB4 ACPI requirements" asks for a _DSD on the
 * tunnel-capable SuperSpeed root hub port of the xHCI with the
 * device-properties UUID, "usb4-host-interface" (reference to the host
 * interface ACPI node) and "usb4-port-number". usb4-host properties
 * usb3-xhci=<qemu-xhci id> and usb3-port1/usb3-port2=<QEMU USB port n>
 * select the port; qemu-xhci exposes QEMU USB port n as xHCI USB2 port n
 * and SuperSpeed port p2 + n, so the SS port node gets _ADR p2 + n.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "hw/core/qdev.h"
#include "hw/core/sysbus.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bus.h"
#include "hw/usb/usb.h"
#include "hw/usb/xhci.h"
#include "hw/usb4/usb4-acpi.h"
#include "system/reset.h"
#include "usb4-internal.h"
#include "trace.h"

/* USB device id -> GINT_TO_POINTER(1 + want_attached) */
static GHashTable *usb3_want;
static QEMUBH *usb3_bh;

static void usb3_apply(void);

static void usb3_reset(void *opaque)
{
    usb3_apply();
}

static void usb3_bh_cb(void *opaque)
{
    usb3_apply();
}

static void usb3_init(void)
{
    if (usb3_want) {
        return;
    }
    usb3_want = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    usb3_bh = qemu_bh_new(usb3_bh_cb, NULL);
    qemu_register_reset(usb3_reset, NULL);
}

static USBDevice *usb3_find(const char *id)
{
    DeviceState *ds = qdev_find_recursive(sysbus_get_default(), id);

    if (!ds || !object_dynamic_cast(OBJECT(ds), TYPE_USB_DEVICE)) {
        return NULL;
    }
    return USB_DEVICE(ds);
}

static gint usb3_depth_cmp(gconstpointer a, gconstpointer b)
{
    const USBDevice *x = *(USBDevice *const *)a;
    const USBDevice *y = *(USBDevice *const *)b;

    return (int)strlen(x->port->path) - (int)strlen(y->port->path);
}

/*
 * @dev and every USB device behind it on the same bus (a hub's
 * downstream devices have port paths "<hub path>.<n>"), shallowest
 * first.
 */
static GPtrArray *usb3_subtree(USBDevice *dev)
{
    BusState *bus = qdev_get_parent_bus(DEVICE(dev));
    g_autofree char *pfx = g_strdup_printf("%s.", dev->port->path);
    GPtrArray *a = g_ptr_array_new();
    BusChild *kid;

    g_ptr_array_add(a, dev);
    QTAILQ_FOREACH(kid, &bus->children, sibling) {
        USBDevice *u = (USBDevice *)object_dynamic_cast(OBJECT(kid->child),
                                                        TYPE_USB_DEVICE);

        if (u && u != dev && u->port && DEVICE(u)->realized &&
            g_str_has_prefix(u->port->path, pfx)) {
            g_ptr_array_add(a, u);
        }
    }
    g_ptr_array_sort(a, usb3_depth_cmp);
    return a;
}

/* Bring the device @id and everything behind it to @want. */
static void usb3_apply_one(const char *id, bool want)
{
    USBDevice *dev = usb3_find(id);
    g_autoptr(GPtrArray) sub = NULL;

    if (!dev || !DEVICE(dev)->realized || !dev->port) {
        trace_usb4_usb3_apply(id, "not found (yet)");
        return;
    }
    sub = usb3_subtree(dev);
    if (want) {
        for (unsigned i = 0; i < sub->len; i++) {
            USBDevice *u = g_ptr_array_index(sub, i);
            Error *err = NULL;

            if (u->attached) {
                continue;
            }
            usb_device_attach(u, &err);
            if (err) {
                warn_report_err(err);
                trace_usb4_usb3_apply(DEVICE(u)->id ? DEVICE(u)->id : id,
                                      "attach failed");
                return;     /* nothing deeper without its parent */
            }
            trace_usb4_usb3_apply(DEVICE(u)->id ? DEVICE(u)->id : id,
                                  "attached");
        }
    } else {
        for (unsigned i = sub->len; i-- > 0;) {
            USBDevice *u = g_ptr_array_index(sub, i);

            if (u->attached) {
                usb_device_detach(u);
                trace_usb4_usb3_apply(DEVICE(u)->id ? DEVICE(u)->id : id,
                                      "detached");
            }
        }
    }
}

static void usb3_apply(void)
{
    GHashTableIter it;
    gpointer key, val;

    if (!usb3_want) {
        return;
    }
    g_hash_table_iter_init(&it, usb3_want);
    while (g_hash_table_iter_next(&it, &key, &val)) {
        usb3_apply_one(key, GPOINTER_TO_INT(val) - 1);
    }
}

static void usb3_set_want(USB4Device *d, bool attach)
{
    const char *list = usb4_device_usb3_devs(d);
    g_auto(GStrv) ids = NULL;

    if (!list || !*list) {
        return;
    }
    usb3_init();
    ids = g_strsplit(list, ":", -1);
    for (unsigned i = 0; ids[i]; i++) {
        if (!*ids[i]) {
            continue;
        }
        g_hash_table_insert(usb3_want, g_strdup(ids[i]),
                            GINT_TO_POINTER(1 + attach));
        trace_usb4_usb3_want(ids[i], attach);
        if (!attach) {
            /* The gate: gone from the xHCI before this call returns. */
            usb3_apply_one(ids[i], false);
        }
    }
    qemu_bh_schedule(usb3_bh);
}

void usb4_device_usb3_tunnel(USB4Device *d, USB4TunnelState st,
                             USB4TunnelReason why)
{
    usb4_device_note_usb3(d, st == USB4_TUNNEL_UP, why);
    usb3_set_want(d, st == USB4_TUNNEL_UP);
}

/*
 * Whether every USB device named in @d's usb3-dev (and what sits behind
 * a named hub) is attached, as "id:1" / "id:0" / "id:-" (not found)
 * items separated by spaces.
 */
char *usb4_usb3_attached_str(USB4Device *d)
{
    const char *list = usb4_device_usb3_devs(d);
    g_auto(GStrv) ids = NULL;
    GString *s = g_string_new("");

    if (!list || !*list) {
        return g_string_free(s, false);
    }
    ids = g_strsplit(list, ":", -1);
    for (unsigned i = 0; ids[i]; i++) {
        USBDevice *dev;

        if (!*ids[i]) {
            continue;
        }
        dev = usb3_find(ids[i]);
        g_string_append_printf(s, "%s%s:%s", s->len ? " " : "", ids[i],
                               !dev || !dev->port ? "-" :
                               dev->attached ? "1" : "0");
    }
    return g_string_free(s, false);
}

void usb4_usb3_device_realized(USB4Device *d)
{
    /* A new device router starts with its USB3 tunnel down. */
    usb3_set_want(d, false);
}

void usb4_usb3_device_unrealized(USB4Device *d)
{
    usb3_set_want(d, false);
}

/* ------------------------------------------------------------------ */
/* ACPI: _DSD port mapping on the xHCI root hub SuperSpeed ports       */
/* ------------------------------------------------------------------ */

#define UUID_DEVICE_PROPERTIES "DAFFD814-6EBA-4D8C-8A91-BC9BBF4AA301"

static int usb3_scan_host(Object *obj, void *opaque)
{
    GSList **l = opaque;

    if (object_dynamic_cast(obj, TYPE_USB4_HOST)) {
        *l = g_slist_append(*l, obj);
    }
    return 0;
}

static Aml *usb3_prop(const char *name, Aml *value)
{
    Aml *pkg = aml_package(2);

    aml_append(pkg, aml_string("%s", name));
    aml_append(pkg, value);
    return pkg;
}

static void usb3_build_host(Aml *sb_scope, PCIDevice *host)
{
    g_autofree char *xid = object_property_get_str(OBJECT(host),
                                                   "usb3-xhci", NULL);
    g_autofree char *host_path = NULL;
    g_autofree char *xhci_path = NULL;
    DeviceState *xds;
    PCIDevice *xhci;
    Aml *scope, *rhub;
    uint64_t p2;

    if (!xid || !*xid) {
        return;
    }
    xds = qdev_find_recursive(sysbus_get_default(), xid);
    if (!xds || !object_dynamic_cast(OBJECT(xds), "pci-xhci")) {
        warn_report("usb4-host: usb3-xhci=%s is not a PCI xHCI", xid);
        return;
    }
    xhci = PCI_DEVICE(xds);
    if (!pci_bus_is_root(pci_get_bus(xhci)) ||
        !pci_bus_is_root(pci_get_bus(host))) {
        warn_report("usb4-host: the host and usb3-xhci=%s must be on the "
                    "root PCI bus for the USB3 _DSD port mapping", xid);
        return;
    }
    p2 = object_property_get_uint(OBJECT(xhci), "p2", NULL);
    host_path = g_strdup_printf("\\_SB.PCI0.S%.02X", host->devfn);
    xhci_path = g_strdup_printf("\\_SB.PCI0.S%.02X", xhci->devfn);

    /* The Device(Sxx) of the xHCI is emitted earlier in the same DSDT. */
    scope = aml_scope("%s", xhci_path);
    rhub = aml_device("RHUB");
    aml_append(rhub, aml_name_decl("_ADR", aml_int(0)));
    for (unsigned p = 1; p <= 2; p++) {
        g_autofree char *prop = g_strdup_printf("usb3-port%u", p);
        uint64_t n = object_property_get_uint(OBJECT(host), prop, NULL);
        Aml *port, *upc, *dsd, *props;

        if (!n) {
            continue;
        }
        port = aml_device("SS%.02u", (unsigned)(p2 + n) % 100);
        aml_append(port, aml_name_decl("_ADR", aml_int(p2 + n)));
        /* ACPI 6.4 9.14 _UPC: connectable, USB Type-C USB2 + SS */
        upc = aml_package(4);
        aml_append(upc, aml_int(0xff));
        aml_append(upc, aml_int(0x09));
        aml_append(upc, aml_int(0));
        aml_append(upc, aml_int(0));
        aml_append(port, aml_name_decl("_UPC", upc));
        dsd = aml_package(2);
        aml_append(dsd, aml_touuid(UUID_DEVICE_PROPERTIES));
        props = aml_package(2);
        aml_append(props, usb3_prop("usb4-host-interface",
                                    aml_name("%s", host_path)));
        aml_append(props, usb3_prop("usb4-port-number", aml_int(p)));
        aml_append(dsd, props);
        aml_append(port, aml_name_decl("_DSD", dsd));
        aml_append(rhub, port);
        trace_usb4_usb3_acpi(xhci_path, (unsigned)(p2 + n), p, host_path);
    }
    aml_append(scope, rhub);
    aml_append(sb_scope, scope);
}

void usb4_acpi_build_usb3(Aml *sb_scope)
{
    GSList *hosts = NULL, *l;

    object_child_foreach_recursive(object_get_root(), usb3_scan_host,
                                   &hosts);
    for (l = hosts; l; l = l->next) {
        usb3_build_host(sb_scope, PCI_DEVICE(l->data));
    }
    g_slist_free(hosts);
}
