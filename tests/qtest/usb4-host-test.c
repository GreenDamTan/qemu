/*
 * QTest for the usb4-host PCI function (USB4 host interface)
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. Exercises the USB4
 * Specification 2.0 chapter 12 host interface with x-loopback=on, where
 * ring 0 transmit frames come back on ring 0 receive, so no fabric is
 * needed.
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "libqos/pci-pc.h"
#include "libqos/malloc-pc.h"
#include "hw/pci/pci_regs.h"
#include "qobject/qdict.h"

#define USB4_VENDOR          0x1b36
#define USB4_DEVICE          0x00f4
#define DEVFN                QPCI_DEVFN(4, 0)

/* BAR0 registers, Spec 2.0 Table 12-10 */
#define TX_RING(n)           (0x00000 + (n) * 0x10)
#define RX_RING(n)           (0x08000 + (n) * 0x10)
#define  RING_BASE_LO        0x0
#define  RING_BASE_HI        0x4
#define  RING_INDEX          0x8
#define  RING_SIZE           0xc
#define TX_CTRL(n)           (0x19800 + (n) * 0x20)
#define RX_CTRL(n)           (0x29800 + (n) * 0x20)
#define RING_VALID           (1u << 31)
#define RING_RAW             (1u << 30)
#define ISR0                 0x37800
#define ISC0                 0x37808
#define ISS0                 0x37810
#define IMR0                 0x38200
#define IMC0                 0x38208
#define IMS0                 0x38210
#define ITR0                 0x38c00
#define IVAR0                0x38c40
#define HI_CAPS              0x39640
#define HI_RESET             0x39858
#define HI_CONTROL           0x39864
#define DISABLE_ISR_AUTOCLR  (1u << 17)

#define PATHS                16
#define CAUSE_TX0            (1u << 0)
#define CAUSE_RX0            (1u << PATHS)

#define DESC_DD              (1u << 21)
#define DESC_RS              (1u << 22)
#define DESC_IE              (1u << 23)

#define BUF_SIZE             256

typedef struct T {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar bar;
    QGuestAllocator alloc;
    uint64_t tx_ring, rx_ring;
    uint64_t tx_buf, rx_buf;
    unsigned tx_size, rx_size;
    unsigned tx_pi;          /* our producer index on TX */
    unsigned rx_ci;          /* our consumer index (posted) on RX */
    unsigned rx_next;        /* next RX descriptor we expect to complete */
} T;

static uint32_t rd(T *t, uint32_t off)
{
    return qpci_io_readl(t->dev, t->bar, off);
}

static void wr(T *t, uint32_t off, uint32_t v)
{
    qpci_io_writel(t->dev, t->bar, off, v);
}

static T *t_start(const char *machine, const char *extra)
{
    T *t = g_new0(T, 1);

    t->qts = qtest_initf("-nodefaults -machine %s "
                         "-device usb4-host,id=u4,x-loopback=on,addr=04.0%s",
                         machine, extra ? extra : "");
    pc_alloc_init(&t->alloc, t->qts, ALLOC_NO_FLAGS);
    t->bus = qpci_new_pc(t->qts, &t->alloc);
    t->dev = qpci_device_find(t->bus, DEVFN);
    g_assert(t->dev);
    qpci_device_enable(t->dev);
    t->bar = qpci_iomap(t->dev, 0, NULL);
    return t;
}

