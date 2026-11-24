/*
 * QTest testcase for NVMe
 *
 * Copyright (c) 2014 SUSE LINUX Products GmbH
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include <glib/gstdio.h>
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qemu/sockets.h"
#include "libqtest.h"
#include "libqtest-single.h"
#include "libqos/qgraph.h"
#include "libqos/pci.h"
#include "hw/pci/pci_regs.h"
#include "block/nvme.h"

typedef struct QNvme QNvme;

struct QNvme {
    QOSGraphObject obj;
    QPCIDevice dev;
};

static void *nvme_get_driver(void *obj, const char *interface)
{
    QNvme *nvme = obj;

    if (!g_strcmp0(interface, "pci-device")) {
        return &nvme->dev;
    }

    fprintf(stderr, "%s not present in nvme\n", interface);
    g_assert_not_reached();
}

static void *nvme_create(void *pci_bus, QGuestAllocator *alloc, void *addr)
{
    QNvme *nvme = g_new0(QNvme, 1);
    QPCIBus *bus = pci_bus;

    qpci_device_init(&nvme->dev, bus, addr);
    nvme->obj.get_driver = nvme_get_driver;

    return &nvme->obj;
}

/* This used to cause a NULL pointer dereference.  */
static void nvmetest_oob_cmb_test(void *obj, void *data, QGuestAllocator *alloc)
{
    const int cmb_bar_size = 2 * MiB;
    QNvme *nvme = obj;
    QPCIDevice *pdev = &nvme->dev;
    QPCIBar bar;

    qpci_device_enable(pdev);
    bar = qpci_iomap(pdev, 2, NULL);

    qpci_io_writel(pdev, bar, 0, 0xccbbaa99);
    g_assert_cmpint(qpci_io_readb(pdev, bar, 0), ==, 0x99);
    g_assert_cmpint(qpci_io_readw(pdev, bar, 0), ==, 0xaa99);

    /* Test partially out-of-bounds accesses.  */
    qpci_io_writel(pdev, bar, cmb_bar_size - 1, 0x44332211);
    g_assert_cmpint(qpci_io_readb(pdev, bar, cmb_bar_size - 1), ==, 0x11);
    g_assert_cmpint(qpci_io_readw(pdev, bar, cmb_bar_size - 1), !=, 0x2211);
    g_assert_cmpint(qpci_io_readl(pdev, bar, cmb_bar_size - 1), !=, 0x44332211);
}

static void nvmetest_reg_read_test(void *obj, void *data, QGuestAllocator *alloc)
{
    QNvme *nvme = obj;
    QPCIDevice *pdev = &nvme->dev;
    QPCIBar bar;
    uint32_t cap_lo, cap_hi;
    uint64_t cap;

    qpci_device_enable(pdev);
    bar = qpci_iomap(pdev, 0, NULL);

    cap_lo = qpci_io_readl(pdev, bar, 0x0);
    g_assert_cmpint(NVME_CAP_MQES(cap_lo), ==, 0x7ff);

    cap_hi = qpci_io_readl(pdev, bar, 0x4);
    g_assert_cmpint(NVME_CAP_MPSMAX((uint64_t)cap_hi << 32), ==, 0x4);

    cap = qpci_io_readq(pdev, bar, 0x0);
    g_assert_cmpint(NVME_CAP_MQES(cap), ==, 0x7ff);
    g_assert_cmpint(NVME_CAP_MPSMAX(cap), ==, 0x4);

    qpci_iounmap(pdev, bar);
}

static void nvmetest_pmr_reg_test(void *obj, void *data, QGuestAllocator *alloc)
{
    QNvme *nvme = obj;
    QPCIDevice *pdev = &nvme->dev;
    QPCIBar pmr_bar, nvme_bar;
    uint32_t pmrcap, pmrsts;

    qpci_device_enable(pdev);
    pmr_bar = qpci_iomap(pdev, 4, NULL);

    /* Without Enabling PMRCTL check bar enablemet */
    qpci_io_writel(pdev, pmr_bar, 0, 0xccbbaa99);
    g_assert_cmpint(qpci_io_readb(pdev, pmr_bar, 0), !=, 0x99);
    g_assert_cmpint(qpci_io_readw(pdev, pmr_bar, 0), !=, 0xaa99);

    /* Map NVMe Bar Register to Enable the Mem Region */
    nvme_bar = qpci_iomap(pdev, 0, NULL);

    pmrcap = qpci_io_readl(pdev, nvme_bar, 0xe00);
    g_assert_cmpint(NVME_PMRCAP_RDS(pmrcap), ==, 0x1);
    g_assert_cmpint(NVME_PMRCAP_WDS(pmrcap), ==, 0x1);
    g_assert_cmpint(NVME_PMRCAP_BIR(pmrcap), ==, 0x4);
    g_assert_cmpint(NVME_PMRCAP_PMRWBM(pmrcap), ==, 0x2);
    g_assert_cmpint(NVME_PMRCAP_CMSS(pmrcap), ==, 0x1);

    /* Enable PMRCTRL */
    qpci_io_writel(pdev, nvme_bar, 0xe04, 0x1);

    qpci_io_writel(pdev, pmr_bar, 0, 0x44332211);
    g_assert_cmpint(qpci_io_readb(pdev, pmr_bar, 0), ==, 0x11);
    g_assert_cmpint(qpci_io_readw(pdev, pmr_bar, 0), ==, 0x2211);
    g_assert_cmpint(qpci_io_readl(pdev, pmr_bar, 0), ==, 0x44332211);

    pmrsts = qpci_io_readl(pdev, nvme_bar, 0xe08);
    g_assert_cmpint(NVME_PMRSTS_NRDY(pmrsts), ==, 0x0);

    /* Disable PMRCTRL */
    qpci_io_writel(pdev, nvme_bar, 0xe04, 0x0);

    qpci_io_writel(pdev, pmr_bar, 0, 0x88776655);
    g_assert_cmpint(qpci_io_readb(pdev, pmr_bar, 0), !=, 0x55);
    g_assert_cmpint(qpci_io_readw(pdev, pmr_bar, 0), !=, 0x6655);
    g_assert_cmpint(qpci_io_readl(pdev, pmr_bar, 0), !=, 0x88776655);

    pmrsts = qpci_io_readl(pdev, nvme_bar, 0xe08);
    g_assert_cmpint(NVME_PMRSTS_NRDY(pmrsts), ==, 0x1);

    qpci_iounmap(pdev, nvme_bar);
    qpci_iounmap(pdev, pmr_bar);
}

