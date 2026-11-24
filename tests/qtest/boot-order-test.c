/*
 * Boot order test cases.
 *
 * Copyright (c) 2013 Red Hat Inc.
 *
 * Authors:
 *  Markus Armbruster <armbru@redhat.com>,
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "libqos/fw_cfg.h"
#include "libqos/pci.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "standard-headers/linux/qemu_fw_cfg.h"

typedef struct {
    const char *args;
    uint64_t expected_boot;
    uint64_t expected_reboot;
} boot_order_test;

static void test_a_boot_order(const char *machine,
                              const char *test_args,
                              uint64_t (*read_boot_order)(QTestState *),
                              uint64_t expected_boot,
                              uint64_t expected_reboot)
{
    uint64_t actual;
    QTestState *qts;

    if (!qtest_has_machine(machine)) {
        g_test_skip("Machine is not available");
        return;
    }

    qts = qtest_initf("-nodefaults%s%s %s", machine ? " -M " : "",
                      machine ?: "", test_args);
    actual = read_boot_order(qts);
    g_assert_cmphex(actual, ==, expected_boot);
    qtest_system_reset(qts);
    actual = read_boot_order(qts);
    g_assert_cmphex(actual, ==, expected_reboot);
    qtest_quit(qts);
}

static void test_boot_orders(const char *machine,
                             uint64_t (*read_boot_order)(QTestState *),
                             const boot_order_test *tests)
{
    int i;

    for (i = 0; tests[i].args; i++) {
        test_a_boot_order(machine, tests[i].args,
                          read_boot_order,
                          tests[i].expected_boot,
                          tests[i].expected_reboot);
    }
}

typedef struct {
    const char *name;
    const char *args;
    const char *expected;
} NvmeBootPathTest;

#define NVME_BOOT_CTRL "/pci@i0cf8/pci1b36,0010@4"
#define NVME_BOOT_ARGS "-device nvme-subsys,id=ss " \
    "-device nvme,id=ctrl,subsys=ss,serial=boot,addr=04,use-intel-id=off "

static void assert_nvme_boot_path(QTestState *qts, const char *expected)
{
    g_autoptr(QFWCFG) fw_cfg = io_fw_cfg_init(qts, 0x510);
    g_autofree char *expected_path = g_strdup(expected);
    char order[1024] = { 0 };
    size_t size = qfw_cfg_get_file(fw_cfg, "bootorder", order, sizeof(order));

    g_assert_cmpuint(size, <=, sizeof(order));
    g_strchomp(order);
    g_strchomp(expected_path);
    g_assert_cmpstr(order, ==, expected_path);
}

static void test_nvme_boot_path(const void *opaque)
{
    const NvmeBootPathTest *test = opaque;
    QTestState *qts = qtest_initf(
        "-M q35 -nodefaults -blockdev driver=null-co,node-name=disk,size=16777216 %s",
        test->args);

    assert_nvme_boot_path(qts, test->expected);
    qtest_system_reset(qts);
    assert_nvme_boot_path(qts, test->expected);
    qtest_quit(qts);
}

static const NvmeBootPathTest nvme_boot_path_tests[] = {
    { "legacy",
      "-device nvme,drive=disk,serial=boot,addr=04,use-intel-id=off,bootindex=1",
      NVME_BOOT_CTRL "/namespace@1,0\n" },
    { "controller-index",
      "-device nvme-subsys,id=ss "
      "-device nvme,id=ctrl,subsys=ss,serial=boot,addr=04,"
      "use-intel-id=off,bootindex=1 "
      "-device nvme-ns,id=ns,bus=ctrl,drive=disk,nsid=1",
      NVME_BOOT_CTRL "/namespace@1,0\n" },
    { "shared", NVME_BOOT_ARGS
      "-device nvme-ns,id=ns,bus=ctrl,drive=disk,nsid=10,bootindex=1",
      NVME_BOOT_CTRL "/namespace@a,0\n" },
    { "private", NVME_BOOT_ARGS
      "-device nvme-ns,id=ns,bus=ctrl,drive=disk,nsid=256,shared=off,bootindex=1",
      NVME_BOOT_CTRL "/namespace@100,0\n" },
    { "automatic-nsid", NVME_BOOT_ARGS
      "-device nvme-ns,id=ns,bus=ctrl,drive=disk,bootindex=1",
      NVME_BOOT_CTRL "/namespace@1,0\n" },
    { "multipath", NVME_BOOT_ARGS
      "-device nvme,id=path1,subsys=ss,serial=boot,addr=05,use-intel-id=off "
      "-device nvme-ns,id=ns,bus=path1,drive=disk,nsid=10,bootindex=1",
      "/pci@i0cf8/pci1b36,0010@5/namespace@a,0\n" },
    { "detached", NVME_BOOT_ARGS
      "-device nvme-ns,id=ns,bus=ctrl,drive=disk,nsid=10,detached=on,bootindex=1",
      "" },
    { "multiple-namespaces", NVME_BOOT_ARGS
      "-blockdev driver=null-co,node-name=disk2,size=16777216 "
      "-device nvme-ns,id=ns1,bus=ctrl,drive=disk,nsid=2,bootindex=2 "
      "-device nvme-ns,id=ns2,bus=ctrl,drive=disk2,nsid=10,bootindex=1",
      NVME_BOOT_CTRL "/namespace@a,0\n"
      NVME_BOOT_CTRL "/namespace@2,0\n" },
};

static void test_nvme_boot_path_updates(void)
{
    QTestState *qts = qtest_init(
        "-M q35 -nodefaults " NVME_BOOT_ARGS
        "-blockdev driver=null-co,node-name=disk,size=16777216 "
        "-device nvme-ns,id=ns,bus=ctrl,drive=disk,nsid=10,bootindex=1");

    qtest_qmp_assert_success(qts,
        "{ 'execute': 'qom-set', 'arguments': { 'path': '/machine/peripheral/ns',"
        " 'property': 'bootindex', 'value': 3 } }");
    qtest_system_reset(qts);
    assert_nvme_boot_path(qts, NVME_BOOT_CTRL "/namespace@a,0\n");

    qtest_qmp_assert_success(qts,
        "{ 'execute': 'qom-set', 'arguments': { 'path': '/machine/peripheral/ns',"
        " 'property': 'bootindex', 'value': -1 } }");
    qtest_system_reset(qts);
    assert_nvme_boot_path(qts, "");

    qtest_qmp_assert_success(qts,
        "{ 'execute': 'qom-set', 'arguments': { 'path': '/machine/peripheral/ns',"
        " 'property': 'bootindex', 'value': 1 } }");
    qtest_system_reset(qts);
    assert_nvme_boot_path(qts, NVME_BOOT_CTRL "/namespace@a,0\n");

    /* QEMU 11.0 has no namespace hotplug; exercise its unrealize hook. */
    qtest_qmp_assert_success(qts,
        "{ 'execute': 'qom-set', 'arguments': { 'path': '/machine/peripheral/ns',"
        " 'property': 'realized', 'value': false } }");
    qtest_system_reset(qts);
    assert_nvme_boot_path(qts, "");

    qtest_quit(qts);
}

