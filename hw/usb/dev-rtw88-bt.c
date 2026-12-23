/* SPDX-License-Identifier: GPL-2.0-or-later */
/* USB HCI companion for virtual RTW88 combo cards. */
#include "qemu/osdep.h"
#include "hw/usb/usb.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "desc.h"

#define TYPE_RTW_BT "rtw88-bt"
OBJECT_DECLARE_SIMPLE_TYPE(RtwBT, RTW_BT)

struct RtwBT {
    USBDevice parent_obj;
    USBDesc desc;
    char *chip;
    uint64_t address;
    uint8_t name[248], class[3], scan;
    uint8_t adv[32], scan_rsp[32];
    bool advertising;
    QEMUTimer *timer;
    GQueue events;
};

static const USBDescStrings strings = {
    [1] = "Realtek", [2] = "Bluetooth Radio", [3] = "RTW88-BT",
};

static const USBDescDevice high = {
    .bcdUSB = 0x200, .bDeviceClass = 0xe0,
    .bDeviceSubClass = 1, .bDeviceProtocol = 1,
    .bMaxPacketSize0 = 64, .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {{
        .bNumInterfaces = 1, .bConfigurationValue = 1,
        .bmAttributes = 0x80, .bMaxPower = 50, .nif = 1,
        .ifs = (USBDescIface[]) {{
            .bNumEndpoints = 3, .bInterfaceClass = 0xe0,
            .bInterfaceSubClass = 1, .bInterfaceProtocol = 1,
            .eps = (USBDescEndpoint[]) {
                { .bEndpointAddress = 0x81, .bmAttributes = 3,
                  .wMaxPacketSize = 64, .bInterval = 4 },
                { .bEndpointAddress = 0x82, .bmAttributes = 2,
                  .wMaxPacketSize = 512 },
                { .bEndpointAddress = 2, .bmAttributes = 2,
                  .wMaxPacketSize = 512 },
            }
        } }
    } }
};

static void event(RtwBT *s, uint8_t code, const uint8_t *data, unsigned len)
{
    if (s->events.length < 64 && len <= 255) {
        GByteArray *msg = g_byte_array_sized_new(len + 2);
        uint8_t hdr[] = { code, len };
        g_byte_array_append(msg, hdr, sizeof(hdr));
        g_byte_array_append(msg, data, len);
        g_queue_push_tail(&s->events, msg);
        usb_wakeup(usb_ep_get(USB_DEVICE(s), USB_TOKEN_IN, 1), 0);
    }
}

static void bt_reset(USBDevice *dev)
{
    RtwBT *s = RTW_BT(dev);
    g_queue_clear_full(&s->events, (GDestroyNotify)g_byte_array_unref);
    timer_del(s->timer);
    s->scan = 0;
    s->advertising = false;
    memset(s->adv, 0, sizeof(s->adv));
    memset(s->scan_rsp, 0, sizeof(s->scan_rsp));
}

static void command(RtwBT *s, uint16_t op, const uint8_t *p, int len)
{
    uint8_t cc[255] = { 1, op, op >> 8, 0 };
    uint8_t *r = cc + 4;
    unsigned n = 0;
    bool discover = false;

    switch (op) {
    case 0xfc61: /* Realtek read register */
        n = 2;
        break;
    case 0x0c12:
        n = 2;
        break;
    case 0x0c03:
        bt_reset(USB_DEVICE(s));
        break;
    case 0x1001: /* HCI and LMP versions */
        r[0] = r[3] = 8;
        stw_le_p(r + 1, 1);
        stw_le_p(r + 4, 93);
        stw_le_p(r + 6, 0x0001);
        n = 8;
        break;
    case 0x1002: /* supported commands */
        r[5] = 0xc0;
        r[6] = 0x80;
        r[7] = 3;
        r[14] = 0xb8;
        r[15] = 2;
        r[25] = 0xf7;
        r[26] = 0x0f;
        n = 64;
        break;
    case 0x1003:
        r[0] = 0x23;
        r[4] = 0x40;
        r[6] = 2;
        n = 8;
        break;
    case 0x1005:
        stw_le_p(r, 1021);
        stw_le_p(r + 3, 8);
        n = 7;
        break;
    case 0x1009:
        stq_le_p(r, s->address);
        n = 6;
        break;
    case 0x0c14:
        memcpy(r, s->name, sizeof(s->name));
        n = sizeof(s->name);
        break;
    case 0x0c13:
        if (len == sizeof(s->name)) {
            memcpy(s->name, p, len);
        } else {
            cc[3] = 0x12;
        }
        break;
    case 0x0c23:
        memcpy(r, s->class, 3);
        n = 3;
        break;
    case 0x0c24:
        if (len == 3) {
            memcpy(s->class, p, len);
        } else {
            cc[3] = 0x12;
        }
        break;
    case 0x0c19:
        r[0] = s->scan;
        n = 1;
        break;
    case 0x0c1a:
        s->scan = len ? p[0] : 0;
        break;
    case 0x2002: /* LE buffer size */
        stw_le_p(r, 251);
        r[2] = 8;
        n = 3;
        break;
    case 0x2003:
        n = 8;
        break;
    case 0x0c38:
        r[0] = 1;
        n = 1;
        break;
    case 0x0c39:
        r[0] = 1;
        r[1] = 0x33;
        r[2] = 0x8b;
        r[3] = 0x9e;
        n = 4;
        break;
    case 0x0c1b:
        stw_le_p(r, 0x800);
        stw_le_p(r + 2, 0x12);
        n = 4;
        break;
    case 0x0c25:
    case 0x0c42:
    case 0x0c44:
    case 0x0c55:
    case 0x2007:
    case 0x200f:
        n = 1;
        break;
    case 0x201c:
        memset(r, 0xff, 5);
        n = 8;
        break;
    case 0x2008:
    case 0x2009:
        if (len != 32 || *p > 31) {
            cc[3] = 0x12;
        } else {
            memcpy(op == 0x2008 ? s->adv : s->scan_rsp, p, len);
        }
        break;
    case 0x200a:
        s->advertising = len && *p;
        break;
    case 0x200c:
        discover = len && *p;
        break;
    case 0x0401: {
        uint8_t status[] = { 0, 1, 1, 4 };
        uint8_t done = 0;
        event(s, 0x0f, status, sizeof(status));
        event(s, 1, &done, 1);
        return;
    }
    case 0x0402:
    case 0x0c01:
    case 0x0c05:
    case 0x0c16:
    case 0x0c18:
    case 0x0c1c:
    case 0x0c6d:
    case 0x0c45:
    case 0x2001:
    case 0x2005:
    case 0x2006:
    case 0x200b:
    case 0x2010:
        break;
    default:
        cc[3] = 1; /* unknown command */
        break;
    }
    event(s, 0x0e, cc, n + 4);
    if (op == 0x200c) {
        if (discover) {
            timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 150);
        } else {
            timer_del(s->timer);
        }
    }
}

