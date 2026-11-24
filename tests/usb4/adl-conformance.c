/*
 * Real host conformance check for the intel-adl host model: replay the
 * Linux software CM's host router (route 0) requests captured on a
 * Framework Laptop 13 (12th gen) against the fabric, and compare every
 * answer with the one the real Alder Lake-P host router gave. With a
 * version 2 replay (adl-replay.py --routes) the device router's requests
 * are replayed too, against the device model the replay names (asm2464:
 * docs/captures/ORICO-ASM2464.md; tb3: the TB3 device router on a USB4
 * host, docs/USB4-HOSTS.md 8), and reported separately. A replay with a
 * chained device router (adl-replay.py --chain, the linux-ts3plus-orico
 * capture) plugs that model in behind the first device router; every
 * router is also reported on its own, with its hot plug events.
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Build and run: tests/usb4/run-adl-conformance.sh <capture dir>
 * (the replay script comes from tests/usb4/adl-replay.py). See
 * docs/USB4-HOSTS.md for what is compared and how to read the result.
 */
#define FABRIC_TEST_NO_MAIN
#include "fabric-test.c"

typedef struct Miss {
    uint64_t route;
    unsigned cs, adp, off;
    unsigned count;
    uint32_t want, got;     /* first example */
    double t;
} Miss;

#define MAX_MISS 4096
static Miss miss[MAX_MISS];
static unsigned n_miss;
/* Statistics per router class: [0] host router, [1] device routers */
typedef struct Stats {
    unsigned long rd_req, rd_req_ok, rd_dw, rd_dw_ok;
    unsigned long wr_req, wr_req_ok;
    unsigned long vs_dw, vs_dw_ok;  /* vendor-specific, captured storage */
    unsigned long hdr, hdr_ok;      /* response headers (DW2, no SN) */
} Stats;
static Stats st[2];
/*
 * The same per router, keyed by (domain, route), with its own hot plug
 * events: the model's not yet matched, in order (ev_q), and counters.
 */
#define MAX_RT 16
#define EVQ 64
typedef struct DevEv {
    uint8_t adp;
    bool unplug;
} DevEv;
static struct {
    int dom;
    uint64_t route;
    Stats s;
    unsigned long ev_cap, ev_ok, ev_model, ev_extra;
    DevEv ev_q[EVQ];
    unsigned n_evq;
} rt[MAX_RT];
static unsigned n_rt;
static int cur_dom = -1;            /* domain being replayed */
static unsigned long ev_cnt, ev_ok, ev_extra;
static bool v2;                     /* replay format version 2 */

/* The router at @route (by position), or NULL */
static USB4Router *router_at(uint64_t route)
{
    if (!route) {
        return fab->hr;
    }
    for (unsigned d = 0; d < fab->ndr; d++) {
        if (fab->dr[d]->phys_route == route) {
            return fab->dr[d];
        }
    }
    return NULL;
}

static unsigned rt_index(uint64_t route)
{
    unsigned i;

    for (i = 0; i < n_rt && (rt[i].route != route || rt[i].dom != cur_dom);
         i++) {
    }
    if (i == n_rt && n_rt < MAX_RT) {
        rt[n_rt].dom = cur_dom;
        rt[n_rt++].route = route;
    }
    return MIN(i, MAX_RT - 1);
}

/*
 * A new connection epoch (domain start, cable change, host power cycle):
 * model events still waiting for a captured one can no longer be
 * matched, they count as extra.
 */
static void ev_epoch(void)
{
    for (unsigned i = 0; i < n_rt; i++) {
        rt[i].ev_extra += rt[i].n_evq;
        rt[i].n_evq = 0;
    }
}

/*
 * A cable change on host USB4 port @port: a new epoch for the routers
 * behind it only (first route byte: its lane adapters, 2 * port - 1 and
 * 2 * port), in the current domain.
 */
static void ev_epoch_port(unsigned port)
{
    for (unsigned i = 0; i < n_rt; i++) {
        unsigned adp = rt[i].route & 0xff;

        if (rt[i].dom == cur_dom && rt[i].route &&
            (adp == 2 * port - 1 || adp == 2 * port)) {
            rt[i].ev_extra += rt[i].n_evq;
            rt[i].n_evq = 0;
        }
    }
}

/* rt[] statistics of @route += @now - @before (Stats is all counters) */
static void rt_add(uint64_t route, const Stats *now, const Stats *before)
{
    unsigned long *d = (unsigned long *)&rt[rt_index(route)].s;
    const unsigned long *a = (const unsigned long *)now;
    const unsigned long *b = (const unsigned long *)before;

    for (unsigned i = 0; i < sizeof(Stats) / sizeof(long); i++) {
        d[i] += a[i] - b[i];
    }
}