typedef struct nvme_ctrl nvme_ctrl;

typedef struct nvme_queue {
    nvme_ctrl *ctrl;
    uint64_t doorbell;
    uint32_t size;
} nvme_queue;

typedef struct nvme_cq {
    nvme_queue common;
    uint64_t phys_cqe; /* NvmeCqe* */
    uint16_t head;
    uint8_t phase;
} nvme_cq;

typedef struct nvme_sq {
    nvme_queue common;
    uint64_t phys_sqe; /* NvmeCmd* */
    nvme_cq *cq;
    uint16_t head;
    uint16_t tail;
} nvme_sq;

struct nvme_ctrl {
    QGuestAllocator *alloc;
    QPCIDevice *pdev;
    QPCIBar bar;

    uint32_t db_stride;

    nvme_sq admin_sq;
    nvme_cq admin_cq;
};

#define PHYS_ADDR_OF_FIELD(T, base_phys_addr, field) \
    ((uint64_t)&((T *)(base_phys_addr))->field)

#define PHYS_ADDR_OF(T, base_phys_addr, accessor) \
    ((uint64_t)&((T *)(base_phys_addr))accessor)

static void nvme_init_queue_common(nvme_ctrl *ctrl, nvme_queue *q,
                                   uint16_t db_idx, uint32_t size)
{
    q->ctrl = ctrl;
    q->doorbell = (sizeof(NvmeBar) + db_idx * ctrl->db_stride);
    g_test_message(" q %p db_idx %u doorbell 0x%" PRIx64, q, db_idx, q->doorbell);
    q->size = size;
}

static void nvme_init_sq(nvme_ctrl *ctrl, nvme_sq *sq, uint16_t db_idx,
                         uint32_t size, nvme_cq *cq)
{
    nvme_init_queue_common(ctrl, &sq->common, db_idx, size);

    sq->phys_sqe = guest_alloc(ctrl->alloc, sizeof(NvmeCmd) * size);
    g_assert(sq->phys_sqe);

    g_test_message("sq %p db_idx %u sqe 0x%" PRIx64, sq, db_idx, sq->phys_sqe);
    sq->cq = cq;
    sq->head = 0;
    sq->tail = 0;
}

static void nvme_init_cq(nvme_ctrl *ctrl, nvme_cq *cq, uint16_t db_idx,
                         uint32_t size)
{
    nvme_init_queue_common(ctrl, &cq->common, db_idx, size);

    cq->phys_cqe = guest_alloc(ctrl->alloc, sizeof(NvmeCqe) * size);
    g_assert(cq->phys_cqe);

    g_test_message("cq %p db_idx %u cqe 0x%" PRIx64, cq, db_idx, cq->phys_cqe);
    cq->head = 0;
    cq->phase = 1;
}

static int nvme_cqe_pending(nvme_cq *cq)
{
    uint16_t status = qtest_readw(
        cq->common.ctrl->pdev->bus->qts,
        PHYS_ADDR_OF(NvmeCqe, cq->phys_cqe, [cq->head].status));
    return (status & 1) == cq->phase;
}

static int nvme_is_cqe_success(NvmeCqe *cqe)
{
    return (le16_to_cpu(cqe->status) >> 1) == NVME_SUCCESS;
}

static NvmeCqe nvme_handle_cqe(nvme_sq *sq)
{
    nvme_cq *cq = sq->cq;
    uint64_t phys_cqe = PHYS_ADDR_OF(
                            NvmeCqe, cq->phys_cqe, [cq->head]); /* NvmeCqe* */
    NvmeCqe cqe;
    uint16_t cq_next_head;

    g_assert(nvme_cqe_pending(cq));

    qtest_memread(sq->common.ctrl->pdev->bus->qts, phys_cqe, &cqe, sizeof(cqe));

    cq_next_head = (cq->head + 1) % cq->common.size;
    g_test_message("cq %p head %u -> %u", cq, cq->head, cq_next_head);
    if (cq_next_head < cq->head) {
        cq->phase ^= 1;
    }
    cq->head = cq_next_head;

    if (cqe.sq_head != sq->head) {
        sq->head = cqe.sq_head;
        g_test_message("sq %p head = %u", sq, sq->head);
    }

    qpci_io_writel(cq->common.ctrl->pdev, cq->common.ctrl->bar,
                   cq->common.doorbell, cq->head);

    return cqe;
}

static NvmeCqe nvme_wait(nvme_sq *sq)
{
    int i;
    bool ready = false;

    for (i = 0; i < 10; i++) {
        if (nvme_cqe_pending(sq->cq)) {
            ready = true;
            break;
        }

        g_usleep(1000);
    }

    g_assert(ready);

    return nvme_handle_cqe(sq);
}

static uint64_t nvme_get_next_sqe(nvme_sq *sq, uint8_t opcode,
                                  uint16_t cid, uint64_t prp1)
{
    uint64_t phys_sqe = PHYS_ADDR_OF(NvmeCmd, sq->phys_sqe, [sq->tail]);

    if (((sq->tail + 1) % sq->common.size) == sq->head) {
        /* no space in SQ */
        g_test_message("%s head %d tail %d", __func__, sq->head, sq->tail);
        g_assert_not_reached();
        return 0;
    }

    qtest_memset(sq->common.ctrl->pdev->bus->qts,
                 phys_sqe, 0, sizeof(NvmeCmd));

    #define GUEST_MEM_WRITE(fn, phys_addr, val) \
        fn(sq->common.ctrl->pdev->bus->qts, phys_addr, (val))

    GUEST_MEM_WRITE(qtest_writeb,
                    PHYS_ADDR_OF_FIELD(NvmeCmd, phys_sqe, opcode), opcode);
    GUEST_MEM_WRITE(qtest_writew,
                    PHYS_ADDR_OF_FIELD(NvmeCmd, phys_sqe, cid), cid);
    GUEST_MEM_WRITE(qtest_writeq,
                    PHYS_ADDR_OF_FIELD(NvmeCmd, phys_sqe, dptr.prp1), prp1);

    #undef GUEST_MEM_WRITE

    g_test_message("sq %p next_sqe %u sqe 0x%" PRIx64, sq, sq->tail, phys_sqe);
    return phys_sqe;
}

