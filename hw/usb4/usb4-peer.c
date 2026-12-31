/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "net/net.h"
#include "system/dma.h"
#include "../net/net_tx_pkt.h"
#include "usb4-fabric-int.h"

#define TYPE_USB4_PEER "usb4-peer"
OBJECT_DECLARE_SIMPLE_TYPE(USB4Peer, USB4_PEER)

struct USB4Peer {
    DeviceState parent_obj;
    CharFrontend chr;
    NICConf conf;
    NICState *nic;
    unsigned guest_hop;
    uint16_t frame_id;
    uint8_t packet[65536 + 18];
    size_t offset;
    unsigned next, fragments, packet_id;
    uint32_t port;
    USB4Port *dfp;
    uint8_t rx[4 + USB4_PEER_MAX_DATA];
    unsigned used;
    GByteArray *tx;
    guint watch;
    QEMUTimer *timer;
    GQueue pending[2];
    size_t queued;
};

typedef struct PeerFrame {
    int64_t ready;
    unsigned hop;
    uint8_t pdf;
    bool incoming;
    size_t len;
    uint8_t data[];
} PeerFrame;

static void peer_queue(USB4Peer *s, bool incoming, unsigned hop, uint8_t pdf,
                       const uint8_t *data, size_t len)
{
    PeerFrame *pkt;

    if (s->queued + len > 4 * MiB) {
        return;
    }
    pkt = g_malloc(sizeof(*pkt) + len);
    pkt->ready = usb4_link_reserve(s->dfp, incoming, len);
    pkt->incoming = incoming;
    pkt->hop = hop;
    pkt->pdf = pdf;
    pkt->len = len;
    memcpy(pkt->data, data, len);
    s->queued += len;
    g_queue_push_tail(&s->pending[incoming], pkt);
    timer_mod_anticipate_ns(s->timer, pkt->ready);
}

#include "usb4-peer-net.c.inc"

/* The two hosts can use different port numbers for the same cable. */
void usb4_peer_control(USB4Router *hr, uint64_t route, uint8_t pdf,
                       const uint8_t *frame, size_t len)
{
    USB4Adapter *a;

    if (!route || route > UINT8_MAX || len > USB4_CTL_MAX_FRAME) {
        return;
    }
    a = usb4_router_adapter(hr, route);
    if (!a || a->kind != USB4_ADP_LANE || !a->port) {
        return;
    }
    /*
     * A paused guest can process unplug after a replacement cable is up.
     * Complete the old LOGOUT locally before routing to the new session:
     * Linux tbnet_stop() otherwise holds RTNL for ten one-second retries.
     */
    if (!a->lane && !a->port->partner && pdf == USB4_PDF_XDOMAIN_RESP &&
        tbnet_control(a->port, NULL, pdf, frame, len)) {
        return;
    }
    if (!a->port->peer || !usb4_lane_up(a)) {
        return;
    }
    usb4_peer_send(a->port->peer, 0, pdf, frame, len);
}

static gboolean peer_flush(void *unused, GIOCondition condition, void *opaque)
{
    USB4Peer *s = opaque;
    int n;

    s->watch = 0;
    if (condition & G_IO_HUP) {
        return G_SOURCE_REMOVE;
    }
    n = qemu_chr_fe_write(&s->chr, s->tx->data, s->tx->len);
    if (!s->dfp->peer_connected) {
        return G_SOURCE_REMOVE;
    }
    if (n > 0) {
        g_byte_array_remove_range(s->tx, 0, n);
    }
    if (s->tx->len) {
        s->watch = qemu_chr_fe_add_watch(&s->chr, G_IO_OUT | G_IO_HUP,
                                         peer_flush, s);
        if (!s->watch) {
            qemu_chr_fe_disconnect(&s->chr);
        }
    }
    return G_SOURCE_REMOVE;
}

/* Header: SOF/EOF, link HopID (zero for control), big-endian length. */
static void peer_send_now(USB4Peer *s, unsigned hop, uint8_t pdf,
                          const uint8_t *frame, size_t len)
{
    uint8_t buf[4];

    if (!len || len > USB4_PEER_MAX_DATA ||
        s->tx->len + len + 4 > 1024 * 1024) {
        return;
    }
    if (s->nic) {
        if (!hop) {
            tbnet_control(s->dfp, s, pdf, frame, len);
        } else if (hop == 1 && usb4_lane_up(s->dfp->lane[1])) {
            s->dfp->bonded = true;
            usb4_fabric_port_changed(s->dfp);
        } else if (hop == s->guest_hop && pdf == 0x12) {
            tbnet_transmit(s, frame, len);
        }
        return;
    }
    usb4_put_be32(buf, ((uint32_t)pdf << 24) | (hop << 16) | len);
    g_byte_array_append(s->tx, buf, sizeof(buf));
    g_byte_array_append(s->tx, frame, len);
    if (!s->watch) {
        peer_flush(NULL, G_IO_OUT, s);
    }
}

