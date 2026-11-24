/*
 * qtest for the usb4-emu test harness (docs/HARNESS.md): NVMe fault
 * rules, harness gate overrides, controller timing faults, lost INTx,
 * the debug port, namespace layouts and the measurement trace events.
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qapi/error.h"
#include "qemu/cutils.h"
#include "qobject/qdict.h"
#include "qobject/qjson.h"

#define TP_PATH     "/machine/peripheral/tp0"
#define TP_DEVFN    (3 << 3)
#define TB_PATH     "/machine/peripheral/tb0"
#define TB_DEVFN    (5 << 3)
#define TB_EP_DEVFN (1 << 3)
#define WIN_MEM     0xe0000000ull
#define WIN_MEM_REG 0xe000e000u
#define DBG_PORT    0x5a0           /* usb4-debug-port default */

#define NVME_CC     0x14
#define NVME_CSTS   0x1c
#define NVME_AQA    0x24
#define NVME_ASQ    0x28
#define NVME_ACQ    0x30
#define NVME_CC_ON  0x00460001u     /* IOCQES 4, IOSQES 6, EN */

#define QSIZE       16
#define RAM_ASQ     0x100000ull
#define RAM_ACQ     0x101000ull
#define RAM_SQ1     0x102000ull
#define RAM_CQ1     0x103000ull
#define RAM_ID      0x104000ull
#define RAM_BUF     0x110000ull
#define RAM_BUF2    0x111000ull

#define PATTERN     0xa5            /* sector 0 of the image */
#define PATTERN1    0x3c            /* sector 1 */
#define SENTINEL    0x5a

static uint32_t cfg_addr(int bus, int devfn, int off)
{
    return 0x80000000u | (bus << 16) | (devfn << 8) | (off & 0xfc);
}

static uint32_t cfg_readl(QTestState *qts, int bus, int devfn, int off)
{
    qtest_outl(qts, 0xcf8, cfg_addr(bus, devfn, off));
    return qtest_inl(qts, 0xcfc);
}

static void cfg_writel(QTestState *qts, int bus, int devfn, int off,
                       uint32_t val)
{
    qtest_outl(qts, 0xcf8, cfg_addr(bus, devfn, off));
    qtest_outl(qts, 0xcfc, val);
}

static int find_exp_cap(QTestState *qts)
{
    int pos = cfg_readl(qts, 0, TP_DEVFN, 0x34) & 0xfc;

    while (pos) {
        uint32_t hdr = cfg_readl(qts, 0, TP_DEVFN, pos);

        if ((hdr & 0xff) == 0x10) {
            return pos;
        }
        pos = (hdr >> 8) & 0xfc;
    }
    g_assert_not_reached();
}

static void qom_set_str(QTestState *qts, const char *path, const char *prop,
                        const char *val)
{
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': %s, 'value': %s}}",
                             path, prop, val);
}

static void qom_set_int(QTestState *qts, const char *path, const char *prop,
                        int64_t val)
{
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': %s, 'value': %"
                             PRId64 "}}", path, prop, val);
}

static void qom_set_bool(QTestState *qts, const char *path, const char *prop,
                         bool val)
{
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': %s, 'value': %i}}",
                             path, prop, val);
}

static char *qom_get_str(QTestState *qts, const char *path, const char *prop)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': %s}}", path, prop);
    char *s = g_strdup(qdict_get_str(rsp, "return"));

    qobject_unref(rsp);
    return s;
}

static bool str_has(QTestState *qts, const char *path, const char *prop,
                    const char *needle)
{
    g_autofree char *s = qom_get_str(qts, path, prop);

    return strstr(s, needle) != NULL;
}

static uint64_t wait_stage(QTestState *qts, const char *stage)
{
    for (;;) {
        QDict *ev = qtest_qmp_eventwait_ref(qts, "USB4_TUNNEL_ENDPOINT");
        QDict *data = qdict_get_qdict(ev, "data");
        bool match = !strcmp(qdict_get_str(data, "stage"), stage);
        uint64_t gen = qdict_get_int(data, "generation");

        qobject_unref(ev);
        if (match) {
            return gen;
        }
    }
}

/* Wait for USB4_HARNESS; returns its trigger (caller frees). */
static char *wait_fired(QTestState *qts, char **actions)
{
    QDict *ev = qtest_qmp_eventwait_ref(qts, "USB4_HARNESS");
    QDict *data = qdict_get_qdict(ev, "data");
    char *trig = g_strdup(qdict_get_str(data, "trigger"));

    if (actions) {
        *actions = g_strdup(qdict_get_str(data, "actions"));
    }
    qobject_unref(ev);
    return trig;
}

/* A 1 MiB raw image; sector 0 is PATTERN, sector 1 PATTERN1. */
static char *make_img(void)
{
    char *img = NULL;
    int fd = g_file_open_tmp("usb4-harness-XXXXXX", &img, NULL);
    uint8_t sec[1024];

    g_assert(fd >= 0);
    g_assert(ftruncate(fd, 1024 * 1024) == 0);
    memset(sec, PATTERN, 512);
    memset(sec + 512, PATTERN1, 512);
    g_assert(write(fd, sec, sizeof(sec)) == sizeof(sec));
    close(fd);
    return img;
}

/* ---- a minimal NVMe driver over qtest ---- */

typedef struct Nv {
    QTestState *qts;
    uint64_t bar;
    uint64_t sq[2], cq[2];
    uint16_t sq_tail[2], cq_head[2];
    uint8_t phase[2];
    uint16_t cid;
} Nv;

static void nv_reg_init(Nv *nv, QTestState *qts, uint64_t bar)
{
    memset(nv, 0, sizeof(*nv));
    nv->qts = qts;
    nv->bar = bar;
    nv->sq[0] = RAM_ASQ;
    nv->cq[0] = RAM_ACQ;
    nv->sq[1] = RAM_SQ1;
    nv->cq[1] = RAM_CQ1;
    nv->phase[0] = nv->phase[1] = 1;
}

static uint32_t nv_csts(Nv *nv)
{
    return qtest_readl(nv->qts, nv->bar + NVME_CSTS);
}

/* Admin queues and CC.EN; RDY is not waited for. */
static void nv_enable(Nv *nv)
{
    QTestState *qts = nv->qts;

    qtest_memset(qts, RAM_ASQ, 0, 0x2000);
    nv->sq_tail[0] = nv->cq_head[0] = 0;
    nv->phase[0] = 1;
    qtest_writel(qts, nv->bar + NVME_AQA,
                 ((QSIZE - 1) << 16) | (QSIZE - 1));
    qtest_writeq(qts, nv->bar + NVME_ASQ, RAM_ASQ);
    qtest_writeq(qts, nv->bar + NVME_ACQ, RAM_ACQ);
    qtest_writel(qts, nv->bar + NVME_CC, NVME_CC_ON);
}

static uint16_t nv_submit(Nv *nv, int q, uint8_t opc, uint32_t nsid,
                          uint64_t prp1, uint32_t c10, uint32_t c11,
                          uint32_t c12)
{
    uint32_t sqe[16] = { 0 };
    uint16_t cid = ++nv->cid;

    sqe[0] = opc | ((uint32_t)cid << 16);
    sqe[1] = nsid;
    sqe[6] = prp1;
    sqe[7] = prp1 >> 32;
    sqe[10] = c10;
    sqe[11] = c11;
    sqe[12] = c12;
    qtest_memwrite(nv->qts, nv->sq[q] + nv->sq_tail[q] * 64, sqe,
                   sizeof(sqe));
    nv->sq_tail[q] = (nv->sq_tail[q] + 1) % QSIZE;
    qtest_writel(nv->qts, nv->bar + 0x1000 + q * 8, nv->sq_tail[q]);
    return cid;
}

/*
 * The next CQE of @q is in memory (no doorbell). It must be for command
 * @cid (unless @cid is negative) of submission queue @q.
 */
static bool nv_peek(Nv *nv, int q, int cid, uint32_t *dw0, uint16_t *status)
{
    uint32_t cqe[4];

    qtest_memread(nv->qts, nv->cq[q] + nv->cq_head[q] * 16, cqe,
                  sizeof(cqe));
    if (((cqe[3] >> 16) & 1) != nv->phase[q]) {
        return false;
    }
    g_assert_cmpuint(cqe[2] >> 16, ==, q);                  /* SQ ID */
    if (cid >= 0) {
        g_assert_cmpuint(cqe[3] & 0xffff, ==, cid);         /* CID */
    }
    if (dw0) {
        *dw0 = cqe[0];
    }
    if (status) {
        *status = cqe[3] >> 17;
    }
    return true;
}

/*
 * Wait (bounded) for the next CQE of @q, which must be for @cid (any if
 * negative); consume it and ring the doorbell.
 */
