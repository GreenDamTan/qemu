/*
 * qtest for the usb4-host QMP fault injection (usb4-emu docs/FAULTS.md,
 * roadmap M6): dropped, delayed and duplicated (stale) ring 0 replies,
 * surprise removal by x-cable at a chosen moment (during enumeration,
 * during NVMe I/O), injected host router and host interface resets, and
 * ICM safe mode in the outbound mailbox.
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. The ring 0 helpers are
 * those of usb4-icm-test.c (polling only: no MSI, MSI-X or INTx).
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "libqos/pci-pc.h"
#include "libqos/malloc-pc.h"
#include "hw/pci/pci_regs.h"
#include "qobject/qdict.h"
#include "qobject/qjson.h"
#include "qapi/error.h"

#define DEVFN                QPCI_DEVFN(4, 0)
#define U4_PATH              "/machine/peripheral/u4"
#define D0_PATH              "/machine/peripheral/d0"
#define TP_PATH              "/machine/peripheral/tp0"
#define TP_DEVFN             (3 << 3)

/* BAR0 (Spec Table 12-10, ICM-PROTOCOL.md 2.1) */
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
#define INMAIL_DATA          0x39900
#define INMAIL_CMD           0x39904
#define OUTMAIL              0x3990c

#define PDF_READ             1
#define PDF_WRITE            2
#define PDF_HOTPLUG          5
#define PDF_XDOMAIN_RESP     7
#define PDF_ICM_EVENT        10
#define PDF_ICM_CMD          11
#define PDF_ICM_RESP         12

#define DESC_DD              (1u << 21)
#define DESC_RS              (1u << 22)
#define DESC_IE              (1u << 23)

#define RING_N               16
#define BUF_SIZE             256
#define MS                   (1000 * 1000LL)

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

/* q35, tunnel port tp0, usb4-host u4 (@host_opts), a device d0 or none */
static T *t_start(const char *host_opts, const char *dev_opts,
                  const char *extra)
{
    T *t = g_new0(T, 1);
    int fd = g_file_open_tmp("usb4-fault-XXXXXX", &t->img, NULL);
    uint8_t sec[512];
    g_autofree char *dev = dev_opts ?
        g_strdup_printf("-device usb4-device,id=d0,bus=u4.0,port=1,%s",
                        dev_opts) : NULL;

    g_assert(fd >= 0);
    memset(sec, 0xa5, sizeof(sec));
    g_assert(write(fd, sec, sizeof(sec)) == sizeof(sec));
    g_assert(ftruncate(fd, 1024 * 1024) == 0);
    close(fd);
    t->qts = qtest_initf("-machine q35 "
                         "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
                         "support=off "
                         "-drive if=none,id=disk0,file=%s,format=raw "
                         "-device usb4-tunnel-port,id=tp0,bus=pcie.0,"
                         "addr=0x3,chassis=1,settle-ms=200 "
                         "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,"
                         "tunnel-port=tp0%s %s %s",
                         t->img, host_opts ? host_opts : "",
                         dev ? dev : "", extra ? extra : "");
    pc_alloc_init(&t->alloc, t->qts, ALLOC_NO_FLAGS);
    t->bus = qpci_new_pc(t->qts, &t->alloc);
    t->dev = qpci_device_find(t->bus, DEVFN);
    g_assert(t->dev);
    qpci_device_enable(t->dev);
    t->bar = qpci_iomap(t->dev, 0, NULL);
    return t;
}

#define AR       ",profile=tb3-alpine-ridge"
#define TB3_DEV  "dialect=tb3,drive=disk0,serial=QTFLT"

