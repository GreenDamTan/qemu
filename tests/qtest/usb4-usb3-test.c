/*
 * qtest for USB3 tunneling (docs/USB3-TUNNEL.md): QEMU USB devices on a
 * qemu-xhci appear while a connection manager has the USB3 Gen X tunnel
 * to their device router up, and go away when it goes down.
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. A software connection
 * manager over ring 0 (usb4-generic, i440FX) builds the tunnel as the
 * Connection Manager Guide 2.0 section 5.5.1 and xHCI98's tbt_u4cm.c do
 * (USB3 Tunneling On, bandwidth handshake, HopID 8 paths both ways at
 * weight 2, Path Enable with Valid on the Down adapter, then the Up
 * adapter) and takes it down (5.5.2); a small xHCI driver then addresses
 * the usb-storage behind the tunnel and reads sectors with bulk-only
 * SCSI commands (the data through the tunnel). Covered: setup, data,
 * teardown, surprise unplug (device_del, x-cable), a fault rule
 * combined with it (docs/FAULTS.md), a usb-hub subtree, system reset,
 * the pre-OS firmware CM's USB3 tunnel (preos-usb3), configuration
 * refusals, and the Thunderbolt 3 half: under the firmware CM (Alpine
 * Ridge with approve, Ice Lake at plug) USB reaches a TB3 dock through
 * the PCIe tunnel to the dock's own xHCI.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "libqos/malloc-pc.h"
#include "qobject/qdict.h"

#define MS              (1000 * 1000LL)

/* NHI (host interface) BAR0 and ring registers, Spec Table 12-10 */
#define NHI_BAR         0xd0000000u
#define NHI_DEVFN       (4 << 3)
#define TX_RING(n)      (0x00000 + (n) * 0x10)
#define RX_RING(n)      (0x08000 + (n) * 0x10)
#define  RING_BASE_LO   0x0
#define  RING_BASE_HI   0x4
#define  RING_INDEX     0x8
#define  RING_SIZE      0xc
#define TX_CTRL(n)      (0x19800 + (n) * 0x20)
#define RX_CTRL(n)      (0x29800 + (n) * 0x20)
#define RX_PDF(n)       (0x29804 + (n) * 0x20)
#define RING_VALID      (1u << 31)
#define RING_RAW        (1u << 30)
#define INMAIL_DATA     0x39900
#define INMAIL_CMD      0x39904
#define DESC_DD         (1u << 21)
#define DESC_RS         (1u << 22)
#define DESC_IE         (1u << 23)
#define RING_N          16
#define BUF_SIZE        256

/* Control packets (Spec Table 6-3), config spaces (6.4.2.2) */
#define PDF_READ        1
#define PDF_WRITE       2
#define PDF_NOTIFY      3
#define PDF_HOTPLUG     5
#define PDF_ICM_EVENT   10
#define PDF_ICM_CMD     11
#define PDF_ICM_RESP    12
#define CS_PATH         0
#define CS_ADAPTER      1
#define CS_ROUTER       2
#define CAP_PROTO       4

/*
 * Adapters (hw/usb4/usb4-router.c layouts): minimal host with two USB4
 * ports, USB3 Gen X Down for port 1 = 8; plain device router, lane 0 =
 * 1, USB3 Gen X Up = 4.
 */
#define H_LANE          1
#define H_PCIE          6
#define H_USB3          8
#define D_LANE          1
#define D_USB3          4
/* ADP_USB3_GX_CS_0..4 (Spec Table 8-14), relative to the capability */
#define USB3_PE         (1u << 31)
#define USB3_V          (1u << 30)
#define USB3_HCA        (1u << 31)      /* CS_1 */
#define USB3_CMR        (1u << 31)      /* CS_2 */
#define USB3_ULV        (1u << 7)       /* CS_4 */
/* ROUTER_CS_5 / _6 (Spec Table 8-11 / 8-12) */
#define RT_PTO          (1u << 24)
#define RT_UTO          (1u << 25)
#define RT_CV           (1u << 31)
#define RT_CR           (1u << 25)
/* Lane HopIDs of the USB3 paths, as a CM allocates them (not 8 on purpose) */
#define HOP_DOWN        9
#define HOP_UP          10

#define XHCI_BAR        0xd1000000u
#define XHCI_DEVFN      (5 << 3)
#define ENC0            "/machine/peripheral/enc0"
#define U4              "/machine/peripheral/u4"

typedef struct T {
    QTestState *qts;
    QGuestAllocator alloc;
    uint64_t tx_ring, rx_ring, tx_buf, rx_buf;
    unsigned tx_pi, rx_ci, rx_next;
    unsigned hp;                    /* hot plug events acknowledged */
    uint32_t last_hp;               /* the last one's dword 2 */
    char *img;
} T;

/* ------------------------------------------------------------------ */
/* Helpers                                                              */
/* ------------------------------------------------------------------ */

static uint32_t cfg_addr(int bus, int devfn, int off)
{
    return 0x80000000u | (bus << 16) | (devfn << 8) | (off & 0xfc);
}

static uint32_t cfg_readl(T *t, int bus, int devfn, int off)
{
    qtest_outl(t->qts, 0xcf8, cfg_addr(bus, devfn, off));
    return qtest_inl(t->qts, 0xcfc);
}

static void cfg_writel(T *t, int bus, int devfn, int off, uint32_t val)
{
    qtest_outl(t->qts, 0xcf8, cfg_addr(bus, devfn, off));
    qtest_outl(t->qts, 0xcfc, val);
}

static void step(T *t, int64_t ms)
{
    qtest_clock_step(t->qts, ms * MS);
}

