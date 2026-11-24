/*
 * USB4 PCIe tunnel bridge: a gated pci-bridge subclass with SHPC, for
 * the i440FX machine and legacy (PCI-only) guests.
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. Design reference:
 * docs/ARCHITECTURE.md sections 4.4 and 7 in the usb4-emu repository.
 * The gate and the endpoint lifecycle are in usb4-tunnel-slot.c.
 *
 * Stock SHPC keeps slot state and indicators but does not enforce them
 * on a newly plugged device. This subclass folds the slot state into
 * the access gate: in the Disabled and Power-only states the gate is
 * held closed (stage 1 only, no quiesce or removal); only Enabled lets
 * it open. The endpoint sits in SHPC slot index 0 (PCI device 1).
 *
 * shpc-autoenable=on moves the slot to Enabled on insertion while the
 * slot is unclaimed, i.e. the guest has written no slot-state command to
 * it since the last bridge reset. Reads never claim; LED-only commands
 * do not claim. Autoenable changes the slot state only, never the
 * indicators.
 *
 * On the root bus, as the power domain of a Thunderbolt 3 controller
 * (usb4_tunnel_port_power_domain()), the bridge stands in for the PCH
 * root port and its whole tree can leave and come back
 * (ARCHITECTURE.md 4.4a): when the controller powers off (R27, R32) or
 * the user sets "present" off (surprise removal). The access gate closes
 * synchronously; the rest runs from a bottom half or a timer, checked
 * against the transition generation. root-hotplug selects what the
 * guest sees:
 *  - none: the tree reads all-ones; on power-on it comes back from
 *    reset (the behaviour before 4.4a);
 *  - restore: as none, but on power-on the configuration the tree had
 *    when it left (bus numbers, windows, BARs, Command) is written back,
 *    as platform firmware would, for guests without ACPI hot-plug;
 *  - acpi: the guest also gets an ACPI Bus Check on the bridge's bus-0
 *    slot through PIIX4 PCI hot-plug, finds the switch gone and removes
 *    the tree; power-on is a fresh arrival below the bridge, again with
 *    a Bus Check. The bridge itself stays, like a PCH root port, unless
 *    the guest ejects it (_EJ0).
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/hotplug.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/shpc.h"
#include "hw/pci-bridge/pci_bridge_dev.h"
#include "hw/acpi/pcihp.h"
#include "hw/core/resettable.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "usb4-tunnel-slot.h"
#include "trace.h"

#define TYPE_USB4_TUNNEL_BRIDGE "usb4-tunnel-bridge"
OBJECT_DECLARE_TYPE(USB4TunnelBridge, USB4TunnelBridgeClass,
                    USB4_TUNNEL_BRIDGE)

/* The endpoint's slot: PCI device 1 on the secondary bus, SHPC index 0. */
#define TB_EP_DEVFN PCI_DEVFN(1, 0)
#define TB_EP_SLOT  0

struct USB4TunnelBridgeClass {
    PCIDeviceClass parent_class;

    void (*parent_pci_realize)(PCIDevice *d, Error **errp);
    void (*parent_exit)(PCIDevice *d);
    void (*parent_config_write)(PCIDevice *d, uint32_t addr, uint32_t val,
                                int len);
    uint32_t (*parent_config_read)(PCIDevice *d, uint32_t addr, int len);
    hotplug_fn parent_plug;
    hotplug_fn parent_unplug;
    DeviceReset parent_reset;
};

typedef enum TbRootMode {
    TB_ROOT_NONE,
    TB_ROOT_RESTORE,
    TB_ROOT_ACPI,
} TbRootMode;

/*
 * One function as the tree left (root-hotplug=restore), keyed by its
 * position below the root bridge (devfn per bus level) and its model.
 */
#define TB_PATH_MAX 8
typedef struct TbSavedCfg {
    uint8_t path[TB_PATH_MAX];
    uint8_t depth;
    char *type;             /* QOM type of the function */
    char *ident;            /* the device behind its tunnel, or "" */
    uint8_t hdr[PCI_CONFIG_HEADER_SIZE];
    bool has_shpc;          /* a gated SHPC bridge: */
    SHPCGuestState shpc;    /* its guest-programmed SHPC state */
    bool claimed;           /* and its claim tracking */
    bool applied;           /* written back (or stale): done */
} TbSavedCfg;

struct USB4TunnelBridge {
    PCIBridgeDev parent_obj;

    USB4TunnelSlot slot;
    bool shpc_autoenable;
    bool claimed;           /* guest issued a slot-state command */

    /* Root-bus power domain (ARCHITECTURE.md 4.4a) */
    char *root_mode_str;    /* property root-hotplug */
    TbRootMode root_mode;
    uint32_t removal_notify_ms;
    bool on_root;           /* on the root bus */
    bool domain;            /* a usb4-host uses this bridge as its domain */
    bool present;           /* QOM "present": off = surprise-removed */
    bool dom_powered;       /* the controller's power (usb4-host) */
    bool up;                /* present && dom_powered, as applied */
    bool hidden;            /* ejected by the guest: the slot reads empty */
    uint64_t root_gen;      /* bumped on every up/down transition */
    bool quiesce_pending;   /* reset the departed tree */
    bool arrive_pending;    /* power-up of the tree */
    bool notify_pending;    /* removal notification now */
    QEMUBH *root_bh;
    QEMUTimer *notify_timer;
    QEMUTimer *retry_timer;
    GArray *saved;          /* TbSavedCfg, root-hotplug=restore */
};

