/*
 * USB4 PCIe tunnel: the access gate and endpoint lifecycle shared by the
 * gated bridge types (usb4-tunnel-port on q35, usb4-tunnel-bridge on
 * i440FX).
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project; design in
 * docs/ARCHITECTURE.md section 4.4.
 */

#ifndef HW_USB4_TUNNEL_SLOT_H
#define HW_USB4_TUNNEL_SLOT_H

#include "qemu/notify.h"
#include "qemu/timer.h"
#include "system/memory.h"
#include "hw/pci/pci_device.h"
#include "qom/object.h"
#include "usb4-internal.h"

/*
 * QOM interface implemented by every device usb4_tunnel_port_set_state()
 * accepts (the USB4TunnelPort handle is really an Object of either type).
 */
#define TYPE_USB4_TUNNEL_TARGET "usb4-tunnel-target"
typedef struct USB4TunnelSlot USB4TunnelSlot;
typedef struct USB4TunnelTargetClass {
    InterfaceClass parent_class;
    USB4TunnelSlot *(*get_slot)(Object *obj);
} USB4TunnelTargetClass;
DECLARE_CLASS_CHECKERS(USB4TunnelTargetClass, USB4_TUNNEL_TARGET,
                       TYPE_USB4_TUNNEL_TARGET)

typedef enum USB4EndpointState {
    EP_NONE = 0,    /* slot empty */
    EP_LIVE,        /* present, tunnel up */
    EP_DOOMED,      /* gate closed by a down transition, not quiesced */
    EP_QUIESCED,    /* reset and drained; past the guest-memory cutoff */
    EP_EJECTING,    /* orderly removal requested, waiting for the guest */
} USB4EndpointState;

/*
 * Test harness override of the access gate (docs/HARNESS.md), on top of
 * the tunnel and slot state. Neither mode starts stages 2-4: the
 * endpoint is not reset, quiesced or removed.
 */
typedef enum USB4HarnessGate {
    USB4_HGATE_NONE = 0,    /* no override */
    USB4_HGATE_CLOSED,      /* the whole gate closed (as stage 1) */
    USB4_HGATE_READS_FAIL,  /* MMIO, config and INTx gated, DMA open */
} USB4HarnessGate;

typedef struct USB4Harness USB4Harness;

/* Index into USB4TunnelSlot.gate_ones[]. */
enum {
    USB4_TS_ONES_MEM,
    USB4_TS_ONES_PREF_MEM,
    USB4_TS_ONES_IO,
    USB4_TS_ONES_VGA_MEM,
    USB4_TS_ONES_VGA_IO_LO,
    USB4_TS_ONES_VGA_IO_HI,
    USB4_TS_ONES_NUM,
};

typedef struct USB4TunnelSlotOps {
    /* devfn of the endpoint on the secondary bus */
    int ep_devfn;
    /* The bridge can host a dock (PCIe switch); PCIe ports only. */
    bool dock_capable;
    /* Remove ts->ep without asking the guest; must end in unplugged(). */
    void (*surprise_remove)(USB4TunnelSlot *ts);
    /* Ask the guest to eject ts->ep (may complete synchronously). */
    void (*request_eject)(USB4TunnelSlot *ts, Error **errp);
    /* After a successful insertion. */
    void (*after_insert)(USB4TunnelSlot *ts, bool cold);
    /* Optional: the bridge's own slot state keeps the gate closed. */
    bool (*slot_blocks_access)(USB4TunnelSlot *ts);
    /* Optional: extra machine-done work. */
    void (*machine_done)(USB4TunnelSlot *ts);
    /* Optional: apply the guest's slot power to the devices below. */
    void (*apply_power)(USB4TunnelSlot *ts);
    /* Optional: after apply_power() and the gate update. */
    void (*power_done)(USB4TunnelSlot *ts);
    /*
     * Optional: the bridge is the power domain of a controller
     * (usb4_tunnel_port_power_domain()) and handles the power change
     * itself, gating with usb4_tunnel_slot_domain_gate() (root-bus
     * usb4-tunnel-bridge: ARCHITECTURE.md 4.4a).
     */
    void (*domain_power)(USB4TunnelSlot *ts, bool powered);
    /*
     * Optional: report the link behind the occupied slot down or back up
     * for a link retrain (PCIe: Data Link Layer Link Active and DLLSC).
     */
    void (*link_change)(USB4TunnelSlot *ts, bool up);
} USB4TunnelSlotOps;

struct USB4TunnelSlot {
    PCIDevice *bridge;
    const USB4TunnelSlotOps *ops;

    /* properties (owned by the device, defined with these fields) */
    char *nvme_drive;           /* used when the tunnel has no device */
    char *nvme_serial;
    char *nvme_namespaces;      /* "nsid:drive[;...]": nvme-ns children */
    uint32_t nvme_nn;           /* nvme x-nn (0: default) */
    bool force_tunnel;          /* tunnel up from machine start */
    bool hold_deferred;         /* test hook: hold stages 2-4 */
    uint32_t eject_timeout_ms;
    uint32_t settle_ms;
    bool orderly_admin_down;
    /*
     * link-retrain: a CM taking the tunnel down and building it again to
     * the same router, never unplugged in between (the same attachment
     * life), keeps the endpoint (ARCHITECTURE.md 4.4, "Link retrain").
     */
    bool link_retrain;

