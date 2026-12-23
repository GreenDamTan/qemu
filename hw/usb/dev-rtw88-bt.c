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
#include "hw/net/rtw88-group.h"
#include "qobject/qjson.h"
#include "qobject/qlist.h"
#include "qobject/qdict.h"

#define TYPE_RTW_BT "rtw88-bt"
OBJECT_DECLARE_SIMPLE_TYPE(RtwBT, RTW_BT)

struct RtwBT {
    USBDevice parent_obj;
    USBDesc desc;
    char *chip;
    uint64_t address;
    uint8_t name[248], class[3], scan;
    uint8_t adv[32], scan_rsp[32];
    bool changed, advertising, scanning, connected, random;
    RtwGroup peers;
    uint8_t adv_type, history[64][43];
    bool local[64];
    uint64_t seq, random_addr;
    int64_t when[64];
    QEMUTimer *timer;
    uint8_t battery;
    int32_t temperature;
    bool notify[2];
    GQueue events, acl;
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
    g_queue_clear_full(&s->acl, (GDestroyNotify)g_byte_array_unref);
    timer_del(s->timer);
    s->scan = 0;
    s->advertising = s->scanning = s->connected = s->random = false;
    s->adv_type = 0;
    memset(s->adv, 0, sizeof(s->adv));
    memset(s->scan_rsp, 0, sizeof(s->scan_rsp));
}

static void command(RtwBT *s, uint16_t op, const uint8_t *p, int len)
{
    uint8_t cc[255] = { 1, op, op >> 8, 0 };
    uint8_t *r = cc + 4;
    unsigned n = 0;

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
    case 0x200d: {
        uint8_t status[] = { 0, 1, 13, 32 };
        uint8_t done[] = { 1, 0, 1, 0, 0, 0, 1, 0, 0, 0x11, 0x88, 2,
                           24, 0, 0, 0, 0xf4, 1, 0 };
        if (len != 25 || s->connected) {
            status[0] = 0x12;
        } else if (memcmp(done + 5, p + 5, 7)) {
            done[1] = 0x3e;
        } else {
            s->connected = true;
            memset(s->notify, 0, sizeof(s->notify));
        }
        event(s, 0x0f, status, sizeof(status));
        if (!status[0]) {
            event(s, 0x3e, done, sizeof(done));
        }
        return;
    }
    case 0x2016:
    case 0x0406: {
        uint8_t status[] = { 0, 1, op, op >> 8 };
        uint8_t features[12] = { 4, 0, 1, 0 };
        uint8_t disc[] = { 0, 1, 0, 0x16 };
        if (!s->connected || len < 2 || lduw_le_p(p) != 1) {
            status[0] = 2;
        }
        event(s, 0x0f, status, sizeof(status));
        if (!status[0]) {
            if (op == 0x0406) {
                s->connected = false;
                event(s, 5, disc, sizeof(disc));
            } else {
                event(s, 0x3e, features, sizeof(features));
            }
        }
        return;
    }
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
    case 0x2005:
        if (len != 6) {
            cc[3] = 0x12;
        } else {
            s->random_addr = ldl_le_p(p) | (uint64_t)lduw_le_p(p + 4) << 32;
        }
        break;
    case 0x2006:
        if (len != 15 || p[4] > 4) {
            cc[3] = 0x12;
        } else {
            s->adv_type = p[4] == 4 ? 1 : p[4];
            s->random = p[5] & 1;
        }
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
        s->scanning = len && *p;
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
    case 0x200b:
    case 0x2010:
        break;
    default:
        cc[3] = 1; /* unknown command */
        break;
    }
    event(s, 0x0e, cc, n + 4);
    if (op >= 0x2005 && op <= 0x200a) {
        s->changed = true;
    }
    if (op == 0x200c || op == 0x200a) {
        if (s->scanning || s->advertising) {
            timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 150);
        } else {
            timer_del(s->timer);
        }
    }
}