static void nvme_commit_sqe(nvme_sq *sq)
{
    g_test_message("sq %p commit sqe tail %u", sq, sq->tail);
    sq->tail = (sq->tail + 1) % sq->common.size;
    qpci_io_writel(sq->common.ctrl->pdev, sq->common.ctrl->bar,
                   sq->common.doorbell, sq->tail);
}

static uint64_t nvme_admin_identify_ctrl(nvme_ctrl *ctrl,
                                         uint16_t cid, bool no_wait)
{
    uint64_t phys_cmd_identify; /* NvmeCmd* */
    uint64_t phys_identify; /* NvmeIdCtrl* */
    NvmeCqe cqe;

    g_test_message("sending req cid %u no_wait %d", cid, no_wait);

    phys_identify = guest_alloc(ctrl->alloc, sizeof(NvmeIdCtrl));
    g_assert(phys_identify);

    phys_cmd_identify = nvme_get_next_sqe(&ctrl->admin_sq,
                                          NVME_ADM_CMD_IDENTIFY, cid,
                                          phys_identify);
    g_assert(phys_cmd_identify);

    #define GUEST_MEM_WRITE(fn, phys_addr, val) \
        fn(ctrl->pdev->bus->qts, phys_addr, (val))

    GUEST_MEM_WRITE(qtest_writel,
                    PHYS_ADDR_OF_FIELD(NvmeCmd, phys_cmd_identify, nsid), 0);
    GUEST_MEM_WRITE(qtest_writel,
                    PHYS_ADDR_OF_FIELD(NvmeIdentify, phys_cmd_identify, cns),
                    NVME_ID_CNS_CTRL);

    #undef GUEST_MEM_WRITE

    nvme_commit_sqe(&ctrl->admin_sq);

    if (no_wait) {
        return phys_identify;
    }

    cqe = nvme_wait(&ctrl->admin_sq);
    g_assert(nvme_is_cqe_success(&cqe));
    g_assert(le16_to_cpu(cqe.cid) == cid);

    return phys_identify;
}

static void nvme_wait_ready(nvme_ctrl *ctrl, int val)
{
    int i;

    for (i = 0; i < 10; i++) {
        uint32_t csts = qpci_io_readl(ctrl->pdev, ctrl->bar, NVME_REG_CSTS);
        g_test_message("%s: csts %x", __func__, csts);

        if (NVME_CSTS_RDY(csts) == val) {
            return;
        }

        g_usleep(1000);
    }

    g_assert_not_reached();
}

static void nvme_setup_ctrl(nvme_ctrl *ctrl, uint32_t cq_size,
                            uint32_t sq_size)
{
    uint64_t cap;

    /* disable controller */
    qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_CC, 0);
    nvme_wait_ready(ctrl, 0);

    cap = qpci_io_readq(ctrl->pdev, ctrl->bar, NVME_REG_CAP);
    ctrl->db_stride = 4 << NVME_CAP_DSTRD(cap);

    nvme_init_cq(ctrl, &ctrl->admin_cq, 1, cq_size);
    nvme_init_sq(ctrl, &ctrl->admin_sq, 0, sq_size, &ctrl->admin_cq);

    qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_AQA,
        ((ctrl->admin_cq.common.size - 1) << AQA_ACQS_SHIFT) |
        ((ctrl->admin_sq.common.size - 1) << AQA_ASQS_SHIFT)
    );

    qpci_io_writeq(ctrl->pdev, ctrl->bar,
                   NVME_REG_ASQ, (uint64_t)ctrl->admin_sq.phys_sqe);
    qpci_io_writeq(ctrl->pdev, ctrl->bar,
                   NVME_REG_ACQ, (uint64_t)ctrl->admin_cq.phys_cqe);

    /* enable controller */
    {
        uint32_t cc = 0;
        NVME_SET_CC_EN(cc, 1);
        qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_CC, cc);
    }

    nvme_wait_ready(ctrl, 1);
}

static void test_migrate_setup_nvme_ctrl(nvme_ctrl *ctrl)
{
    nvme_setup_ctrl(ctrl, 2 /* CQEs num */, 4 /* SQEs num */);
}

typedef struct test_migrate_req {
    uint16_t cid;
    bool handle_cqe;
    uint64_t phys_identify; /* NvmeIdCtrl* */
} test_migrate_req;

static void test_migrate_send_nvme_reqs(nvme_ctrl *ctrl, test_migrate_req *reqs,
                                        int num)
{
    int i;

    for (i = 0; i < num; i++) {
        reqs[i].phys_identify = nvme_admin_identify_ctrl(ctrl, reqs[i].cid,
                                                         !reqs[i].handle_cqe);
        g_assert(reqs[i].phys_identify);

        if (reqs[i].handle_cqe) {
            guest_free(ctrl->alloc, reqs[i].phys_identify);
        }
    }
}

static void test_migrate_check_nvme(nvme_ctrl *ctrl,
                                    test_migrate_req *reqs, int num)
{
    int i;

    for (i = 0; i < num; i++) {
        NvmeCqe cqe;

        if (reqs[i].handle_cqe) {
            continue;
        }

        cqe = nvme_wait(&ctrl->admin_sq);
        g_assert(nvme_is_cqe_success(&cqe));

        g_assert_cmpint(le16_to_cpu(cqe.cid), ==, reqs[i].cid);

        #define GUEST_MEM_READB(phys_addr) \
                    qtest_readb(ctrl->pdev->bus->qts, (phys_addr))

        g_assert_cmpint(GUEST_MEM_READB(
            PHYS_ADDR_OF_FIELD(NvmeIdCtrl, reqs[i].phys_identify, ieee[0])),
            ==, 0x0);
        g_assert_cmpint(GUEST_MEM_READB(
            PHYS_ADDR_OF_FIELD(NvmeIdCtrl, reqs[i].phys_identify, ieee[1])),
            ==, 0x54);
        g_assert_cmpint(GUEST_MEM_READB(
            PHYS_ADDR_OF_FIELD(NvmeIdCtrl, reqs[i].phys_identify, ieee[2])),
            ==, 0x52);

        #undef GUEST_MEM_READB

        guest_free(ctrl->alloc, reqs[i].phys_identify);
    }
}

