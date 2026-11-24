/*
 * QTest testcase for SDHCI controllers
 *
 * Written by Philippe Mathieu-Daudé <f4bug@amsat.org>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/registerfields.h"
#include "libqtest.h"
#include "qemu/module.h"
#include "libqos/pci-pc.h"
#include "hw/pci/pci.h"
#include "libqos/qgraph.h"
#include "libqos/sdhci.h"

#define SDHC_CAPAB                      0x40
FIELD(SDHC_CAPAB, BASECLKFREQ,               8, 8); /* since v2 */
FIELD(SDHC_CAPAB, SDMA,                     22, 1);
FIELD(SDHC_CAPAB, SDR,                      32, 3); /* since v3 */
FIELD(SDHC_CAPAB, DRIVER,                   36, 3); /* since v3 */
#define SDHC_HCVER                      0xFE

static void check_specs_version(QSDHCI *s, uint8_t version)
{
    uint32_t v;

    v = s->readw(s, SDHC_HCVER);
    v &= 0xff;
    v += 1;
    g_assert_cmpuint(v, ==, version);
}

static void check_capab_capareg(QSDHCI *s, uint64_t expec_capab)
{
    uint64_t capab;

    capab = s->readq(s, SDHC_CAPAB);
    g_assert_cmphex(capab, ==, expec_capab);
}

static void check_capab_readonly(QSDHCI *s)
{
    const uint64_t vrand = 0x123456789abcdef;
    uint64_t capab0, capab1;

    capab0 = s->readq(s, SDHC_CAPAB);
    g_assert_cmpuint(capab0, !=, vrand);

    s->writeq(s, SDHC_CAPAB, vrand);
    capab1 = s->readq(s, SDHC_CAPAB);
    g_assert_cmpuint(capab1, !=, vrand);
    g_assert_cmpuint(capab1, ==, capab0);
}

static void check_capab_baseclock(QSDHCI *s, uint8_t expec_freq)
{
    uint64_t capab, capab_freq;

    if (!expec_freq) {
        return;
    }
    capab = s->readq(s, SDHC_CAPAB);
    capab_freq = FIELD_EX64(capab, SDHC_CAPAB, BASECLKFREQ);
    g_assert_cmpuint(capab_freq, ==, expec_freq);
}

static void check_capab_sdma(QSDHCI *s, bool supported)
{
    uint64_t capab, capab_sdma;

    capab = s->readq(s, SDHC_CAPAB);
    capab_sdma = FIELD_EX64(capab, SDHC_CAPAB, SDMA);
    g_assert_cmpuint(capab_sdma, ==, supported);
}

static void check_capab_v3(QSDHCI *s, uint8_t version)
{
    uint64_t capab, capab_v3;

    if (version < 3) {
        /* before v3 those fields are RESERVED */
        capab = s->readq(s, SDHC_CAPAB);
        capab_v3 = FIELD_EX64(capab, SDHC_CAPAB, SDR);
        g_assert_cmpuint(capab_v3, ==, 0);
        capab_v3 = FIELD_EX64(capab, SDHC_CAPAB, DRIVER);
        g_assert_cmpuint(capab_v3, ==, 0);
    }
}

static void test_registers(void *obj, void *data, QGuestAllocator *alloc)
{
    QSDHCI *s = obj;

    check_specs_version(s, s->props.version);
    check_capab_capareg(s, s->props.capab.reg);
    check_capab_readonly(s);
    check_capab_v3(s, s->props.version);
    check_capab_sdma(s, s->props.capab.sdma);
    check_capab_baseclock(s, s->props.baseclock);
}

static void test_pci_migrate(void *obj, void *data, QGuestAllocator *alloc)
{
    QSDHCI_PCI *src = obj;
    QPCIDevice *pdev = &src->dev;
    QTestState *from = pdev->bus->qts;
    g_autofree char *tmpdir = g_dir_make_tmp("sdhci-test-XXXXXX", NULL);
    g_autofree char *path = g_strdup_printf("%s/migrate", tmpdir);
    g_autofree char *uri = g_strdup_printf("unix:%s", path);
    g_autoptr(GString) cmdline = g_string_new(qos_get_current_command_line());
    uint32_t bar = qpci_config_readl(pdev, PCI_BASE_ADDRESS_0);
    uint16_t command = qpci_config_readw(pdev, PCI_COMMAND);
    QTestState *to;
    QGuestAllocator *dest_alloc;
    QSDHCI_PCI *dest_sdhci;
    QPCIDevice *dest;

    g_assert_nonnull(tmpdir);
    g_assert_cmphex(bar, !=, 0);
    qpci_config_writeb(pdev, PCI_CACHE_LINE_SIZE, 0x10);
    qpci_io_writeb(pdev, src->mem_bar, 0x28, 0x02);
    g_assert_cmphex(qpci_io_readb(pdev, src->mem_bar, 0x28), ==, 0x02);

    g_string_append_printf(cmdline, " -incoming %s", uri);
    to = qtest_init(cmdline->str);
    dest_sdhci = qos_allocate_objects(to, &dest_alloc);
    dest = &dest_sdhci->dev;
    /* Seed different PCI state so graph setup cannot hide a migration bug. */
    qpci_config_writew(dest, PCI_COMMAND, 0);
    qpci_config_writel(dest, PCI_BASE_ADDRESS_0, 0);
    qpci_config_writeb(dest, PCI_CACHE_LINE_SIZE, 0);
    qtest_qmp_assert_success(from,
        "{'execute':'migrate','arguments':{'uri':%s}}", uri);
    qtest_qmp_eventwait(from, "STOP");
    qtest_qmp_eventwait(to, "RESUME");

    /* Do not enable or remap the destination: migration must restore both. */
    g_assert_cmphex(qpci_config_readl(dest, PCI_BASE_ADDRESS_0), ==, bar);
    g_assert_cmphex(qpci_config_readw(dest, PCI_COMMAND), ==, command);
    g_assert_cmphex(qpci_config_readb(dest, PCI_CACHE_LINE_SIZE), ==, 0x10);
    g_assert_cmphex(qpci_io_readb(dest, src->mem_bar, 0x28), ==, 0x02);
    g_assert_cmphex(qpci_io_readw(dest, src->mem_bar, SDHC_HCVER), ==,
                   src->sdhci.readw(&src->sdhci, SDHC_HCVER));

    qtest_quit(to);
    g_unlink(path);
    g_rmdir(tmpdir);
}

static void register_sdhci_test(void)
{
    qos_add_test("registers", "sdhci", test_registers, NULL);
    qos_add_test("migrate", "sdhci-pci", test_pci_migrate, NULL);
}

libqos_init(register_sdhci_test);
