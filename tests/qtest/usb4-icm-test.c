/*
 * QTest for the tb3-alpine-ridge profile of usb4-host and its emulated
 * firmware connection manager (ICM)
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project from the clean-room
 * description docs/ICM-PROTOCOL.md; expected values are those of the
 * P14s Gen 1 capture (tests/captures/p14s-gen1/). The guest side is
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
#include "qobject/qlist.h"

#define DEVFN                QPCI_DEVFN(4, 0)
#define TP_PATH              "/machine/peripheral/tp0"

/* BAR0, ICM-PROTOCOL.md 2.1 */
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
#define ISR0                 0x37800
#define IMR0                 0x38200
#define ITR0                 0x38c00
#define HI_CAPS              0x39640
#define HI_RESET             0x39858
#define DMA_MISC             0x39864
#define INMAIL_DATA          0x39900
#define INMAIL_CMD           0x39904
#define OUTMAIL              0x3990c
#define FW_STS               0x39944

#define PDF_ICM_EVENT        10
#define PDF_ICM_CMD          11
#define PDF_ICM_RESP         12

#define DESC_DD              (1u << 21)
#define DESC_RS              (1u << 22)
#define DESC_IE              (1u << 23)

#define RING_N               16
#define BUF_SIZE             256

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

static const char *dialect(void)
{
    const char *d = getenv("USB4_ICM_TEST_DIALECT");

    return d ? d : "tb3";
}

/*
 * @dev_opts: the usb4-device properties after "bus=u4.0,port=1," (NULL:
 * no device), @extra: more command line.
 */
static T *t_start_dev(const char *host_opts, const char *dev_opts,
                      const char *extra)
{
    T *t = g_new0(T, 1);
    int fd = g_file_open_tmp("usb4-icm-XXXXXX", &t->img, NULL);
    g_autofree char *dev = NULL;

    g_assert(fd >= 0);
    g_assert(ftruncate(fd, 1024 * 1024) == 0);
    close(fd);
    if (dev_opts) {
        dev = g_strdup_printf("-device usb4-device,id=d0,bus=u4.0,port=1,"
                              "%s %s", dev_opts, extra ? extra : "");
    } else if (extra) {
        dev = g_strdup(extra);
    }
    t->qts = qtest_initf("-machine q35 "
                         "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
                         "support=off "
                         "-drive if=none,id=disk0,file=%s,format=raw "
                         "-device usb4-tunnel-port,id=tp0,bus=pcie.0,"
                         "addr=0x3,chassis=1,settle-ms=200 "
                         "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,"
                         "tunnel-port=tp0,profile=tb3-alpine-ridge%s %s",
                         t->img, host_opts ? host_opts : "",
                         dev ? dev : "");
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
    /* default names: qtest command lines cannot carry spaces */
    g_autofree char *dev = g_strdup_printf("dialect=%s,drive=disk0,"
                                           "serial=QTICM", dialect());

    return t_start_dev(host_opts, with_device ? dev : NULL, NULL);
}

/* The ORICO's ASM2464 (P14S-ORICO-2026-10-15.md) behind the AR host */
#define ORICO_DEV "dialect=usb4,device-model=asm2464,drive=disk0," \
                  "serial=QTICM"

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

/* ---- ring 0, raw mode, as the Linux client sets it up (2.1, 6.1) ---- */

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
    /* Interrupt enables as captured, though nothing is ever delivered */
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

/* Send an ICM command: words MSB first, CRC-32C trailer (3, 0). */
static void tx_frame_crc(T *t, unsigned pdf, const uint32_t *w, unsigned n,
                         bool bad_crc)
{
    uint8_t buf[BUF_SIZE];
    uint64_t b = t->tx_buf + t->tx_pi * BUF_SIZE;

    for (unsigned i = 0; i < n; i++) {
        stl_be_p(buf + 4 * i, w[i]);
    }
    stl_be_p(buf + 4 * n, crc32c(buf, 4 * n) ^ (bad_crc ? 1 : 0));
    qtest_memwrite(t->qts, b, buf, 4 * n + 4);
    desc_write(t, t->tx_ring, t->tx_pi, b,
               (4 * n + 4) | (pdf << 12) | DESC_RS | DESC_IE);
    t->tx_pi = (t->tx_pi + 1) % RING_N;
    wr(t, TX_RING(0) + RING_INDEX, t->tx_pi << 16);
}

static void tx_frame(T *t, unsigned pdf, const uint32_t *w, unsigned n)
{
    tx_frame_crc(t, pdf, w, n, false);
}

static void icm_cmd(T *t, const uint32_t *w, unsigned n)
{
    tx_frame(t, PDF_ICM_CMD, w, n);
}

/*
 * Poll for the next received frame (no interrupts): returns its PDF and
 * fills @w with the words, CRC checked. Returns 0 if none arrived.
 */
static unsigned icm_recv(T *t, uint32_t *w, unsigned *n)
{
    unsigned i = t->rx_next, len, pdf;
    uint32_t dw2;
    uint8_t buf[BUF_SIZE];

    /* Polling truth: the producer index moved past our descriptor. */
    if (((rd(t, RX_RING(0) + RING_INDEX) >> 16) & 0xffff) == i) {
        return 0;
    }
    dw2 = qtest_readl(t->qts, t->rx_ring + i * 16 + 8);
    g_assert_cmphex(dw2 & DESC_DD, ==, DESC_DD);
    len = dw2 & 0xfff;
    pdf = (dw2 >> 12) & 0xf;
    g_assert_cmpuint(len, >=, 8);
    qtest_memread(t->qts, t->rx_buf + i * BUF_SIZE, buf, len);
    g_assert_cmphex(crc32c(buf, len - 4), ==, (uint32_t)ldl_be_p(buf + len - 4));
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

/* Bind sequence of ICM-PROTOCOL.md 6.1 up to the driver-ready response. */
static void icm_bind(T *t, uint32_t *resp)
{
    uint32_t dr = 0x00000003;

    g_assert_cmphex(rd(t, FW_STS) & 0x80000001, ==, 0x80000001);
    g_assert_cmphex((rd(t, OUTMAIL) >> 8) & 0xf, ==, 3);
    rings_setup(t);
    g_assert_cmphex(mailbox(t, 0x23), ==, 0x23);
    icm_cmd(t, &dr, 1);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, resp), ==, 2);
}

/* ---- tests ---- */

static void test_identity(void)
{
    T *t = t_start(NULL, false);

    /* R1 */
    g_assert_cmphex(qpci_config_readw(t->dev, PCI_VENDOR_ID), ==, 0x8086);
    g_assert_cmphex(qpci_config_readw(t->dev, PCI_DEVICE_ID), ==, 0x15bf);
    g_assert_cmphex(qpci_config_readb(t->dev, PCI_REVISION_ID), ==, 1);
    g_assert_cmphex(qpci_config_readl(t->dev, PCI_CLASS_REVISION) >> 8,
                    ==, 0x088000);
    g_assert_cmphex(qpci_config_readw(t->dev, PCI_SUBSYSTEM_VENDOR_ID), ==,
                    0x17aa);
    g_assert_cmphex(qpci_config_readw(t->dev, PCI_SUBSYSTEM_ID), ==, 0x22b0);
    g_assert_cmphex(qpci_config_readb(t->dev, PCI_INTERRUPT_PIN), ==, 1);
    /* R2 */
    g_assert_cmphex(rd(t, HI_CAPS), ==, 0x0000000c);
    g_assert_cmphex(rd(t, FW_STS), ==, 0x800001a1);
    /* power-on values (ICM-PROTOCOL.md 13.5, W98 A1P1_OR PCIDUMPN) */
    g_assert_cmphex(rd(t, OUTMAIL), ==, 0x800003f0);
    g_assert_cmphex(rd(t, DMA_MISC), ==, 0x01000012);
    g_assert_cmphex(rd(t, ITR0), ==, 0x1f4);
    g_assert_cmphex(rd(t, ITR0 + 15 * 4), ==, 0x1f4);
    /* C1: Interval stays 0x1f4 whatever is written, as captured */
    wr(t, ITR0, 0);
    wr(t, ITR0 + 4, 0x12345678);
    g_assert_cmphex(rd(t, ITR0), ==, 0x1f4);
    g_assert_cmphex(rd(t, ITR0 + 4), ==, 0x1f4);
    g_assert_cmphex(rd(t, INMAIL_CMD), ==, 0);
    /* R3: supported codes complete, the code stays, bit 30 otherwise */
    g_assert_cmphex(mailbox(t, 0x23), ==, 0x23);
    g_assert_cmphex(mailbox(t, 0x07), ==, 0x07);
    g_assert_cmphex(mailbox(t, 0x05), ==, 0x05);
    g_assert_cmphex(mailbox(t, 0x10), ==, 0x10);
    g_assert_cmphex(mailbox(t, 0x42), ==, 0x40000042);
    /* firmware status is not writable (R4) */
    wr(t, FW_STS, 0x40000006);
    g_assert_cmphex(rd(t, FW_STS), ==, 0x800001a1);
    /* binds and unbinds keep 0xf0 (R1-R4 mmio/-1 to -3) */
    g_assert_cmphex(rd(t, OUTMAIL), ==, 0x800003f0);
    /* after the NHI's first D3 the low nibble reads 5 (R1-W:145.874) */
    {
        uint8_t pm = qpci_find_capability(t->dev, PCI_CAP_ID_PM, 0);

        g_assert_cmpuint(pm, !=, 0);
        qpci_config_writew(t->dev, pm + PCI_PM_CTRL, 3);
        qpci_config_writew(t->dev, pm + PCI_PM_CTRL, 0);
        qpci_device_enable(t->dev);
        g_assert_cmphex(rd(t, OUTMAIL), ==, 0x800003f5);
        /* a device reset is a power-on again */
        qtest_qmp_assert_success(t->qts, "{'execute': 'system_reset'}");
        qtest_qmp_eventwait(t->qts, "RESET");
        qpci_device_enable(t->dev);
        qpci_iounmap(t->dev, t->bar);
        t->bar = qpci_iomap(t->dev, 0, NULL);
        g_assert_cmphex(rd(t, OUTMAIL), ==, 0x800003f0);
    }
    t_stop(t);
}

/*
 * i440FX stand-ins for the Alpine Ridge switch ports report INTA# like
 * the captured 15c0 ports (tests/captures/p14s-gen1/win98/ PCIDUMP,
 * register 0x3d), with and without a hot-plug controller.
 */
static void test_switch_pins(void)
{
    QGuestAllocator alloc;
    QTestState *qts = qtest_init("-machine pc "
                                 "-device usb4-tb3-pci-bridge,bus=pci.0,"
                                 "addr=0x5,chassis_nr=1,shpc=off,msi=off "
                                 "-device usb4-tb3-tunnel-bridge,bus=pci.0,"
                                 "addr=0x6,chassis_nr=2,msi=off");
    QPCIBus *bus;
    const int slots[] = { 5, 6 };

    pc_alloc_init(&alloc, qts, ALLOC_NO_FLAGS);
    bus = qpci_new_pc(qts, &alloc);
    for (int i = 0; i < ARRAY_SIZE(slots); i++) {
        QPCIDevice *d = qpci_device_find(bus, QPCI_DEVFN(slots[i], 0));

        g_assert(d);
        g_assert_cmphex(qpci_config_readw(d, PCI_DEVICE_ID), ==, 0x15c0);
        g_assert_cmphex(qpci_config_readb(d, PCI_INTERRUPT_PIN), ==, 1);
        g_free(d);
    }
    qpci_free_pc(bus);
    alloc_destroy(&alloc);
    qtest_quit(qts);
}

static void test_driver_ready(void)
{
    uint32_t w[64], cmd[2];
    unsigned n;
    T *t = t_start(",rtd3=on", false);

    /* R8: byte-exact with the capture (T:2) when RTD3 is on */
    icm_bind(t, w);
    g_assert_cmphex(w[0], ==, 0x0100e203);
    g_assert_cmphex(w[1], ==, 0x28010b60);
    /* R6: RX ring 0 is status bit 12 with 12 rings; read clears */
    g_assert_cmphex(rd(t, ISR0) & (1u << 12), ==, 1u << 12);
    g_assert_cmphex(rd(t, ISR0) & (1u << 12), ==, 0);
    icm_expect_none(t);

    /* a command with a bad CRC is dropped unanswered */
    cmd[0] = 0x00000003;
    tx_frame_crc(t, PDF_ICM_CMD, cmd, 1, true);
    icm_expect_none(t);

    /* R15: unsupported command answers with the error flag */
    cmd[0] = 0x00000001;
    icm_cmd(t, cmd, 1);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), >=, 1);
    g_assert_cmphex(w[0], ==, 0x01000101);

    /* R9: no device at link 1 */
    cmd[0] = 0x0000000a;
    cmd[1] = 0x00110000;
    icm_cmd(t, cmd, 2);
    n = icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmpuint(n, ==, 4);
    g_assert_cmphex(w[0], ==, 0x0100010a);
    t_stop(t);

    /* Default: RTD3 off, security user */
    t = t_start(NULL, false);
    icm_bind(t, w);
    g_assert_cmphex(w[0], ==, 0x0100a203);
    g_assert_cmphex(w[1], ==, 0x28010b60);
    t_stop(t);

    t = t_start(",security=none", false);
    icm_bind(t, w);
    g_assert_cmphex(w[1], ==, 0x28000b60);
    t_stop(t);
}