static bool nv_poll(Nv *nv, int q, int cid, uint32_t *dw0, uint16_t *status,
                    int tries)
{
    for (int i = 0; i < tries; i++) {
        if (nv_peek(nv, q, cid, dw0, status)) {
            nv->cq_head[q] = (nv->cq_head[q] + 1) % QSIZE;
            if (!nv->cq_head[q]) {
                nv->phase[q] ^= 1;
            }
            qtest_writel(nv->qts, nv->bar + 0x1000 + q * 8 + 4,
                         nv->cq_head[q]);
            return true;
        }
        g_usleep(1000);
    }
    return false;
}

static void nv_admin_ok(Nv *nv, uint8_t opc, uint32_t nsid, uint64_t prp1,
                        uint32_t c10, uint32_t c11)
{
    uint16_t st = 0xffff;
    uint16_t cid = nv_submit(nv, 0, opc, nsid, prp1, c10, c11, 0);

    g_assert(nv_poll(nv, 0, cid, NULL, &st, 2000));
    g_assert_cmphex(st, ==, 0);
}

/* Enable, wait for RDY, create I/O queue pair 1 (CQ with INTx). */
static void nv_bringup(Nv *nv)
{
    nv_enable(nv);
    g_assert_cmphex(nv_csts(nv) & 1, ==, 1);
    qtest_memset(nv->qts, RAM_SQ1, 0, 0x2000);
    nv_admin_ok(nv, 0x05, 0, RAM_CQ1, ((QSIZE - 1) << 16) | 1, 0x3);
    nv_admin_ok(nv, 0x01, 0, RAM_SQ1, ((QSIZE - 1) << 16) | 1,
                (1 << 16) | 1);
}

/* Read one 512-byte sector @lba of NSID @nsid into @buf. */
static uint16_t nv_read(Nv *nv, uint32_t nsid, uint64_t lba, uint64_t buf)
{
    return nv_submit(nv, 1, 0x02, nsid, buf, lba, lba >> 32, 0);
}

static bool buf_is(QTestState *qts, uint64_t addr, uint8_t val)
{
    uint8_t b[512];

    qtest_memread(qts, addr, b, sizeof(b));
    for (int i = 0; i < sizeof(b); i++) {
        if (b[i] != val) {
            return false;
        }
    }
    return true;
}

static bool wait_buf(QTestState *qts, uint64_t addr, uint8_t val)
{
    for (int i = 0; i < 2000; i++) {
        if (buf_is(qts, addr, val)) {
            return true;
        }
        g_usleep(1000);
    }
    return false;
}

/*
 * q35 with a usb4-tunnel-port tp0 (secondary bus 1, slot powered, memory
 * window at WIN_MEM), the tunnel up and the NVMe BAR0 mapped.
 */
static QTestState *tp_start(const char *img, const char *tp_extra,
                            const char *extra, Nv *nv)
{
    QTestState *qts = qtest_initf(
        "-machine q35 "
        "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
        "-drive if=none,id=disk0,file=%s,format=raw "
        "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,chassis=1,"
        "nvme-drive=disk0,nvme-serial=QTH,settle-ms=200%s %s",
        img, tp_extra, extra);

    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    cfg_writel(qts, 0, TP_DEVFN, find_exp_cap(qts) + 0x18, 0x0100);
    cfg_writel(qts, 0, TP_DEVFN, 0x20, WIN_MEM_REG);
    cfg_writel(qts, 0, TP_DEVFN, 0x04, 0x0006);
    qom_set_str(qts, TP_PATH, "tunnel", "up");
    wait_stage(qts, "inserted");
    cfg_writel(qts, 1, 0, 0x10, (uint32_t)WIN_MEM);
    cfg_writel(qts, 1, 0, 0x14, WIN_MEM >> 32);
    cfg_writel(qts, 1, 0, 0x04, 0x0006);
    nv_reg_init(nv, qts, WIN_MEM);
    return qts;
}

/*
 * Hook 1: the Nth matching command, at fetch, closes the tunnel gate
 * synchronously (surprise removal with the endpoint reset in stage 2).
 */
static void test_fetch_surprise(void)
{
    g_autofree char *img = make_img();
    g_autofree char *trig = NULL, *acts = NULL;
    Nv nv;
    QTestState *qts = tp_start(img, ",x-faults=\"at=fetch op=read nth=2 "
                               "act=surprise\"", "", &nv);
    uint16_t cid;

    nv_bringup(&nv);
    qtest_memset(qts, RAM_BUF, SENTINEL, 512);
    cid = nv_read(&nv, 1, 0, RAM_BUF);
    g_assert(nv_poll(&nv, 1, cid, NULL, NULL, 2000));
    g_assert(buf_is(qts, RAM_BUF, PATTERN));

    /* The second read fires the rule as it is fetched. */
    qom_set_bool(qts, TP_PATH, "x-hold-deferred", true);
    qtest_memset(qts, RAM_BUF2, SENTINEL, 512);
    nv_read(&nv, 1, 1, RAM_BUF2);
    trig = wait_fired(qts, &acts);
    g_assert_cmpstr(trig, ==, "fetch");
    g_assert_cmpstr(acts, ==, "surprise");
    g_assert_cmpuint(wait_stage(qts, "gated"), ==, 1);
    g_assert(str_has(qts, TP_PATH, "endpoint", "doomed"));
    /* Fetched with the DMA path already closed: nothing lands. */
    g_assert(!nv_poll(&nv, 1, -1, NULL, NULL, 100));
    g_assert(buf_is(qts, RAM_BUF2, SENTINEL));
    g_assert_cmphex(nv_csts(&nv), ==, 0xffffffff);

    /* Stages 2-4: endpoint reset (cutoff), then removal. */
    qom_set_bool(qts, TP_PATH, "x-hold-deferred", false);
    g_assert_cmpuint(wait_stage(qts, "cutoff"), ==, 1);
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "rule0=2/1"));
    qtest_quit(qts);
    unlink(img);
}

/* Hook 1: hold at fetch, released by delay=; drop and override at complete. */
static void test_hold_drop_override(void)
{
    g_autofree char *img = make_img();
    Nv nv;
    QTestState *qts;
    uint16_t st, cid;
    uint32_t dw0;

    qts = tp_start(img, ",x-faults=\"at=fetch op=read lba=1 act=hold "
                   "delay=500; at=complete op=read lba=8-15 act=drop; "
                   "at=complete op=identify nth=2 status=0x6; "
                   "at=complete op=abort dw0=1\"", "", &nv);
    nv_bringup(&nv);

    /* LBA 0 does not match the hold rule. */
    qtest_memset(qts, RAM_BUF, SENTINEL, 512);
    cid = nv_read(&nv, 1, 0, RAM_BUF);
    g_assert(nv_poll(&nv, 1, cid, NULL, &st, 2000));
    g_assert_cmphex(st, ==, 0);

    /* LBA 1 is held before it executes: no data, no completion. */
    qtest_memset(qts, RAM_BUF2, SENTINEL, 512);
    cid = nv_read(&nv, 1, 1, RAM_BUF2);
    g_assert(!nv_poll(&nv, 1, -1, NULL, NULL, 100));
    g_assert(buf_is(qts, RAM_BUF2, SENTINEL));
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "held=1"));
    /* The delay runs on the virtual clock. */
    qtest_clock_step(qts, 499 * 1000 * 1000);
    g_assert(!nv_poll(&nv, 1, -1, NULL, NULL, 50));
    qtest_clock_step(qts, 2 * 1000 * 1000);
    g_assert(nv_poll(&nv, 1, cid, NULL, &st, 2000));
    g_assert_cmphex(st, ==, 0);
    g_assert(buf_is(qts, RAM_BUF2, PATTERN1));

    /* An overlapping range: the data moves but the completion is dropped. */
    qtest_memset(qts, RAM_BUF, SENTINEL, 512);
    nv_read(&nv, 1, 12, RAM_BUF);
    g_assert(wait_buf(qts, RAM_BUF, 0));
    g_assert(!nv_poll(&nv, 1, -1, NULL, NULL, 100));

    /* Identify: the first passes, the second fails (status override). */
    nv_admin_ok(&nv, 0x06, 0, RAM_ID, 1, 0);
    cid = nv_submit(&nv, 0, 0x06, 0, RAM_ID, 1, 0, 0);
    g_assert(nv_poll(&nv, 0, cid, NULL, &st, 2000));
    g_assert_cmphex(st, ==, 0x6);

    /* Abort reports "not aborted" (Dword 0 bit 0 = 1). */
    cid = nv_submit(&nv, 0, 0x08, 0, 0, (0xffff << 16) | 1, 0, 0);
    g_assert(nv_poll(&nv, 0, cid, &dw0, &st, 2000));
    g_assert_cmphex(dw0 & 1, ==, 1);
    qtest_quit(qts);
    unlink(img);
}

