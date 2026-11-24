/*
 * QTest for the tb3-titan-ridge profile of usb4-host: the Titan Ridge
 * variant of the emulated firmware connection manager (ICM)
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Same structure and helpers as usb4-icm-test.c (the Alpine Ridge
 * profile). Expected values come from docs/ICM-TITAN-RIDGE.md, which is
 * inferred from the Linux ICM client, not from a capture: these tests
 * pin the model to that description (requirements T1-T12), they do not
 * prove real Titan Ridge firmware behaves the same. The guest side is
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

/* BAR0, ICM-PROTOCOL.md 2.1 (shared by both dialects, T1) */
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
#define DMA_MISC             0x39864
#define INMAIL_DATA          0x39900
#define INMAIL_CMD           0x39904
#define OUTMAIL              0x3990c
#define FW_STS               0x39944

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

/* Driver-ready info half-word, T2: user, protocol 2, 16 ACL entries */
#define TR_INFO_USER         (1u | (2u << 4) | (16u << 7))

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
 * Two tunnel ports (4C: one per Thunderbolt port). @dev1 / @dev2 attach
 * a TB3 device router (the TS3 Plus model) to port 1 / port 2.
 */
static T *t_start2(const char *host_opts, bool dev1, bool dev2)
{
    T *t = g_new0(T, 1);
    int fd = g_file_open_tmp("usb4-icm-tr-XXXXXX", &t->img, NULL);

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
                         "tunnel-port=tp0,tunnel-port2=tp1,"
                         "profile=tb3-titan-ridge%s %s %s",
                         t->img, host_opts ? host_opts : "",
                         dev1 ? "-device usb4-device,id=d0,bus=u4.0,port=1,"
                                "dialect=tb3,drive=disk0,serial=QTTR" : "",
                         dev2 ? "-device usb4-device,id=d1,bus=u4.0,port=2,"
                                "dialect=tb3,drive=disk1,serial=QTTR2" : "");
    pc_alloc_init(&t->alloc, t->qts, ALLOC_NO_FLAGS);
    t->bus = qpci_new_pc(t->qts, &t->alloc);
    t->dev = qpci_device_find(t->bus, DEVFN);
    g_assert(t->dev);
    qpci_device_enable(t->dev);
    t->bar = qpci_iomap(t->dev, 0, NULL);
    return t;
}

static T *t_start(const char *host_opts, bool with_device)
{
    return t_start2(host_opts, with_device, false);
}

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

/* Bind sequence (ICM-PROTOCOL.md 6.1, shared, T1) to the response. */
static void icm_bind(T *t, uint32_t *resp)
{
    uint32_t dr = 0x00000003;

    g_assert_cmphex(rd(t, FW_STS) & 0x80000001, ==, 0x80000001);
    g_assert_cmphex((rd(t, OUTMAIL) >> 8) & 0xf, ==, 3);
    rings_setup(t);
    g_assert_cmphex(mailbox(t, 0x23), ==, 0x23);
    icm_cmd(t, &dr, 1);
    /* T2: four words */
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, resp), ==, 4);
}

/*
 * Config read (Spec 6.4 / ICM-PROTOCOL.md 5): @cs 1 adapter, 2 router.
 * Returns the PDF of the answer; the first data dword in *@v.
 */
static unsigned cfg_read(T *t, uint64_t route, unsigned cs, unsigned adp,
                         unsigned off, uint32_t *v)
{
    uint32_t f[3], w[64];
    unsigned pdf, n = 0;

    f[0] = route >> 32;
    f[1] = (uint32_t)route;
    f[2] = off | (1u << 13) | (adp << 19) | (cs << 25);
    tx_frame(t, PDF_READ, f, 3);
    pdf = icm_recv(t, w, &n);
    if (pdf == PDF_READ) {
        g_assert_cmpuint(n, ==, 4);
        *v = w[3];
    }
    return pdf;
}

/* ---- PCI and fabric helpers ---- */

static char *endpoint_state(QTestState *qts, const char *path)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': 'endpoint'}}", path);
    char *s = g_strdup(qdict_get_str(rsp, "return"));

    qobject_unref(rsp);
    return s;
}

static bool gate_open_at(QTestState *qts, const char *path)
{
    g_autofree char *st = endpoint_state(qts, path);

    return strstr(st, "gate=open") != NULL;
}

static bool gate_open(QTestState *qts)
{
    return gate_open_at(qts, TP_PATH);
}

static bool gate_opens(QTestState *qts)
{
    for (int i = 0; i < 50; i++) {
        if (gate_open(qts)) {
            return true;
        }
        qtest_clock_step(qts, 100 * 1000 * 1000);
    }
    return false;
}

/*
 * T4: check a 63-word device-connected event and return its connection
 * id. @route is the expected route string, @info the link info without
 * the boot bit (checked by the caller).
 */