/* R7: MSI-X vectors per ring and the Intel auto-clear bit */
static void test_msix_autoclear(void)
{
    uint32_t w[64], dr = 0x00000003;
    uint64_t msg = 0;
    T *t = t_start(NULL, false);

    qpci_msix_enable(t->dev);
    g_assert_cmpuint(qpci_msix_table_size(t->dev), ==, 16);
    g_assert_cmpuint(t->dev->msix_table_bar.addr, !=, t->bar.addr);
    msg = guest_alloc(&t->alloc, 4);
    /* table entry 1: address, data, unmasked */
    qpci_io_writel(t->dev, t->dev->msix_table_bar,
                   t->dev->msix_table_off + 16 + 0, (uint32_t)msg);
    qpci_io_writel(t->dev, t->dev->msix_table_bar,
                   t->dev->msix_table_off + 16 + 4, msg >> 32);
    qpci_io_writel(t->dev, t->dev->msix_table_bar,
                   t->dev->msix_table_off + 16 + 8, 0x1234);
    qpci_io_writel(t->dev, t->dev->msix_table_bar,
                   t->dev->msix_table_off + 16 + 12, 0);
    /* RX ring 0 (cause 12) on vector 1, as captured (0x38c44) */
    wr(t, 0x38c44, 0x00010000);
    rings_setup(t);

    /*
     * auto-clear, set by the client as Linux does with MSI-X (R7; the
     * power-on value 0x01000012 has it clear, 13.5): delivery clears
     * the status bit
     */
    g_assert_cmphex(rd(t, DMA_MISC) & 4, ==, 0);
    wr(t, DMA_MISC, 0x01000016);
    g_assert_cmphex(rd(t, DMA_MISC), ==, 0x01000016);
    icm_cmd(t, &dr, 1);
    g_assert_cmpuint(qtest_readl(t->qts, msg), ==, 0x1234);
    g_assert_cmphex(rd(t, ISR0) & (1u << 12), ==, 0);
    icm_expect(t, PDF_ICM_RESP, w);

    /*
     * Vector masked: the message is pending and the status stays set
     * (not read here: a read clears). Unmasking delivers the pending
     * message, and that delivery clears the status too.
     */
    qtest_writel(t->qts, msg, 0);
    qpci_io_writel(t->dev, t->dev->msix_table_bar,
                   t->dev->msix_table_off + 16 + 12, 1);
    icm_cmd(t, &dr, 1);
    g_assert_cmpuint(qtest_readl(t->qts, msg), ==, 0);
    qpci_io_writel(t->dev, t->dev->msix_table_bar,
                   t->dev->msix_table_off + 16 + 12, 0);
    g_assert_cmpuint(qtest_readl(t->qts, msg), ==, 0x1234);
    g_assert_cmphex(rd(t, ISR0) & (1u << 12), ==, 0);
    icm_expect(t, PDF_ICM_RESP, w);

    /* auto-clear off: the bit stays until read */
    wr(t, DMA_MISC, 0x01000012);
    qtest_writel(t->qts, msg, 0);
    icm_cmd(t, &dr, 1);
    g_assert_cmpuint(qtest_readl(t->qts, msg), ==, 0x1234);
    g_assert_cmphex(rd(t, ISR0) & (1u << 12), ==, 1u << 12);
    g_assert_cmphex(rd(t, ISR0) & (1u << 12), ==, 0);
    icm_expect(t, PDF_ICM_RESP, w);
    t_stop(t);
}

static void test_boot_acl(void)
{
    uint32_t w[64], cmd[33] = { 0x00000018 };
    T *t = t_start(NULL, false);

    icm_bind(t, w);
    /* R14: 16 empty slots */
    icm_cmd(t, cmd, 33);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 33);
    g_assert_cmphex(w[0], ==, 0x01000018);
    for (int i = 1; i < 33; i++) {
        g_assert_cmphex(w[i], ==, 0xffffffff);
    }
    /* write as captured (T:7101): flags 0x80 echoed, entries zero */
    cmd[0] = 0x00008018;
    for (int i = 1; i < 33; i++) {
        cmd[i] = 0xffffffff;
    }
    cmd[1] = 0xa0211100;
    cmd[2] = 0x003d0efc;
    icm_cmd(t, cmd, 33);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 33);
    g_assert_cmphex(w[0], ==, 0x01008018);
    g_assert_cmphex(w[1], ==, 0);
    cmd[0] = 0x00000018;
    icm_cmd(t, cmd, 33);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[1], ==, 0xa0211100);
    g_assert_cmphex(w[2], ==, 0x003d0efc);
    g_assert_cmphex(w[3], ==, 0xffffffff);

    /* truncated and multi-packet writes are refused, ACL unchanged */
    cmd[0] = 0x00008018;
    icm_cmd(t, cmd, 1);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0], ==, 0x01008118);
    icm_cmd(t, cmd, 9);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0], ==, 0x01008118);
    cmd[0] = 0x02008018;
    icm_cmd(t, cmd, 33);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0] & 0x100, ==, 0x100);
    cmd[0] = 0x00000018;
    icm_cmd(t, cmd, 33);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[1], ==, 0xa0211100);
    g_assert_cmphex(w[2], ==, 0x003d0efc);
    g_assert_cmphex(w[3], ==, 0xffffffff);
    t_stop(t);
}

static char *endpoint_state(QTestState *qts)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': 'endpoint'}}", TP_PATH);
    char *s = g_strdup(qdict_get_str(rsp, "return"));

    qobject_unref(rsp);
    return s;
}

static void wait_stage(QTestState *qts, const char *stage)
{
    for (;;) {
        QDict *ev = qtest_qmp_eventwait_ref(qts, "USB4_TUNNEL_ENDPOINT");
        bool match = !strcmp(qdict_get_str(qdict_get_qdict(ev, "data"),
                                           "stage"), stage);

        qobject_unref(ev);
        if (match) {
            return;
        }
    }
}

static bool gate_open(QTestState *qts)
{
    g_autofree char *st = endpoint_state(qts);

    return strstr(st, "gate=open") != NULL;
}

/*
 * The slot opens a (replacement) endpoint after its settle time
 * (ARCHITECTURE.md 4.4), so advance the virtual clock until it does.
 */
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

/* R11: check a device-connected event and return its id */
static unsigned check_connected(const uint32_t *w, unsigned n, bool approved,
                                bool exact, uint32_t *uuid)
{
    uint8_t blk[55 * 4];
    unsigned pos = 0;

    static const uint32_t names[] = {
        /* "CalDigit, Inc." and "TS3 Plus", as captured (T:9) */
        0x61430111, 0x6769446c, 0x202c7469, 0x2e636e49, 0x54020b00,
        0x50203353, 0x0073756c,
    };

    g_assert_cmpuint(n, ==, 61);
    g_assert_cmphex(w[0], ==, 0x0100b103);
    g_assert_cmphex(w[3], ==, 0xffffffff);
    g_assert_cmphex(w[4], ==, 0xffffffff);
    g_assert_cmphex(w[5] & 0xff, ==, 0x10);
    /* link info without the boot bit 10, checked by the caller */
    g_assert_cmphex((w[5] >> 16) & ~0x400u, ==, approved ? 0x0911 : 0x0811);
    if (exact) {
        for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
            g_assert_cmphex(w[6 + i], ==, names[i]);
        }
        g_assert_cmphex(w[13] & 0xffff, ==, 0x1008);
        g_assert_cmphex(w[15], ==, 0x00001202);
    }
    /* name block: vendor, model, Intel entry, 0x12, then zeros (4.4) */
    for (unsigned i = 0; i < 55; i++) {
        stl_le_p(blk + 4 * i, w[6 + i]);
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
    return (w[5] >> 8) & 0xff;
}

/* Control packet on ring 0 (Spec Table 6-2), answered or failing. */
static void ctl_req(T *t, bool write, uint64_t route, unsigned cs,
                    unsigned adp, unsigned addr, unsigned n, uint32_t *data)
{
    uint32_t f[3 + 64], w[64];
    unsigned got;

    f[0] = route >> 32;
    f[1] = (uint32_t)route;
    f[2] = addr | (n << 13) | (adp << 19) | (cs << 25);
    if (write) {
        memcpy(&f[3], data, n * 4);
    }
    tx_frame(t, write ? 2 : 1, f, write ? 3 + n : 3);
    got = icm_expect(t, write ? 2 : 1, w);
    g_assert_cmpuint(got, ==, write ? 3 : 3 + n);
    if (!write) {
        memcpy(data, &w[3], n * 4);
    }
}

/*
 * ICM-PROTOCOL.md 13.3, R2-T:81.411: the ORICO's device-connected event,
 * word for word apart from the connection id and the link info.
 */
static void check_connected_orico(const uint32_t *w, unsigned n,
                                  unsigned flags, unsigned info)
{
    static const uint32_t names[] = {
        0x5341010a, 0x6964654d, 0x02070061, 0x78363432, 0xb8100800,
        0x11246300, 0x00000002,
    };

    g_assert_cmpuint(n, ==, 61);
    g_assert_cmphex(w[0], ==, 0x01000003 | (flags << 8));
    g_assert_cmphex(w[1], ==, 0x70912700);
    g_assert_cmphex(w[2], ==, 0x174c608e);
    g_assert_cmphex(w[3], ==, 0xffffffff);
    g_assert_cmphex(w[4], ==, 0xffffffff);
    g_assert_cmphex(w[5] & 0xff, ==, 0x10);
    g_assert_cmphex(w[5] >> 16, ==, info);
    for (unsigned i = 0; i < 55; i++) {
        g_assert_cmphex(w[6 + i], ==, i < ARRAY_SIZE(names) ? names[i] : 0);
    }
}

/*
 * A USB4 device router behind the Alpine Ridge firmware CM: the event
 * (13.3), get route, the router as the client reads it, the DROM Read
 * and NVM Sector Size router operations forwarded (13.3), and approve
 * building the PCIe tunnel (R10).
 */
static void test_usb4_device(void)
{
    static const uint8_t drom[] = {
        0x5e, 0x00, 0x27, 0x91, 0x70, 0x8e, 0x60, 0x4c, 0x17, 0x38, 0x4a,
        0xab, 0xda, 0x01, 0x49, 0x00, 0xb8, 0x00, 0x63, 0x24, 0xe3, 0x02,
    };
    uint32_t w[64], v[18], cmd[6];
    unsigned n, id;
    T *t = t_start_dev(NULL, NULL, NULL);

    /*
     * Plugged while the driver is ready, as at R1-T:151.727 (at power-on
     * with pre-boot off it would have fallen back to USB, R33).
     */
    icm_bind(t, w);
    icm_expect_none(t);
    qtest_qmp_device_add(t->qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'usb4', "
                         "'device-model': 'asm2464', 'drive': 'disk0', "
                         "'serial': 'QTICM'}");
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected_orico(w, n, 0xa8, 0x0811);
    id = (w[5] >> 8) & 0xff;
    icm_expect_none(t);

    cmd[0] = 0x0000000a;
    cmd[1] = 0x00110000;
    icm_cmd(t, cmd, 2);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0], ==, 0x0100000a);
    g_assert_cmphex(w[3], ==, 1);

    /* router header as read in R2 (13.3) */
    ctl_req(t, false, 1, 2, 0, 0, 5, v);
    g_assert_cmphex(v[0], ==, 0x2463174c);
    g_assert_cmphex(v[1], ==, 0x001101c0);
    g_assert_cmphex(v[2], ==, 0x00000001);
    g_assert_cmphex(v[3], ==, 0x80000000);
    g_assert_cmphex(v[4], ==, 0x200000fe);

    /* DROM Read through ROUTER_CS_9-26, opcode 0x24 (Spec 8.3.1.2.3) */
    memset(v, 0, sizeof(v));
    v[16] = 0x00080000;
    v[17] = 0x80000024;
    ctl_req(t, true, 1, 2, 0, 9, 18, v);
    ctl_req(t, false, 1, 2, 0, 9, 18, v);
    g_assert_cmphex(v[17], ==, 0x00000024);
    for (unsigned i = 0; i < sizeof(drom); i++) {
        g_assert_cmphex((v[i / 4] >> (8 * (i % 4))) & 0xff, ==, drom[i]);
    }
    /* NVM Sector Size completes with status 2, as on the Framework */
    v[0] = 0x80000025;
    ctl_req(t, true, 1, 2, 0, 26, 1, v);
    ctl_req(t, false, 1, 2, 0, 26, 1, v);
    g_assert_cmphex(v[0], ==, 0x02000025);
    g_assert_false(gate_open(t->qts));

    /* approve with the event's UUID words (R2-T:130.757 layout) */
    cmd[0] = 0x00000004;
    cmd[1] = 0x70912700;
    cmd[2] = 0x174c608e;
    cmd[3] = 0xffffffff;
    cmd[4] = 0xffffffff;
    cmd[5] = 0x10 | (id << 8);
    icm_cmd(t, cmd, 6);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 6);
    g_assert_cmphex(w[0], ==, 0x01000004);
    g_assert_true(gate_open(t->qts));
    wait_stage(t->qts, "inserted");

    /* unplug: device disconnected for link 1 depth 1 */
    qtest_qmp_device_del_send(t->qts, "d0");
    n = icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(n, ==, 2);
    g_assert_cmphex(w[1], ==, 0x00110000);
    g_assert_false(gate_open(t->qts));
    t_stop(t);
}

/* ---- USB fallback of an unapproved USB4 device (R33, 13.1) ---- */