static void remember(RtwBT *s, const uint8_t *report, bool local)
{
    size_t len = report[10];
    unsigned slot = s->seq % 64;
    if (s->seq && s->local[(s->seq - 1) % 64] == local &&
        !memcmp(s->history[(s->seq - 1) % 64], report, len + 12)) {
        return;
    }
    s->local[slot] = local;
    memcpy(s->history[slot], report, len + 12);
    s->when[slot] = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    s->seq++;
}

static char *history(Object *obj, Error **errp)
{
    RtwBT *s = RTW_BT(obj);
    QList *list = qlist_new();
    for (uint64_t n = s->seq; n && n + 64 > s->seq; n--) {
        unsigned i = (n - 1) % 64;
        uint8_t *p = s->history[i];
        QDict *row = qdict_new();
        char raw[63] = { 0 };
        char addr[18];

        snprintf(addr, sizeof(addr), "%02X:%02X:%02X:%02X:%02X:%02X",
                 p[9], p[8], p[7], p[6], p[5], p[4]);
        qdict_put_str(row, "address", addr);
        qdict_put_int(row, "seq", n);
        qdict_put_int(row, "ms", s->when[i]);
        qdict_put_int(row, "type", p[2]);
        qdict_put_bool(row, "local", s->local[i]);
        for (unsigned j = 0; j < p[10]; j++) {
            snprintf(raw + j * 2, 3, "%02x", p[11 + j]);
        }
        qdict_put_str(row, "raw", raw);
        for (unsigned j = 11; j <= 10 + p[10] && p[j] &&
             j + p[j] <= 10 + p[10]; j += p[j] + 1) {
            if (p[j + 1] == 8 || p[j + 1] == 9) {
                g_autofree char *name =
                    g_utf8_make_valid((char *)p + j + 2, p[j] - 1);
                qdict_put_str(row, "name", name);
            } else if (p[j] >= 3 && p[j + 1] == 0xff) {
                qdict_put_int(row, "company", lduw_le_p(p + j + 2));
            } else if (p[j] >= 3 && (p[j + 1] == 2 || p[j + 1] == 3)) {
                qdict_put_int(row, "uuid", lduw_le_p(p + j + 2));
            }
        }
        qlist_append(list, row);
    }
    GString *result = qobject_to_json(QOBJECT(list));
    qobject_unref(list);
    return g_string_free(result, false);
}

static void receive_adv(void *opaque)
{
    RtwBT *s = opaque;
    uint8_t report[43];
    ssize_t n = group_read(&s->peers, report, sizeof(report));
    if (s->scanning && n >= 12 && report[0] == 2 && report[1] == 1 &&
        n == 12 + report[10]) {
        remember(s, report, false);
        event(s, 0x3e, report, n);
    }
}

static void advertise(void *opaque)
{
    RtwBT *s = opaque;
    if (s->scanning && !s->connected) {
        uint8_t sensor[] = { 2, 1, 0, 0, 1, 0, 0, 0x11, 0x88, 2, 21,
            2, 1, 6, 5, 3, 0x0f, 0x18, 0x1a, 0x18,
            11, 9, 'R', 'T', 'W', ' ', 'S', 'e', 'n', 's', 'o', 'r', 0xd8
        };
        event(s, 0x3e, sensor, sizeof(sensor));
    }
    if (s->advertising) {
        for (int i = 0; i < 2; i++) {
            uint8_t *data = i ? s->scan_rsp : s->adv;
            uint8_t report[43] = { 2, 1, i ? 4 : s->adv_type, s->random };
            if (!data[0] && i) {
                continue;
            }
            stq_le_p(report + 4, s->random ? s->random_addr : s->address);
            memcpy(report + 10, data, data[0] + 1);
            report[11 + data[0]] = 0xd8;
            if (s->changed) {
                remember(s, report, true);
            }
            group_send(&s->peers, report, 12 + data[0]);
        }
    }
    s->changed = false;
    if (s->scanning || s->advertising) {
        timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 300);
    }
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