static char *qom_get_str(T *t, const char *path, const char *prop)
{
    QDict *rsp = qtest_qmp(t->qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': %s}}", path, prop);
    char *s = g_strdup(qdict_get_str(rsp, "return"));

    qobject_unref(rsp);
    return s;
}

static bool qom_get_bool(T *t, const char *path, const char *prop)
{
    QDict *rsp = qtest_qmp(t->qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': %s}}", path, prop);
    bool b = qdict_get_bool(rsp, "return");

    qobject_unref(rsp);
    return b;
}

static void qom_set_str(T *t, const char *path, const char *prop,
                        const char *val)
{
    qtest_qmp_assert_success(t->qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': %s, 'value': %s}}",
                             path, prop, val);
}

static void qom_set_bool(T *t, const char *path, const char *prop, bool val)
{
    qtest_qmp_assert_success(t->qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': %s, 'value': %i}}",
                             path, prop, val);
}

static bool peripheral_exists(T *t, const char *id)
{
    g_autofree char *path = g_strdup_printf("/machine/peripheral/%s", id);
    QDict *rsp = qtest_qmp(t->qts, "{'execute': 'qom-list', 'arguments': "
                           "{'path': %s}}", path);
    bool ok = qdict_haskey(rsp, "return");

    qobject_unref(rsp);
    return ok;
}

/* x-usb3-tunnel of enc0 contains @needle (logged otherwise) */
static bool usb3_has(T *t, const char *needle)
{
    g_autofree char *s = qom_get_str(t, ENC0, "x-usb3-tunnel");

    if (!strstr(s, needle)) {
        g_test_message("x-usb3-tunnel: %s (wanted %s)", s, needle);
        return false;
    }
    return true;
}

/* USB device @id attached to its port */
static bool usb_attached(T *t, const char *id)
{
    g_autofree char *path = g_strdup_printf("/machine/peripheral/%s", id);

    return qom_get_bool(t, path, "attached");
}

/* A raw 1 MiB image: sector n (n < 4) holds bytes (n * 37 + i) & 0xff */
static char *make_img(void)
{
    char *name;
    int fd = g_file_open_tmp("usb4-usb3-XXXXXX", &name, NULL);
    g_autofree uint8_t *img = g_malloc0(1024 * 1024);
    FILE *f;

    g_assert(fd >= 0);
    close(fd);
    for (unsigned n = 0; n < 4; n++) {
        for (unsigned i = 0; i < 512; i++) {
            img[512 * n + i] = (n * 37 + i) & 0xff;
        }
    }
    /* binary: a text-mode write() would expand 0x0a on Windows */
    f = fopen(name, "wb");
    g_assert(f);
    g_assert_cmpuint(fwrite(img, 1, 1024 * 1024, f), ==, 1024 * 1024);
    fclose(f);
    return name;
}

static void t_stop(T *t)
{
    alloc_destroy(&t->alloc);
    qtest_quit(t->qts);
    unlink(t->img);
    g_free(t->img);
    g_free(t);
}

/* ------------------------------------------------------------------ */
/* Ring 0 (raw mode), as tests/qtest/usb4-fault-test.c                 */
/* ------------------------------------------------------------------ */

static void nhi_wr(T *t, uint32_t off, uint32_t v)
{
    qtest_writel(t->qts, NHI_BAR + off, v);
}

static uint32_t nhi_rd(T *t, uint32_t off)
{
    return qtest_readl(t->qts, NHI_BAR + off);
}

static void desc_write(T *t, uint64_t ring, unsigned i, uint64_t addr,
                       uint32_t dw2)
{
    uint64_t d = ring + i * 16;

    qtest_writel(t->qts, d, (uint32_t)addr);
    qtest_writel(t->qts, d + 4, addr >> 32);
    qtest_writel(t->qts, d + 8, dw2);
    qtest_writel(t->qts, d + 12, 0);
}

static void rx_post(T *t, unsigned n)
{
    while (n--) {
        desc_write(t, t->rx_ring, t->rx_ci, t->rx_buf + t->rx_ci * BUF_SIZE,
                   DESC_RS | DESC_IE);
        t->rx_ci = (t->rx_ci + 1) % RING_N;
    }
    nhi_wr(t, RX_RING(0) + RING_INDEX, t->rx_ci);
}

/* Map the NHI and (re)start ring 0, e.g. after a host router reset */
static void rings_setup(T *t, int bus, int devfn)
{
    cfg_writel(t, bus, devfn, 0x10, NHI_BAR);
    cfg_writel(t, bus, devfn, 0x14, 0);
    cfg_writel(t, bus, devfn, 0x04, 0x6);
    if (!t->tx_ring) {
        t->tx_ring = guest_alloc(&t->alloc, RING_N * 16);
        t->rx_ring = guest_alloc(&t->alloc, RING_N * 16);
        t->tx_buf = guest_alloc(&t->alloc, RING_N * BUF_SIZE);
        t->rx_buf = guest_alloc(&t->alloc, RING_N * BUF_SIZE);
    }
    t->tx_pi = t->rx_ci = t->rx_next = 0;
    nhi_wr(t, TX_RING(0) + RING_BASE_LO, (uint32_t)t->tx_ring);
    nhi_wr(t, TX_RING(0) + RING_BASE_HI, t->tx_ring >> 32);
    nhi_wr(t, TX_RING(0) + RING_SIZE, RING_N);
    nhi_wr(t, TX_CTRL(0), RING_VALID | RING_RAW);
    nhi_wr(t, RX_RING(0) + RING_BASE_LO, (uint32_t)t->rx_ring);
    nhi_wr(t, RX_RING(0) + RING_BASE_HI, t->rx_ring >> 32);
    nhi_wr(t, RX_RING(0) + RING_SIZE, RING_N | (BUF_SIZE << 16));
    nhi_wr(t, RX_PDF(0), 0xffffffff);
    nhi_wr(t, RX_CTRL(0), RING_VALID | RING_RAW);
    rx_post(t, RING_N - 1);
}

static uint32_t crc32c(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffff;

    while (n--) {
        c ^= *p++;
        for (int b = 0; b < 8; b++) {
            c = (c >> 1) ^ ((c & 1) ? 0x82f63b78 : 0);
        }
    }
    return ~c;
}

static void tx_frame(T *t, unsigned pdf, const uint32_t *w, unsigned n)
{
    uint8_t buf[BUF_SIZE];
    uint64_t b = t->tx_buf + t->tx_pi * BUF_SIZE;

    for (unsigned i = 0; i < n; i++) {
        stl_be_p(buf + 4 * i, w[i]);
    }
    stl_be_p(buf + 4 * n, crc32c(buf, 4 * n));
    qtest_memwrite(t->qts, b, buf, 4 * n + 4);
    desc_write(t, t->tx_ring, t->tx_pi, b,
               (4 * n + 4) | (pdf << 12) | DESC_RS | DESC_IE);
    t->tx_pi = (t->tx_pi + 1) % RING_N;
    nhi_wr(t, TX_RING(0) + RING_INDEX, t->tx_pi << 16);
}

/* The next received frame: its PDF and words; 0 if none arrived. */
static unsigned rx_recv(T *t, uint32_t *w, unsigned *n)
{
    unsigned i = t->rx_next, len, pdf;
    uint32_t dw2;
    uint8_t buf[BUF_SIZE];

    if (((nhi_rd(t, RX_RING(0) + RING_INDEX) >> 16) & 0xffff) == i) {
        return 0;
    }
    dw2 = qtest_readl(t->qts, t->rx_ring + i * 16 + 8);
    g_assert_cmphex(dw2 & DESC_DD, ==, DESC_DD);
    len = dw2 & 0xfff;
    pdf = (dw2 >> 12) & 0xf;
    g_assert_cmpuint(len, >=, 8);
    qtest_memread(t->qts, t->rx_buf + i * BUF_SIZE, buf, len);
    g_assert_cmphex(crc32c(buf, len - 4), ==,
                    (uint32_t)ldl_be_p(buf + len - 4));
    *n = len / 4 - 1;
    for (unsigned k = 0; k < *n; k++) {
        w[k] = (uint32_t)ldl_be_p(buf + 4 * k);
    }
    t->rx_next = (i + 1) % RING_N;
    rx_post(t, 1);
    return pdf;
}

/* Acknowledge a hot plug event (Spec 6.8, Table 6-12) */
static void hp_ack(T *t, const uint32_t *w)
{
    uint32_t a[3] = {
        w[0] & 0x7fffffffu, w[1],
        7 | ((w[2] & 0x3f) << 8) | ((w[2] >> 31 ? 3u : 2u) << 30),
    };

    tx_frame(t, PDF_NOTIFY, a, 3);
    t->hp++;
    t->last_hp = w[2];
}

/* The next frame other than a hot plug event (acked), waited for */
static unsigned rx_wait(T *t, uint32_t *w, unsigned *n, int tries)
{
    for (int i = 0; i < tries; i++) {
        unsigned pdf = rx_recv(t, w, n);

        if (pdf == PDF_HOTPLUG) {
            hp_ack(t, w);
            i--;
            continue;
        }
        if (pdf) {
            return pdf;
        }
        step(t, 1);
    }
    return 0;
}

/* Collect (acknowledge) pending hot plug events */
static void settle(T *t)
{
    uint32_t w[64];
    unsigned n;

    for (int i = 0; i < 5; i++) {
        step(t, 20);
        while (rx_recv(t, w, &n)) {
            g_assert_cmpuint(n >= 3 ? 1 : 0, ==, 1);
            hp_ack(t, w);
        }
    }
}

static void ctl_send(T *t, unsigned pdf, uint64_t route, unsigned cs,
                     unsigned adp, unsigned off, unsigned n,
                     const uint32_t *in)
{
    uint32_t f[3 + 16];

    f[0] = route >> 32;
    f[1] = (uint32_t)route;
    f[2] = off | (n << 13) | (adp << 19) | (cs << 25);
    if (pdf == PDF_WRITE) {
        memcpy(&f[3], in, 4 * n);
    }
    tx_frame(t, pdf, f, 3 + (pdf == PDF_WRITE ? n : 0));
}

static void ctl_read(T *t, uint64_t route, unsigned cs, unsigned adp,
                     unsigned off, unsigned n, uint32_t *out)
{
    uint32_t w[64];
    unsigned got;

    ctl_send(t, PDF_READ, route, cs, adp, off, n, NULL);
    g_assert_cmpuint(rx_wait(t, w, &got, 50), ==, PDF_READ);
    g_assert_cmpuint(got, ==, 3 + n);
    memcpy(out, &w[3], 4 * n);
}

static uint32_t rd1(T *t, uint64_t route, unsigned cs, unsigned adp,
                    unsigned off)
{
    uint32_t v;

    ctl_read(t, route, cs, adp, off, 1, &v);
    return v;
}

static void ctl_write(T *t, uint64_t route, unsigned cs, unsigned adp,
                      unsigned off, unsigned n, const uint32_t *in)
{
    uint32_t w[64];
    unsigned got;

    ctl_send(t, PDF_WRITE, route, cs, adp, off, n, in);
    g_assert_cmpuint(rx_wait(t, w, &got, 50), ==, PDF_WRITE);
}

static void wr1(T *t, uint64_t route, unsigned cs, unsigned adp,
                unsigned off, uint32_t v)
{
    ctl_write(t, route, cs, adp, off, 1, &v);
}

static void rmw(T *t, uint64_t route, unsigned cs, unsigned adp,
                unsigned off, uint32_t clr, uint32_t set)
{
    wr1(t, route, cs, adp, off, (rd1(t, route, cs, adp, off) & ~clr) | set);
}

/* Capability @id in an adapter's chain (Spec 8.2.2) */
static unsigned adp_cap(T *t, uint64_t route, unsigned adp, unsigned id)
{
    unsigned ptr = rd1(t, route, CS_ADAPTER, adp, 1) & 0xff;

    for (int n = 0; ptr && n < 16; n++) {
        uint32_t h = rd1(t, route, CS_ADAPTER, adp, ptr);

        if (((h >> 8) & 0xff) == id) {
            return ptr;
        }
        ptr = h & 0xff;
    }
    g_assert_not_reached();
}

/*
 * One path entry (Spec Table 8-22): @adp's HopID @hop to @out HopID
 * @ohop. Credits at a lane adapter's ingress only; USB3 weight 2, priority
 * 3 (Guide Table 5-4); IFC at lane ingress, EFC and ESE elsewhere.
 */
static void path(T *t, uint64_t route, unsigned adp, unsigned hop,
                 unsigned out, unsigned ohop, unsigned credits)
{
    uint32_t e[2] = {
        ohop | (out << 11) | (credits << 17) | (1u << 31),
        2 | (3 << 8) | (credits ? 1u << 24 : (1u << 25 | 1u << 27)),
    };

    ctl_write(t, route, CS_PATH, adp, 2 * hop, 2, e);
}

static void path_clear(T *t, uint64_t route, unsigned adp, unsigned hop)
{
    uint32_t e[2] = { 0, 0 };

    ctl_write(t, route, CS_PATH, adp, 2 * hop, 2, e);
}

/* ------------------------------------------------------------------ */
/* Software connection manager (Guide 3.2, 5.5)                         */
/* ------------------------------------------------------------------ */

/* Guide 3.2.1: the host router, Valid and CMUV 1.0 */
static void cm_host(T *t)
{
    uint32_t v[4];

    ctl_read(t, 0, CS_ROUTER, 0, 1, 4, v);
    v[2] |= 1u << 31;
    v[3] = (v[3] & ~0xff00u) | 0x1000;
    ctl_write(t, 0, CS_ROUTER, 0, 1, 4, v);
    settle(t);
}

/*
 * The device router on host port 1 at route 1: Lock cleared on the host
 * lane adapter, ROUTER_CS_1-4 (depth 1, route, Valid, CMUV), then PCIe
 * and USB3 Tunneling On and Configuration Valid in a second write
 * (Guide 3.2.3 "must set USB3 Tunneling"), Configuration Ready waited for.
 */
static void cm_device(T *t)
{
    uint32_t v[4];
    int i;

    rmw(t, 0, CS_ADAPTER, H_LANE, 4, 1u << 31, 0);
    settle(t);
    ctl_read(t, 1, CS_ROUTER, 0, 1, 4, v);
    v[0] = (v[0] & ~(7u << 20)) | (1u << 20);
    v[1] = 1;
    v[2] = 1u << 31;
    v[3] = (v[3] & ~0xff00u) | 0x1000;
    ctl_write(t, 1, CS_ROUTER, 0, 1, 4, v);
    rmw(t, 1, CS_ROUTER, 0, 5, 0, RT_PTO | RT_UTO);
    rmw(t, 1, CS_ROUTER, 0, 5, 0, RT_CV);
    for (i = 0; i < 40 && !(rd1(t, 1, CS_ROUTER, 0, 6) & RT_CR); i++) {
        step(t, 10);
    }
    g_assert_cmpint(i, <, 40);
}

/*
 * Bandwidth on the host's USB3 Down adapter (Spec Table 8-14; Linux
 * usb4.c usb4_usb3_port_allocate_bandwidth, xHCI98 tbtU4Cmr/WriteBw):
 * Connection Manager Request, Host Controller Ack, scale, allocated
 * up/down, request cleared, ack cleared.
 */
static void cm_usb3_bandwidth(T *t, unsigned cd, unsigned units)
{
    rmw(t, 0, CS_ADAPTER, H_USB3, cd + 2, 0, USB3_CMR);
    g_assert_cmphex(rd1(t, 0, CS_ADAPTER, H_USB3, cd + 1) & USB3_HCA, ==,
                    USB3_HCA);
    /* consumed bandwidth reads 0: nothing behind it books any */
    g_assert_cmphex(rd1(t, 0, CS_ADAPTER, H_USB3, cd + 1) & 0xffffff, ==, 0);
    wr1(t, 0, CS_ADAPTER, H_USB3, cd + 3, 0);
    rmw(t, 0, CS_ADAPTER, H_USB3, cd + 2, 0xffffff, units | (units << 12));
    rmw(t, 0, CS_ADAPTER, H_USB3, cd + 2, USB3_CMR, 0);
    g_assert_cmphex(rd1(t, 0, CS_ADAPTER, H_USB3, cd + 1) & USB3_HCA, ==, 0);
    g_assert_cmphex(rd1(t, 0, CS_ADAPTER, H_USB3, cd + 2) & 0xffffff, ==,
                    units | (units << 12));
}

/*
 * Guide 5.5.1 steps 2-5: paths both ways, then Path Enable with Valid on
 * the host's USB3 Down adapter, then on the device's USB3 Up adapter.
 * The tunnel is up only after the last write.
 */
static void cm_usb3_up(T *t)
{
    unsigned cd = adp_cap(t, 0, H_USB3, CAP_PROTO);
    unsigned cu = adp_cap(t, 1, D_USB3, CAP_PROTO);

    /* Max Supported Link Rate 20 Gb/s, no USB3 link yet */
    g_assert_cmphex(rd1(t, 0, CS_ADAPTER, H_USB3, cd + 4) & 0x7f0ff, ==,
                    0x01000);
    cm_usb3_bandwidth(t, cd, 275);
    path(t, 0, H_USB3, 8, H_LANE, HOP_DOWN, 0);
    path(t, 1, D_LANE, HOP_DOWN, D_USB3, 8, 16);
    path(t, 1, D_USB3, 8, D_LANE, HOP_UP, 0);
    path(t, 0, H_LANE, HOP_UP, H_USB3, 8, 16);
    g_assert(usb3_has(t, "down "));
    rmw(t, 0, CS_ADAPTER, H_USB3, cd, 0, USB3_PE | USB3_V);
    g_assert(usb3_has(t, "down "));
    rmw(t, 1, CS_ADAPTER, D_USB3, cu, 0, USB3_PE | USB3_V);
    g_assert(usb3_has(t, "up reason=up"));
    /* the USB3 link is in U0 with USB3 Link Valid on both adapters */
    g_assert_cmphex(rd1(t, 0, CS_ADAPTER, H_USB3, cd + 4) & 0xfff, ==,
                    USB3_ULV);
    g_assert_cmphex(rd1(t, 1, CS_ADAPTER, D_USB3, cu + 4) & 0xfff, ==,
                    USB3_ULV);
}

/*
 * Guide 5.5.2: Path Enable cleared (Valid kept, as xHCI98's tbtU4Disable)
 * on the Down adapter first, which takes the tunnel down at once; then
 * the Up adapter, the paths, and the bandwidth released.
 */
static void cm_usb3_down(T *t)
{
    unsigned cd = adp_cap(t, 0, H_USB3, CAP_PROTO);
    unsigned cu = adp_cap(t, 1, D_USB3, CAP_PROTO);

    rmw(t, 0, CS_ADAPTER, H_USB3, cd, USB3_PE, 0);
    g_assert(usb3_has(t, "down reason=admin-down"));
    g_assert(usb3_has(t, "attached=stor0:0"));
    g_assert_cmphex(rd1(t, 0, CS_ADAPTER, H_USB3, cd + 4) & USB3_ULV, ==, 0);
    rmw(t, 1, CS_ADAPTER, D_USB3, cu, USB3_PE, 0);
    path_clear(t, 0, H_USB3, 8);
    path_clear(t, 1, D_LANE, HOP_DOWN);
    path_clear(t, 1, D_USB3, 8);
    path_clear(t, 0, H_LANE, HOP_UP);
    cm_usb3_bandwidth(t, cd, 0);
}

/* ------------------------------------------------------------------ */
/* A small xHCI driver (xHCI 1.2 sections 4.2-4.6)                      */
/* ------------------------------------------------------------------ */

#define XR_TRBS         256
#define TRB_C           (1u << 0)
#define TRB_ISP         (1u << 2)
#define TRB_IOC         (1u << 5)
#define TRB_IDT         (1u << 6)
#define TRB_TYPE(t)     ((t) << 10)
#define TRB_GET_TYPE(c) (((c) >> 10) & 0x3f)
#define TRB_GET_CC(s)   ((s) >> 24)
#define TRB_GET_SLOT(c) ((c) >> 24)
#define TR_NORMAL       1
#define TR_SETUP        2
#define TR_DATA         3
#define TR_STATUS       4
#define CR_ENABLE_SLOT  9
#define CR_DISABLE_SLOT 10
#define CR_ADDRESS_DEV  11
#define CR_CONFIG_EP    12
#define ER_TRANSFER     32
#define ER_CMD_DONE     33
#define ER_PORT_STATUS  34
#define CC_SUCCESS      1
#define CC_SHORT        13
#define PORTSC(n)       (0x400 + 0x10 * (n))
#define PORTSC_CCS      (1u << 0)
#define PORTSC_PR       (1u << 4)
#define PORTSC_PP       (1u << 9)
#define PORTSC_SPEED(v) (((v) >> 10) & 0xf)
#define PORTSC_CSC      (1u << 17)
#define DCI_EP0         1
#define DCI_IN          3       /* usb-storage: EP 1 IN, bulk */
#define DCI_OUT         4       /* EP 2 OUT, bulk */

typedef struct XRing {
    uint64_t base;
    unsigned idx;
} XRing;

typedef struct X {
    T *t;
    uint64_t bar;
    uint32_t oper, rt, db;
    unsigned nports;
    uint64_t dcbaa, ictx, buf;
    XRing cmd, ev, ep0, in, out;
    unsigned slot, port;
    uint32_t tag;
} X;

static uint32_t xr(X *x, uint32_t off)
{
    return qtest_readl(x->t->qts, x->bar + off);
}

static void xw(X *x, uint32_t off, uint32_t v)
{
    qtest_writel(x->t->qts, x->bar + off, v);
}

static void xwq(X *x, uint32_t off, uint64_t v)
{
    xw(x, off, (uint32_t)v);
    xw(x, off + 4, v >> 32);
}

static uint64_t xpage(X *x)
{
    uint64_t a = guest_alloc(&x->t->alloc, 0x1000);

    qtest_memset(x->t->qts, a, 0, 0x1000);
    return a;
}

static void xring_new(X *x, XRing *r)
{
    r->base = xpage(x);
    r->idx = 0;
}

static void xtrb(X *x, XRing *r, uint64_t param, uint32_t status,
                 uint32_t control)
{
    uint64_t a = r->base + 16 * r->idx++;

    g_assert_cmpuint(r->idx, <, XR_TRBS);
    qtest_writeq(x->t->qts, a, param);
    qtest_writel(x->t->qts, a + 8, status);
    qtest_writel(x->t->qts, a + 12, control | TRB_C);
}

/* The next event of @type, others (port status changes) skipped */
static bool xevent(X *x, unsigned type, uint32_t *status, uint32_t *control)
{
    for (int i = 0; i < 4000; i++) {
        uint64_t a = x->ev.base + 16 * x->ev.idx;
        uint32_t c = qtest_readl(x->t->qts, a + 12);

        if (!(c & TRB_C)) {
            qtest_clock_step(x->t->qts, 100 * 1000);
            if (i > 100) {
                g_usleep(500);      /* block I/O completes in real time */
            }
            continue;
        }
        x->ev.idx++;
        g_assert_cmpuint(x->ev.idx, <, XR_TRBS);
        xwq(x, x->rt + 0x38, (a + 16) | (1u << 3));     /* ERDP, EHB */
        if (TRB_GET_TYPE(c) == type) {
            if (status) {
                *status = qtest_readl(x->t->qts, a + 8);
            }
            if (control) {
                *control = c;
            }
            return true;
        }
        g_assert_cmpuint(TRB_GET_TYPE(c), ==, ER_PORT_STATUS);
    }
    return false;
}

/* Port status change events pending now (consumed) */
static unsigned xdrain(X *x)
{
    unsigned n = 0;

    for (;;) {
        uint64_t a = x->ev.base + 16 * x->ev.idx;
        uint32_t c = qtest_readl(x->t->qts, a + 12);

        if (!(c & TRB_C)) {
            return n;
        }
        g_assert_cmpuint(TRB_GET_TYPE(c), ==, ER_PORT_STATUS);
        x->ev.idx++;
        g_assert_cmpuint(x->ev.idx, <, XR_TRBS);
        xwq(x, x->rt + 0x38, (a + 16) | (1u << 3));
        n++;
    }
}

static unsigned xcmd(X *x, uint64_t param, uint32_t control)
{
    uint32_t status;

    xtrb(x, &x->cmd, param, 0, control);
    xw(x, x->db, 0);
    g_assert(xevent(x, ER_CMD_DONE, &status, &control));
    g_assert_cmpuint(TRB_GET_CC(status), ==, CC_SUCCESS);
    return TRB_GET_SLOT(control);
}

/* Map the xHCI at @bar (config at @bus/@devfn) and run it */
static void xhci_start(X *x, T *t, int bus, int devfn, uint64_t bar)
{
    uint64_t erst;

    memset(x, 0, sizeof(*x));
    x->t = t;
    x->bar = bar;
    cfg_writel(t, bus, devfn, 0x10, (uint32_t)bar);
    cfg_writel(t, bus, devfn, 0x14, bar >> 32);
    cfg_writel(t, bus, devfn, 0x04, 0x6);
    x->oper = qtest_readb(t->qts, bar) & 0xff;
    x->rt = xr(x, 0x18) & ~0x1fu;
    x->db = xr(x, 0x14) & ~0x3u;
    x->nports = xr(x, 0x04) >> 24;
    xw(x, x->oper + 0x00, 1u << 1);                 /* HCRST */
    g_assert_false(xr(x, x->oper) & (1u << 1));
    x->dcbaa = xpage(x);
    x->ictx = xpage(x);
    x->buf = xpage(x);
    erst = xpage(x);
    xring_new(x, &x->cmd);
    xring_new(x, &x->ev);
    xw(x, x->oper + 0x38, 8);                       /* CONFIG: 8 slots */
    xwq(x, x->oper + 0x30, x->dcbaa);
    qtest_writeq(t->qts, erst, x->ev.base);
    qtest_writel(t->qts, erst + 8, XR_TRBS);
    xw(x, x->rt + 0x28, 1);                         /* ERSTSZ */
    xwq(x, x->rt + 0x30, erst);
    xwq(x, x->rt + 0x38, x->ev.base | (1u << 3));
    xwq(x, x->oper + 0x18, x->cmd.base | 1);        /* CRCR, RCS */
    xw(x, x->oper + 0x00, 1);                       /* RS */
    g_assert_false(xr(x, x->oper + 0x04) & 1);      /* HCHalted clear */
}

/* Root hub ports with a device connected, as a bit mask */
static uint32_t xhci_connected(X *x)
{
    uint32_t m = 0;

    for (unsigned p = 0; p < x->nports; p++) {
        if (xr(x, x->oper + PORTSC(p)) & PORTSC_CCS) {
            m |= 1u << p;
        }
    }
    return m;
}

/*
 * Reset the connected port @p, enable a slot, address the device, read
 * its device descriptor (control transfer on EP 0): @vid / @pid.
 */
static void xhci_address(X *x, unsigned p, uint16_t vid, uint16_t pid)
{
    uint8_t d[18];
    uint32_t status;

    x->port = p;
    xw(x, x->oper + PORTSC(p), PORTSC_PP | PORTSC_PR);
    xdrain(x);
    x->slot = xcmd(x, 0, TRB_TYPE(CR_ENABLE_SLOT));
    g_assert_cmpuint(x->slot, >=, 1);
    qtest_writeq(x->t->qts, x->dcbaa + 8 * x->slot, xpage(x));
    xring_new(x, &x->ep0);
    qtest_memset(x->t->qts, x->ictx, 0, 0x1000);
    qtest_writel(x->t->qts, x->ictx + 0x04, 0x3);       /* add slot, EP0 */
    qtest_writel(x->t->qts, x->ictx + 0x20, 1u << 27);  /* 1 context */
    qtest_writel(x->t->qts, x->ictx + 0x24, (p + 1) << 16);
    qtest_writel(x->t->qts, x->ictx + 0x44,
                 (512 << 16) | (4 << 3) | (3 << 1));    /* control, CErr */
    qtest_writeq(x->t->qts, x->ictx + 0x48, x->ep0.base | 1);
    xcmd(x, x->ictx, TRB_TYPE(CR_ADDRESS_DEV) | (x->slot << 24));

    /* GET_DESCRIPTOR(DEVICE), 18 bytes: setup, data IN, status OUT */
    qtest_memset(x->t->qts, x->buf, 0, 64);
    xtrb(x, &x->ep0, 0x80 | (6 << 8) | (0x0100 << 16) | (18ull << 48), 8,
         TRB_TYPE(TR_SETUP) | TRB_IDT | (3 << 16));
    xtrb(x, &x->ep0, x->buf, 18, TRB_TYPE(TR_DATA) | (1 << 16));
    xtrb(x, &x->ep0, 0, 0, TRB_TYPE(TR_STATUS) | TRB_IOC);
    xw(x, x->db + 4 * x->slot, DCI_EP0);
    g_assert(xevent(x, ER_TRANSFER, &status, NULL));
    g_assert_cmpuint(TRB_GET_CC(status), ==, CC_SUCCESS);
    qtest_memread(x->t->qts, x->buf, d, sizeof(d));
    g_assert_cmpuint(d[1], ==, 1);                      /* DEVICE */
    g_assert_cmphex(lduw_le_p(d + 8), ==, vid);
    g_assert_cmphex(lduw_le_p(d + 10), ==, pid);
}

static void xhci_disable_slot(X *x)
{
    if (x->slot) {
        xcmd(x, 0, TRB_TYPE(CR_DISABLE_SLOT) | (x->slot << 24));
        x->slot = 0;
    }
}

/* One bulk TD of @len bytes at @addr; bytes transferred */
static unsigned xhci_bulk(X *x, bool in, uint64_t addr, unsigned len)
{
    uint32_t status;

    xtrb(x, in ? &x->in : &x->out, addr, len,
         TRB_TYPE(TR_NORMAL) | TRB_IOC | TRB_ISP);
    xw(x, x->db + 4 * x->slot, in ? DCI_IN : DCI_OUT);
    g_assert(xevent(x, ER_TRANSFER, &status, NULL));
    g_assert(TRB_GET_CC(status) == CC_SUCCESS ||
             TRB_GET_CC(status) == CC_SHORT);
    return len - (status & 0xffffff);
}

/* Configure the bulk endpoints and SET_CONFIGURATION(1) (xHCI 4.6.6) */
static void msd_configure(X *x)
{
    QTestState *qts = x->t->qts;
    uint32_t status;

    xring_new(x, &x->in);
    xring_new(x, &x->out);
    qtest_memset(qts, x->ictx, 0, 0x1000);
    qtest_writel(qts, x->ictx + 0x04, 1 | (1u << DCI_IN) | (1u << DCI_OUT));
    qtest_writel(qts, x->ictx + 0x20, (uint32_t)DCI_OUT << 27);
    qtest_writel(qts, x->ictx + 0x24, (x->port + 1) << 16);
    qtest_writel(qts, x->ictx + 0x20 * (DCI_IN + 1) + 4,
                 (1024 << 16) | (6 << 3) | (3 << 1));   /* bulk IN */
    qtest_writeq(qts, x->ictx + 0x20 * (DCI_IN + 1) + 8, x->in.base | 1);
    qtest_writel(qts, x->ictx + 0x20 * (DCI_IN + 1) + 16, 1024);
    qtest_writel(qts, x->ictx + 0x20 * (DCI_OUT + 1) + 4,
                 (1024 << 16) | (2 << 3) | (3 << 1));   /* bulk OUT */
    qtest_writeq(qts, x->ictx + 0x20 * (DCI_OUT + 1) + 8, x->out.base | 1);
    qtest_writel(qts, x->ictx + 0x20 * (DCI_OUT + 1) + 16, 1024);
    xcmd(x, x->ictx, TRB_TYPE(CR_CONFIG_EP) | (x->slot << 24));
    xtrb(x, &x->ep0, (9 << 8) | (1 << 16), 8,
         TRB_TYPE(TR_SETUP) | TRB_IDT);
    xtrb(x, &x->ep0, 0, 0, TRB_TYPE(TR_STATUS) | TRB_IOC | (1 << 16));
    xw(x, x->db + 4 * x->slot, DCI_EP0);
    g_assert(xevent(x, ER_TRANSFER, &status, NULL));
    g_assert_cmpuint(TRB_GET_CC(status), ==, CC_SUCCESS);
}

/*
 * One bulk-only transport command (USB MSC BOT 1.0, 5.1-5.2): CBW out,
 * @dlen bytes in (if any), CSW in. Returns bCSWStatus.
 */
static unsigned msd_cmd(X *x, const uint8_t *cdb, unsigned cdblen,
                        unsigned dlen, uint64_t data)
{
    uint8_t cbw[31] = { 0 }, csw[13];
    uint64_t b = x->buf + 512;

    stl_le_p(cbw, 0x43425355);
    stl_le_p(cbw + 4, ++x->tag);
    stl_le_p(cbw + 8, dlen);
    cbw[12] = dlen ? 0x80 : 0;
    cbw[14] = cdblen;
    memcpy(cbw + 15, cdb, cdblen);
    qtest_memwrite(x->t->qts, b, cbw, sizeof(cbw));
    g_assert_cmpuint(xhci_bulk(x, false, b, sizeof(cbw)), ==, sizeof(cbw));
    if (dlen) {
        g_assert_cmpuint(xhci_bulk(x, true, data, dlen), ==, dlen);
    }
    g_assert_cmpuint(xhci_bulk(x, true, b, sizeof(csw)), ==, sizeof(csw));
    qtest_memread(x->t->qts, b, csw, sizeof(csw));
    g_assert_cmphex(ldl_le_p(csw), ==, 0x53425355);
    g_assert_cmphex(ldl_le_p(csw + 4), ==, x->tag);
    return csw[12];
}

/* TEST UNIT READY until the power-on unit attention is gone, READ(10) */
static void msd_read_check(X *x, unsigned lba)
{
    static const uint8_t tur[6] = { 0 };
    uint8_t rd10[10] = { 0x28, 0, 0, 0, 0, lba, 0, 0, 1, 0 };
    uint64_t data = x->buf + 1024;
    uint8_t sec[512];
    int i;

    for (i = 0; i < 4 && msd_cmd(x, tur, sizeof(tur), 0, 0); i++) {
    }
    g_assert_cmpint(i, <, 4);
    g_assert_cmpuint(msd_cmd(x, rd10, sizeof(rd10), 512, data), ==, 0);
    qtest_memread(x->t->qts, data, sec, sizeof(sec));
    for (unsigned k = 0; k < 512; k++) {
        g_assert_cmpuint(sec[k], ==, (lba * 37 + k) & 0xff);
    }
}

/*
 * The usb-storage (46f4:0001) behind the tunnel, end to end: connected
 * on a SuperSpeed root port, addressed, descriptor read, sector @lba
 * read and checked.
 */
static void storage_io(X *x, unsigned lba)
{
    uint32_t m = xhci_connected(x);
    unsigned p;

    g_assert_cmphex(m, !=, 0);
    p = ctz32(m);
    g_assert_cmphex(m, ==, 1u << p);                /* only that one */
    g_assert_cmpuint(PORTSC_SPEED(xr(x, x->oper + PORTSC(p))), ==, 4);
    xhci_address(x, p, 0x46f4, 0x0001);
    msd_configure(x);
    msd_read_check(x, lba);
}

/* ------------------------------------------------------------------ */
/* Software CM legs (usb4-generic, i440FX)                              */
/* ------------------------------------------------------------------ */

/*
 * i440FX: qemu-xhci at 00:05.0 with usb-storage stor0 on QEMU USB port 1
 * (SuperSpeed root port p2 + 1), the host at 00:04.0 mapping USB4 port 1
 * to it (_DSD), the device router enc0 on port 1 naming stor0.
 */
static T *t_start(const char *host_opts, const char *dev_opts,
                  const char *extra)
{
    T *t = g_new0(T, 1);

    t->img = make_img();
    t->qts = qtest_initf("-machine pc -nodefaults "
                         "-drive if=none,id=ud,file=%s,format=raw "
                         "-device qemu-xhci,id=xhci,bus=pci.0,addr=0x5 "
                         "-device usb-storage,id=stor0,bus=xhci.0,port=1,"
                         "drive=ud %s "
                         "-device usb4-host,id=u4,bus=pci.0,addr=0x4,"
                         "msi=off,msix=off,usb3-xhci=xhci,usb3-port1=1%s "
                         "-device usb4-device,id=enc0,bus=u4.0,port=1,"
                         "usb3-dev=stor0%s",
                         t->img, extra ? extra : "",
                         host_opts ? host_opts : "",
                         dev_opts ? dev_opts : "");
    pc_alloc_init(&t->alloc, t->qts, ALLOC_NO_FLAGS);
    return t;
}

/*
 * Setup, data, teardown, setup again: the usb-storage is absent from the
 * xHCI until the CM's last Path Enable write, readable through it while
 * the tunnel is up, gone at the first teardown write, and back after the
 * CM builds the tunnel again.
 */
static void test_setup_data_teardown(void)
{
    T *t = t_start(NULL, NULL, NULL);
    X x;

    g_assert(usb3_has(t, "down reason=up ups=0 downs=0 attached=stor0:0"));
    xhci_start(&x, t, 0, XHCI_DEVFN, XHCI_BAR);
    g_assert_cmphex(xhci_connected(&x), ==, 0);
    rings_setup(t, 0, NHI_DEVFN);
    cm_host(t);
    cm_device(t);
    g_assert_cmphex(xhci_connected(&x), ==, 0);
    cm_usb3_up(t);
    step(t, 1);                                     /* the attach BH */
    g_assert(usb3_has(t, "up reason=up ups=1 downs=0 attached=stor0:1"));
    storage_io(&x, 0);

    cm_usb3_down(t);
    g_assert_cmphex(xhci_connected(&x), ==, 0);
    g_assert_cmpuint(xdrain(&x), >=, 1);            /* port status change */
    g_assert(usb3_has(t, "down reason=admin-down ups=1 downs=1"));
    step(t, 10);
    g_assert(usb3_has(t, "attached=stor0:0"));      /* the BH agrees */
    xhci_disable_slot(&x);

    cm_usb3_up(t);
    step(t, 1);
    g_assert(usb3_has(t, "up reason=up ups=2 downs=1 attached=stor0:1"));
    storage_io(&x, 1);
    t_stop(t);
}

/*
 * Surprise removal of the device router with the tunnel up and the disk
 * addressed: device_del, then x-cable. The USB device leaves the xHCI in
 * the same call; a re-added (or re-plugged) router starts with the
 * tunnel down, so the disk comes back only once the CM builds it again.
 */
static void test_surprise_unplug(void)
{
    T *t = t_start(NULL, NULL, NULL);
    X x;

    xhci_start(&x, t, 0, XHCI_DEVFN, XHCI_BAR);
    rings_setup(t, 0, NHI_DEVFN);
    cm_host(t);
    cm_device(t);
    cm_usb3_up(t);
    step(t, 1);
    storage_io(&x, 0);

    /* device_del: hot unplug event of host lane adapter 1, disk gone */
    qtest_qmp_assert_success(t->qts, "{'execute': 'device_del', "
                             "'arguments': {'id': 'enc0'}}");
    g_assert_false(usb_attached(t, "stor0"));
    g_assert_cmphex(xhci_connected(&x), ==, 0);
    settle(t);
    g_assert_cmphex(t->last_hp >> 31, ==, 1);       /* unplugged */
    xhci_disable_slot(&x);
    xdrain(&x);

    /* device_add of the same router: tunnel down, the disk stays away */
    qtest_qmp_assert_success(t->qts, "{'execute': 'device_add', "
                             "'arguments': {'driver': 'usb4-device', "
                             "'id': 'enc0', 'bus': 'u4.0', 'port': 1, "
                             "'usb3-dev': 'stor0'}}");
    settle(t);
    g_assert_cmphex(t->last_hp >> 31, ==, 0);       /* plugged */
    step(t, 10);
    g_assert(usb3_has(t, "down reason=up ups=0 downs=0 attached=stor0:0"));
    g_assert_cmphex(xhci_connected(&x), ==, 0);
    cm_device(t);
    cm_usb3_up(t);
    step(t, 1);
    storage_io(&x, 2);

    /* x-cable: the same as a surprise, the object stays */
    qom_set_bool(t, ENC0, "x-cable", false);
    g_assert(usb3_has(t, "down reason=surprise ups=1 downs=1 "
                      "attached=stor0:0"));
    g_assert_cmphex(xhci_connected(&x), ==, 0);
    settle(t);
    xhci_disable_slot(&x);
    xdrain(&x);
    qom_set_bool(t, ENC0, "x-cable", true);
    settle(t);
    step(t, 10);
    g_assert(usb3_has(t, "down reason=surprise ups=1 downs=1 "
                      "attached=stor0:0"));
    cm_device(t);
    cm_usb3_up(t);
    step(t, 1);
    g_assert(usb3_has(t, "up reason=up ups=2 downs=1 attached=stor0:1"));
    storage_io(&x, 3);
    t_stop(t);
}

/*
 * A fault rule combined with the tunnel (docs/FAULTS.md): the reply to
 * the CM's last Path Enable write is dropped and the cable pulled behind
 * it. The write took effect (the tunnel came up) but the router is gone
 * before the CM hears back: the disk is not on the xHCI, the CM sees the
 * hot unplug instead of its reply. Then a host router reset fired by a
 * rule with the tunnel up takes it down too; the CM restarts and
 * rebuilds it.
 */
static void test_fault_rule(void)
{
    T *t = t_start(NULL, NULL, NULL);
    unsigned cd, cu, n;
    uint32_t w[64], v;
    X x;

    xhci_start(&x, t, 0, XHCI_DEVFN, XHCI_BAR);
    rings_setup(t, 0, NHI_DEVFN);
    cm_host(t);
    cm_device(t);
    cd = adp_cap(t, 0, H_USB3, CAP_PROTO);
    cu = adp_cap(t, 1, D_USB3, CAP_PROTO);
    cm_usb3_bandwidth(t, cd, 275);
    path(t, 0, H_USB3, 8, H_LANE, HOP_DOWN, 0);
    path(t, 1, D_LANE, HOP_DOWN, D_USB3, 8, 16);
    path(t, 1, D_USB3, 8, D_LANE, HOP_UP, 0);
    path(t, 0, H_LANE, HOP_UP, H_USB3, 8, 16);
    rmw(t, 0, CS_ADAPTER, H_USB3, cd, 0, USB3_PE | USB3_V);

    qom_set_str(t, U4, "x-reply-faults",
                "pdf=write route=1 act=drop+unplug dev=enc0");
    v = rd1(t, 1, CS_ADAPTER, D_USB3, cu) | USB3_PE | USB3_V;
    ctl_send(t, PDF_WRITE, 1, CS_ADAPTER, D_USB3, cu, 1, &v);
    g_assert_cmpuint(rx_wait(t, w, &n, 20), ==, 0);     /* no reply */
    g_assert_cmphex(t->last_hp >> 31, ==, 1);       /* unplugged */
    g_assert_false(qom_get_bool(t, ENC0, "x-attached"));
    g_assert(usb3_has(t, "down reason=surprise ups=1 downs=1 "
                      "attached=stor0:0"));
    step(t, 10);
    g_assert_false(usb_attached(t, "stor0"));
    g_assert_cmphex(xhci_connected(&x), ==, 0);
    xdrain(&x);

    /* back in: the CM finds a fresh router and builds the tunnel */
    qom_set_str(t, U4, "x-reply-faults", "");
    qom_set_bool(t, ENC0, "x-cable", true);
    settle(t);
    cm_device(t);
    cm_usb3_up(t);
    step(t, 1);
    storage_io(&x, 1);

    /* a host router reset behind the CM's back, fired by a rule */
    qom_set_str(t, U4, "x-reply-faults", "pdf=read route=0 act=host-reset");
    ctl_send(t, PDF_READ, 0, CS_ROUTER, 0, 0, 1, NULL);
    step(t, 10);
    g_assert(usb3_has(t, "down "));
    g_assert(usb3_has(t, "attached=stor0:0"));
    g_assert_cmphex(xhci_connected(&x), ==, 0);
    xhci_disable_slot(&x);
    xdrain(&x);
    qom_set_str(t, U4, "x-reply-faults", "");
    rings_setup(t, 0, NHI_DEVFN);       /* the rings read disabled now */
    cm_host(t);
    cm_device(t);
    cm_usb3_up(t);
    step(t, 1);
    g_assert(usb3_has(t, "up reason=up ups=3 downs=2 attached=stor0:1"));
    storage_io(&x, 2);
    t_stop(t);
}

/*
 * The enclosure's hub: usb3-dev names a usb-hub, so everything plugged
 * into it (a usb-mouse) follows the tunnel too, behind the disk on the
 * other port. With the tunnel down none of them is attached.
 */
static void test_hub(void)
{
    T *t = t_start(NULL, ":hub0",
                   "-device usb-hub,id=hub0,bus=xhci.0,port=2 "
                   "-device usb-mouse,id=m0,bus=xhci.0,port=2.1");
    X x;

    step(t, 1);
    g_assert_false(usb_attached(t, "stor0"));
    g_assert_false(usb_attached(t, "hub0"));
    g_assert_false(usb_attached(t, "m0"));
    xhci_start(&x, t, 0, XHCI_DEVFN, XHCI_BAR);
    g_assert_cmphex(xhci_connected(&x), ==, 0);
    rings_setup(t, 0, NHI_DEVFN);
    cm_host(t);
    cm_device(t);
    cm_usb3_up(t);
    step(t, 1);
    g_assert(usb3_has(t, "attached=stor0:1 hub0:1"));
    g_assert_true(usb_attached(t, "m0"));
    g_assert_cmpuint(ctpop32(xhci_connected(&x)), ==, 2);   /* SS + USB2 */
    cm_usb3_down(t);
    g_assert(usb3_has(t, "attached=stor0:0 hub0:0"));
    g_assert_false(usb_attached(t, "m0"));
    g_assert_cmphex(xhci_connected(&x), ==, 0);
    t_stop(t);
}

/* System reset: every tunnel down, the disk gone until the CM rebuilds */
static void test_system_reset(void)
{
    T *t = t_start(NULL, NULL, NULL);
    X x;

    rings_setup(t, 0, NHI_DEVFN);
    cm_host(t);
    cm_device(t);
    cm_usb3_up(t);
    step(t, 1);
    g_assert_true(usb_attached(t, "stor0"));
    qtest_qmp_assert_success(t->qts, "{'execute': 'system_reset'}");
    qtest_qmp_eventwait(t->qts, "RESET");
    step(t, 10);
    g_assert(usb3_has(t, "down "));
    g_assert_false(usb_attached(t, "stor0"));
    xhci_start(&x, t, 0, XHCI_DEVFN, XHCI_BAR);
    g_assert_cmphex(xhci_connected(&x), ==, 0);
    rings_setup(t, 0, NHI_DEVFN);
    cm_host(t);
    cm_device(t);
    cm_usb3_up(t);
    step(t, 1);
    storage_io(&x, 3);
    t_stop(t);
}

/*
 * preos-cm=on with preos-usb3=on: the platform firmware's CM has built the
 * USB3 tunnel before the OS (the disk is on the xHCI with no guest CM),
 * and the OS CM finds it in config space: USB3 Tunneling On, Path Enable
 * with Valid on both adapters, HopID 8 paths, the allocated bandwidth.
 * Taking it down works as for its own tunnel. Without preos-usb3 the
 * firmware builds no USB3 tunnel (the default is unchanged).
 */
static void test_preos(void)
{
    T *t = t_start(",preos-cm=on,preos-usb3=on", NULL, NULL);
    uint32_t e[2];
    unsigned cd;
    X x;

    step(t, 10);
    g_assert(usb3_has(t, "up reason=up ups=1 downs=0 attached=stor0:1"));
    xhci_start(&x, t, 0, XHCI_DEVFN, XHCI_BAR);
    rings_setup(t, 0, NHI_DEVFN);
    g_assert_cmphex(rd1(t, 1, CS_ROUTER, 0, 5) & (RT_CV | RT_UTO | RT_PTO),
                    ==, RT_CV | RT_UTO | RT_PTO);
    cd = adp_cap(t, 0, H_USB3, CAP_PROTO);
    g_assert_cmphex(rd1(t, 0, CS_ADAPTER, H_USB3, cd) & (USB3_PE | USB3_V),
                    ==, USB3_PE | USB3_V);
    g_assert_cmphex(rd1(t, 0, CS_ADAPTER, H_USB3, cd + 2) & 0xffffff, ==,
                    275 | (275 << 12));
    ctl_read(t, 0, CS_PATH, H_USB3, 16, 2, e);
    g_assert_cmphex(e[0] & 0x8001ffffu, ==, 0x80000000u | (H_LANE << 11) | 10);
    g_assert_cmphex(e[1] & 0xf, ==, 2);                 /* weight 2 */
    storage_io(&x, 0);
    /* the OS CM tears the firmware's tunnel down */
    rmw(t, 0, CS_ADAPTER, H_USB3, cd, USB3_PE, 0);
    g_assert(usb3_has(t, "down reason=admin-down ups=1 downs=1 "
                      "attached=stor0:0"));
    g_assert_cmphex(xhci_connected(&x), ==, 0);
    t_stop(t);

    t = t_start(",preos-cm=on", NULL, NULL);
    step(t, 10);
    g_assert(usb3_has(t, "down reason=up ups=0 downs=0 attached=stor0:0"));
    t_stop(t);
}

static void expect_error(QDict *rsp, const char *what)
{
    QDict *err = qdict_get_qdict(rsp, "error");

    g_assert(err);
    if (!strstr(qdict_get_str(err, "desc"), what)) {
        g_test_message("error: %s (wanted %s)", qdict_get_str(err, "desc"),
                       what);
        g_assert_not_reached();
    }
    qobject_unref(rsp);
}

/*
 * usb3-dev is refused where no USB3 tunnel can exist: a Thunderbolt 3
 * device router, the ASM2464 (adapter 4 unused in its DROM), behind a
 * TB3 parent in a daisy chain, and on the firmware-CM hosts, whose host
 * routers are Thunderbolt 3 ones.
 */
static void test_refused(void)
{
    QTestState *qts = qtest_init("-machine pc -nodefaults "
                                 "-device usb4-host,id=u4,addr=04.0");

    expect_error(qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                           "{'driver': 'usb4-device', 'bus': 'u4.0', "
                           "'dialect': 'tb3', 'usb3-dev': 'x'}}"),
                 "usb3-dev needs a dialect=usb4");
    expect_error(qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                           "{'driver': 'usb4-device', 'bus': 'u4.0', "
                           "'device-model': 'asm2464', 'usb3-dev': 'x'}}"),
                 "other than device-model=asm2464");
    qtest_qmp_assert_success(qts, "{'execute': 'device_add', 'arguments': "
                             "{'driver': 'usb4-device', 'bus': 'u4.0', "
                             "'id': 'dock', 'dialect': 'tb3', "
                             "'downstream-ports': 1}}");
    expect_error(qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                           "{'driver': 'usb4-device', 'bus': 'u4.0', "
                           "'parent': 'dock', 'usb3-dev': 'x'}}"),
                 "a dialect=tb3 router with no USB3 Downstream");
    qtest_quit(qts);

    qts = qtest_init("-machine pc -nodefaults "
                     "-device usb4-host,id=tb,addr=04.0,"
                     "profile=tb3-alpine-ridge");
    expect_error(qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                           "{'driver': 'usb4-device', 'bus': 'tb.0', "
                           "'usb3-dev': 'x'}}"),
                 "usb3-dev needs a profile=usb4-generic host");
    qtest_quit(qts);
}