#define USB_FB          "/machine/peripheral/u4-usb1"
#define TB_XHCI         "-device usb4-tb3-xhci,id=tbx,bus=pcie.0,addr=0x5"
#define SEC             (1000 * 1000 * 1000LL)

static bool qom_realized(QTestState *qts, const char *path)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': 'realized'}}", path);
    bool ok = qdict_haskey(rsp, "return") && qdict_get_bool(rsp, "return");

    qobject_unref(rsp);
    return ok;
}

/* The fallback device sits on the TB xHCI (R1-D:161.956, bus 4) */
static bool usb_fallback_on_xhci(QTestState *qts)
{
    QDict *rsp;
    bool ok;

    qtest_clock_step(qts, 1000 * 1000);     /* the host's bottom half */
    if (!qom_realized(qts, USB_FB)) {
        return false;
    }
    rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                    "{'path': %s, 'property': 'parent_bus'}}", USB_FB);
    ok = strstr(qdict_get_str(rsp, "return"), "tbx") != NULL;
    qobject_unref(rsp);
    return ok;
}

static char *qom_type(QTestState *qts, const char *path)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': 'type'}}", path);
    char *type = g_strdup(qdict_get_try_str(rsp, "return"));

    qobject_unref(rsp);
    return type;
}

/*
 * usb-fallback=uas: the stand-in carries the ORICO's captured USB and
 * SCSI identity (R1-D:1.524, 1.633757), at SuperSpeed on QEMU's xHCI.
 */
static void check_uas_identity(QTestState *qts)
{
    g_autofree char *type = qom_type(qts, USB_FB);
    g_autofree char *usb = qtest_hmp(qts, "info usb");
    g_autofree char *qtree = qtest_hmp(qts, "info qtree");

    g_assert_cmpstr(type, ==, "usb-uas");
    g_assert_nonnull(strstr(usb, "Speed 5000 Mb/s, Product ASM246X series"));
    g_assert_nonnull(strstr(qtree, "dev: scsi-hd"));
    g_assert_nonnull(strstr(qtree, "vendor = \"ASMT\""));
    g_assert_nonnull(strstr(qtree, "product = \"ASM246X\""));
}

/* The named -drive outlives every fallback device (share-rw, R33). */
static void check_drive_kept(QTestState *qts)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'query-block'}");
    QList *l = qdict_get_qlist(rsp, "return");
    QListEntry *e;
    bool found = false;

    QLIST_FOREACH_ENTRY(l, e) {
        QDict *b = qobject_to(QDict, qlist_entry_obj(e));
        const char *dev = qdict_get_try_str(b, "device");

        found |= dev && !strcmp(dev, "disk0") && qdict_haskey(b, "inserted");
    }
    qobject_unref(rsp);
    g_assert_true(found);
}

static void orico_add(T *t)
{
    qtest_qmp_device_add(t->qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'usb4', "
                         "'device-model': 'asm2464', 'drive': 'disk0', "
                         "'serial': 'QTICM'}");
}

static uint32_t approve_orico(T *t, unsigned id)
{
    uint32_t w[64], cmd[6] = {
        0x00000004, 0x70912700, 0x174c608e, 0xffffffff, 0xffffffff,
    };

    cmd[5] = 0x10 | (id << 8);
    icm_cmd(t, cmd, 6);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 6);
    return w[0];
}

static void test_usb_fallback(void)
{
    uint32_t w[64], cmd[2] = { 0x0000000a, 0x00110000 };
    unsigned n, id;
    T *t = t_start_dev(",xhci=tbx", ORICO_DEV, TB_XHCI);

    /*
     * Pre-boot off: the ORICO is a USB disk on the TB xHCI before the OS
     * (R1-D:1.51) and the first driver ready announces nothing.
     */
    g_assert_true(usb_fallback_on_xhci(t->qts));
    check_uas_identity(t->qts);
    icm_bind(t, w);
    icm_expect_none(t);
    icm_cmd(t, cmd, 2);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0], ==, 0x0100010a);
    g_assert_false(gate_open(t->qts));

    /* unplug takes the USB device with it */
    qtest_qmp_device_del_send(t->qts, "d0");
    icm_expect_none(t);
    g_assert_false(usb_fallback_on_xhci(t->qts));
    check_drive_kept(t->qts);

    /*
     * Plugged at run time: announced, not approved; 9.385 s later device
     * disconnected without an unplug, then the USB device (R1-T:151.727
     * to 161.112).
     */
    orico_add(t);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected_orico(w, n, 0xa8, 0x0811);
    id = (w[5] >> 8) & 0xff;
    qtest_clock_step(t->qts, 9 * SEC);
    icm_expect_none(t);
    g_assert_false(usb_fallback_on_xhci(t->qts));
    qtest_clock_step(t->qts, SEC / 2);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, w), ==, 2);
    g_assert_cmphex(w[0], ==, 0x01000004);
    g_assert_cmphex(w[1], ==, 0x00110000);
    g_assert_true(usb_fallback_on_xhci(t->qts));
    /* hot-added: attached only together with its disk */
    check_uas_identity(t->qts);
    /* too late: the device is gone from the Thunderbolt side */
    g_assert_cmphex(approve_orico(t, id), ==, 0x01000104);
    g_assert_false(gate_open(t->qts));

    /* re-plugged and approved in time: tunnel, no fallback */
    qtest_qmp_device_del_send(t->qts, "d0");
    g_assert_false(usb_fallback_on_xhci(t->qts));
    orico_add(t);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    id = (w[5] >> 8) & 0xff;
    qtest_clock_step(t->qts, 5 * SEC);
    g_assert_cmphex(approve_orico(t, id), ==, 0x01000004);
    g_assert_true(gate_open(t->qts));
    qtest_clock_step(t->qts, 20 * SEC);
    icm_expect_none(t);
    g_assert_true(gate_open(t->qts));
    g_assert_false(usb_fallback_on_xhci(t->qts));
    t_stop(t);

    /* a TB3 device router (the dock) waits for approval indefinitely */
    t = t_start_dev(",xhci=tbx", "dialect=tb3,drive=disk0,serial=QTICM",
                    TB_XHCI);
    icm_bind(t, w);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, w), ==, 61);
    qtest_clock_step(t->qts, 20 * SEC);
    icm_expect_none(t);
    g_assert_false(usb_fallback_on_xhci(t->qts));
    t_stop(t);

    /* usb-fallback-ms=0 turns the fallback off */
    t = t_start_dev(",xhci=tbx,usb-fallback-ms=0", ORICO_DEV, TB_XHCI);
    icm_bind(t, w);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, w), ==, 61);
    qtest_clock_step(t->qts, 20 * SEC);
    icm_expect_none(t);
    g_assert_false(usb_fallback_on_xhci(t->qts));
    t_stop(t);

    /* pre-boot on: tunnelled at power-on instead (R2), no USB device */
    t = t_start_dev(",xhci=tbx,preboot=on", ORICO_DEV, TB_XHCI);
    g_assert_true(gate_opens(t->qts));
    g_assert_false(usb_fallback_on_xhci(t->qts));
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected_orico(w, n, 0xa8, 0x0d11);
    t_stop(t);
}

/*
 * R33 at a machine reset (review P1): an approved, tunnelled ORICO with
 * pre-boot off is in USB mode after the power-on, and its USB disk must
 * appear once the NVMe endpoint has released the drive, whatever the
 * order of the two.
 */
static void test_usb_fallback_reset(void)
{
    uint32_t w[64];
    unsigned id;
    bool on = false;
    T *t = t_start_dev(",xhci=tbx", NULL, TB_XHCI);

    icm_bind(t, w);
    orico_add(t);
    icm_expect(t, PDF_ICM_EVENT, w);
    id = (w[5] >> 8) & 0xff;
    g_assert_cmphex(approve_orico(t, id), ==, 0x01000004);
    wait_stage(t->qts, "inserted");
    g_assert_false(usb_fallback_on_xhci(t->qts));

    qtest_qmp_assert_success(t->qts, "{'execute': 'system_reset'}");
    qtest_qmp_eventwait(t->qts, "RESET");
    for (int i = 0; i < 50 && !on; i++) {
        on = usb_fallback_on_xhci(t->qts);
        qtest_clock_step(t->qts, 100 * 1000 * 1000);
    }
    g_assert_true(on);
    check_uas_identity(t->qts);
    g_assert_false(gate_open(t->qts));

    /* and again: a second reset keeps it */
    qtest_qmp_assert_success(t->qts, "{'execute': 'system_reset'}");
    qtest_qmp_eventwait(t->qts, "RESET");
    on = false;
    for (int i = 0; i < 50 && !on; i++) {
        on = usb_fallback_on_xhci(t->qts);
        qtest_clock_step(t->qts, 100 * 1000 * 1000);
    }
    g_assert_true(on);
    t_stop(t);
}

/* i440FX (the legacy Windows machine) with the ORICO in USB mode */
static QTestState *pc_fallback_start(const char *host_opts)
{
    QTestState *qts;
    bool on = false;

    qts = qtest_initf("-machine pc "
                      "-global PIIX4_PM.acpi-pci-hotplug-with-bridge-"
                      "support=off "
                      "-drive if=none,id=disk0,file=null-co://,format=raw "
                      "-device usb4-tunnel-bridge,id=tp0,bus=pci.0,"
                      "addr=0x5,chassis_nr=1,msi=off,settle-ms=200 "
                      "-device usb4-host,id=u4,bus=pci.0,addr=0x4,"
                      "tunnel-port=tp0,profile=tb3-alpine-ridge,msi=off,"
                      "msix=off,xhci=tbx%s "
                      "-device usb4-tb3-xhci,id=tbx,bus=pci.0,addr=0x6 "
                      "-device usb4-device,id=d0,bus=u4.0,port=1,%s",
                      host_opts, ORICO_DEV);
    for (int i = 0; i < 50 && !on; i++) {
        on = usb_fallback_on_xhci(qts);
    }
    g_assert_true(on);
    return qts;
}

/*
 * usb-fallback (R33): UAS by default on every machine type, i440FX
 * included (xhci98 has a UAS driver for Windows 98 to 7); bot is QEMU's
 * Bulk-Only usb-storage, an opt-in for guests without a UAS driver;
 * anything else is refused.
 */
static void test_usb_fallback_bot(void)
{
    T *t = t_start_dev(",xhci=tbx,usb-fallback=bot", ORICO_DEV, TB_XHCI);
    g_autofree char *type = NULL;
    QTestState *qts;
    QDict *rsp;

    g_assert_true(usb_fallback_on_xhci(t->qts));
    type = qom_type(t->qts, USB_FB);
    g_assert_cmpstr(type, ==, "usb-storage");
    qtest_qmp_device_del_send(t->qts, "d0");
    g_assert_false(usb_fallback_on_xhci(t->qts));
    check_drive_kept(t->qts);
    t_stop(t);

    /*
     * i440FX default: UAS, behind the TB xHCI on conventional PCI. The
     * xHCI has INTx (pin A), used whenever MSI and MSI-X are off.
     */
    qts = pc_fallback_start("");
    check_uas_identity(qts);
    qtest_outl(qts, 0xcf8, 0x80000000u | (6 << 11) | PCI_INTERRUPT_LINE);
    g_assert_cmphex((qtest_inl(qts, 0xcfc) >> 8) & 0xff, ==, 1);
    qtest_qmp_device_del_send(qts, "d0");
    g_assert_false(usb_fallback_on_xhci(qts));
    check_drive_kept(qts);
    qtest_quit(qts);

    /* i440FX with explicit bot */
    qts = pc_fallback_start(",usb-fallback=bot");
    g_free(type);
    type = qom_type(qts, USB_FB);
    g_assert_cmpstr(type, ==, "usb-storage");
    rsp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                    "{'driver': 'usb4-host', 'bus': 'pci.0', 'id': 'u5', "
                    "'profile': 'tb3-alpine-ridge', "
                    "'usb-fallback': 'nope'}}");
    g_assert_true(qdict_haskey(rsp, "error"));
    g_assert_nonnull(strstr(qdict_get_str(qdict_get_qdict(rsp, "error"),
                                          "desc"), "usb-fallback"));
    qobject_unref(rsp);
    /* validated on every profile, and refused where nothing falls back */
    rsp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                    "{'driver': 'usb4-host', 'bus': 'pci.0', 'id': 'u5', "
                    "'profile': 'usb4-generic', 'usb-fallback': 'nope'}}");
    g_assert_true(qdict_haskey(rsp, "error"));
    g_assert_nonnull(strstr(qdict_get_str(qdict_get_qdict(rsp, "error"),
                                          "desc"), "uas or bot"));
    qobject_unref(rsp);
    rsp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                    "{'driver': 'usb4-host', 'bus': 'pci.0', 'id': 'u5', "
                    "'profile': 'usb4-generic', 'usb-fallback': 'uas'}}");
    g_assert_true(qdict_haskey(rsp, "error"));
    g_assert_nonnull(strstr(qdict_get_str(qdict_get_qdict(rsp, "error"),
                                          "desc"), "TB3 profile"));
    qobject_unref(rsp);
    qtest_quit(qts);
}

/*
 * The xhci property must name an xHCI controller with a USB bus (review
 * P2): anything else is a configuration error, not an assertion.
 */
