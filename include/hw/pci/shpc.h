#ifndef SHPC_H
#define SHPC_H

#include "system/memory.h"
#include "hw/core/hotplug.h"
#include "hw/pci/pci_device.h"
#include "migration/vmstate.h"

/* Slot states (SHPC 1.0 slot status / command encoding) */
#define SHPC_STATE_NO       0x0
#define SHPC_STATE_PWRONLY  0x1
#define SHPC_STATE_ENABLED  0x2
#define SHPC_STATE_DISABLED 0x3

/*
 * Optional observer of guest SHPC activity, for bridge subclasses that
 * enforce slot state themselves. slot is the SHPC slot index (0-based).
 */
typedef struct SHPCObserver {
    /* A guest slot command for @slot; @state may be SHPC_STATE_NO. */
    void (*slot_command)(PCIDevice *d, int slot, uint8_t state);
    /* After every guest write to the SHPC working register set. */
    void (*post_write)(PCIDevice *d);
    /*
     * Optional: a guest slot command turned @slot off (Disabled, power
     * indicator off). Return true to take over removing its devices,
     * e.g. from a bottom half; slot status and events are still updated.
     */
    bool (*defer_free)(PCIDevice *d, int slot);
} SHPCObserver;

struct SHPCDevice {
    /* Capability offset in device's config space */
    int cap;

    /* # of hot-pluggable slots */
    int nslots;

    /* SHPC WRS: working register set */
    uint8_t *config;

    /* Used to enable checks on load. Note that writable bits are
     * never checked even if set in cmask. */
    uint8_t *cmask;

    /* Used to implement R/W bytes */
    uint8_t *wmask;

    /* Used to implement RW1C(Write 1 to Clear) bytes */
    uint8_t *w1cmask;

    /* MMIO for the SHPC BAR */
    MemoryRegion mmio;

    /* Bus controlled by this SHPC */
    PCIBus *sec_bus;

    /* MSI already requested for this event */
    int msi_requested;

    /* Optional observer, see SHPCObserver */
    const SHPCObserver *observer;
};

void shpc_reset(PCIDevice *d);
int shpc_bar_size(PCIDevice *dev);
int shpc_init(PCIDevice *dev, PCIBus *sec_bus, MemoryRegion *bar,
              unsigned off, Error **errp);
void shpc_cleanup(PCIDevice *dev, MemoryRegion *bar);
void shpc_free(PCIDevice *dev);
void shpc_cap_write_config(PCIDevice *d, uint32_t addr, uint32_t val, int len);


/* Slot accessors for bridge subclasses; @slot is the SHPC slot index. */
int shpc_slot_index(PCIDevice *dev, PCIDevice *child);
uint8_t shpc_slot_state(PCIDevice *dev, int slot);
void shpc_slot_set_state(PCIDevice *dev, int slot, uint8_t state);
uint8_t shpc_slot_event_latch(PCIDevice *dev, int slot);
/* Remove the devices in @slot without asking the guest (surprise). */
void shpc_surprise_remove(PCIDevice *dev, int slot);

/*
 * What the guest programmed into the controller: each slot's state and
 * power and attention indicators, the slot event masks and the
 * controller's interrupt and SERR masks. Presence, latched events and
 * command status are not part of it. For platform firmware that puts
 * this back after the controller was power-cycled (usb4-emu).
 */
#define SHPC_GUEST_SLOTS 31
typedef struct SHPCGuestState {
    int nslots;
    uint8_t slot_ctl[SHPC_GUEST_SLOTS];
    uint8_t slot_mask[SHPC_GUEST_SLOTS];
    uint8_t serr_int_mask;
} SHPCGuestState;
void shpc_save_guest_state(PCIDevice *dev, SHPCGuestState *st);
/* Restores @st and updates the interrupt; does not free devices. */
void shpc_restore_guest_state(PCIDevice *dev, const SHPCGuestState *st);

void shpc_device_plug_cb(HotplugHandler *hotplug_dev, DeviceState *dev,
                         Error **errp);
void shpc_device_unplug_cb(HotplugHandler *hotplug_dev, DeviceState *dev,
                           Error **errp);
void shpc_device_unplug_request_cb(HotplugHandler *hotplug_dev,
                                   DeviceState *dev, Error **errp);

extern const VMStateInfo shpc_vmstate_info;
#define SHPC_VMSTATE(_field, _type,  _test) \
    VMSTATE_BUFFER_UNSAFE_INFO_TEST(_field, _type, _test, 0, \
                                    shpc_vmstate_info, 0)

static inline bool shpc_present(const PCIDevice *dev)
{
    return dev->cap_present & QEMU_PCI_CAP_SHPC;
}

#endif