/* ------------------------------------------------------------------ */
/* Thunderbolt 3 under the firmware CM: the dock's xHCI in PCIe tunnel  */
/* ------------------------------------------------------------------ */

#define TP_DEVFN        (3 << 3)
#define TP0             "/machine/peripheral/tp0"
#define DOCK_WIN        0xe8000000u
#define DOCK_WIN_REG    0xe800e800u     /* memory base = limit = 0xe80 */

/* The generation of the dock's tree inserted at tp0 (waited for), or 0 */
static unsigned dock_gen(T *t, int tries)
{
    for (int i = 0; i < tries; i++) {
        for (unsigned g = 1; g < 8; g++) {
            g_autofree char *id = g_strdup_printf("tp0-dock%u-usb", g);

            if (peripheral_exists(t, id)) {
                return g;
            }
        }
        step(t, 100);
    }
    return 0;
}

static bool gate_open(T *t)
{
    g_autofree char *st = qom_get_str(t, TP0, "endpoint");

    return strstr(st, "gate=open") != NULL;
}

static uint32_t mailbox(T *t, uint8_t cmd)
{
    nhi_wr(t, INMAIL_DATA, 0);
    nhi_wr(t, INMAIL_CMD, (1u << 31) | cmd);
    return nhi_rd(t, INMAIL_CMD);
}