#define TB_OF(ts) container_of(ts, USB4TunnelBridge, slot)

/* ------------------------------------------------------------------ */
/* SHPC slot mechanics                                                  */
/* ------------------------------------------------------------------ */

static void tb_surprise_remove(USB4TunnelSlot *ts)
{
    /* Calls back into tb_unplug() for the endpoint. */
    shpc_surprise_remove(ts->bridge, TB_EP_SLOT);
}

static void tb_request_eject(USB4TunnelSlot *ts, Error **errp)
{
    shpc_device_unplug_request_cb(HOTPLUG_HANDLER(ts->bridge),
                                  DEVICE(ts->ep), errp);
}

static bool tb_slot_blocks_access(USB4TunnelSlot *ts)
{
    return shpc_slot_state(ts->bridge, TB_EP_SLOT) != SHPC_STATE_ENABLED;
}

static void tb_domain_power(USB4TunnelSlot *ts, bool powered);

static const USB4TunnelSlotOps tb_slot_ops = {
    .ep_devfn = TB_EP_DEVFN,
    .surprise_remove = tb_surprise_remove,
    .request_eject = tb_request_eject,
    .slot_blocks_access = tb_slot_blocks_access,
    .domain_power = tb_domain_power,
};

static void tb_shpc_slot_command(PCIDevice *d, int slot, uint8_t state)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(d);

    if (slot == TB_EP_SLOT && state != SHPC_STATE_NO && !s->claimed) {
        trace_usb4_tb_claimed(usb4_tunnel_slot_name(&s->slot), state);
        s->claimed = true;
    }
}

static void tb_shpc_post_write(PCIDevice *d)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(d);

    usb4_tunnel_slot_update_gate(&s->slot);
    /* The guest acknowledged the empty slot: presence event cleared. */
    if (s->slot.awaiting_ack &&
        !(shpc_slot_event_latch(d, TB_EP_SLOT) & 0x01 /* PRESENCE */)) {
        usb4_tunnel_slot_empty_acked(&s->slot);
    }
}

/*
 * The guest turned the endpoint's slot off (Disabled, power indicator
 * off): stock SHPC would unrealize it inside this register write. Gate
 * now, remove from the bottom half (ARCHITECTURE.md 4.4); the slot
 * status and events are updated as stock.
 */
static bool tb_shpc_defer_free(PCIDevice *d, int slot)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(d);

    if (slot != TB_EP_SLOT || !s->slot.ep) {
        return false;
    }
    usb4_tunnel_slot_guest_unplug(&s->slot);
    return true;
}

static const SHPCObserver tb_shpc_observer = {
    .slot_command = tb_shpc_slot_command,
    .post_write = tb_shpc_post_write,
    .defer_free = tb_shpc_defer_free,
};

/* ------------------------------------------------------------------ */
/* Root-bus power domain: the tree leaves and comes back (4.4a)         */
/* ------------------------------------------------------------------ */

static const char *const tb_root_mode_names[] = {
    [TB_ROOT_NONE] = "none",
    [TB_ROOT_RESTORE] = "restore",
    [TB_ROOT_ACPI] = "acpi",
};

static const char *tb_name(USB4TunnelBridge *s)
{
    return usb4_tunnel_slot_name(&s->slot);
}

static void tb_root_event(USB4TunnelBridge *s, const char *stage)
{
    trace_usb4_tb_root(tb_name(s), stage, s->root_gen, s->present,
                       s->dom_powered, s->hidden);
    usb4_tunnel_slot_event(&s->slot, s->root_gen, stage);
}

/*
 * The bus-0 slot reads empty: config reads return all-ones and writes
 * are dropped (tb_read_config(), tb_write_config()), the bridge's own
 * BAR (SHPC) stops decoding and its INTx is withdrawn. The forwarding
 * windows are covered by the closed access gate, whose all-ones regions
 * stay where the guest programmed the windows (a vanished root port
 * master-aborts there too). Command is not touched, so they stay.
 */
static void tb_root_set_hidden(USB4TunnelBridge *s, bool hidden)
{
    PCIDevice *d = PCI_DEVICE(s);

    if (s->hidden == hidden) {
        return;
    }
    s->hidden = hidden;
    memory_region_set_enabled(&PCI_BRIDGE_DEV(s)->bar, !hidden);
    if (hidden) {
        pci_irq_deassert(d);
    }
}

/*
 * The position of @dev below the root bridge @s: the devfn on each bus
 * from the root bridge's secondary bus down. False if @dev is not below
 * @s or the tree is deeper than TB_PATH_MAX.
 */
static bool tb_root_path(USB4TunnelBridge *s, PCIDevice *dev, uint8_t *path,
                         uint8_t *depth)
{
    uint8_t rev[TB_PATH_MAX];
    int n = 0;

    for (PCIDevice *d = dev; d; ) {
        PCIBus *b = pci_get_bus(d);

        if (n == TB_PATH_MAX || pci_bus_is_root(b)) {
            return false;
        }
        rev[n++] = d->devfn;
        if (b->parent_dev == PCI_DEVICE(s)) {
            break;
        }
        d = b->parent_dev;
    }
    for (int i = 0; i < n; i++) {
        path[i] = rev[n - 1 - i];
    }
    *depth = n;
    return true;
}

