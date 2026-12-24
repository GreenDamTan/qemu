/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Realtek RTW88 simulated radios. Register and transport behavior follows
 * lwfinger/rtw88 (mac.c, efuse.c, pci.c, usb.c, sdio.c, rtw8723x.h).
 */
#include "qemu/osdep.h"
#include <zlib.h>
#include <openssl/evp.h>
#include "hw/net/rtw88-group.h"
#include "hw/pci/pci.h"
#include "hw/pci/pcie.h"
#include "hw/pci/msi.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/resettable.h"
#include "net/net.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "system/runstate.h"
#include "qemu/bswap.h"
#include "qapi/error.h"

#include "hw/sd/sd.h"
#include "hw/usb/usb.h"
#include "../usb/desc.h"
#include "qemu/main-loop.h"
#include "qemu/sockets.h"
#include "net/eth.h"
#include "qemu/cutils.h"
#include "qemu/timer.h"
#include "qobject/qjson.h"
#include "qobject/qlist.h"
#include "qobject/qdict.h"
#include "qobject/qstring.h"

#define RTW_MAX_AP 32
/*
 * main.c advertises VHT MPDUs up to 11454 bytes. Forward aggregates
 * intact between peers so mac80211 can validate and split subframes.
 */
#define RTW_MAX_MPDU 11454
#define RTW_DEFAULT_PASSWORD "password12345"
typedef enum Security {
    OPEN_AP, WEP_AP, WPA_AP, WPA2_AP, WPA3_AP, MIXED_AP, SECURITY_COUNT
} Security;

typedef struct AccessPoint {
    char ssid[33];
    char password[64];
    uint8_t mac[6];
    int channel;
    int signal;
    Security security;
    bool hidden;
} AccessPoint;

typedef struct Environment {
    unsigned count;
    AccessPoint ap[RTW_MAX_AP];
} Environment;

static const char *const security_names[] = {
    "open", "wep", "wpa", "wpa2", "wpa3", "mixed",
};

#define TYPE_RTW_PCI "rtw88-pcie"
#define TYPE_RTW_USB "rtw88-usb"
OBJECT_DECLARE_SIMPLE_TYPE(RtwPCI, RTW_PCI)
OBJECT_DECLARE_SIMPLE_TYPE(RtwUSB, RTW_USB)

#define TYPE_RTW_SD "rtw88-sdio"
OBJECT_DECLARE_SIMPLE_TYPE(RtwSD, RTW_SD)
static void sd_irq(RtwSD *sd);

typedef struct Rtw88 {
    PCIDevice *pci;
    USBDevice *usb;
    RtwSD *sd;
    GQueue incoming;
    GQueue fw_events;
    MemoryRegion mmio;
    char *chip;
    unsigned startup[4], profile[4];
    uint64_t drops[2];
    int64_t deadline[2];
    char *bt_peer;
    QEMUTimer *coex_timer;
    unsigned bt_flags;
    uint16_t bt_tx, bt_rx;
    bool bt_queried;
    uint8_t bt_lna;
    uint8_t tdma[5];
    uint8_t bt_power, bt_ignore, tdma_slot, slot_extend;
    uint32_t coex_channel, toggle[2];
    uint8_t lte[256][4];
    RtwGroup peers;
    unsigned ad_len;
    uint8_t ad[1024];
    uint8_t scan_list[256 * 7];
    unsigned scan_len, scan_page;
    /* Four scan SSIDs, with one probe template per band (rtw88/fw.c). */
    struct {
        uint8_t page, frame[26 + 32];
        unsigned len;
    } probes[8];
    unsigned probe_count;
    QEMUTimer *announce;
    uint16_t id;
    bool legacy;
    uint32_t txptr[6], rx_index;
    NICConf conf;
    NICState *nic;
    QEMUTimer *beacon, *tune;
    QEMUTimer *tx_report;
    uint64_t pending_reports;
    uint64_t pci_reports[6];
    uint8_t channel;
    uint8_t bssid[6], station[6];
    uint16_t tag, seq;
    Environment air;
    bool irq, authorized;
    uint64_t rxpn;
    uint8_t cam[32][32];
    uint8_t rx_cipher;
    int auth_fd;
    int64_t next_start;
    uint32_t wake_cam[256];
    bool wake_rx;
    uint8_t wow, remote_wake;
    uint8_t regs[0x10000];
    uint8_t dbi[4096];
    uint8_t efuse[80];
} Rtw88;

struct RtwPCI {
    PCIDevice parent_obj;
    Rtw88 radio;
};

struct RtwUSB {
    USBDevice parent_obj;
    Rtw88 radio;
    USBDesc desc;
    USBDescDevice high;
    USBDescConfig config;
    bool resuming;
};

struct RtwSD {
    DeviceState parent_obj;
    Rtw88 radio;
    uint8_t cccr[0x400], local[0x100], buf[0x10000];
    unsigned len, pos, addr, fn;
    bool incr, wr;
};

static Rtw88 *radio(Object *obj)
{
    if (object_dynamic_cast(obj, TYPE_RTW_SD)) {
        return &RTW_SD(obj)->radio;
    }
    if (object_dynamic_cast(obj, TYPE_RTW_USB)) {
        return &RTW_USB(obj)->radio;
    }
    return &RTW_PCI(obj)->radio;
}

static bool single_band(const Rtw88 *s)
{
    return s->id == 0xd723 || s->id == 0xb703 || s->id == 0xb723;
}

static void rtw_auth_close(Rtw88 *s);

static void rtw_clear_reports(Rtw88 *s)
{
    timer_del(s->tx_report);
    g_queue_clear_full(&s->fw_events, (GDestroyNotify)g_bytes_unref);
    s->pending_reports = 0;
    memset(s->pci_reports, 0, sizeof(s->pci_reports));
}

/* RF_T_METER is a six-bit calibration code, not degrees Celsius. */
#define RTW_THERMAL_REF 32

static void rtw_reset(DeviceState *dev)
{
    Rtw88 *s = radio(OBJECT(dev));
    rtw_auth_close(s);
    g_queue_clear_full(&s->incoming, (GDestroyNotify)g_byte_array_unref);
    timer_del(s->beacon);
    timer_del(s->tune);
    rtw_clear_reports(s);
    timer_del(s->announce);
    s->ad_len = 0;
    s->scan_len = 0;
    s->probe_count = 0;
    s->next_start = 0;
    s->channel = 0;
    s->rx_index = 0;
    memset(s->txptr, 0, sizeof(s->txptr));
    s->tag = 0;
    s->irq = false;
    memset(s->bssid, 0, 6);
    memset(s->cam, 0, sizeof(s->cam));
    memset(s->dbi, 0, sizeof(s->dbi));
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->wake_cam, 0, sizeof(s->wake_cam));
    s->wow = s->remote_wake = 0;
    memset(s->lte, 0, sizeof(s->lte));
    s->bt_flags = 0;
    s->bt_queried = false;
    s->bt_lna = 0;
    memset(s->tdma, 0, sizeof(s->tdma));
    s->bt_power = s->bt_ignore = s->tdma_slot = s->slot_extend = 0;
    s->coex_channel = s->toggle[0] = s->toggle[1] = 0;
    s->regs[0x7c3] = s->regs[0x1703] = BIT(5);
    if (s->bt_peer) {
        s->regs[0x6a] |= BIT(2);
        s->regs[0xaa] = BIT(1);
        timer_mod(s->coex_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);
    }
    s->regs[0x41b] = BIT(0); /* MGQ_CPU_EMPTY */
    s->regs[6] = 2;
    s->regs[0x100] = 0xea;
    if (s->id == 0x8812 || s->id == 0x8821) {
        /* rtw88xxa checks TXPKT_EMPTY before switching to 5 GHz. */
        s->regs[0x41a] = 0x30;
    }
    stl_le_p(s->regs + 0xf0, (s->id == 0xc821 || single_band(s) ||
                            s->id == 0x8821) ? 0x3000 : 0x08003000);
    /* Match the factory baseline at reset, before the first RF trigger. */
    if (s->id == 0xc822) {
        stl_le_p(s->regs + 0x3d08, RTW_THERMAL_REF << 1);
        stl_le_p(s->regs + 0x4d08, RTW_THERMAL_REF << 1);
    } else if (!single_band(s)) {
        stl_le_p(s->regs + 0x2908, RTW_THERMAL_REF << 10);
    }
    /* Unity digital gain (Q10) and completed calibration. */
    stl_le_p(s->regs + 0x1bfc, 0x84000000);
}

static uint64_t rtw_read(void *opaque, hwaddr addr, unsigned size)
{
    Rtw88 *s = opaque;
    return ldn_le_p(s->regs + addr, size);
}

static void rtw_irq(Rtw88 *s)
{
    PCIDevice *pci = s->pci;
    uint8_t *r = s->regs;
    bool pending = (ldl_le_p(r + 0xb0) & ldl_le_p(r + 0xb4)) ||
                   (ldl_le_p(r + 0x10b8) & ldl_le_p(r + 0x10bc));

    if (!pci) {
        return;
    }
    if (msi_enabled(pci)) {
        if (pending && !s->irq) {
            msi_notify(pci, 0);
        }
    } else {
        pci_set_irq(pci, pending);
    }
    s->irq = pending;
}

/* PCI descriptors hold unsigned addresses. ldl_le_p returns signed int. */
static dma_addr_t rtw_dma32(const void *ptr)
{
    return (uint32_t)ldl_le_p(ptr);
}

static bool rtw_rx(Rtw88 *s, const uint8_t *pkt, size_t len, int channel,
                   int signal)
{
    PCIDevice *pci = s->pci;
    uint8_t *r = s->regs;
    unsigned count = lduw_le_p(r + 0x382) & 0xfff;
    unsigned pos = lduw_le_p(r + 0x3b6);
    dma_addr_t base = rtw_dma32(r + 0x338);
    uint8_t bd[8], hdr[56] = { 0 };
    unsigned offset = channel ? sizeof(hdr) : 24;
    dma_addr_t dst;

    if (channel) {
        stl_le_p(hdr, len | (4 << 16) | (1 << 26) | (1 << 27));
        if (len > 2 && (pkt[1] & 0x40)) {
            hdr[2] |= s->rx_cipher << 4;
            hdr[3] &= ~8;
        }
        hdr[12] = 4;
        hdr[24] = 1;
        hdr[25] = hdr[26] = 110 + signal;
        hdr[30] = channel;
        if (s->id == 0xb723 || s->id == 0xb703) {
            /* phy_status_8723x has separate AGC and OFDM PWDB scales. */
            hdr[24] = (110 + signal) / 2;
            hdr[28] = (110 + signal) * 2;
        }
        if (s->id == 0x8812 || s->id == 0x8821 || s->id == 0x8813) {
            hdr[24] = hdr[25] = hdr[47] = hdr[48] = 110 + signal;
        }
    } else {
        stl_le_p(hdr, len);
        stl_le_p(hdr + 8, 1 << 28);
    }
    if (s->usb || s->sd) {
        GByteArray *msg;

        if (s->incoming.length >= 128) {
            return false;
        }
        msg = g_byte_array_sized_new(offset + len);
        g_byte_array_append(msg, hdr, offset);
        g_byte_array_append(msg, pkt, len);
        g_queue_push_tail(&s->incoming, msg);
        if (s->sd) {
            sd_irq(s->sd);
        } else {
            usb_wakeup(usb_ep_get(s->usb, USB_TOKEN_IN, 1), 0);
        }
        return true;
    }
    if (s->legacy) {
        uint8_t desc[32];
        base = rtw_dma32(r + 0x340);
        dma_addr_t ptr = base + s->rx_index * sizeof(desc);

        if (!base || pci_dma_read(pci, ptr, desc,
                         sizeof(desc)) != MEMTX_OK ||
            !(desc[3] & 0x80) ||
            (lduw_le_p(desc) & 0x3fff) < len + offset - 24) {
            return false;
        }
        dst = rtw_dma32(desc + 24);
        hdr[3] |= desc[3] & 0x40;
        if (pci_dma_write(pci, dst, hdr + 24, offset - 24) != MEMTX_OK ||
            pci_dma_write(pci, dst + offset - 24, pkt, len) != MEMTX_OK ||
            pci_dma_write(pci, ptr, hdr, 24) != MEMTX_OK) {
            return false;
        }
        s->rx_index = (desc[3] & 0x40) ? 0 : (s->rx_index + 1) % 512;
        r[0xb4] |= 1;
        return true;
    }
    if (!base || pos >= count || (pos + 1) % count == lduw_le_p(r + 0x3b4) ||
        pci_dma_read(pci, base + pos * 8, bd, 8) != MEMTX_OK ||
        (lduw_le_p(bd) & 0x3fff) < offset + len) {
        return false;
    }
    dst = rtw_dma32(bd + 4);
    stw_le_p(bd + 2, s->tag);
    if (pci_dma_write(pci, dst, hdr, offset) != MEMTX_OK ||
        pci_dma_write(pci, dst + offset, pkt, len) != MEMTX_OK ||
        pci_dma_write(pci, base + pos * 8 + 2, bd + 2, 2) != MEMTX_OK) {
        return false;
    }
    s->tag = (s->tag + 1) & 8191;
    stw_le_p(r + 0x3b6, (pos + 1) % count);
    r[0xb4] |= 1;
    return true;
}

/*
 * All over-the-air buffers reserve four trailing bytes for the FCS.
 * rtw88/main.c enables REG_RCR.APP_FCS and sets RX_INCLUDES_FCS.
 * Firmware notifications use rtw_rx directly and have no 802.11 trailer.
 */
static void rtw_rx_frame(Rtw88 *s, uint8_t *pkt, size_t len,
                         int channel, int signal)
{
    if (s->regs[0x60b] & BIT(7)) {
        stl_le_p(pkt + len - 4, crc32(0, pkt, len - 4));
    } else {
        len -= 4;
    }
    rtw_rx(s, pkt, len, channel, signal);
}

/*
 * rtw88 waits for C2H completions even if data traffic filled the RX ring.
 * Keep the latest pending state per event (per MAC ID for RA reports),
 * bounding the queue independently of the number of mailbox writes.
 */