static void test_migrate(void *obj, void *data, QGuestAllocator *alloc)
{
    g_autofree gchar *tmpfs = NULL;
    GError *err = NULL;
    g_autofree gchar *mig_path = NULL;
    g_autofree gchar *uri = NULL;
    GString *dest_cmdline;
    QTestState *to;
    QDict *rsp;
    QNvme *nvme = obj;
    QPCIDevice *pdev = &nvme->dev;
    g_autofree nvme_ctrl *ctrl = NULL;
    test_migrate_req test_reqs[] = {
        { 123, true },
        { 456, false },
        { 300, false },
        { 333, false }
    };

    if (qpci_check_buggy_msi(pdev)) {
        return;
    }

    /* create temporary dir and prepare unix socket path for migration */
    tmpfs = g_dir_make_tmp("nvme-test-XXXXXX", &err);
    if (!tmpfs) {
        g_test_message("Can't create temporary directory in %s: %s",
                       g_get_tmp_dir(), err->message);
        g_error_free(err);
    }
    g_assert(tmpfs);

    mig_path = g_strdup_printf("%s/socket.mig", tmpfs);
    uri = g_strdup_printf("unix:%s", mig_path);

    /* enable NVMe PCI device */
    qpci_device_enable(pdev);

    ctrl = g_malloc0(sizeof(*ctrl));
    ctrl->alloc = alloc;
    ctrl->pdev = pdev;
    ctrl->bar = qpci_iomap(ctrl->pdev, 0, NULL);
    g_assert(pdev->bus->qts == global_qtest);

    test_migrate_setup_nvme_ctrl(ctrl);
    test_migrate_send_nvme_reqs(ctrl, test_reqs, ARRAY_SIZE(test_reqs));

    qpci_iounmap(ctrl->pdev, ctrl->bar);

    dest_cmdline = g_string_new(qos_get_current_command_line());
    g_string_append_printf(dest_cmdline, " -incoming %s", uri);

    /* Create destination VM */
    to = qtest_init(dest_cmdline->str);

    /* Get access to PCI device from destination VM */
    nvme = qos_allocate_objects(to, &ctrl->alloc);
    pdev = &nvme->dev;
    ctrl->pdev = pdev;
    ctrl->bar = qpci_iomap(ctrl->pdev, 0, NULL);
    g_assert(pdev->bus->qts == to);

    /* Migrate VM */
    rsp = qmp("{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);

    /* Wait when source VM is stopped */
    qmp_eventwait("STOP");

    /* Copy guest physical memory allocator state */
    migrate_allocator(alloc, ctrl->alloc);

    /* Wait for destination VM to become alive */
    qtest_qmp_eventwait(to, "RESUME");

    test_migrate_check_nvme(ctrl, test_reqs, ARRAY_SIZE(test_reqs));

    qpci_iounmap(ctrl->pdev, ctrl->bar);

    qtest_quit(to);
    g_unlink(mig_path);
    g_rmdir(tmpfs);
    g_string_free(dest_cmdline, true);
}

/*
 * Pin-based (INTx) interrupt bookkeeping across Completion Queue Head
 * doorbell writes. MSI-X is never enabled, so the controller drives INTx,
 * which QEMU mirrors in the Interrupt Status bit of the PCI Status register.
 */
static bool nvme_intx_asserted(nvme_ctrl *ctrl)
{
    return qpci_config_readw(ctrl->pdev, PCI_STATUS) & PCI_STATUS_INTERRUPT;
}

static void nvme_wait_cqe(nvme_cq *cq)
{
    int i;

    for (i = 0; i < 5000; i++) {
        if (nvme_cqe_pending(cq)) {
            return;
        }
        g_usleep(1000);
    }

    g_assert_not_reached();
}

static void nvme_cq_doorbell(nvme_cq *cq, uint16_t head)
{
    qpci_io_writel(cq->common.ctrl->pdev, cq->common.ctrl->bar,
                   cq->common.doorbell, head);
}

/* Submit Identify Controller, wait for its completion and leave it posted */
static uint64_t nvme_identify_posted(nvme_ctrl *ctrl, uint16_t cid)
{
    uint64_t buf = nvme_admin_identify_ctrl(ctrl, cid, true);

    nvme_wait_cqe(&ctrl->admin_cq);
    return buf;
}

/* Consume one posted completion for @cid and ring the CQ head doorbell */
static void nvme_consume(nvme_ctrl *ctrl, uint16_t cid, uint64_t buf)
{
    NvmeCqe cqe = nvme_handle_cqe(&ctrl->admin_sq);

    g_assert(nvme_is_cqe_success(&cqe));
    g_assert_cmpint(le16_to_cpu(cqe.cid), ==, cid);
    if (buf) {
        guest_free(ctrl->alloc, buf);
    }
}

static nvme_ctrl *nvme_intx_setup(QNvme *nvme, QGuestAllocator *alloc)
{
    nvme_ctrl *ctrl = g_new0(nvme_ctrl, 1);

    qpci_device_enable(&nvme->dev);
    ctrl->alloc = alloc;
    ctrl->pdev = &nvme->dev;
    ctrl->bar = qpci_iomap(ctrl->pdev, 0, NULL);
    nvme_setup_ctrl(ctrl, 8, 8);
    g_assert(!nvme_intx_asserted(ctrl));

    return ctrl;
}

/* Run one command to completion and check that INTx follows the queue */
static void nvme_intx_roundtrip(nvme_ctrl *ctrl, uint16_t cid)
{
    uint64_t buf = nvme_identify_posted(ctrl, cid);

    g_assert(nvme_intx_asserted(ctrl));
    nvme_consume(ctrl, cid, buf);
    g_assert(!nvme_intx_asserted(ctrl));
}

/*
 * NVMe 1.4c Section 4.1: a head doorbell write equal to the current head
 * releases no entry and must not change the interrupt state.
 */
static void nvmetest_intx_cq_db_redundant_test(void *obj, void *data,
                                               QGuestAllocator *alloc)
{
    g_autofree nvme_ctrl *ctrl = nvme_intx_setup(obj, alloc);
    nvme_cq *cq = &ctrl->admin_cq;
    uint64_t buf;
    int i;

    nvme_intx_roundtrip(ctrl, 1);

    /* Redundant writes on the empty queue */
    for (i = 0; i < 3; i++) {
        nvme_cq_doorbell(cq, cq->head);
        g_assert(!nvme_intx_asserted(ctrl));
    }

    /* The next completion must still deassert INTx once consumed */
    nvme_intx_roundtrip(ctrl, 2);

    /* A redundant write while an entry is outstanding keeps INTx asserted */
    buf = nvme_identify_posted(ctrl, 3);
    nvme_cq_doorbell(cq, cq->head);
    g_assert(nvme_intx_asserted(ctrl));
    nvme_consume(ctrl, 3, buf);
    g_assert(!nvme_intx_asserted(ctrl));

    /* Across a phase wrap of the 8-entry queue */
    for (i = 4; i < 12; i++) {
        nvme_intx_roundtrip(ctrl, i);
        nvme_cq_doorbell(cq, cq->head);
        g_assert(!nvme_intx_asserted(ctrl));
    }

    qpci_iounmap(ctrl->pdev, ctrl->bar);
}

/*
 * A head doorbell write beyond the tail (an Invalid Doorbell Write Value,
 * NVMe 1.4c Section 4.1 and Figure 147) is accepted by default, as it always
 * was. It must not corrupt the pin-based interrupt bookkeeping: once the
 * head is back at the tail, completions assert and deassert INTx again.
 */
static void nvmetest_intx_cq_db_past_tail_test(void *obj, void *data,
                                               QGuestAllocator *alloc)
{
    g_autofree nvme_ctrl *ctrl = nvme_intx_setup(obj, alloc);
    nvme_cq *cq = &ctrl->admin_cq;

    nvme_intx_roundtrip(ctrl, 1);

    nvme_cq_doorbell(cq, (cq->head + 1) % cq->common.size);
    g_assert(!nvme_intx_asserted(ctrl));
    nvme_cq_doorbell(cq, cq->head);
    g_assert(!nvme_intx_asserted(ctrl));

    nvme_intx_roundtrip(ctrl, 2);
    nvme_intx_roundtrip(ctrl, 3);

    qpci_iounmap(ctrl->pdev, ctrl->bar);
}

/*
 * With x-strict-cq-db=on a head doorbell write beyond the tail is ignored
 * and, with an Asynchronous Event Request outstanding, reported as Invalid
 * Doorbell Write Value (NVMe 1.4c Section 4.1 and Figure 147).
 */
static void nvmetest_intx_cq_db_strict_test(void *obj, void *data,
                                            QGuestAllocator *alloc)
{
    g_autofree nvme_ctrl *ctrl = nvme_intx_setup(obj, alloc);
    nvme_cq *cq = &ctrl->admin_cq;
    NvmeCqe cqe;

    nvme_intx_roundtrip(ctrl, 1);

    nvme_get_next_sqe(&ctrl->admin_sq, NVME_ADM_CMD_ASYNC_EV_REQ, 100, 0);
    nvme_commit_sqe(&ctrl->admin_sq);
    nvme_cq_doorbell(cq, (cq->head + 1) % cq->common.size);
    nvme_wait_cqe(cq);
    g_assert(nvme_intx_asserted(ctrl));
    cqe = nvme_handle_cqe(&ctrl->admin_sq);
    g_assert(nvme_is_cqe_success(&cqe));
    g_assert_cmpint(le16_to_cpu(cqe.cid), ==, 100);
    g_assert_cmphex(le32_to_cpu(cqe.result), ==,
                    NVME_AER_TYPE_ERROR |
                    NVME_AER_INFO_ERR_INVALID_DB_VALUE << 8 |
                    NVME_LOG_ERROR_INFO << 16);
    g_assert(!nvme_intx_asserted(ctrl));

    /* Without an outstanding AER the write is still ignored */
    nvme_cq_doorbell(cq, (cq->head + 3) % cq->common.size);
    g_assert(!nvme_intx_asserted(ctrl));
    nvme_intx_roundtrip(ctrl, 2);
    nvme_intx_roundtrip(ctrl, 3);

    qpci_iounmap(ctrl->pdev, ctrl->bar);
}

/*
 * With MSI-X (all vectors left masked, so notifications only set pending
 * bits) the default behaviour is unchanged: a head write beyond the tail is
 * accepted and no Invalid Doorbell Write Value event completes the
 * outstanding AER.
 */
static void nvmetest_msix_cq_db_past_tail_test(void *obj, void *data,
                                               QGuestAllocator *alloc)
{
    QNvme *nvme = obj;
    g_autofree nvme_ctrl *ctrl = g_new0(nvme_ctrl, 1);
    nvme_cq *cq = &ctrl->admin_cq;
    uint8_t cap;
    uint16_t flags;
    uint64_t buf;
    int i;

    qpci_device_enable(&nvme->dev);
    cap = qpci_find_capability(&nvme->dev, PCI_CAP_ID_MSIX, 0);
    g_assert(cap);
    flags = qpci_config_readw(&nvme->dev, cap + PCI_MSIX_FLAGS);
    qpci_config_writew(&nvme->dev, cap + PCI_MSIX_FLAGS,
                       flags | PCI_MSIX_FLAGS_ENABLE);

    ctrl->alloc = alloc;
    ctrl->pdev = &nvme->dev;
    ctrl->bar = qpci_iomap(ctrl->pdev, 0, NULL);
    nvme_setup_ctrl(ctrl, 8, 8);

    buf = nvme_identify_posted(ctrl, 1);
    nvme_consume(ctrl, 1, buf);

    nvme_get_next_sqe(&ctrl->admin_sq, NVME_ADM_CMD_ASYNC_EV_REQ, 100, 0);
    nvme_commit_sqe(&ctrl->admin_sq);
    nvme_cq_doorbell(cq, (cq->head + 1) % cq->common.size);

    /*
     * The write is accepted: with the controller's head one past its tail
     * the queue counts as full, so neither an AER nor the completion of a
     * new command is posted (a rejected write would let both through).
     */
    buf = nvme_admin_identify_ctrl(ctrl, 2, true);
    for (i = 0; i < 200; i++) {
        g_assert(!nvme_cqe_pending(cq));
        g_usleep(1000);
    }

    /* Head back at the tail: the held completion is posted */
    nvme_cq_doorbell(cq, cq->head);
    nvme_wait_cqe(cq);
    nvme_consume(ctrl, 2, buf);
    g_assert(!nvme_intx_asserted(ctrl));

    qpci_iounmap(ctrl->pdev, ctrl->bar);
}

/*
 * Offset of NvmeCtrl.irq_status in the full-state section of the device
 * with idstr @idstr. The section header (migration/savevm.c) is
 * QEMU_VM_SECTION_FULL (0x04), section id (be32), idstr length (u8), idstr,
 * instance id (be32) and version id (be32); the section ends with
 * QEMU_VM_SECTION_FOOTER (0x7e) and the same section id. The fields before
 * irq_status are qs_created, page_size, page_bits, max_prp_ents, max_q_ents
 * and outstanding_aers, all big endian; with a 4 KiB page, page_size,
 * page_bits and max_prp_ents read 00001000 000c 0200. The header and the
 * field pattern must each match exactly once, or the test fails.
 */
static gsize nvme_mig_irq_status_offset(const guint8 *buf, gsize len,
                                        const char *idstr)
{
    static const guint8 sig[] = { 0, 0, 0x10, 0, 0, 0x0c, 0x02, 0 };
    gsize idlen = strlen(idstr), hdrlen = 1 + 4 + 1 + idlen + 4 + 4;
    gsize i, body = 0, end = 0, found = 0;
    int headers = 0, matches = 0;
    uint32_t section_id = 0;

    g_assert_cmpuint(idlen, <, 256);
    for (i = 0; i + hdrlen <= len; i++) {
        if (buf[i] == 0x04 && buf[i + 5] == idlen &&
            !memcmp(buf + i + 6, idstr, idlen) &&
            ldl_be_p(buf + i + 6 + idlen + 4) == 1) {
            headers++;
            section_id = ldl_be_p(buf + i + 1);
            body = i + hdrlen;
        }
    }
    g_assert_cmpint(headers, ==, 1);

    for (i = body; i + 5 <= len; i++) {
        if (buf[i] == 0x7e && ldl_be_p(buf + i + 1) == section_id) {
            end = i;
            break;
        }
    }
    g_assert(end);

    for (i = body; i + sizeof(sig) + 13 + 8 <= end; i++) {
        if (!memcmp(buf + i, sig, sizeof(sig))) {
            matches++;
            found = i + 13;
        }
    }
    g_assert_cmpint(matches, ==, 1);

    return found;
}

typedef struct NvmeMigRecv {
    int lsock;
    GByteArray *stream;
    bool done;  /* the source reported completion */
} NvmeMigRecv;

/*
 * Receive a whole migration stream on the listening socket. The source may
 * keep the connection open after completion, so stop at the first idle
 * receive timeout once the source has reported completion.
 */
static gpointer nvme_mig_recv(gpointer opaque)
{
    NvmeMigRecv *r = opaque;
#ifndef _WIN32
    struct timeval timeout = { .tv_sec = 0, .tv_usec = 200000 };
#else
    DWORD timeout = 200;
#endif
    guint8 chunk[65536];
    ssize_t n;
    int fd;

    fd = accept(r->lsock, NULL, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
                         (void *)&timeout, sizeof(timeout)));
    for (;;) {
        n = recv(fd, (void *)chunk, sizeof(chunk), 0);
        if (n > 0) {
            g_byte_array_append(r->stream, chunk, n);
        } else if (n == 0 || qatomic_read(&r->done)) {
            break;
        }
    }
    close(fd);
    close(r->lsock);

    return NULL;
}