static void tb_root_saved_clear(USB4TunnelBridge *s)
{
    if (!s->saved) {
        return;
    }
    for (guint i = 0; i < s->saved->len; i++) {
        g_free(g_array_index(s->saved, TbSavedCfg, i).type);
        g_free(g_array_index(s->saved, TbSavedCfg, i).ident);
    }
    g_array_set_size(s->saved, 0);
}

/*
 * The innermost tunnel slot below the root bridge @s whose secondary
 * side holds @dev, or NULL (the controller's own functions).
 */
static USB4TunnelSlot *tb_root_tunnel_of(USB4TunnelBridge *s,
                                         PCIDevice *dev)
{
    for (PCIDevice *d = dev; d; ) {
        PCIDevice *br = pci_get_bus(d)->parent_dev;
        USB4TunnelSlot *ts;

        if (!br || br == PCI_DEVICE(s)) {
            return NULL;
        }
        ts = usb4_tunnel_slot_from_object(OBJECT(br));
        if (ts) {
            return ts;
        }
        d = br;
    }
    return NULL;
}

/*
 * What a function behind a tunnel belongs to: everything the tunnel slot
 * builds its endpoint from (usb4_tunnel_slot_identity(): the device
 * router, drive, serial, namespace backends and count, switch and dock
 * parameters; reviews N2 and 3). A different device in the same place
 * must start from reset, as it would after a real firmware restore.
 */
static char *tb_root_ident(USB4TunnelBridge *s, PCIDevice *dev)
{
    USB4TunnelSlot *ts = tb_root_tunnel_of(s, dev);

    return ts ? usb4_tunnel_slot_identity(ts) : g_strdup("");
}

/*
 * @dev is on its way out (review N1): at some tunnel slot level it is
 * not that slot's live occupant (a removal is pending, or held), so it
 * neither gives nor consumes a record.
 */
static bool tb_root_departing(USB4TunnelBridge *s, PCIDevice *dev)
{
    for (PCIDevice *d = dev; d; ) {
        PCIDevice *br = pci_get_bus(d)->parent_dev;
        USB4TunnelSlot *ts;

        if (!br || br == PCI_DEVICE(s)) {
            return false;
        }
        ts = usb4_tunnel_slot_from_object(OBJECT(br));
        if (ts && ts->ep && (ts->ep != d || ts->ep_state != EP_LIVE)) {
            return true;
        }
        d = br;
    }
    return false;
}

static void tb_root_save_dev(PCIBus *bus, PCIDevice *dev, void *opaque)
{
    USB4TunnelBridge *s = opaque;
    TbSavedCfg c = { 0 };

    if (!tb_root_path(s, dev, c.path, &c.depth) ||
        tb_root_departing(s, dev)) {
        return;
    }
    c.type = g_strdup(object_get_typename(OBJECT(dev)));
    c.ident = tb_root_ident(s, dev);
    memcpy(c.hdr, dev->config, sizeof(c.hdr));
    /* A gated SHPC bridge below: the guest's slot programming (fix 2) */
    if (object_dynamic_cast(OBJECT(dev), TYPE_USB4_TUNNEL_BRIDGE) &&
        shpc_present(dev)) {
        c.has_shpc = true;
        shpc_save_guest_state(dev, &c.shpc);
        c.claimed = USB4_TUNNEL_BRIDGE(dev)->claimed;
    }
    g_array_append_val(s->saved, c);
}

static void *tb_root_save_bus(PCIBus *bus, void *opaque)
{
    pci_for_each_device_under_bus(bus, tb_root_save_dev, opaque);
    return opaque;
}

/*
 * root-hotplug=restore: what platform firmware would put back after the
 * power cycle, for every function below, in bus order from the top (a
 * bridge before what is behind it). Each record is keyed by the
 * function's position below the root bridge and its device model, not
 * by the object: a tunnelled endpoint removed while the tree was down
 * is recreated as a new object, and gets its configuration when it is
 * inserted (usb4_tunnel_bridge_restore_inserted()).
 */
static void tb_root_save(USB4TunnelBridge *s)
{
    tb_root_saved_clear(s);
    pci_for_each_bus_depth_first(pci_bridge_get_sec_bus(PCI_BRIDGE(s)),
                                 tb_root_save_bus, NULL, s);
}

static void tb_root_restore_one(PCIDevice *dev, const uint8_t *h,
                                uint32_t addr, int len)
{
    uint32_t v = 0;

    memcpy(&v, h + addr, len);
    dev->config_write(dev, addr, le32_to_cpu(v), len);
}

/*
 * Write back one record, as platform firmware would after powering the
 * controller up: bus numbers, windows, BARs, cache line, latency timer,
 * interrupt line, bridge control, then Command. Status and other RW1C
 * registers are not written. For a gated SHPC bridge, its slot state,
 * indicators, event masks and claim tracking too, so a slot the guest
 * disabled stays disabled and shpc-autoenable does not re-arm.
 */
