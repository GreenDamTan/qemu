/* SPDX-License-Identifier: GPL-2.0-or-later */
/* USB and UART HCI companions for virtual RTW88 combo cards. */
#include "qemu/osdep.h"
#include "hw/usb/usb.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "desc.h"
#include "chardev/char.h"
#include "qemu/option.h"
#include "qemu/cutils.h"
#include "qemu/guest-random.h"
#include "hw/net/rtw88-group.h"
#include "qobject/qjson.h"
#include "qobject/qlist.h"
#include "qobject/qdict.h"

#define TYPE_RTW_BT "rtw88-bt"
OBJECT_DECLARE_SIMPLE_TYPE(RtwBT, RTW_BT)

typedef struct RtwLink {
    bool up, playing, authenticated;
    unsigned stream;
    uint16_t cid[8], psm[8];
} RtwLink;

struct RtwBT {
    USBDevice parent_obj;
    USBDesc desc;
    RtwLink links[6];
    uint64_t audio_bytes;
    char *bond_id;
    uint8_t bonds[6][17];
    char *chip;
    uint64_t address;
    uint8_t name[248], class[3], scan;
    uint8_t adv[32], scan_rsp[32];
    uint16_t air_tx, air_rx;
    bool changed, advertising, scanning, connected, random;
    bool active_scan, filter_duplicates;
    bool filter_scan;
    uint8_t accept[16][7]; /* LE address type and little-endian address */
    unsigned accept_count;
    uint8_t seen[64][43];
    unsigned seen_count, seen_next;
    unsigned adv_ms;
    RtwGroup peers;
    uint8_t adv_type, history[64][43];
    bool local[64];
    uint64_t seq, random_addr;
    int64_t when[64];
    QEMUTimer *timer, *scan_timer, *uart;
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
        if (s->uart) {
            timer_mod(s->uart, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
        } else {
            usb_wakeup(usb_ep_get(USB_DEVICE(s), USB_TOKEN_IN, 1), 0);
        }
    }
}

static void bt_reset(USBDevice *dev)
{
    RtwBT *s = RTW_BT(dev);
    g_queue_clear_full(&s->events, (GDestroyNotify)g_byte_array_unref);
    g_queue_clear_full(&s->acl, (GDestroyNotify)g_byte_array_unref);
    timer_del(s->timer);
    timer_del(s->scan_timer);
    s->scan = 0;
    s->advertising = s->scanning = s->connected = s->random = false;
    s->active_scan = s->filter_duplicates = s->changed = false;
    s->seen_count = s->seen_next = 0;
    s->random_addr = 0;
    s->accept_count = 0;
    s->filter_scan = false;
    s->adv_ms = 300;
    memset(s->notify, 0, sizeof(s->notify));
    memset(s->links, 0, sizeof(s->links));
    s->adv_type = 0;
    memset(s->adv, 0, sizeof(s->adv));
    memset(s->scan_rsp, 0, sizeof(s->scan_rsp));
}

static const char *const peer_names[] = {
    NULL, "RTW Sensor", "RTW Serial", "RTW Keyboard", "RTW Mouse",
    "RTW Headphones",
};

static const uint8_t peer_classes[][3] = {
    { 0 }, { 0 }, { 0, 0x1f, 0 }, { 0x40, 5, 0 }, { 0x80, 5, 0 },
    { 0x18, 4, 0x24 },
};