static unsigned check_connected(const uint32_t *w, unsigned n,
                                uint64_t route, uint16_t info,
                                uint32_t *uuid)
{
    uint8_t blk[55 * 4];
    unsigned pos = 0;

    g_assert_cmpuint(n, ==, 63);
    g_assert_cmphex(w[0], ==, 0x0100b103);
    g_assert_cmphex(w[3], ==, 0xffffffff);
    g_assert_cmphex(w[4], ==, 0xffffffff);
    g_assert_cmphex(w[5], ==, (uint32_t)(route >> 32));
    g_assert_cmphex(w[6], ==, (uint32_t)route);
    /* connection id 7:0, reserved 15:8, link info 31:16 */
    g_assert_cmphex(w[7] & 0xff00, ==, 0);
    g_assert_cmphex((w[7] >> 16) & ~0x400u, ==, info);
    /* name block from word 8: vendor, model, Intel entry, 0x12, zeros */
    for (unsigned i = 0; i < 55; i++) {
        stl_le_p(blk + 4 * i, w[8 + i]);
    }
    for (unsigned k = 0; k < 4; k++) {
        static const uint8_t type[] = { 0x01, 0x02, 0x10, 0x12 };

        g_assert_cmpuint(blk[pos], >=, 2);
        g_assert_cmphex(blk[pos + 1], ==, type[k]);
        if (k < 2) {
            g_assert_cmpuint(blk[pos + blk[pos] - 1], ==, 0);
        }
        pos += blk[pos];
    }
    for (; pos < sizeof(blk); pos++) {
        g_assert_cmphex(blk[pos], ==, 0);
    }
    memcpy(uuid, &w[1], 16);
    return w[7] & 0xff;
}

/* T6: approve request, 8 words */
static void approve(T *t, const uint32_t *uuid, uint64_t route, unsigned id,
                    uint32_t *w)
{
    uint32_t cmd[8];

    cmd[0] = 0x00000004;
    memcpy(&cmd[1], uuid, 16);
    cmd[5] = route >> 32;
    cmd[6] = (uint32_t)route;
    cmd[7] = id & 0xff;
    icm_cmd(t, cmd, 8);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 8);
    g_assert_cmpmem(&w[1], 28, &cmd[1], 28);
}

/* ---- tests ---- */

/* T1: PCI identity and the shared BAR0 reset state */
static void test_identity(void)
{
    T *t = t_start(NULL, false);
    uint32_t v;

    g_assert_cmphex(qpci_config_readw(t->dev, PCI_VENDOR_ID), ==, 0x8086);
    g_assert_cmphex(qpci_config_readw(t->dev, PCI_DEVICE_ID), ==, 0x15eb);
    g_assert_cmphex(qpci_config_readb(t->dev, PCI_REVISION_ID), ==, 6);
    g_assert_cmphex(qpci_config_readl(t->dev, PCI_CLASS_REVISION) >> 8,
                    ==, 0x088000);
    g_assert_cmphex(qpci_config_readb(t->dev, PCI_INTERRUPT_PIN), ==, 1);
    g_assert_cmphex(rd(t, HI_CAPS), ==, 0x0000000c);
    g_assert_cmphex(rd(t, FW_STS), ==, 0x800001a1);
    /* shared power-on values (T1; ICM-PROTOCOL.md 13.5 for AR) */
    g_assert_cmphex(rd(t, OUTMAIL), ==, 0x800003f0);
    g_assert_cmphex(rd(t, DMA_MISC), ==, 0x01000012);
    g_assert_cmphex(mailbox(t, 0x23), ==, 0x23);
    g_assert_cmphex(mailbox(t, 0x07), ==, 0x07);
    g_assert_cmphex(mailbox(t, 0x42), ==, 0x40000042);

    /* T8: host router 8086:15ea, upstream adapter 5, highest 11 */
    rings_setup(t);
    g_assert_cmpuint(cfg_read(t, 0, 2, 0, 0, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x15ea8086);
    g_assert_cmpuint(cfg_read(t, 0, 2, 0, 1, &v), ==, PDF_READ);
    g_assert_cmpuint((v >> 8) & 0x3f, ==, 5);
    g_assert_cmpuint((v >> 14) & 0x3f, ==, 11);
    t_stop(t);

    /* 2C: ports=1 */
    t = t_start(",ports=1", false);
    g_assert_cmphex(qpci_config_readw(t->dev, PCI_DEVICE_ID), ==, 0x15e8);
    rings_setup(t);
    g_assert_cmpuint(cfg_read(t, 0, 2, 0, 0, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x15e78086);
    t_stop(t);
}

/* T8: adapter layout of the 4C and 2C host routers */
static void test_adapters(void)
{
    static const struct {
        unsigned adp;
        uint32_t type4c, type2c;    /* port dword 2, 0 = absent */
    } exp[] = {
        { 1, 0x01000001, 0x01000001 },
        { 2, 0x01000001, 0x01000001 },
        { 3, 0x01000001, 0 },
        { 4, 0x01000001, 0 },
        { 6, 0, 0 },
        { 7, 0, 0 },
        { 8, 0x01100101, 0x01100101 },
        { 9, 0x01100101, 0 },
        { 10, 0x010e0101, 0x010e0101 },
        { 11, 0x010e0101, 0 },
    };

    for (int c = 0; c < 2; c++) {
        T *t = t_start(c ? ",ports=1" : NULL, false);
        uint32_t v;

        rings_setup(t);
        for (unsigned i = 0; i < ARRAY_SIZE(exp); i++) {
            uint32_t want = c ? exp[i].type2c : exp[i].type4c;
            unsigned pdf = cfg_read(t, 0, 1, exp[i].adp, 2, &v);

            if (want) {
                g_assert_cmpuint(pdf, ==, PDF_READ);
                g_assert_cmphex(v, ==, want);
            } else {
                /* not implemented: error packet (ICM-PROTOCOL.md 5) */
                g_assert_cmpuint(pdf, ==, PDF_ERROR);
            }
        }
        /*
         * NHI adapter 5: present but not NHI-typed without the DMA port
         * (ARCHITECTURE.md 4.2 deviation, shared with Alpine Ridge).
         */
        g_assert_cmpuint(cfg_read(t, 0, 1, 5, 2, &v), ==, PDF_READ);
        g_assert_cmphex(v & 0xffffff, ==, 0);
        t_stop(t);
    }
}

/* T2, T7, R15: driver ready and unsupported commands */
static void test_driver_ready(void)
{
    uint32_t w[64], cmd[2];
    T *t = t_start(NULL, false);

    icm_bind(t, w);
    g_assert_cmphex(w[0], ==, 0x0100a203);
    g_assert_cmphex(w[1], ==, TR_INFO_USER << 16);
    g_assert_cmphex(w[2], ==, 0x00500000);
    g_assert_cmphex(w[3], ==, 0x15eb);
    icm_expect_none(t);

    /* T7: no get route on Titan Ridge */
    cmd[0] = 0x0000000a;
    cmd[1] = 0x00110000;
    icm_cmd(t, cmd, 2);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0], ==, 0x0100010a);
    /* topology query, USB4 router operation: error */
    cmd[0] = 0x00000001;
    icm_cmd(t, cmd, 1);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0], ==, 0x01000101);
    cmd[0] = 0x00000020;
    icm_cmd(t, cmd, 1);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0], ==, 0x01000120);
    t_stop(t);

    t = t_start(",rtd3=on,security=none,ports=1", false);
    icm_bind(t, w);
    g_assert_cmphex(w[0], ==, 0x0100e203);
    g_assert_cmphex(w[1], ==, (TR_INFO_USER & ~7u) << 16);
    g_assert_cmphex(w[3], ==, 0x15e8);
    t_stop(t);
}

