/*
 * USB4 PCIe tunnel port: a gated pcie-root-port subclass (q35).
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. Design reference:
 * docs/ARCHITECTURE.md section 4.4 ("PCI integration") in the usb4-emu
 * repository. The gate and the endpoint lifecycle are in
 * usb4-tunnel-slot.c; this file supplies the PCIe native hot-plug slot
 * mechanics, the ACPI _DSD and the USB4 DVSEC.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qom/object.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/hotplug.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pcie_port.h"
#include "hw/pci-bridge/gen_pcie_root_port.h"
#include "hw/acpi/acpi_aml_interface.h"
#include "hw/acpi/pci.h"
#include "hw/usb4/usb4-acpi.h"
#include "usb4-tunnel-slot.h"
#include "trace.h"

OBJECT_DECLARE_TYPE(USB4TunnelPort, USB4TunnelPortClass, USB4_TUNNEL_PORT)

struct USB4TunnelPortClass {
    PCIERootPortClass parent_class;

    DeviceRealize parent_realize;
    DeviceUnrealize parent_unrealize;
    void (*parent_config_write)(PCIDevice *d, uint32_t addr, uint32_t val,
                                int len);
    hotplug_fn parent_unplug;
};

struct USB4TunnelPort {
    GenPCIERootPort parent_obj;

    USB4TunnelSlot slot;

    uint32_t usb4_port_number;
    bool acpi_hotplug_d3;
    bool acpi_external_facing;
    bool usb4_dvsec;
};

#define TP_OF(ts) container_of(ts, USB4TunnelPort, slot)

#define TP_DEFAULT_BUS_RESERVE  8
#define TP_DEFAULT_MEM_RESERVE  (8 * MiB)
#define TP_DEFAULT_IO_RESERVE   (4 * KiB)

/* ------------------------------------------------------------------ */
/* PCIe native hot-plug slot mechanics                                  */
/* ------------------------------------------------------------------ */

/*
 * Shared with usb4-tunnel-dsp (a PCIe switch downstream port with the
 * same slot mechanics).
 */
void usb4_pcie_slot_surprise_remove(USB4TunnelSlot *ts)
{
    /* Calls back into the bridge's unplug hook for the endpoint. */
    pcie_cap_slot_surprise_remove(ts->bridge);
}

void usb4_pcie_slot_request_eject(USB4TunnelSlot *ts, Error **errp)
{
    pcie_cap_slot_unplug_request_cb(HOTPLUG_HANDLER(ts->bridge),
                                    DEVICE(ts->ep), errp);
}

/*
 * Link retrain (ARCHITECTURE.md 4.4): the occupant stays, its link goes
 * down with the tunnel and comes back up with it.
 */
void usb4_pcie_slot_link_change(USB4TunnelSlot *ts, bool up)
{
    pcie_cap_slot_link_change(ts->bridge, up);
}

/*
 * A hot insert asks the guest to power the slot with Presence Detect
 * Changed plus Attention Button Pressed (stock pcie_cap_slot_plug_cb).
 * Windows initialises its hot-plug controller late in boot: it clears
 * the pending status, disables and re-enables slot interrupts and leaves
 * an occupied slot powered off, so an endpoint that arrived while the
 * CM was starting is never powered (observed with Windows 11 26300).
 * While a hot-inserted endpoint has not been powered on by the guest,
 * re-arming Hot-Plug and Attention Button interrupts repeats the
 * attention button request, a bounded number of times. A guest that has
 * powered the slot once owns it from then on (explicit guest slot
 * commands win).
 */
#define TP_POWER_RETRIES 3
#define TP_ABP_ARMED (PCI_EXP_SLTCTL_HPIE | PCI_EXP_SLTCTL_ABPE)