static void rtw_drop_event(Rtw88 *s, uint8_t id, uint8_t macid)
{
    for (GList *it = s->fw_events.head; it; it = it->next) {
        GBytes *event = it->data;
        const uint8_t *data = g_bytes_get_data(event, NULL);

        if (data[0] == id && (id != 0x0c || data[3] == macid) &&
            (id != 9 || data[2] == macid)) {
            g_queue_delete_link(&s->fw_events, it);
            g_bytes_unref(event);
            break;
        }
    }
}

static void rtw_event(Rtw88 *s, const uint8_t *data, size_t len)
{
    if (data[0] != 0x0b || s->fw_events.length >= 128) {
        /* BT status and TDMA acknowledgements share C2H 9. */
        rtw_drop_event(s, data[0], data[0] == 9 ? data[2] : data[3]);
    }
    if (s->fw_events.length || !rtw_rx(s, data, len, 0, 0)) {
        g_queue_push_tail(&s->fw_events, g_bytes_new(data, len));
    }
}

/* Shared radio status. Bits 0..7 follow rtw88/main.h COEX_INFO_*. */
static unsigned rtw_bt_flags(Rtw88 *s)
{
    if (!s->bt_peer) {
        return 0;
    }
    Object *peer = object_resolve_path(s->bt_peer, NULL);
    g_autofree char *v = peer ?
        object_property_get_str(peer, "coex-state", NULL) : NULL;

    unsigned flags, tx, rx;

    if (!v || sscanf(v, "%u:%u:%u", &flags, &tx, &rx) != 3) {
        return 0;
    }
    if (s->regs[0x100] != 0xea) {
        uint8_t *stat = s->regs + ((flags & BIT(5)) ? 0x770 : 0x774);

        stw_le_p(stat, lduw_le_p(stat) + tx - s->bt_tx);
        stw_le_p(stat + 2, lduw_le_p(stat + 2) + rx - s->bt_rx);
    }
    s->bt_tx = tx;
    s->bt_rx = rx;
    return flags;
}

static void rtw_bt_report(Rtw88 *s, unsigned source)
{
    uint8_t info[9] = { 9, 0, source, s->bt_flags, 0, 30 };

    rtw_event(s, info, sizeof(info));
}

static void rtw_coex_tick(void *opaque)
{
    Rtw88 *s = opaque;
    unsigned flags = rtw_bt_flags(s);
    bool changed = flags != s->bt_flags;

    s->bt_flags = flags;
    if (changed && flags && s->bt_queried && s->regs[0x100] != 0xea) {
        rtw_bt_report(s, 2);
        rtw_irq(s);
    }
    timer_mod(s->coex_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);
}

/* rtw88/util.c issues byte-lane writes (notably 0xc0020038 for IQK). */
static void rtw_lte_access(Rtw88 *s, unsigned base)
{
    uint8_t *ctrl = s->regs + base;
    unsigned index = lduw_le_p(ctrl);

    if (index < ARRAY_SIZE(s->lte)) {
        if ((ctrl[3] & 0xc0) == 0xc0) {
            for (unsigned i = 0; i < 4; i++) {
                if (ctrl[2] & BIT(i)) {
                    s->lte[index][i] = ctrl[4 + i];
                }
            }
        } else if (ctrl[3] & BIT(7)) {
            memcpy(ctrl + 8, s->lte[index], 4);
        }
    }
}

static void rtw_coex_cmd(Rtw88 *s, const uint8_t *cmd)
{
    /* coex.c consumes seven BT info bytes and eight MP response bytes. */
    s->bt_flags = rtw_bt_flags(s);
    switch (cmd[0]) {
    case 0x60: {
        /* coex.c expects COEX_BTINFO_SRC_H2C60 and five TDMA bytes. */
        uint8_t ack[9] = { 9, 0, 5 };

        memcpy(s->tdma, cmd + 1, 3);
        memcpy(s->tdma + 3, cmd + 0x20, 2);
        memcpy(ack + 3, s->tdma, sizeof(s->tdma));
        rtw_event(s, ack, sizeof(ack));
        break;
    }
    case 0x62:
        s->bt_power = cmd[1];
        break;
    case 0x63:
        s->bt_ignore = cmd[1] & 1;
        break;
    case 0x66:
        s->coex_channel = ldl_le_p(cmd) >> 8;
        break;
    case 0x69:
        /* Capture firmware policy without imposing an implicit speed cap. */
        switch (cmd[1]) {
        case 0x0b:
            s->tdma_slot = cmd[2];
            break;
        case 0x0c:
            s->slot_extend = !cmd[2];
            break;
        case 0x0d:
        case 0x07:
            s->toggle[cmd[1] == 7] = cmd[3] |
                (ldl_le_p(cmd + 0x20) << 8);
            break;
        }
        break;
    case 0x61:
        s->bt_queried = true;
        if (s->bt_flags) {
            rtw_bt_report(s, 1);
        }
        break;
    case 0x67: {
        uint8_t mp[10] = { 0x0b, 0, 1, cmd[1], cmd[2] };

        switch (cmd[2]) {
        case 0x00: /* Simulated patch revision */
            mp[5] = 1;
            break;
        case 0x2b: /* chip_info.bt_desired_ver */
            switch (s->id) {
            case 0xc822:
                mp[6] = 0x20;
                break;
            case 0xb822:
                mp[6] = 0x06;
                break;
            case 0xc821:
                mp[6] = 0x46;
                break;
            case 0x8821:
                mp[6] = 0x62;
                break;
            case 0xd723:
                mp[6] = 0x2f;
                break;
            case 0xb723:
                mp[6] = 0x6d;
                break;
            case 0xb703:
                mp[6] = 0x1c;
                break;
            }
            break;
        case 0x2d:
            mp[5] = !!(s->bt_flags & BIT(2));
            break;
        case 0x32:
            s->bt_lna = cmd[3];
            break;
        }
        rtw_event(s, mp, sizeof(mp));
        break;
    }
    case 0x73: {
        uint8_t hid[10] = { 0x45, 0, 0x73, 6, cmd[1], 0,
                            0xff, 0xff, 0xff, 0xff };
        if (!cmd[1]) {
            for (unsigned i = 3; i <= 4; i++) {
                if (s->bt_flags & BIT(i + 8)) {
                    hid[6 + hid[5]++] = i;
                }
            }
        } else if (cmd[1] == 1) {
            hid[5] = cmd[2];
            hid[6] = 0;
            memcpy(hid + 7, cmd[2] == 3 ? "KBD" : "MSE", 3);
        } else {
            break;
        }
        rtw_event(s, hid, sizeof(hid));
        break;
    }
    }
}

static void default_air(Environment *air)
{
    static const int channels[] = {
        1, 6, 11, 1, 6, 11, 36, 40, 44, 48, 36, 40
    };

    air->count = ARRAY_SIZE(channels);
    for (unsigned i = 0; i < air->count; i++) {
        AccessPoint *ap = &air->ap[i];
        g_autofree char *mode = g_ascii_strup(security_names[i % 6], -1);

        ap->security = i % 6;
        if (ap->security != OPEN_AP) {
            pstrcpy(ap->password, sizeof(ap->password), RTW_DEFAULT_PASSWORD);
        }
        ap->channel = channels[i];
        ap->signal = -30 - 5 * i;
        ap->mac[0] = 2;
        ap->mac[1] = 0x88;
        ap->mac[5] = i + 1;
        snprintf(ap->ssid, sizeof(ap->ssid), "RTW88-%s-%s",
                 ap->channel <= 14 ? "2G4" : "5G", mode);
    }
}

static bool wep_key_matches(Rtw88 *s, AccessPoint *ap)
{
    unsigned keylen = strlen(ap->password);
    uint16_t ctrl = lduw_le_p(s->cam[0]);

    return (ctrl & 0x8000) && ((ctrl >> 2) & 7) == (keylen == 5 ? 1 : 5) &&
           !memcmp(s->cam[0] + 8, ap->password, keylen);
}

static char *air_json(Object *obj, bool runtime)
{
    Rtw88 *s = radio(obj);
    Environment *air = &s->air;
    g_autoptr(QList) list = qlist_new();

    for (unsigned i = 0; i < air->count; i++) {
        AccessPoint *ap = &air->ap[i];
        g_autofree char *addr = qemu_mac_strdup_printf(ap->mac);
        QDict *d = qdict_new();

        qdict_put_str(d, "ssid", ap->ssid);
        qdict_put_str(d, "bssid", addr);
        qdict_put_int(d, "channel", ap->channel);
        qdict_put_int(d, "rssi", ap->signal);
        qdict_put_str(d, "security", security_names[ap->security]);
        qdict_put_bool(d, "hidden", ap->hidden);
        if (runtime) {
            bool connected = !memcmp(s->bssid, ap->mac, 6) &&
                             (ap->security == OPEN_AP || s->authorized) &&
                             (ap->security != WEP_AP || wep_key_matches(s, ap));

            qdict_put_bool(d, "connected", connected);
            if (ap->security != OPEN_AP) {
                qdict_put_str(d, "password", ap->password);
            }
        }
        qlist_append(list, d);
    }
    return g_string_free(qobject_to_json(QOBJECT(list)), false);
}

static char *get_air(Object *obj, Error **errp)
{
    return air_json(obj, false);
}

static char *get_air_status(Object *obj, Error **errp)
{
    return air_json(obj, true);
}

static const char *const radio_keys[] = {
    "interference", "rx-loss", "tx-loss", "coex-rate",
};

static AccessPoint *rtw_find_ap(Rtw88 *s, const uint8_t *mac)
{
    for (unsigned i = 0; i < s->air.count; i++) {
        if (!memcmp(mac, s->air.ap[i].mac, 6)) {
            return &s->air.ap[i];
        }
    }
    return NULL;
}

static unsigned radio_channel(Rtw88 *s)
{
    AccessPoint *ap = rtw_find_ap(s, s->bssid);

    return ap ? ap->channel : s->channel;
}

static bool coex_busy(Rtw88 *s)
{
    unsigned ch = radio_channel(s);

    return ch && ch <= 14 && (s->bt_flags & 0xff);
}

static char *get_profile(Object *obj, Error **errp)
{
    Rtw88 *s = radio(obj);
    g_autoptr(QDict) d = qdict_new();

    for (unsigned i = 0; i < ARRAY_SIZE(radio_keys); i++) {
        qdict_put_int(d, radio_keys[i], s->profile[i]);
    }
    qdict_put_int(d, "channel", radio_channel(s));
    qdict_put_int(d, "wow", s->wow);
    qdict_put_int(d, "remote-wake", s->remote_wake);
    qdict_put_int(d, "wake-reason", s->regs[0x1c7]);
    qdict_put_int(d, "bt-flags", s->bt_flags);
    qdict_put_int(d, "tdma", ldl_le_p(s->tdma) | (uint64_t)s->tdma[4] << 32);
    qdict_put_int(d, "tdma-slot", s->tdma_slot);
    qdict_put_int(d, "slot-extend", s->slot_extend);
    qdict_put_int(d, "bt-power", s->bt_power);
    qdict_put_int(d, "bt-ignore", s->bt_ignore);
    qdict_put_int(d, "bt-lna", s->bt_lna);
    qdict_put_int(d, "coex-channel", s->coex_channel);
    qdict_put_int(d, "toggle-a", s->toggle[0]);
    qdict_put_int(d, "toggle-b", s->toggle[1]);
    qdict_put_int(d, "effective-rate", coex_busy(s) ? s->profile[3] : 0);
    qdict_put_int(d, "rx-drops", s->drops[0]);
    qdict_put_int(d, "tx-drops", s->drops[1]);
    return g_string_free(qobject_to_json(QOBJECT(d)), false);
}

static void set_profile(Object *obj, const char *value, Error **errp)
{
    Rtw88 *s = radio(obj);
    unsigned profile[ARRAY_SIZE(radio_keys)];

    if (!strcmp(value, "restore")) {
        memcpy(profile, s->startup, sizeof(profile));
    } else {
        QObject *data = qobject_from_json(value, errp);
        g_autoptr(QDict) d = qobject_to(QDict, data);

        if (!data) {
            return;
        }
        if (!d || qdict_size(d) != ARRAY_SIZE(radio_keys)) {
            if (!d) {
                qobject_unref(data);
            }
            error_setg(errp, "Expected all four radio settings");
            return;
        }
        for (unsigned i = 0; i < ARRAY_SIZE(radio_keys); i++) {
            int64_t n = qdict_get_try_int(d, radio_keys[i], -1);

            if (n < 0 || n > (i == 3 ? 1000000 : 100)) {
                error_setg(errp, "Invalid radio setting %s", radio_keys[i]);
                return;
            }
            profile[i] = n;
        }
    }
    if (!DEVICE(obj)->realized) {
        memcpy(s->startup, profile, sizeof(profile));
    }
    if (s->profile[3] != profile[3]) {
        memset(s->deadline, 0, sizeof(s->deadline));
    }
    memcpy(s->profile, profile, sizeof(profile));
}

/* Independent directional policers, kbit/s with one frame of burst credit. */
static bool radio_drop(Rtw88 *s, bool tx, size_t len)
{
    unsigned rate = s->profile[3];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if ((s->profile[0] && g_random_int_range(0, 100) < s->profile[0]) ||
        (s->profile[1 + tx] &&
         g_random_int_range(0, 100) < s->profile[1 + tx])) {
        s->drops[tx]++;
        return true;
    }
    if (rate && coex_busy(s)) {
        if (now < s->deadline[tx]) {
            s->drops[tx]++;
            return true;
        }
        s->deadline[tx] = now + DIV_ROUND_UP(len * 8000000ULL, rate);
    } else {
        s->deadline[tx] = 0;
    }
    return false;
}

static bool valid_channel(int64_t ch)
{
    return (ch >= 1 && ch <= 14) ||
           (ch >= 36 && ch <= 64 && !(ch % 4)) ||
           (ch >= 100 && ch <= 144 && !(ch % 4)) ||
           (ch >= 149 && ch <= 165 && (ch % 4) == 1);
}

static bool rtw_asleep(Rtw88 *s)
{
    return (s->wow & s->remote_wake & 1) && runstate_check(RUN_STATE_SUSPENDED);
}

static void rtw_wake(Rtw88 *s, uint8_t reason)
{
    s->regs[0x1c7] = reason;
    qemu_system_wakeup_request(QEMU_WAKEUP_REASON_OTHER, NULL);
}