static void test_xhci_property(void)
{
    QTestState *qts = qtest_init("-machine pc "
                                 "-device usb4-tunnel-bridge,id=tp0,"
                                 "bus=pci.0,addr=0x5,chassis_nr=1 "
                                 "-device qemu-xhci,id=x0,bus=pci.0,"
                                 "addr=0x6");
    QDict *rsp;

    rsp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                    "{'driver': 'usb4-host', 'bus': 'pci.0', 'id': 'u4', "
                    "'profile': 'tb3-alpine-ridge', 'xhci': 'tp0'}}");
    g_assert_true(qdict_haskey(rsp, "error"));
    g_assert_nonnull(strstr(qdict_get_str(qdict_get_qdict(rsp, "error"),
                                          "desc"), "xhci=tp0"));
    qobject_unref(rsp);
    rsp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                    "{'driver': 'usb4-host', 'bus': 'pci.0', 'id': 'u4', "
                    "'profile': 'tb3-alpine-ridge', 'xhci': 'nosuch'}}");
    g_assert_true(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);
    /* any xHCI with a USB bus is accepted */
    qtest_qmp_assert_success(qts, "{'execute': 'device_add', 'arguments': "
                             "{'driver': 'usb4-host', 'bus': 'pci.0', "
                             "'id': 'u4', 'profile': 'tb3-alpine-ridge', "
                             "'xhci': 'x0'}}");
    qtest_quit(qts);
}

static void test_device_user(void)
{
    uint32_t w[64], cmd[6], uuid[4];
    unsigned n, id, id2;
    T *t = t_start(NULL, true);

    icm_bind(t, w);
    /* R8, R12: the attached device is announced, not approved */
    n = icm_expect(t, PDF_ICM_EVENT, w);
    id = check_connected(w, n, false, false, uuid);
    icm_expect_none(t);
    g_assert_false(gate_open(t->qts));

    /* R9: get route as captured (T:833) */
    cmd[0] = 0x0000000a;
    cmd[1] = 0x00110000;
    icm_cmd(t, cmd, 2);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 4);
    g_assert_cmphex(w[0], ==, 0x0100000a);
    g_assert_cmphex(w[1], ==, 0x00110000);
    g_assert_cmphex(w[2], ==, 0);
    g_assert_cmphex(w[3], ==, 1);

    /*
     * R31: the firmware owns paths and PCIe Path Enable. A guest write
     * to the host PCIe Down adapter's HopID 8 path entry or to its
     * protocol capability (tb3: dword 0x39) is answered but ignored.
     */
    {
        uint32_t f[5], dw3;

        dw3 = (2 * 8) | (2u << 13) | (4u << 19) | (0u << 25);
        f[0] = 0; f[1] = 0; f[2] = dw3;
        f[3] = 0x80000000 | (1u << 11) | 8; f[4] = 0x03000301;
        tx_frame(t, 2, f, 5);
        g_assert_cmpuint(icm_expect(t, 2, w), ==, 3);
        f[2] = (2 * 8) | (2u << 13) | (4u << 19);
        tx_frame(t, 1, f, 3);
        g_assert_cmpuint(icm_expect(t, 1, w), ==, 5);
        g_assert_cmphex(w[3], ==, 0);
        dw3 = 0x39 | (1u << 13) | (4u << 19) | (1u << 25);
        f[2] = dw3;
        f[3] = 0x80000000;
        tx_frame(t, 2, f, 4);
        g_assert_cmpuint(icm_expect(t, 2, w), ==, 3);
        tx_frame(t, 1, f, 3);
        g_assert_cmpuint(icm_expect(t, 1, w), ==, 4);
        g_assert_cmphex(w[3] & 0x80000000, ==, 0);
        g_assert_false(gate_open(t->qts));
    }

    /* R10: a stale id fails */
    cmd[0] = 0x00000004;
    memcpy(&cmd[1], uuid, 16);
    cmd[5] = 0x10 | (((id + 1) & 0xff) << 8);
    icm_cmd(t, cmd, 6);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0], ==, 0x01000104);
    g_assert_false(gate_open(t->qts));

    /* R10, R22: approve brings the tunnel up before the response */
    cmd[5] = 0x10 | (id << 8);
    icm_cmd(t, cmd, 6);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 6);
    g_assert_cmphex(w[0], ==, 0x01000004);
    g_assert_cmpmem(&w[1], 20, &cmd[1], 20);
    g_assert_true(gate_open(t->qts));
    wait_stage(t->qts, "inserted");
    /* approving again succeeds */
    icm_cmd(t, cmd, 6);
    icm_expect(t, PDF_ICM_RESP, w);
    g_assert_cmphex(w[0], ==, 0x01000004);

    /* 2.3, R12: driver unloads, rebind re-announces, tunnel kept */
    rings_stop(t);
    g_assert_cmphex(mailbox(t, 0x07), ==, 0x07);
    g_assert_true(gate_open(t->qts));
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    id2 = check_connected(w, n, true, false, uuid);
    g_assert_cmpuint(id2, !=, id);
    g_assert_true(gate_open(t->qts));

    /* R3, R22: mailbox 0x06 closes the gate synchronously */
    g_assert_cmphex(mailbox(t, 0x06), ==, 0x06);
    g_assert_false(gate_open(t->qts));

    /* R13: unplug sends device disconnected (T:21087) */
    qtest_qmp_device_del_send(t->qts, "d0");
    n = icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(n, ==, 2);
    g_assert_cmphex(w[0], ==, 0x01000004);
    g_assert_cmphex(w[1], ==, 0x00110000);
    t_stop(t);
}

static void test_device_none(void)
{
    uint32_t w[64], uuid[4], cmd[3];
    unsigned n;
    T *t = t_start(",security=none", true);

    /*
     * R22: the tunnel exists before any driver, and the machine reset
     * does not flap it: the endpoint is the cold-plugged first one.
     */
    g_assert_true(gate_opens(t->qts));
    {
        g_autofree char *st = endpoint_state(t->qts);

        g_assert_nonnull(strstr(st, "gen=1 "));
    }
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, true, false, uuid);

    /* R12, R13: unloaded driver hears nothing about an unplug */
    rings_stop(t);
    mailbox(t, 0x07);
    qtest_qmp_device_del_send(t->qts, "d0");
    g_assert_false(gate_open(t->qts));
    icm_bind(t, w);
    icm_expect_none(t);

    /* hot plug while the driver is ready: announced approved */
    qtest_qmp_device_add(t->qts, "usb4-device", "d1",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': %s, "
                         "'drive': 'disk0', 'serial': 'QTICM2', "
                         "'vendor-name': 'CalDigit, Inc.', "
                         "'model-name': 'TS3 Plus'}", dialect());
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, true, true, uuid);
    g_assert_true(gate_opens(t->qts));

    /*
     * The client then reads the new router (ICM-PROTOCOL.md 5.5): a
     * router config read of route 1 (Spec Table 6-2) must be answered,
     * not refused, after an unplug and re-plug.
     */
    cmd[0] = 0;
    cmd[1] = 1;
    cmd[2] = 0 | (1u << 13) | (2u << 25);
    tx_frame(t, 1, cmd, 3);
    g_assert_cmpuint(icm_expect(t, 1, w), ==, 4);
    g_assert_cmphex(w[3], ==, 0x15d38086);
    t_stop(t);
}

/*
 * R25, R26: pre-boot approval at power-on. Every attached device is
 * tunnelled, in the boot ACL or not (ICM-PROTOCOL.md 13.2); with
 * preboot-acl-only=on only boot-ACL devices.
 */
static void test_preboot(void)
{
    uint32_t w[64], uuid[4];
    uint8_t b[8];
    g_autofree char *opts = NULL;
    unsigned n;
    T *t = t_start(",preboot=on", true);

    /* empty ACL: approved and tunnelled anyway, boot bit (R2) */
    g_assert_true(gate_opens(t->qts));
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, true, false, uuid);
    g_assert_cmphex(w[5] >> 16, ==, 0x0d11);       /* approved + boot */
    t_stop(t);

    /* ACL-only model: not approved, no tunnel, boot bit still set */
    t = t_start(",preboot=on,preboot-acl-only=on", true);
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, false, false, uuid);
    g_assert_cmphex(w[5] >> 16, ==, 0x0c11);
    g_assert_false(gate_open(t->qts));
    t_stop(t);

    /* the same device in the ACL (sysfs unique_id form) */
    stl_le_p(b, uuid[0]);
    stl_le_p(b + 4, uuid[1]);
    opts = g_strdup_printf(",preboot=on,preboot-acl-only=on,boot-acl="
                           "%02x%02x%02x%02x-%02x%02x-%02x%02x-ffff-"
                           "ffffffffffff",
                           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    t = t_start(opts, true);
    g_assert_true(gate_opens(t->qts));
    {
        g_autofree char *st = endpoint_state(t->qts);

        g_assert_nonnull(strstr(st, "gen=1 "));    /* cold plug */
    }
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, true, false, uuid);
    g_assert_cmphex(w[5] >> 16, ==, 0x0d11);       /* approved + boot */
    /* the ACL read back holds the property's entry */
    {
        uint32_t cmd[33] = { 0x00000018 };

        icm_cmd(t, cmd, 33);
        icm_expect(t, PDF_ICM_RESP, w);
        g_assert_cmphex(w[1], ==, uuid[0]);
        g_assert_cmphex(w[2], ==, uuid[1]);
    }
    /*
     * a hot plug is never auto-approved, but announced with the boot bit
     * while pre-boot is on (R2-T:130.710, 0x0c110210)
     */
    qtest_qmp_device_del_send(t->qts, "d0");
    icm_expect(t, PDF_ICM_EVENT, w);
    qtest_qmp_device_add(t->qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': %s, "
                         "'drive': 'disk0', 'serial': 'QTICM'}", dialect());
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, false, false, uuid);
    g_assert_cmphex(w[5] >> 16, ==, 0x0c11);
    t_stop(t);

    /* pre-boot off: the ACL has no effect (R14) */
    g_free(opts);
    opts = g_strdup_printf(",preboot=off,boot-acl=%02x%02x%02x%02x-%02x%02x-"
                           "%02x%02x-ffff-ffffffffffff",
                           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
    t = t_start(opts, true);
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, false, false, uuid);
    t_stop(t);
}

/* ---- controller power with BIOS Assist (R27, R28) ---- */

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

static uint16_t rp_sltsta(QTestState *qts)
{
    int pos = cfg_rd(qts, 0, RP_DEVFN, 0x34) & 0xfc;

    while ((cfg_rd(qts, 0, RP_DEVFN, pos) & 0xff) != 0x10) {
        pos = (cfg_rd(qts, 0, RP_DEVFN, pos) >> 8) & 0xfc;
    }
    return cfg_rd(qts, 0, RP_DEVFN, pos + 0x18) >> 16;
}

static QTestState *power_start_dev(const char *host_opts, const char *dev)
{
    QTestState *qts = qtest_initf(
        "-machine q35 -global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
        "support=off -drive if=none,id=disk0,file=null-co://,format=raw "
        "-device usb4-tunnel-port,id=tbrp,bus=pcie.0,addr=1c.0,chassis=1,"
        "usb4-dvsec=off "
        "-device usb4-tb3-usp,id=tbusp,bus=tbrp "
        "-device usb4-tb3-dsp,id=tbd0,bus=tbusp,addr=0.0,chassis=2,slot=0 "
        "-device usb4-tb3-tunnel-dsp,id=tp0,bus=tbusp,addr=1.0,chassis=3,"
        "slot=1 "
        "-device usb4-tb3-dsp,id=tbd2,bus=tbusp,addr=2.0,chassis=4,slot=2 "
        "-device usb4-host,id=u4,bus=tbd0,tunnel-port=tp0,"
        "profile=tb3-alpine-ridge%s %s", host_opts, dev ? dev : "");

    /* root port: secondary bus 1 (the switch upstream port) */
    cfg_wr(qts, 0, RP_DEVFN, 0x18, 0x00050100);
    return qts;
}

static QTestState *power_start(const char *host_opts, bool dev)
{
    return power_start_dev(host_opts, dev ?
                           "-device usb4-device,id=d0,bus=u4.0,port=1,"
                           "dialect=tb3,drive=disk0" : NULL);
}

static bool usp_visible(QTestState *qts)
{
    uint32_t id = cfg_rd(qts, 1, 0, 0);

    g_assert(id == 0x15c08086 || id == 0xffffffff);
    return id == 0x15c08086;
}

static void test_power(void)
{
    QTestState *qts;

    /* Assist off: powered with nothing attached (OFF_*_N captures) */
    qts = power_start("", false);
    g_assert_true(usp_visible(qts));
    g_assert_cmphex(rp_sltsta(qts) & 0x40, ==, 0x40);
    qtest_quit(qts);

    /* Assist on, device at power-on: powered (ON_ON with the dock) */
    qts = power_start(",bios-assist=on", true);
    g_assert_true(usp_visible(qts));
    qtest_quit(qts);

    /* Assist on, nothing attached: absent (ON_ON_NO, ON_OFF_N captures) */
    qts = power_start(",bios-assist=on", false);
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_false(usp_visible(qts));
    g_assert_cmphex(rp_sltsta(qts) & 0x40, ==, 0);

    /* a plug powers it up and signals presence on the root port */
    qtest_qmp_device_add(qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'tb3', "
                         "'drive': 'disk0'}");
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_true(usp_visible(qts));
    g_assert_cmphex(rp_sltsta(qts) & 0x48, ==, 0x48);  /* PDS, PDC */

    /* unplug: powered down after the delay (about 35 s, 12.3) */
    qtest_qmp_device_del_send(qts, "d0");
    qtest_clock_step(qts, 30 * 1000 * 1000 * 1000LL);
    g_assert_true(usp_visible(qts));
    qtest_clock_step(qts, 6 * 1000 * 1000 * 1000LL);
    g_assert_false(usp_visible(qts));
    g_assert_cmphex(rp_sltsta(qts) & 0x40, ==, 0);

    /* R28: force power brings it back and holds it */
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': '/machine/peripheral/u4', "
                             "'property': 'force-power', 'value': true}}");
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_true(usp_visible(qts));
    qtest_clock_step(qts, 60 * 1000 * 1000 * 1000LL);
    g_assert_true(usp_visible(qts));
    qtest_quit(qts);
}