static void tb_root_apply(USB4TunnelBridge *s, TbSavedCfg *c, PCIDevice *dev)
{
    const uint8_t *h = c->hdr;
    bool type1 = (h[PCI_HEADER_TYPE] & 0x7f) == PCI_HEADER_TYPE_BRIDGE;
    uint32_t a;

    if (type1) {
        tb_root_restore_one(dev, h, PCI_PRIMARY_BUS, 4);
        tb_root_restore_one(dev, h, PCI_IO_BASE, 2);
        for (a = PCI_MEMORY_BASE; a <= PCI_IO_BASE_UPPER16; a += 4) {
            tb_root_restore_one(dev, h, a, 4);
        }
        tb_root_restore_one(dev, h, PCI_BASE_ADDRESS_0, 4);
        tb_root_restore_one(dev, h, PCI_BASE_ADDRESS_1, 4);
        tb_root_restore_one(dev, h, PCI_BRIDGE_CONTROL, 2);
    } else {
        for (a = PCI_BASE_ADDRESS_0; a <= PCI_BASE_ADDRESS_5; a += 4) {
            tb_root_restore_one(dev, h, a, 4);
        }
        tb_root_restore_one(dev, h, PCI_ROM_ADDRESS, 4);
    }
    tb_root_restore_one(dev, h, PCI_CACHE_LINE_SIZE, 1);
    tb_root_restore_one(dev, h, PCI_LATENCY_TIMER, 1);
    tb_root_restore_one(dev, h, PCI_INTERRUPT_LINE, 1);
    if (c->has_shpc && shpc_present(dev)) {
        USB4TunnelBridge *tb = USB4_TUNNEL_BRIDGE(dev);

        shpc_restore_guest_state(dev, &c->shpc);
        tb->claimed = c->claimed;
        usb4_tunnel_slot_update_gate(&tb->slot);
    }
    tb_root_restore_one(dev, h, PCI_COMMAND, 2);
    c->applied = true;
    trace_usb4_tb_root_restored(tb_name(s),
                                DEVICE(dev)->id ? DEVICE(dev)->id : c->type);
}

/*
 * The record for the function at @dev's position, same model and same
 * device behind its tunnel; with @any also one already used.
 */
static TbSavedCfg *tb_root_find(USB4TunnelBridge *s, PCIDevice *dev,
                                bool any)
{
    uint8_t path[TB_PATH_MAX], depth;
    g_autofree char *ident = NULL;

    if (!s->saved || !tb_root_path(s, dev, path, &depth)) {
        return NULL;
    }
    ident = tb_root_ident(s, dev);
    for (guint i = 0; i < s->saved->len; i++) {
        TbSavedCfg *c = &g_array_index(s->saved, TbSavedCfg, i);

        if ((any || !c->applied) && c->depth == depth &&
            !memcmp(c->path, path, depth) &&
            !strcmp(c->type, object_get_typename(OBJECT(dev))) &&
            !strcmp(c->ident, ident)) {
            return c;
        }
    }
    return NULL;
}

/* The unused record for @dev, unless @dev is on its way out. */
static TbSavedCfg *tb_root_record(USB4TunnelBridge *s, PCIDevice *dev)
{
    return tb_root_departing(s, dev) ? NULL : tb_root_find(s, dev, false);
}

static void tb_root_apply_dev(PCIBus *bus, PCIDevice *dev, void *opaque)
{
    USB4TunnelBridge *s = opaque;
    TbSavedCfg *c = tb_root_record(s, dev);

    if (c) {
        tb_root_apply(s, c, dev);
    }
}

static void *tb_root_apply_bus(PCIBus *bus, void *opaque)
{
    pci_for_each_device_under_bus(bus, tb_root_apply_dev, opaque);
    return opaque;
}

/*
 * At the arrival: every function that is there again gets its record.
 * Records of tunnelled endpoints not back yet stay pending for their
 * insertion.
 */
static void tb_root_restore(USB4TunnelBridge *s)
{
    pci_for_each_bus_depth_first(pci_bridge_get_sec_bus(PCI_BRIDGE(s)),
                                 tb_root_apply_bus, NULL, s);
}

/* The root-bus usb4-tunnel-bridge above @dev in restore mode, if any. */
static USB4TunnelBridge *tb_restore_root_of(PCIDevice *dev)
{
    PCIDevice *top = NULL;
    USB4TunnelBridge *s;

    for (PCIBus *b = pci_get_bus(dev); !pci_bus_is_root(b);
         b = pci_get_bus(b->parent_dev)) {
        top = b->parent_dev;
    }
    if (!top || !object_dynamic_cast(OBJECT(top), TYPE_USB4_TUNNEL_BRIDGE)) {
        return NULL;
    }
    s = USB4_TUNNEL_BRIDGE(top);
    return s->root_mode == TB_ROOT_RESTORE && s->domain ? s : NULL;
}

/*
 * A tunnel slot below inserted @ep (an endpoint or a dock's switch),
 * before its gate opens: if the tree came back in restore mode and @ep
 * stands where a function stood when the tree left, give it that
 * function's configuration, and the same for everything behind it.
 */
void usb4_tunnel_bridge_restore_inserted(PCIDevice *ep)
{
    USB4TunnelBridge *s = tb_restore_root_of(ep);
    TbSavedCfg *c;

    if (!s || !s->up || s->arrive_pending) {
        return;
    }
    c = tb_root_record(s, ep);
    if (c) {
        tb_root_apply(s, c, ep);
    }
    if (object_dynamic_cast(OBJECT(ep), TYPE_PCI_BRIDGE)) {
        pci_for_each_bus_depth_first(pci_bridge_get_sec_bus(PCI_BRIDGE(ep)),
                                     tb_root_apply_bus, NULL, s);
    }
}