/*
 * The dock's tree behind the tunnel port (usb4-tunnel-slot.c
 * ts_build_switch): switch upstream port on bus 1, its downstream ports
 * on bus 2 (nvme, nic, xhci), the dock's qemu-xhci on bus 5. Bus numbers,
 * one memory window down to the xHCI, slot power on the root port.
 */
static void dock_map(T *t)
{
    int exp;

    cfg_writel(t, 0, TP_DEVFN, 0x18, 0x00050100);
    cfg_writel(t, 0, TP_DEVFN, 0x20, DOCK_WIN_REG);
    cfg_writel(t, 0, TP_DEVFN, 0x04, 0x0006);
    exp = cfg_readl(t, 0, TP_DEVFN, 0x34) & 0xfc;
    while (exp && (cfg_readl(t, 0, TP_DEVFN, exp) & 0xff) != 0x10) {
        exp = (cfg_readl(t, 0, TP_DEVFN, exp) >> 8) & 0xfc;
    }
    g_assert_cmpint(exp, !=, 0);
    cfg_writel(t, 0, TP_DEVFN, exp + 0x18, 0x0100);
    g_assert_cmphex(cfg_readl(t, 1, 0, 0), ==, 0x8232104c);
    cfg_writel(t, 1, 0, 0x18, 0x00050201);
    cfg_writel(t, 1, 0, 0x20, DOCK_WIN_REG);
    cfg_writel(t, 1, 0, 0x04, 0x0006);
    cfg_writel(t, 2, 2 << 3, 0x18, 0x00050502);
    cfg_writel(t, 2, 2 << 3, 0x20, DOCK_WIN_REG);
    cfg_writel(t, 2, 2 << 3, 0x04, 0x0006);
    g_assert_cmphex(cfg_readl(t, 5, 0, 0), ==, 0x000d1b36);    /* xHCI */
}