static uint16_t rp_exp(QTestState *qts)
{
    int pos = cfg_rd(qts, 0, RP_DEVFN, 0x34) & 0xfc;

    while ((cfg_rd(qts, 0, RP_DEVFN, pos) & 0xff) != 0x10) {
        pos = (cfg_rd(qts, 0, RP_DEVFN, pos) >> 8) & 0xfc;
    }
    return pos;
}

/*
 * Review 2 #2: powered down, the controller's BAR0 does not decode and
 * it cannot master. Buses: root port 1, upstream port 1 -> 2-5, NHI's
 * downstream port 2:0.0 -> 3, NHI at 3:0.0 with BAR0 at 0xe0000000.
 */
static void test_power_mmio(void)
{
    QTestState *qts = power_start(",bios-assist=on", true);
    const uint32_t win = 0xe0f0e000;    /* memory base/limit 0xe0000000+ */

    cfg_wr(qts, 0, RP_DEVFN, 0x20, win);
    cfg_wr(qts, 0, RP_DEVFN, 0x04, 0x6);
    cfg_wr(qts, 1, 0, 0x18, 0x00050201);
    cfg_wr(qts, 1, 0, 0x20, win);
    cfg_wr(qts, 1, 0, 0x04, 0x6);
    cfg_wr(qts, 2, 0, 0x18, 0x00030302);
    cfg_wr(qts, 2, 0, 0x20, win);
    cfg_wr(qts, 2, 0, 0x04, 0x6);
    g_assert_cmphex(cfg_rd(qts, 3, 0, 0), ==, 0x15bf8086);
    cfg_wr(qts, 3, 0, 0x10, 0xe0000000);
    cfg_wr(qts, 3, 0, 0x04, 0x6);
    g_assert_cmphex(qtest_readl(qts, 0xe0039944), ==, 0x800001a1);

    /* unplug, then the power-off delay */
    qtest_qmp_device_del_send(qts, "d0");
    qtest_clock_step(qts, 40 * 1000 * 1000 * 1000LL);
    g_assert_false(usp_visible(qts));
    g_assert_cmphex(qtest_readl(qts, 0xe0039944), !=, 0x800001a1);
    /* a mailbox write must not reach the powered-down controller */
    qtest_writel(qts, 0xe0039904, 0x80000042);
    qtest_quit(qts);
}

/*
 * The power_start() machine driven through ring 0: buses as in
 * test_power_mmio(), the NHI at 3:0.0 with BAR0 assigned by libqos
 * (0xe0000000, inside the bridge windows).
 */
static T *t_start_assist_dev(const char *host_opts, const char *dev)
{
    T *t = g_new0(T, 1);
    const uint32_t win = 0xe0f0e000;

    t->qts = power_start_dev(host_opts, dev);
    cfg_wr(t->qts, 0, RP_DEVFN, 0x20, win);
    cfg_wr(t->qts, 0, RP_DEVFN, 0x04, 0x6);
    cfg_wr(t->qts, 1, 0, 0x18, 0x00050201);
    cfg_wr(t->qts, 1, 0, 0x20, win);
    cfg_wr(t->qts, 1, 0, 0x04, 0x6);
    cfg_wr(t->qts, 2, 0, 0x18, 0x00030302);
    cfg_wr(t->qts, 2, 0, 0x20, win);
    cfg_wr(t->qts, 2, 0, 0x04, 0x6);
    pc_alloc_init(&t->alloc, t->qts, ALLOC_NO_FLAGS);
    t->bus = qpci_new_pc(t->qts, &t->alloc);
    t->dev = qpci_device_find(t->bus, 3 << 8);      /* bus 3, 0.0 */
    g_assert(t->dev);
    g_assert_cmphex(qpci_config_readw(t->dev, PCI_DEVICE_ID), ==, 0x15bf);
    qpci_device_enable(t->dev);
    t->bar = qpci_iomap(t->dev, 0, NULL);
    return t;
}

static T *t_start_assist(const char *host_opts)
{
    return t_start_assist_dev(host_opts, "-device usb4-device,id=d0,"
                              "bus=u4.0,port=1,dialect=tb3,drive=disk0");
}

/*
 * The first driver ready under BIOS Assist: the devices are announced
 * after the 2.77 s hold (ICM-PROTOCOL.md 13.5).
 */
static unsigned icm_expect_assist_event(T *t, uint32_t *w)
{
    icm_expect_none(t);
    qtest_clock_step(t->qts, 2800 * 1000 * 1000LL);
    return icm_expect(t, PDF_ICM_EVENT, w);
}

/* Boot-ACL read (4.6): answered with 33 words, or not at all. */
static bool acl_read_answered(T *t)
{
    uint32_t w[64], cmd[33] = { 0x00000018 };
    unsigned n = 0;

    icm_cmd(t, cmd, 33);
    if (!icm_recv(t, w, &n)) {
        return false;
    }
    g_assert_cmpuint(n, ==, 33);
    g_assert_cmphex(w[0], ==, 0x01000018);
    return true;
}

/*
 * R32 (ICM-PROTOCOL.md 12.3, CAPTURE-VS-LINUX.md C2): with BIOS Assist
 * on, after the last device leaves the firmware answers no ICM command
 * until the controller is powered off; a re-plug before that ends the
 * silence. assist-icm-silence=off keeps it answering.
 */
static void test_assist_silence(void)
{
    uint32_t w[64];
    unsigned n;
    T *t = t_start_assist(",bios-assist=on");

    icm_bind(t, w);
    /* driver-ready flags 0x22 under Assist (R4-T:86.764, AR-27) */
    g_assert_cmphex(w[0], ==, 0x01002203);
    g_assert_cmphex(w[1], ==, 0x28010b60);
    n = icm_expect_assist_event(t, w);
    g_assert_cmpuint(n, ==, 61);
    g_assert_true(acl_read_answered(t));

    /* the disconnect event still arrives (Assist-on trace line 1) */
    qtest_qmp_device_del_send(t->qts, "d0");
    n = icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(n, ==, 2);
    g_assert_cmphex(w[0], ==, 0x01000004);
    /* then nothing is answered, also not after the client's 5 s timeout */
    g_assert_false(acl_read_answered(t));
    qtest_clock_step(t->qts, 5 * 1000 * 1000 * 1000LL);
    icm_expect_none(t);
    g_assert_false(acl_read_answered(t));
    g_assert_true(usp_visible(t->qts));

    /* a device before the power-off: announced, and answers again */
    qtest_qmp_device_add(t->qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'tb3', "
                         "'drive': 'disk0'}");
    n = icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(n, ==, 61);
    g_assert_true(acl_read_answered(t));

    /* last unplug again: silent until the controller disappears */
    qtest_qmp_device_del_send(t->qts, "d0");
    icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_false(acl_read_answered(t));
    qtest_clock_step(t->qts, 36 * 1000 * 1000 * 1000LL);
    g_assert_false(usp_visible(t->qts));
    t_stop(t);

    /* disabled: the model keeps answering until the power-off */
    t = t_start_assist(",bios-assist=on,assist-icm-silence=off");
    icm_bind(t, w);
    icm_expect_assist_event(t, w);
    qtest_qmp_device_del_send(t->qts, "d0");
    icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_true(acl_read_answered(t));
    t_stop(t);

    /* Assist off: never silent (the controller stays powered) */
    t = t_start_assist("");
    icm_bind(t, w);
    g_assert_cmphex(w[0], ==, 0x0100a203);
    icm_expect(t, PDF_ICM_EVENT, w);
    qtest_qmp_device_del_send(t->qts, "d0");
    icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_true(acl_read_answered(t));
    qtest_clock_step(t->qts, 40 * 1000 * 1000 * 1000LL);
    g_assert_true(acl_read_answered(t));
    t_stop(t);
}

static void set_force_power(QTestState *qts, bool on)
{
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': '/machine/peripheral/u4', "
                             "'property': 'force-power', 'value': %i}}", on);
}

/*
 * R32 ends when the controller is wanted again: force power (R28) set
 * during the silence keeps the controller and the firmware answers;
 * clearing it again with nothing attached restarts the silence and the
 * power-off delay. A host interface reset (Spec 12.6.3.1.3) during the
 * silence resets the rings only, not the firmware: commands on the
 * reprogrammed ring stay unanswered.
 */
static void test_assist_silence_recovery(void)
{
    uint32_t w[64];
    T *t = t_start_assist(",bios-assist=on");

    icm_bind(t, w);
    g_assert_cmpuint(icm_expect_assist_event(t, w), ==, 61);
    qtest_qmp_device_del_send(t->qts, "d0");
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, w), ==, 2);
    g_assert_false(acl_read_answered(t));

    /* host interface reset: rings to defaults, the firmware still silent */
    wr(t, HI_RESET, 1);
    g_assert_cmphex(rd(t, TX_CTRL(0)), ==, 0);
    g_assert_cmphex(rd(t, RX_CTRL(0)), ==, 0);
    g_assert_cmphex(rd(t, DMA_MISC), ==, 0x01000012);
    rings_setup(t);
    g_assert_false(acl_read_answered(t));
    icm_expect_none(t);
    g_assert_true(usp_visible(t->qts));

    /* force power: answered again, and no power-off past the delay */
    set_force_power(t->qts, true);
    g_assert_true(acl_read_answered(t));
    qtest_clock_step(t->qts, 40 * 1000 * 1000 * 1000LL);
    g_assert_true(usp_visible(t->qts));
    g_assert_true(acl_read_answered(t));

    /* force power off with nothing attached: silent, then powered off */
    set_force_power(t->qts, false);
    g_assert_false(acl_read_answered(t));
    qtest_clock_step(t->qts, 30 * 1000 * 1000 * 1000LL);
    g_assert_true(usp_visible(t->qts));
    g_assert_false(acl_read_answered(t));
    qtest_clock_step(t->qts, 6 * 1000 * 1000 * 1000LL);
    g_assert_false(usp_visible(t->qts));
    t_stop(t);
}

/*
 * The P14s switch with the NHI at 3:0.0 and the xHCI at 5:0.0 (buses as
 * in test_power_mmio(), xHCI DSP 2:2.0 -> bus 5), and the given device.
 */
static QTestState *switch_start(const char *host_opts, const char *dev)
{
    QTestState *qts = qtest_initf(
        "-machine q35 -global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
        "support=off -drive if=none,id=disk0,file=null-co://,format=raw "
        "-device usb4-tunnel-port,id=tbrp,bus=pcie.0,addr=1c.0,chassis=1,"
        "usb4-dvsec=off "
        "-device usb4-tb3-usp,id=tbusp,bus=tbrp "
        "-device usb4-tb3-dsp,id=tbd0,bus=tbusp,addr=0.0,chassis=2,slot=0 "
        "-device usb4-tb3-tunnel-dsp,id=tp0,bus=tbusp,addr=1.0,chassis=3,"
        "slot=1 "
        "-device usb4-tb3-dsp,id=tbd2,bus=tbusp,addr=2.0,chassis=4,slot=2 "
        "-device usb4-host,id=u4,bus=tbd0,tunnel-port=tp0,xhci=tbx,"
        "profile=tb3-alpine-ridge%s "
        "-device usb4-tb3-xhci,id=tbx,bus=tbd2,addr=0.0 "
        "-device usb4-device,id=d0,bus=u4.0,port=1,drive=disk0,%s",
        host_opts, dev);

    cfg_wr(qts, 0, RP_DEVFN, 0x18, 0x00050100);
    cfg_wr(qts, 1, 0, 0x18, 0x00050201);
    cfg_wr(qts, 2, QPCI_DEVFN(0, 0), 0x18, 0x00030302);
    cfg_wr(qts, 2, QPCI_DEVFN(1, 0), 0x18, 0x00040402);
    cfg_wr(qts, 2, QPCI_DEVFN(2, 0), 0x18, 0x00050502);
    return qts;
}

/* Does the xHCI at 5:0.0 have a sizable BAR0 (resources possible)? */
static bool xhci_bar0_sizable(QTestState *qts)
{
    cfg_wr(qts, 5, 0, 0x10, 0xffffffff);
    return cfg_rd(qts, 5, 0, 0x10) != 0;
}

/*
 * R30, R33 (ICM-PROTOCOL.md 13.1): which controller functions the
 * firmware shows under BIOS Assist, per attached device and pre-boot.
 */
