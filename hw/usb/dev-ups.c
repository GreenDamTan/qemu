/*
 * Virtual USB HID Power Device UPS
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/usb/hid.h"
#include "hw/usb/usb.h"
#include "migration/vmstate.h"
#include "desc.h"

#define TYPE_USB_UPS "usb-hid-ups"
OBJECT_DECLARE_SIMPLE_TYPE(USBUPS, USB_UPS)

enum {
    UPS_CONNECTED,
    UPS_ONLINE,
    UPS_CHARGING,
    UPS_CHARGE,
    UPS_LOAD,
    UPS_RUNTIME,
    UPS_LOW,
    UPS_STATE_FIELDS,
};

enum {
    UPS_REPORT_STATUS = 1,
    UPS_REPORT_MEASUREMENTS,
    UPS_REPORT_CAPACITY,
    UPS_REPORT_LAST = UPS_REPORT_CAPACITY,
};

enum {
    STR_MFR = 1,
    STR_MODEL,
    STR_SERIAL,
};

struct USBUPS {
    USBDevice dev;
    char *manufacturer;
    char *model;
    uint32_t state[UPS_STATE_FIELDS];
    uint8_t reports_pending;
    uint8_t idle;
};

/* Local usages are consumed separately by each Input and Feature main item. */
#define UPS_STATUS_FIELDS(main)                                              \
    0x09, 0xd0, /* AC Present */                                             \
    0x09, 0x45, /* Discharging */                                            \
    0x09, 0x44, /* Charging */                                               \
    0x09, 0x42, /* Below Remaining Capacity Limit */                         \
    0x09, 0xd1, /* Battery Present */                                        \
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x05, main, 0x02,              \
    0x95, 0x03, main, 0x03 /* Padding */

#define UPS_MEASUREMENT_FIELDS(main)                                        \
    0x09, 0x66, /* Remaining Capacity */                                     \
    0x25, 0x64, 0x75, 0x08, 0x95, 0x01, main, 0x02,                         \
    0x09, 0x68, /* Run Time to Empty (seconds) */                             \
    0x27, 0xfe, 0xff, 0x00, 0x00, 0x75, 0x10, 0x95, 0x01, main, 0x02

#define UPS_LOAD_FIELD(main)                                                 \
    0x09, 0x35, /* Percent Load */                                           \
    0x25, 0x64, 0x75, 0x08, 0x95, 0x01, main, 0x02

/* USB HID Power Device and Battery System usage tables. */
static const uint8_t ups_report_descriptor[] = {
    0x05, 0x84,       /* Usage Page (Power Device) */
    0x09, 0x04,       /* Usage (UPS) */
    0xa1, 0x01,       /* Application Collection */
    0x09, 0x24,       /* Usage (Power Summary) */
    0xa1, 0x00,       /* Physical Collection */
    0x09, 0x02,       /* Usage (Present Status) */
    0xa1, 0x02,       /* Logical Collection */
    0x85, UPS_REPORT_STATUS,
    0x05, 0x85,       /* Usage Page (Battery System) */
    UPS_STATUS_FIELDS(0x81),
    UPS_STATUS_FIELDS(0xb1),
    0xc0,
    0x85, UPS_REPORT_MEASUREMENTS,
    UPS_MEASUREMENT_FIELDS(0x81),
    UPS_MEASUREMENT_FIELDS(0xb1),
    0x85, UPS_REPORT_CAPACITY,
    0x09, 0x2c,       /* Capacity Mode */
    0x09, 0x67,       /* Full Charge Capacity */
    0x09, 0x29,       /* Remaining Capacity Limit */
    0x25, 0x64,
    0x75, 0x08,
    0x95, 0x03,
    0xb1, 0x02,
    0xc0,
    0x05, 0x84,
    0x09, 0x1c,       /* Usage (Output) */
    0xa1, 0x00,       /* Physical Collection */
    0x85, UPS_REPORT_MEASUREMENTS,
    UPS_LOAD_FIELD(0x81),
    UPS_LOAD_FIELD(0xb1),
    0xc0,
    0xc0,
};

static const USBDescStrings ups_strings = {
    [STR_MFR] = "QEMU",
    [STR_MODEL] = "Virtual USB UPS",
    [STR_SERIAL] = "1",
};

static const USBDescIface ups_iface = {
    .bNumEndpoints = 1,
    .bInterfaceClass = USB_CLASS_HID,
    .ndesc = 1,
    .descs = (USBDescOther[]) {
        {
            .data = (uint8_t[]) {
                9, USB_DT_HID, 0x11, 0x01, 0, 1, USB_DT_REPORT,
                sizeof(ups_report_descriptor), 0,
            },
        },
    },
    .eps = (USBDescEndpoint[]) {
        {
            .bEndpointAddress = USB_DIR_IN | 1,
            .bmAttributes = USB_ENDPOINT_XFER_INT,
            .wMaxPacketSize = 8,
            .bInterval = 32,
        },
    },
};

