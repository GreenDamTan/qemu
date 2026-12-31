/*
 * QTest for the tb3-ice-lake profile of usb4-host: the Ice Lake variant
 * of the emulated firmware connection manager (ICM)
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Same structure and helpers as usb4-icm-tr-test.c. Expected values come
 * from docs/ICM-ICE-LAKE.md, which is inferred from the Linux ICM client
 * (icm.c icm_icl_*, pci.c icl_nhi_ops), not from a capture: these tests
 * pin the model to that description (requirements ICL1-ICL9), they do
 * not prove real Ice Lake firmware behaves the same. The guest side is
 * driven by polling only: MSI, MSI-X and INTx are never enabled.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "libqos/pci-pc.h"
#include "libqos/malloc-pc.h"
#include "hw/pci/pci_regs.h"
#include "qobject/qdict.h"

#define DEVFN                QPCI_DEVFN(4, 0)
#define TP_PATH              "/machine/peripheral/tp0"
#define TP1_PATH             "/machine/peripheral/tp1"

/* BAR0, ICM-PROTOCOL.md 2.1 (shared) */
#define TX_RING(n)           (0x00000 + (n) * 0x10)
#define RX_RING(n)           (0x08000 + (n) * 0x10)
#define  RING_BASE_LO        0x0
#define  RING_BASE_HI        0x4
#define  RING_INDEX          0x8
#define  RING_SIZE           0xc
#define TX_CTRL(n)           (0x19800 + (n) * 0x20)
#define RX_CTRL(n)           (0x29800 + (n) * 0x20)
#define RX_PDF(n)            (0x29804 + (n) * 0x20)
#define RING_VALID           (1u << 31)
#define RING_RAW             (1u << 30)
#define IMR0                 0x38200
#define HI_CAPS              0x39640
#define INMAIL_DATA          0x39900
#define INMAIL_CMD           0x39904
#define FW_STS               0x39944

/* Linux nhi_regs.h, ICL NHI VSEC registers (ICL2) */
#define VS_CAP_9             0xc8
#define VS_CAP_10            0xcc
#define VS_CAP_11            0xd0
#define VS_CAP_15            0xe0
#define VS_CAP_16            0xe4
#define VS_CAP_18            0xec
#define VS_CAP_19            0xf0
#define VS_CAP_22            0xfc

#define PDF_READ             1
#define PDF_WRITE            2
#define PDF_ERROR            3
#define PDF_ICM_EVENT        10
#define PDF_ICM_CMD          11
#define PDF_ICM_RESP         12

#define DESC_DD              (1u << 21)
#define DESC_RS              (1u << 22)
#define DESC_IE              (1u << 23)

#define RING_N               16
#define BUF_SIZE             256

/* Driver-ready info half-word, ICL3: none, protocol 2, no boot ACL */
#define ICL_INFO             (2u << 4)

#define HOST_UUID            "11223344-5566-7788-99aa-bbccddeeff00"

typedef struct T {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar bar;
    QGuestAllocator alloc;
    uint64_t tx_ring, rx_ring, tx_buf, rx_buf;
    unsigned tx_pi, rx_ci, rx_next;
    char *img;
} T;

static uint32_t rd(T *t, uint32_t off)
{
    return qpci_io_readl(t->dev, t->bar, off);
}

static void wr(T *t, uint32_t off, uint32_t v)
{
    qpci_io_writel(t->dev, t->bar, off, v);
}

/*
 * Two tunnel root ports on pcie.0, as an integrated host has them, the
 * NHI at 00:04.0. @dev1 / @dev2: -device options of a device router on
 * port 1 / port 2 (bus and port added here), or NULL.
 */