static void test_assist_functions(void)
{
    QTestState *qts;

    /*
     * Assist on, pre-boot off, the ORICO: NHI hidden, the xHCI present
     * but without resources (W98 A1P0_OR command 0, BARs 0, line 0xff;
     * R3-D:1.148), the ORICO a USB device on it, unusable.
     */
    qts = switch_start(",bios-assist=on", "dialect=usb4,device-model=asm2464");
    g_assert_cmphex(cfg_rd(qts, 3, 0, 0), ==, 0xffffffff);
    g_assert_cmphex(cfg_rd(qts, 5, 0, 0), ==, 0x15c18086);
    g_assert_false(xhci_bar0_sizable(qts));
    cfg_wr(qts, 5, 0, 0x04, 0x0007);
    g_assert_cmphex(cfg_rd(qts, 5, 0, 0x04) & 0x7, ==, 0);
    g_assert_cmphex(cfg_rd(qts, 5, 0, 0x3c) & 0xff, ==, 0xff);
    g_assert_true(usb_fallback_on_xhci(qts));
    /* the NHI stays hidden for the session */
    qtest_clock_step(qts, 30 * SEC);
    g_assert_cmphex(cfg_rd(qts, 3, 0, 0), ==, 0xffffffff);
    qtest_quit(qts);

    /* the same with the TS3 Plus dock: NHI present, xHCI hidden (12.3) */
    qts = switch_start(",bios-assist=on", "dialect=tb3");
    g_assert_cmphex(cfg_rd(qts, 3, 0, 0), ==, 0x15bf8086);
    g_assert_cmphex(cfg_rd(qts, 5, 0, 0), ==, 0xffffffff);
    qtest_quit(qts);

    /* Assist on, pre-boot on, the ORICO: NHI present, xHCI hidden (R4) */
    qts = switch_start(",bios-assist=on,preboot=on",
                       "dialect=usb4,device-model=asm2464");
    g_assert_cmphex(cfg_rd(qts, 3, 0, 0), ==, 0x15bf8086);
    g_assert_cmphex(cfg_rd(qts, 5, 0, 0), ==, 0xffffffff);
    g_assert_false(usb_fallback_on_xhci(qts));
    qtest_quit(qts);

    /*
     * Assist off, pre-boot off, the ORICO: both present, the xHCI usable
     * with the ORICO on it (R1)
     */
    qts = switch_start("", "dialect=usb4,device-model=asm2464");
    g_assert_cmphex(cfg_rd(qts, 3, 0, 0), ==, 0x15bf8086);
    g_assert_cmphex(cfg_rd(qts, 5, 0, 0), ==, 0x15c18086);
    g_assert_true(xhci_bar0_sizable(qts));
    g_assert_true(usb_fallback_on_xhci(qts));
    qtest_quit(qts);
}

/*
 * R10 with the observed timing (ICM-PROTOCOL.md 13.3, R2): the ORICO's
 * tunnel link is up 89 ms after the approve request, the response comes
 * after 383 ms; a second approve meanwhile fails; an unplug before the
 * response fails the approve.
 */
static void test_approve_timing(void)
{
    uint32_t w[64];
    unsigned id;
    T *t = t_start_dev(",approve-link-ms=89,approve-resp-ms=383", NULL,
                       NULL);

    icm_bind(t, w);
    orico_add(t);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, w), ==, 61);
    id = (w[5] >> 8) & 0xff;
    {
        uint32_t cmd[6] = { 0x00000004, 0x70912700, 0x174c608e,
                            0xffffffff, 0xffffffff, 0x10 | (id << 8) };

        icm_cmd(t, cmd, 6);
        icm_expect_none(t);
        g_assert_false(gate_open(t->qts));
        qtest_clock_step(t->qts, 88 * 1000 * 1000);
        g_assert_false(gate_open(t->qts));
        qtest_clock_step(t->qts, 2 * 1000 * 1000);
        g_assert_true(gate_open(t->qts));
        icm_cmd(t, cmd, 6);
        icm_expect(t, PDF_ICM_RESP, w);
        g_assert_cmphex(w[0], ==, 0x01000104);
        qtest_clock_step(t->qts, 292 * 1000 * 1000);
        icm_expect_none(t);
        qtest_clock_step(t->qts, 2 * 1000 * 1000);
        g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 6);
        g_assert_cmphex(w[0], ==, 0x01000004);
    }

    /* unplugged while the approve is processed: the approve fails */
    qtest_qmp_device_del_send(t->qts, "d0");
    icm_expect(t, PDF_ICM_EVENT, w);
    orico_add(t);
    icm_expect(t, PDF_ICM_EVENT, w);
    id = (w[5] >> 8) & 0xff;
    {
        uint32_t cmd[6] = { 0x00000004, 0x70912700, 0x174c608e,
                            0xffffffff, 0xffffffff, 0x10 | (id << 8) };

        icm_cmd(t, cmd, 6);
        qtest_qmp_device_del_send(t->qts, "d0");
        icm_expect(t, PDF_ICM_EVENT, w);
        qtest_clock_step(t->qts, 400 * 1000 * 1000);
        icm_expect(t, PDF_ICM_RESP, w);
        g_assert_cmphex(w[0], ==, 0x01000104);
        g_assert_false(gate_open(t->qts));
    }

    /*
     * Unplugged and a replacement plugged in before the tunnel step: the
     * pending approve belongs to the old connection and must neither
     * tunnel the new device nor report success.
     */
    orico_add(t);
    icm_expect(t, PDF_ICM_EVENT, w);
    id = (w[5] >> 8) & 0xff;
    {
        uint32_t cmd[6] = { 0x00000004, 0x70912700, 0x174c608e,
                            0xffffffff, 0xffffffff, 0x10 | (id << 8) };

        icm_cmd(t, cmd, 6);
        qtest_clock_step(t->qts, 10 * 1000 * 1000);
        qtest_qmp_device_del_send(t->qts, "d0");
        icm_expect(t, PDF_ICM_EVENT, w);
        orico_add(t);
        icm_expect(t, PDF_ICM_EVENT, w);
        qtest_clock_step(t->qts, 400 * 1000 * 1000);
        icm_expect(t, PDF_ICM_RESP, w);
        g_assert_cmphex(w[0], ==, 0x01000104);
        g_assert_false(gate_open(t->qts));
        icm_expect_none(t);
    }

    /*
     * Disconnect PCIe paths (mailbox 0x06) during the approve: the
     * tunnel stays down, before and after the link step, and the
     * approve fails.
     */
    qtest_qmp_device_del_send(t->qts, "d0");
    icm_expect(t, PDF_ICM_EVENT, w);
    orico_add(t);
    icm_expect(t, PDF_ICM_EVENT, w);
    id = (w[5] >> 8) & 0xff;
    {
        uint32_t cmd[6] = { 0x00000004, 0x70912700, 0x174c608e,
                            0xffffffff, 0xffffffff, 0x10 | (id << 8) };

        icm_cmd(t, cmd, 6);
        qtest_clock_step(t->qts, 10 * 1000 * 1000);
        g_assert_cmphex(mailbox(t, 0x06), ==, 0x06);
        qtest_clock_step(t->qts, 100 * 1000 * 1000);
        g_assert_false(gate_open(t->qts));
        qtest_clock_step(t->qts, 300 * 1000 * 1000);
        icm_expect(t, PDF_ICM_RESP, w);
        g_assert_cmphex(w[0], ==, 0x01000104);
        g_assert_false(gate_open(t->qts));

        /* after the link step and before the response: the same */
        cmd[0] = 0x00000004;
        icm_cmd(t, cmd, 6);
        qtest_clock_step(t->qts, 100 * 1000 * 1000);
        g_assert_true(gate_open(t->qts));
        g_assert_cmphex(mailbox(t, 0x06), ==, 0x06);
        g_assert_false(gate_open(t->qts));
        qtest_clock_step(t->qts, 300 * 1000 * 1000);
        icm_expect(t, PDF_ICM_RESP, w);
        g_assert_cmphex(w[0], ==, 0x01000104);
        g_assert_false(gate_open(t->qts));
    }
    t_stop(t);
}

/*
 * More config requests than the hold queue takes (review P2): the TX
 * ring stops advancing instead of dropping requests, and when the hold
 * ends every request is answered in order.
 */
static void test_ready_hold_backpressure(void)
{
    uint32_t w[64];
    unsigned n, ci;
    T *t = t_start_assist_dev(",bios-assist=on,preboot=on",
                              "-device usb4-device,id=d0,bus=u4.0,port=1,"
                              "dialect=usb4,device-model=asm2464,"
                              "drive=disk0");

    icm_bind(t, w);
    /* 20 reads of host router dwords 0-19 while the firmware holds */
    for (unsigned i = 0; i < 20; i++) {
        uint32_t f[3] = { 0, 0, i | (1u << 13) | (2u << 25) };

        tx_frame(t, 1, f, 3);
    }
    /* 16 taken, 4 descriptors pending: the consumer index stopped */
    ci = rd(t, TX_RING(0) + RING_INDEX) & 0xffff;
    g_assert_cmpuint(ci, ==, (t->tx_pi + RING_N - 4) % RING_N);
    icm_expect_none(t);
    qtest_clock_step(t->qts, 2800 * 1000 * 1000LL);
    g_assert_cmpuint(rd(t, TX_RING(0) + RING_INDEX) & 0xffff, ==, t->tx_pi);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(n, ==, 61);
    for (unsigned i = 0; i < 20; i++) {
        g_assert_cmpuint(icm_expect(t, 1, w), ==, 4);
        g_assert_cmphex(w[2] & 0x1fff, ==, i);
    }
    icm_expect_none(t);
    t_stop(t);
}

/*
 * Review: driver unload (mailbox 0x07) while the hold queue is full and
 * a driver ready waits behind pending config descriptors. Ending the
 * hold resumes the TX ring at once and the driver ready announces the
 * device; the unload must not then forget that announcement, or the
 * later unplug sends no device disconnected.
 */
static void test_ready_hold_unload(void)
{
    uint32_t w[64], dr = 0x00000003;
    unsigned n, got_event = 0, got_dr = 0, got_rd = 0;
    T *t = t_start_assist_dev(",bios-assist=on,preboot=on",
                              "-device usb4-device,id=d0,bus=u4.0,port=1,"
                              "dialect=usb4,device-model=asm2464,"
                              "drive=disk0");

    icm_bind(t, w);
    for (unsigned i = 0; i < 18; i++) {
        uint32_t f[3] = { 0, 0, i | (1u << 13) | (2u << 25) };

        tx_frame(t, 1, f, 3);
    }
    icm_cmd(t, &dr, 1);             /* pending behind two reads */
    icm_expect_none(t);
    g_assert_cmphex(mailbox(t, 0x07), ==, 0x07);
    for (;;) {
        unsigned pdf = icm_recv(t, w, &n);

        if (!pdf) {
            break;
        }
        got_rd += pdf == 1;
        got_dr += pdf == PDF_ICM_RESP && w[0] == 0x01002203;
        got_event += pdf == PDF_ICM_EVENT && n == 61;
    }
    g_assert_cmpuint(got_rd, ==, 18);
    g_assert_cmpuint(got_dr, ==, 1);
    g_assert_cmpuint(got_event, ==, 1);

    /* the announced device's unplug is reported */
    qtest_qmp_device_del_send(t->qts, "d0");
    n = icm_expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(n, ==, 2);
    g_assert_cmphex(w[1], ==, 0x00110000);
    t_stop(t);
}

/*
 * R27, R32 (ICM-PROTOCOL.md 13.4): after the ORICO left the controller
 * was powered off 10.4-11.4 s later, not 35 s as after the dock.
 * power-off-delay-usb4-ms applies when a USB4 device left last.
 */
static void test_power_off_usb4(void)
{
    const char *orico = "-device usb4-device,id=d0,bus=u4.0,port=1,"
                        "dialect=usb4,device-model=asm2464,drive=disk0";
    QTestState *qts;

    qts = power_start_dev(",bios-assist=on,preboot=on,"
                          "power-off-delay-usb4-ms=11000", orico);
    g_assert_true(usp_visible(qts));
    qtest_qmp_device_del_send(qts, "d0");
    qtest_clock_step(qts, 10 * SEC);
    g_assert_true(usp_visible(qts));
    qtest_clock_step(qts, 2 * SEC);
    g_assert_false(usp_visible(qts));
    qtest_quit(qts);

    /* default 0: the general 35 s delay */
    qts = power_start_dev(",bios-assist=on,preboot=on", orico);
    qtest_qmp_device_del_send(qts, "d0");
    qtest_clock_step(qts, 30 * SEC);
    g_assert_true(usp_visible(qts));
    qtest_clock_step(qts, 6 * SEC);
    g_assert_false(usp_visible(qts));
    qtest_quit(qts);

    /* the dock leaving last keeps 35 s */
    qts = power_start(",bios-assist=on,power-off-delay-usb4-ms=11000", true);
    qtest_qmp_device_del_send(qts, "d0");
    qtest_clock_step(qts, 30 * SEC);
    g_assert_true(usp_visible(qts));
    qtest_quit(qts);
}

/* Router config read of route 0, dword 0 (the client's host poll, 4.1) */
static void host_poll_send(T *t)
{
    uint32_t f[3] = { 0, 0, 0 | (1u << 13) | (2u << 25) };

    tx_frame(t, 1, f, 3);
}

/*
 * R8 (ICM-PROTOCOL.md 6.2, 13.5): after driver ready the firmware holds
 * config requests while it announces attached devices, then serves
 * them: 2.77 s at the first driver ready under BIOS Assist (R4), the
 * ready-hold-ms value on later ones (580 ms with the dock, 6.2), at once
 * with nothing to announce. Under Assist and pre-boot the ORICO's link
 * is one lane (R4: flags 0x88).
 */
