/*
 * qtest for the link retrain of a PCIe tunnel (usb4-emu
 * docs/ARCHITECTURE.md section 4.4, "Link retrain"): a connection
 * manager that takes the PCIe tunnel down and builds it again to the
 * same device router, never unplugged in between (the same attachment
 * life, kept across the machine's S3 wakeup reset), keeps the endpoint
 * (as Linux does on S3 resume, where tb_tunnel_restart() deactivates and
 * reactivates the paths). With link-retrain=off, and for a real unplug,
 * a link loss or a host router reset (a new attachment life), the
 * endpoint is removed as for a hot unplug.
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. The ring 0 and software
 * CM helpers are those of usb4-usb3-test.c; the tunnel is the PCIe one
 * of Connection Manager Guide 2.0 sections 5.3.1 and 5.3.2 (HopID 8
 * paths both ways, Path Enable on the Down adapter, then the Up adapter;
 * teardown in the same order), on q35 behind usb4-tunnel-port.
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
#define CS_PATH         0
#define CS_ADAPTER      1
#define CS_ROUTER       2
#define CAP_PROTO       4

/*
 * Adapters (hw/usb4/usb4-router.c layouts): minimal host with two USB4
 * ports, PCIe Down for port 1 = 6; plain device router, lane 0 = 1,
 * PCIe Up = 3 (Linux: "PCIe Down path from 0:6 to 1:3").
 */
#define H_LANE          1
#define H_PCIE          6
#define D_LANE          1
#define D_PCIE          3
#define PCIE_PE         (1u << 31)      /* ADP_PCIE_CS_0, Table 8-19 */
/* ROUTER_CS_5 / _6 (Spec Table 8-11 / 8-12) */
#define RT_PTO          (1u << 24)
#define RT_CV           (1u << 31)
#define RT_CR           (1u << 25)
#define HOP             8               /* the PCIe paths use HopID 8 */

/* tp0 and the NVMe behind it */
#define TP_DEVFN        (3 << 3)
#define WIN_MEM         0xe8000000u
#define WIN_MEM_REG     0xe800e800u
#define NVME_VS         0x08
#define NVME_CSTS       0x1c
/* PCI Express capability registers (PCIe Base Spec 4.0 7.5.3) */
#define EXP_LNKSTA      0x12
#define EXP_SLTCTL      0x18
#define EXP_SLTSTA      0x1a
#define LNKSTA_DLLLA    (1u << 13)
#define SLTSTA_PDC      (1u << 3)
#define SLTSTA_PDS      (1u << 6)
#define SLTSTA_DLLSC    (1u << 8)

#define ENC0            "/machine/peripheral/enc0"
#define U4              "/machine/peripheral/u4"
#define TP0             "/machine/peripheral/tp0"