static T *t_start2(const char *host_opts, const char *dev1,
                   const char *dev2)
{
    T *t = g_new0(T, 1);
    int fd = g_file_open_tmp("usb4-icm-icl-XXXXXX", &t->img, NULL);
    g_autofree char *d1 = dev1 ? g_strdup_printf("-device usb4-device,id=d0,"
                                                 "bus=u4.0,port=1,%s", dev1)
                               : g_strdup("");
    g_autofree char *d2 = dev2 ? g_strdup_printf("-device usb4-device,id=d1,"
                                                 "bus=u4.0,port=2,%s", dev2)
                               : g_strdup("");

    g_assert(fd >= 0);
    g_assert(ftruncate(fd, 1024 * 1024) == 0);
    close(fd);
    t->qts = qtest_initf("-machine q35 "
                         "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
                         "support=off "
                         "-drive if=none,id=disk0,file=%s,format=raw "
                         "-drive if=none,id=disk1,file=null-co://,"
                         "format=raw "
                         "-device usb4-tunnel-port,id=tp0,bus=pcie.0,"
                         "addr=0x3,chassis=1,settle-ms=200 "
                         "-device usb4-tunnel-port,id=tp1,bus=pcie.0,"
                         "addr=0x5,chassis=2,settle-ms=200 "
                         "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,"
                         "tunnel-port=tp0,tunnel-port2=tp1,uuid=" HOST_UUID
                         ",profile=tb3-ice-lake%s %s %s",
                         t->img, host_opts ? host_opts : "", d1, d2);
    pc_alloc_init(&t->alloc, t->qts, ALLOC_NO_FLAGS);
    t->bus = qpci_new_pc(t->qts, &t->alloc);
    t->dev = qpci_device_find(t->bus, DEVFN);
    g_assert(t->dev);
    qpci_device_enable(t->dev);
    t->bar = qpci_iomap(t->dev, 0, NULL);
    return t;
}

/* a TB3 device router (the TS3 Plus model) and a USB4 one */
#define TB3_DEV     "dialect=tb3,drive=disk0,serial=QTICL"
#define USB4_DEV    "dialect=usb4,drive=disk0,serial=QTICL"
/* the ORICO's ASM2464 model (ICM-PROTOCOL.md 13.3), on port 2 */
#define ORICO_DEV2  "dialect=usb4,device-model=asm2464,drive=disk1," \
                    "serial=QTICL2"

static void t_stop(T *t)
{
    g_free(t->dev);
    qpci_free_pc(t->bus);
    alloc_destroy(&t->alloc);
    qtest_quit(t->qts);
    if (t->img) {
        unlink(t->img);
    }
    g_free(t->img);
    g_free(t);
}

/* ---- ring 0, raw mode, as the Linux client sets it up ---- */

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
    wr(t, RX_RING(0) + RING_INDEX, t->rx_ci);
}

static void rings_setup(T *t)
{
    if (!t->tx_ring) {
        t->tx_ring = guest_alloc(&t->alloc, RING_N * 16);
        t->rx_ring = guest_alloc(&t->alloc, RING_N * 16);
        t->tx_buf = guest_alloc(&t->alloc, RING_N * BUF_SIZE);
        t->rx_buf = guest_alloc(&t->alloc, RING_N * BUF_SIZE);
    }
    t->tx_pi = t->rx_ci = t->rx_next = 0;
    wr(t, TX_RING(0) + RING_BASE_LO, (uint32_t)t->tx_ring);
    wr(t, TX_RING(0) + RING_BASE_HI, t->tx_ring >> 32);
    wr(t, TX_RING(0) + RING_SIZE, RING_N);
    wr(t, TX_CTRL(0), RING_VALID | RING_RAW);
    wr(t, RX_RING(0) + RING_BASE_LO, (uint32_t)t->rx_ring);
    wr(t, RX_RING(0) + RING_BASE_HI, t->rx_ring >> 32);
    wr(t, RX_RING(0) + RING_SIZE, RING_N | (BUF_SIZE << 16));
    wr(t, RX_PDF(0), 0xffffffff);
    wr(t, RX_CTRL(0), RING_VALID | RING_RAW);
    wr(t, IMR0, (1u << 0) | (1u << 12));
    rx_post(t, RING_N - 1);
}

static void rings_stop(T *t)
{
    wr(t, IMR0, 0);
    wr(t, TX_CTRL(0), 0);
    wr(t, RX_CTRL(0), 0);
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
    wr(t, TX_RING(0) + RING_INDEX, t->tx_pi << 16);
}

static void icm_cmd(T *t, const uint32_t *w, unsigned n)
{
    tx_frame(t, PDF_ICM_CMD, w, n);
}