    /* access gate */
    MemoryRegion gate_root;
    MemoryRegion gate_alias;
    AddressSpace gate_as;
    /*
     * Master-abort stand-ins for the forwarding windows (mem, prefetchable
     * mem, I/O, VGA mem, VGA I/O lo/hi) on the primary bus: enabled only
     * while the gate is closed, reads return all-ones, writes are dropped.
     */
    MemoryRegion gate_ones[USB4_TS_ONES_NUM];
    bool tunnel_closed;         /* closed by the tunnel state */
    bool gate_closed;           /* effective: tunnel or slot state */
    bool dma_closed;            /* gate_alias disabled */
    USB4HarnessGate hgate;      /* test harness override */
    USB4Harness *harness;       /* test harness state, or NULL */

    /* tunnel state as last reported */
    bool tunnel_up;
    USB4TunnelReason reason;
    char *up_drive;             /* endpoint parameters for the next insert */
    char *up_serial;
    char *up_nvme_model;
    char *up_nvme_firmware;
    OnOffAuto up_nvme_use_intel_id;
    char *up_namespaces;
    uint32_t up_nn;
    char *up_pcie_slot[2];
    bool up_dock;               /* insert a dock, not a single NVMe */
    bool up_dock_nvme_hotplug;
    bool up_nvme_disconnected;
    bool up_asm2464;            /* the ASM2464's switch, then the NVMe */
    char *up_nic_netdev;
    char *up_usb_drive;
    /*
     * Daisy chain: the device's downstream USB4 ports, each a hot-plug
     * downstream port (usb4-tunnel-dsp) of the switch the tunnel brings
     * up, and the device's QOM path they report to.
     */
    unsigned up_ndfp;
    char *up_dev_path;
    uint64_t up_life;           /* usb4_device_router_life() at the up */
    bool up_fabric;             /* the up came from the fabric, with a router */
    /* Tunnel bridges above this one (0 for a root port). */
    unsigned depth;
    unsigned power_retries;     /* hot insert not yet powered by guest */

    /* endpoint lifecycle */
    PCIDevice *ep;
    GPtrArray *ns_devs;         /* nvme-ns children of the endpoint */
    GPtrArray *ns_dead;         /* ... of a removed one, to release */
    USB4EndpointState ep_state;
    uint64_t ep_gen;
    uint64_t next_gen;
    bool dismissed;             /* guest/user removed it while up */
    /*
     * Link retrain: the router behind the endpoint (QOM path) and its
     * attachment life when the endpoint was inserted for it (0: not
     * inserted for a fabric tunnel), and whether the endpoint is held
     * across a down transition for that router's tunnel to come back.
     */
    char *ep_dev_path;
    uint64_t ep_life;
    bool retrain;
    bool retrain_held;          /* "retrain-held" reported */
    bool awaiting_ack;          /* slot went empty, guest has not acked */
    int64_t empty_since_ms;
    bool machine_ready;

    QEMUBH *bh;
    QEMUTimer *eject_timer;
    uint64_t eject_timer_gen;
    bool eject_expired;         /* eject timer fired for eject_timer_gen */
    /* Guest slot commands whose device side effects wait for the BH */
    bool guest_unplug;          /* slot turned off: remove the occupant */
    uint64_t guest_unplug_gen;
    /*
     * The removal in progress is the guest's power-off of a present
     * endpoint: the card stays present (unpowered), so it is not
     * dismissed and a replacement is presented again (gated by the
     * persisted slot power until the guest powers the slot on).
     */
    bool guest_off_removal;
    bool power_pending;         /* slot power changed: apply_power() */
    QEMUTimer *settle_timer;
    QEMUTimer *retry_timer;     /* realtime: insert retry */
    unsigned insert_retries;
    Notifier machine_done;
    /* The bridge is resetting its power domain (a controller power-up). */
    bool power_cycling;
};

/* Call from the bridge's realize, after the parent realize. */
bool usb4_tunnel_slot_realize(USB4TunnelSlot *ts, PCIDevice *bridge,
                              const USB4TunnelSlotOps *ops, Error **errp);
/* From every gated bridge type's unrealize/exit, before the parent's. */
void usb4_tunnel_slot_unrealize(USB4TunnelSlot *ts);
/* From every gated bridge type's instance_finalize. */
void usb4_tunnel_slot_finalize(USB4TunnelSlot *ts);

/*
 * usb4-tunnel-port.c: slot mechanics of a PCIe bridge with a native
 * hot-plug slot, shared by usb4-tunnel-port and usb4-tunnel-dsp.
 */