/*
 * Hook 2: reads fail (MMIO and config all-ones, writes dropped) while
 * the DMA alias stays open and the endpoint is not reset: a held read
 * released afterwards still writes guest memory.
 */
static void test_reads_fail(void)
{
    g_autofree char *img = make_img();
    Nv nv;
    QTestState *qts = tp_start(img, ",x-faults=\"at=fetch op=read act=hold "
                               "tag=late\"", "", &nv);
    uint16_t st, cid;

    nv_bringup(&nv);
    qtest_memset(qts, RAM_BUF, SENTINEL, 512);
    cid = nv_read(&nv, 1, 0, RAM_BUF);
    g_assert(!nv_poll(&nv, 1, -1, NULL, NULL, 50));

    qom_set_str(qts, TP_PATH, "x-gate", "reads-fail");
    g_assert_cmpuint(wait_stage(qts, "harness-reads-fail"), ==, 1);
    g_assert(str_has(qts, TP_PATH, "endpoint", "live gen=1 gate=closed "
                     "dma=open"));
    g_assert_cmphex(nv_csts(&nv), ==, 0xffffffff);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0xffffffff);
    qtest_writel(qts, WIN_MEM + NVME_CC, 0);            /* dropped */

    /* The delayed transfer completes after the reads went all-ones. */
    qom_set_str(qts, TP_PATH, "x-release", "tag:late");
    g_assert(buf_is(qts, RAM_BUF, PATTERN));
    g_assert(nv_peek(&nv, 1, cid, NULL, &st));
    g_assert_cmphex(st, ==, 0);

    /* Back to normal: no reset happened, the controller kept running. */
    qom_set_str(qts, TP_PATH, "x-gate", "normal");
    g_assert_cmpuint(wait_stage(qts, "harness-reopened"), ==, 1);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0x00101b36);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC), ==, NVME_CC_ON);
    g_assert_cmphex(nv_csts(&nv), ==, 1);
    qtest_quit(qts);
    unlink(img);
}

/*
 * Hook 3, case (i): close and reopen without the endpoint reset; the
 * delayed transfer is held through the CC.EN=0 write and released only
 * when the driver has seen RDY=0.
 */
static void test_reopen_rdy0_ack(void)
{
    g_autofree char *img = make_img();
    Nv nv;
    QTestState *qts = tp_start(img, ",x-faults=\"at=fetch op=read act=hold "
                               "release=rdy0-ack\"", "", &nv);

    nv_bringup(&nv);
    qtest_memset(qts, RAM_BUF, SENTINEL, 512);
    nv_read(&nv, 1, 0, RAM_BUF);
    g_assert(!nv_poll(&nv, 1, -1, NULL, NULL, 50));

    qom_set_str(qts, TP_PATH, "x-gate", "closed");
    g_assert_cmpuint(wait_stage(qts, "harness-gated"), ==, 1);
    g_assert(str_has(qts, TP_PATH, "endpoint", "live gen=1 gate=closed"));
    g_assert_cmphex(nv_csts(&nv), ==, 0xffffffff);
    qom_set_str(qts, TP_PATH, "x-gate", "normal");
    wait_stage(qts, "harness-reopened");

    /* The first read after reopen shows the old controller (violation). */
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC), ==, NVME_CC_ON);
    g_assert_cmphex(nv_csts(&nv), ==, 1);
    g_assert(buf_is(qts, RAM_BUF, SENTINEL));

    /* CC.EN=0: deferred while the command is held. */
    qtest_writel(qts, WIN_MEM + NVME_CC, NVME_CC_ON & ~1);
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "defer=pending"));
    g_assert(buf_is(qts, RAM_BUF, SENTINEL));
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC), ==,
                    NVME_CC_ON & ~1);
    /* This read is the acknowledgement: RDY=0. */
    g_assert_cmphex(nv_csts(&nv) & 1, ==, 0);
    /* Then the transfer lands and the disable takes effect. */
    g_assert(wait_buf(qts, RAM_BUF, PATTERN));
    for (int i = 0; i < 2000 &&
         !str_has(qts, TP_PATH, "x-harness-state", "defer=no"); i++) {
        g_usleep(1000);
    }
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "held=0"));
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "defer=no"));
    /* The controller saw the disable now (QEMU's reset clears all of CC). */
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC) & 1, ==, 0);
    g_assert_cmphex(nv_csts(&nv), ==, 0);
    qtest_quit(qts);
    unlink(img);
}

/* Hook 3, case (ii): the delayed transfer is released at reopen. */
static void test_reopen_release(void)
{
    g_autofree char *img = make_img();
    Nv nv;
    QTestState *qts = tp_start(img, ",x-faults=\"at=fetch op=read act=hold "
                               "release=reopen\"", "", &nv);

    uint16_t cid;

    nv_bringup(&nv);
    qtest_memset(qts, RAM_BUF, SENTINEL, 512);
    cid = nv_read(&nv, 1, 0, RAM_BUF);
    qom_set_str(qts, TP_PATH, "x-gate", "closed");
    g_assert(buf_is(qts, RAM_BUF, SENTINEL));
    /* Done before qom-set returns, so before any guest access. */
    qom_set_str(qts, TP_PATH, "x-gate", "normal");
    g_assert(buf_is(qts, RAM_BUF, PATTERN));
    g_assert(nv_peek(&nv, 1, cid, NULL, NULL));
    qtest_quit(qts);
    unlink(img);
}

/* Hook 4: RDY set and clear delays, SHST delay, CFS, hung controller. */
static void test_timing(void)
{
    g_autofree char *img = make_img();
    Nv nv;
    QTestState *qts = tp_start(img, ",x-rdy-set-delay-ms=2000,"
                               "x-rdy-clear-delay-ms=50,x-marker-doorbell="
                               "0x1ff8", "", &nv);

    /* RDY set 2 s after CC.EN=1. */
    nv_enable(&nv);
    g_assert_cmphex(nv_csts(&nv), ==, 0);
    qtest_clock_step(qts, 1999 * 1000 * 1000ll);
    g_assert_cmphex(nv_csts(&nv), ==, 0);
    qtest_clock_step(qts, 2 * 1000 * 1000);
    g_assert_cmphex(nv_csts(&nv), ==, 1);

    /* RDY clears 50 ms after CC.EN=0. */
    qtest_writel(qts, WIN_MEM + NVME_CC, 0);
    g_assert_cmphex(nv_csts(&nv), ==, 1);
    qtest_clock_step(qts, 50 * 1000 * 1000);
    g_assert_cmphex(nv_csts(&nv), ==, 0);

    /* Never: RDY set never, then (re-enabled) never clears. */
    qom_set_int(qts, TP_PATH, "x-rdy-set-delay-ms", -1);
    nv_enable(&nv);
    qtest_clock_step(qts, 10 * 1000 * 1000 * 1000ll);
    g_assert_cmphex(nv_csts(&nv), ==, 0);
    qom_set_int(qts, TP_PATH, "x-rdy-set-delay-ms", 0);
    g_assert_cmphex(nv_csts(&nv), ==, 1);
    qom_set_int(qts, TP_PATH, "x-rdy-clear-delay-ms", -1);
    qtest_writel(qts, WIN_MEM + NVME_CC, 0);
    qtest_clock_step(qts, 10 * 1000 * 1000 * 1000ll);
    g_assert_cmphex(nv_csts(&nv), ==, 1);
    qom_set_int(qts, TP_PATH, "x-rdy-clear-delay-ms", 0);
    g_assert_cmphex(nv_csts(&nv), ==, 0);

    /* Shutdown: SHST reads "occurring" for 100 ms. */
    qom_set_int(qts, TP_PATH, "x-shst-delay-ms", 100);
    nv_enable(&nv);
    qtest_writel(qts, WIN_MEM + NVME_CC, NVME_CC_ON | (1 << 14));
    g_assert_cmphex((nv_csts(&nv) >> 2) & 3, ==, 1);
    qtest_clock_step(qts, 100 * 1000 * 1000);
    g_assert_cmphex((nv_csts(&nv) >> 2) & 3, ==, 2);

    /* CFS on demand. */
    qom_set_bool(qts, TP_PATH, "x-cfs", true);
    g_assert_cmphex(nv_csts(&nv) & 2, ==, 2);
    qom_set_bool(qts, TP_PATH, "x-cfs", false);
    g_assert_cmphex(nv_csts(&nv) & 2, ==, 0);

    /* Marker doorbell: traced and dropped (no invalid-doorbell event). */
    qtest_writel(qts, WIN_MEM + 0x1ff8, 0x1234);
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "markers=1"));

    /* Hung, stuck: CSTS frozen, writes dropped; config still answers. */
    qtest_writel(qts, WIN_MEM + NVME_CC, 0);
    nv_enable(&nv);
    g_assert_cmphex(nv_csts(&nv), ==, 1);
    qom_set_str(qts, TP_PATH, "x-hang", "stuck");
    qtest_writel(qts, WIN_MEM + NVME_CC, 0);
    g_assert_cmphex(nv_csts(&nv), ==, 1);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0x00101b36);
    /* Hung, all-ones MMIO. */
    qom_set_str(qts, TP_PATH, "x-hang", "ones");
    g_assert_cmphex(nv_csts(&nv), ==, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + 0x8), ==, 0xffffffff);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0x00101b36);
    qom_set_str(qts, TP_PATH, "x-hang", "off");
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC), ==, NVME_CC_ON);
    qtest_quit(qts);
    unlink(img);
}