void usb4_pcie_slot_after_insert(USB4TunnelSlot *ts, bool cold)
{
    PCIDevice *pd = ts->bridge;
    uint16_t sltctl, sltsta;

    ts->power_retries = cold ? 0 : TP_POWER_RETRIES;
    if (cold) {
        return;
    }
    /*
     * The stock PCIe plug path reports Attention Button Pressed along
     * with Presence Detect Changed. Windows needs the button press to
     * power up a slot it left off (indicator off), but treats it as an
     * eject request when the power indicator is still on or blinking,
     * e.g. after an eject request that timed out, or when the slot is
     * still powered, e.g. after a surprise removal (observed with the
     * pre-OS CM: Windows tears the firmware's tunnels down and builds
     * them again, and powered the slot off 5 s after the button press).
     * Withdraw the button press in those cases; presence change remains.
     */
    pcie_cap_slot_get(pd, &sltctl, &sltsta);
    if ((sltctl & PCI_EXP_SLTCTL_PIC) != PCI_EXP_SLTCTL_PWR_IND_OFF ||
        !(sltctl & PCI_EXP_SLTCTL_PCC)) {
        pci_word_test_and_clear_mask(pd->config + pd->exp.exp_cap +
                                     PCI_EXP_SLTSTA, PCI_EXP_SLTSTA_ABP);
    }
}

/*
 * Guest Slot Control writes (ARCHITECTURE.md 4.4): power off with the
 * power indicator off removes the devices below the slot, and a power
 * change resets them (pci_set_power()). Both are device lifecycle work,
 * which must not run inside the config write. The stock handler updates
 * Slot Status as usual (presence cleared, Presence Detect Changed); this
 * hook closes the gate at once and leaves the rest to the slot's bottom
 * half. Writes with no such effect (interrupt enables, indicators while
 * powered) keep the stock path and never touch the gate.
 */
typedef struct PowerCheck {
    bool power;
    bool mismatch;
} PowerCheck;

static void usb4_pcie_slot_check_power(PCIBus *bus, PCIDevice *d,
                                       void *opaque)
{
    PowerCheck *pc = opaque;

    pc->mismatch |= d->enabled != pc->power;
}

static bool usb4_pcie_slot_defer(PCIESlot *ps, bool unplug)
{
    USB4TunnelSlot *ts = USB4_TUNNEL_TARGET_GET_CLASS(ps)->get_slot(
        OBJECT(ps));
    PCIDevice *d = PCI_DEVICE(ps);
    PCIBus *sec = pci_bridge_get_sec_bus(PCI_BRIDGE(d));
    uint8_t *exp_cap = d->config + d->exp.exp_cap;
    PowerCheck pc = { .power = true };

    if (!ts->ep) {
        return false;           /* nothing of ours below: stock path */
    }
    if (unplug) {
        usb4_tunnel_slot_guest_unplug(ts);
        return true;
    }
    if (pci_get_long(exp_cap + PCI_EXP_SLTCAP) & PCI_EXP_SLTCAP_PCP) {
        pc.power = (pci_get_word(exp_cap + PCI_EXP_SLTCTL) &
                    PCI_EXP_SLTCTL_PCC) == PCI_EXP_SLTCTL_PWR_ON;
    }
    pci_for_each_device(sec, pci_bus_num(sec), usb4_pcie_slot_check_power,
                        &pc);
    if (!pc.mismatch) {
        return false;
    }
    usb4_tunnel_slot_guest_power(ts);
    return true;
}

/* Bottom half: the stock power update, now that it is safe to reset. */
void usb4_pcie_slot_apply_power(USB4TunnelSlot *ts)
{
    pcie_cap_update_power(ts->bridge);
}

/*
 * Command Completed for a deferred power command, after the power and
 * the gate are reconciled (the core holds it back, see
 * PCIESlot.cc_deferred; a later command or a reset cancels it).
 */
void usb4_pcie_slot_power_done(USB4TunnelSlot *ts)
{
    pcie_cap_slot_complete_deferred(ts->bridge);
}

void usb4_pcie_slot_defer_init(USB4TunnelSlot *ts)
{
    PCIE_SLOT(ts->bridge)->defer_slot_effects = usb4_pcie_slot_defer;
}

/*
 * USB4 DVSEC Spec 1.0: a PCIe tunneled port may carry a USB4 DVSEC (port
 * type 1, section 3 and 5) and then also a Device Serial Number
 * capability with the same serial as the rest of the enclosure
 * (section 2). The serial is copied from the usb4-host at machine done.
 */
#define TP_DSN_OFFSET    0x200
#define TP_DVSEC_OFFSET  (TP_DSN_OFFSET + PCI_EXT_CAP_DSN_SIZEOF)
#define TP_DVSEC_LEN     0x10
#define USB4_DVSEC_VENDOR_USBIF 0x1ec0
#define USB4_DVSEC_ID_USBIF     0x01
#define USB4_DVSEC_PORT_PCIE    0x1