/*
 * A tunnel slot below lost its occupant @ep after the arrival (the
 * guest's CM took the tunnel down, or the device left). If @ep had been
 * restored, the records behind that slot are spent and are dropped, so a
 * later endpoint there starts from reset as on real hardware. If @ep was
 * a leftover from before the departure whose removal was still pending
 * (its record unused), the records stay for its replacement (review N1).
 */
static void tb_root_drop_behind(PCIDevice *slot_bridge, PCIDevice *ep)
{
    USB4TunnelBridge *s = tb_restore_root_of(slot_bridge);
    uint8_t path[TB_PATH_MAX], depth;
    TbSavedCfg *own;

    if (!s || !s->up || s->arrive_pending ||
        !tb_root_path(s, slot_bridge, path, &depth)) {
        return;
    }
    own = tb_root_find(s, ep, true);
    if (own && !own->applied) {
        return;
    }
    for (guint i = 0; i < s->saved->len; i++) {
        TbSavedCfg *c = &g_array_index(s->saved, TbSavedCfg, i);

        if (c->depth > depth && !memcmp(c->path, path, depth)) {
            c->applied = true;
        }
    }
}

static void tb_root_notify(USB4TunnelBridge *s, const char *stage)
{
    Error *err = NULL;

    if (!acpi_pcihp_slot_owner_notify(PCI_DEVICE(s),
                                      ACPI_PCIHP_NOTIFY_BUS_CHECK, &err)) {
        warn_report_err_once(err);
        return;
    }
    tb_root_event(s, stage);
}

static void tb_root_notify_timer(void *opaque)
{
    USB4TunnelBridge *s = opaque;

    if (!s->up) {
        s->notify_pending = true;
        qemu_bh_schedule(s->root_bh);
    }
}

/*
 * Stage 1, synchronous, in the call that changed the state: close the
 * gate (config below, windows, DMA and MSI, INTx). For restore, record
 * the configuration first. For acpi, the guest gets a Bus Check on the
 * slot after @delay_ms (0: from the bottom half), so it re-enumerates
 * below the root bridge, finds the switch gone and removes the tree, as
 * after the P14s's platform hot-plug event on its root port
 * (ICM-PROTOCOL.md 11.1). A guest eject (@ejected) is not notified; the
 * slot itself reads empty, as the guest expects after _EJ0.
 */
static void tb_root_depart(USB4TunnelBridge *s, uint32_t delay_ms,
                           bool ejected)
{
    s->arrive_pending = false;
    s->notify_pending = false;
    timer_del(s->notify_timer);
    if (s->root_mode == TB_ROOT_RESTORE) {
        tb_root_save(s);
    }
    usb4_tunnel_slot_domain_gate(&s->slot, true);
    s->quiesce_pending = true;
    if (ejected) {
        tb_root_set_hidden(s, true);
    } else if (s->root_mode == TB_ROOT_ACPI) {
        if (delay_ms) {
            timer_mod(s->notify_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + delay_ms);
        } else {
            s->notify_pending = true;
        }
    }
    tb_root_event(s, "root-gated");
    qemu_bh_schedule(s->root_bh);
}

/* Re-evaluate after "present" or the controller's power changed. */
static void tb_root_eval(USB4TunnelBridge *s, uint32_t delay_ms,
                         bool ejected)
{
    bool up = s->present && s->dom_powered;

    if (up == s->up) {
        return;
    }
    s->up = up;
    s->root_gen++;
    if (!up) {
        tb_root_depart(s, delay_ms, ejected);
    } else {
        s->quiesce_pending = false;
        s->notify_pending = false;
        timer_del(s->notify_timer);
        s->arrive_pending = true;
        qemu_bh_schedule(s->root_bh);
    }
}

/*
 * Machine reset: the tree is as the inputs say, with no notification,
 * no restore and nothing pending. Firmware enumerates what is visible.
 */
static void tb_root_static(USB4TunnelBridge *s)
{
    if (!s->domain || s->slot.power_cycling) {
        return;
    }
    s->up = s->present && s->dom_powered;
    s->quiesce_pending = false;
    s->arrive_pending = false;
    s->notify_pending = false;
    timer_del(s->notify_timer);
    timer_del(s->retry_timer);
    tb_root_saved_clear(s);
    usb4_tunnel_slot_domain_gate(&s->slot, !s->up);
    tb_root_set_hidden(s, false);
}

/*
 * Reset the tree as a controller power cycle, under the lifecycle
 * serialization (the reset drains NVMe I/O and may run other bottom
 * halves). False if it must be retried later, or if a transition
 * happened meanwhile (its own pending work takes over).
 */
