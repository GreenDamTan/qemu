#include "qemu/osdep.h"
#include "hw/acpi/pcihp.h"
#include "migration/vmstate.h"
#include "qapi/error.h"

const VMStateDescription vmstate_acpi_pcihp_pci_status;

void acpi_pcihp_init(Object *owner, AcpiPciHpState *s,
                     MemoryRegion *address_space_io, uint16_t io_base)
{
}

void acpi_pcihp_device_plug_cb(HotplugHandler *hotplug_dev, AcpiPciHpState *s,
                               DeviceState *dev, Error **errp)
{
}

void acpi_pcihp_device_pre_plug_cb(HotplugHandler *hotplug_dev,
                                   DeviceState *dev, Error **errp)
{
}

void acpi_pcihp_device_unplug_cb(HotplugHandler *hotplug_dev, AcpiPciHpState *s,
                                 DeviceState *dev, Error **errp)
{
}

void acpi_pcihp_device_unplug_request_cb(HotplugHandler *hotplug_dev,
                                         AcpiPciHpState *s, DeviceState *dev,
                                         Error **errp)
{
}

void acpi_pcihp_reset(AcpiPciHpState *s)
{
}

bool acpi_pcihp_is_hotpluggable_bus(AcpiPciHpState *s, BusState *bus)
{
    return true;
}

bool acpi_pcihp_slot_owner_notify(PCIDevice *dev, uint32_t event,
                                  Error **errp)
{
    error_setg(errp, "ACPI PCI hot-plug is not available");
    return false;
}

bool acpi_pcihp_slot_owner_has_hotplug(PCIDevice *dev)
{
    return false;
}