/* T9: boot ACL, Alpine Ridge format */
static void test_boot_acl(void)
{
    uint32_t w[64], cmd[33] = { 0x00000018 };
    T *t = t_start(NULL, false);

    icm_bind(t, w);
    icm_cmd(t, cmd, 33);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 33);
    g_assert_cmphex(w[0], ==, 0x01000018);
    g_assert_cmphex(w[1], ==, 0xffffffff);
    cmd[0] = 0x00008018;
    for (int i = 1; i < 33; i++) {
        cmd[i] = 0xffffffff;
    }
    cmd[1] = 0xa0211100;
    cmd[2] = 0x003d0efc;
    icm_cmd(t, cmd, 33);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0], ==, 0x01008018);
    cmd[0] = 0x00000018;
    icm_cmd(t, cmd, 33);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[1], ==, 0xa0211100);
    g_assert_cmphex(w[2], ==, 0x003d0efc);
    t_stop(t);
}

/* T3-T6, R10, R22: a device on port 1 at security level user */
static void test_device_user(void)
{
    uint32_t w[64], uuid[4], v;
    unsigned n, id, id2;
    T *t = t_start(NULL, true);

    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    id = check_connected(w, n, 1, 0x0811, uuid);
    icm_expect_none(t);
    g_assert_false(gate_open(t->qts));

    /* the client reads the router at the event's route, no get route */
    g_assert_cmpuint(cfg_read(t, 1, 2, 0, 0, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x15d38086);

    /* T6: wrong route or stale id fails, nothing changes */
    approve(t, uuid, 3, id, w);
    g_assert_cmphex(w[0], ==, 0x01000104);
    approve(t, uuid, 1, id + 1, w);
    g_assert_cmphex(w[0], ==, 0x01000104);
    g_assert_false(gate_open(t->qts));

    /* approve brings the tunnel up before the response */
    approve(t, uuid, 1, id, w);
    g_assert_cmphex(w[0], ==, 0x01000004);
    g_assert_true(gate_open(t->qts));
    approve(t, uuid, 1, id, w);
    g_assert_cmphex(w[0], ==, 0x01000004);

    /* driver unloads, rebind re-announces approved, tunnel kept */
    rings_stop(t);
    g_assert_cmphex(mailbox(t, 0x07), ==, 0x07);
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    id2 = check_connected(w, n, 1, 0x0911, uuid);
    g_assert_cmpuint(id2, !=, id);
    g_assert_true(gate_open(t->qts));

    /* mailbox 0x06 closes the gate synchronously (R3, R22) */
    g_assert_cmphex(mailbox(t, 0x06), ==, 0x06);
    g_assert_false(gate_open(t->qts));

    /* T5: device disconnected carries the route string */
    qtest_qmp_device_del_send(t->qts, "d0");
    n = icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(n, ==, 3);
    g_assert_cmphex(w[0], ==, 0x01000004);
    g_assert_cmphex(w[1], ==, 0);
    g_assert_cmphex(w[2], ==, 1);
    t_stop(t);
}

/* T8, T4: the second Thunderbolt port of a 4C controller */
static void test_port2(void)
{
    uint32_t w[64], uuid[4], uuid2[4], v;
    unsigned n, id, id2;
    T *t = t_start2(NULL, true, true);

    icm_bind(t, w);
    /* R12: announced in adapter order: port A (route 1), port B (3) */
    n = icm_expect(t, PDF_ICM_EVENT, w);
    id = check_connected(w, n, 1, 0x0811, uuid);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    id2 = check_connected(w, n, 3, 0x0813, uuid2);
    g_assert_cmpuint(id, !=, id2);
    g_assert_cmpint(memcmp(uuid, uuid2, 16), !=, 0);
    icm_expect_none(t);

    g_assert_cmpuint(cfg_read(t, 3, 2, 0, 0, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x15d38086);
    g_assert_cmpuint(cfg_read(t, 3, 2, 0, 2, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 3);                    /* route low */

    /* approving port B tunnels through PCIe Down 9 to the second port */
    approve(t, uuid2, 3, id2, w);
    g_assert_cmphex(w[0], ==, 0x01000004);
    g_assert_true(gate_open_at(t->qts, TP1_PATH));
    g_assert_false(gate_open_at(t->qts, TP_PATH));
    g_assert_cmpuint(cfg_read(t, 0, 1, 9, 0x39, &v), ==, PDF_READ);
    g_assert_cmphex(v & 0x80000000, ==, 0x80000000);
    g_assert_cmpuint(cfg_read(t, 0, 1, 8, 0x39, &v), ==, PDF_READ);
    g_assert_cmphex(v & 0x80000000, ==, 0);

    qtest_qmp_device_del_send(t->qts, "d1");
    n = icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(n, ==, 3);
    g_assert_cmphex(w[2], ==, 3);
    g_assert_false(gate_open_at(t->qts, TP1_PATH));
    t_stop(t);
}

/* R22 under security none, T4 approved bit */
static void test_device_none(void)
{
    uint32_t w[64], uuid[4];
    unsigned n;
    T *t = t_start(",security=none", true);

    g_assert_true(gate_opens(t->qts));
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 1, 0x0911, uuid);

    /* hot plug while the driver is ready: announced approved */
    qtest_qmp_device_del_send(t->qts, "d0");
    icm_expect(t, PDF_ICM_EVENT, w);
    qtest_qmp_device_add(t->qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'tb3', "
                         "'drive': 'disk0', 'serial': 'QTTR'}");
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 1, 0x0911, uuid);
    g_assert_true(gate_opens(t->qts));
    t_stop(t);
}

/*
 * T10: pre-boot approval at power-on (R25): every attached device, with
 * the boot bit (ICM-PROTOCOL.md 13.2); preboot-acl-only=on for boot-ACL
 * devices only, the boot bit still set on the others.
 */
static void test_preboot(void)
{
    uint32_t w[64], uuid[4];
    uint8_t b[8];
    g_autofree char *opts = NULL;
    unsigned n;
    T *t = t_start(",preboot=on", true);

    g_assert_true(gate_opens(t->qts));
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 1, 0x0911, uuid);
    g_assert_cmphex(w[7] >> 16, ==, 0x0d11);      /* approved + boot */
    t_stop(t);

    t = t_start(",preboot=on,preboot-acl-only=on", true);
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 1, 0x0811, uuid);
    g_assert_cmphex(w[7] >> 16, ==, 0x0c11);      /* boot, not approved */
    t_stop(t);

    stl_le_p(b, uuid[0]);
    stl_le_p(b + 4, uuid[1]);
    opts = g_strdup_printf(",preboot=on,preboot-acl-only=on,boot-acl="
                           "%02x%02x%02x%02x-%02x%02x-%02x%02x-ffff-"
                           "ffffffffffff",
                           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    t = t_start(opts, true);
    g_assert_true(gate_opens(t->qts));
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 1, 0x0911, uuid);
    g_assert_cmphex(w[7] >> 16, ==, 0x0d11);      /* approved + boot */
    t_stop(t);
}