typedef struct T {
    QTestState *qts;
    QGuestAllocator alloc;
    uint64_t tx_ring, rx_ring, tx_buf, rx_buf;
    unsigned tx_pi, rx_ci, rx_next;
    int exp;                        /* tp0's PCI Express capability */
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

static uint16_t cfg_readw(T *t, int bus, int devfn, int off)
{
    qtest_outl(t->qts, 0xcf8, cfg_addr(bus, devfn, off));
    return qtest_inw(t->qts, 0xcfc + (off & 2));
}

static void cfg_writel(T *t, int bus, int devfn, int off, uint32_t val)
{
    qtest_outl(t->qts, 0xcf8, cfg_addr(bus, devfn, off));
    qtest_outl(t->qts, 0xcfc, val);
}

static void cfg_writew(T *t, int bus, int devfn, int off, uint16_t val)
{
    qtest_outl(t->qts, 0xcf8, cfg_addr(bus, devfn, off));
    qtest_outw(t->qts, 0xcfc + (off & 2), val);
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

/* tp0's endpoint state starts with @want (logged otherwise) */
static bool ep_is(T *t, const char *want)
{
    g_autofree char *s = qom_get_str(t, TP0, "endpoint");

    if (strncmp(s, want, strlen(want))) {
        g_test_message("endpoint: %s (wanted %s)", s, want);
        return false;
    }
    return true;
}

/*
 * tp0's endpoint generation if it is live with the gate open, else 0. A
 * fresh endpoint's generation is above the last one's; an insert retried
 * while the old one still holds the drive takes one more.
 */
static unsigned live_gen(T *t)
{
    g_autofree char *s = qom_get_str(t, TP0, "endpoint");
    unsigned gen = 0;

    if (sscanf(s, "live gen=%u", &gen) != 1 || !strstr(s, "gate=open")) {
        g_test_message("endpoint: %s (wanted live, gate open)", s);
        return 0;
    }
    return gen;
}

/*
 * The next USB4_TUNNEL_ENDPOINT stage of tp0; every stage passed over on
 * the way to @stage is appended to @seen (space separated).
 */
static void wait_stage(T *t, const char *stage, GString *seen)
{
    for (;;) {
        QDict *ev = qtest_qmp_eventwait_ref(t->qts, "USB4_TUNNEL_ENDPOINT");
        QDict *data = qdict_get_qdict(ev, "data");
        g_autofree char *got = g_strdup(qdict_get_str(data, "stage"));

        qobject_unref(ev);
        if (seen) {
            g_string_append_printf(seen, "%s ", got);
        }
        if (!strcmp(got, stage)) {
            return;
        }
    }
}

static uint16_t slot_sta(T *t)
{
    return cfg_readw(t, 0, TP_DEVFN, t->exp + EXP_SLTSTA);
}

static uint16_t link_sta(T *t)
{
    return cfg_readw(t, 0, TP_DEVFN, t->exp + EXP_LNKSTA);
}

/* Acknowledge (clear) tp0's Slot Status events */
static void slot_ack(T *t, uint16_t bits)
{
    cfg_writew(t, 0, TP_DEVFN, t->exp + EXP_SLTSTA, bits);
}

static char *make_img(void)
{
    char *name;
    int fd = g_file_open_tmp("usb4-retrain-XXXXXX", &name, NULL);
    g_autofree uint8_t *img = g_malloc0(1024 * 1024);
    FILE *f;

    g_assert(fd >= 0);
    close(fd);
    f = fopen(name, "wb");
    g_assert(f);
    g_assert_cmpuint(fwrite(img, 1, 1024 * 1024, f), ==, 1024 * 1024);
    fclose(f);
    return name;
}

/* tp0: bus 1, a memory window, slot powered (as HARNESS.md) */
static void tp_setup(T *t)
{
    cfg_writel(t, 0, TP_DEVFN, 0x18, 0x00010100);
    cfg_writel(t, 0, TP_DEVFN, 0x20, WIN_MEM_REG);
    cfg_writel(t, 0, TP_DEVFN, 0x04, 0x0006);
    cfg_writew(t, 0, TP_DEVFN, t->exp + EXP_SLTCTL, 0x0100);
}

/*
 * q35: tunnel port tp0 at 00:03.0 (secondary bus 1, settle-ms 200, with
 * @tp_opts), usb4-host u4 at 00:04.0 (with @host_opts), device router
 * enc0 on port 1 with the NVMe drive.
 */
static T *t_new(char *img, const char *args)
{
    T *t = g_new0(T, 1);
    int exp;

    t->img = img;
    t->qts = qtest_init(args);
    pc_alloc_init(&t->alloc, t->qts, ALLOC_NO_FLAGS);
    exp = cfg_readl(t, 0, TP_DEVFN, 0x34) & 0xfc;
    while (exp && (cfg_readl(t, 0, TP_DEVFN, exp) & 0xff) != 0x10) {
        exp = (cfg_readl(t, 0, TP_DEVFN, exp) >> 8) & 0xfc;
    }
    g_assert_cmpint(exp, !=, 0);
    t->exp = exp;
    tp_setup(t);
    return t;
}

static T *t_start_host(const char *tp_opts, const char *host_opts)
{
    char *img = make_img();
    g_autofree char *args = g_strdup_printf(
        "-machine q35 -nodefaults "
        "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
        "-drive if=none,id=nvme0,file=%s,format=raw "
        "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,chassis=1,"
        "settle-ms=200%s "
        "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,tunnel-port=tp0,"
        "msi=off,msix=off%s "
        "-device usb4-device,id=enc0,bus=u4.0,port=1,drive=nvme0,"
        "serial=QTRETRAIN",
        img, tp_opts ? tp_opts : "", host_opts ? host_opts : "");

    return t_new(img, args);
}

static T *t_start(const char *tp_opts)
{
    return t_start_host(tp_opts, NULL);
}

static void t_stop(T *t)
{
    alloc_destroy(&t->alloc);
    qtest_quit(t->qts);
    if (t->img) {
        unlink(t->img);
    }
    g_free(t->img);
    g_free(t);
}

/* ------------------------------------------------------------------ */
/* Ring 0 (raw mode), as tests/qtest/usb4-usb3-test.c                  */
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

static void rings_setup(T *t)
{
    cfg_writel(t, 0, NHI_DEVFN, 0x10, NHI_BAR);
    cfg_writel(t, 0, NHI_DEVFN, 0x14, 0);
    cfg_writel(t, 0, NHI_DEVFN, 0x04, 0x6);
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
 * @ohop; PCIe weight 1, priority 3 (Guide Table 5-2); credits at a lane
 * adapter's ingress only.
 */
static void path(T *t, uint64_t route, unsigned adp, unsigned hop,
                 unsigned out, unsigned ohop, unsigned credits)
{
    uint32_t e[2] = {
        ohop | (out << 11) | (credits << 17) | (1u << 31),
        1 | (3 << 8) | (credits ? 1u << 24 : (1u << 25 | 1u << 27)),
    };

    ctl_write(t, route, CS_PATH, adp, 2 * hop, 2, e);
}

static void path_clear(T *t, uint64_t route, unsigned adp, unsigned hop)
{
    uint32_t e[2] = { 0, 0 };

    ctl_write(t, route, CS_PATH, adp, 2 * hop, 2, e);
}

/* ------------------------------------------------------------------ */
/* Software connection manager (Guide 3.2, 5.3)                         */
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
 * lane adapter, ROUTER_CS_1-4, then PCIe Tunneling On and Configuration
 * Valid, Configuration Ready waited for.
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
    rmw(t, 1, CS_ROUTER, 0, 5, 0, RT_PTO);
    rmw(t, 1, CS_ROUTER, 0, 5, 0, RT_CV);
    for (i = 0; i < 40 && !(rd1(t, 1, CS_ROUTER, 0, 6) & RT_CR); i++) {
        step(t, 10);
    }
    g_assert_cmpint(i, <, 40);
}

/* Guide 5.3.1: paths both ways, then Path Enable on Down, then on Up */
static void cm_pcie_up(T *t)
{
    unsigned cd = adp_cap(t, 0, H_PCIE, CAP_PROTO);
    unsigned cu = adp_cap(t, 1, D_PCIE, CAP_PROTO);

    path(t, 0, H_PCIE, HOP, H_LANE, HOP, 0);
    path(t, 1, D_LANE, HOP, D_PCIE, HOP, 16);
    path(t, 1, D_PCIE, HOP, D_LANE, HOP, 0);
    path(t, 0, H_LANE, HOP, H_PCIE, HOP, 16);
    rmw(t, 0, CS_ADAPTER, H_PCIE, cd, 0, PCIE_PE);
    rmw(t, 1, CS_ADAPTER, D_PCIE, cu, 0, PCIE_PE);
}

/*
 * Guide 5.3.2, as Linux tb_pci_activate(false) then the path
 * deactivation: Path Enable cleared on Down (the tunnel goes down here),
 * then on Up, then the paths.
 */
static void cm_pcie_down(T *t)
{
    unsigned cd = adp_cap(t, 0, H_PCIE, CAP_PROTO);
    unsigned cu = adp_cap(t, 1, D_PCIE, CAP_PROTO);

    rmw(t, 0, CS_ADAPTER, H_PCIE, cd, PCIE_PE, 0);
    rmw(t, 1, CS_ADAPTER, D_PCIE, cu, PCIE_PE, 0);
    path_clear(t, 0, H_PCIE, HOP);
    path_clear(t, 1, D_LANE, HOP);
    path_clear(t, 1, D_PCIE, HOP);
    path_clear(t, 0, H_LANE, HOP);
}

/*
 * The CM builds the tunnel; a fresh endpoint (generation above @after)
 * is inserted and mapped. Returns its generation.
 */
static unsigned bring_up(T *t, unsigned after)
{
    g_autofree char *id = NULL;
    unsigned gen;

    cm_pcie_up(t);
    wait_stage(t, "inserted", NULL);
    gen = live_gen(t);
    g_assert_cmpuint(gen, >, after);
    id = g_strdup_printf("tp0-nvme%u", gen);
    g_assert(peripheral_exists(t, id));
    g_assert_cmphex(cfg_readl(t, 1, 0, 0x00), ==, 0x00101b36);
    cfg_writel(t, 1, 0, 0x10, WIN_MEM);
    cfg_writel(t, 1, 0, 0x14, 0);
    cfg_writel(t, 1, 0, 0x04, 0x0006);
    g_assert_cmphex(qtest_readl(t->qts, WIN_MEM + NVME_VS), !=, 0xffffffff);
    g_assert_cmphex(link_sta(t) & LNKSTA_DLLLA, ==, LNKSTA_DLLLA);
    g_assert_cmphex(slot_sta(t) & SLTSTA_PDS, ==, SLTSTA_PDS);
    slot_ack(t, SLTSTA_PDC | SLTSTA_DLLSC);
    return gen;
}

static T *t_start_cm(const char *tp_opts)
{
    T *t = t_start(tp_opts);

    rings_setup(t);
    cm_host(t);
    cm_device(t);
    return t;
}

/* ------------------------------------------------------------------ */
/* Tests                                                                */
/* ------------------------------------------------------------------ */

/*
 * The CM tears the tunnel down and builds it again to the same router
 * (Linux's S3 resume): the endpoint is the same object and generation
 * throughout. The link goes down (DLLLA clear, DLLSC) with presence
 * kept, the endpoint is reset (stage 2, BAR and Command cleared) and
 * held; when the tunnel is back the gate opens and the link comes up
 * (DLLLA, DLLSC); the guest restores the BAR and reaches the controller.
 * A second bounce with the bottom half held (x-hold-deferred) has the
 * tunnel back before the endpoint was reset: it is reset, then live.
 */
static void test_retrain_keeps(void)
{
    T *t = t_start_cm(NULL);
    g_autoptr(GString) seen = g_string_new("");

    g_assert_true(qom_get_bool(t, TP0, "link-retrain"));
    g_assert_cmpuint(bring_up(t, 0), ==, 1);

    cm_pcie_down(t);
    {
        /* one read: the bottom half may or may not have reset it yet */
        g_autofree char *s = qom_get_str(t, TP0, "endpoint");

        g_assert(g_str_has_prefix(s, "quiesced gen=1 gate=closed retrain") ||
                 g_str_has_prefix(s, "doomed gen=1 gate=closed retrain"));
    }
    g_assert_cmphex(qtest_readl(t->qts, WIN_MEM + NVME_VS), ==, 0xffffffff);
    g_assert_cmphex(cfg_readl(t, 1, 0, 0x00), ==, 0xffffffff);
    g_assert_cmphex(link_sta(t) & LNKSTA_DLLLA, ==, 0);
    g_assert_cmphex(slot_sta(t) & (SLTSTA_PDS | SLTSTA_PDC | SLTSTA_DLLSC),
                    ==, SLTSTA_PDS | SLTSTA_DLLSC);
    wait_stage(t, "retrain-held", seen);
    g_assert_cmpstr(seen->str, ==, "gated cutoff retrain-held ");
    step(t, 5000);      /* no timeout: held while the router stays */
    g_assert(ep_is(t, "quiesced gen=1 gate=closed retrain"));
    g_assert(peripheral_exists(t, "tp0-nvme1"));
    slot_ack(t, SLTSTA_DLLSC);

    g_string_truncate(seen, 0);
    cm_pcie_up(t);
    wait_stage(t, "retrained", seen);
    g_assert_cmpstr(seen->str, ==, "retrained ");
    g_assert(ep_is(t, "live gen=1 gate=open"));
    g_assert(peripheral_exists(t, "tp0-nvme1"));
    g_assert(!peripheral_exists(t, "tp0-nvme2"));
    g_assert_cmphex(link_sta(t) & LNKSTA_DLLLA, ==, LNKSTA_DLLLA);
    g_assert_cmphex(slot_sta(t) & (SLTSTA_PDS | SLTSTA_PDC | SLTSTA_DLLSC),
                    ==, SLTSTA_PDS | SLTSTA_DLLSC);
    /* reset by the link loss: BAR and Command clear; restored, it works */
    g_assert_cmphex(cfg_readl(t, 1, 0, 0x00), ==, 0x00101b36);
    g_assert_cmphex(cfg_readl(t, 1, 0, 0x10) & ~0xfu, ==, 0);
    g_assert_cmphex(cfg_readl(t, 1, 0, 0x04) & 0x6, ==, 0);
    cfg_writel(t, 1, 0, 0x10, WIN_MEM);
    cfg_writel(t, 1, 0, 0x04, 0x0006);
    g_assert_cmphex(qtest_readl(t->qts, WIN_MEM + NVME_VS), !=, 0xffffffff);
    g_assert_cmphex(qtest_readl(t->qts, WIN_MEM + NVME_CSTS) & 1, ==, 0);
    slot_ack(t, SLTSTA_DLLSC);

    /* down and up again before the bottom half runs */
    qom_set_bool(t, TP0, "x-hold-deferred", true);
    cm_pcie_down(t);
    cm_pcie_up(t);
    g_assert(ep_is(t, "doomed gen=1 gate=closed retrain"));
    g_string_truncate(seen, 0);
    qom_set_bool(t, TP0, "x-hold-deferred", false);
    wait_stage(t, "retrained", seen);
    g_assert_cmpstr(seen->str, ==, "gated cutoff retrained ");
    g_assert(ep_is(t, "live gen=1 gate=open"));
    g_assert_cmphex(cfg_readl(t, 1, 0, 0x10) & ~0xfu, ==, 0);
    t_stop(t);
}

/*
 * link-retrain=off (the hot-plug contract before it): the same CM
 * teardown surprise-removes the endpoint (presence cleared), and the
 * rebuilt tunnel gets a fresh one (generation 2) once the guest has
 * acknowledged the empty slot.
 */
static void test_retrain_off(void)
{
    T *t = t_start_cm(",link-retrain=off");
    g_autoptr(GString) seen = g_string_new("");

    g_assert_false(qom_get_bool(t, TP0, "link-retrain"));
    g_assert_cmpuint(bring_up(t, 0), ==, 1);
    cm_pcie_down(t);
    wait_stage(t, "removed", seen);
    g_assert_cmpstr(seen->str, ==, "gated cutoff removed ");
    g_assert(!peripheral_exists(t, "tp0-nvme1"));
    g_assert_cmphex(slot_sta(t) & (SLTSTA_PDS | SLTSTA_PDC), ==,
                    SLTSTA_PDC);
    g_assert_cmphex(link_sta(t) & LNKSTA_DLLLA, ==, 0);

    cm_pcie_up(t);
    step(t, 10);
    g_assert(ep_is(t, "none gen=1 gate=closed awaiting-ack"));
    slot_ack(t, SLTSTA_PDC | SLTSTA_DLLSC);
    wait_stage(t, "inserted", NULL);
    g_assert_cmpuint(live_gen(t), >, 1);
    t_stop(t);
}

/*
 * A real unplug while the endpoint is held for a retrain removes it at
 * once (x-cable, then device_del), as does a host router reset (every
 * router starts a new attachment life). The tunnel to the router plugged
 * back gets a fresh endpoint.
 */
static void test_retrain_unplug(void)
{
    T *t = t_start_cm(NULL);
    g_autoptr(GString) seen = g_string_new("");
    g_autofree char *id2 = NULL, *id3 = NULL;
    unsigned gen;

    g_assert_cmpuint(bring_up(t, 0), ==, 1);
    cm_pcie_down(t);
    wait_stage(t, "retrain-held", NULL);

    /* the cable is pulled while held */
    qom_set_bool(t, ENC0, "x-cable", false);
    wait_stage(t, "removed", seen);
    g_assert_cmpstr(seen->str, ==, "removed ");
    g_assert(!peripheral_exists(t, "tp0-nvme1"));
    g_assert_cmphex(slot_sta(t) & SLTSTA_PDS, ==, 0);
    slot_ack(t, SLTSTA_PDC | SLTSTA_DLLSC);

    /* back in: a new attachment, so a fresh endpoint */
    qom_set_bool(t, ENC0, "x-cable", true);
    settle(t);
    cm_device(t);
    gen = bring_up(t, 1);
    id2 = g_strdup_printf("tp0-nvme%u", gen);

    /* device_del while held */
    cm_pcie_down(t);
    wait_stage(t, "retrain-held", NULL);
    g_string_truncate(seen, 0);
    qtest_qmp_assert_success(t->qts, "{'execute': 'device_del', "
                             "'arguments': {'id': 'enc0'}}");
    wait_stage(t, "removed", seen);
    g_assert_cmpstr(seen->str, ==, "removed ");
    g_assert(!peripheral_exists(t, id2));
    slot_ack(t, SLTSTA_PDC | SLTSTA_DLLSC);
    qtest_qmp_assert_success(t->qts, "{'execute': 'device_add', "
                             "'arguments': {'driver': 'usb4-device', "
                             "'id': 'enc0', 'bus': 'u4.0', 'port': 1, "
                             "'drive': 'nvme0', 'serial': 'QTRETRAIN'}}");
    settle(t);
    cm_device(t);
    gen = bring_up(t, gen);
    id3 = g_strdup_printf("tp0-nvme%u", gen);

    /* host router reset while held: the routers lose their config */
    cm_pcie_down(t);
    wait_stage(t, "retrain-held", NULL);
    g_string_truncate(seen, 0);
    qom_set_str(t, U4, "x-host-reset", "router");
    wait_stage(t, "removed", seen);
    g_assert_cmpstr(seen->str, ==, "removed ");
    g_assert(!peripheral_exists(t, id3));
    t_stop(t);
}

/*
 * The tunnel property and the harness are test stimuli, not a CM: with
 * link-retrain on, tunnel=down still removes the endpoint, and the
 * forced tunnel=up inserts a fresh one. A stimulus while the endpoint is
 * held for a retrain ends the retrain: down removes it, and up replaces
 * it with a fresh one.
 */
static void test_retrain_stimulus(void)
{
    T *t = t_start_cm(NULL);
    g_autoptr(GString) seen = g_string_new("");

    g_assert_cmpuint(bring_up(t, 0), ==, 1);
    qom_set_str(t, TP0, "tunnel", "down");
    wait_stage(t, "removed", seen);
    g_assert_cmpstr(seen->str, ==, "gated cutoff removed ");
    slot_ack(t, SLTSTA_PDC | SLTSTA_DLLSC);
    qom_set_str(t, TP0, "tunnel", "up");
    wait_stage(t, "inserted", NULL);
    g_assert_cmpuint(live_gen(t), >, 1);
    t_stop(t);
}

static void test_retrain_stimulus_held(void)
{
    T *t = t_start_cm(NULL);
    g_autoptr(GString) seen = g_string_new("");
    unsigned gen;

    /* held, then tunnel=down: removed, not held */
    g_assert_cmpuint(bring_up(t, 0), ==, 1);
    cm_pcie_down(t);
    wait_stage(t, "retrain-held", NULL);
    qom_set_str(t, TP0, "tunnel", "down");
    wait_stage(t, "removed", seen);
    g_assert(!peripheral_exists(t, "tp0-nvme1"));
    g_assert_cmphex(slot_sta(t) & SLTSTA_PDS, ==, 0);
    slot_ack(t, SLTSTA_PDC | SLTSTA_DLLSC);
    /* the CM's tunnel back: a fresh endpoint, which a retrain keeps */
    cm_pcie_up(t);
    wait_stage(t, "inserted", NULL);
    gen = live_gen(t);
    g_assert_cmpuint(gen, >, 1);

    /* held, then a forced tunnel=up: replaced by a fresh endpoint */
    cm_pcie_down(t);
    wait_stage(t, "retrain-held", NULL);
    g_string_truncate(seen, 0);
    qom_set_str(t, TP0, "tunnel", "up");
    wait_stage(t, "removed", seen);
    g_assert(strstr(seen->str, "retrained") == NULL);
    slot_ack(t, SLTSTA_PDC | SLTSTA_DLLSC);
    wait_stage(t, "inserted", NULL);
    g_assert_cmpuint(live_gen(t), >, gen);
    t_stop(t);
}

/*
 * The guest powers the slot off while the endpoint is held (Linux
 * pciehp on a runtime Link Down): the endpoint goes now, and the tunnel
 * coming back inserts a fresh one, which waits for the guest to power
 * the slot again.
 */
static void test_retrain_guest_off(void)
{
    T *t = t_start_cm(NULL);
    g_autoptr(GString) seen = g_string_new("");

    g_assert_cmpuint(bring_up(t, 0), ==, 1);
    cm_pcie_down(t);
    wait_stage(t, "retrain-held", NULL);
    /* Slot Control: Power Controller Control off, power indicator off */
    cfg_writew(t, 0, TP_DEVFN, t->exp + EXP_SLTCTL, 0x0700);
    wait_stage(t, "removed", seen);
    g_assert_cmpstr(seen->str, ==, "removed ");
    g_assert(!peripheral_exists(t, "tp0-nvme1"));
    slot_ack(t, SLTSTA_PDC | SLTSTA_DLLSC);
    cm_pcie_up(t);
    wait_stage(t, "inserted", NULL);
    g_assert(!peripheral_exists(t, "tp0-nvme1"));
    g_assert(ep_is(t, "live gen="));
    g_assert(!ep_is(t, "live gen=1 "));
    t_stop(t);
}

/*
 * ACPI S3 through the ICH9 PM1 control register (SLP_TYP 1, SLP_EN),
 * then system_wakeup: the machine's wakeup reset.
 */
#define PMBASE          0x600
static void s3_cycle(T *t)
{
    cfg_writel(t, 0, (0x1f << 3), 0x40, PMBASE | 1);
    cfg_writel(t, 0, (0x1f << 3), 0x44, 0x80);
    qtest_outw(t->qts, PMBASE + 4, (1u << 10) | (1u << 13));
    qtest_qmp_eventwait(t->qts, "SUSPEND");
    qtest_qmp_assert_success(t->qts, "{'execute': 'system_wakeup'}");
    qtest_qmp_eventwait(t->qts, "WAKEUP");
}

/*
 * Linux's S3 under QEMU: the wakeup reset resets every router (the PCIe
 * tunnel goes down there), the CM configures them again and restores
 * the tunnel. The device router never left, so the endpoint is kept:
 * same generation and object, reset, reachable once the guest restores
 * the bridge and the BAR. A cold system_reset is a new attachment: the
 * endpoint is removed and the rebuilt tunnel gets a fresh one.
 */
static void test_retrain_s3(void)
{
    T *t = t_start_cm(NULL);
    g_autoptr(GString) seen = g_string_new("");
    unsigned gen;

    g_assert_cmpuint(bring_up(t, 0), ==, 1);
    s3_cycle(t);
    /* "gated" came with the reset, before WAKEUP */
    wait_stage(t, "retrain-held", seen);
    g_assert_cmpstr(seen->str, ==, "cutoff retrain-held ");
    g_assert(peripheral_exists(t, "tp0-nvme1"));
    /* the guest's resume: bridge, host interface, CM, tunnel */
    tp_setup(t);
    g_assert_cmphex(slot_sta(t) & SLTSTA_PDS, ==, SLTSTA_PDS);
    g_assert_cmphex(link_sta(t) & LNKSTA_DLLLA, ==, 0);
    rings_setup(t);
    cm_host(t);
    cm_device(t);
    g_string_truncate(seen, 0);
    cm_pcie_up(t);
    wait_stage(t, "retrained", seen);
    g_assert_cmpstr(seen->str, ==, "retrained ");
    g_assert(ep_is(t, "live gen=1 gate=open"));
    g_assert_cmphex(link_sta(t) & LNKSTA_DLLLA, ==, LNKSTA_DLLLA);
    g_assert_cmphex(cfg_readl(t, 1, 0, 0x00), ==, 0x00101b36);
    cfg_writel(t, 1, 0, 0x10, WIN_MEM);
    cfg_writel(t, 1, 0, 0x04, 0x0006);
    g_assert_cmphex(qtest_readl(t->qts, WIN_MEM + NVME_VS), !=, 0xffffffff);
    slot_ack(t, SLTSTA_PDC | SLTSTA_DLLSC);

    /* a cold reset: removed, then a fresh endpoint */
    g_string_truncate(seen, 0);
    qtest_qmp_assert_success(t->qts, "{'execute': 'system_reset'}");
    wait_stage(t, "removed", seen);
    g_assert_cmpstr(seen->str, ==, "gated cutoff removed ");
    g_assert(!peripheral_exists(t, "tp0-nvme1"));
    tp_setup(t);
    slot_ack(t, SLTSTA_PDC | SLTSTA_DLLSC);
    rings_setup(t);
    cm_host(t);
    cm_device(t);
    gen = bring_up(t, 1);
    g_assert_cmpuint(gen, >, 1);
    t_stop(t);
}

/*
 * preos-cm=on (USB4-HOSTS.md): the tunnel the firmware CM builds stays up
 * across a cold reset and keeps its endpoint, which then stands for the
 * router in the attachment life the reset began. The OS CM's teardown
 * and rebuild after the reset is a link retrain (review r2 #2). With
 * link-retrain=off the same teardown removes it and the rebuild inserts
 * a fresh one.
 */
static unsigned preos_reset(T *t)
{
    unsigned gen;

    rings_setup(t);                 /* the OS takes over (preos ends) */
    gen = live_gen(t);
    g_assert_cmpuint(gen, >, 0);
    qtest_qmp_assert_success(t->qts, "{'execute': 'system_reset'}");
    qtest_qmp_eventwait(t->qts, "RESET");
    g_assert_cmpuint(live_gen(t), ==, gen);
    tp_setup(t);
    rings_setup(t);
    return gen;
}

static void test_retrain_preos_reset(void)
{
    T *t = t_start_host(NULL, ",preos-cm=on");
    g_autoptr(GString) seen = g_string_new("");
    unsigned gen = preos_reset(t);

    cm_pcie_down(t);
    wait_stage(t, "retrain-held", seen);
    g_assert(strstr(seen->str, "removed") == NULL);
    g_string_truncate(seen, 0);
    cm_pcie_up(t);
    wait_stage(t, "retrained", seen);
    g_assert_cmpstr(seen->str, ==, "retrained ");
    g_assert_cmpuint(live_gen(t), ==, gen);
    t_stop(t);

    t = t_start_host(",link-retrain=off", ",preos-cm=on");
    gen = preos_reset(t);
    g_string_truncate(seen, 0);
    cm_pcie_down(t);
    wait_stage(t, "removed", seen);
    g_assert(strstr(seen->str, "retrain") == NULL);
    slot_ack(t, SLTSTA_PDC | SLTSTA_DLLSC);
    cm_pcie_up(t);
    wait_stage(t, "inserted", NULL);
    g_assert_cmpuint(live_gen(t), >, gen);
    t_stop(t);
}

/*
 * The same with a daisy chain (review r3 #1): enc0 with a downstream USB4
 * port, enc1 behind it. The pre-OS CM builds both PCIe tunnels and keeps
 * both up across the cold reset; the chained one's target is enc0's
 * usb4-tunnel-dsp, whose endpoint (enc1's NVMe) must stand for enc1 in
 * its new life. The OS CM bouncing enc0's PCIe Down adapter for that
 * port (Path Enable off, then on) is a retrain there.
 */
#define DSP1    "/machine/peripheral/tp0-sw1-usb4dp1"
#define ADP_TYPE_PCIE_DOWN 0x00100101u   /* Spec Table 8-26 */

static unsigned dsp_gen(T *t)
{
    g_autofree char *s = qom_get_str(t, DSP1, "endpoint");
    unsigned gen = 0;

    g_assert(sscanf(s, "live gen=%u", &gen) == 1);
    return gen;
}

static void test_retrain_preos_chain(void)
{
    T *t = t_new(NULL,
        "-machine q35 -nodefaults "
        "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
        "-drive if=none,id=d0,file=null-co://,format=raw "
        "-drive if=none,id=d1,file=null-co://,format=raw "
        "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,chassis=1,"
        "settle-ms=200 "
        "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,tunnel-port=tp0,"
        "msi=off,msix=off,preos-cm=on "
        "-device usb4-device,id=enc0,bus=u4.0,port=1,drive=d0,"
        "serial=QTCHAIN0,downstream-ports=1 "
        "-device usb4-device,id=enc1,bus=u4.0,parent=enc0,port=1,"
        "drive=d1,serial=QTCHAIN1");
    g_autoptr(GString) seen = g_string_new("");
    unsigned gen0, gen1, pd = 0, cap, max;

    rings_setup(t);
    gen0 = live_gen(t);
    gen1 = dsp_gen(t);
    qtest_qmp_assert_success(t->qts, "{'execute': 'system_reset'}");
    qtest_qmp_eventwait(t->qts, "RESET");
    g_assert_cmpuint(live_gen(t), ==, gen0);
    g_assert_cmpuint(dsp_gen(t), ==, gen1);
    tp_setup(t);
    rings_setup(t);

    /* enc0 (route 1): its PCIe Down adapter, from ROUTER_CS_1 Max Adapter */
    max = (rd1(t, 1, CS_ROUTER, 0, 1) >> 14) & 0x3f;
    for (unsigned a = 1; a <= max && !pd; a++) {
        if ((rd1(t, 1, CS_ADAPTER, a, 2) & 0x00ffffff) == ADP_TYPE_PCIE_DOWN) {
            pd = a;
        }
    }
    g_assert_cmpuint(pd, !=, 0);
    cap = adp_cap(t, 1, pd, CAP_PROTO);
    rmw(t, 1, CS_ADAPTER, pd, cap, PCIE_PE, 0);
    wait_stage(t, "retrain-held", seen);
    g_assert(strstr(seen->str, "removed") == NULL);
    g_assert(ep_is(t, "live"));       /* the outer tunnel is untouched */
    g_string_truncate(seen, 0);
    rmw(t, 1, CS_ADAPTER, pd, cap, 0, PCIE_PE);
    wait_stage(t, "retrained", seen);
    g_assert_cmpstr(seen->str, ==, "retrained ");
    g_assert_cmpuint(dsp_gen(t), ==, gen1);
    t_stop(t);
}

/* SHPC (usb4-tunnel-bridge, i440FX): off by default */
static void test_retrain_bridge_default(void)
{
    QTestState *qts = qtest_init("-machine pc -nodefaults -global "
                                 "PIIX4_PM.acpi-pci-hotplug-with-bridge-"
                                 "support=off "
                                 "-device usb4-tunnel-bridge,id=tb0,"
                                 "bus=pci.0,addr=0x5,chassis_nr=1");
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': '/machine/peripheral/tb0', "
                           "'property': 'link-retrain'}}");

    g_assert_false(qdict_get_bool(rsp, "return"));
    qobject_unref(rsp);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/usb4-retrain/keeps", test_retrain_keeps);
    qtest_add_func("/usb4-retrain/off", test_retrain_off);
    qtest_add_func("/usb4-retrain/unplug", test_retrain_unplug);
    qtest_add_func("/usb4-retrain/stimulus", test_retrain_stimulus);
    qtest_add_func("/usb4-retrain/stimulus-held",
                   test_retrain_stimulus_held);
    qtest_add_func("/usb4-retrain/guest-off", test_retrain_guest_off);
    qtest_add_func("/usb4-retrain/s3", test_retrain_s3);
    qtest_add_func("/usb4-retrain/preos-reset", test_retrain_preos_reset);
    qtest_add_func("/usb4-retrain/preos-chain", test_retrain_preos_chain);
    qtest_add_func("/usb4-retrain/bridge-default",
                   test_retrain_bridge_default);
    return g_test_run();
}