static void boot_pcie_reset(bool unplug)
{
    T *t = g_new0(T, 1);
    const char *tp = "/machine/peripheral/tp0";
    g_autofree char *state = NULL;

    t->img = make_img();
    t->qts = qtest_init("-machine q35 -nodefaults "
                        "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                        "-drive if=none,id=disk0,file=null-co://,format=raw "
                        "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=3,chassis=1 "
                        "-device usb4-host,id=u4,bus=pcie.0,addr=4,tunnel-port=tp0,"
                        "preos-cm=on,msix=off,msi=off "
                        "-device usb4-device,id=enc0,bus=u4.0,port=1,dock=on,"
                        "drive=disk0,serial=QTDPR");
    pc_alloc_init(&t->alloc, t->qts, ALLOC_NO_FLAGS);
    rings_setup(t, 0, NHI_DEVFN);
    cfg_writel(t, 0, TP_DEVFN, 0x18, 0x00050100);
    g_assert_cmphex(cfg_readl(t, 1, 0, 0), !=, 0xffffffff);
    /* PORT_CS_19: reset the downstream port during OS takeover. */
    wr1(t, 0, CS_ADAPTER, H_LANE, 0x20 + 19, 1);
    step(t, 50);
    wr1(t, 0, CS_ADAPTER, H_LANE, 0x20 + 19, 0);
    settle(t);
    /* PCI enumeration survives, but the CM must see LTSSM Detect. */
    g_assert_cmphex(rd1(t, 0, CS_ADAPTER, H_PCIE, 0x10) & (0xfu << 25),
                    ==, 0);
    step(t, 35000);
    g_assert_cmphex(cfg_readl(t, 1, 0, 0), !=, 0xffffffff);
    if (unplug) {
        qom_set_bool(t, ENC0, "x-cable", false);
    } else {
        step(t, 60000);
    }
    step(t, 500);
    state = qom_get_str(t, tp, "tunnel");
    g_assert_cmpstr(state, ==, "down");
    t_stop(t);
}