/*
 * Send one full-size Titan Ridge request (ICM-TITAN-RIDGE.md 3.6, 3.7)
 * and check the R15 error frame: the request words echoed, the error
 * flag set, packet index 0 and count 1, nothing else on the ring.
 */
static void unsupported_full(T *t, const uint32_t *cmd, unsigned n)
{
    uint32_t w[64];

    icm_cmd(t, cmd, n);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, n);
    g_assert_cmphex(w[0], ==, 0x01000100 | (cmd[0] & 0xff));
    g_assert_cmpmem(&w[1], 4 * (n - 1), &cmd[1], 4 * (n - 1));
    icm_expect_none(t);
}

/*
 * T7, R15: challenge (0x05) and add key (0x06) addressed to the attached
 * device, approve XDomain (0x10) and disconnect XDomain (0x11) at its
 * route, each with its full Titan Ridge length.
 */
static void send_unsupported(T *t, const uint32_t *uuid, unsigned id)
{
    uint32_t cmd[16];

    /* 0x05 challenge: UUID, route, id, 8 challenge words (16 words) */
    cmd[0] = 0x00000005;
    memcpy(&cmd[1], uuid, 16);
    cmd[5] = 0;
    cmd[6] = 1;
    cmd[7] = id;
    for (unsigned i = 8; i < 16; i++) {
        cmd[i] = 0x5a5a0000 | i;
    }
    unsupported_full(t, cmd, 16);
    /* 0x06 add key: same addressing, 8 key words (16 words) */
    cmd[0] = 0x00000006;
    for (unsigned i = 8; i < 16; i++) {
        cmd[i] = 0xa5a50000 | i;
    }
    unsupported_full(t, cmd, 16);
    /* 0x10 approve XDomain: route, remote UUID, paths and rings (9) */
    cmd[0] = 0x00000010;
    cmd[1] = 0;
    cmd[2] = 1;
    memcpy(&cmd[3], uuid, 16);
    cmd[7] = 0x00010008;
    cmd[8] = 0x00010008;
    unsupported_full(t, cmd, 9);
    /* 0x11 disconnect XDomain: stage, route, remote UUID (8 words) */
    cmd[0] = 0x00000011;
    cmd[1] = 1;
    cmd[2] = 0;
    cmd[3] = 1;
    memcpy(&cmd[4], uuid, 16);
    unsupported_full(t, cmd, 8);
}