static void t_stop(T *t)
{
    g_free(t->dev);
    qpci_free_pc(t->bus);
    alloc_destroy(&t->alloc);
    qtest_quit(t->qts);
    g_free(t);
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

static uint32_t desc_dw2(T *t, uint64_t ring, unsigned i)
{
    return qtest_readl(t->qts, ring + i * 16 + 8);
}

/* Program ring 0 in both directions (raw mode) and enable it. */
static void rings_setup(T *t, unsigned tx_size, unsigned rx_size)
{
    t->tx_size = tx_size;
    t->rx_size = rx_size;
    t->tx_ring = guest_alloc(&t->alloc, tx_size * 16);
    t->rx_ring = guest_alloc(&t->alloc, rx_size * 16);
    t->tx_buf = guest_alloc(&t->alloc, tx_size * BUF_SIZE);
    t->rx_buf = guest_alloc(&t->alloc, rx_size * BUF_SIZE);
    t->tx_pi = t->rx_ci = t->rx_next = 0;

    wr(t, TX_RING(0) + RING_BASE_LO, (uint32_t)t->tx_ring);
    wr(t, TX_RING(0) + RING_BASE_HI, t->tx_ring >> 32);
    wr(t, TX_RING(0) + RING_SIZE, tx_size);
    wr(t, TX_CTRL(0), RING_VALID | RING_RAW);

    wr(t, RX_RING(0) + RING_BASE_LO, (uint32_t)t->rx_ring);
    wr(t, RX_RING(0) + RING_BASE_HI, t->rx_ring >> 32);
    wr(t, RX_RING(0) + RING_SIZE, rx_size | (BUF_SIZE << 16));
    wr(t, RX_CTRL(0), RING_VALID | RING_RAW);
}

/* Post @n more RX descriptors (Spec Table 12-24 consumer index). */
static void rx_post(T *t, unsigned n)
{
    while (n--) {
        unsigned i = t->rx_ci;

        desc_write(t, t->rx_ring, i, t->rx_buf + i * BUF_SIZE,
                   DESC_RS | DESC_IE);
        t->rx_ci = (t->rx_ci + 1) % t->rx_size;
    }
    wr(t, RX_RING(0) + RING_INDEX, t->rx_ci);
}

/* Queue one TX frame whose DWs are seed, seed+1, ... without ringing. */
static void tx_queue(T *t, uint32_t seed, unsigned len, unsigned pdf)
{
    unsigned i = t->tx_pi;
    uint64_t b = t->tx_buf + i * BUF_SIZE;
    unsigned k;

    for (k = 0; k < len / 4; k++) {
        qtest_writel(t->qts, b + k * 4, seed + k);
    }
    desc_write(t, t->tx_ring, i, b,
               len | (pdf << 12) | DESC_RS | DESC_IE);
    t->tx_pi = (t->tx_pi + 1) % t->tx_size;
}

static void tx_doorbell(T *t)
{
    wr(t, TX_RING(0) + RING_INDEX, t->tx_pi << 16);
}

/* Check the next RX completion carries the frame from tx_queue(seed). */
static void rx_expect(T *t, uint32_t seed, unsigned len, unsigned pdf)
{
    unsigned i = t->rx_next;
    uint32_t dw2 = desc_dw2(t, t->rx_ring, i);
    unsigned k;

    g_assert_cmphex(dw2 & DESC_DD, ==, DESC_DD);
    g_assert_cmpuint(dw2 & 0xfff, ==, len);
    g_assert_cmpuint((dw2 >> 12) & 0xf, ==, pdf);
    g_assert_cmpuint((dw2 >> 16) & 0xf, ==, 0);      /* raw: SOF 0 */
    g_assert_cmphex(dw2 & (1u << 22), ==, 0);         /* no overflow */
    for (k = 0; k < len / 4; k++) {
        g_assert_cmphex(qtest_readl(t->qts, t->rx_buf + i * BUF_SIZE + k * 4),
                        ==, seed + k);
    }
    t->rx_next = (t->rx_next + 1) % t->rx_size;
}

/* ISR DW0 holds the TX and RX data buffer causes (16 + 16 paths). */
static uint32_t isr0(T *t)
{
    return rd(t, ISR0);
}

static unsigned rx_pi(T *t)
{
    return rd(t, RX_RING(0) + RING_INDEX) >> 16;
}

static unsigned tx_ci(T *t)
{
    return rd(t, TX_RING(0) + RING_INDEX) & 0xffff;
}

/* ------------------------------------------------------------------ */

static void test_identity(void)
{
    T *t = t_start("pc", NULL);
    uint64_t barsize;
    uint32_t bar0;

    g_assert_cmphex(qpci_config_readw(t->dev, PCI_VENDOR_ID), ==,
                    USB4_VENDOR);
    g_assert_cmphex(qpci_config_readw(t->dev, PCI_DEVICE_ID), ==,
                    USB4_DEVICE);
    /* Spec 12.6: class code 0C 03 40h */
    g_assert_cmphex(qpci_config_readb(t->dev, PCI_CLASS_PROG), ==, 0x40);
    g_assert_cmphex(qpci_config_readw(t->dev, PCI_CLASS_DEVICE), ==, 0x0c03);
    g_assert_cmphex(qpci_config_readb(t->dev, PCI_INTERRUPT_PIN), ==, 1);

    /* BAR0: 32-bit non-prefetchable memory */
    bar0 = qpci_config_readl(t->dev, PCI_BASE_ADDRESS_0);
    g_assert_cmphex(bar0 & 0xf, ==, 0);
    qpci_iounmap(t->dev, t->bar);
    t->bar = qpci_iomap(t->dev, 0, &barsize);
    g_assert_cmphex(barsize, ==, 0x40000);

    g_assert(qpci_find_capability(t->dev, PCI_CAP_ID_PM, 0));
    g_assert(qpci_find_capability(t->dev, PCI_CAP_ID_MSI, 0));
    g_assert(qpci_find_capability(t->dev, PCI_CAP_ID_MSIX, 0));
    /* Conventional PCI bus: no PCIe capability */
    g_assert(!qpci_find_capability(t->dev, PCI_CAP_ID_EXP, 0));

    /* Spec Table 12-11: Total Paths, version */
    g_assert_cmphex(rd(t, HI_CAPS) & 0x7ff, ==, PATHS);
    t_stop(t);
}

static void test_identity_q35(void)
{
    T *t = t_start("q35", NULL);
    uint64_t mmcfg = 0xb0000000ULL;
    uint64_t cfg = mmcfg + (DEVFN << 12);
    QPCIDevice *mch;

    g_assert(qpci_find_capability(t->dev, PCI_CAP_ID_EXP, 0));

    /* Enable MMCONFIG (q35 PCIEXBAR at 0x60) to look at extended caps. */
    mch = qpci_device_find(t->bus, 0);
    qpci_config_writel(mch, 0x64, 0);
    qpci_config_writel(mch, 0x60, (uint32_t)mmcfg | 1);
    g_free(mch);

    /* DSN at 0x100, then the USB4 DVSEC (USB4 DVSEC Spec 1.0 sec. 3) */
    g_assert_cmphex(qtest_readl(t->qts, cfg + 0x100) & 0xffff, ==, 0x0003);
    g_assert_cmphex(qtest_readl(t->qts, cfg + 0x100) >> 20, ==, 0x10c);
    g_assert_cmphex(qtest_readl(t->qts, cfg + 0x10c) & 0xfffff, ==, 0x10023);
    g_assert_cmphex(qtest_readl(t->qts, cfg + 0x110), ==, 0x01001ec0);
    g_assert_cmphex(qtest_readl(t->qts, cfg + 0x114), ==, 0x00000001);
    t_stop(t);
}

static void test_loopback(void)
{
    T *t = t_start("pc", NULL);

    rings_setup(t, 8, 8);
    rx_post(t, 4);
    tx_queue(t, 0x11223344, 20, 1);
    tx_doorbell(t);

    /* TX completion: DD written back, consumer advanced (Spec 12.3.2.2) */
    g_assert_cmphex(desc_dw2(t, t->tx_ring, 0) & DESC_DD, ==, DESC_DD);
    g_assert_cmpuint(tx_ci(t), ==, 1);
    /* RX completion */
    g_assert_cmpuint(rx_pi(t), ==, 1);
    rx_expect(t, 0x11223344, 20, 1);
    /* Both causes pending; default auto-clear read clears them */
    g_assert_cmphex(isr0(t), ==, CAUSE_TX0 | CAUSE_RX0);
    g_assert_cmphex(isr0(t), ==, 0);
    t_stop(t);
}

static void test_wraparound(void)
{
    T *t = t_start("pc", NULL);
    unsigned i;

    rings_setup(t, 4, 4);
    for (i = 0; i < 11; i++) {
        rx_post(t, 1);
        tx_queue(t, 0x1000 * i, 16 + 4 * (i % 3), 2);
        tx_doorbell(t);
        g_assert_cmpuint(tx_ci(t), ==, (i + 1) % 4);
        g_assert_cmpuint(rx_pi(t), ==, (i + 1) % 4);
        rx_expect(t, 0x1000 * i, 16 + 4 * (i % 3), 2);
    }
    t_stop(t);
}

static void test_rx_exhaustion(void)
{
    T *t = t_start("pc", NULL);
    unsigned i;

    rings_setup(t, 8, 8);
    rx_post(t, 2);
    for (i = 0; i < 5; i++) {
        tx_queue(t, 0x100 * (i + 1), 12, 1);
    }
    tx_doorbell(t);
    /* All TX done, only two RX descriptors used, rest held in the FIFO */
    g_assert_cmpuint(tx_ci(t), ==, 5);
    g_assert_cmpuint(rx_pi(t), ==, 2);
    rx_expect(t, 0x100, 12, 1);
    rx_expect(t, 0x200, 12, 1);
    /* Refill: the queued frames arrive in order */
    rx_post(t, 2);
    g_assert_cmpuint(rx_pi(t), ==, 4);
    rx_post(t, 3);
    g_assert_cmpuint(rx_pi(t), ==, 5);
    rx_expect(t, 0x300, 12, 1);
    rx_expect(t, 0x400, 12, 1);
    rx_expect(t, 0x500, 12, 1);
    /* Descriptor 5 and 6 are posted but unused */
    g_assert_cmphex(desc_dw2(t, t->rx_ring, 5) & DESC_DD, ==, 0);
    t_stop(t);
}

/*
 * An RX buffer the device cannot write (unassigned address) does not
 * complete: no DD, Producer Index unchanged, no status, frame kept. Once
 * the guest repairs the descriptor and rings the doorbell it arrives.
 */
static void test_rx_dma_error(void)
{
    T *t = t_start("pc", NULL);

    rings_setup(t, 8, 8);
    desc_write(t, t->rx_ring, 0, 0x10000000000ULL, DESC_RS | DESC_IE);
    t->rx_ci = 1;
    wr(t, RX_RING(0) + RING_INDEX, t->rx_ci);
    tx_queue(t, 0xabc00000, 16, 1);
    tx_doorbell(t);
    g_assert_cmpuint(tx_ci(t), ==, 1);
    g_assert_cmpuint(rx_pi(t), ==, 0);
    g_assert_cmphex(desc_dw2(t, t->rx_ring, 0) & DESC_DD, ==, 0);
    g_assert_cmphex(isr0(t) & CAUSE_RX0, ==, 0);

    /* Repaired: the queued frame completes into descriptor 0. */
    desc_write(t, t->rx_ring, 0, t->rx_buf, DESC_RS | DESC_IE);
    wr(t, RX_RING(0) + RING_INDEX, t->rx_ci);
    g_assert_cmpuint(rx_pi(t), ==, 1);
    rx_expect(t, 0xabc00000, 16, 1);
    t_stop(t);
}

static void test_ordering(void)
{
    T *t = t_start("pc", NULL);
    unsigned i;

    rings_setup(t, 8, 8);
    rx_post(t, 7);
    /* Several descriptors with one doorbell; per-descriptor PDFs */
    for (i = 0; i < 6; i++) {
        tx_queue(t, 0xa000 + i * 0x10, 8 + 4 * i, 1 + i);
    }
    tx_doorbell(t);
    g_assert_cmpuint(tx_ci(t), ==, 6);
    g_assert_cmpuint(rx_pi(t), ==, 6);
    for (i = 0; i < 6; i++) {
        g_assert_cmphex(desc_dw2(t, t->tx_ring, i) & DESC_DD, ==, DESC_DD);
        rx_expect(t, 0xa000 + i * 0x10, 8 + 4 * i, 1 + i);
    }
    t_stop(t);
}

static void test_overflow(void)
{
    T *t = t_start("pc", NULL);
    uint32_t dw2;

    rings_setup(t, 4, 4);
    /* Shrink the RX data buffer to 16 bytes: a 20-byte frame overflows */
    wr(t, RX_RING(0) + RING_SIZE, 4 | (16 << 16));
    wr(t, RX_CTRL(0), RING_VALID | RING_RAW);
    t->rx_ci = t->rx_next = 0;
    rx_post(t, 1);
    tx_queue(t, 0x55, 20, 1);
    tx_doorbell(t);
    dw2 = desc_dw2(t, t->rx_ring, 0);
    g_assert_cmphex(dw2 & DESC_DD, ==, DESC_DD);
    g_assert_cmphex(dw2 & (1u << 22), ==, 1u << 22);  /* Buffer Overflow */
    g_assert_cmpuint(dw2 & 0xfff, ==, 16);
    t_stop(t);
}

static void test_hi_reset(void)
{
    T *t = t_start("pc", NULL);

    rings_setup(t, 8, 8);
    rx_post(t, 1);
    tx_queue(t, 1, 12, 1);
    tx_queue(t, 2, 12, 1);
    tx_doorbell(t);                 /* second frame waits in the FIFO */
    wr(t, IMS0, CAUSE_RX0);
    wr(t, HI_CONTROL, DISABLE_ISR_AUTOCLR);
    g_assert_cmphex(isr0(t), !=, 0);

    /* Spec 12.6.3.1.3: registers back to default */
    wr(t, HI_RESET, 1);
    g_assert_cmphex(rd(t, HI_RESET), ==, 0);
    g_assert_cmphex(isr0(t), ==, 0);
    g_assert_cmphex(rd(t, IMR0), ==, 0);
    g_assert_cmphex(rd(t, HI_CONTROL), ==, 0);
    g_assert_cmphex(rd(t, TX_RING(0) + RING_BASE_LO), ==, 0);
    g_assert_cmphex(rd(t, RX_RING(0) + RING_SIZE), ==, 0);
    g_assert_cmphex(rd(t, TX_CTRL(0)), ==, 0);
    g_assert_cmphex(rd(t, RX_CTRL(0)), ==, 0);
    g_assert_cmphex(rd(t, RX_RING(0) + RING_INDEX), ==, 0);

    /* The queued frame was cancelled by the reset */
    rings_setup(t, 8, 8);
    rx_post(t, 4);
    g_assert_cmpuint(rx_pi(t), ==, 0);
    g_assert_cmphex(isr0(t), ==, 0);
    /* And the interface works again */
    tx_queue(t, 0x77, 8, 3);
    tx_doorbell(t);
    rx_expect(t, 0x77, 8, 3);
    t_stop(t);
}

static void test_isr_autoclear(void)
{
    T *t = t_start("pc", NULL);

    rings_setup(t, 8, 8);
    rx_post(t, 2);
    tx_queue(t, 9, 8, 1);
    tx_doorbell(t);
    /* Spec Table 12-28, Disable ISR Auto-Clear = 0: read clears */
    g_assert_cmphex(isr0(t), ==, CAUSE_TX0 | CAUSE_RX0);
    g_assert_cmphex(isr0(t), ==, 0);
    /* ISS sets, read clears */
    wr(t, ISS0, 1u << 5);
    g_assert_cmphex(isr0(t), ==, 1u << 5);
    g_assert_cmphex(isr0(t), ==, 0);
    /* Masking does not hide status (polling) */
    wr(t, IMC0, 0xffffffff);
    tx_queue(t, 10, 8, 1);
    tx_doorbell(t);
    g_assert_cmphex(isr0(t), ==, CAUSE_TX0 | CAUSE_RX0);
    t_stop(t);
}

static void test_isr_noautoclear(void)
{
    T *t = t_start("pc", NULL);

    rings_setup(t, 8, 8);
    wr(t, HI_CONTROL, DISABLE_ISR_AUTOCLR);
    g_assert_cmphex(rd(t, HI_CONTROL), ==, DISABLE_ISR_AUTOCLR);
    rx_post(t, 2);
    tx_queue(t, 9, 8, 1);
    tx_doorbell(t);
    /* Reads are non-destructive; ISC is the only software clear */
    g_assert_cmphex(isr0(t), ==, CAUSE_TX0 | CAUSE_RX0);
    g_assert_cmphex(isr0(t), ==, CAUSE_TX0 | CAUSE_RX0);
    wr(t, ISC0, CAUSE_TX0);
    g_assert_cmphex(isr0(t), ==, CAUSE_RX0);
    wr(t, ISS0, 1u << 3);
    g_assert_cmphex(isr0(t), ==, CAUSE_RX0 | (1u << 3));
    wr(t, ISC0, 0xffffffff);
    g_assert_cmphex(isr0(t), ==, 0);
    /* The ISR register itself ignores writes */
    wr(t, ISS0, 1);
    wr(t, ISR0, 0xffffffff);
    g_assert_cmphex(isr0(t), ==, 1);
    t_stop(t);
}

static void test_intx(void)
{
    T *t = t_start("pc", NULL);
    QPCIDevice *piix = qpci_device_find(t->bus, QPCI_DEVFN(1, 0));

    /* Slot 4 INTA# -> PIRQD on PIIX3 (pc_pci_slot_get_pirq); -> IRQ 11 */
    qpci_config_writeb(piix, 0x63, 11);
    g_free(piix);
    qtest_irq_intercept_in(t->qts, "ioapic");

    rings_setup(t, 8, 8);
    rx_post(t, 4);
    /* Masked: status set, line stays low */
    tx_queue(t, 1, 8, 1);
    tx_doorbell(t);
    g_assert(!qtest_get_irq(t->qts, 11));
    g_assert_cmphex(isr0(t), ==, CAUSE_TX0 | CAUSE_RX0);
    /* Unmask RX0 */
    wr(t, IMS0, CAUSE_RX0);
    g_assert_cmphex(rd(t, IMR0), ==, CAUSE_RX0);
    tx_queue(t, 2, 8, 1);
    tx_doorbell(t);
    g_assert(qtest_get_irq(t->qts, 11));
    /* Level: stays asserted until status is cleared (read-to-clear) */
    g_assert(qtest_get_irq(t->qts, 11));
    g_assert_cmphex(isr0(t), ==, CAUSE_TX0 | CAUSE_RX0);
    g_assert(!qtest_get_irq(t->qts, 11));
    /* No-auto-clear mode: ISC deasserts */
    wr(t, HI_CONTROL, DISABLE_ISR_AUTOCLR);
    tx_queue(t, 3, 8, 1);
    tx_doorbell(t);
    g_assert(qtest_get_irq(t->qts, 11));
    isr0(t);
    g_assert(qtest_get_irq(t->qts, 11));
    wr(t, ISC0, CAUSE_RX0);
    g_assert(!qtest_get_irq(t->qts, 11));
    /* Unmasking a pending cause asserts; masking deasserts */
    wr(t, ISS0, CAUSE_TX0);
    g_assert(!qtest_get_irq(t->qts, 11));
    wr(t, IMS0, CAUSE_TX0);
    g_assert(qtest_get_irq(t->qts, 11));
    wr(t, IMC0, CAUSE_TX0);
    g_assert(!qtest_get_irq(t->qts, 11));
    t_stop(t);
}

static void test_msi(void)
{
    T *t = t_start("pc", NULL);
    uint8_t cap = qpci_find_capability(t->dev, PCI_CAP_ID_MSI, 0);
    uint64_t target = guest_alloc(&t->alloc, 16);
    uint16_t ctrl;

    g_assert(cap);
    /* Point the MSI at RAM so the message can be observed. */
    qtest_writel(t->qts, target, 0);
    ctrl = qpci_config_readw(t->dev, cap + PCI_MSI_FLAGS);
    g_assert(ctrl & PCI_MSI_FLAGS_64BIT);
    qpci_config_writel(t->dev, cap + PCI_MSI_ADDRESS_LO, (uint32_t)target);
    qpci_config_writel(t->dev, cap + PCI_MSI_ADDRESS_HI, target >> 32);
    qpci_config_writew(t->dev, cap + PCI_MSI_DATA_64, 0x4d53);
    qpci_config_writew(t->dev, cap + PCI_MSI_FLAGS,
                       ctrl | PCI_MSI_FLAGS_ENABLE);

    rings_setup(t, 8, 8);
    rx_post(t, 4);
    tx_queue(t, 1, 8, 1);
    tx_doorbell(t);
    g_assert_cmphex(qtest_readl(t->qts, target), ==, 0);   /* masked */
    wr(t, IMS0, CAUSE_RX0);
    g_assert_cmphex(qtest_readl(t->qts, target), ==, 0x4d53); /* pending */
    qtest_writel(t->qts, target, 0);
    tx_queue(t, 2, 8, 1);
    tx_doorbell(t);
    g_assert_cmphex(qtest_readl(t->qts, target), ==, 0x4d53);
    t_stop(t);
}

static void test_msix(void)
{
    T *t = t_start("pc", NULL);
    uint8_t cap = qpci_find_capability(t->dev, PCI_CAP_ID_MSIX, 0);
    uint64_t target = guest_alloc(&t->alloc, 64);
    uint32_t table, off;
    uint16_t ctrl;
    unsigned v;

    g_assert(cap);
    ctrl = qpci_config_readw(t->dev, cap + PCI_MSIX_FLAGS);
    g_assert_cmpuint((ctrl & PCI_MSIX_FLAGS_QSIZE) + 1, ==, 16);
    table = qpci_config_readl(t->dev, cap + PCI_MSIX_TABLE);
    g_assert_cmpuint(table & PCI_MSIX_FLAGS_BIRMASK, ==, 0);
    off = table & ~PCI_MSIX_FLAGS_BIRMASK;
    /* Vectors v write v+1 at target + 4 * v */
    for (v = 0; v < 16; v++) {
        uint32_t e = off + v * 16;

        wr(t, e + PCI_MSIX_ENTRY_LOWER_ADDR, (uint32_t)(target + 4 * v));
        wr(t, e + PCI_MSIX_ENTRY_UPPER_ADDR, (target + 4 * v) >> 32);
        wr(t, e + PCI_MSIX_ENTRY_DATA, v + 1);
        wr(t, e + PCI_MSIX_ENTRY_VECTOR_CTRL, 0);
        qtest_writel(t->qts, target + 4 * v, 0);
    }
    qpci_config_writew(t->dev, cap + PCI_MSIX_FLAGS,
                       ctrl | PCI_MSIX_FLAGS_ENABLE);

    /* Spec 12.6.3.4.8: cause 0 (TX0) -> vector 2, cause 16 (RX0) -> 5 */
    wr(t, IVAR0, 2);
    wr(t, IVAR0 + 8, 5);
    wr(t, IMS0, CAUSE_TX0 | CAUSE_RX0);

    rings_setup(t, 8, 8);
    rx_post(t, 4);
    tx_queue(t, 1, 8, 1);
    tx_doorbell(t);
    g_assert_cmphex(qtest_readl(t->qts, target + 4 * 2), ==, 3);
    g_assert_cmphex(qtest_readl(t->qts, target + 4 * 5), ==, 6);
    g_assert_cmphex(qtest_readl(t->qts, target + 4 * 0), ==, 0);
    t_stop(t);
}

/*
 * tb3-alpine-ridge, ICM-PROTOCOL.md R7: with the Intel auto-clear bit set
 * (DMA misc bit 2, set by the client), sending a ring's MSI-X message
 * clears the ring's status bit. That includes the message the MSI-X core
 * sends by itself when a vector with a pending message is unmasked.
 */
static void test_msix_autoclear_pending(void)
{
    T *t = t_start("pc", ",profile=tb3-alpine-ridge");
    const uint32_t rx0 = 1u << 12;          /* 12 paths: RX ring 0 */
    uint64_t msg = guest_alloc(&t->alloc, 4);
    uint32_t e1;

    qpci_msix_enable(t->dev);
    e1 = t->dev->msix_table_off + 16;
    qpci_io_writel(t->dev, t->dev->msix_table_bar, e1, (uint32_t)msg);
    qpci_io_writel(t->dev, t->dev->msix_table_bar, e1 + 4, msg >> 32);
    qpci_io_writel(t->dev, t->dev->msix_table_bar, e1 + 8, 0x1234);
    qpci_io_writel(t->dev, t->dev->msix_table_bar, e1 + 12, 1); /* masked */
    wr(t, IVAR0 + 4, 1u << 16);             /* cause 12 -> vector 1 */
    wr(t, 0x39864, 0x01000016);             /* DMA misc auto-clear (R7) */
    wr(t, IMS0, rx0);
    rings_setup(t, 8, 8);
    rx_post(t, 2);
    qtest_writel(t->qts, msg, 0);
    tx_queue(t, 0x5150, 8, 1);
    tx_doorbell(t);
    g_assert_cmpuint(rx_pi(t), ==, 1);
    g_assert_cmphex(qtest_readl(t->qts, msg), ==, 0);       /* pending */

    /* Unmask: the pending message goes out and clears the status. */
    qpci_io_writel(t->dev, t->dev->msix_table_bar, e1 + 12, 0);
    g_assert_cmphex(qtest_readl(t->qts, msg), ==, 0x1234);
    g_assert_cmphex(isr0(t) & rx0, ==, 0);
    t_stop(t);
}

/*
 * Interrupt Throttling Rate (Spec Table 12-34): the minimal and asm4242
 * hosts store writes (no ASM4242 throttle data); intel-adl follows the
 * captured hardware, whose Interval reads 0x1f4 regardless of writes
 * (CAPTURE-VS-LINUX.md ADL-10, C1), unless itr-fixed=off.
 */
static void test_itr(void)
{
    T *t = t_start("pc", NULL);

    g_assert_cmphex(rd(t, ITR0), ==, 0);
    wr(t, ITR0 + 4, 0x00000123);
    g_assert_cmphex(rd(t, ITR0 + 4), ==, 0x123);
    t_stop(t);

    t = t_start("pc", ",host-model=intel-adl");
    for (unsigned v = 0; v < 16; v++) {
        g_assert_cmphex(rd(t, ITR0 + 4 * v), ==, 0x1f4);
    }
    wr(t, ITR0, 0);
    wr(t, ITR0 + 4, 0xffffffff);
    g_assert_cmphex(rd(t, ITR0), ==, 0x1f4);
    g_assert_cmphex(rd(t, ITR0 + 4), ==, 0x1f4);
    t_stop(t);

    t = t_start("pc", ",host-model=intel-adl,itr-fixed=off");
    wr(t, ITR0, 0);
    g_assert_cmphex(rd(t, ITR0), ==, 0);
    t_stop(t);

    t = t_start("pc", ",itr-fixed=on");
    wr(t, ITR0, 0);
    g_assert_cmphex(rd(t, ITR0), ==, 0x1f4);
    t_stop(t);

    t = t_start("pc", ",host-model=asm4242");
    g_assert_cmphex(rd(t, ITR0), ==, 0);
    wr(t, ITR0 + 4, 0x00000123);
    g_assert_cmphex(rd(t, ITR0 + 4), ==, 0x123);
    t_stop(t);
}

/*
 * intel-adl with intel-autoclear=on (CAPTURE-VS-LINUX.md ADL-8): while
 * the guest sets Host Interface Control bit 2, sending a cause's MSI-X
 * message clears its status bit, as on the captured hardware. Reads are
 * made non-destructive (Disable ISR Auto-Clear) so only delivery can
 * clear. Default off: the bit is then vendor defined and ignored.
 */
static void adl_autoclear_case(const char *opts, bool clears)
{
    T *t = t_start("pc", opts);
    const uint32_t rx0 = 1u << 12;          /* 12 paths: RX ring 0 */
    uint64_t msg = guest_alloc(&t->alloc, 4);
    uint8_t cap = qpci_find_capability(t->dev, PCI_CAP_ID_MSIX, 0);
    uint32_t e1;

    /* MSI-X table in BAR0, as test_msix() */
    e1 = (qpci_config_readl(t->dev, cap + PCI_MSIX_TABLE) &
          ~PCI_MSIX_FLAGS_BIRMASK) + 16;
    wr(t, e1 + PCI_MSIX_ENTRY_LOWER_ADDR, (uint32_t)msg);
    wr(t, e1 + PCI_MSIX_ENTRY_UPPER_ADDR, msg >> 32);
    wr(t, e1 + PCI_MSIX_ENTRY_DATA, 0x1234);
    wr(t, e1 + PCI_MSIX_ENTRY_VECTOR_CTRL, 0);
    qpci_config_writew(t->dev, cap + PCI_MSIX_FLAGS,
                       qpci_config_readw(t->dev, cap + PCI_MSIX_FLAGS) |
                       PCI_MSIX_FLAGS_ENABLE);
    wr(t, IVAR0 + 4, 1u << 16);             /* cause 12 -> vector 1 */
    wr(t, 0x39864, 0x01000016);             /* DMA misc auto-clear (R7) */
    wr(t, IMS0, rx0);
    wr(t, HI_CONTROL, DISABLE_ISR_AUTOCLR | (1u << 2));
    /* Spec Table 12-30: ISS raises the cause as if it occurred */
    qtest_writel(t->qts, msg, 0);
    wr(t, ISS0, rx0);
    g_assert_cmphex(qtest_readl(t->qts, msg), ==, 0x1234);
    g_assert_cmphex(isr0(t) & rx0, ==, clears ? 0 : rx0);

    /* bit 2 clear: delivery never clears */
    wr(t, ISC0, 0xffffffff);
    wr(t, HI_CONTROL, DISABLE_ISR_AUTOCLR);
    qtest_writel(t->qts, msg, 0);
    wr(t, ISS0, rx0);
    g_assert_cmphex(qtest_readl(t->qts, msg), ==, 0x1234);
    g_assert_cmphex(isr0(t) & rx0, ==, rx0);
    t_stop(t);
}

/* device_add of usb4-host must fail because of intel-autoclear=on */
static void adl_autoclear_refused(QTestState *qts, const char *profile,
                                  const char *model, unsigned ports)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                           "{'driver': 'usb4-host', 'profile': %s, "
                           "'host-model': %s, 'ports': %u, "
                           "'intel-autoclear': 'on'}}", profile, model, ports);
    QDict *err = qdict_get_qdict(rsp, "error");

    g_assert_nonnull(err);
    g_assert_nonnull(strstr(qdict_get_str(err, "desc"), "intel-autoclear"));
    qobject_unref(rsp);
}