static void set_wake_event(Object *obj, const char *value, Error **errp)
{
    Rtw88 *s = radio(obj);
    static const struct {
        const char *name;
        uint8_t mask;
        uint8_t reason;
    } events[] = {
        { "magic", BIT(2), 0x21 },
        { "disconnect", BIT(7), 0x10 },
        { "rekey-failure", BIT(6), 0x02 },
        { "pattern", BIT(1), 0x23 },
    };

    if (!rtw_asleep(s)) {
        error_setg(errp, "Guest has not armed WoWLAN and suspended");
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(events); i++) {
        if (!strcmp(events[i].name, value) && (s->wow & events[i].mask)) {
            rtw_wake(s, events[i].reason);
            return;
        }
    }
    if (!strcmp(value, "network") && (s->remote_wake & BIT(4))) {
        rtw_wake(s, 0x55);
        return;
    }
    error_setg(errp, "WoWLAN event not enabled by the guest");
}

static void set_air(Object *obj, const char *str, Error **errp)
{
    Environment air = { 0 };
    QObject *data = qobject_from_json(str, errp);
    g_autoptr(QList) list = qobject_to(QList, data);
    const QListEntry *entry;

    if (!data) {
        return;
    }
    if (!list) {
        qobject_unref(data);
        error_setg(errp, "Expected hotspot array");
        return;
    }
    if (qlist_size(list) > RTW_MAX_AP) {
        error_setg(errp, "Expected an array of up to %d hotspots", RTW_MAX_AP);
        return;
    }
    QLIST_FOREACH_ENTRY(list, entry) {
        QDict *d = qobject_to(QDict, qlist_entry_obj(entry));
        AccessPoint *ap = &air.ap[air.count];
        const char *ssid = d ? qdict_get_try_str(d, "ssid") : NULL;
        const char *mac = d ? qdict_get_try_str(d, "bssid") : NULL;
        const char *sec = d ? qdict_get_try_str(d, "security") : NULL;
        int64_t ch = d ? qdict_get_try_int(d, "channel", 0) : 0;
        int64_t signal = d ? qdict_get_try_int(d, "rssi", -50) : 0;

        if (!ssid || !*ssid || strlen(ssid) > 32 || !valid_channel(ch) ||
            signal < -100 || signal > -1 || !mac || strlen(mac) != 17 ||
            !sec || !g_regex_match_simple(
                "^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$", mac, 0, 0)) {
            error_setg(errp, "Invalid hotspot at index %u", air.count);
            return;
        }
        for (unsigned i = 0; i < 6; i++) {
            ap->mac[i] = g_ascii_xdigit_value(mac[3 * i]) * 16 +
                         g_ascii_xdigit_value(mac[3 * i + 1]);
        }
        if (is_multicast_ether_addr(ap->mac) ||
            !memcmp(ap->mac, (uint8_t[6]) { 0 }, 6)) {
            error_setg(errp, "Invalid BSSID %s", mac);
            return;
        }
        for (unsigned i = 0; i < air.count; i++) {
            if (!memcmp(ap->mac, air.ap[i].mac, 6)) {
                error_setg(errp, "Duplicate BSSID %s", mac);
                return;
            }
        }
        for (ap->security = 0; ap->security < SECURITY_COUNT; ap->security++) {
            if (!strcmp(sec, security_names[ap->security])) {
                break;
            }
        }
        if (ap->security == SECURITY_COUNT) {
            error_setg(errp, "Unknown security mode %s", sec);
            return;
        }
        const char *pw = qdict_get_try_str(d, "password");
        if (ap->security != OPEN_AP) {
            if (!pw) {
                pw = RTW_DEFAULT_PASSWORD;
            }
            size_t n = strlen(pw);
            if (strpbrk(pw, "\r\n") || n > 63 ||
                (ap->security == WEP_AP ? (n != 5 && n != 13) : n < 8)) {
                error_setg(errp, "Invalid hotspot password at %u", air.count);
                return;
            }
            pstrcpy(ap->password, sizeof(ap->password), pw);
        }
        pstrcpy(ap->ssid, sizeof(ap->ssid), ssid);
        ap->channel = ch;
        ap->signal = signal;
        ap->hidden = qdict_get_try_bool(d, "hidden", false);
        air.count++;
    }
    Rtw88 *s = radio(obj);
    /* Preserve association on signal-only edits. */
    for (unsigned i = 0; i < s->air.count; i++) {
        AccessPoint *old = &s->air.ap[i];
        if (memcmp(old->mac, s->bssid, 6)) {
            continue;
        }
        bool keep = false;
        for (unsigned j = 0; j < air.count; j++) {
            AccessPoint *next = &air.ap[j];
            if (!memcmp(next->mac, old->mac, 6) &&
                !strcmp(next->ssid, old->ssid) &&
                next->security == old->security &&
                !strcmp(next->password, old->password) &&
                next->channel == old->channel) {
                keep = true;
                break;
            }
        }
        if (!keep) {
            uint8_t deauth[30] = { 0xc0 };
            /*
             * A station using protected management frames can ignore a
             * plain deauth. Report the vanished AP through rtw88's
             * C2H_BCN_FILTER_NOTIFY / BCN_FILTER_CONNECTION_LOSS as well.
             */
            const uint8_t lost[8] = { 0x36, 0, 0, 1 };

            if (rtw_asleep(s) && (s->wow & BIT(7))) {
                rtw_wake(s, 0x10);
            }
            memcpy(deauth + 4, s->station, 6);
            memcpy(deauth + 10, old->mac, 6);
            memcpy(deauth + 16, old->mac, 6);
            stw_le_p(deauth + 22, s->seq++ << 4);
            deauth[24] = 3;
            rtw_rx_frame(s, deauth, sizeof(deauth), old->channel, old->signal);
            rtw_event(s, lost, sizeof(lost));
            rtw_irq(s);
            rtw_auth_close(s);
            timer_del(s->beacon);
            memset(s->bssid, 0, 6);
        }
        break;
    }
    s->air = air;
}

static void set_air_file(Object *obj, const char *file, Error **errp)
{
    g_autofree char *text = NULL;
    g_autoptr(GError) error = NULL;
    gsize len;

    if (!g_file_get_contents(file, &text, &len, &error)) {
        error_setg(errp, "Cannot read wireless configuration: %s",
                   error->message);
        return;
    }
    if (len > 65536) {
        error_setg(errp, "Wireless configuration exceeds 64 KiB");
        return;
    }
    set_air(obj, text, errp);
}

static size_t beacon_ies(uint8_t *p, const AccessPoint *ap, bool probe)
{
    static const uint8_t rates[] = { 0x82, 0x84, 0x8b, 0x96, 12, 24, 48, 108 };
    static const uint8_t rates5[] = { 0x8c, 18, 0x98, 36, 0xb0, 72, 96, 108 };
    static const uint8_t wpa[] = {
        221, 22, 0, 80, 242, 1, 1, 0, 0, 80, 242, 4,
        1, 0, 0, 80, 242, 4, 1, 0, 0, 80, 242, 2
    };
    static const uint8_t rsn[] = {
        48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4, 1, 0,
        0, 15, 172, 2, 0, 0
    };
    static const uint8_t mixed[] = {
        48, 24, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4, 2, 0,
        0, 15, 172, 2, 0, 15, 172, 8, 0x80, 0
    };
    uint8_t *start = p;
    size_t n = ap->hidden && !probe ? 0 : strlen(ap->ssid);

    *p++ = 0;
    *p++ = n;
    memcpy(p, ap->ssid, n);
    p += n;
    *p++ = 1;
    *p++ = 8;
    memcpy(p, ap->channel <= 14 ? rates : rates5, 8);
    p += 8;
    *p++ = 3;
    *p++ = 1;
    *p++ = ap->channel;
    if (!probe) {
        memcpy(p, (uint8_t[]){ 5, 4, 0, 1, 0, 0 }, 6);
        p += 6;
    }
    switch (ap->security) {
    case WPA_AP:
        memcpy(p, wpa, sizeof(wpa));
        p += sizeof(wpa);
        break;
    case WPA2_AP:
    case WPA3_AP:
        memcpy(p, rsn, sizeof(rsn));
        if (ap->security == WPA3_AP) {
            p[19] = 8; /* SAE */
            p[20] = 0xc0; /* Management frame protection required */
        }
        p += sizeof(rsn);
        break;
    case MIXED_AP:
        memcpy(p, mixed, sizeof(mixed));
        p += sizeof(mixed);
        break;
    default:
        break;
    }
    return p - start;
}

static void rtw_advertise(Rtw88 *s, const AccessPoint *ap, const uint8_t *sta)
{
    uint8_t pkt[160] = { 0x80 };

    if (sta) {
        pkt[0] = 0x50;
        memcpy(pkt + 4, sta, 6);
    } else {
        memset(pkt + 4, 0xff, 6);
    }
    memcpy(pkt + 10, ap->mac, 6);
    memcpy(pkt + 16, ap->mac, 6);
    stw_le_p(pkt + 22, s->seq++ << 4);
    stq_le_p(pkt + 24, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL));
    stw_le_p(pkt + 32, 100);
    stw_le_p(pkt + 34, 0x401 | (ap->security != OPEN_AP ? 0x10 : 0));
    size_t n = beacon_ies(pkt + 36, ap, sta != NULL);
    rtw_rx_frame(s, pkt, 36 + n + 4, ap->channel, ap->signal);
}

/*
 * mac80211 provides the CCMP header and PN, hardware appends the MIC.
 * Use OpenSSL for AES-CCM. Peers receive the protected MPDU for software
 * verification by mac80211, including replay checks.
 */
static bool peer_ccmp(Rtw88 *s, uint8_t *frame, size_t len)
{
    bool qos = frame[0] & 0x80;
    unsigned hdr = qos ? 26 : 24;
    bool group = frame[4] & 1;
    uint8_t aad[24], nonce[13];
    const uint8_t *key = NULL;
    EVP_CIPHER_CTX *ctx;
    int out;
    bool ok;

    if ((frame[1] & 3) == 3 || len <= hdr + 8) {
        return false;
    }
    const uint8_t *iv = frame + hdr;
    uint8_t *data = frame + hdr + 8;
    int size = len - hdr - 8;

    for (unsigned i = 0; i < ARRAY_SIZE(s->cam); i++) {
        unsigned ctrl = lduw_le_p(s->cam[i]);

        if ((ctrl & 0x805f) == (0x8010 | (group << 6) | (iv[3] >> 6)) &&
            (group || !memcmp(frame + 4, s->cam[i] + 2, 6))) {
            key = s->cam[i] + 8;
            break;
        }
    }
    if (!key) {
        return false;
    }
    nonce[0] = qos ? frame[24] & 15 : 0;
    memcpy(nonce + 1, frame + 10, 6);
    stl_be_p(nonce + 7, ldl_le_p(iv + 4));
    stw_be_p(nonce + 11, lduw_le_p(iv));
    aad[0] = frame[0] & 0x8f;
    aad[1] = frame[1] & (qos ? 0x47 : 0xc7);
    memcpy(aad + 2, frame + 4, 18);
    aad[20] = frame[22] & 15;
    aad[21] = 0;
    aad[22] = nonce[0];
    aad[23] = 0;

    ctx = EVP_CIPHER_CTX_new();
    ok = ctx && EVP_EncryptInit_ex(ctx, EVP_aes_128_ccm(), NULL, NULL, NULL) &&
         EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN,
                             sizeof(nonce), NULL) &&
         EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 8, NULL) &&
         EVP_EncryptInit_ex(ctx, NULL, NULL, key, nonce) &&
         EVP_EncryptUpdate(ctx, NULL, &out, NULL, size) &&
         EVP_EncryptUpdate(ctx, NULL, &out, aad, qos ? 24 : 22) &&
         EVP_EncryptUpdate(ctx, data, &out, data, size) && out == size &&
         EVP_EncryptFinal_ex(ctx, data + size, &out) && !out &&
         EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, 8, data + size);
    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

/* One private Linux abstract socket per member, no shared host interfaces. */
static void peer_send(Rtw88 *s, const uint8_t *frame, size_t length)
{
    uint8_t pkt[1 + RTW_MAX_MPDU];
    if (s->peers.peer_fd < 0 || length < 24 || length > sizeof(pkt) - 1 ||
        !s->channel) {
        return;
    }
    pkt[0] = s->channel;
    memcpy(pkt + 1, frame, length);
    if ((frame[0] & 0x7f) == 8 && (frame[1] & 0x40)) {
        if (length > sizeof(pkt) - 9 || !peer_ccmp(s, pkt + 1, length)) {
            return;
        }
        length += 8;
    }
    group_send(&s->peers, pkt, length + 1);
}

static void peer_read(void *opaque)
{
    Rtw88 *s = opaque;
    uint8_t pkt[1 + RTW_MAX_MPDU + 4] = { 0 };
    ssize_t len = group_read(&s->peers, pkt, sizeof(pkt) - 4);
    if (len < 25 || !valid_channel(pkt[0]) ||
        (single_band(s) && pkt[0] > 14) || s->regs[0x100] == 0xea) {
        return;
    }
    /* An incoming beacon must not tune an uninitialized receiver. */
    if (!s->channel || !(s->regs[0x100] & BIT(7))) {
        return;
    }
    if (pkt[1] != 0x80 && s->channel != pkt[0]) {
        return;
    }
    if ((pkt[1] & 0x7f) == 8 && radio_drop(s, false, len - 1)) {
        return;
    }
    s->rx_cipher = 0;
    rtw_rx_frame(s, pkt + 1, len + 3, pkt[0], -40);
    rtw_irq(s);
}

static void peer_beacon(void *opaque)
{
    Rtw88 *s = opaque;
    if (s->ad_len) {
        stw_le_p(s->ad + 22, s->seq++ << 4);
        stq_le_p(s->ad + 24, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL));
        peer_send(s, s->ad, s->ad_len);
        timer_mod(s->announce, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);
    }
}

static void peer_reserved(Rtw88 *s, const uint8_t *buf, size_t len)
{
    if (s->peers.peer_fd < 0 || len < 38 || buf[0] != 0x80 || buf[36] != 0) {
        return;
    }
    unsigned n = 36;
    len = MIN(len, sizeof(s->ad));
    while (n + 2 <= len && n + 2 + buf[n + 1] <= len) {
        if (n > 36 && buf[n] == 0) {
            break;
        }
        if ((buf[n] == 3 || buf[n] == 61) && buf[n + 1] &&
            valid_channel(buf[n + 2])) {
            s->channel = buf[n + 2];
        }
        n += 2 + buf[n + 1];
    }
    if (!s->channel) {
        s->channel = 1;
    }
    if (n > 38) {
        memcpy(s->ad, buf, n);
        s->ad_len = n;
        peer_beacon(s);
    }
}