/*
 * The refused requests change no tunnel or approval state, before and
 * after the approve.
 */
static void test_unsupported_full(void)
{
    uint32_t w[64], uuid[4], v;
    unsigned n, id;
    T *t = t_start(NULL, true);

    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    id = check_connected(w, n, 1, 0x0811, uuid);

    /* unapproved: refused, the tunnel stays down */
    send_unsupported(t, uuid, id);
    g_assert_false(gate_open(t->qts));
    g_assert_cmpuint(cfg_read(t, 0, 1, 8, 0x39, &v), ==, PDF_READ);
    g_assert_cmphex(v & 0x80000000, ==, 0);

    /* approved: refused, the tunnel stays up */
    approve(t, uuid, 1, id, w);
    g_assert_cmphex(w[0], ==, 0x01000004);
    g_assert_true(gate_open(t->qts));
    send_unsupported(t, uuid, id);
    g_assert_true(gate_open(t->qts));
    g_assert_cmpuint(cfg_read(t, 0, 1, 8, 0x39, &v), ==, PDF_READ);
    g_assert_cmphex(v & 0x80000000, ==, 0x80000000);
    g_assert_cmpuint(cfg_read(t, 1, 2, 0, 0, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x15d38086);

    /* the firmware still has it approved: a rebind announces it so */
    rings_stop(t);
    g_assert_cmphex(mailbox(t, 0x07), ==, 0x07);
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(check_connected(w, n, 1, 0x0911, uuid), !=, id);
    icm_expect_none(t);
    t_stop(t);
}

/* T9: write the boot ACL with the first two words of each UUID given. */
static void acl_write(T *t, const uint32_t *const *uuids, unsigned n)
{
    uint32_t w[64], cmd[33];

    cmd[0] = 0x00008018;
    for (unsigned i = 1; i < 33; i++) {
        cmd[i] = 0xffffffff;
    }
    for (unsigned i = 0; i < n; i++) {
        cmd[1 + 2 * i] = uuids[i][0];
        cmd[2 + 2 * i] = uuids[i][1];
    }
    icm_cmd(t, cmd, 33);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 33);
    g_assert_cmphex(w[0], ==, 0x01008018);
}

/*
 * Machine reset, then bind again and check both announcements: route
 * string, UUID, and link info with the approved and boot flags.
 */
static void reset_and_rebind(T *t, uint16_t info_a, uint16_t info_b,
                             const uint32_t *uuid_a, const uint32_t *uuid_b)
{
    uint32_t w[64], uuid[4];
    unsigned n;

    qtest_qmp_assert_success(t->qts, "{'execute': 'system_reset'}");
    qtest_qmp_eventwait(t->qts, "RESET");
    /* the reset cleared the NHI's command register and BAR0 */
    qpci_device_enable(t->dev);
    t->bar = qpci_iomap(t->dev, 0, NULL);
    icm_bind(t, w);
    /* R12: adapter order, port A (route 1) before port B (route 3) */
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 1, info_a & ~0x400u, uuid);
    g_assert_cmphex(w[7] >> 16, ==, info_a);
    g_assert_cmpmem(uuid, 16, uuid_a, 16);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 3, info_b & ~0x400u, uuid);
    g_assert_cmphex(w[7] >> 16, ==, info_b);
    g_assert_cmpmem(uuid, 16, uuid_b, 16);
    icm_expect_none(t);
}

/*
 * T9, T10 (R25, R26) on a 4C: a boot ACL written by the guest survives
 * machine reset and decides, per port, which device the firmware
 * approves at the next power-on, with the boot flag; the other port's
 * tunnel stays down.
 */