static bool tb_root_power_cycle(USB4TunnelBridge *s, bool whole)
{
    uint64_t gen = s->root_gen;
    bool alive;

    if (!usb4_tunnel_slot_lifecycle_begin(&s->slot)) {
        timer_mod(s->retry_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 10);
        return false;
    }
    object_ref(OBJECT(s));
    s->slot.power_cycling = true;
    if (whole) {
        /* acpi: the bridge itself arrives fresh too */
        pci_device_reset(PCI_DEVICE(s));
    } else {
        bus_cold_reset(BUS(pci_bridge_get_sec_bus(PCI_BRIDGE(s))));
    }
    s->slot.power_cycling = false;
    usb4_tunnel_slot_lifecycle_end(&s->slot);
    alive = s->root_bh != NULL;
    object_unref(OBJECT(s));
    return alive && gen == s->root_gen;
}

static void tb_root_bh(void *opaque)
{
    USB4TunnelBridge *s = opaque;

    if (s->quiesce_pending && !s->up) {
        /*
         * Stage 2: everything below is reset (block I/O drained). After
         * this, guest memory no longer changes on the tree's behalf.
         */
        if (!tb_root_power_cycle(s, false)) {
            return;
        }
        s->quiesce_pending = false;
        tb_root_event(s, "root-quiesced");
    }
    if (s->notify_pending && !s->up) {
        s->notify_pending = false;
        tb_root_notify(s, "root-removal-notified");
    }
    if (s->arrive_pending && s->up) {
        /*
         * Controller power-up: everything below starts from reset; after
         * a guest eject the root bridge too (the guest freed it).
         */
        if (!tb_root_power_cycle(s, s->hidden)) {
            return;
        }
        s->arrive_pending = false;
        if (s->root_mode == TB_ROOT_RESTORE && s->saved->len) {
            tb_root_restore(s);
        }
        tb_root_set_hidden(s, false);
        usb4_tunnel_slot_domain_gate(&s->slot, false);
        tb_root_event(s, "root-arrived");
        if (s->root_mode == TB_ROOT_ACPI) {
            tb_root_notify(s, "root-arrival-notified");
        }
    }
}

static void tb_root_retry(void *opaque)
{
    USB4TunnelBridge *s = opaque;

    qemu_bh_schedule(s->root_bh);
}

/* usb4_tunnel_port_power_domain(): the controller below powers on/off. */
static void tb_domain_power(USB4TunnelSlot *ts, bool powered)
{
    USB4TunnelBridge *s = TB_OF(ts);

    s->domain = true;
    s->dom_powered = powered;
    if (!s->root_bh || resettable_is_in_reset(OBJECT(s))) {
        /* machine reset: applied now and again by this bridge's reset */
        tb_root_static(s);
        return;
    }
    /*
     * R32 (ICM-PROTOCOL.md 13.4): the registers read all-ones from the
     * power-off, the platform removes the controller removal-notify-ms
     * later.
     */
    tb_root_eval(s, s->removal_notify_ms, false);
}

/* AcpiPciHpSlotOwner: the slot is hot-pluggable with root-hotplug=acpi. */
static bool tb_acpi_hotpluggable(PCIDevice *d)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(d);

    return s->on_root && s->root_mode == TB_ROOT_ACPI;
}

/*
 * The guest ejected the slot (_EJ0): the slot reads empty from now on,
 * whatever state the tree is in. If it is up, it leaves (gate, quiesce)
 * unnotified. If it is already down (an Assist power-off, or present
 * off), the eject still empties the slot, and a removal notification
 * still pending is cancelled: the guest already gave the slot up. The
 * generation moves on, so a timer or bottom half issued before acts on
 * nothing. The next arrival resets the root bridge too.
 */
static void tb_acpi_ejected(PCIDevice *d)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(d);

    trace_usb4_tb_root(tb_name(s), "guest-eject", s->root_gen, s->present,
                       s->dom_powered, s->hidden);
    if (!s->domain || !s->root_bh) {
        return;
    }
    s->present = false;
    if (s->up) {
        tb_root_eval(s, 0, true);
        return;
    }
    s->root_gen++;
    timer_del(s->notify_timer);
    s->notify_pending = false;
    s->arrive_pending = false;
    tb_root_set_hidden(s, true);
    tb_root_event(s, "root-ejected");
}

static bool tb_get_present(Object *obj, Error **errp)
{
    return USB4_TUNNEL_BRIDGE(obj)->present;
}

/* qom-set present false: surprise removal; true: the tree arrives. */
static void tb_set_present(Object *obj, bool v, Error **errp)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(obj);

    if (!s->domain || !s->root_bh) {
        error_setg(errp, "%s: not the power domain of a usb4-host",
                   tb_name(s));
        return;
    }
    s->present = v;
    tb_root_eval(s, 0, false);
}

static char *tb_get_root_slot(Object *obj, Error **errp)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(obj);

    return g_strdup_printf("mode=%s domain=%d present=%d powered=%d up=%d "
                           "hidden=%d gen=%" PRIu64 " saved=%u "
                           "pending=%s%s%s%s",
                           tb_root_mode_names[s->root_mode], s->domain,
                           s->present, s->dom_powered, s->up, s->hidden,
                           s->root_gen, s->saved ? s->saved->len : 0,
                           s->quiesce_pending ? "q" : "",
                           s->notify_pending ? "n" : "",
                           s->notify_timer &&
                           timer_pending(s->notify_timer) ? "t" : "",
                           s->arrive_pending ? "a" : "");
}

/* ------------------------------------------------------------------ */
/* Hooks into the stock pci-bridge                                      */
/* ------------------------------------------------------------------ */