static void advertise(void *opaque)
{
    RtwBT *s = opaque;
    uint8_t report[] = { 2, 1, 3, 0, 1, 0, 0, 0x11, 0x88, 2, 15,
        2, 1, 6, 11, 9, 'R', 'T', 'W', ' ', 'S', 'e', 'n', 's', 'o', 'r', 0xd8
    };
    event(s, 0x3e, report, sizeof(report));
    timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 500);
}

static void control(USBDevice *dev, USBPacket *pkt, int req, int value,
                    int index, int length, uint8_t *data)
{
    if (usb_desc_handle_control(dev, pkt, req, value, index, length,
                                data) >= 0) {
        return;
    }
    if (req != 0x2000 || length < 3 || data[2] != length - 3) {
        pkt->status = USB_RET_STALL;
        return;
    }
    command(RTW_BT(dev), lduw_le_p(data), data + 3, length - 3);
    pkt->actual_length = length;
}

static void transfer(USBDevice *dev, USBPacket *pkt)
{
    RtwBT *s = RTW_BT(dev);
    GByteArray *msg = g_queue_peek_head(&s->events);
    if (pkt->pid != USB_TOKEN_IN || pkt->ep->nr != 1 || !msg) {
        pkt->status = USB_RET_NAK;
        return;
    }
    unsigned n = MIN(msg->len, pkt->iov.size);
    usb_packet_copy(pkt, msg->data, n);
    g_byte_array_remove_range(msg, 0, n);
    if (!msg->len) {
        g_byte_array_unref(g_queue_pop_head(&s->events));
    }
}

static void realize(USBDevice *dev, Error **errp)
{
    RtwBT *s = RTW_BT(dev);
    if (!s->chip ||
        !g_regex_match_simple("^8[0-9]{3}[abcd][esu]$", s->chip, 0, 0)) {
        error_setg(errp, "Expected a Realtek chip name");
        return;
    }
    snprintf((char *)s->name, sizeof(s->name), "RTL%s Bluetooth", s->chip);
    s->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, advertise, s);
    s->desc = (USBDesc) {
        .id = { 0xbda, 0xb00c, 0x200, 1, 2, 3 },
        .high = &high, .str = strings,
    };
    dev->usb_desc = &s->desc;
    usb_desc_create_serial(dev);
    usb_desc_init(dev);
}

static const Property props[] = {
    DEFINE_PROP_STRING("chip", RtwBT, chip),
    DEFINE_PROP_UINT64("address", RtwBT, address, 0x028800000001),
};

static const VMStateDescription vmstate = {
    .name = TYPE_RTW_BT, .unmigratable = true,
};

static void unrealize(USBDevice *dev)
{
    bt_reset(dev);
    timer_free(RTW_BT(dev)->timer);
}

static void class_init(ObjectClass *klass, const void *data)
{
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);
    uc->product_desc = "Realtek Bluetooth Radio";
    uc->realize = realize;
    uc->unrealize = unrealize;
    uc->handle_reset = bt_reset;
    uc->handle_control = control;
    uc->handle_data = transfer;
    uc->handle_attach = usb_desc_attach;
    dc->vmsd = &vmstate;
    device_class_set_props(dc, props);
}

static const TypeInfo bt_type = {
    .name = TYPE_RTW_BT, .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(RtwBT), .class_init = class_init,
};

static void register_bt(void)
{
    type_register_static(&bt_type);
}
type_init(register_bt)
