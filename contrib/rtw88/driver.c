/* SPDX-License-Identifier: BSD-3-Clause */
#include "includes.h"
#include "common.h"
#include "driver.h"
#include "eloop.h"
#include "ap/hostapd.h"
#include "ap/ieee802_11.h"
#include "ap/ieee802_1x.h"
#include "common/ieee802_11_defs.h"

struct radio {
    struct hostapd_data *ap;
    int fd;
};

static int radio_send(struct radio *d, u8 kind, const u8 *data, size_t len)
{
    u8 packet[4097];
    if (len > sizeof(packet) - 1) {
        return -1;
    }
    packet[0] = kind;
    memcpy(packet + 1, data, len);
    return send(d->fd, packet, len + 1, MSG_NOSIGNAL) ==
           (ssize_t)len + 1 ? 0 : -1;
}

static void radio_rx(int fd, void *ctx, void *arg)
{
    struct radio *d = ctx;
    u8 data[4097];
    ssize_t n = recv(fd, data, sizeof(data), 0);
    struct hostapd_frame_info fi = {
        .freq = d->ap->iface->freq, .ssi_signal = -35,
    };
    if (n <= 0) {
        eloop_terminate();
        return;
    }
    if (data[0] == 1 && n >= 25) {
        ieee802_11_mgmt(d->ap, data + 1, n - 1, &fi);
    }
    if (data[0] == 2 && n >= 11) {
        ieee802_1x_receive(d->ap, data + 1, data + 7, n - 7);
    }
    if (data[0] == 3 && n >= 25) {
        ieee802_11_mgmt_cb(d->ap, data + 1, n - 1, (data[1] >> 4) & 15, 1);
    }
}

static void authorized(void *ctx, const u8 *addr, int on, const u8 *p2p)
{
    radio_send(ctx, on ? 4 : 5, addr, ETH_ALEN);
}

static void *radio_init(struct hostapd_data *hapd,
                        struct wpa_init_params *params)
{
    struct radio *d = os_zalloc(sizeof(*d));
    if (!d || !params->bssid) {
        os_free(d);
        return NULL;
    }
    d->ap = hapd;
    d->fd = 3;
    memcpy(params->own_addr, params->bssid, ETH_ALEN);
    hapd->sta_authorized_cb = authorized;
    hapd->sta_authorized_cb_ctx = d;
    if (eloop_register_read_sock(d->fd, radio_rx, d, NULL)) {
        os_free(d);
        return NULL;
    }
    return d;
}

static void radio_exit(void *priv)
{
    struct radio *d = priv;
    eloop_unregister_read_sock(d->fd);
    os_free(d);
}

static int radio_mgmt(void *priv, const u8 *data, size_t len,
    int noack, unsigned int freq, const u16 *csa, size_t n, int no_encrypt,
    unsigned int wait)
{
    return radio_send(priv, 1, data, len);
}

static int radio_eapol(void *priv, const u8 *addr, const u8 *data,
                       size_t len, int encrypt, const u8 *own, u32 flags)
{
    return radio_send(priv, 2, data, len);
}

const struct wpa_driver_ops wpa_driver_none_ops = {
    .name = "rtw88",
    .desc = "RTW88 simulated access point",
    .hapd_init = radio_init,
    .hapd_deinit = radio_exit,
    .send_mlme = radio_mgmt,
    .hapd_send_eapol = radio_eapol,
};