static void t_stop(T *t)
{
    g_free(t->dev);
    qpci_free_pc(t->bus);
    alloc_destroy(&t->alloc);
    qtest_quit(t->qts);
    unlink(t->img);
    g_free(t->img);
    g_free(t);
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

/* qom-set that must fail; returns the error description */
static char *qom_set_err(T *t, const char *path, const char *prop,
                         const char *json_val)
{
    QObject *val = qobject_from_json(json_val, &error_abort);
    QDict *rsp = qtest_qmp(t->qts, "{'execute': 'qom-set', 'arguments': "
                           "{'path': %s, 'property': %s, 'value': %p}}",
                           path, prop, val);
    char *desc;

    g_assert(qdict_haskey(rsp, "error"));
    desc = g_strdup(qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"));
    g_test_message("qom-set %s=%s: %s", prop, json_val, desc);
    qobject_unref(rsp);
    return desc;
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

static int64_t qom_get_int(T *t, const char *path, const char *prop)
{
    QDict *rsp = qtest_qmp(t->qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': %s}}", path, prop);
    int64_t v = qdict_get_int(rsp, "return");

    qobject_unref(rsp);
    return v;
}

static bool state_has(T *t, const char *needle)
{
    g_autofree char *s = qom_get_str(t, U4_PATH, "x-reply-fault-state");

    if (!strstr(s, needle)) {
        g_test_message("x-reply-fault-state: %s (wanted %s)", s, needle);
        return false;
    }
    return true;
}

/* USB4_REPLY_FAULT: returns the actions (caller frees) */
static char *wait_fault(T *t, unsigned *pdf)
{
    QDict *ev = qtest_qmp_eventwait_ref(t->qts, "USB4_REPLY_FAULT");
    QDict *data = qdict_get_qdict(ev, "data");
    char *acts = g_strdup(qdict_get_str(data, "actions"));

    g_assert_cmpstr(qdict_get_str(data, "qom-path"), ==, U4_PATH);
    if (pdf) {
        *pdf = qdict_get_int(data, "pdf");
    }
    qobject_unref(ev);
    return acts;
}

static void wait_stage(T *t, const char *stage)
{
    for (;;) {
        QDict *ev = qtest_qmp_eventwait_ref(t->qts, "USB4_TUNNEL_ENDPOINT");
        bool match = !strcmp(qdict_get_str(qdict_get_qdict(ev, "data"),
                                           "stage"), stage);

        qobject_unref(ev);
        if (match) {
            return;
        }
    }
}

static bool gate_open(T *t)
{
    g_autofree char *st = qom_get_str(t, TP_PATH, "endpoint");

    return strstr(st, "gate=open") != NULL;
}

/* ---- ring 0, raw mode ---- */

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
    wr(t, TX_RING(0) + RING_INDEX, t->tx_pi << 16);
}

/* The next received frame: its PDF and words; 0 if none arrived. */
static unsigned rx_recv(T *t, uint32_t *w, unsigned *n)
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

/* Acknowledge a hot plug event (Spec 6.8, Table 6-12; usb4-tb3dev-test) */
static void hp_ack(T *t, const uint32_t *w)
{
    uint32_t a[3] = {
        w[0] & 0x7fffffffu, w[1],
        7 | ((w[2] & 0x3f) << 8) | ((w[2] >> 31 ? 3u : 2u) << 30),
    };

    tx_frame(t, 3, a, 3);
}

/* As rx_recv(), acknowledging and skipping hot plug events */
static unsigned rx_recv_nohp(T *t, uint32_t *w, unsigned *n)
{
    unsigned pdf;

    while ((pdf = rx_recv(t, w, n)) == PDF_HOTPLUG) {
        hp_ack(t, w);
    }
    return pdf;
}

static unsigned expect(T *t, unsigned pdf, uint32_t *w)
{
    unsigned n = 0, got = rx_recv(t, w, &n);

    g_assert_cmpuint(got, ==, pdf);
    return n;
}

static void expect_none(T *t)
{
    uint32_t w[64];
    unsigned n;

    g_assert_cmpuint(rx_recv(t, w, &n), ==, 0);
}

/* Run the main loop (bottom halves, timers) for @ms of virtual time */
static void step(T *t, int64_t ms)
{
    qtest_clock_step(t->qts, ms * MS);
}

static uint32_t mailbox(T *t, uint8_t cmd)
{
    wr(t, INMAIL_DATA, 0);
    wr(t, INMAIL_CMD, (1u << 31) | cmd);
    return rd(t, INMAIL_CMD);
}

/* ICM-PROTOCOL.md 6.1 up to sending driver-ready; no response read */
static void icm_bind_send(T *t)
{
    uint32_t dr = 0x00000003;

    rings_setup(t);
    g_assert_cmphex(mailbox(t, 0x23), ==, 0x23);
    tx_frame(t, PDF_ICM_CMD, &dr, 1);
}

static void expect_driver_ready(T *t)
{
    uint32_t w[64];

    g_assert_cmpuint(expect(t, PDF_ICM_RESP, w), ==, 2);
    g_assert_cmphex(w[0] & 0xff, ==, 0x03);
}

/* Control packet read request (Spec Table 6-2) */
static void ctl_read_send(T *t, uint64_t route, unsigned cs, unsigned adp,
                          unsigned off, unsigned n)
{
    uint32_t f[3] = {
        route >> 32, (uint32_t)route,
        off | (n << 13) | (adp << 19) | (cs << 25),
    };

    tx_frame(t, PDF_READ, f, 3);
}

/* Blocking read of @n dwords (hot plug events skipped, not acked) */
static void ctl_read(T *t, uint64_t route, unsigned cs, unsigned adp,
                     unsigned off, unsigned n, uint32_t *out)
{
    uint32_t w[64];
    unsigned got;

    ctl_read_send(t, route, cs, adp, off, n);
    g_assert_cmpuint(rx_recv_nohp(t, w, &got), ==, PDF_READ);
    g_assert_cmpuint(got, ==, 3 + n);
    memcpy(out, &w[3], 4 * n);
}

static void ctl_write(T *t, uint64_t route, unsigned cs, unsigned adp,
                      unsigned off, unsigned n, const uint32_t *in)
{
    uint32_t f[3 + 16], w[64];
    unsigned got;

    f[0] = route >> 32;
    f[1] = (uint32_t)route;
    f[2] = off | (n << 13) | (adp << 19) | (cs << 25);
    memcpy(&f[3], in, 4 * n);
    tx_frame(t, PDF_WRITE, f, 3 + n);
    g_assert_cmpuint(rx_recv_nohp(t, w, &got), ==, PDF_WRITE);
}

/*
 * Software CM first steps (usb4-tb3dev-test.c host_enumerate and
 * tb3_configure): host router configured, host lane adapter 1 unlocked,
 * so the device router behind it answers at route 1.
 */
static void sw_cm_start(T *t)
{
    uint32_t v[4];

    ctl_read(t, 0, 2, 0, 1, 4, v);
    v[2] |= 1u << 31;
    v[3] = (v[3] & ~0xff00u) | 0x1000;
    ctl_write(t, 0, 2, 0, 1, 4, v);
    ctl_read(t, 0, 1, 1, 4, 1, v);
    v[0] &= ~(1u << 31);
    ctl_write(t, 0, 1, 1, 4, 1, v);
    step(t, 20);
}

/* ---- tests ---- */

/*
 * Dropped, delayed and duplicated ICM responses (Alpine Ridge firmware
 * CM): a dropped driver-ready response never comes and the next one
 * does; a delayed one comes after its delay in virtual time; a dup
 * comes now and again (stale) after the delay.
 */
static void test_icm_drop_delay_dup(void)
{
    T *t = t_start(AR ",x-reply-faults=\"pdf=icm-resp code=3 act=drop\"",
                   NULL, NULL);
    g_autofree char *acts = NULL;
    unsigned pdf;
    uint32_t dr = 0x00000003;

    /* dropped */
    icm_bind_send(t);
    acts = wait_fault(t, &pdf);
    g_assert_cmpstr(acts, ==, "drop");
    g_assert_cmpuint(pdf, ==, PDF_ICM_RESP);
    step(t, 1000);
    expect_none(t);
    g_assert(state_has(t, "rule0=1/1 dropped=1 delayed=0 pending=0"));
    /* one-shot: the retry is answered */
    tx_frame(t, PDF_ICM_CMD, &dr, 1);
    expect_driver_ready(t);
    g_assert(state_has(t, "rule0=2/1 "));

    /* delayed by 500 ms */
    qom_set_str(t, U4_PATH, "x-reply-faults",
                "pdf=icm-resp code=3 act=delay delay=500");
    tx_frame(t, PDF_ICM_CMD, &dr, 1);
    expect_none(t);
    g_assert(state_has(t, "pending=1"));
    step(t, 499);
    expect_none(t);
    step(t, 1);
    expect_driver_ready(t);
    g_assert(state_has(t, "rule0=1/1 dropped=1 delayed=1 pending=0"));

    /* duplicated: now, and a stale copy 300 ms later */
    qom_set_str(t, U4_PATH, "x-reply-faults",
                "pdf=icm-resp code=3 act=dup delay=300");
    tx_frame(t, PDF_ICM_CMD, &dr, 1);
    expect_driver_ready(t);
    expect_none(t);
    step(t, 300);
    expect_driver_ready(t);
    expect_none(t);

    /* repeat=on from nth=2: the 1st passes, the 2nd and 3rd drop */
    qom_set_str(t, U4_PATH, "x-reply-faults",
                "pdf=icm-resp nth=2 repeat=on act=drop");
    tx_frame(t, PDF_ICM_CMD, &dr, 1);
    expect_driver_ready(t);
    tx_frame(t, PDF_ICM_CMD, &dr, 1);
    tx_frame(t, PDF_ICM_CMD, &dr, 1);
    expect_none(t);
    g_assert(state_has(t, "rule0=3/2 "));
    /* rules cleared: back to normal */
    qom_set_str(t, U4_PATH, "x-reply-faults", "");
    tx_frame(t, PDF_ICM_CMD, &dr, 1);
    expect_driver_ready(t);
    t_stop(t);
}

/* A delayed reply is lost in a host interface reset, not delivered */
static void test_delay_vs_reset(void)
{
    T *t = t_start(AR ",x-reply-faults=\"pdf=icm-resp act=delay "
                   "delay=200\"", NULL, NULL);

    icm_bind_send(t);
    g_assert(state_has(t, "pending=1"));
    qom_set_str(t, U4_PATH, "x-host-reset", "interface");
    g_assert(state_has(t, "pending=0 resets=router:0,interface:1"));
    /* the reset disabled the rings */
    g_assert_cmphex(rd(t, TX_CTRL(0)), ==, 0);
    g_assert_cmphex(rd(t, RX_CTRL(0)), ==, 0);
    step(t, 1000);
    rings_setup(t);
    expect_none(t);
    t_stop(t);
}

/*
 * Injected host resets: a QMP reset, then one fired by a rule when the
 * driver-ready response is queued (the response is delivered, then the
 * bottom half resets the host and the rings read disabled).
 */
static void test_host_reset(void)
{
    T *t = t_start(AR, NULL, NULL);
    g_autofree char *cnt = NULL, *err = NULL, *acts = NULL;
    int i;

    icm_bind_send(t);
    expect_driver_ready(t);
    qom_set_str(t, U4_PATH, "x-host-reset", "router");
    g_assert_cmphex(rd(t, TX_CTRL(0)), ==, 0);
    g_assert_cmphex(rd(t, RX_CTRL(0)), ==, 0);
    cnt = qom_get_str(t, U4_PATH, "x-host-reset");
    g_assert_cmpstr(cnt, ==, "router=1 interface=0");
    err = qom_set_err(t, U4_PATH, "x-host-reset", "'everything'");
    g_assert(strstr(err, "router or interface"));
    /* the firmware CM came back: a new bind is answered */
    icm_bind_send(t);
    expect_driver_ready(t);

    qom_set_str(t, U4_PATH, "x-reply-faults",
                "pdf=icm-resp code=3 act=host-reset");
    rings_setup(t);
    {
        uint32_t dr = 0x00000003;

        tx_frame(t, PDF_ICM_CMD, &dr, 1);
    }
    acts = wait_fault(t, NULL);
    g_assert_cmpstr(acts, ==, "host-reset");
    for (i = 0; i < 100 && rd(t, RX_CTRL(0)); i++) {
        step(t, 1);
    }
    g_assert_cmphex(rd(t, RX_CTRL(0)), ==, 0);
    /* the response landed in descriptor 0 before the reset */
    g_assert_cmphex(qtest_readl(t->qts, t->rx_ring + 8) &
                    (DESC_DD | 0xf000 | 0xfff), ==,
                    DESC_DD | (PDF_ICM_RESP << 12) | 12);
    g_assert(state_has(t, "resets=router:2,interface:0"));
    t_stop(t);
}

/* ICM safe mode: operating mode 0 in outbound mailbox bits 11:8 (2.3) */
static void test_icm_safe_mode(void)
{
    T *t = t_start(AR, NULL, NULL);
    g_autofree char *err = NULL;

    /* default unchanged: connection manager mode, as captured */
    g_assert_cmphex(rd(t, OUTMAIL), ==, 0x800003f0);
    g_assert_cmpint(qom_get_int(t, U4_PATH, "x-icm-mode"), ==, 3);
    qtest_qmp_assert_success(t->qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'x-icm-mode', "
                             "'value': 0}}", U4_PATH);
    g_assert_cmphex(rd(t, OUTMAIL), ==, 0x800000f0);
    err = qom_set_err(t, U4_PATH, "x-icm-mode", "16");
    g_assert(strstr(err, "0..15"));
    g_assert_cmphex(rd(t, OUTMAIL), ==, 0x800000f0);
    t_stop(t);

    /* set on the command line: safe mode from power-on */
    t = t_start(AR ",x-icm-mode=0", NULL, NULL);
    g_assert_cmphex((rd(t, OUTMAIL) >> 8) & 0xf, ==, 0);
    t_stop(t);
}

/*
 * Surprise removal during enumeration under the firmware CM: the
 * device-connected event for the router is dropped and the cable pulled
 * in the same moment, so the guest only hears of it going; the router
 * is gone (x-attached off). Putting the cable back announces it again.
 */
static void test_icm_unplug_enum(void)
{
    T *t = t_start(AR ",x-reply-faults=\"pdf=icm-event code=3 "
                   "act=drop+unplug dev=d0\"", TB3_DEV, NULL);
    g_autofree char *acts = NULL;
    uint32_t w[64];
    unsigned n;
    int i;

    g_assert_true(qom_get_bool(t, D0_PATH, "x-attached"));
    g_assert_true(qom_get_bool(t, D0_PATH, "x-cable"));
    icm_bind_send(t);
    expect_driver_ready(t);
    acts = wait_fault(t, NULL);
    g_assert_cmpstr(acts, ==, "drop+unplug");
    for (i = 0; i < 100 && qom_get_bool(t, D0_PATH, "x-attached"); i++) {
        step(t, 1);
    }
    g_assert_false(qom_get_bool(t, D0_PATH, "x-attached"));
    g_assert_false(qom_get_bool(t, D0_PATH, "x-cable"));
    /*
     * The firmware CM announced the router (the guest lost that event)
     * and now reports it gone: the guest sees a device-disconnected for
     * a connection it never heard of, then nothing.
     */
    step(t, 100);
    g_assert_cmpuint(expect(t, PDF_ICM_EVENT, w), ==, 2);
    g_assert_cmphex(w[0] & 0xff, ==, 0x04);
    g_assert_cmphex(w[1], ==, 0x00110000);
    expect_none(t);

    /* cable back: device connected (the rule was one-shot) */
    qom_set_bool(t, D0_PATH, "x-cable", true);
    g_assert_true(qom_get_bool(t, D0_PATH, "x-attached"));
    for (i = 0; i < 100 && !rx_recv(t, w, &n); i++) {
        step(t, 10);
    }
    g_assert_cmpuint(i, <, 100);
    g_assert_cmphex(w[0] & 0xff, ==, 0x03);
    g_assert_cmpuint(n, ==, 61);
    t_stop(t);
}

/* ---- NVMe behind the tunnel, for the during-I/O case ---- */

#define WIN_MEM      0xe8000000ull
#define WIN_MEM_REG  0xe800e800u
#define NVME_CC      0x14
#define NVME_CSTS    0x1c
#define NVME_AQA     0x24
#define NVME_ASQ     0x28
#define NVME_ACQ     0x30
#define QSIZE        16
#define RAM_ASQ      0x1000000ull
#define RAM_ACQ      0x1001000ull
#define RAM_SQ1      0x1002000ull
#define RAM_CQ1      0x1003000ull
#define RAM_BUF      0x1010000ull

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

/* CQE for @cid of queue @q at @head with phase 1, waited for (bounded) */
static bool nvme_cqe(T *t, uint64_t cq, unsigned head, unsigned cid,
                     int tries)
{
    for (int i = 0; i < tries; i++) {
        uint32_t dw3 = qtest_readl(t->qts, cq + head * 16 + 12);

        if ((dw3 >> 16) & 1) {
            g_assert_cmpuint(dw3 & 0xffff, ==, cid);
            g_assert_cmphex(dw3 >> 17, ==, 0);
            return true;
        }
        g_usleep(1000);
    }
    return false;
}

static void nvme_submit(T *t, uint64_t sq, unsigned qid, unsigned tail,
                        const uint32_t *sqe)
{
    qtest_memwrite(t->qts, sq + tail * 64, sqe, 64);
    qtest_writel(t->qts, WIN_MEM + 0x1000 + qid * 8, tail + 1);
}

/* Admin queues, I/O queue pair 1, polled (CQ interrupts off) */
static void nvme_bringup(T *t)
{
    uint32_t sqe[16] = { 0 };

    qtest_memset(t->qts, RAM_ASQ, 0, 0x4000);
    qtest_writel(t->qts, WIN_MEM + NVME_AQA, ((QSIZE - 1) << 16) | (QSIZE - 1));
    qtest_writeq(t->qts, WIN_MEM + NVME_ASQ, RAM_ASQ);
    qtest_writeq(t->qts, WIN_MEM + NVME_ACQ, RAM_ACQ);
    qtest_writel(t->qts, WIN_MEM + NVME_CC, 0x00460001);
    for (int i = 0; i < 2000 &&
         !(qtest_readl(t->qts, WIN_MEM + NVME_CSTS) & 1); i++) {
        g_usleep(1000);
    }
    g_assert_cmphex(qtest_readl(t->qts, WIN_MEM + NVME_CSTS), ==, 1);
    /* create I/O CQ 1 (polled), then SQ 1 */
    sqe[0] = 0x05 | (1u << 16);
    sqe[6] = (uint32_t)RAM_CQ1;
    sqe[10] = ((QSIZE - 1) << 16) | 1;
    sqe[11] = 0x1;
    nvme_submit(t, RAM_ASQ, 0, 0, sqe);
    g_assert(nvme_cqe(t, RAM_ACQ, 0, 1, 2000));
    memset(sqe, 0, sizeof(sqe));
    sqe[0] = 0x01 | (2u << 16);
    sqe[6] = (uint32_t)RAM_SQ1;
    sqe[10] = ((QSIZE - 1) << 16) | 1;
    sqe[11] = (1u << 16) | 1;
    nvme_submit(t, RAM_ASQ, 0, 1, sqe);
    g_assert(nvme_cqe(t, RAM_ACQ, 1, 2, 2000));
}

/*
 * Surprise removal during I/O under the firmware CM: an approved tunnel,
 * an NVMe read held by the tunnel port's harness (fetched, not
 * completed, docs/HARNESS.md), then the cable pulled with x-cable. The
 * gate closes in that call, the guest gets device-disconnected, the read
 * never completes, and the replug announces the device again.
 */
static void test_icm_unplug_io(void)
{
    T *t = t_start(AR, TB3_DEV, NULL);
    uint32_t w[64], cmd[6], uuid[4], sqe[16] = { 0 };
    unsigned n, id;
    int exp, i;

    icm_bind_send(t);
    expect_driver_ready(t);
    n = expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(n, ==, 61);
    memcpy(uuid, &w[1], 16);
    id = (w[5] >> 8) & 0xff;
    cmd[0] = 0x00000004;
    memcpy(&cmd[1], uuid, 16);
    cmd[5] = 0x10 | (id << 8);
    tx_frame(t, PDF_ICM_CMD, cmd, 6);
    g_assert_cmpuint(expect(t, PDF_ICM_RESP, w), ==, 6);
    g_assert_cmphex(w[0], ==, 0x01000004);
    g_assert_true(gate_open(t));
    wait_stage(t, "inserted");

    /* tp0: bus 1, memory window, the NVMe's BAR0 in it */
    cfg_writel(t, 0, TP_DEVFN, 0x18, 0x00010100);
    cfg_writel(t, 0, TP_DEVFN, 0x20, WIN_MEM_REG);
    cfg_writel(t, 0, TP_DEVFN, 0x04, 0x0006);
    /* PCI Express capability: Slot Control, power on (as HARNESS.md) */
    exp = cfg_readl(t, 0, TP_DEVFN, 0x34) & 0xfc;
    while (exp && (cfg_readl(t, 0, TP_DEVFN, exp) & 0xff) != 0x10) {
        exp = (cfg_readl(t, 0, TP_DEVFN, exp) >> 8) & 0xfc;
    }
    g_assert_cmpint(exp, !=, 0);
    cfg_writel(t, 0, TP_DEVFN, exp + 0x18, 0x0100);
    cfg_writel(t, 1, 0, 0x10, (uint32_t)WIN_MEM);
    cfg_writel(t, 1, 0, 0x14, WIN_MEM >> 32);
    cfg_writel(t, 1, 0, 0x04, 0x0006);
    nvme_bringup(t);

    /* a read, held at fetch */
    qom_set_str(t, TP_PATH, "x-faults", "at=fetch op=read act=hold");
    qtest_memset(t->qts, RAM_BUF, 0x5a, 512);
    sqe[0] = 0x02 | (7u << 16);
    sqe[1] = 1;
    sqe[6] = (uint32_t)RAM_BUF;
    nvme_submit(t, RAM_SQ1, 1, 0, sqe);
    for (i = 0; i < 2000; i++) {
        g_autofree char *held = qom_get_str(t, TP_PATH, "x-release");

        if (*held) {
            break;
        }
        g_usleep(1000);
    }
    g_assert_cmpint(i, <, 2000);

    /* the cable is pulled while the read is in flight */
    qom_set_bool(t, D0_PATH, "x-cable", false);
    g_assert_false(gate_open(t));
    g_assert_false(qom_get_bool(t, D0_PATH, "x-attached"));
    g_assert_cmphex(qtest_readl(t->qts, WIN_MEM + NVME_CSTS), ==,
                    0xffffffff);
    n = expect(t, PDF_ICM_EVENT, w);
    g_assert_cmpuint(n, ==, 2);
    g_assert_cmphex(w[0] & 0xff, ==, 0x04);         /* disconnected */
    g_assert_cmphex(w[1], ==, 0x00110000);
    wait_stage(t, "removed");
    g_assert(!nvme_cqe(t, RAM_CQ1, 0, 7, 50));
    g_assert(qtest_readb(t->qts, RAM_BUF) == 0x5a);

    /* replug: announced again, not approved (a new connection) */
    qom_set_bool(t, D0_PATH, "x-cable", true);
    for (i = 0; i < 100 && !rx_recv(t, w, &n); i++) {
        step(t, 10);
    }
    g_assert_cmpuint(i, <, 100);
    g_assert_cmphex(w[0] & 0xff, ==, 0x03);
    g_assert_false(gate_open(t));
    t_stop(t);
}

/*
 * Generic profile (software CM): a dropped read response to one route,
 * then a surprise removal during enumeration: the read of the device
 * router at route 1 is dropped and the cable pulled, so the CM gets no
 * answer and a hot unplug event from the host router's lane adapter.
 */
static void test_generic_drop_unplug(void)
{
    T *t = t_start(",x-reply-faults=\"pdf=read route=0 nth=2 act=drop\"",
                   TB3_DEV, NULL);
    g_autofree char *acts = NULL;
    uint32_t w[64];
    unsigned n, pdf;
    int i;
    bool unplug = false;

    rings_setup(t);
    ctl_read_send(t, 0, 2, 0, 0, 1);
    g_assert_cmpuint(rx_recv_nohp(t, w, &n), ==, PDF_READ);
    ctl_read_send(t, 0, 2, 0, 0, 1);
    step(t, 10);
    g_assert_cmpuint(rx_recv_nohp(t, w, &n), ==, 0);
    acts = wait_fault(t, &pdf);
    g_assert_cmpstr(acts, ==, "drop");
    g_assert_cmpuint(pdf, ==, PDF_READ);
    g_free(acts);
    ctl_read_send(t, 0, 2, 0, 0, 1);
    g_assert_cmpuint(rx_recv_nohp(t, w, &n), ==, PDF_READ);
    g_assert(state_has(t, "rule0=3/1 dropped=1"));

    /* the device router answers at route 1 ... */
    sw_cm_start(t);
    ctl_read_send(t, 1, 2, 0, 0, 1);
    g_assert_cmpuint(rx_recv_nohp(t, w, &n), ==, PDF_READ);
    g_assert_cmphex(w[1], ==, 1);
    /* ... until it is pulled while the CM reads it */
    qom_set_str(t, U4_PATH, "x-reply-faults",
                "pdf=read route=1 act=drop+unplug dev=d0");
    ctl_read_send(t, 1, 2, 0, 1, 1);
    acts = wait_fault(t, &pdf);
    g_assert_cmpstr(acts, ==, "drop+unplug");
    g_assert_cmpuint(pdf, ==, PDF_READ);
    for (i = 0; i < 100 && !unplug; i++) {
        step(t, 5);
        while ((pdf = rx_recv(t, w, &n))) {
            g_assert_cmpuint(pdf, ==, PDF_HOTPLUG);
            hp_ack(t, w);
            /* host router (route 0), unplug bit 31 */
            if (!(w[0] & 0x7fffffffu) && !w[1] && (w[2] >> 31)) {
                unplug = true;
            }
        }
    }
    g_assert_true(unplug);
    g_assert_false(qom_get_bool(t, D0_PATH, "x-attached"));
    g_assert(state_has(t, "rule0=1/1 dropped=2"));

    /* cable back: once unlocked again, the router answers at route 1 */
    qom_set_bool(t, D0_PATH, "x-cable", true);
    g_assert_true(qom_get_bool(t, D0_PATH, "x-attached"));
    step(t, 20);
    sw_cm_start(t);
    ctl_read_send(t, 1, 2, 0, 0, 1);
    g_assert_cmpuint(rx_recv_nohp(t, w, &n), ==, PDF_READ);
    t_stop(t);
}

/* A replug rule, and a cable already out at start-up */
static void test_cable_props(void)
{
    T *t = t_start(AR, TB3_DEV ",x-cable=off", NULL);
    uint32_t w[64];
    unsigned n;
    int i;

    g_assert_false(qom_get_bool(t, D0_PATH, "x-attached"));
    /* the driver-ready response puts the cable in (bottom half) */
    qom_set_str(t, U4_PATH, "x-reply-faults",
                "pdf=icm-resp code=3 act=replug dev=d0");
    icm_bind_send(t);
    expect_driver_ready(t);
    for (i = 0; i < 100 && !rx_recv(t, w, &n); i++) {
        step(t, 10);
    }
    g_assert_cmpuint(i, <, 100);
    g_assert_cmphex(w[0] & 0xff, ==, 0x03);
    g_assert_true(qom_get_bool(t, D0_PATH, "x-attached"));
    /* idempotent */
    qom_set_bool(t, D0_PATH, "x-cable", true);
    g_assert_true(qom_get_bool(t, D0_PATH, "x-attached"));
    t_stop(t);
}

/* Malformed rules are refused and leave the previous ones in force */
static void test_bad_rules(void)
{
    static const char *const bad[] = {
        "'act=explode'",
        "'pdf=read'",
        "'pdf=bogus act=drop'",
        "'pdf=16 act=drop'",
        "'act=unplug'",
        "'act=delay'",
        "'pdf=icm-resp route=1 act=drop'",
        "'nth=0 act=drop'",
        "'color=red act=drop'",
        "'act=drop;act=bogus'",
        "'drop'",
    };
    T *t = t_start(NULL, NULL, NULL);
    g_autofree char *cur = NULL;

    qom_set_str(t, U4_PATH, "x-reply-faults", "pdf=write act=drop");
    for (unsigned i = 0; i < ARRAY_SIZE(bad); i++) {
        g_autofree char *err = qom_set_err(t, U4_PATH, "x-reply-faults",
                                           bad[i]);

        g_assert(strstr(err, "x-reply-faults"));
    }
    cur = qom_get_str(t, U4_PATH, "x-reply-faults");
    g_assert_cmpstr(cur, ==, "pdf=write act=drop");
    g_assert(state_has(t, "rule0=0/0 dropped=0"));
    t_stop(t);
}

static void test_peer_logout(void)
{
    T *t = t_start(NULL, NULL, "-netdev hubport,id=br,hubid=9 "
                   "-device usb4-peer,id=peer,bus=u4.0,port=1,netdev=br,"
                   "mac=52:54:00:12:34:56");
    /* Linux thunderbolt_ip_logout, including the peer's MAC-based UUID. */
    uint32_t req[] = {
        0, 1, 14, 0x9e588f79, 0x478a1636, 0x6456c697, 0xddc820a9,
        1, 2, 3, 4, 0x12005452, 0x00405634, 0x80, 0, 2, 42,
    };
    uint32_t reply[64];
    unsigned n;

    rings_setup(t);
    qtest_qmp_device_del(t->qts, "peer");
    /* No stale login or logout for a different destination. */
    req[11]++;
    tx_frame(t, PDF_XDOMAIN_RESP, req, ARRAY_SIZE(req));
    g_assert_cmpuint(rx_recv_nohp(t, reply, &n), ==, 0);
    req[11]--;
    req[15] = 0;
    tx_frame(t, PDF_XDOMAIN_RESP, req, ARRAY_SIZE(req));
    g_assert_cmpuint(rx_recv_nohp(t, reply, &n), ==, 0);
    req[15] = 2;
    tx_frame(t, PDF_XDOMAIN_RESP, req, ARRAY_SIZE(req));
    g_assert_cmpuint(rx_recv_nohp(t, reply, &n), ==, PDF_XDOMAIN_RESP);
    g_assert_cmpuint(n, ==, 18);
    g_assert_cmpmem(reply + 7, 16, req + 11, 16);
    g_assert_cmpmem(reply + 11, 16, req + 7, 16);
    g_assert_cmpuint(reply[15], ==, 3);
    g_assert_cmpuint(reply[16], ==, 42);
    g_assert_cmpuint(reply[17], ==, 0);

    /* Reconnect before the guest has processed the old removal. */
    qtest_qmp_assert_success(t->qts, "{'execute': 'device_add', 'arguments': "
                             "{'driver':'usb4-peer','id':'replacement',"
                             "'bus':'u4.0','port':1,'netdev':'br',"
                             "'mac':'52:54:00:12:34:57'}}");
    req[16]++;
    tx_frame(t, PDF_XDOMAIN_RESP, req, ARRAY_SIZE(req));
    g_assert_cmpuint(rx_recv_nohp(t, reply, &n), ==, PDF_XDOMAIN_RESP);
    g_assert_cmpuint(n, ==, 18);
    g_assert_cmpmem(reply + 7, 16, req + 11, 16);
    g_assert_cmpuint(reply[15], ==, 3);
    g_assert_cmpuint(reply[16], ==, 43);
    t_stop(t);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/usb4-fault/icm-drop-delay-dup", test_icm_drop_delay_dup);
    qtest_add_func("/usb4-fault/delay-vs-reset", test_delay_vs_reset);
    qtest_add_func("/usb4-fault/host-reset", test_host_reset);
    qtest_add_func("/usb4-fault/icm-safe-mode", test_icm_safe_mode);
    qtest_add_func("/usb4-fault/icm-unplug-enum", test_icm_unplug_enum);
    qtest_add_func("/usb4-fault/icm-unplug-io", test_icm_unplug_io);
    qtest_add_func("/usb4-fault/generic-drop-unplug",
                   test_generic_drop_unplug);
    qtest_add_func("/usb4-fault/cable-props", test_cable_props);
    qtest_add_func("/usb4-fault/bad-rules", test_bad_rules);
    qtest_add_func("/usb4-fault/peer-logout", test_peer_logout);

    return g_test_run();
}