static unsigned icm_recv(T *t, uint32_t *w, unsigned *n)
{
    unsigned i = t->rx_next, len, pdf;
    uint32_t dw2;
    uint8_t buf[BUF_SIZE];

    if (((rd(t, RX_RING(0) + RING_INDEX) >> 16) & 0xffff) == i) {
        return 0;
    }
    dw2 = qtest_readl(t->qts, t->rx_ring + i * 16 + 8);
    g_assert_cmphex(dw2 & DESC_DD, ==, DESC_DD);
    len = dw2 & 0xfff;
    pdf = (dw2 >> 12) & 0xf;
    g_assert_cmpuint(len, >=, 8);
    g_assert_cmpuint(len, <=, BUF_SIZE);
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

static unsigned icm_expect(T *t, unsigned pdf, uint32_t *w)
{
    unsigned n = 0, got = icm_recv(t, w, &n);

    g_assert_cmpuint(got, ==, pdf);
    return n;
}

static void icm_expect_none(T *t)
{
    uint32_t w[64];
    unsigned n;

    g_assert_cmpuint(icm_recv(t, w, &n), ==, 0);
}

static uint32_t mailbox(T *t, uint8_t cmd)
{
    wr(t, INMAIL_DATA, 0);
    wr(t, INMAIL_CMD, (1u << 31) | cmd);
    return rd(t, INMAIL_CMD);
}

/*
 * Bind as the Linux Ice Lake client does (ICM-ICE-LAKE.md 3.1): force
 * power through VS_CAP_22 and wait for VS_CAP_9 FW_READY (pci.c
 * icl_nhi_force_power), LTR (icl_nhi_set_ltr), then driver ready; no
 * operating-mode check and no allow-all mailbox command.
 */
static void icm_bind(T *t, uint32_t *resp)
{
    uint32_t dr = 0x00000003, v;
    uint32_t event[BUF_SIZE / sizeof(uint32_t)];

    v = qpci_config_readl(t->dev, VS_CAP_22);
    v = (v & ~0xff000000u) | (0x22u << 24) | 2;
    qpci_config_writel(t->dev, VS_CAP_22, v);
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_9) & 0x80000000u, ==,
                    0x80000000u);
    v = qpci_config_readl(t->dev, VS_CAP_16) & 0xffff;
    qpci_config_writel(t->dev, VS_CAP_15, (v << 16) | v);
    g_assert_cmphex(rd(t, FW_STS) & 0x80000001, ==, 0x80000001);
    rings_setup(t);
    icm_cmd(t, &dr, 1);
    /* ICL3: the Titan Ridge four-word response */
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, resp), ==, 4);
    /* Keep an idle domain awake for cable insertion, including after resume. */
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, event), ==, 2);
    g_assert_cmphex(event[0], ==, 0x0100000a);
    g_assert_cmpuint(event[1], !=, 0);
}

/*
 * Control packet Read Request (Spec 6.4): @cs 1 adapter, 2 router, @n
 * dwords at @off. Returns the PDF of the answer, data in @v.
 */
static unsigned cfg_readn(T *t, uint64_t route, unsigned cs, unsigned adp,
                          unsigned off, unsigned n, uint32_t *v)
{
    uint32_t f[3], w[64];
    unsigned pdf, got = 0;

    f[0] = route >> 32;
    f[1] = (uint32_t)route;
    f[2] = off | (n << 13) | (adp << 19) | (cs << 25);
    tx_frame(t, PDF_READ, f, 3);
    pdf = icm_recv(t, w, &got);
    if (pdf == PDF_READ) {
        g_assert_cmpuint(got, ==, 3 + n);
        memcpy(v, &w[3], 4 * n);
    }
    return pdf;
}

static unsigned cfg_read(T *t, uint64_t route, unsigned cs, unsigned adp,
                         unsigned off, uint32_t *v)
{
    return cfg_readn(t, route, cs, adp, off, 1, v);
}

/* ---- PCI and fabric helpers ---- */

static bool gate_open_at(QTestState *qts, const char *path)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': 'endpoint'}}", path);
    bool open = strstr(qdict_get_str(rsp, "return"), "gate=open") != NULL;

    qobject_unref(rsp);
    return open;
}

static bool gate_opens_at(QTestState *qts, const char *path)
{
    for (int i = 0; i < 50; i++) {
        if (gate_open_at(qts, path)) {
            return true;
        }
        qtest_clock_step(qts, 100 * 1000 * 1000);
    }
    return false;
}