/* Hook 5: every 2nd INTx assertion of the endpoint is lost. */
static void test_lost_intx(void)
{
    g_autofree char *img = make_img();
    Nv nv;
    QTestState *qts = tp_start(img, ",x-intx-drop-every=2", "", &nv);
    uint16_t cid;

    nv_enable(&nv);
    /* Assertion 1 reaches the pin (PCI Status.Interrupt Status). */
    cid = nv_submit(&nv, 0, 0x06, 0, RAM_ID, 1, 0, 0);
    for (int i = 0; i < 2000 && !nv_peek(&nv, 0, cid, NULL, NULL); i++) {
        g_usleep(1000);
    }
    g_assert(cfg_readl(qts, 1, 0, 0x04) & (1 << 19));
    g_assert(nv_poll(&nv, 0, cid, NULL, NULL, 10));
    g_assert(!(cfg_readl(qts, 1, 0, 0x04) & (1 << 19)));
    /* Assertion 2 is lost: the completion is posted, the pin stays low. */
    cid = nv_submit(&nv, 0, 0x06, 0, RAM_ID, 1, 0, 0);
    for (int i = 0; i < 2000 && !nv_peek(&nv, 0, cid, NULL, NULL); i++) {
        g_usleep(1000);
    }
    g_assert(nv_peek(&nv, 0, cid, NULL, NULL));
    g_assert(!(cfg_readl(qts, 1, 0, 0x04) & (1 << 19)));
    g_assert(str_has(qts, TP_PATH, "x-harness-state",
                     "intx-asserts=2 intx-dropped=1"));
    g_assert(nv_poll(&nv, 0, cid, NULL, NULL, 10));
    /* Window form: assertion 3 lost too, 4 delivered. */
    qom_set_int(qts, TP_PATH, "x-intx-drop-every", 0);
    qom_set_str(qts, TP_PATH, "x-intx-drop-range", "3-3");
    cid = nv_submit(&nv, 0, 0x06, 0, RAM_ID, 1, 0, 0);
    for (int i = 0; i < 2000 && !nv_peek(&nv, 0, cid, NULL, NULL); i++) {
        g_usleep(1000);
    }
    g_assert(!(cfg_readl(qts, 1, 0, 0x04) & (1 << 19)));
    g_assert(nv_poll(&nv, 0, cid, NULL, NULL, 10));
    cid = nv_submit(&nv, 0, 0x06, 0, RAM_ID, 1, 0, 0);
    for (int i = 0; i < 2000 && !nv_peek(&nv, 0, cid, NULL, NULL); i++) {
        g_usleep(1000);
    }
    g_assert(cfg_readl(qts, 1, 0, 0x04) & (1 << 19));
    g_assert(str_has(qts, TP_PATH, "x-harness-state",
                     "intx-asserts=4 intx-dropped=2"));
    qtest_quit(qts);
    unlink(img);
}

/*
 * Hook 6 on q35: a stage code written to the debug port fires its rule
 * before the write returns; markers are counted.
 */
static void test_debug_port_q35(void)
{
    g_autofree char *img = make_img();
    g_autofree char *trig = NULL;
    Nv nv;
    QTestState *qts = tp_start(img, ",x-faults=\"at=stage code=0x77 "
                               "act=surprise\"",
                               "-device usb4-debug-port,id=dbg", &nv);

    g_assert_cmphex(qtest_inl(qts, DBG_PORT), ==, 0x42443455);
    qom_set_bool(qts, TP_PATH, "x-hold-deferred", true);
    qtest_outl(qts, DBG_PORT, 0x76);            /* no match */
    g_assert(str_has(qts, TP_PATH, "endpoint", "gate=open"));
    qtest_outl(qts, DBG_PORT + 4, 0xabcd);
    qtest_outl(qts, DBG_PORT, 0x77);
    /* Synchronous: the gate is already closed when the write returns. */
    g_assert(str_has(qts, TP_PATH, "endpoint", "doomed gen=1 gate=closed"));
    trig = wait_fired(qts, NULL);
    g_assert_cmpstr(trig, ==, "stage");
    qtest_outl(qts, DBG_PORT + 8, 0x89abcdef);
    qtest_outl(qts, DBG_PORT + 12, 0x01234567);
    g_assert(str_has(qts, "/machine/peripheral/dbg", "counts",
                     "stages=2 markers=1"));
    qtest_quit(qts);
    unlink(img);
}

/* Hook 6 on i440FX, with the SHPC tunnel bridge: gate without reset. */
static void test_debug_port_i440fx(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = qtest_initf(
        "-machine pc "
        "-global PIIX4_PM.acpi-pci-hotplug-with-bridge-support=off "
        "-drive if=none,id=disk0,file=%s,format=raw "
        "-device usb4-tunnel-bridge,id=tb0,bus=pci.0,addr=0x5,chassis_nr=1,"
        "msi=off,nvme-drive=disk0,nvme-serial=QTH,settle-ms=200,"
        "shpc-autoenable=on,x-faults=\"at=stage code=1 act=gate;"
        "at=stage code=2 act=reopen\" "
        "-device usb4-debug-port,iobase=0x540", img);

    cfg_writel(qts, 0, TB_DEVFN, 0x18, 0x00010100);
    qom_set_str(qts, TB_PATH, "tunnel", "up");
    wait_stage(qts, "inserted");
    g_assert_cmphex(cfg_readl(qts, 1, TB_EP_DEVFN, 0), ==, 0x00101b36);
    qtest_outl(qts, 0x540, 1);
    g_assert_cmphex(cfg_readl(qts, 1, TB_EP_DEVFN, 0), ==, 0xffffffff);
    g_assert(str_has(qts, TB_PATH, "endpoint", "live gen=1 gate=closed"));
    qtest_outl(qts, 0x540, 2);
    g_assert_cmphex(cfg_readl(qts, 1, TB_EP_DEVFN, 0), ==, 0x00101b36);
    qtest_quit(qts);
    unlink(img);
}

/* Hook 7: namespace layout (NSID 2 only, then two) and NN. */
static void test_namespaces(void)
{
    g_autofree char *img = make_img();
    g_autofree char *img2 = make_img();
    g_autofree char *drive1 = g_strdup_printf("-drive if=none,id=disk1,"
                                              "file=%s,format=raw", img2);
    Nv nv;
    QTestState *qts;
    uint32_t list[4], nn;
    uint16_t cid;

    qts = tp_start(img, ",nvme-drive=,nvme-namespaces=2:disk0,nvme-nn=4", "",
                   &nv);
    nv_bringup(&nv);
    nv_admin_ok(&nv, 0x06, 0, RAM_ID, 1, 0);            /* controller */
    qtest_memread(qts, RAM_ID + 516, &nn, 4);
    g_assert_cmpuint(nn, ==, 4);
    nv_admin_ok(&nv, 0x06, 0, RAM_ID, 2, 0);            /* active NSIDs */
    qtest_memread(qts, RAM_ID, list, sizeof(list));
    g_assert_cmpuint(list[0], ==, 2);
    g_assert_cmpuint(list[1], ==, 0);
    qtest_memset(qts, RAM_BUF, SENTINEL, 512);
    cid = nv_read(&nv, 2, 0, RAM_BUF);
    g_assert(nv_poll(&nv, 1, cid, NULL, NULL, 2000));
    g_assert(buf_is(qts, RAM_BUF, PATTERN));

    /* Reconnect: the fresh endpoint gets the namespace (drive released). */
    qom_set_str(qts, TP_PATH, "tunnel", "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    qom_set_str(qts, TP_PATH, "tunnel", "up");
    qtest_clock_step(qts, 300 * 1000 * 1000);
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 2);
    cfg_writel(qts, 1, 0, 0x10, (uint32_t)WIN_MEM);
    cfg_writel(qts, 1, 0, 0x14, 0);
    cfg_writel(qts, 1, 0, 0x04, 0x0006);
    nv_reg_init(&nv, qts, WIN_MEM);
    nv_bringup(&nv);
    nv_admin_ok(&nv, 0x06, 0, RAM_ID, 2, 0);
    qtest_memread(qts, RAM_ID, list, sizeof(list));
    g_assert_cmpuint(list[0], ==, 2);
    qtest_quit(qts);

    /* Several namespaces. */
    qts = tp_start(img, ",nvme-drive=,\"nvme-namespaces=2:disk0;5:disk1\"",
                   drive1, &nv);
    nv_bringup(&nv);
    nv_admin_ok(&nv, 0x06, 0, RAM_ID, 2, 0);
    qtest_memread(qts, RAM_ID, list, sizeof(list));
    g_assert_cmpuint(list[0], ==, 2);
    g_assert_cmpuint(list[1], ==, 5);
    g_assert_cmpuint(list[2], ==, 0);
    nv_admin_ok(&nv, 0x06, 0, RAM_ID, 1, 0);
    qtest_memread(qts, RAM_ID + 516, &nn, 4);
    g_assert_cmpuint(nn, ==, 256);                      /* default NN */
    qtest_quit(qts);
    unlink(img);
    unlink(img2);
}