/*
 * A source without the transition-based accounting may migrate a corrupted
 * (negative) cq_pending. The destination rebuilds the count from the queues
 * in post_load, so INTx still deasserts after the next completion. The
 * stream is relayed through the test, which corrupts the field on the way.
 */
static void nvmetest_intx_migrate_test(void *obj, void *data,
                                       QGuestAllocator *alloc)
{
    QNvme *nvme = obj;
    g_autofree nvme_ctrl *ctrl = NULL;
    g_autoptr(GError) err = NULL;
    g_autofree gchar *tmpdir = NULL;
    g_autofree gchar *src_path = NULL;
    g_autofree gchar *dst_path = NULL;
    g_autofree gchar *uri = NULL;
    g_autofree guint8 *stream = NULL;
    GString *dest_cmdline;
    QTestState *to;
    QDict *rsp;
    NvmeMigRecv recv_state;
    GThread *thread;
    gsize len, off;
    int fd, i;

    /*
     * The stream is patched at the section of the device at 04.0 on PCI
     * domain 0, bus 0, which is where qos places it on the x86 machines.
     */
    if (strcmp(qtest_get_arch(), "x86_64") &&
        strcmp(qtest_get_arch(), "i386")) {
        g_test_skip("migration stream layout checked on x86 only");
        return;
    }

    ctrl = nvme_intx_setup(nvme, alloc);
    tmpdir = g_dir_make_tmp("nvme-test-XXXXXX", &err);
    g_assert(tmpdir);
    src_path = g_build_filename(tmpdir, "src.sock", NULL);
    dst_path = g_build_filename(tmpdir, "dst.sock", NULL);

    nvme_intx_roundtrip(ctrl, 1);
    qpci_iounmap(ctrl->pdev, ctrl->bar);

    recv_state.done = false;
    recv_state.lsock = qtest_socket_server(src_path);
    recv_state.stream = g_byte_array_new();
    thread = g_thread_new("nvme-mig-recv", nvme_mig_recv, &recv_state);
    uri = g_strdup_printf("unix:%s", src_path);
    rsp = qmp("{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    for (;;) {
        g_autofree gchar *status = NULL;
        QDict *ret;

        rsp = qmp("{ 'execute': 'query-migrate' }");
        ret = qdict_get_qdict(rsp, "return");
        g_assert(ret);
        status = g_strdup(qdict_get_try_str(ret, "status"));
        qobject_unref(rsp);
        g_assert_cmpstr(status, !=, "failed");
        if (!g_strcmp0(status, "completed")) {
            break;
        }
        g_usleep(10000);
    }
    qatomic_set(&recv_state.done, true);
    g_thread_join(thread);
    len = recv_state.stream->len;
    stream = g_byte_array_free(recv_state.stream, false);

    /* irq_status 0 and cq_pending 0: make cq_pending -1 */
    off = nvme_mig_irq_status_offset(stream, len, "0000:00:04.0/nvme");
    g_assert_cmphex(ldl_be_p(stream + off), ==, 0);
    g_assert_cmphex(ldl_be_p(stream + off + 4), ==, 0);
    stl_be_p(stream + off + 4, 0xffffffff);

    dest_cmdline = g_string_new(qos_get_current_command_line());
    g_string_append_printf(dest_cmdline, " -incoming unix:%s", dst_path);
    to = qtest_init(dest_cmdline->str);
    g_string_free(dest_cmdline, true);

    for (i = 0; ; i++) {
        fd = unix_connect(dst_path, NULL);
        if (fd >= 0) {
            break;
        }
        g_assert_cmpint(i, <, 5000);
        g_usleep(1000);
    }
    g_assert_cmpint(qemu_send_full(fd, stream, len), ==, len);
    close(fd);
    qtest_qmp_eventwait(to, "RESUME");

    nvme = qos_allocate_objects(to, &ctrl->alloc);
    migrate_allocator(alloc, ctrl->alloc);
    ctrl->pdev = &nvme->dev;
    ctrl->bar = qpci_iomap(ctrl->pdev, 0, NULL);
    g_assert(!nvme_intx_asserted(ctrl));

    nvme_intx_roundtrip(ctrl, 2);
    nvme_intx_roundtrip(ctrl, 3);

    qpci_iounmap(ctrl->pdev, ctrl->bar);
    qtest_quit(to);
    g_unlink(src_path);
    g_unlink(dst_path);
    g_rmdir(tmpdir);
}