static void test_adl_autoclear(void)
{
    QTestState *qts;

    adl_autoclear_case(",host-model=intel-adl,intel-autoclear=on", true);
    adl_autoclear_case(",host-model=intel-adl", true);
    adl_autoclear_case(",host-model=intel-adl,intel-autoclear=off", false);

    /*
     * Only on usb4-generic with intel-adl. The TB3 profiles always apply
     * R7, so the property would be ignored there: refuse it instead.
     */
    qts = qtest_init("-nodefaults -machine pc");
    adl_autoclear_refused(qts, "usb4-generic", "minimal", 2);
    adl_autoclear_refused(qts, "usb4-generic", "asm4242", 2);
    adl_autoclear_refused(qts, "tb3-alpine-ridge", "minimal", 2);
    adl_autoclear_refused(qts, "tb3-titan-ridge", "minimal", 2);
    adl_autoclear_refused(qts, "tb3-titan-ridge", "minimal", 1);
    qtest_quit(qts);
}

#define ADL_OPTS             ",host-model=intel-adl,intel-autoclear=on"
#define ADL_TX0              (1u << 0)      /* 12 paths: TX ring 0 */
#define ADL_RX0              (1u << 12)     /* 12 paths: RX ring 0 */
#define ADL_AUTOCLR          (1u << 2)      /* Host Interface Control */