/* Hook 8: T0 (gate close) and stage-2 completion trace with timestamps. */
static void test_measure_trace(void)
{
    g_autofree char *img = make_img();
    g_autofree char *log = NULL;
    g_autofree char *out = NULL;
    g_autofree char *extra = NULL;
    int fd = g_file_open_tmp("usb4-harness-log-XXXXXX", &log, NULL);
    Nv nv;
    QTestState *qts;

    g_assert(fd >= 0);
    close(fd);
    extra = g_strdup_printf("-D %s -trace usb4_tp_gate -trace "
                            "usb4_tp_cutoff -trace usb4_dbg_marker "
                            "-device usb4-debug-port", log);
    qts = tp_start(img, "", extra, &nv);
    qtest_outl(qts, DBG_PORT + 8, 5);
    qtest_outl(qts, DBG_PORT + 12, 0);
    qom_set_str(qts, TP_PATH, "tunnel", "surprise");
    wait_stage(qts, "removed");
    qtest_quit(qts);

    g_assert(g_file_get_contents(log, &out, NULL, NULL));
    g_assert(strstr(out, "access gate closed=1 dma_open=0 host_ns="));
    g_assert(strstr(out, "stage 2 complete for gen 1 host_ns="));
    g_assert(strstr(out, "marker #1 value=0x5 host_ns="));
    unlink(log);
    unlink(img);
}

/* ---- rule parsing, lifetime, serialization, layouts, exact points ---- */

/* qom-set that must fail; returns the error description (caller frees). */
static char *qom_set_err(QTestState *qts, const char *path, const char *prop,
                         const char *val)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-set', 'arguments': "
                           "{'path': %s, 'property': %s, 'value': %s}}",
                           path, prop, val);
    QDict *err = qdict_get_qdict(rsp, "error");
    char *desc;

    g_assert(err);
    desc = g_strdup(qdict_get_str(err, "desc"));
    qobject_unref(rsp);
    return desc;
}

/* Wait for USB4_TUNNEL_ENDPOINT stage @a or @b; true for @a. */
static bool wait_stage2(QTestState *qts, const char *a, const char *b)
{
    for (;;) {
        QDict *ev = qtest_qmp_eventwait_ref(qts, "USB4_TUNNEL_ENDPOINT");
        const char *st = qdict_get_str(qdict_get_qdict(ev, "data"), "stage");
        bool is_a = !strcmp(st, a), is_b = !strcmp(st, b);

        qobject_unref(ev);
        if (is_a || is_b) {
            return is_a;
        }
    }
}

/* Capability @id of the endpoint at 01:00.0. */
static int ep_cap(QTestState *qts, int id)
{
    int pos = cfg_readl(qts, 1, 0, 0x34) & 0xfc;

    while (pos) {
        uint32_t hdr = cfg_readl(qts, 1, 0, pos);

        if ((hdr & 0xff) == id) {
            return pos;
        }
        pos = (hdr >> 8) & 0xfc;
    }
    g_assert_not_reached();
}

/* Map the endpoint's BAR0 at WIN_MEM again (after a reset cleared it). */
static void ep_map(QTestState *qts)
{
    cfg_writel(qts, 1, 0, 0x10, (uint32_t)WIN_MEM);
    cfg_writel(qts, 1, 0, 0x14, WIN_MEM >> 32);
    cfg_writel(qts, 1, 0, 0x04, 0x0006);
}

/* Function Level Reset of the endpoint, then map BAR0 again. */
static void ep_flr(QTestState *qts)
{
    int devctl = ep_cap(qts, 0x10) + 8;
    uint32_t v = cfg_readl(qts, 1, 0, devctl);

    cfg_writel(qts, 1, 0, devctl, v | (1 << 15));     /* Initiate FLR */
    ep_map(qts);
}

/* Held commands in x-harness-state ("held=N"). */
static unsigned held_count(QTestState *qts)
{
    g_autofree char *s = qom_get_str(qts, TP_PATH, "x-harness-state");
    const char *p = strstr(s, "held="), *end;
    unsigned long n;

    g_assert(p);
    g_assert(!qemu_strtoul(p + 5, &end, 10, &n));
    return n;
}

/*
 * Malformed and out-of-range numeric rule fields are rejected cleanly
 * (no double error), the rules in force stay intact and keep working.
 */
static void test_bad_rules(void)
{
    static const char *const bad[] = {
        "at=fetch op=read nth=abc act=none",
        "at=fetch op=read nth=99999999999 act=none",
        "at=fetch op=read nth=0 act=none",
        "at=fetch op=read nth= act=none",
        "at=fetch sq=abc act=none",
        "at=fetch sq=70000 act=none",
        "at=fetch sq=1 op=999 act=none",
        "at=fetch nsid=0x100000000 act=none",
        "at=fetch lba= act=none",
        "at=fetch lba=5- act=none",
        "at=fetch lba=9-3 act=none",
        "at=stage code=x act=none",
        "at=fetch op=read act=hold delay=99999999999",
        "at=complete op=read status=0x8000",
        "at=complete op=read dw0=0x100000000",
        "at=stage act=arm",
        "at=fetch op=read act=reset-controller",
    };
    static const char *const bad_range[] = {
        "abc", "5-", "-5", "0-3", "4-2", "99999999999",
    };
    g_autofree char *img = make_img();
    g_autofree char *before = NULL, *after = NULL;
    Nv nv;
    QTestState *qts = tp_start(img, ",x-faults=\"at=stage code=5 act=none\","
                               "x-intx-drop-range=3-4",
                               "-device usb4-debug-port", &nv);

    before = qom_get_str(qts, TP_PATH, "x-faults");
    for (int i = 0; i < ARRAY_SIZE(bad); i++) {
        g_autofree char *e = qom_set_err(qts, TP_PATH, "x-faults", bad[i]);

        g_assert(strstr(e, "x-faults"));
        after = qom_get_str(qts, TP_PATH, "x-faults");
        g_assert_cmpstr(after, ==, before);
        g_free(after);
        after = NULL;
    }
    for (int i = 0; i < ARRAY_SIZE(bad_range); i++) {
        g_autofree char *e = qom_set_err(qts, TP_PATH, "x-intx-drop-range",
                                         bad_range[i]);
        g_autofree char *r = qom_get_str(qts, TP_PATH, "x-intx-drop-range");

        g_assert(strstr(e, "x-intx-drop-range"));
        g_assert_cmpstr(r, ==, "3-4");
    }
    /* The rule in force still fires. */
    qtest_outl(qts, DBG_PORT, 5);
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "rule0=1/1"));
    qtest_quit(qts);
    unlink(img);
}

/*
 * Run QEMU with @dev and expect it to refuse to start with @msg (exit
 * status 1, not a crash).
 */
static void expect_start_error(const char *dev, const char *msg)
{
    const char *qemu = g_getenv("QTEST_QEMU_BINARY");
    const char *argv[] = {
        qemu, "-machine", "q35", "-display", "none", "-audio", "none",
        "-nodefaults", "-device", dev, NULL,
    };
    g_autofree char *out = NULL, *err_out = NULL;
    g_autoptr(GError) err = NULL;
    int status;

    g_assert(qemu);
    g_assert(g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_DEFAULT, NULL,
                          NULL, &out, &err_out, &status, NULL));
    g_assert(!g_spawn_check_exit_status(status, &err));
    g_assert(g_error_matches(err, G_SPAWN_EXIT_ERROR, 1));
    g_assert(strstr(err_out, msg));
}

/*
 * A harness created by a property on a bridge that is never realized (a
 * later property fails) or fails to realize is released with the bridge.
 * Tunnel bridges cannot be hot-plugged, so this is the start-up path.
 */