/* Is this dword captured storage (no USB4 semantics in the model)? */
static bool vendor_specific(uint64_t route, unsigned cs, unsigned adp,
                            unsigned off)
{
    USB4Router *r = router_at(route);
    USB4Adapter *a;
    unsigned ioff;

    if (!r || !r->img) {
        return false;
    }
    if (cs == USB4_CS_ROUTER) {
        return !usb4_router_img_rtr_map(r, off, &ioff);
    }
    if (cs != USB4_CS_ADAPTER) {
        return false;
    }
    a = usb4_router_adapter(r, adp);
    return a && a->xcs && !usb4_router_img_map(a, off, &ioff);
}
static int verbose;

static void note_miss(uint64_t route, unsigned cs, unsigned adp,
                      unsigned off, uint32_t want, uint32_t got, double t)
{
    for (unsigned i = 0; i < n_miss; i++) {
        if (miss[i].route == route && miss[i].cs == cs &&
            miss[i].adp == adp && miss[i].off == off) {
            miss[i].count++;
            return;
        }
    }
    if (n_miss < MAX_MISS) {
        miss[n_miss++] = (Miss){ route, cs, adp, off, 1, want, got, t };
    }
}

/* Model hot plug events not yet matched to a captured event */
static struct { unsigned adp; bool unplug; } mev[256];
static unsigned n_mev;
static uint32_t rsp_dw2;            /* DW2 of the last read/write response */
static unsigned long dev_ev_cnt;    /* device router events, acknowledged */
/* The R/W record being compared: its router and the counters before */
static Stats rw_before;
static uint64_t rw_route;
static bool rw_pending;

#ifdef FABRIC_TEST_ICM
static void icm_take(Frame *f);
#endif

static void take_frame(Frame *f, int *err, uint32_t *data, unsigned n,
                       bool *got)
{
#ifdef FABRIC_TEST_ICM
    if (f->pdf == USB4_PDF_ICM_EVENT || f->pdf == USB4_PDF_ICM_RESP) {
        icm_take(f);
        return;
    }
#endif
    if (f->pdf == USB4_PDF_HOTPLUG && ((f->dw[0] & 0xffffff) || f->dw[1])) {
        /*
         * A device router's event (the TB3 dock sends some): the replay
         * compares host router events only, so acknowledge it at once,
         * as the Linux CM did, and count it.
         */
        uint32_t dw[3] = { f->dw[0] & 0xffffff, f->dw[1],
                           USB4_HP_ACK | ((f->dw[2] & 0x3f) << 8) |
                           ((f->dw[2] >> 31 ? 3u : 2u) << 30) };

        uint64_t route = ((uint64_t)(f->dw[0] & 0xffffff) << 32) | f->dw[1];
        unsigned i = rt_index(route);

        dev_ev_cnt++;
        rt[i].ev_model++;
        if (rt[i].n_evq == EVQ) {
            /* the oldest can no longer be matched in order */
            memmove(&rt[i].ev_q[0], &rt[i].ev_q[1],
                    --rt[i].n_evq * sizeof(DevEv));
            rt[i].ev_extra++;
        }
        rt[i].ev_q[rt[i].n_evq].adp = f->dw[2] & 0x3f;
        rt[i].ev_q[rt[i].n_evq].unplug = f->dw[2] >> 31;
        rt[i].n_evq++;
        send_raw(USB4_PDF_NOTIFY, dw, 3, false);
        return;
    }
    if (f->pdf == USB4_PDF_HOTPLUG) {
        /* A resend of the event still waiting for its ack (Spec 6.8) */
        for (unsigned j = 0; j < n_mev; j++) {
            if (mev[j].adp == (f->dw[2] & 0x3f) &&
                mev[j].unplug == (f->dw[2] >> 31)) {
                return;
            }
        }
        if (n_mev < ARRAY_SIZE(mev)) {
            mev[n_mev].adp = f->dw[2] & 0x3f;
            mev[n_mev].unplug = f->dw[2] >> 31;
            n_mev++;
        }
        return;
    }
    if (f->pdf == USB4_PDF_NOTIFY) {
        *err = f->dw[2] & 0xff;
        *got = true;
        return;
    }
    if (f->pdf == USB4_PDF_READ && data) {
        memcpy(data, &f->dw[3], MIN(n, f->ndw - 3) * 4);
    }
    rsp_dw2 = f->dw[2];
    *got = true;
}

static void drain(void);

#ifdef FABRIC_TEST_ICM
/*
 * Alpine Ridge replay (D record "ar", ar-replay: tests/usb4/
 * run-ar-conformance.sh): the emulated firmware CM (usb4-icm.c) owns the
 * fabric as in usb4-host, the client's ICM commands are replayed to it
 * (C records) and its responses (Q) and events (N) compared with the
 * captured ones; config reads and writes are compared as for the other
 * hosts.
 */
void usb4_host_usb_mode_changed(USB4Host *h)
{
}