/* Program MSI-X table entry @v (table in BAR0, as test_msix()). */
static void msix_entry(T *t, unsigned v, uint64_t addr, uint32_t data,
                       bool masked)
{
    uint8_t cap = qpci_find_capability(t->dev, PCI_CAP_ID_MSIX, 0);
    uint32_t e = (qpci_config_readl(t->dev, cap + PCI_MSIX_TABLE) &
                  ~PCI_MSIX_FLAGS_BIRMASK) + v * 16;

    wr(t, e + PCI_MSIX_ENTRY_LOWER_ADDR, (uint32_t)addr);
    wr(t, e + PCI_MSIX_ENTRY_UPPER_ADDR, addr >> 32);
    wr(t, e + PCI_MSIX_ENTRY_DATA, data);
    wr(t, e + PCI_MSIX_ENTRY_VECTOR_CTRL, masked);
}

/* One looped-back frame: completes TX ring 0 and RX ring 0. */
static void adl_frame(T *t, uint32_t seed)
{
    tx_queue(t, seed, 8, 1);
    tx_doorbell(t);
    rx_expect(t, seed, 8, 1);
    rx_post(t, 1);
}

/*
 * ADL-8 auto-clear on descriptor completion, not only ISS: the RX ring 0
 * completion's MSI-X message clears its status bit, while TX ring 0,
 * routed to a masked vector, keeps its status (the message is pending)
 * until the unmask delivers it. A cause masked in IMR sends nothing and
 * keeps its status. Reads are non-destructive throughout.
 */