static void test_boot_pcie_chain(void)
{
    T t = { 0 };

    t.qts = qtest_init("-machine q35 -nodefaults "
                       "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                       "-global usb4-tunnel-dsp.x-reserve-for-dock=on "
                       "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=3,"
                       "chassis=1,x-force-tunnel=on "
                       "-device usb4-host,id=u4,bus=pcie.0,addr=4,"
                       "tunnel-port=tp0,preos-cm=on "
                       "-device usb4-device,id=d0,bus=u4.0,port=1,dock=on,"
                       "downstream-ports=3 "
                       "-device usb4-device,id=extra,bus=u4.0,parent=d0,port=1 "
                       "-blockdev driver=null-co,node-name=leaf,size=1073741824 "
                       "-device usb4-device,id=d1,bus=u4.0,parent=d0,port=2,"
                       "dock=on,downstream-ports=3,drive=leaf,"
                       "x-dock-nvme-hotplug=on");
    for (int i = 0; i < 2; i++) {
        cfg_writel(&t, 0, TP_DEVFN, 0x18, 0x000a0100);
        cfg_writel(&t, 1, 0, 0x18, 0x000a0201);
        cfg_writel(&t, 2, 3 << 3, 0x18, 0x00030302);
        cfg_writel(&t, 2, 4 << 3, 0x18, 0x00090402);
        cfg_writel(&t, 4, 0, 0x18, 0x00090504);
        cfg_writel(&t, 5, 0, 0x18, 0x00060605);
        g_assert_cmphex(cfg_readl(&t, 3, 0, 0), ==, 0x00101b36);
        g_assert_cmphex(cfg_readl(&t, 6, 0, 0), ==, 0x00101b36);
        /* Only the first dock reserves another complete dock per port. */
        g_assert_cmphex(cfg_readl(&t, 2, 3 << 3, 0), ==, 0x000c1b36);
        g_assert_cmphex(cfg_readl(&t, 5, 3 << 3, 0), ==, 0x8233104c);
        /* XIO3130 PCIe capability at 0x90: no command completion on docks. */
        g_assert_true(cfg_readl(&t, 2, 3 << 3, 0xa4) & (1U << 18));
        g_assert_true(cfg_readl(&t, 5, 3 << 3, 0xa4) & (1U << 18));
        if (!i) {
            qtest_system_reset(t.qts);
        }
    }
    /* Pulling the parent must release the child namespace's backend. */
    qom_set_bool(&t, "/machine/peripheral/d0", "x-cable", false);
    for (int i = 0; ; i++) {
        g_autoptr(QDict) reply = NULL;

        step(&t, 100);
        reply = qtest_qmp(t.qts, "{'execute':'blockdev-del',"
                          "'arguments':{'node-name':'leaf'}}");
        if (qdict_haskey(reply, "return")) {
            break;
        }
        /* Finalization waits for an RCU grace period in real time. */
        g_assert_cmpint(i, <, 200);
        g_usleep(10000);
    }
    qtest_quit(t.qts);
}