void usb4_pcie_slot_surprise_remove(USB4TunnelSlot *ts);
void usb4_pcie_slot_request_eject(USB4TunnelSlot *ts, Error **errp);
void usb4_pcie_slot_after_insert(USB4TunnelSlot *ts, bool cold);
void usb4_pcie_slot_apply_power(USB4TunnelSlot *ts);
void usb4_pcie_slot_power_done(USB4TunnelSlot *ts);
void usb4_pcie_slot_link_change(USB4TunnelSlot *ts, bool up);
/* Defer the device side effects of Slot Control writes (after realize). */
void usb4_pcie_slot_defer_init(USB4TunnelSlot *ts);
/* After a guest config write; @old_*: Slot Control/Status before it. */
void usb4_pcie_slot_config_written(USB4TunnelSlot *ts, uint32_t addr,
                                   uint32_t val, int len, uint16_t old_ctl,
                                   uint16_t old_sta);

#define TYPE_USB4_TUNNEL_DSP "usb4-tunnel-dsp"

void usb4_tunnel_slot_set_state(USB4TunnelSlot *ts, USB4Device *dev,
                                USB4TunnelState st, USB4TunnelReason why);
/* Re-evaluate the effective gate (tunnel state and slot state). */
void usb4_tunnel_slot_update_gate(USB4TunnelSlot *ts);
/*
 * Re-disable forwarding windows and re-place their all-ones stand-ins
 * while gated (remove the stand-ins while open); call inside a
 * transaction after any guest write to the bridge's config space.
 */
void usb4_tunnel_slot_apply_window_gate(USB4TunnelSlot *ts);
/* Call from the hot-plug handler's unplug, after the parent's. */
void usb4_tunnel_slot_unplugged(USB4TunnelSlot *ts, DeviceState *dev,
                                bool was_ours);
bool usb4_tunnel_slot_is_endpoint(USB4TunnelSlot *ts, DeviceState *dev);
/* The guest acknowledged the empty slot (cleared its presence event). */
void usb4_tunnel_slot_empty_acked(USB4TunnelSlot *ts);
/*
 * From a guest slot command (config/MMIO write): the slot was turned off
 * with the occupant present, or its power changed. Gate now, act later.
 */
void usb4_tunnel_slot_guest_unplug(USB4TunnelSlot *ts);
void usb4_tunnel_slot_guest_power(USB4TunnelSlot *ts);
const char *usb4_tunnel_slot_name(USB4TunnelSlot *ts);
/*
 * What the slot's next (or current) endpoint presents: every parameter
 * the insertion builds it from. Caller frees.
 */
char *usb4_tunnel_slot_identity(USB4TunnelSlot *ts);
/* Close or open the gate as the tunnel state would (stage 1 only). */
void usb4_tunnel_slot_domain_gate(USB4TunnelSlot *ts, bool closed);
/*
 * usb4-tunnel-bridge.c: a tunnel slot inserted @ep; in a tree that came
 * back with root-hotplug=restore, give it the configuration of the
 * function that stood there when the tree left (ARCHITECTURE.md 4.4a).
 */
void usb4_tunnel_bridge_restore_inserted(PCIDevice *ep);
/* QMP USB4_TUNNEL_ENDPOINT for this bridge. */
void usb4_tunnel_slot_event(USB4TunnelSlot *ts, uint64_t gen,
                            const char *stage);
/* The slot of a tunnel target object, or NULL. */
USB4TunnelSlot *usb4_tunnel_slot_from_object(Object *obj);
/* Schedule the slot's bottom half (no-op once unrealized). */
void usb4_tunnel_slot_schedule(USB4TunnelSlot *ts);
/*
 * Take the lifecycle serialization of every tunnel slot (no slot's
 * quiesce, removal or insertion runs until _end(); their bottom halves
 * are parked) around a step that drains block I/O outside a slot bottom
 * half. False if a lifecycle step is already running or @ts is gone.
 * _end() drops the bridge reference _begin() took: it may finalize @ts.
 */
bool usb4_tunnel_slot_lifecycle_begin(USB4TunnelSlot *ts);
void usb4_tunnel_slot_lifecycle_end(USB4TunnelSlot *ts);
/* Harness gate override; synchronous like stage 1 (docs/HARNESS.md). */
void usb4_tunnel_slot_set_harness_gate(USB4TunnelSlot *ts,
                                       USB4HarnessGate mode);

/* QOM property helpers for the "tunnel", "x-hold-deferred", "endpoint"
 * properties. */
char *usb4_tunnel_slot_get_tunnel(USB4TunnelSlot *ts);
void usb4_tunnel_slot_set_tunnel(USB4TunnelSlot *ts, const char *value,
                                 Error **errp);
void usb4_tunnel_slot_set_hold(USB4TunnelSlot *ts, bool hold);
char *usb4_tunnel_slot_get_endpoint(USB4TunnelSlot *ts);
/*
 * Registers the three properties on a class implementing the interface,
 * the reset exit phase that rebuilds the windows, and the vmstate that
 * blocks migration. Call last in class_init (after any legacy reset).
 */
void usb4_tunnel_slot_class_init(ObjectClass *klass);

#endif