static void test_adl_autoclear_completion(void)
{
    T *t = t_start("pc", ADL_OPTS);
    uint64_t msg = guest_alloc(&t->alloc, 8);
    uint8_t cap = qpci_find_capability(t->dev, PCI_CAP_ID_MSIX, 0);

    msix_entry(t, 0, msg, 0x1000, true);
    msix_entry(t, 1, msg + 4, 0x1001, false);
    qpci_config_writew(t->dev, cap + PCI_MSIX_FLAGS,
                       qpci_config_readw(t->dev, cap + PCI_MSIX_FLAGS) |
                       PCI_MSIX_FLAGS_ENABLE);
    wr(t, IVAR0 + 4, 1u << 16);             /* cause 12 -> vector 1 */
    wr(t, IMS0, ADL_TX0 | ADL_RX0);         /* cause 0 -> vector 0 */
    wr(t, HI_CONTROL, DISABLE_ISR_AUTOCLR | ADL_AUTOCLR);
    rings_setup(t, 8, 8);
    rx_post(t, 4);
    qtest_writel(t->qts, msg, 0);
    qtest_writel(t->qts, msg + 4, 0);

    adl_frame(t, 0x100);
    g_assert_cmphex(qtest_readl(t->qts, msg + 4), ==, 0x1001);
    g_assert_cmphex(qtest_readl(t->qts, msg), ==, 0);       /* pending */
    g_assert_cmphex(isr0(t) & (ADL_TX0 | ADL_RX0), ==, ADL_TX0);
    g_assert_cmphex(isr0(t) & (ADL_TX0 | ADL_RX0), ==, ADL_TX0);

    /* unmask vector 0: the pending message goes out and clears TX0 */
    msix_entry(t, 0, msg, 0x1000, false);
    g_assert_cmphex(qtest_readl(t->qts, msg), ==, 0x1000);
    g_assert_cmphex(isr0(t) & (ADL_TX0 | ADL_RX0), ==, 0);

    /* RX0 masked in IMR: no message, the status stays for polling */
    wr(t, IMC0, ADL_RX0);
    qtest_writel(t->qts, msg, 0);
    qtest_writel(t->qts, msg + 4, 0);
    adl_frame(t, 0x200);
    g_assert_cmphex(qtest_readl(t->qts, msg + 4), ==, 0);
    g_assert_cmphex(qtest_readl(t->qts, msg), ==, 0x1000);
    g_assert_cmphex(isr0(t) & (ADL_TX0 | ADL_RX0), ==, ADL_RX0);
    /* unmasking it sends the message, which clears the status */
    wr(t, IMS0, ADL_RX0);
    g_assert_cmphex(qtest_readl(t->qts, msg + 4), ==, 0x1001);
    g_assert_cmphex(isr0(t) & (ADL_TX0 | ADL_RX0), ==, 0);
    t_stop(t);
}

/*
 * ADL-8 is an MSI-X rule: with MSI or INTx delivery the status of a
 * delivered cause is preserved even with Host Interface Control bit 2
 * set, until the guest clears it (ISC, reads non-destructive).
 */
static void test_adl_autoclear_msi_intx(void)
{
    T *t = t_start("pc", ADL_OPTS);
    uint8_t cap = qpci_find_capability(t->dev, PCI_CAP_ID_MSI, 0);
    uint64_t target = guest_alloc(&t->alloc, 16);
    QPCIDevice *piix;
    uint16_t ctrl;

    /* MSI to RAM, as test_msi() */
    g_assert(cap);
    ctrl = qpci_config_readw(t->dev, cap + PCI_MSI_FLAGS);
    g_assert(ctrl & PCI_MSI_FLAGS_64BIT);
    qpci_config_writel(t->dev, cap + PCI_MSI_ADDRESS_LO, (uint32_t)target);
    qpci_config_writel(t->dev, cap + PCI_MSI_ADDRESS_HI, target >> 32);
    qpci_config_writew(t->dev, cap + PCI_MSI_DATA_64, 0x4d53);
    qpci_config_writew(t->dev, cap + PCI_MSI_FLAGS,
                       ctrl | PCI_MSI_FLAGS_ENABLE);
    wr(t, HI_CONTROL, DISABLE_ISR_AUTOCLR | ADL_AUTOCLR);
    wr(t, IMS0, ADL_RX0);
    rings_setup(t, 8, 8);
    rx_post(t, 4);
    qtest_writel(t->qts, target, 0);
    adl_frame(t, 0x300);
    g_assert_cmphex(qtest_readl(t->qts, target), ==, 0x4d53);
    g_assert_cmphex(isr0(t) & ADL_RX0, ==, ADL_RX0);
    g_assert_cmphex(isr0(t) & ADL_RX0, ==, ADL_RX0);
    wr(t, ISC0, 0xffffffff);
    t_stop(t);

    /* INTx: slot 4 INTA# -> PIRQD -> IRQ 11, as test_intx() */
    t = t_start("pc", ADL_OPTS);
    piix = qpci_device_find(t->bus, QPCI_DEVFN(1, 0));
    qpci_config_writeb(piix, 0x63, 11);
    g_free(piix);
    qtest_irq_intercept_in(t->qts, "ioapic");
    wr(t, HI_CONTROL, DISABLE_ISR_AUTOCLR | ADL_AUTOCLR);
    wr(t, IMS0, ADL_RX0);
    rings_setup(t, 8, 8);
    rx_post(t, 4);
    g_assert(!qtest_get_irq(t->qts, 11));
    adl_frame(t, 0x400);
    g_assert(qtest_get_irq(t->qts, 11));
    g_assert_cmphex(isr0(t) & ADL_RX0, ==, ADL_RX0);
    g_assert(qtest_get_irq(t->qts, 11));
    wr(t, ISC0, ADL_RX0);
    g_assert(!qtest_get_irq(t->qts, 11));
    t_stop(t);
}

static void test_polling(void)
{
    T *t = t_start("pc", ",msi=off,msix=off");
    unsigned i, guard;

    /* No interrupts anywhere: indices and DD bits alone drive the loop. */
    rings_setup(t, 16, 16);
    rx_post(t, 15);
    for (i = 0; i < 40; i++) {
        tx_queue(t, 0xc0de0000 + i * 8, 16, 2);
        tx_doorbell(t);
        for (guard = 0; guard < 100 && rx_pi(t) == t->rx_next; guard++) {
            /* would spin */
        }
        g_assert_cmpuint(rx_pi(t), ==, (t->rx_next + 1) % 16);
        rx_expect(t, 0xc0de0000 + i * 8, 16, 2);
        g_assert_cmpuint(tx_ci(t), ==, t->tx_pi);
        rx_post(t, 1);
    }
    t_stop(t);
}