static const USBDescDevice ups_full = {
    .bcdUSB = 0x0110,
    .bMaxPacketSize0 = 8,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces = 1,
            .bConfigurationValue = 1,
            .bmAttributes = USB_CFG_ATT_ONE | USB_CFG_ATT_SELFPOWER,
            .nif = 1,
            .ifs = &ups_iface,
        },
    },
};

static const USBDesc ups_desc = {
    .id = {
        /* APC HID identity used by standard host UPS software. */
        .idVendor = 0x051d,
        .idProduct = 0x0002,
        .bcdDevice = 0x0100,
        .iManufacturer = STR_MFR,
        .iProduct = STR_MODEL,
        .iSerialNumber = STR_SERIAL,
    },
    .full = &ups_full,
    .str = ups_strings,
};

static bool ups_state_valid(const uint32_t *v)
{
    return v[UPS_CONNECTED] <= 1 && v[UPS_ONLINE] <= 1 &&
           v[UPS_CHARGING] <= v[UPS_ONLINE] && v[UPS_CHARGE] <= 100 &&
           v[UPS_LOAD] <= 100 && v[UPS_RUNTIME] <= 65534 && v[UPS_LOW] <= 100;
}

static char *ups_get_state(Object *obj, Error **errp)
{
    const uint32_t *v = USB_UPS(obj)->state;

    return g_strdup_printf("%u:%u:%u:%u:%u:%u:%u", v[UPS_CONNECTED],
                           v[UPS_ONLINE], v[UPS_CHARGING], v[UPS_CHARGE],
                           v[UPS_LOAD], v[UPS_RUNTIME], v[UPS_LOW]);
}

static void ups_set_state(Object *obj, const char *value, Error **errp)
{
    USBUPS *s = USB_UPS(obj);
    uint32_t next[UPS_STATE_FIELDS];
    const char *end;
    DeviceState *dev = DEVICE(obj);
    Error *local_err = NULL;

    for (size_t i = 0; i < UPS_STATE_FIELDS; i++) {
        char delim = i + 1 == UPS_STATE_FIELDS ? '\0' : ':';

        if (!g_ascii_isdigit(*value) ||
            qemu_strtoui(value, &end, 10, &next[i]) || *end != delim) {
            error_setg(errp, "expected connected:online:charging:charge:"
                             "load:runtime:low as decimal integers");
            return;
        }
        value = end + 1;
    }
    if (!ups_state_valid(next)) {
        error_setg(errp, "invalid UPS state");
        return;
    }
    if (!memcmp(s->state, next, sizeof(next))) {
        return;
    }
    if (qdev_is_realized(dev)) {
        if (next[UPS_CONNECTED] && !s->dev.attached) {
            usb_device_attach(&s->dev, &local_err);
            if (local_err) {
                error_propagate(errp, local_err);
                return;
            }
        } else if (!next[UPS_CONNECTED] && s->dev.attached) {
            usb_device_detach(&s->dev);
        }
    }
    memcpy(s->state, next, sizeof(next));
    s->reports_pending = (1 << UPS_REPORT_STATUS) | (1 << UPS_REPORT_MEASUREMENTS);
    if (qdev_is_realized(dev) && s->dev.attached) {
        usb_wakeup(usb_ep_get(&s->dev, USB_TOKEN_IN, 1), 0);
    }
}

static size_t ups_report(USBUPS *s, unsigned int id, uint8_t *data)
{
    const uint32_t *v = s->state;

    data[0] = id;
    switch (id) {
    case UPS_REPORT_STATUS:
        data[1] = (v[UPS_ONLINE] ? 1 : 2) | (v[UPS_CHARGING] << 2) |
                  ((v[UPS_CHARGE] <= v[UPS_LOW]) << 3) | 0x10;
        return 2;
    case UPS_REPORT_MEASUREMENTS:
        data[1] = v[UPS_CHARGE];
        stw_le_p(&data[2], v[UPS_RUNTIME]);
        data[4] = v[UPS_LOAD];
        return 5;
    case UPS_REPORT_CAPACITY:
        data[1] = 2; /* Percent of full capacity. */
        data[2] = 100;
        data[3] = v[UPS_LOW];
        return 4;
    default:
        return 0;
    }
}

static void ups_control(USBDevice *dev, USBPacket *p, int request,
                        int value, int index, int length, uint8_t *data)
{
    USBUPS *s = USB_UPS(dev);
    unsigned int id = value & 0xff;
    unsigned int type = value >> 8;
    uint8_t report[5];
    size_t len;

    if (usb_desc_handle_control(dev, p, request, value, index, length, data)
        >= 0) {
        return;
    }
    if (index != 0) {
        goto stall;
    }
    switch (request) {
    case InterfaceRequest | USB_REQ_GET_DESCRIPTOR:
        if (type != USB_DT_REPORT) {
            break;
        }
        len = MIN(length, sizeof(ups_report_descriptor));
        memcpy(data, ups_report_descriptor, len);
        p->actual_length = len;
        return;
    case HID_GET_REPORT:
        if (type != 3 && (type != 1 || id == UPS_REPORT_CAPACITY)) {
            break;
        }
        len = ups_report(s, id, report);
        if (!len) {
            break;
        }
        len = MIN(length, len);
        memcpy(data, report, len);
        p->actual_length = len;
        return;
    case HID_GET_IDLE:
        if (length) {
            data[0] = s->idle;
            p->actual_length = 1;
        }
        return;
    case HID_SET_IDLE:
        s->idle = type;
        return;
    }
stall:
    p->status = USB_RET_STALL;
}