static void rtw_reserved(Rtw88 *s, const uint8_t *buf, size_t len)
{
    /* fw.c writes the channel list last, then restores the FIFO boundary. */
    s->scan_page = lduw_le_p(s->regs + 0x204) & 0xfff;
    if (s->probe_count) {
        /*
         * The first page holds the outer TX descriptor. Each probe starts
         * one TX descriptor into its own page, cancelling that offset.
         */
        for (unsigned i = 0; i < s->probe_count; i++) {
            unsigned page = s->probes[i].page - s->probes[0].page;
            unsigned off = (page + 1) * 128;
            unsigned n = s->probes[i].len;

            if (n && off <= len && n <= len - off && buf[off] == 0x40 &&
                !s->probes[i].frame[0]) {
                memcpy(s->probes[i].frame, buf + off, n);
            }
        }
    }
    s->scan_len = len <= sizeof(s->scan_list) ? len : 0;
    memcpy(s->scan_list, buf, s->scan_len);
    peer_reserved(s, buf, len);
}

static void rtw_scan(Rtw88 *s, const uint8_t *cmd, unsigned len)
{
    static const uint8_t done[] = { 0xff, 0, 3, 4, 0, 0, 0, 0 };

    bool channels[256] = { false };
    bool active[256] = { false };
    unsigned boundary = lduw_le_p(s->regs + 0x204) & 0xfff;
    unsigned pos = 0;

    /* SCAN_OFFLOAD and CH_INFO fields from rtw88/fw.h. */
    if (len >= 13 && cmd[9] && lduw_le_p(cmd + 10) == s->scan_len &&
        boundary + cmd[12] == s->scan_page) {
        for (unsigned i = 0; i < cmd[9]; i++) {
            if (pos + 4 > s->scan_len) {
                goto done;
            }
            channels[s->scan_list[pos]] = true;
            active[s->scan_list[pos]] = (s->scan_list[pos + 3] & 0x7f) == 1;
            if (s->scan_list[pos + 3] & BIT(7)) {
                if (pos + 6 > s->scan_len) {
                    goto done;
                }
                pos += 2 + s->scan_list[pos + 5];
            }
            pos += 4;
        }
        if (pos != s->scan_len) {
            goto done;
        }
        for (unsigned i = 0; i < s->air.count; i++) {
            AccessPoint *ap = &s->air.ap[i];
            const uint8_t *sta = NULL;

            if (!channels[ap->channel]) {
                continue;
            }
            if (ap->hidden && active[ap->channel] && len >= 22 &&
                (cmd[20] & 0xf0) && s->probe_count &&
                cmd[21] == s->probes[0].page) {
                for (unsigned j = 0; j < s->probe_count; j++) {
                    const uint8_t *f = s->probes[j].frame;

                    if (f[0] == 0x40 && !f[24] && f[25] &&
                        s->probes[j].len >= 26 + f[25] &&
                        f[25] == strlen(ap->ssid) &&
                        !memcmp(f + 26, ap->ssid, f[25])) {
                        sta = f + 10;
                        break;
                    }
                }
            }
            rtw_advertise(s, ap, sta);
        }
    }
done:
    s->scan_len = 0;
    s->probe_count = 0;
    rtw_event(s, done, sizeof(done));
}

static void rtw_tuned(void *opaque)
{
    Rtw88 *s = opaque;

    if ((s->pci && !(s->regs[0xb0] & 1)) || s->regs[0x100] == 0xea) {
        return;
    }

    for (unsigned i = 0; i < s->air.count; i++) {
        const AccessPoint *ap = &s->air.ap[i];
        if (ap->channel == s->channel &&
            (!(s->regs[0x608] & BIT(7)) || !memcmp(ap->mac, s->bssid, 6))) {
            rtw_advertise(s, ap, NULL);
        }
    }
    rtw_irq(s);
}

static void rtw_heartbeat(void *opaque)
{
    Rtw88 *s = opaque;
    AccessPoint *ap = rtw_find_ap(s, s->bssid);

    if (ap) {
        rtw_advertise(s, ap, NULL);
        rtw_irq(s);
        timer_mod(s->beacon, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 102);
    }
}

static const uint8_t llc_hdr[] = { 0xaa, 0xaa, 3, 0, 0, 0 };

/* wow.c maps the Ethernet mask to LLC offsets, skipping both MACs. */
static bool rtw_match_wake_cam(Rtw88 *s, const uint8_t *frame, size_t len)
{
    unsigned type = is_broadcast_ether_addr(frame) ? BIT(26) :
                    (frame[0] & 1) ? BIT(25) : BIT(24);

    for (unsigned id = 0; id < 12; id++) {
        uint32_t *entry = s->wake_cam + 8 * id;
        uint16_t crc = 0xffff;
        bool complete = true;

        if (!(entry[4] & BIT(31)) || !(entry[4] & type)) {
            continue;
        }
        for (unsigned i = 6; i < 128; i++) {
            if (!(entry[i / 32] & BIT(i % 32))) {
                continue;
            }
            if (i + 6 >= len) {
                complete = false;
                break;
            }
            uint8_t c = frame[i + 6];
            for (unsigned j = 0; j < 8; j++) {
                bool bit = ((crc >> 15) ^ (c >> j)) & 1;

                crc = (crc << 1) ^ (bit ? 0x1021 : 0);
            }
        }
        if (complete && (uint16_t)(crc ^ 0xffff) == (entry[4] & 0xffff)) {
            return true;
        }
    }
    return false;
}

static ssize_t rtw_receive(NetClientState *nc, const uint8_t *frame, size_t len)
{
    Rtw88 *s = qemu_get_nic_opaque(nc);
    AccessPoint *ap = rtw_find_ap(s, s->bssid);
    uint8_t pkt[2400] = { 8, 2 };

    if (!ap || (ap->security != OPEN_AP && !s->authorized) || len < 14 ||
        len > sizeof(pkt) - 22 ||
        (!(frame[0] & 1) && memcmp(frame, s->station, 6))) {
        return len;
    }
    if (radio_drop(s, false, len)) {
        return len;
    }
    if (rtw_asleep(s)) {
        if ((s->wow & BIT(2)) && len >= 102) {
            uint8_t magic[102];

            memset(magic, 0xff, 6);
            for (int i = 6; i < sizeof(magic); i += 6) {
                memcpy(magic + i, s->station, 6);
            }
            if (memmem(frame, len, magic, sizeof(magic))) {
                rtw_wake(s, 0x21);
                return len;
            }
        }
        if ((s->wow & BIT(1)) && rtw_match_wake_cam(s, frame, len)) {
            rtw_wake(s, 0x23);
        }
        return len;
    }
    memcpy(pkt + 4, frame, 6);
    memcpy(pkt + 10, ap->mac, 6);
    memcpy(pkt + 16, frame + 6, 6);
    stw_le_p(pkt + 22, s->seq++ << 4);
    memcpy(pkt + 24, llc_hdr, sizeof(llc_hdr));
    memcpy(pkt + 30, frame + 12, len - 12);
    if (ap->security != OPEN_AP) {
        if (ap->security == WEP_AP) {
            if (len + 30 > sizeof(pkt)) {
                return len;
            }
            pkt[1] |= 0x40;
            memmove(pkt + 28, pkt + 24, len - 6);
            stl_le_p(pkt + 24, ++s->rxpn & 0xffffff);
            s->rx_cipher = strlen(ap->password) == 5 ? 1 : 5;
            rtw_rx_frame(s, pkt, len + 30, ap->channel, ap->signal);
            rtw_irq(s);
            return len;
        }
        s->rx_cipher = 4;
        if (len + 38 > sizeof(pkt)) {
            return len;
        }
        pkt[1] |= 0x40;
        uint64_t pn = ++s->rxpn;
        memmove(pkt + 32, pkt + 24, len - 6);
        stw_le_p(pkt + 24, pn);
        pkt[26] = 0;
        pkt[27] = 0x20 | ((frame[0] & 1) ? 0x40 : 0);
        stl_le_p(pkt + 28, pn >> 16);
        rtw_rx_frame(s, pkt, len + 38, ap->channel, ap->signal);
    } else {
        rtw_rx_frame(s, pkt, len + 22, ap->channel, ap->signal);
    }
    rtw_irq(s);
    return len;
}

static bool rtw_can_wake(NetClientState *nc)
{
    Rtw88 *s = qemu_get_nic_opaque(nc);

    /*
     * QEMU normally stops network delivery in S3. Only opt in for an
     * armed receive filter. Manually triggered events use a separate path.
     */
    return s->wake_rx && rtw_asleep(s) && (s->wow & (BIT(1) | BIT(2)));
}

static NetClientInfo rtw_net = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = rtw_receive,
    .can_wake = rtw_can_wake,
};

static void rtw_auth_close(Rtw88 *s)
{
    if (s->auth_fd >= 0) {
        qemu_set_fd_handler(s->auth_fd, NULL, NULL, NULL);
        close(s->auth_fd);
        s->auth_fd = -1;
    }
    s->authorized = false;
    s->rxpn = 0;
}

static void rtw_auth_send(Rtw88 *s, uint8_t kind, const uint8_t *data,
                          size_t length)
{
    uint8_t msg[4097];
    if (s->auth_fd < 0 || length > sizeof(msg) - 7) {
        return;
    }
    msg[0] = kind;
    if (kind == 2) {
        memcpy(msg + 1, s->station, 6);
    }
    unsigned off = kind == 2 ? 7 : 1;
    memcpy(msg + off, data, length);
    send(s->auth_fd, msg, off + length, MSG_NOSIGNAL);
}

static void rtw_auth_read(void *opaque)
{
    Rtw88 *s = opaque;
    AccessPoint *ap = rtw_find_ap(s, s->bssid);
    uint8_t buf[2400], rx[2450] = { 0 };
    ssize_t size = recv(s->auth_fd, buf, sizeof(buf), 0);
    size_t n = 0;

    if (size < 0 && (errno == EAGAIN || errno == EINTR)) {
        return;
    }
    if (size <= 0 || !ap) {
        rtw_auth_close(s);
        return;
    }
    if (buf[0] == 1 && size >= 25) {
        memcpy(rx, buf + 1, size - 1);
        n = size - 1;
        rtw_auth_send(s, 3, rx, n);
        if ((rx[0] == 0x10 || rx[0] == 0x30) && n == 30) {
            n += beacon_ies(rx + n, ap, true);
        }
    } else if (buf[0] == 2 && size >= 5) {
        rx[0] = 8;
        rx[1] = 2;
        memcpy(rx + 4, s->station, 6);
        memcpy(rx + 10, ap->mac, 6);
        memcpy(rx + 16, ap->mac, 6);
        memcpy(rx + 24, llc_hdr, 6);
        stw_be_p(rx + 30, 0x888e);
        memcpy(rx + 32, buf + 1, size - 1);
        n = size + 31;
    } else if ((buf[0] == 4 || buf[0] == 5) && size == 7 &&
               !memcmp(s->station, buf + 1, 6)) {
        s->authorized = buf[0] == 4;
        return;
    }
    if (n) {
        stw_le_p(rx + 22, s->seq++ << 4);
        rtw_rx_frame(s, rx, n + 4, ap->channel, ap->signal);
        rtw_irq(s);
    }
}

static void rtw_auth_start(Rtw88 *s, AccessPoint *ap, const uint8_t *sta)
{
#if defined(__linux__) && GLIB_CHECK_VERSION(2, 68, 0)
    int sock[2], dest = 3, cfg;
    const char *args[] = {
        "/usr/lib/kvm/rtw88-ap", "/proc/self/fd/0", NULL,
    };
    g_autofree char *mac = qemu_mac_strdup_printf(ap->mac);
    g_autoptr(GString) text = g_string_new(NULL);
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

    if (s->auth_fd >= 0 && !memcmp(s->station, sta, 6) &&
        !memcmp(s->bssid, ap->mac, 6)) {
        return;
    }
    if (now < s->next_start) {
        return;
    }
    s->next_start = now + 500;
    rtw_auth_close(s);
    g_string_append_printf(text,
        "driver=rtw88\ninterface=wifi\nbssid=%s\nhw_mode=%c\n"
        "channel=%d\nssid2=", mac, ap->channel <= 14 ? 'g' : 'a', ap->channel);
    for (unsigned i = 0; ap->ssid[i]; i++) {
        g_string_append_printf(text, "%02x", (uint8_t)ap->ssid[i]);
    }
    g_string_append(text, "\n");
    if (ap->security == WEP_AP) {
        g_string_append(text, "wep_default_key=0\nwep_key0=");
        for (unsigned i = 0; ap->password[i]; i++) {
            g_string_append_printf(text, "%02x", (uint8_t)ap->password[i]);
        }
        g_string_append(text, "\n");
    } else {
        g_string_append_printf(text, "wpa_passphrase=%s\n", ap->password);
        if (ap->security == WPA_AP) {
            g_string_append(text, "wpa=1\nwpa_key_mgmt=WPA-PSK\n"
                                  "wpa_pairwise=CCMP\n");
        } else {
            g_string_append(text, "wpa=2\nrsn_pairwise=CCMP\n");
            if (ap->security == WPA3_AP) {
                g_string_append(text, "wpa_key_mgmt=SAE\nieee80211w=2\n");
            } else if (ap->security == MIXED_AP) {
                g_string_append(text, "wpa_key_mgmt=WPA-PSK SAE\n"
                                      "ieee80211w=1\n");
            } else {
                g_string_append(text, "wpa_key_mgmt=WPA-PSK\n");
            }
        }
    }
    cfg = memfd_create("rtw88-ap", MFD_CLOEXEC);
    if (cfg < 0) {
        return;
    }
    if (write(cfg, text->str, text->len) != text->len ||
        socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sock)) {
        close(cfg);
        return;
    }
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    bool ok = g_spawn_async_with_pipes_and_fds(NULL, args, NULL,
        G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL, cfg, -1, -1, &sock[1], &dest,
        1, NULL, NULL, NULL, NULL, NULL);
    close(cfg);
    close(sock[1]);
    G_GNUC_END_IGNORE_DEPRECATIONS
    if (!ok) {
        close(sock[0]);
        return;
    }
    s->auth_fd = sock[0];
    fcntl(sock[0], F_SETFL, O_NONBLOCK);
    qemu_set_fd_handler(sock[0], rtw_auth_read, NULL, s);
    rtw_drop_event(s, 0x36, 0);
    memcpy(s->station, sta, 6);
    memcpy(s->bssid, ap->mac, 6);
    timer_mod(s->beacon, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 50);