static void test_nvme_boot_path_controller_removal(void)
{
    QTestState *qts = qtest_init(
        "-M pc -nodefaults " NVME_BOOT_ARGS
        "-device nvme,id=path1,subsys=ss,serial=boot,addr=05,use-intel-id=off "
        "-blockdev driver=null-co,node-name=disk,size=16777216 "
        "-device nvme-ns,id=ns,bus=ctrl,drive=disk,nsid=10,bootindex=1");

    qpci_unplug_acpi_device_test(qts, "ctrl", 4);
    qtest_system_reset(qts);
    assert_nvme_boot_path(qts, "/pci@i0cf8/pci1b36,0010@5/namespace@a,0\n");

    qpci_unplug_acpi_device_test(qts, "path1", 5);
    qtest_system_reset(qts);
    assert_nvme_boot_path(qts, "");
    qtest_quit(qts);
}

static uint8_t read_mc146818(QTestState *qts, uint16_t port, uint8_t reg)
{
    qtest_outb(qts, port, reg);
    return qtest_inb(qts, port + 1);
}

static uint64_t read_boot_order_pc(QTestState *qts)
{
    uint8_t b1 = read_mc146818(qts, 0x70, 0x38);
    uint8_t b2 = read_mc146818(qts, 0x70, 0x3d);

    return b1 | (b2 << 8);
}