/*
 * ICL4: a 63-word device-connected event (Titan Ridge layout) with
 * header flags @flags and link info @info. Name block entries: vendor,
 * model, the Intel entry and, for a TB3 router only, the 0x12 entry.
 * Returns the connection id.
 */
static unsigned check_connected(const uint32_t *w, unsigned n,
                                unsigned flags, uint64_t route,
                                uint16_t info, uint32_t *uuid)
{
    static const uint8_t type[] = { 0x01, 0x02, 0x10, 0x12 };
    bool usb4 = flags != 0xb1;
    uint8_t blk[55 * 4];
    unsigned pos = 0;

    g_assert_cmpuint(n, ==, 63);
    g_assert_cmphex(w[0], ==, 0x01000003 | (flags << 8));
    g_assert_cmphex(w[3], ==, 0xffffffff);
    g_assert_cmphex(w[4], ==, 0xffffffff);
    g_assert_cmphex(w[5], ==, (uint32_t)(route >> 32));
    g_assert_cmphex(w[6], ==, (uint32_t)route);
    g_assert_cmphex(w[7] & 0xff00, ==, 0);
    g_assert_cmphex(w[7] >> 16, ==, info);
    for (unsigned i = 0; i < 55; i++) {
        stl_le_p(blk + 4 * i, w[8 + i]);
    }
    for (unsigned k = 0; k < (usb4 ? 3 : 4); k++) {
        g_assert_cmpuint(blk[pos], >=, 2);
        g_assert_cmphex(blk[pos + 1], ==, type[k]);
        if (k == 2) {
            /* Intel entry flags: bit 1 = USB4 router (13.3) */
            g_assert_cmphex(blk[pos + 7] & 2, ==, usb4 ? 2 : 0);
        }
        pos += blk[pos];
    }
    for (; pos < sizeof(blk); pos++) {
        g_assert_cmphex(blk[pos], ==, 0);
    }
    memcpy(uuid, &w[1], 16);
    return w[7] & 0xff;
}

/* ---- tests ---- */

/* ICL1: PCI identity, host router identity and layout */
static void test_identity(void)
{
    T *t = t_start2(NULL, NULL, NULL);
    uint32_t v;

    g_assert_cmphex(qpci_config_readw(t->dev, PCI_VENDOR_ID), ==, 0x8086);
    g_assert_cmphex(qpci_config_readw(t->dev, PCI_DEVICE_ID), ==, 0x8a17);
    g_assert_cmphex(qpci_config_readb(t->dev, PCI_REVISION_ID), ==, 3);
    g_assert_cmphex(qpci_config_readl(t->dev, PCI_CLASS_REVISION) >> 8,
                    ==, 0x088000);
    g_assert_cmphex(rd(t, HI_CAPS), ==, 0x0000000c);
    g_assert_cmphex(rd(t, FW_STS), ==, 0x800001a1);
    /* the PCIe capability is below the VS registers */
    g_assert_cmphex(qpci_config_readb(t->dev, 0x40), ==, PCI_CAP_ID_EXP);

    /* ROUTER_CS_0 is the NHI ID (generation 3 in Linux switch.c) */
    rings_setup(t);
    g_assert_cmpuint(cfg_read(t, 0, 2, 0, 0, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x8a178086);
    g_assert_cmpuint(cfg_read(t, 0, 2, 0, 1, &v), ==, PDF_READ);
    g_assert_cmpuint((v >> 8) & 0x3f, ==, 5);
    g_assert_cmpuint((v >> 14) & 0x3f, ==, 11);
    /* ICL7: the Titan Ridge 4C layout, two Thunderbolt ports */
    g_assert_cmpuint(cfg_read(t, 0, 1, 3, 2, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x01000001);
    g_assert_cmpuint(cfg_read(t, 0, 1, 9, 2, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x01100101);
    g_assert_cmpuint(cfg_read(t, 0, 1, 6, 2, &v), ==, PDF_ERROR);
    t_stop(t);

    /* NHI1 */
    t = t_start2(",host-domain=1", NULL, NULL);
    g_assert_cmphex(qpci_config_readw(t->dev, PCI_DEVICE_ID), ==, 0x8a0d);
    rings_setup(t);
    g_assert_cmpuint(cfg_read(t, 0, 2, 0, 0, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x8a0d8086);
    t_stop(t);
}

/* ICL2: the vendor-specific PCI config registers */
static void test_vs_cap(void)
{
    T *t = t_start2(NULL, NULL, NULL);
    uint32_t v;

    /* reset: no force power, firmware not reported ready */
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_22), ==, 0);
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_9), ==, 0);
    /* host UUID dwords 0 and 1, as the link controller reports them */
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_10), ==, 0x44332211);
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_11), ==, 0x88776655);
    rings_setup(t);
    g_assert_cmpuint(cfg_read(t, 0, 2, 0, 0x102, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x44332211);
    g_assert_cmpuint(cfg_read(t, 0, 2, 0, 0x103, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x88776655);

    /* force power with DMA delay 0x22: ready; off again: not ready */
    qpci_config_writel(t->dev, VS_CAP_22, 0x22000002);
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_22), ==, 0x22000002);
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_9), ==, 0x80000000);
    qpci_config_writel(t->dev, VS_CAP_22, 0x22000000);
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_9), ==, 0);

    /* LTR: maximum read-only, programmed value stored */
    v = qpci_config_readl(t->dev, VS_CAP_16);
    g_assert_cmphex(v & 0xffff, !=, 0);
    qpci_config_writel(t->dev, VS_CAP_16, 0);
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_16), ==, v);
    qpci_config_writel(t->dev, VS_CAP_15, (v << 16) | (v & 0xffff));
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_15), ==,
                    (v << 16) | (v & 0xffff));

    /* LC mailbox: PREPARE_FOR_RESET (0x21) completes, cleared after */
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_18), ==, 0);
    qpci_config_writel(t->dev, VS_CAP_19, (0x21 << 1) | 1);
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_18) & 1, ==, 1);
    qpci_config_writel(t->dev, VS_CAP_19, 0);
    g_assert_cmphex(qpci_config_readl(t->dev, VS_CAP_18) & 1, ==, 0);
    t_stop(t);
}