#endif
}

static void rtw_frame(Rtw88 *s, const uint8_t *frame, size_t len)
{
    uint8_t resp[180] = { 0 };
    AccessPoint *ap;
    unsigned n = 0;

    if (len < 24) {
        return;
    }
    ap = rtw_find_ap(s, frame + 4);
    if (!ap) {
        if ((frame[0] & 0x7f) == 8 && radio_drop(s, true, len)) {
            return;
        }
        peer_send(s, frame, len);
    }
    if (frame[0] == 0x40) {
        /* Directed probes may disclose a hidden SSID to the requester. */
        if (len < 26 || frame[24] || frame[25] > len - 26) {
            return;
        }
        if (frame[4] == 0xff && !frame[25]) {
            rtw_tuned(s);
            return;
        }
        if (frame[4] == 0xff) {
            for (unsigned i = 0; i < s->air.count; i++) {
                AccessPoint *a = &s->air.ap[i];
                if (a->channel == s->channel && strlen(a->ssid) == frame[25] &&
                    !memcmp(a->ssid, frame + 26, frame[25])) {
                    ap = a;
                    break;
                }
            }
        }
        if (!ap || (ap->hidden && !frame[25]) ||
            (frame[25] && (frame[25] != strlen(ap->ssid) ||
                           memcmp(ap->ssid, frame + 26, frame[25])))) {
            return;
        }
    } else if (!ap) {
        return;
    } else if (ap->security != OPEN_AP) {
        if (frame[0] == 0xb0 && len >= 30 && frame[26] == 1) {
            rtw_auth_start(s, ap, frame + 10);
        }
        if (s->auth_fd < 0 || memcmp(s->station, frame + 10, 6) ||
            memcmp(s->bssid, ap->mac, 6)) {
            return;
        }
        if (frame[0] == 0xc0 || frame[0] == 0xa0) {
            rtw_auth_close(s);
            memset(s->bssid, 0, 6);
            timer_del(s->beacon);
            return;
        }
        if (!(frame[0] & 0x0c)) {
            rtw_auth_send(s, 1, frame, len);
            return;
        }
        unsigned off = frame[0] == 0x88 ? 26 : 24;
        /* WPA group-key replies can already carry an IV before LLC. */
        if (frame[1] & 0x40) {
            off += ap->security == WEP_AP ? 4 : 8;
        }
        if (len >= off + 8 && !memcmp(frame + off, llc_hdr, sizeof(llc_hdr)) &&
            lduw_be_p(frame + off + 6) == 0x888e) {
            rtw_auth_send(s, 2, frame + off + 8, len - off - 8);
            return;
        }
        if (ap->security == WEP_AP && !wep_key_matches(s, ap)) {
            return;
        }
        if (!s->authorized || !(frame[1] & 0x40)) {
            return;
        }
    }
    memcpy(resp + 4, frame + 10, 6);
    memcpy(resp + 10, ap->mac, 6);
    memcpy(resp + 16, ap->mac, 6);
    stw_le_p(resp + 22, s->seq++ << 4);
    switch (frame[0]) {
    case 0xb0: /* Open authentication */
        if (len < 30 || lduw_le_p(frame + 24) || frame[26] != 1) {
            return;
        }
        resp[0] = 0xb0;
        resp[26] = 2;
        n = 30;
        break;
    case 0x00: /* Association request */
    case 0x20: /* Reassociation request */
        resp[0] = frame[0] + 0x10;
        stw_le_p(resp + 24, 0x401);
        stw_le_p(resp + 28, 0xc001);
        n = 30 + beacon_ies(resp + 30, ap, true);
        rtw_auth_close(s);
        rtw_drop_event(s, 0x36, 0);
        memcpy(s->bssid, ap->mac, 6);
        memcpy(s->station, frame + 10, 6);
        timer_mod(s->beacon, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 50);
        break;
    case 0xc0:
    case 0xa0:
        memset(s->bssid, 0, 6);
        return;
    case 0x40:
        resp[0] = 0x50;
        stq_le_p(resp + 24, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL));
        stw_le_p(resp + 32, 100);
        stw_le_p(resp + 34, ap->security == OPEN_AP ? 0x401 : 0x411);
        n = 36 + beacon_ies(resp + 36, ap, true);
        break;
    case 0x08:
    case 0x88: {
        unsigned off = frame[0] == 0x88 ? 26 : 24;
        uint8_t eth[2400];
        if (frame[1] & 0x40) {
            off += ap->security == WEP_AP ? 4 : 8;
        }

        if ((frame[1] & 3) != 1 || len < off + 8 || len > sizeof(eth) ||
            memcmp(s->bssid, ap->mac, 6) || memcmp(frame + 10, s->station, 6) ||
            memcmp(frame + off, llc_hdr, sizeof(llc_hdr))) {
            return;
        }
        if (radio_drop(s, true, len)) {
            return;
        }
        memcpy(eth, frame + 16, 6);
        memcpy(eth + 6, frame + 10, 6);
        memcpy(eth + 12, frame + off + 6, len - off - 6);
        qemu_send_packet(qemu_get_queue(s->nic), eth, len - off + 6);
        return;
    }
    default:
        return;
    }
    rtw_rx_frame(s, resp, n + 4, ap->channel, ap->signal);
}

static void rtw_reports(void *opaque)
{
    Rtw88 *s = opaque;

    while (s->fw_events.length) {
        GBytes *event = g_queue_pop_head(&s->fw_events);
        size_t len;
        const uint8_t *data = g_bytes_get_data(event, &len);

        if (!rtw_rx(s, data, len, 0, 0)) {
            g_queue_push_head(&s->fw_events, event);
            rtw_irq(s);
            return;
        }
        g_bytes_unref(event);
    }
    while (s->pending_reports) {
        unsigned sn = ctz64(s->pending_reports);
        uint8_t status[10] = { 3, 0, 0, 0, 0, 0, 0, 0, sn << 2 };

        /* Keep CCX until the driver has returned an RX buffer. */
        s->pending_reports &= ~BIT_ULL(sn);
        if (!rtw_rx(s, status, sizeof(status), 0, 0)) {
            s->pending_reports |= BIT_ULL(sn);
            break;
        }
    }
    rtw_irq(s);
}

static void rtw_stream_resume_reports(Rtw88 *s)
{
    /* usb_wakeup can synchronously drain the endpoint in rtw_rx. */
    if ((s->pending_reports || s->fw_events.length) &&
        !timer_pending(s->tx_report)) {
        timer_mod(s->tx_report, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1);
    }
}

static void rtw_queue_report(Rtw88 *s, uint8_t seq)
{
    /*
     * rtw88 enqueues the skb on TX completion. Deliver CCX separately
     * so the driver can process the completion before the report.
     */
    if (!s->pending_reports) {
        timer_mod(s->tx_report, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 5);
    }
    s->pending_reports |= BIT_ULL(seq >> 2);
}

static void old_tx(Rtw88 *s, unsigned bits)
{
    static const int bases[] = { 0x338, 0x330, 0x328, 0x320, 0x318, 0x310 };
    uint8_t *r = s->regs;
    PCIDevice *pci = s->pci;

    for (unsigned q = 0; q < ARRAY_SIZE(bases); q++) {
        /* pci_old.c: MGMT and HI0 use kick bits 6 and 7. */
        unsigned irq = q < 4 ? 3 - q : q;

        if (!(bits & BIT(q < 4 ? q : q + 2))) {
            continue;
        }
        dma_addr_t base = rtw_dma32(r + bases[q]);
        dma_addr_t cursor = s->txptr[q] ? s->txptr[q] : base;
        for (int i = 0; cursor && i < 256; i++) {
            uint8_t bd[64], frame[RTW_MAX_MPDU];
            unsigned len;

            if (pci_dma_read(pci, cursor, bd, sizeof(bd)) != MEMTX_OK ||
                !(bd[3] & 0x80)) {
                break;
            }
            len = lduw_le_p(bd + 28);
            if (len <= sizeof(frame) &&
                pci_dma_read(pci, rtw_dma32(bd + 40), frame, len) == MEMTX_OK) {
                rtw_frame(s, frame, len);
            }
            if (bd[10] & 8) {
                s->pci_reports[irq] |= BIT_ULL(bd[24] >> 2);
            }
            bd[3] &= ~0x80;
            if (pci_dma_write(pci, cursor + 3, bd + 3, 1) != MEMTX_OK) {
                break;
            }
            cursor = rtw_dma32(bd + 48);
            r[0xb4] |= BIT(irq + 2);
        }
        s->txptr[q] = cursor;
    }
}

static void rtw_tx(Rtw88 *s, unsigned q)
{
    static const uint16_t regs[] = { 0x318, 0x320, 0x328, 0x330, 0x310, 0x340 };
    static const uint16_t sizes[] = {
        0x384, 0x386, 0x388, 0x38a, 0x380, 0x38c,
    };
    PCIDevice *pci = s->pci;
    /* RX occupies 0x3b4 between the management and high TX queues. */
    uint8_t *r = s->regs, *idx = r + (q == 5 ? 0x3b8 : 0x3a0 + 4 * q);
    unsigned count = lduw_le_p(r + sizes[q]) & 0xfff;
    unsigned end = lduw_le_p(idx);
    unsigned pos = lduw_le_p(idx + 2);
    dma_addr_t base = rtw_dma32(r + regs[q]);
    uint8_t bd[16], desc[32], frame[RTW_MAX_MPDU];

    if (!base || pos >= count || end >= count) {
        return;
    }
    for (; pos != end; pos = (pos + 1) % count) {
        size_t len;
        if (pci_dma_read(pci, base + pos * 16, bd, sizeof(bd)) != MEMTX_OK) {
            break;
        }
        len = lduw_le_p(bd + 8);
        if (len > sizeof(frame) ||
            pci_dma_read(pci, rtw_dma32(bd + 4), desc,
                         sizeof(desc)) != MEMTX_OK ||
            pci_dma_read(pci, rtw_dma32(bd + 12), frame, len) != MEMTX_OK) {
            continue;
        }

        rtw_frame(s, frame, len);
        if (desc[10] & 8) {
            s->pci_reports[q] |= BIT_ULL(desc[24] >> 2);
        }
    }
    stw_le_p(idx + 2, pos);
    r[0xb4] |= 1 << (q + 2);
}

static void rtw_fw_cmd(Rtw88 *s, const uint8_t *cmd, unsigned len)
{
    /* H2C_PKT_UPDATE_PKT includes the 48-byte TX descriptor. */
    if (lduw_le_p(cmd + 2) == 0x0c && len >= 12 && !cmd[10]) {
        unsigned size = lduw_le_p(cmd + 8);

        if (s->probe_count && cmd[11] <= s->probes[s->probe_count - 1].page) {
            s->probe_count = 0;
        }
        if (size >= 48 + 26 && s->probe_count < ARRAY_SIZE(s->probes)) {
            unsigned n = s->probe_count++;

            s->probes[n].page = cmd[11];
            s->probes[n].len = MIN(size - 48, sizeof(s->probes[n].frame));
            s->probes[n].frame[0] = 0;
        }
    }
    if (lduw_le_p(cmd + 2) == 0xe) {
        /* IQK completion: RF_DTXLOK on path A, or RPT_CIP on 8822C. */
        if (s->id == 0xc821 || s->id == 0xb822) {
            stl_le_p(s->regs + 0x2820, 0xabcde);
        } else {
            s->regs[0x2d9c] = 0xaa;
        }
    }
    if (lduw_le_p(cmd + 2) == 0x19) {
        rtw_drop_event(s, 0xff, 0); /* Superseded scan completion. */
        if (cmd[8] & 1) {
            rtw_scan(s, cmd, len);
        } else {
            s->scan_len = 0;
            s->probe_count = 0;
        }
    }
}

static void rtw_h2c(Rtw88 *s)
{
    PCIDevice *pci = s->pci;
    uint8_t *r = s->regs;
    unsigned count = lduw_le_p(r + 0x1328) & 0xfff;
    unsigned end = lduw_le_p(r + 0x132c);
    unsigned pos = lduw_le_p(r + 0x132e);
    dma_addr_t base = rtw_dma32(r + 0x1320);
    uint8_t bd[16], cmd[22];

    if (!base || pos >= count || end >= count) {
        return;
    }
    for (; pos != end; pos = (pos + 1) % count) {
        unsigned len;

        if (pci_dma_read(pci, base + pos * 16, bd, 16) != MEMTX_OK) {
            break;
        }
        len = MIN(lduw_le_p(bd + 8), sizeof(cmd));
        if (len < 9 || pci_dma_read(pci, rtw_dma32(bd + 12), cmd,
                                    len) != MEMTX_OK) {
            break;
        }
        rtw_fw_cmd(s, cmd, len);
    }
    stw_le_p(r + 0x132e, pos);
    r[0x10be] |= 1;
}

/* rtw88/ps.c: rtw_power_mode_change polls CPWM bit 7 for each ACK. */
static void rtw_power_ack(uint8_t *cpwm, uint8_t request)
{
    if (request & BIT(6)) {
        *cpwm = ((*cpwm ^ BIT(7)) & BIT(7)) | (request & 0x3f);
    }
}