static void tb_plug(HotplugHandler *hh, DeviceState *dev, Error **errp)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(hh);
    Error *local_err = NULL;

    USB4_TUNNEL_BRIDGE_GET_CLASS(s)->parent_plug(hh, dev, &local_err);
    if (local_err) {
        error_propagate(errp, local_err);
        return;
    }
    if (usb4_tunnel_slot_is_endpoint(&s->slot, dev) && dev->hotplugged &&
        s->shpc_autoenable && !s->claimed) {
        trace_usb4_tb_autoenable(usb4_tunnel_slot_name(&s->slot));
        shpc_slot_set_state(PCI_DEVICE(s), TB_EP_SLOT, SHPC_STATE_ENABLED);
    }
    usb4_tunnel_slot_update_gate(&s->slot);
}

static void tb_unplug(HotplugHandler *hh, DeviceState *dev, Error **errp)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(hh);
    bool ours = usb4_tunnel_slot_is_endpoint(&s->slot, dev);

    /* before the unplug: the endpoint's position is still known */
    if (ours) {
        tb_root_drop_behind(PCI_DEVICE(s), PCI_DEVICE(dev));
    }
    USB4_TUNNEL_BRIDGE_GET_CLASS(s)->parent_unplug(hh, dev, errp);
    usb4_tunnel_slot_unplugged(&s->slot, dev, ours);
}

static uint32_t tb_read_config(PCIDevice *d, uint32_t addr, int len)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(d);

    if (s->hidden) {
        /* an empty bus-0 slot: master abort */
        return len >= 4 ? 0xffffffffu : (1u << (len * 8)) - 1;
    }
    if (USB4_TUNNEL_BRIDGE_GET_CLASS(s)->parent_config_read) {
        return USB4_TUNNEL_BRIDGE_GET_CLASS(s)->parent_config_read(d, addr,
                                                                   len);
    }
    return pci_default_read_config(d, addr, len);
}

static void tb_write_config(PCIDevice *d, uint32_t addr, uint32_t val,
                            int len)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(d);

    if (s->hidden) {
        return;
    }
    /* One transaction so a rebuilt window is never visible ungated. */
    memory_region_transaction_begin();
    USB4_TUNNEL_BRIDGE_GET_CLASS(s)->parent_config_write(d, addr, val, len);
    usb4_tunnel_slot_apply_window_gate(&s->slot);
    memory_region_transaction_commit();
}

static void tb_reset(DeviceState *dev)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(dev);

    USB4_TUNNEL_BRIDGE_GET_CLASS(s)->parent_reset(dev);
    /* Bridge reset: every slot is unclaimed again (SHPC state reset). */
    s->claimed = false;
    if (s->slot.bridge) {
        usb4_tunnel_slot_update_gate(&s->slot);
    }
    /* Machine reset of a power domain: no transition is pending. */
    if (s->root_bh && !s->slot.power_cycling) {
        tb_root_static(s);
    }
}

static void tb_realize(PCIDevice *d, Error **errp)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(d);
    Error *local_err = NULL;

    USB4_TUNNEL_BRIDGE_GET_CLASS(s)->parent_pci_realize(d, &local_err);
    if (local_err) {
        error_propagate(errp, local_err);
        return;
    }
    if (!shpc_present(d)) {
        error_setg(errp, "usb4-tunnel-bridge needs shpc=on");
        USB4_TUNNEL_BRIDGE_GET_CLASS(s)->parent_exit(d);
        return;
    }
    s->root_mode = TB_ROOT_NONE;
    if (s->root_mode_str) {
        int i;

        for (i = 0; i < ARRAY_SIZE(tb_root_mode_names); i++) {
            if (!strcmp(s->root_mode_str, tb_root_mode_names[i])) {
                break;
            }
        }
        if (i == ARRAY_SIZE(tb_root_mode_names)) {
            error_setg(errp, "usb4-tunnel-bridge: root-hotplug must be "
                       "none, restore or acpi");
            USB4_TUNNEL_BRIDGE_GET_CLASS(s)->parent_exit(d);
            return;
        }
        s->root_mode = i;
    }
    s->on_root = pci_bus_is_root(pci_get_bus(d));
    if (s->root_mode != TB_ROOT_NONE && !s->on_root) {
        error_setg(errp, "usb4-tunnel-bridge: root-hotplug needs the "
                   "bridge on the root bus");
        USB4_TUNNEL_BRIDGE_GET_CLASS(s)->parent_exit(d);
        return;
    }
    d->shpc->observer = &tb_shpc_observer;
    if (!usb4_tunnel_slot_realize(&s->slot, d, &tb_slot_ops, errp)) {
        d->shpc->observer = NULL;
        USB4_TUNNEL_BRIDGE_GET_CLASS(s)->parent_exit(d);
        return;
    }
    s->present = true;
    s->dom_powered = true;
    s->up = true;
    s->saved = g_array_new(false, true, sizeof(TbSavedCfg));
    s->root_bh = qemu_bh_new_guarded(tb_root_bh, s,
                                     &DEVICE(d)->mem_reentrancy_guard);
    s->notify_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, tb_root_notify_timer,
                                   s);
    s->retry_timer = timer_new_ms(QEMU_CLOCK_REALTIME, tb_root_retry, s);
}