void usb4_peer_send(USB4Peer *s, unsigned hop, uint8_t pdf,
                    const uint8_t *frame, size_t len)
{
    if (hop >= 8 && len && len <= USB4_PEER_MAX_DATA) {
        peer_queue(s, false, hop, pdf, frame, len);
    } else {
        peer_send_now(s, hop, pdf, frame, len);
    }
}

static void peer_release(void *opaque)
{
    USB4Peer *s = opaque;
    PeerFrame *pkt;

    for (;;) {
        PeerFrame *tx = g_queue_peek_head(&s->pending[0]);
        PeerFrame *rx = g_queue_peek_head(&s->pending[1]);

        pkt = !tx || (rx && rx->ready < tx->ready) ? rx : tx;
        if (!pkt) {
            break;
        }
        if (pkt->ready > usb4_clock_ns()) {
            timer_mod(s->timer, pkt->ready);
            break;
        }
        g_queue_pop_head(&s->pending[pkt->incoming]);
        s->queued -= pkt->len;
        if (usb4_port_link_up(s->dfp)) {
            if (pkt->incoming) {
                usb4_fabric_peer_rx(s->dfp, pkt->hop, pkt->pdf, pkt->data, pkt->len);
            } else {
                peer_send_now(s, pkt->hop, pkt->pdf, pkt->data, pkt->len);
            }
        }
        g_free(pkt);
    }
}

void usb4_peer_clear(USB4Peer *s)
{
    timer_del(s->timer);
    g_queue_clear_full(&s->pending[0], g_free);
    g_queue_clear_full(&s->pending[1], g_free);
    s->queued = s->next = s->offset = 0;
}

/* Hop 1 is reserved for cable state, outside the DMA HopID range. */
void usb4_peer_bond(USB4Peer *s)
{
    const uint8_t bonded = 1;

    usb4_peer_send(s, 1, 0, &bonded, sizeof(bonded));
}

static int peer_can_read(void *opaque)
{
    USB4Peer *s = opaque;

    return s->used < 4 ? 4 - s->used :
           4 + (usb4_get_be32(s->rx) & 0xffff) - s->used;
}

static void peer_read(void *opaque, const uint8_t *buf, int size)
{
    USB4Peer *s = opaque;
    USB4Port *p = s->dfp;
    uint8_t *frame = s->rx + 4;
    unsigned len, pdf;

    if (size <= 0 || size > peer_can_read(s)) {
        qemu_chr_fe_disconnect(&s->chr);
        return;
    }
    memcpy(s->rx + s->used, buf, size);
    s->used += size;
    if (s->used < 4) {
        return;
    }
    pdf = s->rx[0];
    len = usb4_get_be32(s->rx) & 0xffff;
    if (!len || len > USB4_PEER_MAX_DATA ||
        (!s->rx[1] && (len < 12 || len > USB4_CTL_MAX_FRAME || (len & 3) ||
                       (pdf != USB4_PDF_XDOMAIN_REQ &&
                        pdf != USB4_PDF_XDOMAIN_RESP)))) {
        s->used = 0;
        qemu_chr_fe_disconnect(&s->chr);
        return;
    }
    if (s->used != len + 4) {
        return;
    }
    s->used = 0;
    if (!usb4_port_link_up(p)) {
        return;
    }
    if (s->rx[1] == 2) {
        if (len == 17 && frame[0] && !p->peer_route) {
            p->peer_route = frame[0];
            memcpy(p->peer_uuid, frame + 1, 16);
            if (p->router->fabric->icm) {
                usb4_icm_peer_event(p, true);
            }
        }
    } else if (s->rx[1] == 1) {
        if (len == 1 && *frame == 1 && usb4_lane_up(p->lane[1])) {
            p->bonded = true;
            usb4_fabric_port_changed(p);
        }
    } else if (s->rx[1]) {
        peer_queue(s, true, s->rx[1], pdf, frame, len);
    } else if (usb4_ctl_frame_crc_ok(frame, len)) {
        usb4_put_be32(frame, USB4_ROUTE_CM_BIT >> 32);
        usb4_put_be32(frame + 4, p->lane[0]->num);
        usb4_ctl_frame_seal(frame, len - 4);
        usb4_host_rx_frame(p->router->fabric->host, pdf, frame, len);
    }
}