static void test_boot_pcie_reset(void)
{
    boot_pcie_reset(true);
}

static void test_boot_pcie_timeout(void)
{
    boot_pcie_reset(false);
}

/*
 * q35, tunnel port tp0 on pcie.0 (two for Ice Lake), host at 00:04.0 with
 * @profile, a TB3 dock (dialect=tb3 dock=on) on port 1 whose usb-drive is
 * the image.
 */
static T *icm_start(const char *profile)
{
    T *t = g_new0(T, 1);
    bool icl = !strcmp(profile, "tb3-ice-lake");

    t->img = make_img();
    t->qts = qtest_initf("-machine q35 "
                         "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
                         "support=off "
                         "-drive if=none,id=disk0,file=null-co://,"
                         "format=raw "
                         "-blockdev driver=file,node-name=ub,filename=%s "
                         "-device usb4-tunnel-port,id=tp0,bus=pcie.0,"
                         "addr=0x3,chassis=1,settle-ms=200 %s "
                         "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,"
                         "tunnel-port=tp0%s,profile=%s "
                         "-device usb4-device,id=enc0,bus=u4.0,port=1,"
                         "dialect=tb3,dock=on,drive=disk0,serial=QTU3,"
                         "usb-drive=ub",
                         t->img,
                         icl ? "-device usb4-tunnel-port,id=tp1,bus=pcie.0,"
                               "addr=0x5,chassis=2,settle-ms=200" : "",
                         icl ? ",tunnel-port2=tp1" : "", profile);
    pc_alloc_init(&t->alloc, t->qts, ALLOC_NO_FLAGS);
    return t;
}