static void rtw_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Rtw88 *s = opaque;
    uint8_t *r = s->regs;
    if (s->pci && addr == 0xb4) {
        /* The driver acknowledges each TX queue before retiring its skbs. */
        for (unsigned q = 0; q < ARRAY_SIZE(s->pci_reports); q++) {
            if (val & r[0xb4] & BIT(q + 2)) {
                s->pending_reports |= s->pci_reports[q];
                s->pci_reports[q] = 0;
            }
        }
    }
    if (addr == 0xb4 || addr == 0xbc || addr == 0x10bc) {
        val = ldn_le_p(r + addr, size) & ~val;
    }
    stn_le_p(r + addr, size, val);
    if (addr <= 0xaa && addr + size > 0xaa) {
        /* Wi-Fi writes its own scoreboard and reads the BT scoreboard. */
        r[0xaa] = s->bt_peer ? BIT(1) | !!(s->bt_flags & 0xff) : 0;
        r[0xab] = 0;
    }
    if (addr == 0x76e && (val & BIT(2))) {
        memset(r + 0x770, 0, 8);
    }
    if (addr <= 0x7c3 && addr + size > 0x7c3) {
        rtw_lte_access(s, 0x7c0);
    }
    if (addr <= 0x1703 && addr + size > 0x1703) {
        rtw_lte_access(s, 0x1700);
    }
    /* After TX processing, rtw88 unmasks interrupts and can match CCX. */
    if (s->pci && (s->pending_reports || s->fw_events.length) &&
        ((addr == 0xb0 && (val & 1)) ||
         (!s->legacy && addr == 0x3b4 && (r[0xb0] & 1)))) {
        rtw_reports(s);
    }
    if (size == 1 && s->pci && addr == 0x3d9) {
        rtw_power_ack(r + 0x3da, val);
    } else if (size == 1 && s->usb && addr == 0xfe58) {
        rtw_power_ack(r + 0xfe57, val);
    }
    if (s->legacy && addr == 0x300 && size == 2) {
        /* pci_old.c uses a single, unchained beacon descriptor. */
        if (val & BIT(4)) {
            dma_addr_t base = rtw_dma32(r + 0x308);
            uint8_t bd[44], frame[1024];

            if (base && pci_dma_read(s->pci, base, bd, sizeof(bd)) ==
                MEMTX_OK && (bd[3] & BIT(7))) {
                unsigned len = MIN(lduw_le_p(bd + 28), sizeof(frame));

                if (pci_dma_read(s->pci, rtw_dma32(bd + 40), frame,
                                 len) == MEMTX_OK) {
                    peer_reserved(s, frame, len);
                    bd[3] &= ~BIT(7);
                    pci_dma_write(s->pci, base + 3, bd + 3, 1);
                    r[0x20a] |= BIT(0);
                }
            }
        }
        old_tx(s, val);
    }
    if (s->legacy && addr == 0x340) {
        timer_del(s->tune);
        timer_del(s->beacon);
        rtw_clear_reports(s);
        s->rx_index = 0;
        memset(s->txptr, 0, sizeof(s->txptr));
    }
    /* CAM command and content registers, see rtw88/sec.c. */
    /* wow.c stops RX DMA before replacing the firmware and pattern CAM. */
    if (addr <= 0x286 && addr + size > 0x286) {
        if (r[0x286] & BIT(2)) {
            r[0x286] |= BIT(1);
        } else {
            r[0x286] &= ~BIT(1);
        }
    }
    if (addr <= 0x69b && addr + size > 0x69b && (r[0x69b] & BIT(7))) {
        if (r[0x69b] & BIT(6)) {
            memset(s->wake_cam, 0, sizeof(s->wake_cam));
        } else if (r[0x69a] & 1) {
            s->wake_cam[r[0x699]] = ldl_le_p(r + 0x69c);
        } else {
            stl_le_p(r + 0x69c, s->wake_cam[r[0x699]]);
        }
        r[0x69b] &= ~BIT(7);
    }
    if (addr <= 0x673 && addr + size > 0x673) {
        unsigned cmd = ldl_le_p(r + 0x670);
        unsigned index = (cmd >> 3) & 31;
        if (cmd & (1U << 30)) {
            memset(s->cam, 0, sizeof(s->cam));
        } else if ((cmd & (1U << 16)) && index < ARRAY_SIZE(s->cam)) {
            memcpy(s->cam[index] + (cmd & 7) * 4, r + 0x674, 4);
        }
        r[0x673] &= ~0x80;
    }
    r[0x1cc] = 0;
    r[0x1e7] |= 1;
    if (s->pci && !s->legacy && addr == 0x39c && val == UINT32_MAX) {
        rtw_clear_reports(s);
        s->tag = 0;
        memset(r + 0x3a0, 0, 28);
        memset(r + 0x132c, 0, 4);
    }
    if (s->pci && addr >= 0x3a0 && addr <= 0x3b0 && !(addr & 3)) {
        rtw_tx(s, (addr - 0x3a0) / 4);
    }
    if (s->pci && !s->legacy && addr == 0x3b8) {
        rtw_tx(s, 5);
    }
    if (s->pci && addr == 0x132c) {
        rtw_h2c(s);
    }
    if (addr >= 0x1d0 && addr <= 0x1dc && !(addr & 3)) {
        /* Disarming either WoW command ends the USB resume window. */
        if (s->usb && size == 4 && (val & 0xfe) == 0x80 && !(val & BIT(8))) {
            RTW_USB(s->usb)->resuming = false;
        }
        if (size == 4 && (val & 0xff) == 0x80) {
            s->wow = val >> 8;
            if (s->wow & 1) {
                r[0x1c7] = 0;
            } else {
                r[0x122] &= ~1;
                r[0x286] &= ~6;
            }
        } else if (size == 4 && (val & 0xff) == 0x81) {
            s->remote_wake = val >> 8;
        } else if (size == 4 && (((val & 0xff) >= 0x60 &&
                                 (val & 0xff) <= 0x69) ||
                                (val & 0xff) == 0x73)) {
            rtw_coex_cmd(s, r + addr);
        } else if (size == 4 && s->id == 0xc822 && (val & 0xff) == 0x6d) {
            /* rtw8822c_rfk_handshake waits on both start and finish. */
            r[0x49c] |= BIT(0);
        } else if (size == 4 && (val & 0xff) == 0x40) {
            /* H2C_CMD_RA_INFO: our AP advertises only legacy rates. */
            unsigned mask = lduw_le_p(r + addr + 0x20) & 0xfff;

            if (mask) {
                uint8_t ra[9] = { 0x0c, 0, 31 - clz32(mask), val >> 8 };

                rtw_event(s, ra, sizeof(ra));
            }
        } else if (size == 4 && (val & 0x1ff) == 0x159) {
            rtw_drop_event(s, 0x38, 0);
        } else if (size == 4 && (val & 0x1ff) == 0x59) {
            uint8_t density[8] = { 0x38, 0, s->air.count };
            rtw_event(s, density, sizeof(density));
        } else if (size == 4 && (val & 0xff) == 0x20 && (val & 0x7f00)) {
            rtw_drop_event(s, 0x32, 0);
        } else if (size == 4 && (val & 0x7fff) == 0x20) {
            /*
             * SET_PWR_MODE active: clear TCR power management and send
             * C2H_WLAN_RFON for drivers using the event-based LPS check.
             */
            uint8_t rfon[8] = { 0x32 };

            r[0x604] &= ~BIT(7);
            rtw_event(s, rfon, sizeof(rfon));
        }
    }
    rtw_irq(s);
    if (addr < 0x34 && addr + size > 0x33 && !(r[0x33] & 0x80)) {
        unsigned off = lduw_le_p(r + 0x31) & 0x3ff;
        r[0x30] = off < sizeof(s->efuse) ? s->efuse[off] : 0xff;
        r[0x33] |= 0x80;
    }
    if (r[0x3f2] & 3) {
        unsigned ctrl = lduw_le_p(r + 0x3f0);
        unsigned index = ctrl & 0xffc;
        for (int i = 0; i < 4; i++) {
            if ((r[0x3f2] & 1) && (ctrl & (0x1000 << i))) {
                s->dbi[index + i] = r[0x3e8 + i];
            }
            r[0x3ec + i] = s->dbi[index + i];
        }
        r[0x3f2] = 0;
    }
    r[0x3f8] &= ~0x20;
    if (s->id == 0x8812 || s->id == 0x8821) {
        /* REG_IQK_COM64 completes path A and, on 8812A, path B. */
        if (addr <= 0x983 && addr + size > 0x983 &&
            (r[0x983] == 0xfa || r[0x983] == 0xf8)) {
            for (int path = 0; path < (s->id == 0x8812 ? 2 : 1); path++) {
                uint8_t *end = r + 0xd00 + path * 0x40;

                stl_le_p(end, deposit32(ldl_le_p(end), 10, 1,
                                        r[0x983] == 0xf8));
            }
        }
        /*
         * rtw8812a and rtw8821a select TX X/Y (2/4) and RX X/Y (6/8)
         * via REG_RFECTL. Model a balanced path with unity X and zero Y.
         */
        if ((addr == 0xcb8 || (addr == 0xeb8 && s->id == 0x8812)) &&
            size == 4 && (val == 0x02000000 || val == 0x04000000 ||
                          val == 0x06000000 || val == 0x08000000)) {
            uint8_t *end = r + (addr == 0xcb8 ? 0xd00 : 0xd40);

            stl_le_p(end, deposit32(ldl_le_p(end), 16, 11,
                                    val & BIT(25) ? 0x200 : 0));
        }
    }
    if (single_band(s) && addr <= 0xe4b && addr + size > 0xe4b) {
        /* 8723x IQK uses unity X and zero Y for both signal paths. */
        bool done = r[0xe4b] == 0xf8;

        if (done || r[0xe4b] == 0xf9 || r[0xe4b] == 0xfa) {
            stl_le_p(r + 0xe94, done ? BIT(24) : 0);
            stl_le_p(r + 0xe9c, 0);
            stl_le_p(r + 0xea4, done ? BIT(24) : 0);
            stl_le_p(r + 0xeac, done && s->id == 0xd723 ? BIT(26) : 0);
            if (s->id == 0xb703) {
                stl_le_p(r + 0xe90, done);
            }
        }
    }
    if (s->id == 0xc822 && size == 4 &&
        (addr == 0x1868 || addr == 0x4168 || addr == 0x1c3c)) {
        /*
         * rtw8822c_dac_cal_step3 samples the programmed I/Q offsets.
         * The ADC input is ideal, with no intrinsic DC offset.
         */
        unsigned sel = ldl_le_p(r + 0x1c3c);

        if ((sel & 0xff00) == 0x8000) {
            stl_le_p(r + 0x2dbc, 0);
        } else if ((sel & 0xff00) == 0x8100) {
            unsigned reg = addr == 0x1c3c ?
                (sel & BIT(17) ? 0x4168 : 0x1868) : addr;
            unsigned iq = ldl_le_p(r + reg);

            stl_le_p(r + 0x2dbc, ((iq & 0x3ff) << 12) |
                     ((iq >> 10) & 0x3ff));
        }
    }
    if (s->id == 0x8813 && addr == 0x1b00 && (val & 1)) {
        /* RTL8814A polls the command bit for LOK, TX IQK and RX IQK. */
        r[0x1b00] &= ~1;
    } else if (addr == 0x1b00 && (val & 1)) {
        r[0x2d9c] = 0x55;
    }
    if (addr == 0x1b10 && !(val & 0xff)) {
        r[0x2d9c] = 0;
    }
    if (addr == 0x1bfc) {
        stl_le_p(r + 0x1bfc, 0x84000000);
    }
    /* rtw_phy_write_rf_reg_mix uses direct RF_CFGCH writes on 8822C. */
    if (size == 4 &&
        ((s->id == 0xc822 && addr == 0x3c60) ||
         ((addr == 0xc90 || addr == 0x840) && ((val >> 20) & 0xff) == 0x18)) &&
        valid_channel(val & 0xff) &&
        (!single_band(s) || (val & 0xff) <= 14)) {
        s->channel = val;
        /*
         * rtw_leave_ips restores the port after RF calibration. Do not
         * enqueue beacons for intermediate channels before that point.
         * Active probes still get immediate replies in rtw_frame().
         */
        if (ldl_le_p(r + 0x610) || lduw_le_p(r + 0x614)) {
            timer_mod(s->tune, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 25);
        }
    }
    if (s->id != 0xc822 && size == 4 && (addr == 0xc90 || addr == 0xe90)) {
        unsigned base = addr == 0xc90 ? 0x2800 : 0x2c00;
        stl_le_p(r + base + ((val >> 20) & 255) * 4, val & 0xfffff);
    }
    /* The RF data bits are read-only. Keep trigger and control bits. */
    if (s->id == 0xc822 && (addr == 0x3d08 || addr == 0x4d08)) {
        r[addr] = deposit32(r[addr], 1, 6, RTW_THERMAL_REF);
    } else if (s->id == 0x8812 || s->id == 0x8821) {
        /* rtw88xxa_phy_read_rf selects the PI or SI readback window. */
        if (addr == 0x8b0) {
            uint32_t sample = r[addr] == 0x42 ? RTW_THERMAL_REF << 10 : 0;

            stl_le_p(r + 0xd04, sample);
            stl_le_p(r + 0xd08, sample);
        }
    } else if (single_band(s)) {
        /* rtw_phy_read_rf_sipi latches the address on the rising edge. */
        if (addr <= 0x827 && addr + size > 0x827 && (r[0x827] & 0x80)) {
            uint32_t reg = extract32(ldl_le_p(r + 0x824), 23, 8);
            uint32_t sample = reg == 0x42 ? RTW_THERMAL_REF << 10 : 0;

            stl_le_p(r + 0x8a0, sample);
            stl_le_p(r + 0x8b8, sample);
        }
    } else if (s->id != 0xc822 && (addr == 0xc90 || addr == 0x2908)) {
        r[0x2909] = deposit32(r[0x2909], 2, 6, RTW_THERMAL_REF);
    }
    r[0x1e3] &= ~0xc0;
    r[0x7c3] |= 0x20;
    r[0x1703] |= 0x20;
    if (r[5] & 2) {
        timer_del(s->tune);
        timer_del(s->beacon);
        rtw_clear_reports(s);
        memset(r + 0x610, 0, 6);
        s->probe_count = 0;
        s->scan_len = 0;
        memset(s->bssid, 0, 6);
        r[0x100] = 0xea;
        stw_le_p(r + 0x80, 0);
    } else if (r[5] & 1) {
        r[0x100] = 0;
    }
    if (addr == 0x18b8 || addr == 0x41b8 ||
        addr == 0x18d4 || addr == 0x41d4) {
        unsigned base = (addr < 0x4000 ? 0x2800 : 0x4500);
        unsigned offset = base + ((addr & 0xff) == 0xb8 ? 0 : 0x2c);
        uint8_t iq = (r[addr + 7] >> 4) | (r[addr + 8] << 4);
        stl_le_p(r + offset + 8, 0x7fff86);
        stl_le_p(r + offset + 0x24, (uint32_t)iq << 19);
    }
    r[5] &= ~3;
    r[6] |= 2;
    r[0x120b] &= ~0x80;
    /*
     * TX runs synchronously. Report all reserved priority pages available
     * to rtw88/mac.c when flushing queues during scans and key changes.
     */
    if (addr >= 0x200 && addr < 0x240) {
        if (s->id == 0x8812 || s->id == 0x8821 || single_band(s)) {
            r[0x204] = r[0x200];
            r[0x205] = r[0x201];
            r[0x215] = r[0x214];
            r[0x217] = r[0x216];
        } else {
            for (unsigned i = 0x230; i < 0x240; i += 4) {
                stw_le_p(r + i + 2, lduw_le_p(r + i));
            }
        }
    }
    r[0x208] &= ~1;
    if (s->id == 0x8812 || s->id == 0x8821 || single_band(s)) {
        if (r[0x80] & 2) {
            r[0x80] |= 0xc4;
        }
        r[0x226] &= ~1;
    }
    if (r[0x81] & 0x40) {
        r[0x81] |= 0x80;
    }
    if (r[0x1a0] == 0xfd) {
        r[0x1a0] = 0x19;
    }
    if (r[0x383] & 0x10) {
        if (s->pci && !s->legacy) {
            uint8_t bd[16], buf[(1 + 8 * 4) * 128];
            dma_addr_t dma = rtw_dma32(r + 0x308);
            if (dma && pci_dma_read(s->pci, dma, bd, 16) == MEMTX_OK) {
                unsigned length = MIN(sizeof(buf), lduw_le_p(bd + 8));
                dma = rtw_dma32(bd + 12);
                if (pci_dma_read(s->pci, dma, buf, length) == MEMTX_OK) {
                    rtw_reserved(s, buf, length);
                }
            }
        }
        r[0x383] &= ~0x10;
        if (!s->legacy && !single_band(s)) {
            r[0x205] |= 0x80;
        }
        r[0x20a] |= 1;
    }
}