/*
 * NVMe 1.4c Section 7.3.2: a Controller Level Reset deletes the queues, so
 * a completion still posted at the reset leaves no interrupt behind.
 */
static void nvmetest_intx_reset_test(void *obj, void *data,
                                     QGuestAllocator *alloc)
{
    g_autofree nvme_ctrl *ctrl = nvme_intx_setup(obj, alloc);
    uint64_t buf;

    buf = nvme_identify_posted(ctrl, 1);
    g_assert(nvme_intx_asserted(ctrl));
    qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_CC, 0);
    nvme_wait_ready(ctrl, 0);
    g_assert(!nvme_intx_asserted(ctrl));
    guest_free(alloc, buf);

    /* No stale status is left for the next completion */
    nvme_setup_ctrl(ctrl, 8, 8);
    g_assert(!nvme_intx_asserted(ctrl));
    nvme_intx_roundtrip(ctrl, 2);
    nvme_intx_roundtrip(ctrl, 3);

    qpci_iounmap(ctrl->pdev, ctrl->bar);
}

static void nvme_pi_setup_ctrl(nvme_ctrl *ctrl)
{
    uint64_t cap;

    /* disable controller */
    qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_CC, 0);
    nvme_wait_ready(ctrl, 0);

    cap = qpci_io_readq(ctrl->pdev, ctrl->bar, NVME_REG_CAP);
    ctrl->db_stride = 4 << NVME_CAP_DSTRD(cap);

    nvme_init_cq(ctrl, &ctrl->admin_cq, 1, 2 /* CQEs num */);
    nvme_init_sq(ctrl, &ctrl->admin_sq, 0, 4 /* SQEs num */, &ctrl->admin_cq);

    qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_AQA,
        ((ctrl->admin_cq.common.size - 1) << AQA_ACQS_SHIFT) |
        ((ctrl->admin_sq.common.size - 1) << AQA_ASQS_SHIFT)
    );

    qpci_io_writeq(ctrl->pdev, ctrl->bar,
                   NVME_REG_ASQ, (uint64_t)ctrl->admin_sq.phys_sqe);
    qpci_io_writeq(ctrl->pdev, ctrl->bar,
                   NVME_REG_ACQ, (uint64_t)ctrl->admin_cq.phys_cqe);

    /* enable controller */
    {
        uint32_t cc = 0;
        NVME_SET_CC_EN(cc, 1);
        qpci_io_writel(ctrl->pdev, ctrl->bar, NVME_REG_CC, cc);
    }

    nvme_wait_ready(ctrl, 1);
}