static void test_ready_hold(void)
{
    uint32_t w[64];
    unsigned n;
    T *t = t_start_assist_dev(",bios-assist=on,preboot=on",
                              "-device usb4-device,id=d0,bus=u4.0,port=1,"
                              "dialect=usb4,device-model=asm2464,"
                              "drive=disk0");

    icm_bind(t, w);
    g_assert_cmphex(w[0], ==, 0x01002203);
    host_poll_send(t);
    qtest_clock_step(t->qts, 2700 * 1000 * 1000LL);
    icm_expect_none(t);
    qtest_clock_step(t->qts, 100 * 1000 * 1000LL);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected_orico(w, n, 0x88, 0x0d11);
    /* then the held poll is answered */
    g_assert_cmpuint(icm_expect(t, 1, w), ==, 4);
    g_assert_cmphex(w[3], ==, 0x15c08086);

    /* a rebind: no hold by default (ready-hold-ms=0) */
    rings_stop(t);
    mailbox(t, 0x07);
    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected_orico(w, n, 0x88, 0x0d11);
    t_stop(t);

    /* Assist off: no first hold, the rebind hold as configured */
    t = t_start(",ready-hold-ms=580", true);
    icm_bind(t, w);
    icm_expect(t, PDF_ICM_EVENT, w);
    rings_stop(t);
    mailbox(t, 0x07);
    icm_bind(t, w);
    host_poll_send(t);
    qtest_clock_step(t->qts, 500 * 1000 * 1000LL);
    icm_expect_none(t);
    qtest_clock_step(t->qts, 100 * 1000 * 1000LL);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_EVENT, w), ==, 61);
    g_assert_cmpuint(icm_expect(t, 1, w), ==, 4);
    t_stop(t);

    /* nothing to announce: answered at once (6.6) */
    t = t_start(",first-ready-hold-ms=2770", false);
    icm_bind(t, w);
    host_poll_send(t);
    g_assert_cmpuint(icm_expect(t, 1, w), ==, 4);
    t_stop(t);
}

/*
 * Review 2 #1: removing the controller's switch below the root port
 * (device_del of the upstream port, the guest powering the slot off)
 * must not crash, whatever the device order of the teardown.
 */
static void test_controller_removal(void)
{
    QTestState *qts = power_start(",security=none", true);
    uint16_t exp = rp_exp(qts);
    QDict *rsp;

    g_assert_true(usp_visible(qts));
    qtest_qmp_device_del_send(qts, "tbusp");
    /* the guest's answer: slot power off, power indicator off */
    cfg_wr(qts, 0, RP_DEVFN, exp + 0x18,
           (cfg_rd(qts, 0, RP_DEVFN, exp + 0x18) & ~0x3ffu) | 0x7c0);
    qtest_clock_step(qts, 1000 * 1000 * 1000LL);
    qtest_qmp_eventwait(qts, "DEVICE_DELETED");
    rsp = qtest_qmp(qts, "{'execute': 'query-status'}");
    g_assert_true(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    qtest_quit(qts);
}

/* bridge topology with a chosen device order (review 2 #5, #6) */
static QTestState *order_start(const char *order, const char *acl)
{
    const char *host = "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,"
                       "tunnel-port=tp0,profile=tb3-alpine-ridge,"
                       "preboot=on,preboot-acl-only=on";
    const char *tp = "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                     "chassis=1,settle-ms=200";
    const char *dev = "-device usb4-device,id=d0,bus=u4.0,port=1,"
                      "dialect=tb3,drive=disk0,serial=QTICM";
    QTestState *qts;

    if (!strcmp(order, "host-dev-tp")) {
        qts = qtest_initf("-machine q35 -global ICH9-LPC.acpi-pci-hotplug-"
                          "with-bridge-support=off -drive if=none,id=disk0,"
                          "file=null-co://,format=raw %s,boot-acl=%s %s %s",
                          host, acl, dev, tp);
    } else {
        qts = qtest_initf("-machine q35 -global ICH9-LPC.acpi-pci-hotplug-"
                          "with-bridge-support=off -drive if=none,id=disk0,"
                          "file=null-co://,format=raw %s %s,boot-acl=%s",
                          tp, host, acl);
    }
    return qts;
}

static char *learn_acl(void)
{
    uint32_t w[64], uuid[4];
    uint8_t b[8];
    unsigned n;
    T *t = t_start(NULL, true);

    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, false, false, uuid);
    t_stop(t);
    stl_le_p(b, uuid[0]);
    stl_le_p(b + 4, uuid[1]);
    return g_strdup_printf("%02x%02x%02x%02x-%02x%02x-%02x%02x-ffff-"
                           "ffffffffffff", b[0], b[1], b[2], b[3], b[4],
                           b[5], b[6], b[7]);
}

static bool nvme_cold_and_visible(QTestState *qts)
{
    g_autofree char *st = endpoint_state(qts);

    /* tunnel port at 0:3.0 -> bus 1, the NVMe at 1:0.0 */
    qtest_outl(qts, 0xcf8, 0x80000000 | (QPCI_DEVFN(3, 0) << 8) | 0x18);
    qtest_outl(qts, 0xcfc, 0x00010100);
    return strstr(st, "gate=open") && cfg_rd(qts, 1, 0, 0) == 0x00101b36;
}

/* Review 2 #5: pre-boot approval whatever the device order */
static void test_preboot_order(void)
{
    g_autofree char *acl = learn_acl();
    QTestState *qts = order_start("host-dev-tp", acl);

    g_assert_true(nvme_cold_and_visible(qts));
    qtest_quit(qts);
}

/* Review 2 #6: pre-boot on a later machine reset is a cold insertion */
static void test_preboot_reset(void)
{
    g_autofree char *acl = learn_acl();
    QTestState *qts = order_start("tp-host", acl);

    g_assert_false(nvme_cold_and_visible(qts));
    qtest_qmp_device_add(qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'tb3', "
                         "'drive': 'disk0', 'serial': 'QTICM'}");
    qtest_qmp_assert_success(qts, "{'execute': 'system_reset'}");
    qtest_qmp_eventwait(qts, "RESET");
    g_assert_true(nvme_cold_and_visible(qts));
    qtest_quit(qts);
}

/*
 * Review 3 #2: a replacement endpoint pending behind an obsolete one
 * (removal held, device router detached and reconnected) is still cold
 * at the next machine reset: the old occupant is removed and the new one
 * inserted before the reset returns.
 */
static void test_reset_pending_removal(void)
{
    QTestState *qts = qtest_initf(
        "-machine q35 -global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
        "support=off -drive if=none,id=disk0,file=null-co://,format=raw "
        "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,chassis=1,"
        "settle-ms=200 "
        "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,tunnel-port=tp0,"
        "profile=tb3-alpine-ridge,security=none "
        "-device usb4-device,id=d0,bus=u4.0,port=1,dialect=tb3,"
        "drive=disk0,serial=QTICM");
    g_autofree char *st = NULL;

    g_assert_true(nvme_cold_and_visible(qts));
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': '/machine/peripheral/tp0', "
                             "'property': 'x-hold-deferred', 'value': true}}");
    qtest_qmp_device_del_send(qts, "d0");
    qtest_qmp_device_add(qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'tb3', "
                         "'drive': 'disk0', 'serial': 'QTICM'}");
    st = endpoint_state(qts);
    g_assert_nonnull(strstr(st, "gate=closed"));
    qtest_qmp_assert_success(qts, "{'execute': 'system_reset'}");
    qtest_qmp_eventwait(qts, "RESET");
    g_assert_true(nvme_cold_and_visible(qts));
    g_free(st);
    st = endpoint_state(qts);
    g_assert_nonnull(strstr(st, "gen=2 "));
    qtest_quit(qts);
}

/*
 * R34, the P14s 07:45 run (captures/P14S-SUSPEND-2026-10-23.md 10): the
 * Linux client's system suspend is rings stopped, mailbox 0x05 (save
 * devices), 0x07; the resume is driver ready. Across s2idle (no reset)
 * the tunnel stays up and the saved device is re-announced approved with
 * connection id 0 and the boot bit clear (0x09110010, S3b-T:206.870).
 * Across S3 the controller loses power (the machine's wakeup reset): the
 * firmware tunnels the saved device again within the reset, so the
 * endpoint is kept, and announces it as after s2idle (S3b-T:228.950).
 */
#define PMBASE              0x600

static void s3_cycle(QTestState *qts)
{
    /* ACPI S3 through the ICH9 PM1 control register, then the wakeup */
    cfg_wr(qts, 0, QPCI_DEVFN(0x1f, 0), 0x40, PMBASE | 1);
    cfg_wr(qts, 0, QPCI_DEVFN(0x1f, 0), 0x44, 0x80);
    qtest_outw(qts, PMBASE + 4, (1u << 10) | (1u << 13));
    qtest_qmp_eventwait(qts, "SUSPEND");
    qtest_qmp_assert_success(qts, "{'execute': 'system_wakeup'}");
    qtest_qmp_eventwait(qts, "WAKEUP");
}

/* The client's system suspend: rings off, 0x05 if @save, then 0x07. */
static void client_suspend(T *t, bool save)
{
    rings_stop(t);
    if (save) {
        g_assert_cmphex(mailbox(t, 0x05), ==, 0x05);
    }
    g_assert_cmphex(mailbox(t, 0x07), ==, 0x07);
}

/* After the wakeup reset: the NHI's BARs and Command are back to 0. */
static void nhi_remap(T *t)
{
    qpci_device_enable(t->dev);
    qpci_iounmap(t->dev, t->bar);
    t->bar = qpci_iomap(t->dev, 0, NULL);
    t->tx_pi = t->rx_ci = t->rx_next = 0;
}

/* Bind and expect the device announced as given; returns word 5. */
static uint32_t bind_announced(T *t, bool approved, uint32_t *uuid)
{
    uint32_t w[64];
    unsigned n;

    icm_bind(t, w);
    n = icm_expect(t, PDF_ICM_EVENT, w);
    check_connected(w, n, approved, false, uuid);
    icm_expect_none(t);
    return w[5];
}

static void test_save_devices(void)
{
    uint32_t uuid[4], uuid2[4], cmd[6], w[64];
    g_autofree char *ep = NULL, *ep2 = NULL;
    T *t = t_start(",preboot=on", true);

    /* pre-boot tunnel: approved, boot bit, a fresh connection id */
    g_assert_true(gate_opens(t->qts));
    ep = endpoint_state(t->qts);
    g_assert_cmphex(bind_announced(t, true, uuid) >> 16, ==, 0x0d11);

    /* s2idle: no reset; approved, id 0, boot clear, tunnel kept */
    client_suspend(t, true);
    g_assert_true(gate_open(t->qts));
    g_assert_cmphex(bind_announced(t, true, uuid2), ==, 0x09110010);
    g_assert_cmpmem(uuid2, 16, uuid, 16);
    ep2 = endpoint_state(t->qts);
    g_assert_cmpstr(ep2, ==, ep);

    /* S3: the wakeup reset; tunnelled again in it, the endpoint kept */
    client_suspend(t, true);
    s3_cycle(t->qts);
    nhi_remap(t);
    g_assert_cmphex(rd(t, OUTMAIL), ==, 0x800003f0);
    g_assert_true(gate_open(t->qts));
    g_free(ep2);
    ep2 = endpoint_state(t->qts);
    g_assert_cmpstr(ep2, ==, ep);
    g_assert_cmphex(bind_announced(t, true, uuid2), ==, 0x09110010);
    g_assert_cmpmem(uuid2, 16, uuid, 16);

    /* a second S3 without 0x05: no restore, a new approve is needed */
    client_suspend(t, false);
    s3_cycle(t->qts);
    nhi_remap(t);
    g_assert_false(gate_open(t->qts));
    /* R25: with pre-boot support on every announcement has the boot bit */
    g_assert_cmphex(bind_announced(t, false, uuid2) >> 16, ==, 0x0c11);
    t_stop(t);

    /* no pre-boot: approved by the client, then S3 with the save */
    t = t_start(NULL, true);
    icm_bind(t, w);
    {
        unsigned n = icm_expect(t, PDF_ICM_EVENT, w);
        unsigned id = check_connected(w, n, false, false, uuid);

        cmd[0] = 0x00000004;
        memcpy(&cmd[1], uuid, 16);
        cmd[5] = 0x10 | (id << 8);
        icm_cmd(t, cmd, 6);
        g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 6);
        g_assert_cmphex(w[0], ==, 0x01000004);
    }
    wait_stage(t->qts, "inserted");
    g_assert_true(gate_open(t->qts));
    g_free(ep);
    ep = endpoint_state(t->qts);
    client_suspend(t, true);
    s3_cycle(t->qts);
    nhi_remap(t);
    g_assert_true(gate_open(t->qts));
    g_free(ep2);
    ep2 = endpoint_state(t->qts);
    g_assert_cmpstr(ep2, ==, ep);
    g_assert_cmphex(bind_announced(t, true, uuid2), ==, 0x09110010);

    /* a cold reset forgets the save: no pre-boot, so not approved */
    client_suspend(t, true);
    qtest_qmp_assert_success(t->qts, "{'execute': 'system_reset'}");
    qtest_qmp_eventwait(t->qts, "RESET");
    nhi_remap(t);
    g_assert_cmphex(bind_announced(t, false, uuid2) >> 16, ==, 0x0811);
    g_assert_false(gate_open(t->qts));
    t_stop(t);
}

/*
 * R7, R24 (ICM-PROTOCOL.md 1, 10.2): the captured MSI-X layout, all 16
 * vectors usable through the vector allocation registers (Windows
 * allocated all 16 on the real controller), and the auto-clear bit on
 * each of them.
 */