static void test_reset_two_ports(void)
{
    uint32_t w[64], uuid_a[4], uuid_b[4];
    const uint32_t *only_b[] = { uuid_b };
    const uint32_t *both[] = { uuid_a, uuid_b };
    unsigned n;
    T *t = t_start2(",preboot=on,preboot-acl-only=on", true, true);

    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 1, 0x0811, uuid_a);
    g_assert_cmphex(w[7] >> 16, ==, 0x0c11);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, 3, 0x0813, uuid_b);
    g_assert_cmphex(w[7] >> 16, ==, 0x0c13);
    g_assert_false(gate_open_at(t->qts, TP_PATH));
    g_assert_false(gate_open_at(t->qts, TP1_PATH));

    /* only port B's device in the ACL */
    acl_write(t, only_b, 1);
    reset_and_rebind(t, 0x0c11, 0x0d13, uuid_a, uuid_b);
    g_assert_true(gate_open_at(t->qts, TP1_PATH));
    g_assert_false(gate_open_at(t->qts, TP_PATH));

    /* both devices: both pre-boot approved after the next reset */
    acl_write(t, both, 2);
    reset_and_rebind(t, 0x0d11, 0x0d13, uuid_a, uuid_b);
    g_assert_true(gate_open_at(t->qts, TP_PATH));
    g_assert_true(gate_open_at(t->qts, TP1_PATH));

    /* the ACL itself survived both resets (R26) */
    memset(w, 0, sizeof(w));
    w[0] = 0x00000018;
    icm_cmd(t, w, 33);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 33);
    g_assert_cmphex(w[1], ==, uuid_a[0]);
    g_assert_cmphex(w[2], ==, uuid_a[1]);
    g_assert_cmphex(w[3], ==, uuid_b[0]);
    g_assert_cmphex(w[4], ==, uuid_b[1]);
    g_assert_cmphex(w[5], ==, 0xffffffff);
    t_stop(t);
}

/* T11: the Titan Ridge switch and xHCI identities */
static void test_switch_ids(void)
{
    QGuestAllocator alloc;
    QTestState *qts = qtest_init("-machine pc "
                                 "-device usb4-tr-pci-bridge,bus=pci.0,"
                                 "addr=0x5,chassis_nr=1,shpc=off,msi=off "
                                 "-device usb4-tr-tunnel-bridge,bus=pci.0,"
                                 "addr=0x6,chassis_nr=2,msi=off "
                                 "-device usb4-tr-xhci,bus=pci.0,addr=0x7,"
                                 "msi=off,msix=off");
    QPCIBus *bus;
    const struct {
        int slot;
        uint16_t id;
    } exp[] = { { 5, 0x15ea }, { 6, 0x15ea }, { 7, 0x15ec } };

    pc_alloc_init(&alloc, qts, ALLOC_NO_FLAGS);
    bus = qpci_new_pc(qts, &alloc);
    for (int i = 0; i < ARRAY_SIZE(exp); i++) {
        QPCIDevice *d = qpci_device_find(bus, QPCI_DEVFN(exp[i].slot, 0));

        g_assert(d);
        g_assert_cmphex(qpci_config_readw(d, PCI_VENDOR_ID), ==, 0x8086);
        g_assert_cmphex(qpci_config_readw(d, PCI_DEVICE_ID), ==, exp[i].id);
        g_assert_cmphex(qpci_config_readb(d, PCI_REVISION_ID), ==, 6);
        g_assert_cmphex(qpci_config_readb(d, PCI_INTERRUPT_PIN), ==, 1);
        g_free(d);
    }
    qpci_free_pc(bus);
    alloc_destroy(&alloc);
    qtest_quit(qts);
}

/* ---- T12: controller power with BIOS Assist, Titan Ridge switch ---- */

#define RP_DEVFN            QPCI_DEVFN(0x1c, 0)

static uint32_t cfg_rd(QTestState *qts, int bus, int devfn, int off)
{
    qtest_outl(qts, 0xcf8, 0x80000000 | (bus << 16) | (devfn << 8) | off);
    return qtest_inl(qts, 0xcfc);
}

static void cfg_wr(QTestState *qts, int bus, int devfn, int off, uint32_t v)
{
    qtest_outl(qts, 0xcf8, 0x80000000 | (bus << 16) | (devfn << 8) | off);
    qtest_outl(qts, 0xcfc, v);
}

static bool usp_visible(QTestState *qts)
{
    uint32_t id = cfg_rd(qts, 1, 0, 0);

    g_assert(id == 0x15ea8086 || id == 0xffffffff);
    return id == 0x15ea8086;
}