static void ups_data(USBDevice *dev, USBPacket *p)
{
    USBUPS *s = USB_UPS(dev);
    uint8_t data[5];
    unsigned int id;
    size_t len;

    if (p->pid != USB_TOKEN_IN || p->ep->nr != 1) {
        p->status = USB_RET_STALL;
        return;
    }
    if (!s->reports_pending) {
        p->status = USB_RET_NAK;
        return;
    }
    id = s->reports_pending & (1 << UPS_REPORT_STATUS) ?
         UPS_REPORT_STATUS : UPS_REPORT_MEASUREMENTS;
    s->reports_pending &= ~(1 << id);
    len = ups_report(s, id, data);
    usb_packet_copy(p, data, MIN(p->iov.size, len));
}

static bool ups_valid_identity(const char *s)
{
    if (!s) {
        return true;
    }
    if (!*s || strlen(s) > 63) {
        return false;
    }
    for (; *s; s++) {
        if (!g_ascii_isprint(*s)) {
            return false;
        }
    }
    return true;
}

static void ups_realize(USBDevice *dev, Error **errp)
{
    USBUPS *s = USB_UPS(dev);

    if (!ups_valid_identity(s->manufacturer) || !ups_valid_identity(s->model) ||
        !ups_valid_identity(dev->serial)) {
        error_setg(errp, "UPS identity fields must be 1 to 63 printable ASCII "
                         "characters");
        return;
    }
    dev->auto_attach = s->state[UPS_CONNECTED];
    usb_desc_init(dev);
    usb_desc_set_string(dev, STR_MFR, s->manufacturer ?: ups_strings[STR_MFR]);
    usb_desc_set_string(dev, STR_MODEL, s->model ?: ups_strings[STR_MODEL]);
    usb_desc_set_string(dev, STR_SERIAL, dev->serial ?: ups_strings[STR_SERIAL]);
}

static void ups_reset(USBDevice *dev)
{
    USBUPS *s = USB_UPS(dev);

    s->idle = 0;
    s->reports_pending = (1 << UPS_REPORT_STATUS) | (1 << UPS_REPORT_MEASUREMENTS);
}

static int ups_post_load(void *opaque, int version_id)
{
    USBUPS *s = opaque;

    return ups_state_valid(s->state) &&
           s->dev.attached == s->state[UPS_CONNECTED] ? 0 : -EINVAL;
}

static const VMStateDescription ups_vmstate = {
    .name = TYPE_USB_UPS,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = ups_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_USB_DEVICE(dev, USBUPS),
        VMSTATE_UINT32_ARRAY(state, USBUPS, UPS_STATE_FIELDS),
        VMSTATE_UINT8(reports_pending, USBUPS),
        VMSTATE_UINT8(idle, USBUPS),
        VMSTATE_END_OF_LIST()
    },
};

static const Property ups_properties[] = {
    DEFINE_PROP_STRING("manufacturer", USBUPS, manufacturer),
    DEFINE_PROP_STRING("model", USBUPS, model),
};

static void ups_init(Object *obj)
{
    USBUPS *s = USB_UPS(obj);

    s->state[UPS_CONNECTED] = 1;
    s->state[UPS_ONLINE] = 1;
    s->state[UPS_CHARGE] = 100;
    s->state[UPS_LOAD] = 20;
    s->state[UPS_RUNTIME] = 3600;
    s->state[UPS_LOW] = 20;
}

static void ups_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    dc->desc = "USB HID UPS";
    dc->vmsd = &ups_vmstate;
    uc->product_desc = "Virtual USB UPS";
    uc->usb_desc = &ups_desc;
    uc->realize = ups_realize;
    uc->handle_attach = usb_desc_attach;
    uc->handle_reset = ups_reset;
    uc->handle_control = ups_control;
    uc->handle_data = ups_data;
    device_class_set_props(dc, ups_properties);
    object_class_property_add_str(klass, "state", ups_get_state, ups_set_state);
    object_class_property_set_description(
        klass, "state", "connected:online:charging:charge:load:runtime:low");
}

static const TypeInfo ups_type = {
    .name = TYPE_USB_UPS,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(USBUPS),
    .instance_init = ups_init,
    .class_init = ups_class_init,
};

static void ups_register_types(void)
{
    type_register_static(&ups_type);
}
type_init(ups_register_types)