static void test_unrealized_harness(void)
{
    expect_start_error("usb4-tunnel-port,bus=pcie.0,chassis=1,"
                       "x-faults=at=stage act=surprise,x-hang=invalid",
                       "x-hang must be off, stuck or ones");
    expect_start_error("usb4-tunnel-port,bus=pcie.0,chassis=1,"
                       "x-faults=at=stage act=surprise,x-gate=closed,"
                       "nvme-namespaces=0:disk0",
                       "is not nsid:drive");
}

/*
 * Several held reads released at once while a completion rule takes the
 * tunnel down: the release drains block I/O inside the slots' lifecycle
 * serialization, so the surprise removal runs only after it is done.
 */
static void test_release_vs_surprise(void)
{
    g_autofree char *img = make_img();
    Nv nv;
    QTestState *qts = tp_start(img, ",x-faults=\"at=fetch op=read act=hold "
                               "tag=h repeat=on;at=complete op=read "
                               "act=surprise\"", "", &nv);

    nv_bringup(&nv);
    for (int i = 0; i < 8; i++) {
        nv_read(&nv, 1, i, RAM_BUF + i * 512);
    }
    g_assert_cmpuint(held_count(qts), ==, 8);
    /*
     * The first completion closes the gate during the release; without
     * the serialization the removal would run nested in the release's
     * drain and the release would go on with a freed controller.
     */
    qom_set_str(qts, TP_PATH, "x-release", "tag:h");
    g_assert(str_has(qts, TP_PATH, "endpoint", "gate=closed"));
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert(str_has(qts, TP_PATH, "endpoint", "none"));
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "nvme=no held=0"));
    qtest_quit(qts);
    unlink(img);
}

/*
 * A function-level reset clears the harness's view of the controller:
 * the RDY set delay restarts at the next enable.
 */
static void test_reset_shadow(void)
{
    g_autofree char *img = make_img();
    Nv nv;
    QTestState *qts = tp_start(img, ",x-rdy-set-delay-ms=1000", "", &nv);

    nv_enable(&nv);
    g_assert_cmphex(nv_csts(&nv) & 1, ==, 0);
    qtest_clock_step(qts, 1000 * 1000 * 1000ll);
    g_assert_cmphex(nv_csts(&nv) & 1, ==, 1);

    ep_flr(qts);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC), ==, 0);
    nv_enable(&nv);
    g_assert_cmphex(nv_csts(&nv) & 1, ==, 0);          /* delay restarted */
    qtest_clock_step(qts, 999 * 1000 * 1000ll);
    g_assert_cmphex(nv_csts(&nv) & 1, ==, 0);
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_cmphex(nv_csts(&nv) & 1, ==, 1);
    qtest_quit(qts);
    unlink(img);
}

/* Held commands are discarded by queue deletion and by a function reset. */
static void test_held_discarded(void)
{
    g_autofree char *img = make_img();
    g_autofree char *tok = NULL;
    Nv nv;
    QTestState *qts = tp_start(img, ",x-faults=\"at=fetch op=read lba=1 "
                               "act=hold repeat=on\"", "", &nv);
    uint16_t cid;

    nv_bringup(&nv);
    qtest_memset(qts, RAM_BUF, SENTINEL, 512);
    nv_read(&nv, 1, 1, RAM_BUF);
    g_assert_cmpuint(held_count(qts), ==, 1);
    tok = qom_get_str(qts, TP_PATH, "x-release");

    /* Delete I/O SQ 1: the held read goes, without a completion. */
    nv_admin_ok(&nv, 0x00, 0, 0, 1, 0);
    g_assert_cmpuint(held_count(qts), ==, 0);
    qom_set_str(qts, TP_PATH, "x-release", tok);       /* a no-op now */
    g_assert(!nv_poll(&nv, 1, -1, NULL, NULL, 50));
    g_assert(buf_is(qts, RAM_BUF, SENTINEL));

    /* A new SQ 1 works; hold again, then FLR. */
    nv.sq_tail[1] = 0;
    qtest_memset(qts, RAM_SQ1, 0, 0x1000);
    nv_admin_ok(&nv, 0x01, 0, RAM_SQ1, ((QSIZE - 1) << 16) | 1,
                (1 << 16) | 1);
    cid = nv_read(&nv, 1, 0, RAM_BUF);
    g_assert(nv_poll(&nv, 1, cid, NULL, NULL, 2000));
    nv_read(&nv, 1, 1, RAM_BUF2);
    g_assert_cmpuint(held_count(qts), ==, 1);
    ep_flr(qts);
    g_assert_cmpuint(held_count(qts), ==, 0);

    /* After the reset the controller starts afresh. */
    nv_reg_init(&nv, qts, WIN_MEM);
    nv_bringup(&nv);
    qtest_memset(qts, RAM_BUF, SENTINEL, 512);
    cid = nv_read(&nv, 1, 0, RAM_BUF);
    g_assert(nv_poll(&nv, 1, cid, NULL, NULL, 2000));
    g_assert(buf_is(qts, RAM_BUF, PATTERN));
    qtest_quit(qts);
    unlink(img);
}

/*
 * Tokens of a removed endpoint never name a command of its replacement,
 * and a released command completes with its own CID.
 */
static void test_token_isolation(void)
{
    g_autofree char *img = make_img();
    g_autofree char *t1 = NULL, *t2 = NULL;
    Nv nv;
    QTestState *qts = tp_start(img, ",x-faults=\"at=fetch op=read act=hold "
                               "repeat=on\"", "", &nv);
    uint16_t cid, st;

    nv_bringup(&nv);
    nv_read(&nv, 1, 0, RAM_BUF);
    t1 = qom_get_str(qts, TP_PATH, "x-release");
    g_assert_cmpstr(t1, !=, "");

    qom_set_str(qts, TP_PATH, "tunnel", "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "held=0"));
    qom_set_str(qts, TP_PATH, "tunnel", "up");
    qtest_clock_step(qts, 300 * 1000 * 1000);
    /* Generation 2 or later: the old drive may still be busy at first. */
    g_assert_cmpuint(wait_stage(qts, "inserted"), >=, 2);
    ep_map(qts);
    nv_reg_init(&nv, qts, WIN_MEM);
    nv.cid = 0x40;                  /* CIDs distinct from the first run */
    nv_bringup(&nv);
    qtest_memset(qts, RAM_BUF2, SENTINEL, 512);
    cid = nv_read(&nv, 1, 1, RAM_BUF2);
    t2 = qom_get_str(qts, TP_PATH, "x-release");
    g_assert_cmpstr(t2, !=, t1);

    /* The old token names nothing now. */
    qom_set_str(qts, TP_PATH, "x-release", t1);
    g_assert_cmpuint(held_count(qts), ==, 1);
    g_assert(!nv_poll(&nv, 1, -1, NULL, NULL, 50));
    g_assert(buf_is(qts, RAM_BUF2, SENTINEL));
    qom_set_str(qts, TP_PATH, "x-release", t2);
    g_assert(nv_poll(&nv, 1, cid, NULL, &st, 2000));
    g_assert_cmphex(st, ==, 0);
    g_assert(buf_is(qts, RAM_BUF2, PATTERN1));
    qtest_quit(qts);
    unlink(img);
}

/*
 * x-nn is the highest NSID: Identify Namespace above it fails, the
 * active list stays within it and no namespace can be attached above it.
 */
static void test_nn_enforced(void)
{
    g_autofree char *img = make_img();
    g_autofree char *img2 = make_img();
    g_autofree char *drive1 = g_strdup_printf("-drive if=none,id=disk1,"
                                              "file=%s,format=raw", img2);
    Nv nv;
    QTestState *qts;
    QDict *rsp;
    uint32_t list[4], nn;
    uint16_t cid, st;

    qts = tp_start(img, ",nvme-drive=,nvme-namespaces=2:disk0,nvme-nn=4",
                   drive1, &nv);
    nv_bringup(&nv);
    nv_admin_ok(&nv, 0x06, 0, RAM_ID, 1, 0);
    qtest_memread(qts, RAM_ID + 516, &nn, 4);
    g_assert_cmpuint(nn, ==, 4);
    /* NSID 4: valid, inactive (zeroed data). NSID 5: invalid. */
    nv_admin_ok(&nv, 0x06, 4, RAM_ID, 0, 0);
    cid = nv_submit(&nv, 0, 0x06, 5, RAM_ID, 0, 0, 0);
    g_assert(nv_poll(&nv, 0, cid, NULL, &st, 2000));
    g_assert_cmphex(st, ==, 0x400b);        /* Invalid Namespace, DNR */
    cid = nv_submit(&nv, 0, 0x06, 256, RAM_ID, 0, 0, 0);
    g_assert(nv_poll(&nv, 0, cid, NULL, &st, 2000));
    g_assert_cmphex(st, ==, 0x400b);

    /* No namespace above NN, even hot-plugged onto the controller. */
    rsp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                    "{'driver': 'nvme-ns', 'id': 'ns5', 'bus': 'tp0-nvme1', "
                    "'drive': 'disk1', 'nsid': 5}}");
    g_assert(qdict_haskey(rsp, "error"));
    g_assert(strstr(qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"),
                    "Number of Namespaces"));
    qobject_unref(rsp);
    nv_admin_ok(&nv, 0x06, 0, RAM_ID, 2, 0);
    qtest_memread(qts, RAM_ID, list, sizeof(list));
    g_assert_cmpuint(list[0], ==, 2);
    g_assert_cmpuint(list[1], ==, 0);
    qtest_quit(qts);
    unlink(img);
    unlink(img2);
}