static void test_power(void)
{
    QTestState *qts = qtest_init(
        "-machine q35 -global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
        "support=off -drive if=none,id=disk0,file=null-co://,format=raw "
        "-device usb4-tunnel-port,id=tbrp,bus=pcie.0,addr=1c.0,chassis=1,"
        "usb4-dvsec=off "
        "-device usb4-tr-usp,id=tbusp,bus=tbrp "
        "-device usb4-tr-dsp,id=tbd0,bus=tbusp,addr=0.0,chassis=2,slot=0 "
        "-device usb4-tr-tunnel-dsp,id=tp0,bus=tbusp,addr=1.0,chassis=3,"
        "slot=1 "
        "-device usb4-tr-dsp,id=tbd2,bus=tbusp,addr=2.0,chassis=4,slot=2 "
        "-device usb4-tr-tunnel-dsp,id=tp1,bus=tbusp,addr=4.0,chassis=5,"
        "slot=4 "
        "-device usb4-host,id=u4,bus=tbd0,tunnel-port=tp0,tunnel-port2=tp1,"
        "profile=tb3-titan-ridge,bios-assist=on");

    cfg_wr(qts, 0, RP_DEVFN, 0x18, 0x00060100);
    /* Assist on, nothing attached: the controller is absent */
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_false(usp_visible(qts));
    /* a device on port B powers it up */
    qtest_qmp_device_add(qts, "usb4-device", "d1",
                         "{'bus': 'u4.0', 'port': 2, 'dialect': 'tb3', "
                         "'drive': 'disk0'}");
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_true(usp_visible(qts));
    /* and its removal powers it down after the delay */
    qtest_qmp_device_del_send(qts, "d1");
    qtest_clock_step(qts, 40 * 1000 * 1000 * 1000LL);
    g_assert_false(usp_visible(qts));
    qtest_quit(qts);
}

/*
 * The BIOS Assist machine with the Titan Ridge switch: the NHI at 3:0.0
 * behind the root port, upstream port and DSP 2:0.0. @devices are the
 * usb4-device options present at power-on (drives disk0 and disk1).
 */
static T *t_start_assist(const char *devices)
{
    T *t = g_new0(T, 1);
    const uint32_t win = 0xe0f0e000;

    t->qts = qtest_initf(
        "-machine q35 -global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
        "support=off -drive if=none,id=disk0,file=null-co://,format=raw "
        "-drive if=none,id=disk1,file=null-co://,format=raw "
        "-device usb4-tunnel-port,id=tbrp,bus=pcie.0,addr=1c.0,chassis=1,"
        "usb4-dvsec=off "
        "-device usb4-tr-usp,id=tbusp,bus=tbrp "
        "-device usb4-tr-dsp,id=tbd0,bus=tbusp,addr=0.0,chassis=2,slot=0 "
        "-device usb4-tr-tunnel-dsp,id=tp0,bus=tbusp,addr=1.0,chassis=3,"
        "slot=1 "
        "-device usb4-tr-dsp,id=tbd2,bus=tbusp,addr=2.0,chassis=4,slot=2 "
        "-device usb4-tr-tunnel-dsp,id=tp1,bus=tbusp,addr=4.0,chassis=5,"
        "slot=4 "
        "-device usb4-host,id=u4,bus=tbd0,tunnel-port=tp0,tunnel-port2=tp1,"
        "profile=tb3-titan-ridge,bios-assist=on %s", devices);
    cfg_wr(t->qts, 0, RP_DEVFN, 0x18, 0x00060100);
    cfg_wr(t->qts, 0, RP_DEVFN, 0x20, win);
    cfg_wr(t->qts, 0, RP_DEVFN, 0x04, 0x6);
    cfg_wr(t->qts, 1, 0, 0x18, 0x00060201);
    cfg_wr(t->qts, 1, 0, 0x20, win);
    cfg_wr(t->qts, 1, 0, 0x04, 0x6);
    cfg_wr(t->qts, 2, 0, 0x18, 0x00030302);
    cfg_wr(t->qts, 2, 0, 0x20, win);
    cfg_wr(t->qts, 2, 0, 0x04, 0x6);
    pc_alloc_init(&t->alloc, t->qts, ALLOC_NO_FLAGS);
    t->bus = qpci_new_pc(t->qts, &t->alloc);
    t->dev = qpci_device_find(t->bus, 3 << 8);      /* bus 3, 0.0 */
    g_assert(t->dev);
    g_assert_cmphex(qpci_config_readw(t->dev, PCI_DEVICE_ID), ==, 0x15eb);
    qpci_device_enable(t->dev);
    t->bar = qpci_iomap(t->dev, 0, NULL);
    return t;
}

/* Boot-ACL read (T3): answered with 33 words, or not at all. */
static bool acl_read_answered(T *t)
{
    uint32_t w[64], cmd[33] = { 0x00000018 };
    unsigned n = 0, pdf;

    icm_cmd(t, cmd, 33);
    pdf = icm_recv(t, w, &n);
    if (!pdf) {
        return false;
    }
    g_assert_cmpuint(pdf, ==, PDF_ICM_RESP);
    g_assert_cmpuint(n, ==, 33);
    return true;
}

/*
 * R32 with the Titan Ridge switch (shared power model, inferred for
 * Titan Ridge, ICM-TITAN-RIDGE.md 5): a device on port B at power-on.
 * After the last unplug the firmware leaves commands unanswered until
 * the controller powers off.
 */