static void test_ring_disable(void)
{
    T *t = t_start("pc", NULL);

    rings_setup(t, 8, 8);
    rx_post(t, 3);
    wr(t, RX_CTRL(0), 0);
    /* RX ring disabled: the looped-back frame is discarded (12.4.2) */
    tx_queue(t, 1, 8, 1);
    tx_doorbell(t);
    g_assert_cmpuint(tx_ci(t), ==, 1);
    g_assert_cmphex(desc_dw2(t, t->rx_ring, 0) & DESC_DD, ==, 0);
    /* TX ring disabled: doorbell does nothing */
    wr(t, TX_CTRL(0), 0);
    tx_queue(t, 2, 8, 1);
    tx_doorbell(t);
    g_assert_cmpuint(tx_ci(t), ==, 0);
    t_stop(t);
}

static void test_vacancy(void)
{
    T *t = t_start("pc", NULL);

    /*
     * Spec 12.5.1: threshold 0 means "no unused descriptors". An enabled
     * RX ring with nothing posted reports vacancy and raises the cause.
     */
    rings_setup(t, 8, 8);
    g_assert_cmphex(rd(t, 0x19400) & 1, ==, 1);
    g_assert_cmphex(rd(t, ISR0 + 4) & 1, ==, 1);   /* cause 32 */
    rx_post(t, 4);
    g_assert_cmphex(rd(t, 0x19400) & 1, ==, 0);
    /* Threshold 3: vacancy when unused <= 4 descriptors (Table 12-36) */
    wr(t, 0x18c00, 3);
    g_assert_cmphex(rd(t, 0x19400) & 1, ==, 1);
    g_assert_cmphex(rd(t, ISR0 + 4) & 1, ==, 1);   /* cause 32 */
    rx_post(t, 2);
    g_assert_cmphex(rd(t, 0x19400) & 1, ==, 0);
    t_stop(t);
}

#ifndef _WIN32
static void wait_peer(QTestState *qts, bool connected)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

    while (qtest_qom_get_bool(qts, "/machine/peripheral/peer", "connected")
           != connected) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(10000);
    }
}