static const boot_order_test test_cases_pc[] = {
    { "",
      0x1230, 0x1230 },
    { "-no-fd-bootchk",
      0x1231, 0x1231 },
    { "-boot c",
      0x0200, 0x0200 },
    { "-boot nda",
      0x3410, 0x3410 },
    { "-boot order=",
      0, 0 },
    { "-boot order= -boot order=c",
      0x0200, 0x0200 },
    { "-boot once=a",
      0x0100, 0x1230 },
    { "-boot once=a -no-fd-bootchk",
      0x0101, 0x1231 },
    { "-boot once=a,order=c",
      0x0100, 0x0200 },
    { "-boot once=d -boot order=nda",
      0x0300, 0x3410 },
    { "-boot once=a -boot once=b -boot once=c",
      0x0200, 0x1230 },
    {}
};

static void test_pc_boot_order(void)
{
    test_boot_orders("pc", read_boot_order_pc, test_cases_pc);
}

static uint64_t read_boot_order_pmac(QTestState *qts)
{
    g_autoptr(QFWCFG) fw_cfg = mm_fw_cfg_init(qts, 0xf0000510);

    return qfw_cfg_get_u16(fw_cfg, FW_CFG_BOOT_DEVICE);
}

static const boot_order_test test_cases_fw_cfg[] = {
    { "", 'c', 'c' },
    { "-boot c", 'c', 'c' },
    { "-boot d", 'd', 'd' },
    { "-boot once=d,order=c", 'd', 'c' },
    {}
};

static void test_pmac_oldworld_boot_order(void)
{
    test_boot_orders("g3beige", read_boot_order_pmac, test_cases_fw_cfg);
}

static void test_pmac_newworld_boot_order(void)
{
    test_boot_orders("mac99", read_boot_order_pmac, test_cases_fw_cfg);
}

static uint64_t read_boot_order_sun4m(QTestState *qts)
{
    g_autoptr(QFWCFG) fw_cfg = mm_fw_cfg_init(qts, 0xd00000510ULL);

    return qfw_cfg_get_u16(fw_cfg, FW_CFG_BOOT_DEVICE);
}

static void test_sun4m_boot_order(void)
{
    test_boot_orders("SS-5", read_boot_order_sun4m, test_cases_fw_cfg);
}

static uint64_t read_boot_order_sun4u(QTestState *qts)
{
    g_autoptr(QFWCFG) fw_cfg = io_fw_cfg_init(qts, 0x510);

    return qfw_cfg_get_u16(fw_cfg, FW_CFG_BOOT_DEVICE);
}

static void test_sun4u_boot_order(void)
{
    test_boot_orders("sun4u", read_boot_order_sun4u, test_cases_fw_cfg);
}

int main(int argc, char *argv[])
{
    const char *arch = qtest_get_arch();

    g_test_init(&argc, &argv, NULL);

    if (strcmp(arch, "i386") == 0 || strcmp(arch, "x86_64") == 0) {
        qtest_add_func("boot-order/pc", test_pc_boot_order);
        if (qtest_has_machine("q35") && qtest_has_device("nvme")) {
            for (size_t i = 0; i < G_N_ELEMENTS(nvme_boot_path_tests); i++) {
                const NvmeBootPathTest *test = &nvme_boot_path_tests[i];
                g_autofree char *name = g_strdup_printf("boot-order/nvme/%s",
                                                       test->name);
                qtest_add_data_func(name, test, test_nvme_boot_path);
            }
            qtest_add_func("boot-order/nvme/updates",
                           test_nvme_boot_path_updates);
            qtest_add_func("boot-order/nvme/controller-removal",
                           test_nvme_boot_path_controller_removal);
        }
    } else if (strcmp(arch, "ppc") == 0 || strcmp(arch, "ppc64") == 0) {
        qtest_add_func("boot-order/pmac_oldworld",
                       test_pmac_oldworld_boot_order);
        qtest_add_func("boot-order/pmac_newworld",
                       test_pmac_newworld_boot_order);
    } else if (strcmp(arch, "sparc") == 0) {
        qtest_add_func("boot-order/sun4m", test_sun4m_boot_order);
    } else if (strcmp(arch, "sparc64") == 0) {
        qtest_add_func("boot-order/sun4u", test_sun4u_boot_order);
    }

    return g_test_run();
}