static bool drive_free(QTestState *qts, const char *id);

/* device_add an nvme-ns with @props; NULL if it worked, else its error. */
static char *ns_add(QTestState *qts, const char *props)
{
    g_autofree char *cmd = g_strdup_printf(
        "{'execute': 'device_add', 'arguments': {'driver': 'nvme-ns', "
        "'bus': 'tp0-nvme1', 'drive': 'disk1', %s}}", props);
    QObject *request = qobject_from_json(cmd, &error_abort);
    QDict *rsp = qtest_qmp(qts, "%p", request);
    char *err = NULL;

    if (qdict_haskey(rsp, "error")) {
        err = g_strdup(qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"));
    }
    qobject_unref(rsp);
    return err;
}

/*
 * A namespace above x-nn is refused before it is set up: a zoned one
 * (whose setup allocates the zone arrays) repeatedly, and one whose zone
 * geometry is invalid too reports NN, not the geometry. A valid
 * namespace still attaches afterwards.
 */
static void test_nn_before_setup(void)
{
    g_autofree char *img = make_img();
    g_autofree char *img2 = make_img();
    g_autofree char *drive1 = g_strdup_printf("-drive if=none,id=disk1,"
                                              "file=%s,format=raw", img2);
    Nv nv;
    QTestState *qts;
    uint32_t list[4];

    qts = tp_start(img, ",nvme-drive=,nvme-namespaces=2:disk0,nvme-nn=4",
                   drive1, &nv);
    for (int i = 0; i < 8; i++) {
        g_autofree char *err = ns_add(qts, "'nsid': 5, 'zoned': true, "
                                      "'zoned.zone_size': 65536");

        g_assert(err && strstr(err, "Number of Namespaces"));
    }
    {
        /* The default zone size does not fit the 1 MiB drive. */
        g_autofree char *err = ns_add(qts, "'nsid': 6, 'zoned': true");

        g_assert(err && strstr(err, "Number of Namespaces"));
    }
    g_assert(drive_free(qts, "disk1"));
    g_assert_null(ns_add(qts, "'id': 'ns3', 'nsid': 3"));

    nv_bringup(&nv);
    nv_admin_ok(&nv, 0x06, 0, RAM_ID, 2, 0);
    qtest_memread(qts, RAM_ID, list, sizeof(list));
    g_assert_cmpuint(list[0], ==, 2);
    g_assert_cmpuint(list[1], ==, 3);
    g_assert_cmpuint(list[2], ==, 0);
    qtest_quit(qts);
    unlink(img);
    unlink(img2);
}

/*
 * q35 with tp0 behind a usb4-host whose device router has the NVMe
 * layout @dev_props; the tunnel is forced up. True if inserted, false
 * if the insertion failed.
 */
static bool layout_start(QTestState **pqts, const char *img,
                         const char *img2, const char *dev_props)
{
    QTestState *qts = qtest_initf(
        "-machine q35 "
        "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
        "-drive if=none,id=disk0,file=%s,format=raw "
        "-drive if=none,id=disk1,file=%s,format=raw "
        "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,chassis=1,"
        "settle-ms=200 "
        "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,tunnel-port=tp0 "
        "-device usb4-device,id=enc0,bus=u4.0,port=1,serial=QTL,%s",
        img, img2, dev_props);

    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    cfg_writel(qts, 0, TP_DEVFN, find_exp_cap(qts) + 0x18, 0x0100);
    qom_set_str(qts, TP_PATH, "tunnel", "up");
    *pqts = qts;
    return wait_stage2(qts, "inserted", "insert-failed");
}

/* A drive is attached to no device (query-block). */
static bool drive_free(QTestState *qts, const char *id)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'query-block'}");
    QList *l = qdict_get_qlist(rsp, "return");
    QListEntry *e;
    bool found = false, free = false;

    QLIST_FOREACH_ENTRY(l, e) {
        QDict *d = qobject_to(QDict, qlist_entry_obj(e));

        if (!strcmp(qdict_get_str(d, "device"), id)) {
            found = true;
            free = !qdict_haskey(d, "qdev");
        }
    }
    qobject_unref(rsp);
    g_assert(found);
    return free;
}

/*
 * A bad namespace layout is refused before the endpoint exists: nothing
 * is inserted and no drive stays attached.
 */
static void test_layout_errors(void)
{
    static const char *const bad[] = {
        "\"nvme-namespaces=2:disk0;2:disk1\"",          /* NSID twice */
        "\"nvme-namespaces=2:disk0;3:nodisk\"",         /* no such drive */
        "drive=disk0,nvme-namespaces=1:disk1",          /* NSID 1 taken */
        "\"nvme-namespaces=2:disk0;3:disk0\"",          /* drive twice */
        "\"nvme-namespaces=2:disk0;5:disk1\",nvme-nn=4", /* above NN */
    };
    g_autofree char *img = make_img();
    g_autofree char *img2 = make_img();
    QTestState *qts;

    for (int i = 0; i < ARRAY_SIZE(bad); i++) {
        g_assert(!layout_start(&qts, img, img2, bad[i]));
        g_assert(str_has(qts, TP_PATH, "endpoint", "none"));
        g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0xffffffff);
        g_assert(drive_free(qts, "disk0"));
        g_assert(drive_free(qts, "disk1"));
        qtest_quit(qts);
    }
    /* A good one for comparison. */
    g_assert(layout_start(&qts, img, img2,
                          "\"nvme-namespaces=2:disk0;3:disk1\""));
    g_assert(!drive_free(qts, "disk0"));
    g_assert(!drive_free(qts, "disk1"));
    qtest_quit(qts);
    unlink(img);
    unlink(img2);
}

/* The debug port's default range leaves the CS4231A at 0x534 alone. */
static void test_debug_port_cs4231a(void)
{
    QTestState *qts = qtest_init("-machine pc -device cs4231a "
                                 "-device usb4-debug-port");

    g_assert_cmphex(qtest_inl(qts, DBG_PORT), ==, 0x42443455);
    /* CS4231A index register: select MODE_And_ID, read the index back. */
    qtest_outb(qts, 0x534, 0x0c);
    g_assert_cmphex(qtest_inb(qts, 0x534), ==, 0x0c);
    qtest_outl(qts, DBG_PORT, 7);
    g_assert_cmphex(qtest_inb(qts, 0x534), ==, 0x0c);
    qtest_quit(qts);
}

/*
 * Exact-point stage actions: arm a fetch hold, so the next matching
 * command is held after its doorbell but before it executes; and a
 * controller reset completed before the stage write returns.
 */
static void test_stage_arm_reset(void)
{
    g_autofree char *img = make_img();
    Nv nv;
    QTestState *qts = tp_start(img, ",x-faults=\"at=fetch op=read act=hold "
                               "tag=wb armed=off;at=stage code=0x22 act=arm "
                               "tag=wb;at=stage code=0x23 "
                               "act=reset-controller\"",
                               "-device usb4-debug-port", &nv);
    uint16_t cid;

    nv_bringup(&nv);
    /* Disarmed: the read runs. */
    qtest_memset(qts, RAM_BUF, SENTINEL, 512);
    cid = nv_read(&nv, 1, 0, RAM_BUF);
    g_assert(nv_poll(&nv, 1, cid, NULL, NULL, 2000));
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "rule0=0/0:off"));

    /* Armed by the stage write, before it returns. */
    qtest_outl(qts, DBG_PORT, 0x22);
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "rule0=0/0 "));
    qtest_memset(qts, RAM_BUF2, SENTINEL, 512);
    nv_read(&nv, 1, 1, RAM_BUF2);
    g_assert_cmpuint(held_count(qts), ==, 1);
    g_assert(!nv_poll(&nv, 1, -1, NULL, NULL, 50));
    g_assert(buf_is(qts, RAM_BUF2, SENTINEL));

    /* Reset by the stage write: done when it returns. */
    qtest_outl(qts, DBG_PORT, 0x23);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC) & 1, ==, 0);
    g_assert_cmphex(nv_csts(&nv) & 1, ==, 0);
    g_assert_cmpuint(held_count(qts), ==, 0);
    g_assert(!nv_poll(&nv, 1, -1, NULL, NULL, 50));
    g_assert(buf_is(qts, RAM_BUF2, SENTINEL));

    /* And the controller comes back up. */
    nv_reg_init(&nv, qts, WIN_MEM);
    nv.cid = 0x80;
    nv_bringup(&nv);
    qom_set_str(qts, TP_PATH, "x-faults", "");
    cid = nv_read(&nv, 1, 1, RAM_BUF2);
    g_assert(nv_poll(&nv, 1, cid, NULL, NULL, 2000));
    g_assert(buf_is(qts, RAM_BUF2, PATTERN1));
    qtest_quit(qts);
    unlink(img);
}