static void test_peer_hotplug(void)
{
    g_autofree char *dir = g_dir_make_tmp("usb4-peer-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "cable", NULL);
    const char *args = "-nodefaults -machine pc -device usb4-host,id=u4 "
                       "-chardev socket,id=wire";
    QTestState *a = qtest_initf("%s,path=%s,reconnect-ms=100", args, path);
    QTestState *b;
    QDict *reply;

    qtest_qmp_device_add(a, "usb4-peer", "peer",
                         "{'bus':'u4.0','port':2,'chardev':'wire'}");
    wait_peer(a, false);
    reply = qtest_qmp(a, "{'execute':'device_add','arguments':"
                      "{'driver':'usb4-device','bus':'u4.0','port':2}}");
    g_assert_true(qdict_haskey(reply, "error"));
    qobject_unref(reply);
    b = qtest_initf("%s,path=%s,server=on,wait=off", args, path);
    qtest_qmp_device_add(b, "usb4-peer", "peer",
                         "{'bus':'u4.0','port':1,'chardev':'wire'}");
    wait_peer(a, true);
    wait_peer(b, true);
    qtest_quit(b);
    wait_peer(a, false);
    qtest_qmp_device_del(a, "peer");
    qtest_qmp_device_add(a, "usb4-device", "dock", "{'bus':'u4.0','port':2}");
    qtest_quit(a);
    unlink(path);
    rmdir(dir);
}
#endif

static void test_hotplug(void)
{
    QTestState *qts = qtest_init("-nodefaults -machine pc "
                                 "-device usb4-host,id=u4,addr=04.0 "
                                 "-device usb4-device,id=d1,bus=u4.0,port=1");

    qtest_qmp_device_add(qts, "usb4-device", "d2",
                         "{'bus': 'u4.0', 'port': 2, 'drive': 'none0'}");
    qtest_qmp_device_del(qts, "d2");
    qtest_qmp_device_del(qts, "d1");
    /* Port is free again */
    qtest_qmp_device_add(qts, "usb4-device", "d3",
                         "{'bus': 'u4.0', 'port': 1}");
    qtest_quit(qts);
}

/* ------------------------------------------------------------------ */
/* M1 exit matrix: every clearing configuration x every delivery mode  */
/* ------------------------------------------------------------------ */

/*
 * ARCHITECTURE.md 4.1: interrupt status clearing depends on the profile
 * and on the guest's control bits, and the ring behaviours (wraparound,
 * RX exhaustion, completion ordering, cancellation on reset) must hold
 * in each configuration with MSI, INTx and pure polling. One case per
 * pair; the scenario is the same everywhere, the expectations follow
 * the configuration:
 *
 *  - generic:       usb4-generic, ISR read clears (Spec Table 12-28)
 *  - generic-noac:  usb4-generic with Disable ISR Auto-Clear: reads keep
 *                   the status, ISC is the only software clear
 *  - ar:            tb3-alpine-ridge, ISR read clears, ISC ignored
 *                   (ICM-PROTOCOL.md 2.5, R6), delivery never clears
 *  - ar-ac:         tb3-alpine-ridge with DMA misc bit 2 (R7): an MSI-X
 *                   message clears its cause; nothing else changes
 */
typedef enum { DLV_POLL, DLV_INTX, DLV_MSI, DLV_MSIX } Dlv;

typedef struct MCfg {
    const char *name;
    const char *opts;
    unsigned paths;         /* cause of RX ring 0 = paths */
    bool ar;
    bool noac;              /* Disable ISR Auto-Clear */
    bool intel_ac;          /* DMA misc auto-clear (bit 2) */
} MCfg;

static const MCfg mcfg[] = {
    { "generic", "", 16, false, false, false },
    { "generic-noac", "", 16, false, true, false },
    { "ar", ",profile=tb3-alpine-ridge", 12, true, false, false },
    { "ar-ac", ",profile=tb3-alpine-ridge", 12, true, false, true },
};

static const char *const dlv_name[] = { "poll", "intx", "msi", "msix" };

#define INTEL_DMA_MISC_AC    (1u << 2)

typedef struct M {
    T *t;
    const MCfg *c;
    Dlv d;
    uint32_t both;          /* TX0 | RX0 causes */
    uint64_t tgt;           /* MSI target, or MSI-X targets 0 and 1 */
    uint16_t msi_data;
} M;

static bool m_line(M *m)
{
    return qtest_get_irq(m->t->qts, 11);
}

static void m_marks_clear(M *m)
{
    if (m->tgt) {
        qtest_writel(m->t->qts, m->tgt, 0);
        qtest_writel(m->t->qts, m->tgt + 4, 0);
    }
}

/* Delivery for an unmasked TX0 + RX0 completion happened (or not). */
static void m_check_delivered(M *m, bool expect)
{
    switch (m->d) {
    case DLV_POLL:
        break;
    case DLV_INTX:
        g_assert_cmpint(m_line(m), ==, expect);
        break;
    case DLV_MSI:
        g_assert_cmphex(qtest_readl(m->t->qts, m->tgt), ==,
                        expect ? m->msi_data : 0);
        break;
    case DLV_MSIX:
        g_assert_cmphex(qtest_readl(m->t->qts, m->tgt), ==, expect ? 1 : 0);
        g_assert_cmphex(qtest_readl(m->t->qts, m->tgt + 4), ==,
                        expect ? 2 : 0);
        break;
    }
}

/*
 * The status a completion left, as the driver's handler or poll loop
 * sees it, then cleared the way this configuration clears it; the INTx
 * line follows. @pending: TX0 + RX0 completed since the last service.
 */
static void m_service(M *m, bool pending, bool delivered)
{
    T *t = m->t;
    uint32_t want = pending ? m->both : 0;
    uint32_t v;

    if (m->c->intel_ac && m->d == DLV_MSIX && delivered) {
        want = 0;                       /* R7: the messages cleared it */
    }
    /*
     * The Intel register set clears by read here; its ISC write (the
     * Windows driver's way) is checked in usb4-icm-test msix-vectors.
     */
    v = isr0(t);
    g_assert_cmphex(v & m->both, ==, want);
    if (m->c->noac) {
        /* non-destructive read; the line stays up until ISC */
        g_assert_cmphex(isr0(t) & m->both, ==, want);
        if (m->d == DLV_INTX && want && delivered) {
            g_assert(m_line(m));
        }
        wr(t, ISC0, v);
    }
    g_assert_cmphex(isr0(t) & m->both, ==, 0);
    if (m->d == DLV_INTX) {
        g_assert(!m_line(m));
    }
    m_marks_clear(m);
}

static void m_setup(M *m)
{
    T *t = m->t;
    QTestState *qts = t->qts;

    m->both = CAUSE_TX0 | (1u << m->c->paths);
    if (m->c->noac) {
        wr(t, HI_CONTROL, DISABLE_ISR_AUTOCLR);
    }
    if (m->c->intel_ac) {
        wr(t, HI_CONTROL, rd(t, HI_CONTROL) | INTEL_DMA_MISC_AC);
    }
    switch (m->d) {
    case DLV_POLL:
        break;
    case DLV_INTX: {
        QPCIDevice *piix = qpci_device_find(t->bus, QPCI_DEVFN(1, 0));

        /* slot 4 INTA# -> PIRQD -> IRQ 11, as test_intx */
        qpci_config_writeb(piix, 0x63, 11);
        g_free(piix);
        qtest_irq_intercept_in(qts, "ioapic");
        break;
    }
    case DLV_MSI: {
        uint8_t cap = qpci_find_capability(t->dev, PCI_CAP_ID_MSI, 0);
        uint16_t ctrl = qpci_config_readw(t->dev, cap + PCI_MSI_FLAGS);

        g_assert(cap);
        m->tgt = guest_alloc(&t->alloc, 16);
        m->msi_data = 0x4d53;
        qpci_config_writel(t->dev, cap + PCI_MSI_ADDRESS_LO,
                           (uint32_t)m->tgt);
        if (ctrl & PCI_MSI_FLAGS_64BIT) {
            qpci_config_writel(t->dev, cap + PCI_MSI_ADDRESS_HI,
                               m->tgt >> 32);
            qpci_config_writew(t->dev, cap + PCI_MSI_DATA_64, m->msi_data);
        } else {
            qpci_config_writew(t->dev, cap + PCI_MSI_DATA_32, m->msi_data);
        }
        qpci_config_writew(t->dev, cap + PCI_MSI_FLAGS,
                           ctrl | PCI_MSI_FLAGS_ENABLE);
        break;
    }
    case DLV_MSIX: {
        unsigned rx = m->c->paths;
        uint8_t cap = qpci_find_capability(t->dev, PCI_CAP_ID_MSIX, 0);

        m->tgt = guest_alloc(&t->alloc, 16);
        qpci_msix_enable(t->dev);
        if (!(qpci_config_readl(t->dev, cap + PCI_MSIX_TABLE) &
              PCI_MSIX_FLAGS_BIRMASK)) {
            /* table in BAR0: qpci_msix_enable() mapped BAR0 again */
            t->bar = t->dev->msix_table_bar;
        }
        for (unsigned v = 0; v < 2; v++) {
            uint32_t e = t->dev->msix_table_off + 16 * v;

            qpci_io_writel(t->dev, t->dev->msix_table_bar, e,
                           (uint32_t)(m->tgt + 4 * v));
            qpci_io_writel(t->dev, t->dev->msix_table_bar, e + 4,
                           (m->tgt + 4 * v) >> 32);
            qpci_io_writel(t->dev, t->dev->msix_table_bar, e + 8, v + 1);
            qpci_io_writel(t->dev, t->dev->msix_table_bar, e + 12, 0);
        }
        /* Spec 12.6.3.4.8: TX0 (cause 0) -> vector 0, RX0 -> vector 1 */
        wr(t, IVAR0, 0);
        wr(t, IVAR0 + 4 * (rx / 8), 1u << (4 * (rx % 8)));
        break;
    }
    }
    m_marks_clear(m);
    if (m->d != DLV_POLL) {
        wr(t, IMS0, m->both);
    }
}

static void test_matrix(const void *opaque)
{
    uintptr_t k = (uintptr_t)opaque;
    M mm = { 0 }, *m = &mm;
    bool dlv;
    T *t;
    unsigned i;

    m->c = &mcfg[k / 4];
    m->d = k % 4;
    dlv = m->d != DLV_POLL;
    t = m->t = t_start("pc", m->c->opts);
    m_setup(m);

    /* Wraparound: 11 frames through 4-entry rings, one at a time */
    rings_setup(t, 4, 4);
    for (i = 0; i < 11; i++) {
        rx_post(t, 1);
        tx_queue(t, 0x1000 * i, 16 + 4 * (i % 3), 2);
        tx_doorbell(t);
        /* polling truthfulness: indices before any status read */
        g_assert_cmpuint(tx_ci(t), ==, (i + 1) % 4);
        g_assert_cmpuint(rx_pi(t), ==, (i + 1) % 4);
        m_check_delivered(m, dlv);
        rx_expect(t, 0x1000 * i, 16 + 4 * (i % 3), 2);
        m_service(m, true, dlv);
    }

    /* Completion ordering: six descriptors, one doorbell, own PDFs */
    rings_setup(t, 8, 8);
    rx_post(t, 7);
    for (i = 0; i < 6; i++) {
        tx_queue(t, 0xa000 + i * 0x10, 8 + 4 * i, 1 + i);
    }
    tx_doorbell(t);
    g_assert_cmpuint(tx_ci(t), ==, 6);
    g_assert_cmpuint(rx_pi(t), ==, 6);
    m_check_delivered(m, dlv);
    for (i = 0; i < 6; i++) {
        g_assert_cmphex(desc_dw2(t, t->tx_ring, i) & DESC_DD, ==, DESC_DD);
        rx_expect(t, 0xa000 + i * 0x10, 8 + 4 * i, 1 + i);
    }
    m_service(m, true, dlv);

    /*
     * RX exhaustion: two buffers for five frames; the rest wait in order
     * and complete on refill, each refill a new RX completion (the TX
     * side completed with the doorbell).
     */
    rings_setup(t, 8, 8);
    rx_post(t, 2);
    for (i = 0; i < 5; i++) {
        tx_queue(t, 0x100 * (i + 1), 12, 1);
    }
    tx_doorbell(t);
    g_assert_cmpuint(tx_ci(t), ==, 5);
    g_assert_cmpuint(rx_pi(t), ==, 2);
    m_check_delivered(m, dlv);
    rx_expect(t, 0x100, 12, 1);
    rx_expect(t, 0x200, 12, 1);
    m_service(m, true, dlv);
    rx_post(t, 2);
    g_assert_cmpuint(rx_pi(t), ==, 4);
    rx_expect(t, 0x300, 12, 1);
    rx_expect(t, 0x400, 12, 1);
    g_assert_cmphex(isr0(t) & m->both, ==,
                    dlv && m->c->intel_ac && m->d == DLV_MSIX ? 0 :
                    1u << m->c->paths);
    if (m->c->noac) {
        wr(t, ISC0, 0xffffffff);
    }
    g_assert_cmphex(isr0(t) & m->both, ==, 0);
    m_marks_clear(m);
    rx_post(t, 3);
    g_assert_cmpuint(rx_pi(t), ==, 5);
    rx_expect(t, 0x500, 12, 1);
    g_assert_cmphex(desc_dw2(t, t->rx_ring, 5) & DESC_DD, ==, 0);
    if (m->c->noac) {
        wr(t, ISC0, 0xffffffff);
    } else {
        isr0(t);
    }
    if (m->d == DLV_INTX) {
        g_assert(!m_line(m));
    }
    m_marks_clear(m);

    /* Masked: status still set and indices move; nothing delivered */
    wr(t, IMC0, 0xffffffff);
    rx_post(t, 1);
    tx_queue(t, 0x600, 8, 1);
    tx_doorbell(t);
    g_assert_cmpuint(rx_pi(t), ==, 6);
    m_check_delivered(m, false);
    rx_expect(t, 0x600, 8, 1);
    m_service(m, true, false);

    /*
     * Reset: a frame waits in the FIFO (no RX buffer) with status
     * pending; a host interface reset clears status, drops the line and
     * cancels the frame.
     */
    if (dlv) {
        wr(t, IMS0, m->both);
    }
    tx_queue(t, 0x700, 8, 1);
    tx_queue(t, 0x701, 8, 1);
    tx_queue(t, 0x702, 8, 1);
    tx_doorbell(t);                 /* two buffers left: 0x702 waits */
    g_assert_cmpuint(rx_pi(t), ==, 0);
    g_assert_cmphex(rd(t, IMR0), ==, dlv ? m->both : 0);
    if (m->c->noac) {
        g_assert_cmphex(isr0(t) & m->both, ==, m->both);
    }
    if (m->d == DLV_INTX) {
        g_assert(m_line(m));
    }
    wr(t, HI_RESET, 1);
    g_assert_cmphex(isr0(t), ==, 0);
    g_assert_cmphex(rd(t, IMR0), ==, 0);
    if (m->d == DLV_INTX) {
        g_assert(!m_line(m));
    }
    rings_setup(t, 8, 8);
    rx_post(t, 4);
    g_assert_cmpuint(rx_pi(t), ==, 0);          /* the frames are gone */
    tx_queue(t, 0x77, 8, 3);
    tx_doorbell(t);
    rx_expect(t, 0x77, 8, 3);
    t_stop(t);
}

/*
 * The Linux single-MSI path on Alpine Ridge (drivers/thunderbolt nhi.c
 * and pci.c at the pinned commit): MSI-X refused, one MSI. Intel quirk
 * QUIRK_AUTO_CLEAR_INT: nhi_disable_interrupts() masks by a
 * read-modify-write of the mask register (no IMC) and clears by reading
 * the status dwords; ring_interrupt_active() with ring->irq == 0 sets
 * the ring's bit in the mask register by read-modify-write and touches
 * neither IVAR nor DMA misc; nhi_msi() -> nhi_interrupt_work() reads
 * the 3 x 12 status bits (two dwords) and relies on the read clearing
 * them. Delivery must not clear: the bits are there when the work runs.
 */
static void test_linux_single_msi_ar(void)
{
    T *t = t_start("pc", ",profile=tb3-alpine-ridge");
    uint8_t cap = qpci_find_capability(t->dev, PCI_CAP_ID_MSI, 0);
    uint64_t tgt = guest_alloc(&t->alloc, 4);
    const uint32_t rx0 = 1u << 12;
    uint16_t ctrl;

    g_assert(cap);
    /* nhi_disable_interrupts() */
    wr(t, IMR0, rd(t, IMR0) & ~0xffffffffu);
    isr0(t);
    rd(t, ISR0 + 4);
    /* pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI) */
    ctrl = qpci_config_readw(t->dev, cap + PCI_MSI_FLAGS);
    qpci_config_writel(t->dev, cap + PCI_MSI_ADDRESS_LO, (uint32_t)tgt);
    if (ctrl & PCI_MSI_FLAGS_64BIT) {
        qpci_config_writel(t->dev, cap + PCI_MSI_ADDRESS_HI, tgt >> 32);
        qpci_config_writew(t->dev, cap + PCI_MSI_DATA_64, 0x41);
    } else {
        qpci_config_writew(t->dev, cap + PCI_MSI_DATA_32, 0x41);
    }
    qpci_config_writew(t->dev, cap + PCI_MSI_FLAGS,
                       ctrl | PCI_MSI_FLAGS_ENABLE);
    /* tb_ring_start() for TX 0 and RX 0, ring_interrupt_active() */
    rings_setup(t, 8, 8);
    rx_post(t, 4);
    wr(t, IMR0, rd(t, IMR0) | CAUSE_TX0);
    wr(t, IMR0, rd(t, IMR0) | rx0);
    g_assert_cmphex(rd(t, IMR0), ==, CAUSE_TX0 | rx0);
    g_assert_cmphex(rd(t, HI_CONTROL) & INTEL_DMA_MISC_AC, ==, 0);

    for (unsigned i = 0; i < 3; i++) {
        qtest_writel(t->qts, tgt, 0);
        tx_queue(t, 0x5100 + i, 12, 1);
        tx_doorbell(t);
        g_assert_cmphex(qtest_readl(t->qts, tgt), ==, 0x41);
        /* nhi_interrupt_work(): both dwords, cleared by the reads */
        g_assert_cmphex(isr0(t) & (CAUSE_TX0 | rx0), ==, CAUSE_TX0 | rx0);
        rd(t, ISR0 + 4);
        g_assert_cmphex(isr0(t) & (CAUSE_TX0 | rx0), ==, 0);
        rx_expect(t, 0x5100 + i, 12, 1);
        rx_post(t, 1);
    }
    /* a completion while the work has not run yet: still one status */
    qtest_writel(t->qts, tgt, 0);
    tx_queue(t, 0x5200, 12, 1);
    tx_queue(t, 0x5201, 12, 1);
    tx_doorbell(t);
    g_assert_cmphex(qtest_readl(t->qts, tgt), ==, 0x41);
    g_assert_cmphex(isr0(t) & (CAUSE_TX0 | rx0), ==, CAUSE_TX0 | rx0);
    g_assert_cmphex(isr0(t) & (CAUSE_TX0 | rx0), ==, 0);
    rx_expect(t, 0x5200, 12, 1);
    rx_expect(t, 0x5201, 12, 1);
    t_stop(t);
}

static void test_device_help(void)
{
    const char *qemu = g_getenv("QTEST_QEMU_BINARY");
    const char *argv[] = { qemu, "-device", "usb4-host,help", NULL };
    g_autofree char *out = NULL;
    g_autoptr(GError) err = NULL;
    int status;

    g_assert_nonnull(qemu);
    g_assert_true(g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_DEFAULT,
                               NULL, NULL, &out, NULL, &status, &err));
    g_assert_no_error(err);
    g_spawn_check_exit_status(status, &err);
    g_assert_no_error(err);
    g_assert_nonnull(strstr(out, "usb4-host options:"));
    g_assert_nonnull(strstr(out, "x-reply-faults=<str>"));
}

