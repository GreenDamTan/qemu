/*
 * USB4 daisy chain: a gated hot-plug PCIe switch downstream port
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. A device router with
 * downstream USB4 ports contains a PCIe switch (Guide 5.3: a PCIe tunnel
 * runs from a PCIe Downstream adapter to the PCIe Upstream adapter of the
 * next router). When the device's own tunnel comes up, the tunnel slot
 * builds that switch (usb4-tunnel-slot.c) with one usb4-tunnel-dsp per
 * downstream USB4 port. It stands for the PCIe Downstream adapter of that
 * port: the fabric reports the PCIe tunnel of the router plugged into
 * that port to it (usb4_device_get_pcie_down_target()), and it gates and
 * hot-plugs that router's endpoint exactly like usb4-tunnel-port does
 * for a host port (docs/ARCHITECTURE.md 4.4: same gate-before-unplug
 * rules, generation-checked removal, settle before a replacement).
 *
 * It is an xio3130-downstream with native hot-plug, never created by the
 * user. On realize it registers with its usb4-device, which replays the
 * current state of the chained tunnel (it may have come up while the
 * switch was still being built).
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/hotplug.h"
#include "hw/pci/pci.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pcie_port.h"
#include "hw/pci-bridge/xio3130_downstream.h"
#include "hw/acpi/acpi_aml_interface.h"
#include "hw/acpi/pci.h"
#include "hw/usb4/usb4-acpi.h"
#include "usb4-tunnel-slot.h"
#include "trace.h"

OBJECT_DECLARE_TYPE(USB4TunnelDsp, USB4TunnelDspClass, USB4_TUNNEL_DSP)

struct USB4TunnelDspClass {
    PCIDeviceClass parent_class;

    void (*parent_realize)(PCIDevice *d, Error **errp);
    void (*parent_exit)(PCIDevice *d);
    void (*parent_config_write)(PCIDevice *d, uint32_t addr, uint32_t val,
                                int len);
    hotplug_fn parent_unplug;
};

struct USB4TunnelDsp {
    PCIESlot parent_obj;

    USB4TunnelSlot slot;
    char *dev_path;         /* usb4-device whose PCIe Down adapter this is */
    uint32_t dport;         /* its downstream USB4 port, 1-based */
    uint32_t depth;
    bool registered;
    bool reserve_for_dock;
    bool reserve_for_card;
    /* host tunnel target (no usb4-device): ACPI _DSD, as usb4-tunnel-port */
    uint32_t usb4_port_number;
    bool acpi_hotplug_d3;
    bool acpi_external_facing;
};

static const USB4TunnelSlotOps dsp_slot_ops = {
    .ep_devfn = PCI_DEVFN(0, 0),
    .dock_capable = true,
    .surprise_remove = usb4_pcie_slot_surprise_remove,
    .request_eject = usb4_pcie_slot_request_eject,
    .after_insert = usb4_pcie_slot_after_insert,
    .apply_power = usb4_pcie_slot_apply_power,
    .power_done = usb4_pcie_slot_power_done,
    .link_change = usb4_pcie_slot_link_change,
};

static USB4Device *dsp_device(USB4TunnelDsp *s)
{
    Object *o = s->dev_path ? object_resolve_path(s->dev_path, NULL) : NULL;

    return o ? (USB4Device *)object_dynamic_cast(o, "usb4-device") : NULL;
}

static void dsp_register(USB4TunnelDsp *s, bool on)
{
    USB4Device *d = dsp_device(s);

    trace_usb4_dsp_register(usb4_tunnel_slot_name(&s->slot),
                            s->dev_path ? s->dev_path : "(none)", s->dport,
                            on && d);
    if (on && d) {
        usb4_device_set_pcie_down_target(d, s->dport, (USB4TunnelPort *)s);
    } else if (d && usb4_device_get_pcie_down_target(d, s->dport) ==
                    (USB4TunnelPort *)s) {
        /*
         * Clear only our own registration. The QOM path may now name a
         * replacement device (same id, re-added while this port's removal
         * was pending) whose target is another port: leave that alone, or
         * its chained tunnel would lose its gate (ARCHITECTURE.md 4.4,
         * late emulator work must not hit the replacement).
         */
        usb4_device_set_pcie_down_target(d, s->dport, NULL);
    }
    s->registered = on && d;
}