static bool save_bonds(RtwBT *s)
{
    if (!s->bond_id) {
        return true;
    }
    g_autofree char *path =
        g_strdup_printf("/var/lib/qemu-server/rtw88/%s", s->bond_id);
    return g_file_set_contents_full(path, (const char *)s->bonds,
                                    sizeof(s->bonds),
                                    G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
}

static bool load_bonds(RtwBT *s, Error **errp)
{
    if (!s->bond_id) {
        return true;
    }
    if (!g_regex_match_simple("^[0-9]+-wlan[0-3]$", s->bond_id, 0, 0)) {
        error_setg(errp, "Invalid Bluetooth bond identifier");
        return false;
    }
    g_autofree char *path =
        g_strdup_printf("/var/lib/qemu-server/rtw88/%s", s->bond_id);
    g_autofree char *data = NULL;
    size_t len;
    if (g_file_test(path, G_FILE_TEST_EXISTS)) {
        if (!g_file_get_contents(path, &data, &len, NULL) ||
            len != sizeof(s->bonds)) {
            error_setg(errp, "Cannot read simulated Bluetooth bond state");
            return false;
        }
        memcpy(s->bonds, data, len);
    }
    return true;
}

static bool classic_command(RtwBT *s, uint16_t op, const uint8_t *p, int len)
{
    uint8_t status[] = { 0, 1, op, op >> 8 };
    uint8_t data[255] = { 0 };
    unsigned id = len ? *p : 0;
    bool valid = id >= 2 && id < ARRAY_SIZE(peer_names);
    bool addr = valid && len >= 6 && !memcmp(p + 1, "\0\0\x11\x88\2", 5);
    bool live = valid && len >= 2 && !p[1] && s->links[id].up;

    switch (op) {
    case 0x0401:
        event(s, 0x0f, status, sizeof(status));
        for (int i = 2; i < ARRAY_SIZE(peer_names); i++) {
            uint8_t result[] = { 1, i, 0, 0, 0x11, 0x88, 2, 1, 0, 0,
                                 0, 0, 0, 0, 0 };
            memcpy(result + 10, peer_classes[i], 3);
            event(s, 2, result, sizeof(result));
        }
        event(s, 1, data, 1);
        return true;
    case 0x0419: /* Remote name */
    case 0x0405: /* Create connection */
        if (!addr) {
            status[0] = 4;
        }
        event(s, 0x0f, status, sizeof(status));
        if (addr && op == 0x0419) {
            memcpy(data + 1, p, 6);
            pstrcpy((char *)data + 7, 248, peer_names[id]);
            event(s, 7, data, 255);
        } else if (addr) {
            data[1] = id;
            memcpy(data + 3, p, 6);
            data[9] = 1;
            s->links[id].up = true;
            event(s, 3, data, 11);
        }
        return true;
    case 0x0411: { /* Authentication requested */
        uint8_t bd[] = { id, 0, 0, 0x11, 0x88, 2 };
        status[0] = live ? 0 : 2;
        event(s, 0x0f, status, sizeof(status));
        if (live) {
            event(s, 0x17, bd, sizeof(bd));
        }
        return true;
    }
    case 0x040b: /* Link key reply */
    case 0x040c:
    case 0x040d: /* PIN reply */
    case 0x040e: {
        uint8_t cc[] = { 1, op, op >> 8, 0, id, 0, 0, 0x11, 0x88, 2 };
        uint8_t done[] = { 5, id, 0 };
        if (!addr || !s->links[id].up) {
            cc[3] = 2;
            event(s, 0x0e, cc, sizeof(cc));
            return true;
        }
        event(s, 0x0e, cc, sizeof(cc));
        if (op == 0x040c) {
            event(s, 0x16, p, 6);
            return true;
        }
        if (op == 0x040d && len == 23 && p[6] == 4 &&
            !memcmp(p + 7, "0000", 4)) {
            memcpy(data, p, 6);
            qemu_guest_getrandom_nofail(data + 6, 16);
            s->bonds[id][0] = 1;
            memcpy(s->bonds[id] + 1, data + 6, 16);
            if (save_bonds(s)) {
                event(s, 0x18, data, 23);
                done[0] = 0;
            } else {
                memset(s->bonds[id], 0, 17);
            }
        } else if (op == 0x040b && len == 22 && s->bonds[id][0] &&
                   !memcmp(s->bonds[id] + 1, p + 6, 16)) {
            done[0] = 0;
        }
        s->links[id].authenticated = !done[0];
        event(s, 6, done, sizeof(done));
        return true;
    }
    case 0x0406:
        if (id == 1) {
            return false;
        }
        /* fall through */
    case 0x041b:
    case 0x041d:
    case 0x041f:
    case 0x0413:
        status[0] = live ? 0 : 2;
        if (live && op == 0x0413 && !s->links[id].authenticated) {
            status[0] = 5;
        }
        event(s, 0x0f, status, sizeof(status));
        if (status[0]) {
            return true;
        }
        data[1] = id;
        if (op == 0x0406) {
            memset(&s->links[id], 0, sizeof(s->links[id]));
            data[3] = 0x16;
            event(s, 5, data, 4);
        } else if (op == 0x041b) {
            data[3] = 0x27;
            event(s, 11, data, 11);
        } else if (op == 0x041d) {
            data[3] = 8;
            data[4] = 93;
            event(s, 12, data, 8);
        } else if (op == 0x041f) {
            event(s, 0x1c, data, 5);
        } else {
            data[3] = len > 2 && p[2];
            event(s, 8, data, 4);
        }
        return true;
    default:
        return false;
    }
}

static int accept_index(RtwBT *s, const uint8_t *peer)
{
    for (unsigned i = 0; i < s->accept_count; i++) {
        if (!memcmp(peer, s->accept[i], sizeof(s->accept[i]))) {
            return i;
        }
    }
    return -1;
}

static void command(RtwBT *s, uint16_t op, const uint8_t *p, int len)
{
    uint8_t cc[255] = { 1, op, op >> 8, 0 };
    uint8_t *r = cc + 4;
    unsigned n = 0;

    if (classic_command(s, op, p, len)) {
        return;
    }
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
        r[26] = 0x7f;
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
        if (len != 1 || p[0] > 3) {
            cc[3] = 0x12;
        } else {
            s->scan = p[0];
        }
        break;
    case 0x200d: {
        uint8_t status[] = { 0, 1, 13, 32 };
        uint8_t done[] = { 1, 0, 1, 0, 0, 0, 1, 0, 0, 0x11, 0x88, 2,
                           24, 0, 0, 0, 0xf4, 1, 0 };
        if (len != 25 || s->connected || p[4] > 1) {
            status[0] = 0x12;
        } else if (p[4] ? accept_index(s, done + 5) < 0 :
                   memcmp(done + 5, p + 5, 7)) {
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
        n = 1;
        break;
    case 0x200f:
        cc[3] = len ? 0x12 : 0;
        r[0] = ARRAY_SIZE(s->accept);
        n = 1;
        break;
    case 0x2010:
    case 0x2011:
    case 0x2012: {
        int index;

        if (s->scanning && s->filter_scan) {
            cc[3] = 0x0c;
        } else if (op == 0x2010) {
            if (len) {
                cc[3] = 0x12;
            } else {
                s->accept_count = 0;
            }
        } else if (len != 7 || p[0] > 1) {
            cc[3] = 0x12;
        } else {
            index = accept_index(s, p);
            if (op == 0x2012 && index >= 0) {
                s->accept_count--;
                if (index != s->accept_count) {
                    memcpy(s->accept[index], s->accept[s->accept_count], 7);
                }
            } else if (op == 0x2012 || index >= 0) {
                cc[3] = 0x12;
            } else if (s->accept_count == ARRAY_SIZE(s->accept)) {
                cc[3] = 0x07;
            } else {
                memcpy(s->accept[s->accept_count++], p, 7);
            }
        }
        break;
    }
    case 0x201c:
        memset(r, 0xff, 5);
        n = 8;
        break;
    case 0x2005:
        if (s->advertising || s->scanning) {
            cc[3] = 0x0c;
        } else if (len != 6) {
            cc[3] = 0x12;
        } else {
            s->random_addr = ldl_le_p(p) | (uint64_t)lduw_le_p(p + 4) << 32;
        }
        break;
    case 0x2006:
        if (s->advertising) {
            cc[3] = 0x0c;
        } else if (len != 15 || p[4] > 4 || p[5] > 3 || p[6] > 1 ||
                   !p[13] || p[13] > 7 || p[14] > 3 ||
                   (p[4] != 1 && (lduw_le_p(p) < 0x20 ||
                    lduw_le_p(p + 2) > 0x4000 ||
                    lduw_le_p(p) > lduw_le_p(p + 2)))) {
            cc[3] = 0x12;
        } else {
            s->adv_ms = p[4] == 1 ? 4 : DIV_ROUND_UP(lduw_le_p(p) * 5, 8);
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
        if (len != 1 || *p > 1 || (*p && s->random && !s->random_addr)) {
            cc[3] = 0x12;
        } else {
            s->advertising = *p;
        }
        break;
    case 0x200b:
        if (s->scanning) {
            cc[3] = 0x0c;
        } else if (len != 7 || p[0] > 1 || p[5] > 3 || p[6] > 3 ||
                   lduw_le_p(p + 1) > 0x4000 || lduw_le_p(p + 3) < 4 ||
                   lduw_le_p(p + 3) > lduw_le_p(p + 1)) {
            cc[3] = 0x12;
        } else {
            s->active_scan = *p;
            s->filter_scan = p[6] & 1;
        }
        break;
    case 0x200c:
        if (len != 2 || p[0] > 1 || p[1] > 1) {
            cc[3] = 0x12;
        } else {
            s->scanning = p[0];
            s->filter_duplicates = p[1];
            s->seen_count = s->seen_next = 0;
        }
        break;
    case 0x0402:
    case 0x0c01:
    case 0x0c05:
    case 0x0c16:
    case 0x0c18:
    case 0x0c1c:
    case 0x0c6d:
    case 0x0c45:
    case 0x2001:
        break;
    default:
        cc[3] = 1; /* unknown command */
        break;
    }
    event(s, 0x0e, cc, n + 4);
    if (cc[3]) {
        return;
    }
    if (op >= 0x2005 && op <= 0x200a) {
        s->changed = true;
    }
    if (op == 0x200a || op == 0x200c) {
        bool adv = op == 0x200a;
        QEMUTimer *timer = adv ? s->timer : s->scan_timer;

        if (adv ? s->advertising : s->scanning) {
            timer_mod(timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                      (adv ? MIN(s->adv_ms, 150u) : 150));
        } else {
            timer_del(timer);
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

static void scan_report(RtwBT *s, const uint8_t *report, unsigned n)
{
    s->air_rx++;
    if (s->filter_scan && accept_index(s, report + 3) < 0) {
        return;
    }
    if (s->filter_duplicates) {
        for (unsigned i = 0; i < s->seen_count; i++) {
            if (!memcmp(s->seen[i], report, n - 1)) {
                return;
            }
        }
        memcpy(s->seen[s->seen_next], report, n - 1);
        s->seen_next = (s->seen_next + 1) % ARRAY_SIZE(s->seen);
        s->seen_count = MIN(s->seen_count + 1, ARRAY_SIZE(s->seen));
    }
    event(s, 0x3e, report, n);
}

static void receive_adv(void *opaque)
{
    RtwBT *s = opaque;
    uint8_t report[43];
    ssize_t n = group_read(&s->peers, report, sizeof(report));
    if (s->scanning && n >= 12 && report[0] == 2 && report[1] == 1 &&
        n == 12 + report[10] && (report[2] != 4 || s->active_scan)) {
        remember(s, report, false);
        scan_report(s, report, n);
    }
}

static void scan_sensor(void *opaque)
{
    RtwBT *s = opaque;
    if (s->scanning && !s->connected) {
        uint8_t sensor[] = { 2, 1, 0, 0, 1, 0, 0, 0x11, 0x88, 2, 21,
            2, 1, 6, 5, 3, 0x0f, 0x18, 0x1a, 0x18,
            11, 9, 'R', 'T', 'W', ' ', 'S', 'e', 'n', 's', 'o', 'r', 0xd8
        };
        scan_report(s, sensor, sizeof(sensor));
    }
    if (s->scanning) {
        timer_mod(s->scan_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 300);
    }
}

static void advertise(void *opaque)
{
    RtwBT *s = opaque;

    if (s->advertising) {
        for (int i = 0; i < 2; i++) {
            uint8_t *data = i ? s->scan_rsp : s->adv;
            uint8_t report[43] = { 2, 1, i ? 4 : s->adv_type, s->random };
            if (i && (!data[0] || (s->adv_type != 0 && s->adv_type != 2))) {
                continue;
            }
            stq_le_p(report + 4, s->random ? s->random_addr : s->address);
            memcpy(report + 10, data, data[0] + 1);
            report[11 + data[0]] = 0xd8;
            if (s->changed) {
                remember(s, report, true);
            }
            s->air_tx++;
            group_send(&s->peers, report, 12 + data[0]);
        }
        s->changed = false;
        timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + s->adv_ms);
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

static void l2_reply(RtwBT *s, int id, int cid, const uint8_t *data,
                     unsigned n)
{
    if (s->acl.length >= 32) {
        return;
    }
    uint8_t hdr[] = { id, 0x20, n + 4, (n + 4) >> 8, n, n >> 8,
                      cid, cid >> 8 };
    GByteArray *msg = g_byte_array_sized_new(n + 8);
    g_byte_array_append(msg, hdr, 8);
    g_byte_array_append(msg, data, n);
    s->air_rx++;
    g_queue_push_tail(&s->acl, msg);
    if (s->uart) {
        timer_mod(s->uart, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
    } else {
        usb_wakeup(usb_ep_get(USB_DEVICE(s), USB_TOKEN_IN, 2), 0);
    }
}

static uint8_t rfcomm_fcs(const uint8_t *p, int n)
{
    uint8_t fcs = 255;
    for (int i = 0; i < n; i++) {
        fcs ^= p[i];
        for (int j = 0; j < 8; j++) {
            fcs = (fcs >> 1) ^ ((fcs & 1) ? 0xe0 : 0);
        }
    }
    return ~fcs;
}

static void serial_peer(RtwBT *s, int id, int cid, uint8_t *p, unsigned n)
{
    if (n < 4) {
        return;
    }
    if (p[1] == 0x3f || p[1] == 0x53) {
        uint8_t ua[] = { p[0], 0x73, 1, 0 };
        ua[3] = rfcomm_fcs(ua, 3);
        l2_reply(s, id, cid, ua, 4);
    } else if ((p[1] & 0xef) == 0xef) {
        if ((p[0] >> 2) == 0) {
            if (n < 6 || !(p[3] & 2)) {
                return;
            }
            p[3] &= ~2;
            if (p[3] == 0x81 && n >= 14) {
                p[6] = 0; /* Use basic flow control. */
                p[12] = 0;
            }
        }
        p[0] ^= 2;
        p[n - 1] = rfcomm_fcs(p, 2);
        l2_reply(s, id, cid, p, n);
        if ((n == 8 || n == 9) && p[3] == 0xe1 && !(p[0] >> 2)) {
            p[3] |= 2;
            l2_reply(s, id, cid, p, n);
        }
    }
}

/* SDP ServiceSearchAttribute for each virtual peripheral. */
static void service_record(RtwBT *s, unsigned id, int cid, const uint8_t *p,
                           unsigned n)
{
    /* RTW Serial */
    static const uint8_t record2[] = {
        0x35, 0x45, 0x09, 0x00, 0x00, 0x0a, 0x00, 0x01, 0x00, 0x02,
        0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x01, 0x09, 0x00,
        0x04, 0x35, 0x0c, 0x35, 0x03, 0x19, 0x01, 0x00, 0x35, 0x05,
        0x19, 0x00, 0x03, 0x08, 0x01, 0x09, 0x00, 0x05, 0x35, 0x03,
        0x19, 0x10, 0x02, 0x09, 0x00, 0x09, 0x35, 0x08, 0x35, 0x06,
        0x19, 0x11, 0x01, 0x09, 0x01, 0x03, 0x09, 0x01, 0x00, 0x25,
        0x0a, 0x52, 0x54, 0x57, 0x20, 0x53, 0x65, 0x72, 0x69, 0x61,
        0x6c,
    };
    /* RTW Keyboard */
    static const uint8_t record3[] = {
        0x35, 0xbc, 0x09, 0x00, 0x00, 0x0a, 0x00, 0x01, 0x00, 0x03,
        0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x24, 0x09, 0x00,
        0x04, 0x35, 0x0d, 0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00,
        0x11, 0x35, 0x03, 0x19, 0x00, 0x11, 0x09, 0x00, 0x05, 0x35,
        0x03, 0x19, 0x10, 0x02, 0x09, 0x00, 0x09, 0x35, 0x08, 0x35,
        0x06, 0x19, 0x11, 0x24, 0x09, 0x01, 0x03, 0x09, 0x00, 0x0d,
        0x35, 0x0f, 0x35, 0x0d, 0x35, 0x06, 0x19, 0x01, 0x00, 0x09,
        0x00, 0x13, 0x35, 0x03, 0x19, 0x00, 0x11, 0x09, 0x01, 0x00,
        0x25, 0x0c, 0x52, 0x54, 0x57, 0x20, 0x4b, 0x65, 0x79, 0x62,
        0x6f, 0x61, 0x72, 0x64, 0x09, 0x02, 0x00, 0x09, 0x01, 0x00,
        0x09, 0x02, 0x01, 0x09, 0x01, 0x11, 0x09, 0x02, 0x02, 0x08,
        0x40, 0x09, 0x02, 0x03, 0x08, 0x00, 0x09, 0x02, 0x04, 0x28,
        0x01, 0x09, 0x02, 0x05, 0x28, 0x00, 0x09, 0x02, 0x06, 0x35,
        0x31, 0x35, 0x2f, 0x08, 0x22, 0x25, 0x2b, 0x05, 0x01, 0x09,
        0x06, 0xa1, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15,
        0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95,
        0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x06, 0x75, 0x08, 0x15,
        0x00, 0x25, 0x65, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xc0,
        0x09, 0x02, 0x0d, 0x28, 0x01, 0x09, 0x02, 0x0e, 0x28, 0x01,
    };
    /* RTW Mouse */
    static const uint8_t record4[] = {
        0x35, 0xc0, 0x09, 0x00, 0x00, 0x0a, 0x00, 0x01, 0x00, 0x04,
        0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x24, 0x09, 0x00,
        0x04, 0x35, 0x0d, 0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00,
        0x11, 0x35, 0x03, 0x19, 0x00, 0x11, 0x09, 0x00, 0x05, 0x35,
        0x03, 0x19, 0x10, 0x02, 0x09, 0x00, 0x09, 0x35, 0x08, 0x35,
        0x06, 0x19, 0x11, 0x24, 0x09, 0x01, 0x03, 0x09, 0x00, 0x0d,
        0x35, 0x0f, 0x35, 0x0d, 0x35, 0x06, 0x19, 0x01, 0x00, 0x09,
        0x00, 0x13, 0x35, 0x03, 0x19, 0x00, 0x11, 0x09, 0x01, 0x00,
        0x25, 0x09, 0x52, 0x54, 0x57, 0x20, 0x4d, 0x6f, 0x75, 0x73,
        0x65, 0x09, 0x02, 0x00, 0x09, 0x01, 0x00, 0x09, 0x02, 0x01,
        0x09, 0x01, 0x11, 0x09, 0x02, 0x02, 0x08, 0x80, 0x09, 0x02,
        0x03, 0x08, 0x00, 0x09, 0x02, 0x04, 0x28, 0x01, 0x09, 0x02,
        0x05, 0x28, 0x00, 0x09, 0x02, 0x06, 0x35, 0x38, 0x35, 0x36,
        0x08, 0x22, 0x25, 0x32, 0x05, 0x01, 0x09, 0x02, 0xa1, 0x01,
        0x09, 0x01, 0xa1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03,
        0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
        0x95, 0x01, 0x75, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30,
        0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02,
        0x81, 0x06, 0xc0, 0xc0, 0x09, 0x02, 0x0d, 0x28, 0x01, 0x09,
        0x02, 0x0e, 0x28, 0x01,
    };
    /* RTW Headphones */
    static const uint8_t record5[] = {
        0x35, 0x53, 0x09, 0x00, 0x00, 0x0a, 0x00, 0x01, 0x00, 0x05,
        0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x0b, 0x09, 0x00,
        0x04, 0x35, 0x10, 0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00,
        0x19, 0x35, 0x06, 0x19, 0x00, 0x19, 0x09, 0x01, 0x03, 0x09,
        0x00, 0x05, 0x35, 0x03, 0x19, 0x10, 0x02, 0x09, 0x00, 0x09,
        0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x0d, 0x09, 0x01, 0x03,
        0x09, 0x01, 0x00, 0x25, 0x0e, 0x52, 0x54, 0x57, 0x20, 0x48,
        0x65, 0x61, 0x64, 0x70, 0x68, 0x6f, 0x6e, 0x65, 0x73, 0x09,
        0x03, 0x11, 0x09, 0x00, 0x01,
    };
    static const uint8_t *const records[] = {
        NULL, NULL, record2, record3, record4, record5,
    };
    const uint8_t *record = records[id];
    unsigned len = record[1] + 2;
    uint8_t reply[272] = { 7, p[1], p[2], 0, 0, 0, 0, 0x35, 0 };

    if (p[0] != 6 || n < 10 || p[5] != 0x35 || p[6] + 9 > n) {
        reply[0] = 1;
        reply[4] = 2;
        reply[6] = 3;
        l2_reply(s, id, cid, reply, 7);
        return;
    }
    if (p[6] == 3 && p[7] == 0x19) {
        uint16_t service = lduw_be_p(p + 8);
        if (service != 0x1002 && service != lduw_be_p(record + 16)) {
            len = 0;
        }
    }
    stw_be_p(reply + 3, len + 5);
    stw_be_p(reply + 5, len + 2);
    reply[8] = len;
    memcpy(reply + 9, record, len);
    l2_reply(s, id, cid, reply, len + 10);
}

static void headset(RtwBT *s, unsigned slot, const uint8_t *p, unsigned n)
{
    RtwLink *link = &s->links[5];
    if (link->stream && slot != link->stream - 1) {
        if (link->playing && n > 13 && (p[0] >> 6) == 2) {
            s->audio_bytes += n - 13;
        }
        return;
    }
    if (n < 2 || (p[0] & 15)) {
        return;
    }
    unsigned size = 2;
    uint8_t r[24] = { p[0] | 2, p[1] };
    switch (p[1]) {
    case 1: /* Discover one audio sink at SEID 1. */
        r[2] = 4;
        r[3] = 8;
        size = 4;
        break;
    case 2:
    case 12: { /* Media transport and mandatory SBC codec */
        const uint8_t caps[] = { 1, 0, 7, 6, 0, 0, 0xff, 0xff, 2, 53 };
        memcpy(r + 2, caps, sizeof(caps));
        size += sizeof(caps);
        break;
    }
    case 3:
    case 5:
    case 6:
        link->stream = slot + 1;
        break;
    case 7:
        link->playing = true;
        break;
    case 8:
    case 9:
    case 10:
        link->playing = false;
        break;
    default:
        r[0] |= 1;
        r[2] = 0x19;
        size++;
    }
    l2_reply(s, 5, link->cid[slot], r, size);
}

static void classic_data(RtwBT *s, unsigned id, uint16_t cid,
                         uint8_t *p, unsigned n)
{
    RtwLink *link = &s->links[id];
    if (cid == 1 && n >= 4 && lduw_le_p(p + 2) == n - 4) {
        uint8_t r[16] = { p[0] + 1, p[1] };
        unsigned len = 0;
        unsigned a = n >= 6 ? lduw_le_p(p + 4) : 0;
        unsigned slot = a - 64;
        if (p[0] == 10 && n == 6) {
            stw_le_p(r + 4, a);
            r[6] = a == 2 ? 0 : 1;
            len = a == 2 ? 8 : 4;
        } else if (p[0] == 2 && n == 8) {
            slot = 0;
            while (slot < 8 && link->cid[slot]) {
                slot++;
            }
            memcpy(r + 6, p + 6, 2);
            if (slot == 8 || !(a == 1 || (a == 3 && id == 2) ||
                ((a == 17 || a == 19) && (id == 3 || id == 4)) ||
                (a == 25 && id == 5))) {
                r[8] = 2;
            } else {
                link->cid[slot] = lduw_le_p(p + 6);
                link->psm[slot] = a;
                r[4] = 64 + slot;
            }
            len = 8;
        } else if (p[0] == 4 && n >= 8 && slot < 8) {
            stw_le_p(r + 4, link->cid[slot]);
            len = 6;
        } else if (p[0] == 6 && n == 8 && slot < 8) {
            memcpy(r + 4, p + 4, 4);
            link->cid[slot] = link->psm[slot] = 0;
            len = 4;
        } else if (p[0] == 8) {
            p[0]++;
            l2_reply(s, id, cid, p, n);
            return;
        } else {
            return;
        }
        r[2] = len;
        l2_reply(s, id, cid, r, len + 4);
        if (p[0] == 2 && !r[8]) {
            uint8_t config[] = { 4, 100 + slot, 4, 0, p[6], p[7], 0, 0 };
            l2_reply(s, id, 1, config, sizeof(config));
        }
    } else if (cid >= 64 && cid < 72 && link->cid[cid - 64]) {
        unsigned peer = link->cid[cid - 64];
        unsigned psm = link->psm[cid - 64];
        if (psm == 3) {
            serial_peer(s, id, peer, p, n);
        } else if (psm == 1 && n >= 5) {
            service_record(s, id, peer, p, n);
        } else if (psm == 25) {
            headset(s, cid - 64, p, n);
        } else if (psm == 17 && n) {
            uint8_t ok = 0;
            l2_reply(s, id, peer, &ok, 1);
        }
    }
}

static void acl_reply(RtwBT *s, const uint8_t *data, unsigned n)
{
    l2_reply(s, 1, 4, data, n);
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
    } else if ((*p == 0x12 || *p == 0x52) && n >= 3) {
        if (!start || start >= ARRAY_SIZE(attr)) {
            reply[4] = 1;
        } else if (start != 7 && start != 11) {
            reply[4] = 3;
        } else if (n != 5) {
            reply[4] = 0x0d;
        } else if (end > 1) {
            reply[4] = 0x13;
        } else {
            s->notify[start == 11] = end;
            reply[0] = 0x13;
            size = 1;
        }
        if (*p == 0x52) {
            return;
        }
    } else if ((*p == 4 && n == 5) ||
               ((*p == 8 || *p == 0x10) && (n == 7 || n == 21))) {
        uint16_t type = n == 7 ? lduw_le_p(p + 5) : 0;
        static const uint8_t base_uuid[] = {
            0xfb, 0x34, 0x9b, 0x5f, 0x80, 0, 0, 0x80, 0, 0x10, 0, 0
        };

        if (n == 21 && !memcmp(p + 5, base_uuid, sizeof(base_uuid)) &&
            !lduw_le_p(p + 19)) {
            type = lduw_le_p(p + 17);
        }
        if (!start || start > end) {
            reply[4] = 1;
            acl_reply(s, reply, size);
            return;
        }
        if (*p == 0x10 && type != 0x2800 && type != 0x2801) {
            reply[4] = 0x10;
            acl_reply(s, reply, size);
            return;
        }
        reply[4] = 10;
        for (int i = start; i <= end && i < ARRAY_SIZE(attr); i++) {
            if (*p != 4 && attr[i].type != type) {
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
    } else if (*p == 2 || *p == 4 || *p == 8 || *p == 0x0a ||
               *p == 0x10 || *p == 0x12) {
        reply[4] = 4;
    }
    acl_reply(s, reply, size);
}

static void acl_request(RtwBT *s, uint8_t *buf, unsigned len)
{
    uint8_t done[] = { 1, 1, 0, 1, 0 };
    unsigned id = len >= 4 ? lduw_le_p(buf) & 0xfff : 0;
    if (!id || id >= ARRAY_SIZE(s->links)) {
        return;
    }
    s->air_tx++;
    done[1] = id;
    if (len >= 8 && s->links[id].up && lduw_le_p(buf + 2) == len - 4 &&
        lduw_le_p(buf + 4) == len - 8) {
        classic_data(s, id, lduw_le_p(buf + 6), buf + 8, len - 8);
    } else if (len >= 9 && s->connected && (lduw_le_p(buf) & 0xfff) == 1 &&
        lduw_le_p(buf + 2) == len - 4 && lduw_le_p(buf + 4) == len - 8 &&
        lduw_le_p(buf + 6) == 4) {
        sensor_request(s, buf + 8, len - 8);
    }
    event(s, 0x13, done, sizeof(done));
}

static void transfer(USBDevice *dev, USBPacket *pkt)
{
    RtwBT *s = RTW_BT(dev);
    GQueue *queue = pkt->ep->nr == 1 ? &s->events : &s->acl;
    GByteArray *msg = g_queue_peek_head(queue);
    if (pkt->pid == USB_TOKEN_OUT && pkt->ep->nr == 2) {
        uint8_t buf[1025];
        unsigned len = pkt->iov.size;
        if (len > sizeof(buf)) {
            pkt->status = USB_RET_STALL;
            return;
        }
        usb_packet_copy(pkt, buf, len);
        acl_request(s, buf, len);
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
        error_setg(errp, "Battery 0..100 and temperature -4000..12500");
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

static char *peripherals(Object *obj, Error **errp)
{
    RtwBT *s = RTW_BT(obj);
    QList *list = qlist_new();
    for (int i = 2; i < ARRAY_SIZE(peer_names); i++) {
        QDict *row = qdict_new();
        qdict_put_int(row, "id", i);
        qdict_put_str(row, "name", peer_names[i]);
        qdict_put_bool(row, "paired", s->bonds[i][0] != 0);
        qdict_put_bool(row, "connected", s->links[i].up);
        if (i == 5) {
            qdict_put_bool(row, "playing", s->links[i].playing);
            qdict_put_int(row, "bytes", s->audio_bytes);
        }
        qlist_append(list, row);
    }
    GString *result = qobject_to_json(QOBJECT(list));
    qobject_unref(list);
    return g_string_free(result, false);
}

static void operate_peer(Object *obj, const char *value, Error **errp)
{
    RtwBT *s = RTW_BT(obj);
    if (g_str_has_prefix(value, "forget-") && strlen(value) == 8 &&
        value[7] >= '2' && value[7] <= '5') {
        int id = value[7] - '0';
        uint8_t backup[17];
        memcpy(backup, s->bonds[id], sizeof(backup));
        memset(s->bonds[id], 0, sizeof(backup));
        if (!save_bonds(s)) {
            memcpy(s->bonds[id], backup, sizeof(backup));
            error_setg(errp, "Cannot persist Bluetooth pairing state");
        } else if (s->links[id].up) {
            uint8_t disc[] = { 0, id, 0, 0x13 };
            memset(&s->links[id], 0, sizeof(s->links[id]));
            event(s, 5, disc, sizeof(disc));
        }
        return;
    }
    bool key = !strcmp(value, "keyboard");
    if (!key && strcmp(value, "mouse")) {
        error_setg(errp, "Expected keyboard, mouse or forget-ID");
        return;
    }
    int id = key ? 3 : 4;
    RtwLink *link = &s->links[id];
    for (int j = 0; j < 8; j++) {
        if (link->cid[j] && link->psm[j] == 19) {
            uint8_t report[9] = { 0xa1 };
            if (key) {
                report[3] = 4; /* HID A */
            } else {
                report[2] = 10;
            }
            l2_reply(s, id, link->cid[j], report, key ? 9 : 4);
            if (key) {
                report[3] = 0;
                l2_reply(s, id, link->cid[j], report, 9);
            }
            return;
        }
    }
    error_setg(errp, "HID interrupt channel is not connected");
}

/* Internal snapshot for the Wi-Fi firmware coex mailbox. */
static char *coex_state(Object *obj, Error **errp)
{
    RtwBT *s = RTW_BT(obj);
    unsigned flags = BIT(8);

    if (s->connected) {
        flags |= BIT(0);
    }
    if (s->scanning || s->advertising) {
        flags |= BIT(2);
    }
    for (unsigned i = 2; i < ARRAY_SIZE(s->links); i++) {
        if (s->links[i].up) {
            flags |= BIT(0) | BIT(i + 8);
            if (i == 3 || i == 4) {
                flags |= BIT(5);
            } else if (i == 5) {
                flags |= BIT(6);
                if (s->links[i].playing) {
                    flags |= BIT(3);
                }
            }
        }
    }
    return g_strdup_printf("%u:%u:%u", flags, s->air_tx, s->air_rx);
}

static bool radio_open(RtwBT *s, Error **errp)
{
    if (!s->chip ||
        !g_regex_match_simple("^8[0-9]{3}[abcd][esu]$", s->chip, 0, 0)) {
        error_setg(errp, "Expected a Realtek chip name");
        return false;
    }
    if (!load_bonds(s, errp) ||
        !group_init(&s->peers, "bt", receive_adv, s, errp)) {
        return false;
    }
    object_property_add_str(OBJECT(s), "coex-state", coex_state, NULL);
    object_property_add_str(OBJECT(s), "radio-events", history, NULL);
    snprintf((char *)s->name, sizeof(s->name), "RTL%s Bluetooth", s->chip);
    object_property_add_str(OBJECT(s), "sensor", get_sensor, set_sensor);
    object_property_add_str(OBJECT(s), "peripherals", peripherals,
                            operate_peer);
    s->battery = 85;
    s->temperature = 2350;
    s->adv_ms = 300;
    s->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, advertise, s);
    s->scan_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, scan_sensor, s);
    return true;
}

static void realize(USBDevice *dev, Error **errp)
{
    RtwBT *s = RTW_BT(dev);
    if (!radio_open(s, errp)) {
        return;
    }
    s->desc = (USBDesc) {
        .id = { 0xbda, 0xb00c, 0x200, 1, 2, 3 },
        .high = &high, .str = strings,
    };
    dev->usb_desc = &s->desc;
    usb_desc_create_serial(dev);
    usb_desc_init(dev);
}

static const Property props[] = {
    DEFINE_PROP_STRING("bond-id", RtwBT, bond_id),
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
    timer_free(RTW_BT(dev)->scan_timer);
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

/*
 * Three-wire UART for the SDIO combo modules. A virtual UART has no
 * line errors. Negotiate one reliable frame in flight and no CRC.
 */
#define TYPE_RTW_H5 "chardev-rtw88-h5"
OBJECT_DECLARE_SIMPLE_TYPE(RtwH5, RTW_H5)

struct RtwH5 {
    Chardev parent;
    RtwBT *radio;
    QEMUTimer *pump;
    uint8_t buf[1030], seq, ack;
    bool escape, waiting;
    unsigned used;
    GByteArray *out;
};

static void h5_frame(RtwH5 *h, unsigned type, const uint8_t *p, unsigned n)
{
    uint8_t hdr[] = { h->ack << 3, type | (n << 4), n >> 4, 0 };
    uint8_t delim = 0xc0;
    if (h->out->len > 2048) {
        return;
    }
    if (type == 4 || type == 2) {
        hdr[0] |= 0x80 | h->seq;
        h->seq = (h->seq + 1) & 7;
        h->waiting = true;
    }
    hdr[3] = ~(hdr[0] + hdr[1] + hdr[2]);
    g_byte_array_append(h->out, &delim, 1);
    for (unsigned i = 0; i < 4 + n; i++) {
        uint8_t b = i < 4 ? hdr[i] : p[i - 4];
        if (b == 0xc0 || b == 0xdb) {
            uint8_t esc[] = { 0xdb, b == 0xc0 ? 0xdc : 0xdd };
            g_byte_array_append(h->out, esc, 2);
        } else {
            g_byte_array_append(h->out, &b, 1);
        }
    }
    g_byte_array_append(h->out, &delim, 1);
}

static void h5_pump(void *opaque)
{
    RtwH5 *h = opaque;
    RtwBT *s = h->radio;
    if (!h->waiting && !h->out->len) {
        bool evt = !g_queue_is_empty(&s->events);
        GByteArray *msg = g_queue_pop_head(evt ? &s->events : &s->acl);
        if (msg) {
            h5_frame(h, evt ? 4 : 2, msg->data, msg->len);
            g_byte_array_unref(msg);
        }
    }
    if (h->out->len) {
        int room = qemu_chr_be_can_write(CHARDEV(h));
        if (room > 0) {
            unsigned n = MIN(room, h->out->len);
            qemu_chr_be_write(CHARDEV(h), h->out->data, n);
            g_byte_array_remove_range(h->out, 0, n);
        }
    }
    if (h->out->len || (!h->waiting &&
        (s->events.length || s->acl.length))) {
        timer_mod(h->pump, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
    }
}

static void h5_receive(RtwH5 *h)
{
    uint8_t *b = h->buf;
    uint8_t *p = b + 4;
    int type = b[1] & 15;
    unsigned n = (b[1] >> 4) | (b[2] << 4);
    if (h->used != n + 4 || (uint8_t)(b[0] + b[1] + b[2] + b[3]) != 255) {
        return;
    }
    if (((b[0] >> 3) & 7) == h->seq) {
        h->waiting = false;
    }
    if (type == 15 && n >= 2) {
        if (p[0] == 1) {
            const uint8_t sync[] = { 2, 0x7d };
            h->seq = h->ack = 0;
            h->waiting = false;
            bt_reset(USB_DEVICE(h->radio));
            g_byte_array_set_size(h->out, 0);
            h5_frame(h, 15, sync, sizeof(sync));
        } else if (p[0] == 3) {
            const uint8_t reply[] = { 4, 0x7b, 1 };
            h5_frame(h, 15, reply, sizeof(reply));
        } else if (p[0] == 5) {
            const uint8_t awake[] = { 6, 0xf9 };
            h5_frame(h, 15, awake, sizeof(awake));
        }
    } else if ((b[0] & 0x80) && (b[0] & 7) == h->ack) {
        h->ack = (h->ack + 1) & 7;
        if (type == 1 && n >= 3 && p[2] == n - 3) {
            command(h->radio, lduw_le_p(p), p + 3, n - 3);
        } else if (type == 2) {
            acl_request(h->radio, p, n);
        }
        h5_frame(h, 0, NULL, 0);
    }
    timer_mod(h->pump, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
}

static int h5_write(Chardev *chr, const uint8_t *buf, int len)
{
    RtwH5 *h = RTW_H5(chr);
    for (int i = 0; i < len; i++) {
        uint8_t b = buf[i];
        if (b == 0xc0) {
            if (h->used >= 4 && h->used <= sizeof(h->buf)) {
                h5_receive(h);
            }
            h->used = 0;
            h->escape = false;
        } else if (b == 0xdb) {
            h->escape = true;
        } else if (h->used < sizeof(h->buf)) {
            h->buf[h->used++] = h->escape ? (b == 0xdc ? 0xc0 : 0xdb) : b;
            h->escape = false;
        } else {
            h->used = sizeof(h->buf) + 1;
        }
    }
    return len;
}

static void h5_parse(QemuOpts *opts, ChardevBackend *backend, Error **errp)
{
    const char *spec = qemu_opt_get(opts, "path");
    if (!spec || !g_regex_match_simple(
            "^[0-9]{4}[abcd]s:[0-9a-fA-F]{12}(:[A-Za-z0-9_-]{0,32}(:[0-9]+-wlan[0-3])?)?$",
            spec, 0, 0)) {
        error_setg(errp, "Expected chip:address[:group] for RTW88 H5");
        return;
    }
    backend->type = CHARDEV_BACKEND_KIND_PIPE;
    ChardevHostdev *dev = g_new0(ChardevHostdev, 1);
    backend->u.pipe.data = dev;
    qemu_chr_parse_common(opts, qapi_ChardevHostdev_base(dev));
    dev->device = g_strdup(spec);
}

static bool h5_open(Chardev *chr, ChardevBackend *backend, Error **errp)
{
    RtwH5 *h = RTW_H5(chr);
    g_auto(GStrv) parts = g_strsplit(backend->u.pipe.data->device, ":", 4);
    RtwBT *s = RTW_BT(object_new(TYPE_RTW_BT));
    s->chip = g_strdup(parts[0]);
    s->address = g_ascii_strtoull(parts[1], NULL, 16);
    if (parts[2]) {
        s->peers.group = *parts[2] ? g_strdup(parts[2]) : NULL;
        s->bond_id = g_strdup(parts[3]);
    }
    if (!radio_open(s, errp)) {
        object_unref(OBJECT(s));
        return false;
    }
    h->out = g_byte_array_new();
    h->radio = s;
    s->uart = h->pump = timer_new_ms(QEMU_CLOCK_VIRTUAL, h5_pump, h);
    object_property_add_alias(OBJECT(h), "peripherals", OBJECT(s),
                              "peripherals");
    object_property_add_alias(OBJECT(h), "sensor", OBJECT(s), "sensor");
    object_property_add_alias(OBJECT(h), "coex-state", OBJECT(s),
                              "coex-state");
    object_property_add_alias(OBJECT(h), "radio-events", OBJECT(s),
                              "radio-events");
    return true;
}

static void h5_finalize(Object *obj)
{
    RtwH5 *h = RTW_H5(obj);
    if (h->radio) {
        unrealize(USB_DEVICE(h->radio));
        timer_free(h->pump);
        g_byte_array_unref(h->out);
        object_unref(OBJECT(h->radio));
    }
}

static void h5_class_init(ObjectClass *klass, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(klass);
    cc->chr_parse = h5_parse;
    cc->chr_open = h5_open;
    cc->chr_write = h5_write;
}

static const TypeInfo h5_type = {
    .name = TYPE_RTW_H5, .parent = TYPE_CHARDEV,
    .instance_size = sizeof(RtwH5), .class_init = h5_class_init,
    .instance_finalize = h5_finalize,
};

static void register_bt(void)
{
    type_register_static(&bt_type);
    type_register_static(&h5_type);
}
type_init(register_bt)