static void test_assist_silence(void)
{
    uint32_t w[64];
    T *t = t_start_assist("-device usb4-device,id=d1,bus=u4.0,port=2,"
                          "dialect=tb3,drive=disk0");

    icm_bind(t, w);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, w), ==, 63);
    g_assert_true(acl_read_answered(t));

    /* T5: the disconnect event, then silence */
    qtest_qmp_device_del_send(t->qts, "d1");
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, w), ==, 3);
    g_assert_cmphex(w[2], ==, 3);
    g_assert_false(acl_read_answered(t));
    qtest_clock_step(t->qts, 10 * 1000 * 1000 * 1000LL);
    icm_expect_none(t);
    g_assert_true(usp_visible(t->qts));
    qtest_clock_step(t->qts, 30 * 1000 * 1000 * 1000LL);
    g_assert_false(usp_visible(t->qts));
    t_stop(t);
}

/*
 * R32 is about the last device: with devices on both ports, losing one
 * of them keeps the controller powered and the firmware answering
 * (the power model of ICM-PROTOCOL.md R27 counts every port). Only
 * when the second one leaves does the silence start.
 */
static void test_assist_silence_two_ports(void)
{
    uint32_t w[64];
    T *t = t_start_assist("-device usb4-device,id=d0,bus=u4.0,port=1,"
                          "dialect=tb3,drive=disk0,serial=QTTR "
                          "-device usb4-device,id=d1,bus=u4.0,port=2,"
                          "dialect=tb3,drive=disk1,serial=QTTR2");

    icm_bind(t, w);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, w), ==, 63);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, w), ==, 63);
    icm_expect_none(t);
    g_assert_true(acl_read_answered(t));

    /* port B loses its device: event, and the firmware still answers */
    qtest_qmp_device_del_send(t->qts, "d1");
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, w), ==, 3);
    g_assert_cmphex(w[2], ==, 3);
    g_assert_true(acl_read_answered(t));
    /* no power-off either, well past the delay */
    qtest_clock_step(t->qts, 40 * 1000 * 1000 * 1000LL);
    g_assert_true(usp_visible(t->qts));
    g_assert_true(acl_read_answered(t));

    /* port A's device was the last one: now silent, then powered off */
    qtest_qmp_device_del_send(t->qts, "d0");
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, w), ==, 3);
    g_assert_cmphex(w[2], ==, 1);
    g_assert_false(acl_read_answered(t));
    g_assert_true(usp_visible(t->qts));
    qtest_clock_step(t->qts, 40 * 1000 * 1000 * 1000LL);
    g_assert_false(usp_visible(t->qts));
    t_stop(t);
}

/*
 * A USB4 device router (the ORICO's ASM2464 model) behind Titan Ridge,
 * as ICM-PROTOCOL.md 13.3 observed it behind Alpine Ridge (shared,
 * inferred for Titan Ridge): announced with the USB4 flags, and its
 * router header, USB4 Version included, readable at the event's route
 * by a host Read Request while the firmware owns the fabric.
 */
static void test_usb4_device(void)
{
    uint32_t w[64], v;
    unsigned n;
    T *t = t_start(NULL, false);

    icm_bind(t, w);
    icm_expect_none(t);
    qtest_qmp_device_add(t->qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'usb4', "
                         "'device-model': 'asm2464', 'drive': 'disk0', "
                         "'serial': 'QTTR'}");
    n = icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(n, ==, 63);
    g_assert_cmphex(w[0], ==, 0x0100a803);
    g_assert_cmphex(w[1], ==, 0x70912700);
    g_assert_cmphex(w[2], ==, 0x174c608e);
    g_assert_cmphex(w[6], ==, 1);
    g_assert_cmphex(w[7] >> 16, ==, 0x0811);
    g_assert_cmpuint(cfg_read(t, 1, 2, 0, 0, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x2463174c);
    g_assert_cmpuint(cfg_read(t, 1, 2, 0, 4, &v), ==, PDF_READ);
    g_assert_cmphex(v, ==, 0x200000fe);
    g_assert_false(gate_open(t->qts));
    t_stop(t);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/usb4-icm-tr/identity", test_identity);
    qtest_add_func("/usb4-icm-tr/adapters", test_adapters);
    qtest_add_func("/usb4-icm-tr/switch-ids", test_switch_ids);
    qtest_add_func("/usb4-icm-tr/driver-ready", test_driver_ready);
    qtest_add_func("/usb4-icm-tr/boot-acl", test_boot_acl);
    qtest_add_func("/usb4-icm-tr/device-user", test_device_user);
    qtest_add_func("/usb4-icm-tr/port2", test_port2);
    qtest_add_func("/usb4-icm-tr/device-none", test_device_none);
    qtest_add_func("/usb4-icm-tr/usb4-device", test_usb4_device);
    qtest_add_func("/usb4-icm-tr/preboot", test_preboot);
    qtest_add_func("/usb4-icm-tr/power", test_power);
    qtest_add_func("/usb4-icm-tr/unsupported-full", test_unsupported_full);
    qtest_add_func("/usb4-icm-tr/reset-two-ports", test_reset_two_ports);
    qtest_add_func("/usb4-icm-tr/assist-silence", test_assist_silence);
    qtest_add_func("/usb4-icm-tr/assist-silence-two-ports",
                   test_assist_silence_two_ports);
    return g_test_run();
}