static void dsp_realize(PCIDevice *d, Error **errp)
{
    USB4TunnelDsp *s = USB4_TUNNEL_DSP(d);
    Error *local_err = NULL;
    USB4Device *router = dsp_device(s);
    bool connected = false;
    unsigned branch = router ? usb4_device_card_branch(router, &connected) : 0;
    bool card = s->reserve_for_card ||
                (branch && branch == s->dport && !connected);

    USB4_TUNNEL_DSP_GET_CLASS(s)->parent_realize(d, &local_err);
    if (local_err) {
        error_propagate(errp, local_err);
        return;
    }
    /*
     * Each first-level DFP reserves space for a complete dock. Repeating
     * the reservation on its children can exceed the parent's bus range
     * and leave SeaBIOS with a subordinate bus below the secondary bus.
     */
    /*
     * SeaBIOS counts the populated child switch itself. Reserving bus
     * ranges on all three siblings as well can overlap the child's
     * subordinate bus. Only reserve the empty, cabled-out card branch.
     */
    if (card || (!branch && s->reserve_for_dock && s->depth <= 1)) {
        PCIResReserve reserve = {
            .bus = card ? 12 : 8,
            .io = card ? 4 * KiB : -1,
            /* Linux shares this window across the dock's sibling bridges
             * on reconnect. Leave room for a 16 MiB aligned GPU BAR. */
            .mem_non_pref = card ? 256 * MiB : 16 * MiB,
            .mem_pref_32 = -1,
            .mem_pref_64 = card ? 2 * GiB : -1,
        };

        /*
         * Firmware looks for the QEMU resource reservation capability on
         * the generic Red Hat port. Reserve space for a dock and its
         * downstream bridges even if the USB4 port is empty at boot.
         */
        pci_config_set_vendor_id(d->config, PCI_VENDOR_ID_REDHAT);
        pci_config_set_device_id(d->config, PCI_DEVICE_ID_REDHAT_PCIE_RP);
        if (pci_bridge_qemu_reserve_cap_init(d, 0, reserve, errp) < 0) {
            USB4_TUNNEL_DSP_GET_CLASS(s)->parent_exit(d);
            return;
        }
    }
    s->slot.depth = s->depth;
    /*
     * Data Link Layer Link Active Reporting, which a hot-plug capable
     * downstream port must implement (PCIe Base 4.0 7.5.3.6) and the
     * tunnel root port already has. With an attention button, Linux
     * pciehp enables Data Link Layer State Changed but not Presence
     * Detect Changed, so without it a tunnel going down (surprise
     * removal) is never seen and the gated endpoint stays in the guest
     * (observed with the asm4242 switch, docs/USB4-HOSTS.md 5).
     */
    pci_long_test_and_set_mask(d->config + d->exp.exp_cap + PCI_EXP_LNKCAP,
                               PCI_EXP_LNKCAP_DLLLARC);
    if (s->dev_path) {
        /*
         * A dock can vanish together with all of its downstream ports.
         * The guest cannot poll their command status during teardown.
         */
        pci_long_test_and_set_mask(d->config + d->exp.exp_cap + PCI_EXP_SLTCAP,
                                   PCI_EXP_SLTCAP_NCCS);
    }
    pcie_cap_slot_enable_dllsc(d);
    if (!usb4_tunnel_slot_realize(&s->slot, d, &dsp_slot_ops, errp)) {
        USB4_TUNNEL_DSP_GET_CLASS(s)->parent_exit(d);
        return;
    }
    usb4_pcie_slot_defer_init(&s->slot);
    dsp_register(s, true);
}

static void dsp_exit(PCIDevice *d)
{
    USB4TunnelDsp *s = USB4_TUNNEL_DSP(d);

    if (s->registered) {
        dsp_register(s, false);
    }
    usb4_tunnel_slot_unrealize(&s->slot);
    USB4_TUNNEL_DSP_GET_CLASS(s)->parent_exit(d);
}

static void dsp_unplug(HotplugHandler *hh, DeviceState *dev, Error **errp)
{
    USB4TunnelDsp *s = USB4_TUNNEL_DSP(hh);
    bool ours = usb4_tunnel_slot_is_endpoint(&s->slot, dev);

    USB4_TUNNEL_DSP_GET_CLASS(s)->parent_unplug(hh, dev, errp);
    usb4_tunnel_slot_unplugged(&s->slot, dev, ours);
}

static void dsp_write_config(PCIDevice *d, uint32_t addr, uint32_t val,
                             int len)
{
    USB4TunnelDsp *s = USB4_TUNNEL_DSP(d);
    uint16_t old_ctl, old_sta;

    pcie_cap_slot_get(d, &old_ctl, &old_sta);
    /* One transaction so a rebuilt window is never visible ungated. */
    memory_region_transaction_begin();
    USB4_TUNNEL_DSP_GET_CLASS(s)->parent_config_write(d, addr, val, len);
    usb4_tunnel_slot_apply_window_gate(&s->slot);
    memory_region_transaction_commit();
    usb4_pcie_slot_config_written(&s->slot, addr, val, len, old_ctl,
                                  old_sta);
}