static USB4ICM *icm;
static Frame icmq[64];              /* model ICM frames not yet compared */
static unsigned icm_n;
static unsigned long icm_dr;        /* driver ready commands sent */
static uint32_t last_conn[6];       /* words 0-5 of the last connection */
static bool have_conn;
/* [0] responses, [1] connected, [2] disconnected events */
static unsigned long icm_cap[3], icm_ok[3], icm_extra;

static void icm_take(Frame *f)
{
    if (f->pdf == USB4_PDF_ICM_EVENT && (f->dw[0] & 0xff) == 3 &&
        f->ndw >= 6) {
        memcpy(last_conn, f->dw, sizeof(last_conn));
        have_conn = true;
    }
    if (icm_n == ARRAY_SIZE(icmq)) {
        memmove(&icmq[0], &icmq[1], --icm_n * sizeof(Frame));
        icm_extra++;
    }
    icmq[icm_n++] = *f;
}

/* The oldest model frame of @pdf and ICM code @code, removed; or NULL */
static bool icm_pop(uint8_t pdf, unsigned code, Frame *out)
{
    for (unsigned i = 0; i < icm_n; i++) {
        if (icmq[i].pdf == pdf && (icmq[i].dw[0] & 0xff) == code) {
            *out = icmq[i];
            memmove(&icmq[i], &icmq[i + 1], (--icm_n - i) * sizeof(Frame));
            return true;
        }
    }
    return false;
}

static void icm_command(uint32_t *w, unsigned n)
{
    uint8_t frame[USB4_CTL_MAX_FRAME];
    size_t len;
    unsigned code = w[0] & 0xff;

    if (code == 3 && icm_dr++) {
        /* the client unloaded (rebind, runtime suspend): mailbox 0x07 */
        usb4_icm_mailbox(icm, 0x07, 0);
    }
    if (code == 4 && have_conn && n >= 6) {
        /*
         * Approve names the device as the firmware announced it: the
         * model's UUID, key and connection id (4.3), not the captured
         * ones (the emulated dock has its own DROM UID).
         */
        memcpy(&w[1], &last_conn[1], 4 * 4);
        w[5] = (w[5] & ~0xffffu) | (last_conn[5] & 0xffff);
    }
    for (unsigned i = 0; i < n; i++) {
        usb4_put_be32(frame + 4 * i, w[i]);
    }
    len = usb4_ctl_frame_seal(frame, n * 4);
    usb4_icm_tx_frame(icm, frame, len);
}

static void icm_compare(bool event, uint32_t *w, unsigned n, double t)
{
    unsigned code = w[0] & 0xff, k;
    Frame f;
    bool ok;

    k = !event ? 0 : code == 3 ? 1 : 2;
    icm_cap[k]++;
    if (!icm_pop(event ? USB4_PDF_ICM_EVENT : USB4_PDF_ICM_RESP, code, &f)) {
        note_miss(0, 0x800 | k, code, 0, w[0], 0, t);
        if (verbose) {
            printf("%.3f ICM %s %02x: none from the model\n", t,
                   event ? "event" : "response", code);
        }
        return;
    }
    if (!event && code == 3) {
        /* driver ready: byte-exact (R8) */
        ok = f.ndw == n && !memcmp(f.dw, w, 4 * n);
    } else if (!event && code == 4) {
        /* approve: the header (flags 0 = tunnel up) and the length */
        ok = f.ndw == n && f.dw[0] == w[0];
    } else if (!event) {
        ok = f.dw[0] == w[0];
    } else if (code == 3) {
        /*
         * device connected (4.4): header with flags, link info, key and
         * the unknown bit 27; not the UUID (the dock's own) nor the
         * connection id (counted from the model's power-on)
         */
        ok = f.ndw == n && f.dw[0] == w[0] &&
             (f.dw[5] & 0xffff00ff) == (w[5] & 0xffff00ff);
    } else {
        ok = f.ndw == n && f.dw[0] == w[0] && f.dw[1] == w[1];
    }
    icm_ok[k] += ok;
    if (!ok) {
        note_miss(0, 0x800 | k, code, 0, event && code == 3 ? w[5] : w[0],
                  event && code == 3 ? f.dw[5] : f.dw[0], t);
        if (verbose) {
            printf("%.3f ICM %s %02x: want %08x %08x got %08x %08x\n", t,
                   event ? "event" : "response", code, w[0],
                   n > 5 ? w[5] : n > 1 ? w[1] : 0, f.dw[0],
                   f.ndw > 5 ? f.dw[5] : f.ndw > 1 ? f.dw[1] : 0);
        }
    }
}
#endif

/*
 * Acknowledge model events the capture does not have, as the CM would,
 * so the router stops resending them (Spec 6.8); counted as extra.
 */
static void ack_extra(unsigned n)
{
    while (n-- && n_mev) {
        uint32_t dw[3] = { 0, 0, USB4_HP_ACK | (mev[0].adp << 8) |
                           ((mev[0].unplug ? 3u : 2u) << 30) };

        memmove(&mev[0], &mev[1], --n_mev * sizeof(mev[0]));
        ev_extra++;
        send_raw(USB4_PDF_NOTIFY, dw, 3, false);
        drain();
    }
}