static const MemoryRegionOps rtw_ops = {
    .read = rtw_read,
    .write = rtw_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void rtw_net_init(Rtw88 *s, DeviceState *dev, unsigned mac_offset)
{
    uint8_t map[0x180];
    unsigned pos = 0;

    if (single_band(s)) {
        unsigned count = 0;
        for (unsigned i = 0; i < s->air.count; i++) {
            if (s->air.ap[i].channel <= 14) {
                s->air.ap[count++] = s->air.ap[i];
            }
        }
        s->air.count = count;
    }
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    memset(map, 0xff, sizeof(map));
    /* An erased meter disables rtw88 transmit power tracking. */
    if (s->id == 0xc822) {
        map[0xd0] = map[0xd1] = RTW_THERMAL_REF;
    } else {
        map[0xba] = RTW_THERMAL_REF;
    }
    map[0xca] = s->id == 0xb822 ? 3 : 0;
    map[8] = map[0xe] = 0;
    map[0xc1] = s->bt_peer ? 0x20 : 0;
    map[0xc3] = s->bt_peer && single_band(s) ? 1 : 0;
    s->coex_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, rtw_coex_tick, s);
    memcpy(map + mac_offset, s->conf.macaddr.a, 6);
    memset(s->efuse, 0xff, sizeof(s->efuse));
    for (unsigned off = 0; off < sizeof(map); off += 8) {
        if (ldq_le_p(map + off) == UINT64_MAX) {
            continue;
        }
        unsigned idx = off / 8;
        if (idx < 16) {
            s->efuse[pos++] = idx << 4;
        } else {
            s->efuse[pos++] = (idx << 5) | 15;
            s->efuse[pos++] = (idx >> 3) << 4;
        }
        memcpy(s->efuse + pos, map + off, 8);
        pos += 8;
    }
    s->nic = qemu_new_nic(&rtw_net, &s->conf, object_get_typename(OBJECT(dev)),
                          dev->id, &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
    s->announce = timer_new_ms(QEMU_CLOCK_VIRTUAL, peer_beacon, s);
    s->tx_report = timer_new_ms(QEMU_CLOCK_VIRTUAL, rtw_reports, s);
    s->tune = timer_new_ms(QEMU_CLOCK_VIRTUAL, rtw_tuned, s);
    s->beacon = timer_new_ms(QEMU_CLOCK_VIRTUAL, rtw_heartbeat, s);
}

static void rtw_realize(PCIDevice *pci, Error **errp)
{
    Rtw88 *s = &RTW_PCI(pci)->radio;
    s->pci = pci;
    static const struct {
        const char *name;
        uint16_t id;
    } chips[] = {
        { "8822ce", 0xc822 }, { "8822be", 0xb822 }, { "8821ce", 0xc821 },
        { "8814ae", 0x8813 }, { "8812ae", 0x8812 }, { "8821ae", 0x8821 },
        { "8723de", 0xd723 },
    };
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(chips); i++) {
        if (!s->chip || !strcmp(s->chip, chips[i].name)) {
            s->id = chips[i].id;
            s->legacy = s->id == 0x8812 || s->id == 0x8821;
            pci_set_word(pci->config + PCI_DEVICE_ID, chips[i].id);
            break;
        }
    }
    if (i == ARRAY_SIZE(chips)) {
        error_setg(errp, "Unknown RTW88 PCIe chipset %s", s->chip);
        return;
    }
    pci_config_set_interrupt_pin(pci->config, 1);
    pcie_endpoint_cap_init(pci, 0x70);
    if (msi_init(pci, 0x50, 1, true, false, errp) < 0) {
        return;
    }
    memory_region_init_io(&s->mmio, OBJECT(pci), &rtw_ops, s, TYPE_RTW_PCI,
                          sizeof(s->regs));
    if (!group_init(&s->peers, "wifi", peer_read, s, errp)) {
        return;
    }
    rtw_net_init(s, DEVICE(pci), s->id == 0xc822 ? 0x120 : 0xd0);
    pci_register_bar(pci, 2, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);
}

static void rtw_net_exit(Rtw88 *s)
{
    rtw_auth_close(s);
    g_queue_clear_full(&s->incoming, (GDestroyNotify)g_byte_array_unref);
    group_close(&s->peers);
    timer_free(s->announce);
    rtw_clear_reports(s);
    timer_free(s->coex_timer);
    timer_free(s->tx_report);
    timer_free(s->tune);
    timer_free(s->beacon);
    qemu_del_nic(s->nic);
}

static void rtw_exit(PCIDevice *pci)
{
    rtw_net_exit(&RTW_PCI(pci)->radio);
    msi_uninit(pci);
    pcie_cap_exit(pci);
}

static const Property rtw_props[] = {
    DEFINE_PROP_STRING("chip", RtwPCI, radio.chip),
    DEFINE_PROP_BOOL("wake-rx", RtwPCI, radio.wake_rx, false),
    DEFINE_PROP_STRING("bt-peer", RtwPCI, radio.bt_peer),
    DEFINE_PROP_STRING("group", RtwPCI, radio.peers.group),
    DEFINE_NIC_PROPERTIES(RtwPCI, radio.conf),
};

static const VMStateDescription vmstate_rtw = {
    .name = TYPE_RTW_PCI,
    .unmigratable = true,
};

static void rtw_pci_reset_hold(Object *obj, ResetType type)
{
    Rtw88 *s = radio(obj);

    /* wow.c reads the wake reason before switching back to normal firmware. */
    if (type != RESET_TYPE_WAKEUP || !(s->wow & s->remote_wake & 1)) {
        rtw_reset(DEVICE(obj));
    }
}

static void rtw_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);
    object_class_property_add_str(klass, "wake-event", NULL, set_wake_event);
    object_class_property_add_str(klass, "radio-profile", get_profile,
                                  set_profile);
    object_class_property_add_str(klass, "air", get_air, set_air);
    object_class_property_add_str(klass, "air-status", get_air_status, NULL);
    object_class_property_add_str(klass, "air-file", NULL, set_air_file);
    pc->vendor_id = 0x10ec;
    pc->device_id = 0xc822;
    pc->class_id = PCI_CLASS_NETWORK_OTHER;
    pc->realize = rtw_realize;
    pc->exit = rtw_exit;
    dc->vmsd = &vmstate_rtw;
    RESETTABLE_CLASS(klass)->phases.hold = rtw_pci_reset_hold;
    device_class_set_props(dc, rtw_props);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static void rtw_init(Object *obj)
{
    radio(obj)->peers.peer_fd = -1;
    radio(obj)->auth_fd = -1;
    default_air(&radio(obj)->air);
}

static const USBDescStrings usb_str = {
    [1] = "Realtek",
    [2] = "802.11 WLAN Adapter",
    [3] = "RTW88",
};

static const USBDescDevice usb_high = {
    .bcdUSB = 0x200,
    .bMaxPacketSize0 = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {{
        .bNumInterfaces = 1, .bConfigurationValue = 1,
        .bmAttributes = 0x80, .bMaxPower = 250, .nif = 1,
        .ifs = (USBDescIface[]) {{
            .bNumEndpoints = 5, .bInterfaceClass = 0xff,
            .bInterfaceSubClass = 0xff, .bInterfaceProtocol = 0xff,
            .eps = (USBDescEndpoint[]) {
                { .bEndpointAddress = 0x81, .bmAttributes = 2,
                  .wMaxPacketSize = 512 },
                { .bEndpointAddress = 2, .bmAttributes = 2,
                  .wMaxPacketSize = 512 },
                { .bEndpointAddress = 3, .bmAttributes = 2,
                  .wMaxPacketSize = 512 },
                { .bEndpointAddress = 4, .bmAttributes = 2,
                  .wMaxPacketSize = 512 },
                { .bEndpointAddress = 0x85, .bmAttributes = 3,
                  .wMaxPacketSize = 64, .bInterval = 4 },
            }
        } }
    } }
};

static void rtw_usb_control(USBDevice *dev, USBPacket *pkt, int req,
                            int value, int index, int length, uint8_t *data)
{
    Rtw88 *s = &RTW_USB(dev)->radio;

    if (usb_desc_handle_control(dev, pkt, req, value, index, length,
                                data) >= 0) {
        return;
    }
    if (value < 0 || length <= 0 || value + length > sizeof(s->regs)) {
        pkt->status = USB_RET_STALL;
        return;
    }
    if (req == 0xc005) {
        memcpy(data, s->regs + value, length);
    } else if (req == 0x4005) {
        if (length == 1 || length == 2 || length == 4) {
            rtw_write(s, value, ldn_le_p(data, length), length);
        } else if (value < 0x1000) {
            memcpy(s->regs + value, data, length);
        }
    } else {
        pkt->status = USB_RET_STALL;
        return;
    }
    pkt->actual_length = length;
}

static void rtw_stream_tx(Rtw88 *s, const uint8_t *data, unsigned length)
{
    unsigned desc = (s->id == 0xc822 || s->id == 0xb822 || s->id == 0xc821)
                    ? 48 : 40;
    while (length >= desc) {
        unsigned plen = lduw_le_p(data);
        unsigned qsel = data[5] & 31;
        unsigned offset = data[2] ? data[2] : desc;
        unsigned next;

        if (offset < desc || offset + plen > length) {
            return;
        }
        if (qsel == 16) {
            rtw_reserved(s, data + offset, plen);
            if (s->id != 0x8812 && s->id != 0x8821 && !single_band(s)) {
                s->regs[0x205] |= 0x80;
            }
            s->regs[0x20a] |= 1;
        } else if (qsel == 19 && plen >= 9) {
            rtw_fw_cmd(s, data + offset, plen);
        } else {
            rtw_frame(s, data + offset, plen);
            if (data[10] & 8) {
                rtw_queue_report(s, data[24]);
            }
        }
        next = ROUND_UP(offset + plen, 8);
        if (next >= length) {
            break;
        }
        data += next;
        length -= next;
    }
}

static void rtw_usb_data(USBDevice *dev, USBPacket *pkt)
{
    Rtw88 *s = &RTW_USB(dev)->radio;
    size_t len = pkt->iov.size;

    if (pkt->pid == USB_TOKEN_IN) {
        if (pkt->ep->nr != 1 || g_queue_is_empty(&s->incoming)) {
            pkt->status = USB_RET_NAK;
            return;
        }
        g_autoptr(GByteArray) msg = g_queue_pop_head(&s->incoming);
        usb_packet_copy(pkt, msg->data, MIN(msg->len, len));
        rtw_stream_resume_reports(s);
    } else if (pkt->pid == USB_TOKEN_OUT && len <= 65536) {
        g_autofree uint8_t *buf = g_malloc(len);
        usb_packet_copy(pkt, buf, len);
        rtw_stream_tx(s, buf, len);
    } else {
        pkt->status = USB_RET_STALL;
    }
}

static void rtw_usb_realize(USBDevice *dev, Error **errp)
{
    RtwUSB *u = RTW_USB(dev);
    Rtw88 *s = &u->radio;
    static const struct {
        const char *name;
        uint16_t pid, id, mac;
    } models[] = {
        { "8822cu", 0xc82c, 0xc822, 0x157 },
        { "8812cu", 0xc812, 0xc822, 0x157 },
        { "8822bu", 0xb82c, 0xb822, 0x107 },
        { "8812bu", 0xb812, 0xb822, 0x107 },
        { "8821cu", 0xc821, 0xc821, 0x107 },
        { "8811cu", 0xc811, 0xc821, 0x107 },
        { "8723du", 0xd723, 0xd723, 0x107 },
        { "8814au", 0x8813, 0x8813, 0xd8 },
        { "8812au", 0x8812, 0x8812, 0xd7 },
        { "8821au", 0x0821, 0x8821, 0x107 },
        { "8811au", 0x0811, 0x8821, 0x107 },
    };

    for (unsigned i = 0; i < ARRAY_SIZE(models); i++) {
        if (!s->chip || !strcmp(s->chip, models[i].name)) {
            s->id = models[i].id;
            s->usb = dev;
            u->high = usb_high;
            u->config = usb_high.confs[0];
            u->high.confs = &u->config;
            if (s->wake_rx && s->id == 0xc822) {
                u->config.bmAttributes |= USB_CFG_ATT_WAKEUP;
            }
            u->desc = (USBDesc) {
                .id = { 0xbda, models[i].pid, 0x200, 1, 2, 3 },
                .high = &u->high, .str = usb_str,
            };
            dev->usb_desc = &u->desc;
            usb_desc_create_serial(dev);
            usb_desc_init(dev);
            if (!group_init(&s->peers, "wifi", peer_read, s, errp)) {
                return;
            }
            rtw_net_init(s, DEVICE(dev), models[i].mac);
            rtw_reset(DEVICE(dev));
            return;
        }
    }
    error_setg(errp, "Unknown RTW88 USB chipset %s", s->chip);
}