static void acl_reply(RtwBT *s, const uint8_t *data, unsigned n)
{
    if (s->acl.length >= 32) {
        return;
    }
    uint8_t hdr[] = { 1, 0x20, n + 4, 0, n, 0, 4, 0 };
    GByteArray *msg = g_byte_array_sized_new(n + 8);
    g_byte_array_append(msg, hdr, 8);
    g_byte_array_append(msg, data, n);
    g_queue_push_tail(&s->acl, msg);
    usb_wakeup(usb_ep_get(USB_DEVICE(s), USB_TOKEN_IN, 2), 0);
}

static void sensor_request(RtwBT *s, uint8_t *p, unsigned n)
{
    /* GAP, Battery Service and Environmental Sensing. */
    const struct {
        uint16_t type;
        uint8_t len, data[12];
    } attr[] = {
        { 0 },
        { 0x2800, 2, { 0, 0x18 } },
        { 0x2803, 5, { 2, 3, 0, 0, 0x2a } },
        { 0x2a00, 10, "RTW Sensor" },
        { 0x2800, 2, { 15, 0x18 } },
        { 0x2803, 5, { 0x12, 6, 0, 0x19, 0x2a } },
        { 0x2a19, 1, { s->battery } },
        { 0x2902, 2, { s->notify[0], 0 } },
        { 0x2800, 2, { 26, 0x18 } },
        { 0x2803, 5, { 0x12, 10, 0, 0x6e, 0x2a } },
        { 0x2a6e, 2, { s->temperature, s->temperature >> 8 } },
        { 0x2902, 2, { s->notify[1], 0 } },
    };
    uint8_t reply[23] = { 1, *p, 0, 0, 6 };
    unsigned size = 5;
    uint16_t start = n >= 3 ? lduw_le_p(p + 1) : 0;
    uint16_t end = n >= 5 ? lduw_le_p(p + 3) : 0;

    stw_le_p(reply + 2, start);
    if (*p == 2 && n == 3) {
        reply[0] = 3;
        stw_le_p(reply + 1, 23);
        size = 3;
    } else if (*p == 0x0a && n == 3) {
        reply[4] = 1;
        if (start && start < ARRAY_SIZE(attr)) {
            reply[0] = 11;
            memcpy(reply + 1, attr[start].data, attr[start].len);
            size = attr[start].len + 1;
        }
    } else if (*p == 0x12 && n == 5) {
        reply[4] = 3;
        if ((start == 7 || start == 11) && end <= 1) {
            s->notify[start == 11] = end;
            reply[0] = 0x13;
            size = 1;
        }
    } else if ((*p == 4 && n == 5) ||
               ((*p == 8 || *p == 0x10) && (n == 7 || n == 21))) {
        reply[4] = 10;
        for (int i = MAX(1, start); i <= end && i < ARRAY_SIZE(attr); i++) {
            if (*p != 4 && (n != 7 || attr[i].type != lduw_le_p(p + 5))) {
                continue;
            }
            unsigned width = *p == 4 ? 4 : *p == 8 ? 2 + attr[i].len : 6;
            if (reply[0] == 1) {
                reply[0] = *p + 1;
                reply[1] = *p == 4 ? 1 : width;
                size = 2;
            }
            if (size + width > sizeof(reply) ||
                (*p != 4 && width != reply[1])) {
                break;
            }
            stw_le_p(reply + size, i);
            if (*p == 4) {
                stw_le_p(reply + size + 2, attr[i].type);
            } else if (*p == 8) {
                memcpy(reply + size + 2, attr[i].data, attr[i].len);
            } else {
                stw_le_p(reply + size + 2, i == 1 ? 3 : i == 4 ? 7 : 11);
                memcpy(reply + size + 4, attr[i].data, 2);
            }
            size += width;
        }
    } else if (*p & 0x40) {
        return;
    }
    acl_reply(s, reply, size);
}