static void drain(void)
{
    Frame *f;
    int err;
    bool got;

    while ((f = rx_pop())) {
        take_frame(f, &err, NULL, 0, &got);
    }
}

/* Returns -1 no answer, 0 answered, >0 error notification code + 1 */
static int xfer(uint8_t pdf, uint64_t route, unsigned cs, unsigned adp,
                unsigned off, unsigned n, uint32_t *data)
{
    uint32_t dw[64];
    unsigned ndw = 3;
    int err = -1;
    bool got = false;
    Frame *f;

    dw[0] = route >> 32;
    dw[1] = (uint32_t)route;
    dw[2] = usb4_req_dw3(off, n, adp, cs, 0);
    if (pdf == USB4_PDF_WRITE) {
        memcpy(&dw[3], data, n * 4);
        ndw += n;
    }
    send_raw(pdf, dw, ndw, false);
    while ((f = rx_pop())) {
        take_frame(f, &err, data, n, &got);
    }
    if (!got) {
        return -1;
    }
    return err >= 0 ? err + 1 : 0;
}

static USB4Device adl_dev[2] = {
    { .serial = "ADLDEV1" }, { .serial = "ADLDEV2" },
};
static USB4DeviceModel dev_model;
static USB4Dialect dev_dialect;     /* tb3: the TB3 device router preset */
/* Alpine Ridge replay: a tb3 dock under the firmware CM, no LC UUID fixture */
static bool ar_mode;
static bool present[2];
/* A device router chained behind the first one (D record, "303:asm2464") */
static USB4Device chain_dev = { .serial = "ADLCHAIN" };
static uint64_t chain_route;

/* Plug the chained device router in behind the one on host port @port */
static void plug_chain(unsigned port)
{
    USB4Router *pr = router_at(chain_route & 0xff);
    unsigned adp = (chain_route >> 8) & 0xff;

    if (!chain_route || (chain_route & 0xff) != (port == 1 ? 1 : 3) || !pr) {
        return;
    }
    for (unsigned i = 1; i < pr->nports; i++) {
        if (pr->ports[i].lane[0] && pr->ports[i].lane[0]->num == adp) {
            usb4_fabric_attach_chained(fab, &adl_dev[port - 1], i, &chain_dev,
                                       NULL);
            return;
        }
    }
}

static void plug(unsigned port, bool on)
{
    if (on && !present[port - 1]) {
        adl_dev[port - 1].model = dev_model;
        adl_dev[port - 1].dialect = dev_dialect;
        /* the replayed dock: its captured link controller UUID */
        adl_dev[port - 1].lc_captured = dev_dialect == USB4_DIALECT_TB3 &&
                                        !ar_mode;
        adl_dev[port - 1].ndfp = chain_route ? 1 : 0;
        usb4_fabric_attach(fab, port, &adl_dev[port - 1], NULL);
        plug_chain(port);
    } else if (!on && present[port - 1]) {
        usb4_fabric_detach(fab, port);
    }
    if (on != present[port - 1]) {
        ev_epoch_port(port);
    }
    present[port - 1] = on;
}