static void peer_event(void *opaque, QEMUChrEvent event)
{
    USB4Peer *s = opaque;
    USB4Port *p = s->dfp;

    if (event != CHR_EVENT_OPENED && event != CHR_EVENT_CLOSED) {
        return;
    }
    s->used = 0;
    if (s->watch) {
        g_source_remove(s->watch);
        s->watch = 0;
    }
    g_byte_array_set_size(s->tx, 0);
    if (event == CHR_EVENT_CLOSED && p->peer_route) {
        if (p->router->fabric->icm) {
            usb4_icm_peer_event(p, false);
        }
        memcpy(p->retired_peer_uuid, p->peer_uuid, sizeof(p->peer_uuid));
        p->peer_route = 0;
    }
    p->peer_connected = event == CHR_EVENT_OPENED;
    if (p->peer_connected) {
        uint8_t hello[17] = { p->lane[0]->num };

        if (p->router->fabric->icm) {
            memcpy(hello + 1, p->router->fabric->cfg.uuid.data, 16);
        } else {
            /* Linux forms the host UUID from CS_7 then CS_8. */
            stl_le_p(hello + 1, p->router->uuid >> 32);
            stl_le_p(hello + 5, p->router->uuid);
            memset(hello + 9, 0xff, 8);
        }
        usb4_peer_send(s, 2, 0, hello, sizeof(hello));
    }
    usb4_fabric_port_changed(p);
}

static void peer_realize(DeviceState *dev, Error **errp)
{
    USB4Peer *s = USB4_PEER(dev);
    USB4Host *h = usb4_host_from_bus(qdev_get_parent_bus(dev));
    USB4Fabric *f = usb4_host_get_fabric(h);
    USB4Port *p;

    if (!f || !s->port || s->port > f->hr->nports) {
        error_setg(errp, "Invalid USB4 host port %u", s->port);
        return;
    }
    if (qemu_chr_fe_backend_connected(&s->chr) == !!s->conf.peers.ncs[0] ||
        s->conf.peers.queues > 1) {
        error_setg(errp, "USB4 peer requires either a chardev or a single netdev");
        return;
    }
    p = &f->hr->ports[s->port - 1];
    if (p->partner || p->peer) {
        error_setg(errp, "USB4 port %u is occupied", s->port);
        return;
    }
    s->dfp = p;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, peer_release, s);
    s->tx = g_byte_array_new();
    p->peer = s;
    if (s->conf.peers.ncs[0]) {
        qemu_macaddr_default_if_unset(&s->conf.macaddr);
        s->nic = qemu_new_nic(&tbnet_info, &s->conf, TYPE_USB4_PEER,
                              dev->id, &dev->mem_reentrancy_guard, s);
        qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
        p->peer_route = 1;
        memset(p->peer_uuid, 0, 16);
        memcpy(p->peer_uuid, s->conf.macaddr.a, 6);
        p->peer_uuid[6] = 0x40;
        p->peer_uuid[8] = 0x80;
        p->peer_connected = true;
        usb4_fabric_port_changed(p);
        if (f->icm) {
            usb4_icm_peer_event(p, true);
        }
        return;
    }
    qemu_chr_fe_set_handlers(&s->chr, peer_can_read, peer_read, peer_event,
                             NULL, s, NULL, true);
}

static void peer_unrealize(DeviceState *dev)
{
    USB4Peer *s = USB4_PEER(dev);

    if (s->nic) {
        qemu_del_nic(s->nic);
        s->nic = NULL;
    } else {
        qemu_chr_fe_set_handlers(&s->chr, NULL, NULL, NULL, NULL, NULL,
                                 NULL, false);
        qemu_chr_fe_disconnect(&s->chr);
    }
    peer_event(s, CHR_EVENT_CLOSED);
    usb4_peer_clear(s);
    timer_free(s->timer);
    g_byte_array_unref(s->tx);
    s->dfp->peer = NULL;
    s->dfp = NULL;
}

static bool peer_connected(Object *obj, Error **errp)
{
    USB4Peer *s = USB4_PEER(obj);

    return s->dfp && s->dfp->peer_connected;
}

static const Property peer_props[] = {
    DEFINE_PROP_UINT32("port", USB4Peer, port, 0),
    DEFINE_NIC_PROPERTIES(USB4Peer, conf),
    DEFINE_PROP_CHR("chardev", USB4Peer, chr),
};

static void peer_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->bus_type = TYPE_USB4_BUS;
    dc->hotpluggable = true;
    dc->realize = peer_realize;
    dc->unrealize = peer_unrealize;
    device_class_set_props(dc, peer_props);
    object_class_property_add_bool(klass, "connected", peer_connected, NULL);
}

static const TypeInfo peer_type = {
    .name = TYPE_USB4_PEER,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(USB4Peer),
    .class_init = peer_class_init,
};

static void peer_register_types(void)
{
    type_register_static(&peer_type);
}

type_init(peer_register_types)