/*
 * Every arming restarts the count: a one-shot fetch hold re-armed by
 * each stage write holds the next matching command each time, and only
 * that one.
 */
static void test_rearm(void)
{
    g_autofree char *img = make_img();
    Nv nv;
    QTestState *qts = tp_start(img, ",x-faults=\"at=fetch op=read act=hold "
                               "tag=wb armed=off;at=stage code=0x22 act=arm "
                               "tag=wb repeat=on\"",
                               "-device usb4-debug-port", &nv);
    uint16_t cid;

    nv_bringup(&nv);
    for (int i = 0; i < 3; i++) {
        qtest_outl(qts, DBG_PORT, 0x22);
        qtest_memset(qts, RAM_BUF2, SENTINEL, 512);
        cid = nv_read(&nv, 1, 1, RAM_BUF2);
        g_assert_cmpuint(held_count(qts), ==, 1);
        g_assert(!nv_poll(&nv, 1, -1, NULL, NULL, 20));
        qom_set_str(qts, TP_PATH, "x-release", "tag:wb");
        g_assert(nv_poll(&nv, 1, cid, NULL, NULL, 2000));
        g_assert(buf_is(qts, RAM_BUF2, PATTERN1));

        /* Spent until the next arming. */
        cid = nv_read(&nv, 1, 0, RAM_BUF);
        g_assert(nv_poll(&nv, 1, cid, NULL, NULL, 2000));
        g_assert_cmpuint(held_count(qts), ==, 0);
    }
    qtest_quit(qts);
    unlink(img);
}

/*
 * The admin CQ placed at the endpoint's own BAR0: completions posted by
 * a synchronous release (x-release) are DMA writes into its registers.
 * The second CQE's Dword 1 would land on CC and reset the controller
 * under the completion writer; the memory re-entrancy guard refuses them
 * as for any completion, so the controller reports CFS and CC is intact.
 */
static void test_cq_at_bar0(void)
{
    g_autofree char *img = make_img();
    Nv nv;
    QTestState *qts = tp_start(img, ",nvme-drive=,x-faults=\"at=complete "
                               "op=identify act=hold repeat=on tag=c\"", "",
                               &nv);

    qtest_memset(qts, RAM_ASQ, 0, 0x1000);
    qtest_writel(qts, WIN_MEM + NVME_AQA, ((QSIZE - 1) << 16) | (QSIZE - 1));
    qtest_writeq(qts, WIN_MEM + NVME_ASQ, RAM_ASQ);
    qtest_writeq(qts, WIN_MEM + NVME_ACQ, WIN_MEM);
    qtest_writel(qts, WIN_MEM + NVME_CC, NVME_CC_ON);
    g_assert_cmphex(nv_csts(&nv), ==, 1);
    nv_submit(&nv, 0, 0x06, 0, RAM_ID, 1, 0, 0);
    nv_submit(&nv, 0, 0x06, 0, RAM_ID, 1, 0, 0);
    g_assert_cmpuint(held_count(qts), ==, 2);

    qom_set_str(qts, TP_PATH, "x-release", "tag:c");
    g_assert_cmpuint(held_count(qts), ==, 0);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC), ==, NVME_CC_ON);
    g_assert_cmphex(nv_csts(&nv), ==, 0x2);     /* CFS (RDY is cleared) */
    qtest_quit(qts);
    unlink(img);
}

/*
 * Work the harness defers to the slot's bottom half: a further CC write
 * during a deferred disable (queued behind it), and act=reopen from a
 * stage write with a release=reopen command held.
 */
static void test_deferred_work(void)
{
    g_autofree char *img = make_img();
    Nv nv;
    QTestState *qts = tp_start(img, ",x-faults=\"at=fetch op=read lba=0 "
                               "act=hold release=rdy0-ack;at=fetch op=read "
                               "lba=1 act=hold release=reopen;at=stage "
                               "code=9 act=reopen\"",
                               "-device usb4-debug-port", &nv);

    nv_bringup(&nv);
    qtest_memset(qts, RAM_BUF, SENTINEL, 512);
    nv_read(&nv, 1, 0, RAM_BUF);
    g_assert_cmpuint(held_count(qts), ==, 1);
    /*
     * CC.EN=0 deferred, then CC.EN=1 before the RDY=0 acknowledgement:
     * both reach the controller in order and the held read, never
     * acknowledged, goes with the reset.
     */
    qtest_writel(qts, WIN_MEM + NVME_CC, NVME_CC_ON & ~1);
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "defer=pending"));
    qtest_writel(qts, WIN_MEM + NVME_CC, NVME_CC_ON);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC), ==, NVME_CC_ON);
    for (int i = 0; i < 2000 &&
         !str_has(qts, TP_PATH, "x-harness-state", "defer=no"); i++) {
        g_usleep(1000);
    }
    g_assert(str_has(qts, TP_PATH, "x-harness-state", "defer=no"));
    g_assert_cmpuint(held_count(qts), ==, 0);
    g_assert(buf_is(qts, RAM_BUF, SENTINEL));
    /* Enabled again by the queued write. */
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC), ==, NVME_CC_ON);
    g_assert_cmphex(nv_csts(&nv) & 1, ==, 1);

    /* Reopen from a stage write runs the release=reopen command first. */
    nv_reg_init(&nv, qts, WIN_MEM);
    nv.cid = 0x20;
    nv_bringup(&nv);
    qtest_memset(qts, RAM_BUF2, SENTINEL, 512);
    nv_read(&nv, 1, 1, RAM_BUF2);
    qom_set_str(qts, TP_PATH, "x-gate", "closed");
    qtest_outl(qts, DBG_PORT, 9);
    g_assert(wait_buf(qts, RAM_BUF2, PATTERN1));
    for (int i = 0; i < 2000 &&
         !str_has(qts, TP_PATH, "x-gate", "normal"); i++) {
        g_usleep(1000);
    }
    g_assert(str_has(qts, TP_PATH, "x-gate", "normal"));
    g_assert(nv_peek(&nv, 1, -1, NULL, NULL));
    g_assert_cmpuint(held_count(qts), ==, 0);
    qtest_quit(qts);
    unlink(img);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/usb4-harness/fetch-surprise", test_fetch_surprise);
    qtest_add_func("/usb4-harness/hold-drop-override",
                   test_hold_drop_override);
    qtest_add_func("/usb4-harness/reads-fail", test_reads_fail);
    qtest_add_func("/usb4-harness/reopen-rdy0-ack", test_reopen_rdy0_ack);
    qtest_add_func("/usb4-harness/reopen-release", test_reopen_release);
    qtest_add_func("/usb4-harness/timing", test_timing);
    qtest_add_func("/usb4-harness/lost-intx", test_lost_intx);
    qtest_add_func("/usb4-harness/debug-port-q35", test_debug_port_q35);
    qtest_add_func("/usb4-harness/debug-port-i440fx",
                   test_debug_port_i440fx);
    qtest_add_func("/usb4-harness/namespaces", test_namespaces);
    qtest_add_func("/usb4-harness/measure-trace", test_measure_trace);
    qtest_add_func("/usb4-harness/bad-rules", test_bad_rules);
    qtest_add_func("/usb4-harness/unrealized-harness",
                   test_unrealized_harness);
    qtest_add_func("/usb4-harness/release-vs-surprise",
                   test_release_vs_surprise);
    qtest_add_func("/usb4-harness/reset-shadow", test_reset_shadow);
    qtest_add_func("/usb4-harness/held-discarded", test_held_discarded);
    qtest_add_func("/usb4-harness/token-isolation", test_token_isolation);
    qtest_add_func("/usb4-harness/nn-enforced", test_nn_enforced);
    qtest_add_func("/usb4-harness/layout-errors", test_layout_errors);
    qtest_add_func("/usb4-harness/debug-port-cs4231a",
                   test_debug_port_cs4231a);
    qtest_add_func("/usb4-harness/stage-arm-reset", test_stage_arm_reset);
    qtest_add_func("/usb4-harness/deferred-work", test_deferred_work);
    qtest_add_func("/usb4-harness/rearm", test_rearm);
    qtest_add_func("/usb4-harness/cq-at-bar0", test_cq_at_bar0);
    qtest_add_func("/usb4-harness/nn-before-setup", test_nn_before_setup);
    return g_test_run();
}