static void nvme_pi_image_destroy(void *opaque)
{
    g_unlink(opaque);
    g_free(opaque);
    qos_invalidate_command_line();
}

static void *nvme_pi_test_setup(GString *cmd_line, void *arg)
{
    char *path;
    int fd = g_file_open_tmp("nvme-pi-XXXXXX", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, 8 * MiB), ==, 0);
    close(fd);
    g_test_queue_destroy(nvme_pi_image_destroy, path);

    g_string_append_printf(cmd_line,
        " -drive if=none,id=pi-drive,file=%s,format=raw,discard=%s"
        " -device nvme-ns,drive=pi-drive,bus=pi-ctrl,nsid=2,ms=8,pi=1",
        path, arg ? "unmap" : "ignore");
    return NULL;
}

static void nvmetest_pi_discard(void *obj, void *data, QGuestAllocator *alloc)
{
    QNvme *nvme = obj;
    nvme_ctrl ctrl = { .alloc = alloc, .pdev = &nvme->dev };
    nvme_cq cq;
    nvme_sq sq;
    NvmeCqe cqe;
    /* Cross the 64 KiB metadata chunk boundary with a partial final chunk. */
    NvmeDsmRange range = { .nlb = cpu_to_le32(8201),
                           .slba = cpu_to_le64(128) };
    uint64_t buffer = guest_alloc(alloc, 4096);
    uint64_t command;
    QTestState *qts = ctrl.pdev->bus->qts;

    qpci_device_enable(ctrl.pdev);
    ctrl.bar = qpci_iomap(ctrl.pdev, 0, NULL);
    nvme_pi_setup_ctrl(&ctrl);
    qpci_io_writel(ctrl.pdev, ctrl.bar, NVME_REG_CC, 0x00460001);
    nvme_init_cq(&ctrl, &cq, 3, 16);
    nvme_init_sq(&ctrl, &sq, 2, 16, &cq);

    command = nvme_get_next_sqe(&ctrl.admin_sq, NVME_ADM_CMD_CREATE_CQ,
                                1, cq.phys_cqe);
    qtest_writel(qts, command + 40, (15 << 16) | 1);
    qtest_writel(qts, command + 44, 1);
    nvme_commit_sqe(&ctrl.admin_sq);
    cqe = nvme_wait(&ctrl.admin_sq);
    g_assert(nvme_is_cqe_success(&cqe));

    command = nvme_get_next_sqe(&ctrl.admin_sq, NVME_ADM_CMD_CREATE_SQ,
                                2, sq.phys_sqe);
    qtest_writel(qts, command + 40, (15 << 16) | 1);
    qtest_writel(qts, command + 44, (1 << 16) | 1);
    nvme_commit_sqe(&ctrl.admin_sq);
    cqe = nvme_wait(&ctrl.admin_sq);
    g_assert(nvme_is_cqe_success(&cqe));

    qtest_memwrite(qts, buffer, &range, sizeof(range));
    command = nvme_get_next_sqe(&sq, NVME_CMD_DSM, 3, buffer);
    qtest_writel(qts, command + 4, 2);
    qtest_writel(qts, command + 44, NVME_DSMGMT_AD);
    nvme_commit_sqe(&sq);
    cqe = nvme_wait(&sq);
    g_assert(nvme_is_cqe_success(&cqe));

    /* Allocate the host extent containing the adjacent, unwritten LBA. */
    qtest_memset(qts, buffer, 0x5a, 512);
    command = nvme_get_next_sqe(&sq, NVME_CMD_WRITE, 4, buffer);
    qtest_writel(qts, command + 4, 2);
    qtest_writeq(qts, command + 40, 128);
    qtest_writel(qts, command + 48, NVME_RW_PRINFO_PRACT << 16);
    qtest_writel(qts, command + 56, 128);
    nvme_commit_sqe(&sq);
    cqe = nvme_wait(&sq);
    g_assert(nvme_is_cqe_success(&cqe));

    command = nvme_get_next_sqe(&sq, NVME_CMD_READ, 5, buffer);
    qtest_writel(qts, command + 4, 2);
    qtest_writeq(qts, command + 40, 129);
    qtest_writel(qts, command + 48,
        (NVME_RW_PRINFO_PRACT | NVME_RW_PRINFO_PRCHK_REF) << 16);
    qtest_writel(qts, command + 56, 129);
    nvme_commit_sqe(&sq);
    cqe = nvme_wait(&sq);
    g_assert(nvme_is_cqe_success(&cqe));

    qpci_iounmap(ctrl.pdev, ctrl.bar);
    guest_free(alloc, buffer);
    guest_free(alloc, sq.phys_sqe);
    guest_free(alloc, cq.phys_cqe);
    guest_free(alloc, ctrl.admin_sq.phys_sqe);
    guest_free(alloc, ctrl.admin_cq.phys_cqe);
}