/* ICL3: driver ready, and the commands the Ice Lake client never sends */
static void test_driver_ready(void)
{
    uint32_t w[64], cmd[33] = { 0 };
    T *t = t_start2(NULL, NULL, NULL);

    icm_bind(t, w);
    g_assert_cmphex(w[0] & 0xffff00ff, ==, 0x01000003);
    g_assert_cmphex(w[1], ==, ICL_INFO << 16);
    g_assert_cmphex(w[3], ==, 0x8a17);
    icm_expect_none(t);

    /* no boot ACL (no get/set_boot_acl in icm_icl_ops): error */
    cmd[0] = 0x00000018;
    icm_cmd(t, cmd, 33);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0] & 0xff, ==, 0x18);
    g_assert_cmphex((w[0] >> 8) & 1, ==, 1);
    /* get route, USB4 router operation (protocol version 2): error */
    cmd[0] = 0x0000000a;
    cmd[1] = 0x00110000;
    icm_cmd(t, cmd, 2);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0], ==, 0x0100010a);
    cmd[0] = 0x00000020;
    icm_cmd(t, cmd, 1);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0], ==, 0x01000120);
    t_stop(t);
}

/*
 * ICL4, ICL5, ICL6: a TB3 dock on port 1 and a USB4 device router on
 * port 2. Security none: the firmware tunnels both at power-on and
 * announces them approved; the host reads each router's header at the
 * route in its event while the firmware owns the fabric.
 */
