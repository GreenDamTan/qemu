/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host-backed XDomain. Control packets are big-endian dwords, including
 * little-endian UUID words. ThunderboltIP DMA headers are little-endian.
 * See Linux drivers/thunderbolt/tb_msgs.h and drivers/net/thunderbolt/main.c.
 */
#define TBNET_HOP 8
#define TBNET_PAYLOAD (4096 - 12)

static const uint32_t tbnet_properties[] = {
    0x55584401, 16, /* UXD v1, four root entries */
    0x76656e64, 0x6f726964, 0x76000001, 0x1b36, /* vendorid */
    0x64657669, 0x63656964, 0x76000001, 1,      /* deviceid */
    0x64657669, 0x63657276, 0x76000001, 1,      /* devicerv */
    0x6e657477, 0x6f726b00, 0x44000014, 18,     /* network */
    0xca8961c6, 0x9541ce1c, 0x5949b8bd, 0x4f5a5f2e,
    0x70727463, 0x69640000, 0x76000001, 1, /* prtcid */
    0x70727463, 0x76657273, 0x76000001, 1, /* prtcvers */
    0x70727463, 0x72657673, 0x76000001, 1, /* prtcrevs */
    0x70727463, 0x73746e73, 0x76000001, 6, /* fragment IDs, 64K */
};

static void tbnet_reply(USB4Port *p, uint32_t *out, unsigned count)
{
    out[0] = USB4_ROUTE_CM_BIT >> 32;
    out[1] = p->lane[0]->num;
    out[2] = (out[2] & (3u << 27)) | (count - 3);
    usb4_ctl_send(p->router->fabric->host, USB4_PDF_XDOMAIN_RESP, out, count);
}

static bool tbnet_control(USB4Port *p, USB4Peer *s, uint8_t pdf,
                          const uint8_t *buf, size_t len)
{
    static const uint32_t discovery[] = {
        0x0ed738b6, 0xbb40ff42, 0xe290c297, 0x07ffb2c0,
    };
    static const uint32_t ip[] = {
        0x9e588f79, 0x478a1636, 0x6456c697, 0xddc820a9,
    };
    const uint8_t *id = s ? p->peer_uuid : p->retired_peer_uuid;
    uint32_t out[64] = { 0 }, uuid[4];
    unsigned n = len / 4 - 1, offset;

    if (len < 36 || len > USB4_CTL_MAX_FRAME || len % 4 ||
        !usb4_ctl_frame_crc_ok(buf, len)) {
        return false;
    }
    for (unsigned i = 0; i < n; i++) {
        out[i] = usb4_get_be32(buf + i * 4);
    }
    if ((out[2] & 63) != n - 3) {
        return false;
    }
    for (unsigned i = 0; i < 4; i++) {
        uuid[i] = ldl_le_p(id + i * 4);
    }
    if (!s) {
        if (pdf != USB4_PDF_XDOMAIN_RESP || n < 17 ||
            !(uuid[0] | uuid[1] | uuid[2] | uuid[3]) ||
            memcmp(out + 3, ip, sizeof(ip)) ||
            memcmp(out + 11, uuid, sizeof(uuid))) {
            return false;
        }
        /* A fresh LOGIN to the same peer ends the old session's grace. */
        if (out[15] == 0 && n == 23 && out[17] == 1 &&
            out[18] >= 8 && out[18] <= 255 && p->peer_connected &&
            !memcmp(p->peer_uuid, id, sizeof(p->peer_uuid))) {
            memset(p->retired_peer_uuid, 0, sizeof(p->retired_peer_uuid));
        }
        if (out[15] != 2 || n != 17) {
            return false;
        }
    }
    if (!memcmp(out + 3, discovery, sizeof(discovery)) &&
        pdf == USB4_PDF_XDOMAIN_REQ) {
        switch (out[7]) {
        case 1: /* UUID (legacy) */
        case 12:
            out[7] = 2;
            memcpy(out + 8, uuid, sizeof(uuid));
            out[12] = 0;
            out[13] = 1;
            tbnet_reply(p, out, 14);
            break;
        case 3: /* Properties */
            if (n != 17 || memcmp(out + 12, uuid, sizeof(uuid))) {
                return false;
            }
            offset = out[16] & 0xffff;
            if (offset >= ARRAY_SIZE(tbnet_properties)) {
                return false;
            }
            out[7] = 4;
            memcpy(out + 12, out + 8, sizeof(uuid));
            memcpy(out + 8, uuid, sizeof(uuid));
            out[16] = offset | (ARRAY_SIZE(tbnet_properties) << 16);
            out[17] = 1;
            memcpy(out + 18, tbnet_properties + offset,
                   sizeof(tbnet_properties) - offset * 4);
            tbnet_reply(p, out, 18 + ARRAY_SIZE(tbnet_properties) - offset);
            break;
        case 5: /* Properties changed */
            out[7] = 6;
            tbnet_reply(p, out, 8);
            break;
        default: /* Optional lane negotiation */
            out[7] = 7;
            out[8] = 3;
            tbnet_reply(p, out, 9);
        }
    } else if (n >= 17 && !memcmp(out + 3, ip, sizeof(ip)) &&
               !memcmp(out + 11, uuid, sizeof(uuid))) {
        memcpy(out + 11, out + 7, sizeof(uuid));
        memcpy(out + 7, uuid, sizeof(uuid));
        if (s && out[15] == 0 && n == 23 && out[17] == 1 &&
            out[18] >= 8 && out[18] <= 255) {
            /* A login is symmetric. Answer first, then offer our path. */
            s->guest_hop = out[18];
            s->next = 0;
            out[15] = 1;
            memset(out + 17, 0, 8 * sizeof(*out));
            out[18] = ldl_le_p(s->conf.macaddr.a);
            out[19] = lduw_le_p(s->conf.macaddr.a + 4);
            out[20] = 6;
            tbnet_reply(p, out, 25);
            out[15] = 0;
            out[16]++;
            out[17] = 1;
            out[18] = TBNET_HOP;
            out[19] = out[20] = 0;
            tbnet_reply(p, out, 23);
        } else if (out[15] == 2 && n == 17) {
            if (s) {
                s->guest_hop = s->next = 0;
            }
            out[15] = 3;
            out[17] = 0;
            tbnet_reply(p, out, 18);
        }
    }
    return true;
}