/*
 * The TB3 half of USB3 tunneling: no USB3 adapter anywhere, the dock's
 * USB comes through the PCIe tunnel the firmware CM builds (Alpine Ridge:
 * on the driver's approve, ICM-PROTOCOL.md 7; Ice Lake: by itself at
 * plug, ICM-ICE-LAKE.md 3.4). The dock's usb-storage is addressed and read
 * on the dock's own xHCI; a cable pull closes the gate at once and removes
 * the dock's functions.
 */
static void icm_dock_case(const char *profile, bool approve)
{
    T *t = icm_start(profile);
    uint32_t w[64], cmd[6];
    g_autofree char *usb = NULL, *xhci = NULL;
    unsigned n, gen;
    X x;

    if (approve) {
        uint32_t dr = 0x00000003;

        rings_setup(t, 0, NHI_DEVFN);
        g_assert_cmphex(mailbox(t, 0x23), ==, 0x23);
        tx_frame(t, PDF_ICM_CMD, &dr, 1);
        g_assert_cmpuint(rx_wait(t, w, &n, 50), ==, PDF_ICM_RESP);
        g_assert_cmphex(w[0] & 0xff, ==, 0x03);
        g_assert_cmpuint(rx_wait(t, w, &n, 50), ==, PDF_ICM_EVENT);
        g_assert_cmphex(w[0] & 0xff, ==, 0x03);         /* connected */
        g_assert_false(gate_open(t));
        cmd[0] = 0x00000004;
        memcpy(&cmd[1], &w[1], 16);
        cmd[5] = 0x10 | (((w[5] >> 8) & 0xff) << 8);
        tx_frame(t, PDF_ICM_CMD, cmd, 6);
        g_assert_cmpuint(rx_wait(t, w, &n, 50), ==, PDF_ICM_RESP);
        g_assert_cmphex(w[0], ==, 0x01000004);
    }
    gen = dock_gen(t, 50);
    g_assert_cmpuint(gen, !=, 0);
    g_assert_true(gate_open(t));
    dock_map(t);
    xhci_start(&x, t, 5, 0, DOCK_WIN);
    storage_io(&x, 1);

    qom_set_bool(t, ENC0, "x-cable", false);
    g_assert_false(gate_open(t));
    g_assert_cmphex(cfg_readl(t, 5, 0, 0), ==, 0xffffffff);
    g_assert_cmphex(qtest_readl(t->qts, DOCK_WIN), ==, 0xffffffff);
    usb = g_strdup_printf("tp0-dock%u-usb", gen);
    xhci = g_strdup_printf("tp0-dock%u-xhci", gen);
    for (int i = 0; i < 50 && peripheral_exists(t, usb); i++) {
        step(t, 100);
    }
    g_assert_false(peripheral_exists(t, usb));
    g_assert_false(peripheral_exists(t, xhci));
    t_stop(t);
}

static void test_icm_dock_ar(void)
{
    icm_dock_case("tb3-alpine-ridge", true);
}

static void test_icm_dock_icl(void)
{
    icm_dock_case("tb3-ice-lake", false);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    if (!qtest_has_device("qemu-xhci") || !qtest_has_device("usb-storage")) {
        g_test_skip("qemu-xhci and usb-storage needed");
        return g_test_run();
    }
    qtest_add_func("/usb4-usb3/setup-data-teardown",
                   test_setup_data_teardown);
    qtest_add_func("/usb4-usb3/surprise-unplug", test_surprise_unplug);
    qtest_add_func("/usb4-usb3/fault-rule", test_fault_rule);
    qtest_add_func("/usb4-usb3/hub", test_hub);
    qtest_add_func("/usb4-usb3/system-reset", test_system_reset);
    qtest_add_func("/usb4-usb3/preos", test_preos);
    qtest_add_func("/usb4-usb3/boot-pcie-reset", test_boot_pcie_reset);
    qtest_add_func("/usb4-usb3/boot-pcie-chain", test_boot_pcie_chain);
    qtest_add_func("/usb4-usb3/boot-pcie-timeout", test_boot_pcie_timeout);
    qtest_add_func("/usb4-usb3/refused", test_refused);
    qtest_add_func("/usb4-usb3/icm-dock-ar", test_icm_dock_ar);
    qtest_add_func("/usb4-usb3/icm-dock-icl", test_icm_dock_icl);
    return g_test_run();
}