/* Release the slot's BH, timers, notifier and gate before the bridge. */
static void tb_exit(PCIDevice *d)
{
    USB4TunnelBridge *s = USB4_TUNNEL_BRIDGE(d);

    if (s->root_bh) {
        qemu_bh_delete(s->root_bh);
        s->root_bh = NULL;
        timer_free(s->notify_timer);
        timer_free(s->retry_timer);
        tb_root_saved_clear(s);
        g_array_free(s->saved, true);
        s->saved = NULL;
    }
    usb4_tunnel_slot_unrealize(&s->slot);
    d->shpc->observer = NULL;
    USB4_TUNNEL_BRIDGE_GET_CLASS(s)->parent_exit(d);
}

static void tb_finalize(Object *obj)
{
    usb4_tunnel_slot_finalize(&USB4_TUNNEL_BRIDGE(obj)->slot);
}

static USB4TunnelSlot *tb_get_slot(Object *obj)
{
    return &USB4_TUNNEL_BRIDGE(obj)->slot;
}

static const Property tb_props[] = {
    DEFINE_PROP_STRING("nvme-drive", USB4TunnelBridge, slot.nvme_drive),
    DEFINE_PROP_STRING("nvme-serial", USB4TunnelBridge, slot.nvme_serial),
    DEFINE_PROP_STRING("nvme-namespaces", USB4TunnelBridge,
                       slot.nvme_namespaces),
    DEFINE_PROP_UINT32("nvme-nn", USB4TunnelBridge, slot.nvme_nn, 0),
    DEFINE_PROP_BOOL("x-force-tunnel", USB4TunnelBridge, slot.force_tunnel,
                     false),
    DEFINE_PROP_UINT32("eject-timeout-ms", USB4TunnelBridge,
                       slot.eject_timeout_ms, 10000),
    DEFINE_PROP_UINT32("settle-ms", USB4TunnelBridge, slot.settle_ms, 2000),
    DEFINE_PROP_BOOL("orderly-admin-down", USB4TunnelBridge,
                     slot.orderly_admin_down, false),
    /*
     * ARCHITECTURE.md 4.4 "Link retrain": off on SHPC, which has no link
     * state to tell the guest the endpoint was reset (and the legacy
     * Windows kits rely on a CM teardown removing the endpoint).
     */
    DEFINE_PROP_BOOL("link-retrain", USB4TunnelBridge, slot.link_retrain,
                     false),
    DEFINE_PROP_BOOL("shpc-autoenable", USB4TunnelBridge, shpc_autoenable,
                     false),
    /* ARCHITECTURE.md 4.4a: none | restore | acpi */
    DEFINE_PROP_STRING("root-hotplug", USB4TunnelBridge, root_mode_str),
    /*
     * From the controller's power-off (registers all-ones) to the
     * platform's removal notification: 15.4 s - 11.0 s on the P14s
     * with the ORICO (ICM-PROTOCOL.md 13.4, P14S-ORICO-2026-10-15.md 3.1).
     */
    DEFINE_PROP_UINT32("removal-notify-ms", USB4TunnelBridge,
                       removal_notify_ms, 4400),
};

static void tb_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    HotplugHandlerClass *hc = HOTPLUG_HANDLER_CLASS(klass);
    USB4TunnelTargetClass *ttc = USB4_TUNNEL_TARGET_CLASS(klass);
    USB4TunnelBridgeClass *tbc = USB4_TUNNEL_BRIDGE_CLASS(klass);
    AcpiPciHpSlotOwnerClass *ohc = ACPI_PCIHP_SLOT_OWNER_CLASS(klass);

    dc->desc = "USB4 PCIe tunnel bridge (gated PCI bridge with SHPC)";
    dc->hotpluggable = false;
    device_class_set_props(dc, tb_props);

    tbc->parent_pci_realize = k->realize;
    k->realize = tb_realize;
    tbc->parent_exit = k->exit;
    k->exit = tb_exit;
    tbc->parent_config_write = k->config_write;
    k->config_write = tb_write_config;
    tbc->parent_config_read = k->config_read;
    k->config_read = tb_read_config;
    tbc->parent_plug = hc->plug;
    hc->plug = tb_plug;
    tbc->parent_unplug = hc->unplug;
    hc->unplug = tb_unplug;
    tbc->parent_reset = dc->legacy_reset;
    device_class_set_legacy_reset(dc, tb_reset);
    ttc->get_slot = tb_get_slot;
    ohc->hotpluggable = tb_acpi_hotpluggable;
    ohc->ejected = tb_acpi_ejected;
    object_class_property_add_bool(klass, "present", tb_get_present,
                                   tb_set_present);
    object_class_property_add_str(klass, "root-slot", tb_get_root_slot,
                                  NULL);
    usb4_tunnel_slot_class_init(klass);
}

static const TypeInfo tb_info = {
    .name = TYPE_USB4_TUNNEL_BRIDGE,
    .parent = TYPE_PCI_BRIDGE_DEV,
    .instance_size = sizeof(USB4TunnelBridge),
    .class_size = sizeof(USB4TunnelBridgeClass),
    .class_init = tb_class_init,
    .instance_finalize = tb_finalize,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_USB4_TUNNEL_TARGET },
        { TYPE_ACPI_PCIHP_SLOT_OWNER },
        { }
    },
};

static void tb_register_types(void)
{
    type_register_static(&tb_info);
}

type_init(tb_register_types)