static void tp_dvsec_init(USB4TunnelPort *s)
{
    PCIDevice *d = PCI_DEVICE(s);
    uint8_t *cfg = d->config + TP_DVSEC_OFFSET;

    pcie_dev_ser_num_init(d, TP_DSN_OFFSET, 0);
    pcie_add_capability(d, PCI_EXT_CAP_ID_DVSEC, 1, TP_DVSEC_OFFSET,
                        TP_DVSEC_LEN);
    /* DVSEC header 1: vendor USB-IF, revision 0, length 10h */
    pci_set_long(cfg + 4, USB4_DVSEC_VENDOR_USBIF |
                 ((uint32_t)TP_DVSEC_LEN << 20));
    /* DVSEC header 2: DVSEC ID 01h, Port Type PCIe Tunneled Port */
    pci_set_long(cfg + 8, USB4_DVSEC_ID_USBIF |
                 (USB4_DVSEC_PORT_PCIE << 16));
    /*
     * PCIe attributes (section 5): Port_NHI# 0, Port_Expandability 1
     * (non-expandable), Host_Router_Indication 3 (host, external
     * facing), no D3cold wake, no bus number reservation hint.
     */
    pci_set_long(cfg + 12, 0 | (1u << 16) | (3u << 18));
}

static void tp_machine_done(USB4TunnelSlot *ts)
{
    USB4TunnelPort *s = TP_OF(ts);
    PCIDevice *host = usb4_host_for_tunnel_port(PCI_DEVICE(s));
    uint16_t pos;

    if (!s->usb4_dvsec || !host) {
        return;
    }
    pos = pcie_find_capability(host, PCI_EXT_CAP_ID_DSN);
    if (pos) {
        memcpy(PCI_DEVICE(s)->config + TP_DSN_OFFSET + 4,
               host->config + pos + 4, 8);
    }
}

static const USB4TunnelSlotOps tp_slot_ops = {
    .ep_devfn = PCI_DEVFN(0, 0),
    .dock_capable = true,
    .surprise_remove = usb4_pcie_slot_surprise_remove,
    .request_eject = usb4_pcie_slot_request_eject,
    .after_insert = usb4_pcie_slot_after_insert,
    .machine_done = tp_machine_done,
    .apply_power = usb4_pcie_slot_apply_power,
    .power_done = usb4_pcie_slot_power_done,
    .link_change = usb4_pcie_slot_link_change,
};

/* ------------------------------------------------------------------ */
/* Hooks into the stock root port                                       */
/* ------------------------------------------------------------------ */

static void tp_unplug(HotplugHandler *hh, DeviceState *dev, Error **errp)
{
    USB4TunnelPort *s = USB4_TUNNEL_PORT(hh);
    bool ours = usb4_tunnel_slot_is_endpoint(&s->slot, dev);

    USB4_TUNNEL_PORT_GET_CLASS(s)->parent_unplug(hh, dev, errp);
    usb4_tunnel_slot_unplugged(&s->slot, dev, ours);
}

static void tp_write_config(PCIDevice *d, uint32_t addr, uint32_t val,
                            int len)
{
    USB4TunnelPort *s = USB4_TUNNEL_PORT(d);
    USB4TunnelSlot *ts = &s->slot;
    uint16_t old_ctl, old_sta;

    pcie_cap_slot_get(d, &old_ctl, &old_sta);

    /* One transaction so a rebuilt window is never visible ungated. */
    memory_region_transaction_begin();
    USB4_TUNNEL_PORT_GET_CLASS(s)->parent_config_write(d, addr, val, len);
    usb4_tunnel_slot_apply_window_gate(&s->slot);
    memory_region_transaction_commit();

    usb4_pcie_slot_config_written(ts, addr, val, len, old_ctl, old_sta);
}

/*
 * After a guest config write to a PCIe tunnel bridge with a native
 * hot-plug slot (@old_ctl/@old_sta: Slot Control/Status before it):
 * the power-on retry above, and the empty-slot acknowledgment.
 */