static void transfer(USBDevice *dev, USBPacket *pkt)
{
    RtwBT *s = RTW_BT(dev);
    GQueue *queue = pkt->ep->nr == 1 ? &s->events : &s->acl;
    GByteArray *msg = g_queue_peek_head(queue);
    if (pkt->pid == USB_TOKEN_OUT && pkt->ep->nr == 2) {
        uint8_t buf[1025];
        unsigned len = pkt->iov.size;
        uint8_t done[] = { 1, 1, 0, 1, 0 };
        if (len > sizeof(buf)) {
            pkt->status = USB_RET_STALL;
            return;
        }
        usb_packet_copy(pkt, buf, len);
        if (len >= 9 && s->connected && (lduw_le_p(buf) & 0xfff) == 1 &&
            lduw_le_p(buf + 2) == len - 4 && lduw_le_p(buf + 4) == len - 8 &&
            lduw_le_p(buf + 6) == 4) {
            sensor_request(s, buf + 8, len - 8);
        }
        event(s, 0x13, done, sizeof(done));
        return;
    }
    if (pkt->pid != USB_TOKEN_IN || !msg) {
        pkt->status = USB_RET_NAK;
        return;
    }
    unsigned n = MIN(msg->len, pkt->iov.size);
    usb_packet_copy(pkt, msg->data, n);
    g_byte_array_remove_range(msg, 0, n);
    if (!msg->len) {
        g_byte_array_unref(g_queue_pop_head(queue));
    }
}

static char *get_sensor(Object *obj, Error **errp)
{
    RtwBT *s = RTW_BT(obj);
    return g_strdup_printf("{\"battery\":%u,\"temperature\":%d}",
                           s->battery, s->temperature);
}

static void set_sensor(Object *obj, const char *value, Error **errp)
{
    RtwBT *s = RTW_BT(obj);
    QObject *json = qobject_from_json(value, errp);
    if (!json) {
        return;
    }
    QDict *d = qobject_to(QDict, json);
    int64_t b = d ? qdict_get_try_int(d, "battery", -1) : -1;
    int64_t t = d ? qdict_get_try_int(d, "temperature", -5000) : -5000;
    qobject_unref(json);
    if (b < 0 || b > 100 || t < -4000 || t > 12500) {
        error_setg(errp, "Battery 0..100, temperature -4000..12500");
        return;
    }
    if (s->connected && s->notify[0] && b != s->battery) {
        uint8_t data[] = { 0x1b, 6, 0, b };
        acl_reply(s, data, sizeof(data));
    }
    if (s->connected && s->notify[1] && t != s->temperature) {
        uint8_t data[] = { 0x1b, 10, 0, t, t >> 8 };
        acl_reply(s, data, sizeof(data));
    }
    s->battery = b;
    s->temperature = t;
}

static void realize(USBDevice *dev, Error **errp)
{
    RtwBT *s = RTW_BT(dev);
    if (!s->chip ||
        !g_regex_match_simple("^8[0-9]{3}[abcd][esu]$", s->chip, 0, 0)) {
        error_setg(errp, "Expected a Realtek chip name");
        return;
    }
    if (!group_init(&s->peers, "bt", receive_adv, s, errp)) {
        return;
    }
    object_property_add_str(OBJECT(dev), "radio-events", history, NULL);
    snprintf((char *)s->name, sizeof(s->name), "RTL%s Bluetooth", s->chip);
    object_property_add_str(OBJECT(dev), "sensor", get_sensor, set_sensor);
    s->battery = 85;
    s->temperature = 2350;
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
    DEFINE_PROP_STRING("group", RtwBT, peers.group),
    DEFINE_PROP_STRING("chip", RtwBT, chip),
    DEFINE_PROP_UINT64("address", RtwBT, address, 0x028800000001),
};

static const VMStateDescription vmstate = {
    .name = TYPE_RTW_BT, .unmigratable = true,
};

static void unrealize(USBDevice *dev)
{
    group_close(&RTW_BT(dev)->peers);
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