static void rtw_usb_reset_hold(Object *obj, ResetType type)
{
    RtwUSB *u = RTW_USB(obj);

    u->resuming = type == RESET_TYPE_WAKEUP &&
                  (u->radio.wow & u->radio.remote_wake & 1);
}

static void rtw_usb_reset(USBDevice *dev)
{
    RtwUSB *u = RTW_USB(dev);

    /*
     * An armed radio stays powered while xHCI restores
     * the USB port. Keep association and wake reason until wow.c resumes.
     * Manual wake works even when wake-rx blocks network input.
     * Ordinary bus resets still reset the radio.
     */
    if (u->resuming && (u->radio.wow & u->radio.remote_wake & 1)) {
        return;
    }
    rtw_reset(DEVICE(dev));
}

static void rtw_usb_unrealize(USBDevice *dev)
{
    rtw_net_exit(&RTW_USB(dev)->radio);
}

static const Property usb_props[] = {
    DEFINE_PROP_STRING("chip", RtwUSB, radio.chip),
    DEFINE_PROP_BOOL("wake-rx", RtwUSB, radio.wake_rx, false),
    DEFINE_PROP_STRING("bt-peer", RtwUSB, radio.bt_peer),
    DEFINE_PROP_STRING("group", RtwUSB, radio.peers.group),
    DEFINE_NIC_PROPERTIES(RtwUSB, radio.conf),
};

static const VMStateDescription vmstate_usb_radio = {
    .name = TYPE_RTW_USB, .unmigratable = true,
};

static const VMStateDescription vmstate_sd_radio = {
    .name = TYPE_RTW_SD, .unmigratable = true,
};

static void rtw_usb_class_init(ObjectClass *klass, const void *data)
{
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);

    object_class_property_add_str(klass, "wake-event", NULL, set_wake_event);
    object_class_property_add_str(klass, "radio-profile", get_profile,
                                  set_profile);
    object_class_property_add_str(klass, "air", get_air, set_air);
    object_class_property_add_str(klass, "air-status", get_air_status, NULL);
    object_class_property_add_str(klass, "air-file", NULL, set_air_file);
    uc->product_desc = "RTW88 Wireless Adapter";
    uc->realize = rtw_usb_realize;
    uc->unrealize = rtw_usb_unrealize;
    uc->handle_reset = rtw_usb_reset;
    RESETTABLE_CLASS(klass)->phases.hold = rtw_usb_reset_hold;
    uc->handle_data = rtw_usb_data;
    uc->handle_control = rtw_usb_control;
    uc->handle_attach = usb_desc_attach;
    dc->vmsd = &vmstate_usb_radio;
    device_class_set_props(dc, usb_props);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static void sd_irq(RtwSD *sd)
{
    bool pending = sd->local[0x14] & 1 &&
                   !g_queue_is_empty(&sd->radio.incoming);
    SDBus *bus = SD_BUS(qdev_get_parent_bus(DEVICE(sd)));

    sd->cccr[5] = pending ? 2 : 0;
    sdbus_set_card_irq(bus, pending && (sd->cccr[4] & 3) == 3);
}

static uint8_t sd_byte(RtwSD *sd, unsigned fn, uint32_t addr, bool wr,
                       uint8_t v)
{
    Rtw88 *s = &sd->radio;
    uint8_t *l = sd->local;

    if (!fn) {
        if (addr >= sizeof(sd->cccr)) {
            return 0xff;
        }
        if (wr && addr < 0x200) {
            sd->cccr[addr] = v;
            if (addr == 2) {
                sd->cccr[3] = v & 2;
            }
            if (addr == 4) {
                sd_irq(sd);
            }
        }
        return sd->cccr[addr];
    }
    if (addr >= 0x10000) {
        if (wr) {
            rtw_write(s, addr & 0xffff, v, 1);
        }
        return s->regs[addr & 0xffff];
    }
    if (addr >= sizeof(sd->local)) {
        return 0;
    }
    if (wr) {
        l[addr] = v;
        if (addr == 0x80) {
            rtw_power_ack(l + 0x38, v);
        }
        if (addr == 0x14 || addr == 0x18) {
            sd_irq(sd);
        }
        if (addr == 0x42) {
            unsigned reg = lduw_le_p(l + 0x40);
            unsigned size = (v & 2) ? 4 : (v & 1) ? 2 : 1;

            if ((v & 8) && reg <= sizeof(s->regs) - 4) {
                memcpy(l + 0x44, s->regs + reg, 4);
            } else if ((v & 4) && reg <= sizeof(s->regs) - size) {
                rtw_write(s, reg, ldn_le_p(l + 0x44, size), size);
            }
            l[0x42] |= 16;
        }
    }
    switch (addr) {
    case 0x86:
        return (l[addr] & 1) ? 1 : 2;
    case 0x18:
        return !g_queue_is_empty(&s->incoming);
    case 0x1e:
        return s->id == 0xb723 ? 32 : 0;
    case 0x1c ... 0x1d: {
        GByteArray *pkt = g_queue_peek_head(&s->incoming);
        return pkt ? pkt->len >> ((addr - 0x1c) * 8) : 0;
    }
    case 0x20 ... 0x2b:
        return 0xff;
    default:
        return l[addr];
    }
}

static size_t rtw_sd_cmd(SDState *card, SDRequest *req, uint8_t *resp,
                         size_t respsz)
{
    RtwSD *sd = RTW_SD(card);
    uint32_t a = req->arg, reply = 0;
    unsigned fn = (a >> 28) & 7, addr = (a >> 9) & 0x1ffff;

    if (respsz < 4) {
        return 0;
    }
    switch (req->cmd) {
    case 0:
        sd->cccr[2] = sd->cccr[3] = sd->cccr[4] = 0;
        sd_irq(sd);
        return 0;
    case 3:
        reply = 0x10000 | 0x500;
        break;
    case 5:
        reply = 0x90ff8000; /* ready, one I/O function, 2.7 to 3.6 V */
        break;
    case 7:
    case 13:
        reply = 0x900;
        break;
    case 52:
        if (fn > 1) {
            reply = 1 << 9;
        } else {
            reply = sd_byte(sd, fn, addr, a >> 31, a);
        }
        break;
    case 53: {
        unsigned count = a & 511;
        unsigned blksz = lduw_le_p(sd->cccr + (fn ? 0x110 : 0x10));
        unsigned length = (count ? count : 512) * ((a & (1 << 27)) ? blksz : 1);
        if (fn > 1 || !length || length > sizeof(sd->buf)) {
            reply = 1 << 8;
            break;
        }
        sd->len = length;
        sd->pos = 0;
        sd->addr = addr;
        sd->incr = !!(a & (1 << 26));
        sd->fn = fn;
        sd->wr = a >> 31;
        if (!sd->wr && fn && (addr >> 13) == 7) {
            g_autoptr(GByteArray) pkt = g_queue_pop_head(&sd->radio.incoming);

            memset(sd->buf, 0, sd->len);
            if (pkt) {
                memcpy(sd->buf, pkt->data, MIN(sd->len, pkt->len));
                rtw_stream_resume_reports(&sd->radio);
            }
            sd_irq(sd);
        }
        break;
    }
    default:
        return 0;
    }
    stl_be_p(resp, reply);
    return 4;
}

static uint8_t rtw_sd_read(SDState *card)
{
    RtwSD *sd = RTW_SD(card);
    unsigned i = sd->pos;

    if (sd->wr || i >= sd->len) {
        return 0xff;
    }
    sd->pos++;
    if (sd->fn && (sd->addr >> 13) == 7) {
        return sd->buf[i];
    }
    return sd_byte(sd, sd->fn, sd->addr + (sd->incr ? i : 0), false, 0);
}

static void rtw_sd_write(SDState *card, uint8_t v)
{
    RtwSD *sd = RTW_SD(card);

    if (!sd->wr || sd->pos >= sd->len) {
        return;
    }
    sd->buf[sd->pos++] = v;
    if (sd->pos < sd->len) {
        return;
    }
    if (sd->fn && sd->addr >= 0x8000 && sd->addr < 0x10000) {
        rtw_stream_tx(&sd->radio, sd->buf, sd->len);
    } else if (sd->fn && sd->addr >= 0x10000 && sd->addr + sd->len <= 0x20000 &&
               (sd->len == 2 || sd->len == 4)) {
        rtw_write(&sd->radio, sd->addr & 0xffff,
                  ldn_le_p(sd->buf, sd->len), sd->len);
    } else {
        for (unsigned i = 0; i < sd->len; i++) {
            sd_byte(sd, sd->fn, sd->addr + (sd->incr ? i : 0), true,
                    sd->buf[i]);
        }
    }
}

static void rtw_sd_reset(DeviceState *dev)
{
    RtwSD *sd = RTW_SD(dev);
    uint8_t *c = sd->cccr;
    uint16_t id = sd->radio.id;
    static const uint8_t cis[] = {
        0x20, 4, 0x4c, 2, 0, 0, 0x22, 4, 0, 0, 2, 0x32, 0xff,
    };

    rtw_reset(dev);
    memset(c, 0, sizeof(sd->cccr));
    memset(sd->local, 0, sizeof(sd->local));
    sd->len = sd->pos = 0;
    c[0] = 0x32;
    c[1] = 2;
    c[8] = 2;
    c[10] = 2;
    c[0x13] = 1;
    c[0x100] = 7;
    c[0x10a] = 3;
    memcpy(c + 0x200, cis, sizeof(cis));
    stw_le_p(c + 0x204, id);
    c[0x300] = 0x22;
    c[0x301] = 42;
    c[0x302] = 1;
    stw_le_p(c + 0x30e, 512);
    stw_le_p(c + 0x31e, 100);
    c[0x32c] = 0xff;
    sd_irq(sd);
}

static bool sd_yes(SDState *card)
{
    return true;
}

static void sd_voltage(SDState *card, uint16_t mv)
{
}

static void rtw_sd_realize(DeviceState *dev, Error **errp)
{
    RtwSD *sd = RTW_SD(dev);
    Rtw88 *s = &sd->radio;
    static const struct {
        const char *name;
        uint16_t id;
    } models[] = {
        { "8822cs", 0xc822 }, { "8821cs", 0xc821 }, { "8822bs", 0xb822 },
        { "8723ds", 0xd723 }, { "8723bs", 0xb723 }, { "8723cs", 0xb703 },
    };

    for (unsigned i = 0; i < ARRAY_SIZE(models); i++) {
        if (!s->chip || !strcmp(s->chip, models[i].name)) {
            s->id = models[i].id;
            s->sd = sd;
            if (!group_init(&s->peers, "wifi", peer_read, s, errp)) {
                return;
            }
            rtw_net_init(s, dev, s->id == 0xc822 ? 0x16a : 0x11a);
            rtw_sd_reset(dev);
            sdbus_set_inserted(SD_BUS(qdev_get_parent_bus(dev)), true);
            return;
        }
    }
    error_setg(errp, "Unknown RTW88 SDIO chipset %s", s->chip);
}

static void rtw_sd_exit(DeviceState *dev)
{
    SDBus *bus = SD_BUS(qdev_get_parent_bus(dev));
    sdbus_set_card_irq(bus, false);
    sdbus_set_inserted(bus, false);
    rtw_net_exit(&RTW_SD(dev)->radio);
}

static const Property sd_props[] = {
    DEFINE_PROP_STRING("chip", RtwSD, radio.chip),
    DEFINE_PROP_BOOL("wake-rx", RtwSD, radio.wake_rx, false),
    DEFINE_PROP_STRING("bt-peer", RtwSD, radio.bt_peer),
    DEFINE_PROP_STRING("group", RtwSD, radio.peers.group),
    DEFINE_NIC_PROPERTIES(RtwSD, radio.conf),
};

static void rtw_sd_reset_hold(Object *obj, ResetType type)
{
    Rtw88 *s = radio(obj);

    /* rtw_sdio_suspend requests MMC_PM_KEEP_POWER for the function. */
    if (type != RESET_TYPE_WAKEUP || !(s->wow & s->remote_wake & 1)) {
        rtw_sd_reset(DEVICE(obj));
    }
}

static void rtw_sd_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SDCardClass *sc = SD_BUS_DEVICE_CLASS(klass);

    object_class_property_add_str(klass, "wake-event", NULL, set_wake_event);
    object_class_property_add_str(klass, "radio-profile", get_profile,
                                  set_profile);
    object_class_property_add_str(klass, "air", get_air, set_air);
    object_class_property_add_str(klass, "air-status", get_air_status, NULL);
    object_class_property_add_str(klass, "air-file", NULL, set_air_file);
    dc->bus_type = TYPE_SD_BUS;
    dc->realize = rtw_sd_realize;
    dc->unrealize = rtw_sd_exit;
    dc->vmsd = &vmstate_sd_radio;
    device_class_set_props(dc, sd_props);
    RESETTABLE_CLASS(klass)->phases.hold = rtw_sd_reset_hold;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    sc->do_command = rtw_sd_cmd;
    sc->set_voltage = sd_voltage;
    sc->data_ready = sd_yes;
    sc->receive_ready = sd_yes;
    sc->get_inserted = sd_yes;
    sc->get_readonly = sd_yes;
    sc->write_byte = rtw_sd_write;
    sc->read_byte = rtw_sd_read;
}

static const TypeInfo rtw_types[] = {
    {
        .name = TYPE_RTW_SD,
        .parent = TYPE_SD_BUS_DEVICE,
        .instance_size = sizeof(RtwSD),
        .class_init = rtw_sd_class_init,
        .instance_init = rtw_init,
    },
    {
        .name = TYPE_RTW_USB,
        .parent = TYPE_USB_DEVICE,
        .instance_size = sizeof(RtwUSB),
        .class_init = rtw_usb_class_init,
        .instance_init = rtw_init,
    },
    {
        .name = TYPE_RTW_PCI,
        .parent = TYPE_PCI_DEVICE,
        .instance_size = sizeof(RtwPCI),
        .class_init = rtw_class_init,
        .instance_init = rtw_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_PCIE_DEVICE }, { }
        },
    },
};
DEFINE_TYPES(rtw_types)