static void msix_entry(T *t, unsigned v, uint64_t addr, uint32_t data,
                       bool masked)
{
    uint64_t e = t->dev->msix_table_off + 16 * v;

    qpci_io_writel(t->dev, t->dev->msix_table_bar, e + 0, (uint32_t)addr);
    qpci_io_writel(t->dev, t->dev->msix_table_bar, e + 4, addr >> 32);
    qpci_io_writel(t->dev, t->dev->msix_table_bar, e + 8, data);
    qpci_io_writel(t->dev, t->dev->msix_table_bar, e + 12, masked);
}

static void test_msix_vectors(void)
{
    uint32_t w[64], dr = 0x00000003, bar1;
    uint64_t msg;
    T *t = t_start(NULL, false);

    /* MSI-X at 0xa0, 16 entries, table at BAR1 + 0, PBA at BAR1 + 0xfa0 */
    g_assert_cmpuint(qpci_find_capability(t->dev, PCI_CAP_ID_MSIX, 0), ==,
                     0xa0);
    g_assert_cmphex(qpci_config_readw(t->dev, 0xa0 + PCI_MSIX_FLAGS) &
                    PCI_MSIX_FLAGS_QSIZE, ==, 15);
    g_assert_cmphex(qpci_config_readl(t->dev, 0xa0 + PCI_MSIX_TABLE), ==,
                    0x00000001);
    g_assert_cmphex(qpci_config_readl(t->dev, 0xa0 + PCI_MSIX_PBA), ==,
                    0x00000fa1);
    /* BAR1: 4 KiB, 32-bit memory (10.2) */
    bar1 = qpci_config_readl(t->dev, PCI_BASE_ADDRESS_1);
    qpci_config_writel(t->dev, PCI_BASE_ADDRESS_1, 0xffffffff);
    g_assert_cmphex(qpci_config_readl(t->dev, PCI_BASE_ADDRESS_1), ==,
                    0xfffff000);
    qpci_config_writel(t->dev, PCI_BASE_ADDRESS_1, bar1);

    qpci_msix_enable(t->dev);
    g_assert_cmpuint(qpci_msix_table_size(t->dev), ==, 16);
    msg = guest_alloc(&t->alloc, 16 * 4);
    for (unsigned v = 0; v < 16; v++) {
        qtest_writel(t->qts, msg + 4 * v, 0);
        msix_entry(t, v, msg + 4 * v, 0x100 + v, false);
    }
    rings_setup(t);
    wr(t, IMR0, 1u << 12);                  /* RX ring 0 only */
    wr(t, DMA_MISC, 0x01000016);            /* auto-clear (R7) */

    /* RX ring 0 (cause 12) on each vector in turn (0x38c44 bits 19:16) */
    for (unsigned v = 0; v < 16; v++) {
        wr(t, 0x38c44, v << 16);
        icm_cmd(t, &dr, 1);
        for (unsigned u = 0; u < 16; u++) {
            g_assert_cmphex(qtest_readl(t->qts, msg + 4 * u), ==,
                            u <= v ? 0x100 + u : 0);
        }
        g_assert_cmphex(rd(t, ISR0) & (1u << 12), ==, 0);
        g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 2);
    }

    /*
     * Two causes on two vectors at once: TX ring 0 (cause 0, 0x38c40
     * bits 3:0) on 15, RX ring 0 on 3; each delivery clears only its own
     * status bit, so with 15 masked the TX bit stays pending.
     */
    for (unsigned v = 0; v < 16; v++) {
        qtest_writel(t->qts, msg + 4 * v, 0);
    }
    wr(t, IMR0, (1u << 0) | (1u << 12));
    wr(t, 0x38c40, 15);
    wr(t, 0x38c44, 3 << 16);
    msix_entry(t, 15, msg + 4 * 15, 0x10f, true);
    icm_cmd(t, &dr, 1);
    g_assert_cmphex(qtest_readl(t->qts, msg + 4 * 3), ==, 0x103);
    g_assert_cmphex(qtest_readl(t->qts, msg + 4 * 15), ==, 0);
    g_assert_cmphex(qtest_readl(t->qts, msg), ==, 0);
    /* unmasking delivers the pending TX message and clears its bit */
    msix_entry(t, 15, msg + 4 * 15, 0x10f, false);
    g_assert_cmphex(qtest_readl(t->qts, msg + 4 * 15), ==, 0x10f);
    g_assert_cmphex(rd(t, ISR0) & ((1u << 0) | (1u << 12)), ==, 0);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 2);

    /*
     * The Windows driver's way (auto-clear off, R6 note in usb4-host.c):
     * mask through 0x38208, clear through 0x37808 (TX) / 0x3780c (RX,
     * bit = interrupt index), unmask through 0x38210; the unmask then
     * sends nothing.
     */
    wr(t, DMA_MISC, 0x01000012);
    wr(t, 0x38c40, 0);
    wr(t, 0x38c44, 0);
    qtest_writel(t->qts, msg, 0);
    icm_cmd(t, &dr, 1);
    g_assert_cmphex(qtest_readl(t->qts, msg), ==, 0x100);
    qtest_writel(t->qts, msg, 0);
    wr(t, 0x38208, (1u << 0) | (1u << 12));
    wr(t, 0x37808, 1u << 0);
    wr(t, 0x3780c, 1u << 12);
    wr(t, 0x38210, (1u << 0) | (1u << 12));
    g_assert_cmphex(qtest_readl(t->qts, msg), ==, 0);
    g_assert_cmpuint(icm_expect(t, PDF_ICM_RESP, w), ==, 2);
    t_stop(t);
}

/*
 * R29 (ICM-PROTOCOL.md 1, 10.1): on q35 the NHI and the controller's
 * switch ports carry a Device Serial Number capability with one value.
 * Extended config space through MMCONFIG (q35 PCIEXBAR), with bus numbers
 * assigned here since no firmware runs.
 */
#define MMCFG                0xb0000000ULL

static uint64_t ecam(int bus, int devfn, int off)
{
    return MMCFG + ((uint64_t)bus << 20) + (devfn << 12) + off;
}

static void ecam_buses(QTestState *qts, int bus, int devfn, int sec, int sub)
{
    qtest_writel(qts, ecam(bus, devfn, PCI_PRIMARY_BUS),
                 bus | (sec << 8) | (sub << 16));
}

/* The DSN of a function (0: none), walking its extended capabilities */
static uint64_t ecam_dsn(QTestState *qts, int bus, int devfn)
{
    unsigned off = 0x100;

    for (int n = 0; off && n < 32; n++) {
        uint32_t h = qtest_readl(qts, ecam(bus, devfn, off));

        if (h == 0 || h == 0xffffffff) {
            return 0;
        }
        if ((h & 0xffff) == PCI_EXT_CAP_ID_DSN) {
            g_assert_cmpuint((h >> 16) & 0xf, ==, 1);
            return qtest_readl(qts, ecam(bus, devfn, off + 4)) |
                   (uint64_t)qtest_readl(qts, ecam(bus, devfn, off + 8)) << 32;
        }
        off = h >> 20;
    }
    return 0;
}

static QTestState *dsn_start(const char *host_opts, const char *port_opts)
{
    QTestState *qts = qtest_initf(
        "-machine q35 "
        "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
        "-device usb4-tunnel-port,id=tbrp,bus=pcie.0,addr=0x1c,chassis=1,"
        "slot=1,usb4-dvsec=off "
        "-device usb4-tb3-usp,id=tbusp,bus=tbrp%s "
        "-device usb4-tb3-dsp,id=tbd0,bus=tbusp,addr=0.0,chassis=2,slot=0%s "
        "-device usb4-tb3-tunnel-dsp,id=tp0,bus=tbusp,addr=1.0,chassis=3,"
        "slot=1%s "
        "-device usb4-host,id=u4,bus=tbd0,addr=0.0,tunnel-port=tp0,"
        "profile=tb3-alpine-ridge%s",
        port_opts, port_opts, port_opts, host_opts);
    QPCIBus *bus;
    QPCIDevice *mch;
    QGuestAllocator alloc;

    pc_alloc_init(&alloc, qts, ALLOC_NO_FLAGS);
    bus = qpci_new_pc(qts, &alloc);
    mch = qpci_device_find(bus, 0);
    qpci_config_writel(mch, 0x64, 0);
    qpci_config_writel(mch, 0x60, (uint32_t)MMCFG | 1);
    g_free(mch);
    qpci_free_pc(bus);
    alloc_destroy(&alloc);
    /* root port 0:1c.0 -> bus 1 (usp) -> bus 2 (dsps) -> bus 3 (NHI) */
    ecam_buses(qts, 0, QPCI_DEVFN(0x1c, 0), 1, 3);
    ecam_buses(qts, 1, 0, 2, 3);
    ecam_buses(qts, 2, QPCI_DEVFN(0, 0), 3, 3);
    g_assert_cmphex(qtest_readl(qts, ecam(1, 0, 0)), ==, 0x15c08086);
    g_assert_cmphex(qtest_readl(qts, ecam(2, QPCI_DEVFN(1, 0), 0)), ==,
                    0x15c08086);
    g_assert_cmphex(qtest_readl(qts, ecam(3, 0, 0)), ==, 0x15bf8086);
    return qts;
}

static void test_dsn(void)
{
    const uint64_t dsn = 0x1122334455667788ULL;
    QTestState *qts;

    /* one value on the NHI and all switch ports (10.1) */
    qts = dsn_start(",dsn-value=0x1122334455667788",
                    ",dsn-value=0x1122334455667788");
    g_assert_cmphex(ecam_dsn(qts, 3, 0), ==, dsn);
    /* the NHI's first extended capability, as captured (1) */
    g_assert_cmphex(qtest_readl(qts, ecam(3, 0, 0x100)) & 0xffff, ==,
                    PCI_EXT_CAP_ID_DSN);
    g_assert_cmphex(ecam_dsn(qts, 1, 0), ==, dsn);
    g_assert_cmphex(ecam_dsn(qts, 2, QPCI_DEVFN(0, 0)), ==, dsn);
    g_assert_cmphex(ecam_dsn(qts, 2, QPCI_DEVFN(1, 0)), ==, dsn);
    /* the root port above stands for the PCH's: no DSN (lspci 00:1c.4) */
    g_assert_cmphex(ecam_dsn(qts, 0, QPCI_DEVFN(0x1c, 0)), ==, 0);
    qtest_quit(qts);

    /* NHI default: derived from the uuid; ports without dsn-value: none */
    qts = dsn_start(",uuid=00112233-4455-6677-8899-aabbccddeeff", "");
    g_assert_cmphex(ecam_dsn(qts, 3, 0), ==, 0x0011223344556677ULL);
    g_assert_cmphex(ecam_dsn(qts, 1, 0), ==, 0);
    g_assert_cmphex(ecam_dsn(qts, 2, QPCI_DEVFN(1, 0)), ==, 0);
    qtest_quit(qts);

    /* dsn=off: no extended capability on the NHI at all */
    qts = dsn_start(",dsn=off", "");
    g_assert_cmphex(qtest_readl(qts, ecam(3, 0, 0x100)), ==, 0);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/usb4-icm/identity", test_identity);
    qtest_add_func("/usb4-icm/switch-pins", test_switch_pins);
    qtest_add_func("/usb4-icm/driver-ready", test_driver_ready);
    qtest_add_func("/usb4-icm/boot-acl", test_boot_acl);
    qtest_add_func("/usb4-icm/msix-autoclear", test_msix_autoclear);
    qtest_add_func("/usb4-icm/msix-vectors", test_msix_vectors);
    qtest_add_func("/usb4-icm/dsn", test_dsn);
    qtest_add_func("/usb4-icm/device-user", test_device_user);
    qtest_add_func("/usb4-icm/device-none", test_device_none);
    qtest_add_func("/usb4-icm/usb4-device", test_usb4_device);
    qtest_add_func("/usb4-icm/usb-fallback", test_usb_fallback);
    qtest_add_func("/usb4-icm/usb-fallback-reset", test_usb_fallback_reset);
    qtest_add_func("/usb4-icm/usb-fallback-bot", test_usb_fallback_bot);
    qtest_add_func("/usb4-icm/xhci-property", test_xhci_property);
    qtest_add_func("/usb4-icm/preboot", test_preboot);
    qtest_add_func("/usb4-icm/power", test_power);
    qtest_add_func("/usb4-icm/power-mmio", test_power_mmio);
    qtest_add_func("/usb4-icm/assist-silence", test_assist_silence);
    qtest_add_func("/usb4-icm/assist-silence-recovery",
                   test_assist_silence_recovery);
    qtest_add_func("/usb4-icm/controller-removal", test_controller_removal);
    qtest_add_func("/usb4-icm/assist-functions", test_assist_functions);
    qtest_add_func("/usb4-icm/ready-hold", test_ready_hold);
    qtest_add_func("/usb4-icm/ready-hold-backpressure",
                   test_ready_hold_backpressure);
    qtest_add_func("/usb4-icm/ready-hold-unload", test_ready_hold_unload);
    qtest_add_func("/usb4-icm/power-off-usb4", test_power_off_usb4);
    qtest_add_func("/usb4-icm/approve-timing", test_approve_timing);
    qtest_add_func("/usb4-icm/preboot-order", test_preboot_order);
    qtest_add_func("/usb4-icm/preboot-reset", test_preboot_reset);
    qtest_add_func("/usb4-icm/save-devices", test_save_devices);
    qtest_add_func("/usb4-icm/reset-pending-removal",
                   test_reset_pending_removal);
    return g_test_run();
}