static void run(FILE *fp)
{
    char line[4096];
    int64_t base = 0;
    int dom = -1;

    while (fgets(line, sizeof(line), fp)) {
        char *tok[80];
        unsigned nt = 0;
        double t;

        for (char *p = strtok(line, " \n"); p && nt < 80;
             p = strtok(NULL, " \n")) {
            tok[nt++] = p;
        }
        if (!nt) {
            continue;
        }
        if (tok[0][0] == 'V') {
            v2 = atoi(tok[1]) >= 2;
            continue;
        }
        if (tok[0][0] == 'D') {
            USB4FabricConfig cfg = {
                .profile = USB4_PROFILE_USB4_GENERIC,
                .dialect = USB4_DIALECT_USB4,
                .router_vendor_id = 0x1b36, .router_device_id = 0x00f4,
                .num_usb4_ports = 2,
                .host_model = USB4_HOST_MODEL_INTEL_ADL,
            };

            if (fab) {
                usb4_fabric_free(fab);
            }
            dom = atoi(tok[1]);
            cur_dom = dom;
            cfg.host_domain = dom;
            dev_model = nt > 2 && !strcmp(tok[2], "asm2464") ?
                        USB4_DEVICE_MODEL_ASM2464 : USB4_DEVICE_MODEL_DEFAULT;
            dev_dialect = nt > 2 && !strcmp(tok[2], "tb3") ?
                          USB4_DIALECT_TB3 : USB4_DIALECT_USB4;
            chain_route = 0;
            if (nt > 3 && strchr(tok[3], ':')) {
                const char *m = strchr(tok[3], ':') + 1;

                chain_route = strtoull(tok[3], NULL, 16);
                chain_dev.model = !strcmp(m, "asm2464") ?
                                  USB4_DEVICE_MODEL_ASM2464 :
                                  USB4_DEVICE_MODEL_DEFAULT;
                chain_dev.dialect = !strcmp(m, "tb3") ? USB4_DIALECT_TB3
                                                      : USB4_DIALECT_USB4;
            }
            ev_epoch();
#ifdef FABRIC_TEST_ICM
            if (nt > 2 && !strcmp(tok[2], "ar")) {
                /*
                 * The P14s: Alpine Ridge LP host router with the captured
                 * link controller UUID (ICM-PROTOCOL.md 5.1), the dock as
                 * a tb3 device router with the captured names, and the
                 * firmware CM as the capture shows it (driver ready
                 * 0x0100e203 0x28010b60: RTD3, security user, ACL 16).
                 */
                static const uint8_t hu[16] = {
                    0xcd, 0x01, 0x00, 0x00, 0x00, 0x82, 0x80, 0x88,
                    0xa0, 0x59, 0x61, 0x8a, 0x10, 0xa1, 0x20, 0x02,
                };
                USB4ICMConfig icfg = {
                    .dialect = USB4_ICM_DIALECT_AR, .device_id = 0x15bf,
                    .security = 1, .rtd3 = true, .boot_acl_slots = 16,
                };

                cfg.profile = USB4_PROFILE_TB3_ALPINE_RIDGE;
                cfg.dialect = USB4_DIALECT_TB3;
                cfg.router_vendor_id = 0x8086;
                cfg.router_device_id = 0x15c0;
                cfg.num_usb4_ports = 1;
                cfg.host_model = USB4_HOST_MODEL_MINIMAL;
                memcpy(cfg.uuid.data, hu, sizeof(hu));
                memset(icfg.boot_acl, 0xff, sizeof(icfg.boot_acl));
                dev_dialect = USB4_DIALECT_TB3;
                ar_mode = true;
                fake_vendor_name = "CalDigit, Inc.";
                fake_model_name = "TS3 Plus";
                if (icm) {
                    usb4_icm_free(icm);
                }
                fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
                icm = usb4_icm_new(fab, &icfg);
                usb4_fabric_reset(fab);
                icm_n = 0;
                icm_dr = 0;
                have_conn = false;
                present[0] = present[1] = false;
                n_mev = 0;
                advance(10);
                base = now_ms;
                drain();
                continue;
            }
#endif
            fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
            present[0] = present[1] = false;
            n_mev = 0;
            advance(10);
            base = now_ms;
            drain();
            continue;
        }
        if (tok[0][0] == 'P') {
            plug(atoi(tok[1]), atoi(tok[2]));
            advance(1);
            drain();
#ifdef FABRIC_TEST_ICM
            if (icm && present[0]) {
                /*
                 * The capture starts with the dock already approved by
                 * an earlier client session (approved at T:9): replay
                 * that session unseen (driver ready, approve, driver
                 * unloads) and forget its frames.
                 */
                uint32_t dr = 3, ap[6] = { 4, 0, 0, 0, 0, 0x10 };

                icm_command(&dr, 1);
                advance(1);
                drain();
                icm_command(ap, 6);
                advance(1);
                drain();
                usb4_icm_mailbox(icm, 0x07, 0);
                advance(1);
                drain();
                icm_n = 0;
                icm_dr = 0;
            }
#endif
            n_mev = 0;
            base = now_ms;
            continue;
        }
        if (tok[0][0] == 'I') {
            uint32_t data[60];
            unsigned n = nt - 4;

            for (unsigned i = 0; i < n; i++) {
                data[i] = strtoul(tok[4 + i], NULL, 16);
            }
            xfer(USB4_PDF_WRITE, 0, atoi(tok[1]), atoi(tok[2]), atoi(tok[3]),
                 n, data);
            /* The earlier CM has seen and acknowledged its events. */
            for (int k = 0; k < 20; k++) {
                advance(1);
                drain();
                while (n_mev) {
                    uint32_t dw[3] = { 0, 0, USB4_HP_ACK | (mev[0].adp << 8) |
                                       ((mev[0].unplug ? 3u : 2u) << 30) };

                    send_raw(USB4_PDF_NOTIFY, dw, 3, false);
                    memmove(&mev[0], &mev[1], --n_mev * sizeof(mev[0]));
                    drain();
                }
            }
            base = now_ms;
            continue;
        }
        t = atof(tok[1]);
        if ((int64_t)t + base > now_ms) {
            advance((int64_t)t + base - now_ms);
        }
        drain();
        switch (tok[0][0]) {
        case 'R': case 'W': {
            bool rd = tok[0][0] == 'R';
            unsigned b = v2 ? 3 : 2;
            uint64_t route = v2 ? strtoull(tok[2], NULL, 16) : 0;
            unsigned cs = strtoul(tok[b], NULL, 10);
            unsigned adp = strtoul(tok[b + 1], NULL, 10);
            unsigned off = strtoul(tok[b + 2], NULL, 10);
            unsigned n = strtoul(tok[b + 3], NULL, 10), k = b + 4;
            uint32_t data[64] = { 0 };
            int r, want_err = 0;
            Stats *s = &st[route != 0];
            rw_before = *s;
            rw_route = route;
            rw_pending = true;

            if (!rd) {
                for (unsigned i = 0; i < n; i++) {
                    data[i] = strtoul(tok[k++], NULL, 16);
                }
            }
            r = xfer(rd ? USB4_PDF_READ : USB4_PDF_WRITE, route, cs, adp, off,
                     n, data);
            if (!strcmp(tok[k], "ERR")) {
                want_err = atoi(tok[k + 1]) + 1;
            } else if (r == 0 && !strncmp(tok[k], "OK/", 3)) {
                /*
                 * Response header: Address, Length, Adapter Num and
                 * Configuration Space (Table 6-3); the Sequence Number
                 * differs (the replay sends 0).
                 */
                unsigned int want = 0;
                uint32_t mask = ~(3u << 27);

                sscanf(tok[k] + 3, "%x", &want);
                s->hdr++;
                if (!((want ^ rsp_dw2) & mask)) {
                    s->hdr_ok++;
                } else {
                    note_miss(route, cs | 0x400, adp, off, want & mask,
                              rsp_dw2 & mask, t);
                    if (verbose) {
                        printf("d%d %.3f r%" PRIx64 " %s cs%u adp%u off "
                               "0x%x: header want %08x got %08x\n", dom, t,
                               route, rd ? "read" : "write", cs, adp, off,
                               want & mask, rsp_dw2 & mask);
                    }
                }
            }
            if (!rd) {
                s->wr_req++;
                if (r == want_err) {
                    s->wr_req_ok++;
                } else {
                    note_miss(route, cs, adp, off, want_err, r, t);
                    if (verbose) {
                        printf("d%d %.3f r%" PRIx64 " write cs%u adp%u off "
                               "0x%x: want %d got %d\n", dom, t, route, cs,
                               adp, off, want_err, r);
                    }
                }
                break;
            }
            s->rd_req++;
            if (want_err || r) {
                s->rd_dw += n;
                if (r == want_err) {
                    s->rd_req_ok++;
                    s->rd_dw_ok += n;
                } else {
                    note_miss(route, cs | 0x100, adp, off, want_err, r, t);
                    if (verbose) {
                        printf("d%d %.3f r%" PRIx64 " read cs%u adp%u off "
                               "0x%x: want err %d got %d\n", dom, t, route,
                               cs, adp, off, want_err, r);
                    }
                }
                break;
            }
            {
                bool all = true;

                for (unsigned i = 0; i < n; i++) {
                    uint32_t want = strtoul(tok[k + 1 + i], NULL, 16);

                    s->rd_dw++;
                    if (vendor_specific(route, cs, adp, off + i)) {
                        s->vs_dw++;
                        s->vs_dw_ok += want == data[i];
                    }
                    if (want == data[i]) {
                        s->rd_dw_ok++;
                    } else {
                        all = false;
                        note_miss(route, cs, adp, off + i, want, data[i], t);
                        if (verbose) {
                            printf("d%d %.3f r%" PRIx64 " cs%u adp%u off "
                                   "0x%x: want %08x got %08x\n", dom, t,
                                   route, cs, adp, off + i, want, data[i]);
                        }
                    }
                }
                s->rd_req_ok += all;
            }
            break;
        }
        case 'F': {
            /*
             * A device router's event: matched in order against that
             * router's model events of the current epoch. Model events
             * passed over to reach the match are extra and dropped, so
             * a reversed pair matches once, not twice.
             */
            uint64_t route = strtoull(tok[2], NULL, 16);
            unsigned adp = atoi(tok[3]), j;
            bool unplug = atoi(tok[4]), found = false;
            unsigned i = rt_index(route);

            rt[i].ev_cap++;
            for (j = 0; j < rt[i].n_evq; j++) {
                if (rt[i].ev_q[j].adp == adp &&
                    rt[i].ev_q[j].unplug == unplug) {
                    rt[i].ev_extra += j;
                    rt[i].n_evq -= j + 1;
                    memmove(&rt[i].ev_q[0], &rt[i].ev_q[j + 1],
                            rt[i].n_evq * sizeof(DevEv));
                    rt[i].ev_ok++;
                    found = true;
                    break;
                }
            }
            if (!found) {
                note_miss(route, 0x200, adp, unplug, 1, 0, t);
                if (verbose) {
                    printf("d%d %.3f r%" PRIx64 " event adp %u unplug %d: "
                           "not from the model\n", dom, t, route, adp,
                           unplug);
                }
            }
            break;
        }
        case 'E': {
            unsigned adp = atoi(tok[2]);
            bool unplug = atoi(tok[3]);

            ev_cnt++;
            if (!n_mev && (adp == 1 || adp == 3) &&
                present[adp / 2] == unplug) {
                /* A cable change the capture shows: apply it. */
                plug(adp / 2 + 1, !unplug);
                advance(1);
                drain();
            }
            for (unsigned j = 0; j < n_mev && j < 3; j++) {
                if (mev[j].adp == adp && mev[j].unplug == unplug) {
                    /* events the model sent before this one are extra */
                    ack_extra(j);
                    memmove(&mev[0], &mev[1], --n_mev * sizeof(mev[0]));
                    ev_ok++;
                    adp = 0;
                    break;
                }
            }
            if (!adp) {
                break;
            } else {
                note_miss(0, 0x200, adp, unplug, 1, n_mev ? mev[0].adp : 0,
                          t);
                if (verbose) {
                    printf("d%d %.3f event adp %u unplug %d: model %s %u\n",
                           dom, t, adp, unplug, n_mev ? "has" : "none",
                           n_mev ? mev[0].adp : 0);
                }
            }
            break;
        }
        case 'S':
            /* Platform power cycle (runtime D3cold) of the host router */
            ev_epoch();
            usb4_fabric_reset(fab);
            drain();
            break;
#ifdef FABRIC_TEST_ICM
        case 'C': case 'Q': case 'N': {
            uint32_t w[64];
            unsigned n = MIN(nt - 2, 64);

            for (unsigned i = 0; i < n; i++) {
                w[i] = strtoul(tok[2 + i], NULL, 16);
            }
            if (tok[0][0] == 'C') {
                icm_command(w, n);
                drain();
                break;
            }
            if (tok[0][0] == 'N' && (w[0] & 0xff) == 4 && present[0]) {
                /* the captured unplug: pull the dock */
                plug(1, false);
                advance(1);
                drain();
            } else if (tok[0][0] == 'N' && (w[0] & 0xff) == 3 &&
                       !present[0]) {
                /* the captured plug */
                plug(1, true);
                advance(1);
                drain();
            }
            icm_compare(tok[0][0] == 'N', w, n, t);
            break;
        }
#endif
        case 'A': {
            uint32_t dw[3] = { 0, 0, USB4_HP_ACK | (atoi(tok[2]) << 8) |
                               ((atoi(tok[3]) ? 3u : 2u) << 30) };

            send_raw(USB4_PDF_NOTIFY, dw, 3, false);
            drain();
            break;
        }
        default:
            break;
        }
        if (rw_pending) {
            rt_add(rw_route, &st[rw_route != 0], &rw_before);
            rw_pending = false;
        }
        if (n_mev > 3) {
            ack_extra(n_mev - 3);
        }
    }
}