static void test_devices(void)
{
    uint32_t w[64], v[5], uuid[4], uuid2[4];
    unsigned n;
    T *t = t_start2(NULL, TB3_DEV, ORICO_DEV2);

    g_assert_true(gate_opens_at(t->qts, TP_PATH));
    g_assert_true(gate_opens_at(t->qts, TP1_PATH));
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 0xb1, 1, 0x0911, uuid);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 0xa8, 3, 0x0913, uuid2);
    icm_expect_none(t);
    /* USB4 router: UID high then low from ROUTER_CS_8, ROUTER_CS_7 */
    g_assert_cmphex(uuid2[0], ==, 0x70912700);
    g_assert_cmphex(uuid2[1], ==, 0x174c608e);

    /* ICL6: ROUTER_CS_0-4 at route 1 (TB3) and route 3 (USB4) */
    g_assert_cmpuint(cfg_readn(t, 1, 2, 0, 0, 5, v), ==, PDF_READ);
    g_assert_cmphex(v[0], ==, 0x15d38086);
    g_assert_cmphex(v[2], ==, 1);
    g_assert_cmphex(v[4] >> 24, ==, 0x02);       /* TB3: not USB4 */
    g_assert_cmpuint(cfg_readn(t, 3, 2, 0, 0, 5, v), ==, PDF_READ);
    g_assert_cmphex(v[0], ==, 0x2463174c);
    g_assert_cmphex(v[2], ==, 3);                /* route low */
    g_assert_cmphex(v[3], ==, 0x80000000);
    g_assert_cmphex(v[4], ==, 0x200000fe);       /* USB4 Version 1.0 */
    /* a single-dword read of ROUTER_CS_4, as xHCI98's client does */
    g_assert_cmpuint(cfg_read(t, 3, 2, 0, 4, v), ==, PDF_READ);
    g_assert_cmphex(v[0] >> 24, ==, 0x20);
    /* no router at route 5: no answer the client could take as one */
    g_assert_cmpuint(cfg_read(t, 5, 2, 0, 4, v), !=, PDF_READ);

    /* ICL5: unplug, 3-word disconnected with the route, gate closed */
    qtest_qmp_device_del_send(t->qts, "d1");
    n = icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(n, ==, 3);
    g_assert_cmphex(w[0], ==, 0x01000004);
    g_assert_cmphex(w[2], ==, 3);
    g_assert_false(gate_open_at(t->qts, TP1_PATH));
    g_assert_true(gate_open_at(t->qts, TP_PATH));

    /* hot plug of a USB4 router while the driver is ready */
    qtest_qmp_device_add(t->qts, "usb4-device", "d1",
                         "{'bus': 'u4.0', 'port': 2, 'dialect': 'usb4', "
                         "'drive': 'disk1', 'serial': 'QTICL2'}");
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 0xa8, 3, 0x0913, uuid2);
    g_assert_true(gate_opens_at(t->qts, TP1_PATH));
    g_assert_cmpuint(cfg_read(t, 3, 2, 0, 4, v), ==, PDF_READ);
    g_assert_cmphex(v[0] >> 24, ==, 0x20);

    /* runtime suspend and resume: driver unloads, driver ready */
    rings_stop(t);
    g_assert_cmphex(mailbox(t, 0x07), ==, 0x07);
    qpci_config_writel(t->dev, VS_CAP_19, (0x21 << 1) | 1);
    qpci_config_writel(t->dev, VS_CAP_19, 0);
    qpci_config_writel(t->dev, VS_CAP_22, 0x22000000);
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 0xb1, 1, 0x0911, uuid);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 0xa8, 3, 0x0913, uuid2);
    g_assert_true(gate_open_at(t->qts, TP_PATH));
    g_assert_true(gate_open_at(t->qts, TP1_PATH));
    t_stop(t);
}

/* ICL8: security=user keeps the shared Titan Ridge approve */
static void test_security_user(void)
{
    uint32_t w[64], uuid[4], cmd[8];
    unsigned n, id;
    T *t = t_start2(",security=user", USB4_DEV, NULL);

    icm_bind(t, w);
    g_assert_cmphex(w[1], ==, (ICL_INFO | 1) << 16);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    id = check_connected(w, n, 0xa8, 1, 0x0811, uuid);
    g_assert_false(gate_open_at(t->qts, TP_PATH));
    cmd[0] = 0x00000004;
    memcpy(&cmd[1], uuid, 16);
    cmd[5] = 0;
    cmd[6] = 1;
    cmd[7] = id;
    icm_cmd(t, cmd, 8);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 8);
    g_assert_cmphex(w[0], ==, 0x01000004);
    g_assert_true(gate_open_at(t->qts, TP_PATH));
    t_stop(t);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/usb4-icm-icl/identity", test_identity);
    qtest_add_func("/usb4-icm-icl/vs-cap", test_vs_cap);
    qtest_add_func("/usb4-icm-icl/driver-ready", test_driver_ready);
    qtest_add_func("/usb4-icm-icl/devices", test_devices);
    qtest_add_func("/usb4-icm-icl/security-user", test_security_user);
    return g_test_run();
}