static void test_link_control(void)
{
    QTestState *qts = qtest_init("-nodefaults -machine pc "
                                 "-device usb4-host,id=u4,ports=1");
    const char *bad[] = { "0:up", "2:up", "1:4", "1:1x", "", "1:" };
    const char *good[] = { "1:down", "1:3", "1:restore", "1:up" };
    const char *fmt = "{'execute':'qom-set','arguments':{"
                      "'path':'/machine/peripheral/u4',"
                      "'property':'link-control','value':%s}}";

    for (size_t i = 0; i < ARRAY_SIZE(bad); i++) {
        qobject_unref(qtest_qmp_assert_failure_ref(qts, fmt, bad[i]));
    }
    for (size_t i = 0; i < ARRAY_SIZE(good); i++) {
        qtest_qmp_assert_success(qts, fmt, good[i]);
    }
    qtest_quit(qts);
}

static void test_display_mode(void)
{
    QTestState *qts = qtest_init("-nodefaults -machine q35 "
                                 "-device virtio-vga,id=vga,max_outputs=2 "
                                 "-device usb4-host,id=u4,display-port=1,"
                                 "display-mode=1280x720");
    QDict *rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': {"
                           "'path': '/machine/peripheral/u4',"
                           "'property': 'display-mode' } }");

    g_assert_cmpstr(qdict_get_str(rsp, "return"), ==, "1280x720");
    qobject_unref(rsp);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/usb4-host/link-control", test_link_control);
    qtest_add_func("/usb4-host/device-help", test_device_help);
#ifndef _WIN32
    qtest_add_func("/usb4-host/peer-hotplug", test_peer_hotplug);
#endif
    qtest_add_func("/usb4-host/identity", test_identity);
    qtest_add_func("/usb4-host/identity-q35", test_identity_q35);
    qtest_add_func("/usb4-host/loopback", test_loopback);
    qtest_add_func("/usb4-host/wraparound", test_wraparound);
    qtest_add_func("/usb4-host/rx-exhaustion", test_rx_exhaustion);
    qtest_add_func("/usb4-host/ordering", test_ordering);
    qtest_add_func("/usb4-host/rx-dma-error", test_rx_dma_error);
    qtest_add_func("/usb4-host/rx-overflow", test_overflow);
    qtest_add_func("/usb4-host/hi-reset", test_hi_reset);
    qtest_add_func("/usb4-host/isr-autoclear", test_isr_autoclear);
    qtest_add_func("/usb4-host/isr-noautoclear", test_isr_noautoclear);
    qtest_add_func("/usb4-host/intx", test_intx);
    qtest_add_func("/usb4-host/msi", test_msi);
    qtest_add_func("/usb4-host/msix", test_msix);
    qtest_add_func("/usb4-host/display-mode", test_display_mode);
    qtest_add_func("/usb4-host/polling", test_polling);
    qtest_add_func("/usb4-host/itr", test_itr);
    qtest_add_func("/usb4-host/adl-autoclear", test_adl_autoclear);
    qtest_add_func("/usb4-host/adl-autoclear-completion",
                   test_adl_autoclear_completion);
    qtest_add_func("/usb4-host/adl-autoclear-msi-intx",
                   test_adl_autoclear_msi_intx);
    qtest_add_func("/usb4-host/msix-autoclear-pending",
                   test_msix_autoclear_pending);
    qtest_add_func("/usb4-host/ring-disable", test_ring_disable);
    qtest_add_func("/usb4-host/vacancy", test_vacancy);
    qtest_add_func("/usb4-host/hotplug", test_hotplug);
    qtest_add_func("/usb4-host/linux-single-msi-ar",
                   test_linux_single_msi_ar);
    for (uintptr_t k = 0; k < 4 * ARRAY_SIZE(mcfg); k++) {
        g_autofree char *name = g_strdup_printf("/usb4-host/matrix/%s/%s",
                                                mcfg[k / 4].name,
                                                dlv_name[k % 4]);

        qtest_add_data_func(name, (const void *)k, test_matrix);
    }

    return g_test_run();
}