static int cmp_miss(const void *a, const void *b)
{
    return (int)((const Miss *)b)->count - (int)((const Miss *)a)->count;
}

int main(int argc, char **argv)
{
    FILE *fp = argc >= 2 ? fopen(argv[1], "r") : NULL;
    unsigned top;
    double pct;

    if (!fp) {
        fprintf(stderr, "usage: %s <replay file>\n", argv[0]);
        return 2;
    }
    usb4_test_trace = getenv("USB4_TRACE") != NULL;
    verbose = getenv("ADL_VERBOSE") != NULL;
    run(fp);
    fclose(fp);

    qsort(miss, n_miss, sizeof(miss[0]), cmp_miss);
    top = getenv("ADL_TOP") ? atoi(getenv("ADL_TOP")) : 40;
    printf("Mismatching registers (%scs adp off: count, first want/got):\n",
           v2 ? "route " : "");
    for (unsigned i = 0; i < n_miss && i < top; i++) {
        const char *what = miss[i].cs & 0x800 ? "icm" :
                           miss[i].cs & 0x400 ? "hdr" :
                           miss[i].cs & 0x200 ? "event" :
                           miss[i].cs & 0x100 ? "error" : "dword";
        char rt[24] = "";

        if (v2) {
            snprintf(rt, sizeof(rt), "r%" PRIx64 " ", miss[i].route);
        }
        printf("  %-5s %scs%u adp%-2u 0x%03x: %4u x  want %08x got %08x "
               "(t=%.0f ms)\n", what, rt, miss[i].cs & 0xff, miss[i].adp,
               miss[i].off, miss[i].count, miss[i].want, miss[i].got,
               miss[i].t);
    }
    for (unsigned c = 0; c < 2; c++) {
        Stats *s = &st[c];
        double p = s->rd_dw ? 100.0 * s->rd_dw_ok / s->rd_dw : 0;

        if (!s->rd_req && !s->wr_req) {
            continue;
        }
        if (v2) {
            printf("%s:\n", c ? "device routers" : "host router");
        }
        printf("reads: %lu requests, %lu fully matching; %lu dwords, %lu "
               "matching (%.1f%%)\n", s->rd_req, s->rd_req_ok, s->rd_dw,
               s->rd_dw_ok, p);
        printf("  USB4-defined registers: %lu dwords, %lu matching "
               "(%.1f%%); vendor-specific: %lu dwords, %lu matching "
               "(%.1f%%)\n", s->rd_dw - s->vs_dw, s->rd_dw_ok - s->vs_dw_ok,
               s->rd_dw > s->vs_dw ? 100.0 * (s->rd_dw_ok - s->vs_dw_ok) /
                                     (s->rd_dw - s->vs_dw) : 0,
               s->vs_dw, s->vs_dw_ok,
               s->vs_dw ? 100.0 * s->vs_dw_ok / s->vs_dw : 0);
        printf("writes: %lu requests, %lu with the captured outcome\n",
               s->wr_req, s->wr_req_ok);
        printf("response headers: %lu compared, %lu matching\n", s->hdr,
               s->hdr_ok);
    }
    printf("hot plug events: %lu captured, %lu matched, %lu extra from "
           "the model\n", ev_cnt, ev_ok, ev_extra);
#ifdef FABRIC_TEST_ICM
    if (icm_cap[0] + icm_cap[1] + icm_cap[2]) {
        printf("ICM responses: %lu captured, %lu matching\n", icm_cap[0],
               icm_ok[0]);
        printf("ICM device connected: %lu captured, %lu matching; "
               "disconnected: %lu captured, %lu matching; %lu model "
               "frames not in the capture\n", icm_cap[1], icm_ok[1],
               icm_cap[2], icm_ok[2], icm_n + icm_extra);
    }
    if (getenv("AR_STRICT_ICM") &&
        (icm_ok[0] != icm_cap[0] || icm_ok[1] != icm_cap[1] ||
         icm_ok[2] != icm_cap[2])) {
        printf("FAIL: ICM responses or events differ\n");
        return 1;
    }
#endif
    if (dev_ev_cnt) {
        printf("device router hot plug events: %lu from the model, "
               "acknowledged%s\n", dev_ev_cnt,
               v2 ? "" : ", not compared");
    }
    /* Per router, by domain and route */
    ev_epoch();
    for (unsigned i = 0; i < n_rt; i++) {
        Stats *s = &rt[i].s;

        printf("d%d router %" PRIx64 ": reads %lu/%lu dwords (%.1f%%), "
               "writes %lu/%lu, headers %lu/%lu", rt[i].dom, rt[i].route,
               s->rd_dw_ok, s->rd_dw,
               s->rd_dw ? 100.0 * s->rd_dw_ok / s->rd_dw : 0,
               s->wr_req_ok, s->wr_req, s->hdr_ok, s->hdr);
        if (rt[i].route) {
            printf(", hot plug events %lu captured, %lu matched, %lu from "
                   "the model (%lu extra)", rt[i].ev_cap, rt[i].ev_ok,
                   rt[i].ev_model, rt[i].ev_extra);
        }
        printf("\n");
    }
    {
        /* ADL_MIN_MATCH: all routers; ASM_MIN_MATCH: device routers */
        unsigned long dw = st[0].rd_dw + st[1].rd_dw;
        unsigned long ok = st[0].rd_dw_ok + st[1].rd_dw_ok;

        pct = dw ? 100.0 * ok / dw : 0;
    }
    /*
     * A threshold needs traffic to judge: no compared reads (a replay
     * without that router) fails rather than passes.
     */
    if (getenv("ASM_MIN_MATCH") && !st[1].rd_dw) {
        printf("FAIL: ASM_MIN_MATCH set but no device router reads were "
               "compared\n");
        return 1;
    }
    if (getenv("ASM_MIN_MATCH") &&
        100.0 * st[1].rd_dw_ok / st[1].rd_dw < atof(getenv("ASM_MIN_MATCH"))) {
        printf("FAIL: device routers below ASM_MIN_MATCH=%s%%\n",
               getenv("ASM_MIN_MATCH"));
        return 1;
    }
    /* Response headers are exact: with a threshold, any mismatch fails */
    if ((getenv("ADL_MIN_MATCH") || getenv("ASM_MIN_MATCH")) &&
        (st[0].hdr != st[0].hdr_ok || st[1].hdr != st[1].hdr_ok)) {
        printf("FAIL: response header mismatches\n");
        return 1;
    }
    if (getenv("ADL_MIN_MATCH") && !st[0].rd_dw) {
        printf("FAIL: ADL_MIN_MATCH set but no host router reads were "
               "compared\n");
        return 1;
    }
    if (getenv("ADL_MIN_MATCH") && pct < atof(getenv("ADL_MIN_MATCH"))) {
        printf("FAIL: below ADL_MIN_MATCH=%s%%\n", getenv("ADL_MIN_MATCH"));
        return 1;
    }
    return 0;
}