static void dsp_finalize(Object *obj)
{
    usb4_tunnel_slot_finalize(&USB4_TUNNEL_DSP(obj)->slot);
}

/*
 * A tunnel downstream port of a host's own PCIe switch (the ASM4242's,
 * docs/USB4-HOSTS.md 5) gets the USB4 _DSD port mapping like a tunnel
 * root port, when its host is a usb4-generic one. Daisy-chain ports
 * (usb4-device set) are inside a device router and have none.
 */
static void dsp_build_aml(AcpiDevAmlIf *adev, Aml *scope)
{
    USB4TunnelDsp *s = USB4_TUNNEL_DSP(adev);
    PCIDevice *d = PCI_DEVICE(s);

    build_pci_bridge_aml(adev, scope);
    if (!s->dev_path && usb4_acpi_port_has_generic_host(d)) {
        usb4_acpi_build_tunnel_port_dsd(scope, d, s->usb4_port_number,
                                        s->acpi_hotplug_d3,
                                        s->acpi_external_facing);
    }
}

static USB4TunnelSlot *dsp_get_slot(Object *obj)
{
    return &USB4_TUNNEL_DSP(obj)->slot;
}

static const Property dsp_props[] = {
    DEFINE_PROP_STRING("usb4-device", USB4TunnelDsp, dev_path),
    DEFINE_PROP_UINT32("usb4-dport", USB4TunnelDsp, dport, 1),
    DEFINE_PROP_UINT32("x-depth", USB4TunnelDsp, depth, 1),
    DEFINE_PROP_BOOL("x-reserve-for-card", USB4TunnelDsp,
                     reserve_for_card, false),
    DEFINE_PROP_BOOL("x-reserve-for-dock", USB4TunnelDsp,
                     reserve_for_dock, false),
    DEFINE_PROP_UINT32("eject-timeout-ms", USB4TunnelDsp,
                       slot.eject_timeout_ms, 10000),
    DEFINE_PROP_UINT32("settle-ms", USB4TunnelDsp, slot.settle_ms, 2000),
    DEFINE_PROP_BOOL("orderly-admin-down", USB4TunnelDsp,
                     slot.orderly_admin_down, false),
    /* ARCHITECTURE.md 4.4 "Link retrain": on for PCIe native hot-plug */
    DEFINE_PROP_BOOL("link-retrain", USB4TunnelDsp, slot.link_retrain,
                     true),
    DEFINE_PROP_UINT32("usb4-port", USB4TunnelDsp, usb4_port_number, 0),
    DEFINE_PROP_BOOL("acpi-hotplug-in-d3", USB4TunnelDsp, acpi_hotplug_d3,
                     true),
    DEFINE_PROP_BOOL("acpi-external-facing", USB4TunnelDsp,
                     acpi_external_facing, true),
};

static void dsp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    HotplugHandlerClass *hc = HOTPLUG_HANDLER_CLASS(klass);
    USB4TunnelTargetClass *ttc = USB4_TUNNEL_TARGET_CLASS(klass);
    USB4TunnelDspClass *sc = USB4_TUNNEL_DSP_CLASS(klass);
    AcpiDevAmlIfClass *adevc = ACPI_DEV_AML_IF_CLASS(klass);

    dc->desc = "USB4 daisy chain PCIe Down adapter (gated switch port)";
    dc->user_creatable = false;
    device_class_set_props(dc, dsp_props);
    sc->parent_realize = k->realize;
    k->realize = dsp_realize;
    sc->parent_exit = k->exit;
    k->exit = dsp_exit;
    sc->parent_config_write = k->config_write;
    k->config_write = dsp_write_config;
    sc->parent_unplug = hc->unplug;
    hc->unplug = dsp_unplug;
    ttc->get_slot = dsp_get_slot;
    adevc->build_dev_aml = dsp_build_aml;
    usb4_tunnel_slot_class_init(klass);
}

static const TypeInfo dsp_info = {
    .name = TYPE_USB4_TUNNEL_DSP,
    .parent = TYPE_XIO3130_DOWNSTREAM,
    .instance_size = sizeof(USB4TunnelDsp),
    .class_size = sizeof(USB4TunnelDspClass),
    .class_init = dsp_class_init,
    .instance_finalize = dsp_finalize,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_USB4_TUNNEL_TARGET },
        { }
    },
};

static void dsp_register_types(void)
{
    type_register_static(&dsp_info);
}

type_init(dsp_register_types)