/*
 * Linux thunderbolt-net sends a whole TSO packet as ThunderboltIP
 * fragments. A native peer can consume it, but an Ethernet bridge drops
 * frames larger than its MTU. Use standard Ethernet segments on this
 * path only. Keep non-TCP jumbo frames intact for jumbo-capable bridges.
 */
static void tbnet_send_ethernet(NetClientState *nc, uint8_t *data, size_t len)
{
    struct iovec iov = { .iov_base = data, .iov_len = len };
    struct NetTxPkt *pkt;
    eth_ip4_hdr_info ip4;
    eth_ip6_hdr_info ip6;
    eth_l4_hdr_info l4;
    bool ipv4, ipv6;
    size_t l3off, l4off, payload;

    if (len <= ETH_MTU + ETH_HLEN) {
        qemu_send_packet(nc, data, len);
        return;
    }
    eth_get_protocols(&iov, 1, 0, &ipv4, &ipv6, &l3off, &l4off, &payload,
                      &ip6, &ip4, &l4);
    if (l4.proto != ETH_L4_HDR_PROTO_TCP || len <= ETH_MTU + l3off ||
        payload < l4off + sizeof(l4.hdr.tcp) || payload >= ETH_MTU + l3off) {
        qemu_send_packet(nc, data, len);
        return;
    }
    net_tx_pkt_init(&pkt, 1);
    if (net_tx_pkt_add_raw_fragment(pkt, data, len) &&
        net_tx_pkt_parse(pkt) &&
        net_tx_pkt_build_vheader(pkt, true, true, ETH_MTU + l3off - payload)) {
        net_tx_pkt_update_ip_checksums(pkt);
        net_tx_pkt_send(pkt, nc);
    }
    net_tx_pkt_uninit(pkt);
}

static void tbnet_transmit(USB4Peer *s, const uint8_t *buf, size_t len)
{
    unsigned size, index, id, count;

    if (len < 12 || len > 4096) {
        s->next = 0;
        return;
    }
    size = ldl_le_p(buf);
    index = lduw_le_p(buf + 4);
    id = lduw_le_p(buf + 6);
    count = ldl_le_p(buf + 8);
    if (!index) {
        s->offset = s->next = 0;
        s->fragments = count;
        s->packet_id = id;
    }
    if (!size || size > len - 12 || size > sizeof(s->packet) - s->offset ||
        !count || count > 17 || index != s->next || id != s->packet_id ||
        count != s->fragments) {
        s->next = 0;
        return;
    }
    memcpy(s->packet + s->offset, buf + 12, size);
    s->offset += size;
    if (++s->next == count) {
        s->next = 0;
        if (s->offset >= 14) {
            tbnet_send_ethernet(qemu_get_queue(s->nic), s->packet, s->offset);
        }
    }
}

static ssize_t tbnet_receive(NetClientState *nc, const uint8_t *buf, size_t len)
{
    USB4Peer *s = qemu_get_nic_opaque(nc);
    uint8_t frame[4096];
    unsigned count;

    if (!s->guest_hop || len < 14 || len > sizeof(s->packet) ||
        !usb4_port_link_up(s->dfp)) {
        return len;
    }
    count = DIV_ROUND_UP(len, TBNET_PAYLOAD);
    for (unsigned i = 0; i < count; i++) {
        size_t off = i * TBNET_PAYLOAD;
        unsigned size = MIN(len - off, TBNET_PAYLOAD);

        stl_le_p(frame, size);
        stw_le_p(frame + 4, i);
        stw_le_p(frame + 6, s->frame_id);
        stl_le_p(frame + 8, count);
        memcpy(frame + 12, buf + off, size);
        peer_queue(s, true, TBNET_HOP, 0x12, frame, size + 12);
    }
    s->frame_id++;
    return len;
}

static NetClientInfo tbnet_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = tbnet_receive,
};