static void nvme_register_nodes(void)
{
    QOSGraphEdgeOptions opts = {
        .extra_device_opts = "addr=04.0,drive=drv0,serial=foo",
        .before_cmd_line = "-drive id=drv0,if=none,file=null-co://,"
                           "file.read-zeroes=on,format=raw "
                           "-object memory-backend-ram,id=pmr0,"
                           "share=on,size=16",
    };

    add_qpci_address(&opts, &(QPCIAddress) { .devfn = QPCI_DEVFN(4, 0) });

    qos_node_create_driver("nvme", nvme_create);
    qos_node_consumes("nvme", "pci-bus", &opts);
    qos_node_produces("nvme", "pci-device");

    qos_add_test("oob-cmb-access", "nvme", nvmetest_oob_cmb_test, &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "cmb_size_mb=2"
    });

    qos_add_test("pmr-test-access", "nvme", nvmetest_pmr_reg_test,
                 &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "pmrdev=pmr0"
    });

    qos_add_test("reg-read", "nvme", nvmetest_reg_read_test, NULL);

    qos_add_test("pi-discard-unmap", "nvme", nvmetest_pi_discard,
        &(QOSGraphTestOptions) {
            .before = nvme_pi_test_setup,
            .arg = GINT_TO_POINTER(1),
            .edge.extra_device_opts = "id=pi-ctrl",
        });
    qos_add_test("pi-discard-ignore", "nvme", nvmetest_pi_discard,
        &(QOSGraphTestOptions) {
            .before = nvme_pi_test_setup,
            .edge.extra_device_opts = "id=pi-ctrl",
        });

    qos_add_test("migrate", "nvme", test_migrate, NULL);

    qos_add_test("intx-cq-db-redundant", "nvme",
                 nvmetest_intx_cq_db_redundant_test, NULL);
    qos_add_test("intx-cq-db-past-tail", "nvme",
                 nvmetest_intx_cq_db_past_tail_test, NULL);
    qos_add_test("intx-cq-db-strict", "nvme",
                 nvmetest_intx_cq_db_strict_test, &(QOSGraphTestOptions) {
        .edge.extra_device_opts = "x-strict-cq-db=on"
    });
    qos_add_test("msix-cq-db-past-tail", "nvme",
                 nvmetest_msix_cq_db_past_tail_test, NULL);
    qos_add_test("intx-reset", "nvme", nvmetest_intx_reset_test, NULL);
    qos_add_test("intx-migrate", "nvme", nvmetest_intx_migrate_test, NULL);
}

libqos_init(nvme_register_nodes);