void usb4_pcie_slot_config_written(USB4TunnelSlot *ts, uint32_t addr,
                                   uint32_t val, int len, uint16_t old_ctl,
                                   uint16_t old_sta)
{
    PCIDevice *d = ts->bridge;
    uint16_t sltctl, sltsta;

    pcie_cap_slot_get(d, &sltctl, &sltsta);
    if (ranges_overlap(addr, len, d->exp.exp_cap + PCI_EXP_SLTCTL, 4)) {
        trace_usb4_tp_slot_write(usb4_tunnel_slot_name(ts), addr, val,
                                 len, sltctl, sltsta);
        if (!(sltctl & PCI_EXP_SLTCTL_PCC)) {
            ts->power_retries = 0;          /* guest powered the slot */
        } else if (ts->power_retries && ts->ep && ts->ep_state == EP_LIVE &&
                   (sltsta & PCI_EXP_SLTSTA_PDS) &&
                   (old_ctl & TP_ABP_ARMED) != TP_ABP_ARMED &&
                   (sltctl & TP_ABP_ARMED) == TP_ABP_ARMED &&
                   !(sltsta & PCI_EXP_SLTSTA_ABP)) {
            ts->power_retries--;
            trace_usb4_tp_power_retry(usb4_tunnel_slot_name(ts), ts->ep_gen,
                                      ts->power_retries);
            /*
             * Presence Detect Changed again, then the attention button,
             * as for the original insertion.
             */
            pci_word_test_and_set_mask(d->config + d->exp.exp_cap +
                                       PCI_EXP_SLTSTA, PCI_EXP_SLTSTA_PDC);
            pcie_cap_slot_push_attention_button(d);
        }
    }
    /* The guest acknowledged the empty slot: it cleared PDC. */
    if ((old_sta & PCI_EXP_SLTSTA_PDC) && !(sltsta & PCI_EXP_SLTSTA_PDC)) {
        usb4_tunnel_slot_empty_acked(ts);
    }
}

static void tp_build_aml(AcpiDevAmlIf *adev, Aml *scope)
{
    USB4TunnelPort *s = USB4_TUNNEL_PORT(adev);

    build_pci_bridge_aml(adev, scope);
    usb4_acpi_build_tunnel_port_dsd(scope, PCI_DEVICE(s),
                                    s->usb4_port_number,
                                    s->acpi_hotplug_d3,
                                    s->acpi_external_facing);
}

static void tp_realize(DeviceState *dev, Error **errp)
{
    USB4TunnelPort *s = USB4_TUNNEL_PORT(dev);
    GenPCIERootPort *grp = GEN_PCIE_ROOT_PORT(dev);
    Error *local_err = NULL;

    /*
     * Resource reservation hints for firmware (QEMU bridge reserve
     * capability), applied when the user left them unset. A USB4 tunnel
     * is hot-plug only, so the port needs room for what may appear: a
     * dock (usb4-device dock=on) is a switch with an internal bus and
     * three downstream buses, three 1 MiB memory windows and an I/O
     * window for the NIC. Real Thunderbolt hosts reserve generously for
     * the same reason.
     */
    if (grp->res_reserve.bus == (uint32_t)-1) {
        grp->res_reserve.bus = TP_DEFAULT_BUS_RESERVE;
    }
    if (grp->res_reserve.mem_non_pref == (uint64_t)-1) {
        grp->res_reserve.mem_non_pref = TP_DEFAULT_MEM_RESERVE;
    }
    if (grp->res_reserve.io == (uint64_t)-1) {
        grp->res_reserve.io = TP_DEFAULT_IO_RESERVE;
    }

    USB4_TUNNEL_PORT_GET_CLASS(dev)->parent_realize(dev, &local_err);
    if (local_err) {
        error_propagate(errp, local_err);
        return;
    }
    /*
     * Report the link loss of a surprise removal (or a CM tearing the
     * tunnel down) as Data Link Layer State Changed. A guest that has an
     * attention button to watch may not enable Presence Detect Changed
     * and relies on DLLSC instead (observed with Linux 7.0 pciehp, see
     * docs/LINUX-TEST.md); without it the gated endpoint is never removed.
     */
    pcie_cap_slot_enable_dllsc(PCI_DEVICE(dev));
    if (!usb4_tunnel_slot_realize(&s->slot, PCI_DEVICE(dev), &tp_slot_ops,
                                  errp)) {
        /* Unwind the root port realized above. */
        USB4_TUNNEL_PORT_GET_CLASS(dev)->parent_unrealize(dev);
        return;
    }
    usb4_pcie_slot_defer_init(&s->slot);
    if (s->usb4_dvsec) {
        tp_dvsec_init(s);
    }
}

/*
 * Release the slot's BH, timers, machine-done notifier and gate address
 * space before the root port goes (the endpoint below is already gone:
 * child buses are unrealized first).
 */
static void tp_unrealize(DeviceState *dev)
{
    usb4_tunnel_slot_unrealize(&USB4_TUNNEL_PORT(dev)->slot);
    USB4_TUNNEL_PORT_GET_CLASS(dev)->parent_unrealize(dev);
}

static void tp_finalize(Object *obj)
{
    usb4_tunnel_slot_finalize(&USB4_TUNNEL_PORT(obj)->slot);
}

static USB4TunnelSlot *tp_get_slot(Object *obj)
{
    return &USB4_TUNNEL_PORT(obj)->slot;
}

static const Property tp_props[] = {
    DEFINE_PROP_STRING("nvme-drive", USB4TunnelPort, slot.nvme_drive),
    DEFINE_PROP_STRING("nvme-serial", USB4TunnelPort, slot.nvme_serial),
    DEFINE_PROP_STRING("nvme-namespaces", USB4TunnelPort,
                       slot.nvme_namespaces),
    DEFINE_PROP_UINT32("nvme-nn", USB4TunnelPort, slot.nvme_nn, 0),
    DEFINE_PROP_BOOL("x-force-tunnel", USB4TunnelPort, slot.force_tunnel,
                     false),
    DEFINE_PROP_UINT32("eject-timeout-ms", USB4TunnelPort,
                       slot.eject_timeout_ms, 10000),
    DEFINE_PROP_UINT32("settle-ms", USB4TunnelPort, slot.settle_ms, 2000),
    DEFINE_PROP_BOOL("orderly-admin-down", USB4TunnelPort,
                     slot.orderly_admin_down, false),
    /* ARCHITECTURE.md 4.4 "Link retrain": on for PCIe native hot-plug */
    DEFINE_PROP_BOOL("link-retrain", USB4TunnelPort, slot.link_retrain,
                     true),
    DEFINE_PROP_UINT32("usb4-port", USB4TunnelPort, usb4_port_number, 0),
    DEFINE_PROP_BOOL("acpi-hotplug-in-d3", USB4TunnelPort,
                     acpi_hotplug_d3, true),
    DEFINE_PROP_BOOL("acpi-external-facing", USB4TunnelPort,
                     acpi_external_facing, true),
    DEFINE_PROP_BOOL("usb4-dvsec", USB4TunnelPort, usb4_dvsec, true),
};

static void tp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    HotplugHandlerClass *hc = HOTPLUG_HANDLER_CLASS(klass);
    AcpiDevAmlIfClass *adevc = ACPI_DEV_AML_IF_CLASS(klass);
    USB4TunnelTargetClass *ttc = USB4_TUNNEL_TARGET_CLASS(klass);
    USB4TunnelPortClass *tpc = USB4_TUNNEL_PORT_CLASS(klass);

    dc->desc = "USB4 PCIe tunnel port (gated PCIe root port)";
    dc->hotpluggable = false;
    device_class_set_props(dc, tp_props);
    device_class_set_parent_realize(dc, tp_realize, &tpc->parent_realize);
    device_class_set_parent_unrealize(dc, tp_unrealize,
                                      &tpc->parent_unrealize);

    tpc->parent_config_write = k->config_write;
    k->config_write = tp_write_config;
    tpc->parent_unplug = hc->unplug;
    hc->unplug = tp_unplug;
    adevc->build_dev_aml = tp_build_aml;
    ttc->get_slot = tp_get_slot;
    usb4_tunnel_slot_class_init(klass);
}

static const TypeInfo tp_info = {
    .name = TYPE_USB4_TUNNEL_PORT,
    .parent = TYPE_GEN_PCIE_ROOT_PORT,
    .instance_size = sizeof(USB4TunnelPort),
    .class_size = sizeof(USB4TunnelPortClass),
    .class_init = tp_class_init,
    .instance_finalize = tp_finalize,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_USB4_TUNNEL_TARGET },
        { }
    },
};

static void tp_register_types(void)
{
    type_register_static(&tp_info);
}

type_init(tp_register_types)
