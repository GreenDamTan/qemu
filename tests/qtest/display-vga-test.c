/*
 * QTest testcase for vga cards
 *
 * Copyright (c) 2014 Red Hat, Inc
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "libqtest.h"

static void test_fixed_edid(void)
{
    QTestState *qts = qtest_init("-machine pc -vga none -device VGA,addr=4,"
                                "fixed-edid=on,"
                                "xres=3840,yres=2160,refresh_rate=60000,"
                                "width-mm=598,height-mm=336");
    uint8_t edid[128];
    uint8_t *dtd = edid + 54;
    uint8_t sum = 0;

    /* Map the standard VGA MMIO window (BAR 2) on 00:04.0. */
    qtest_outl(qts, 0xcf8, 0x80002018);
    qtest_outl(qts, 0xcfc, 0xe0000000);
    qtest_outl(qts, 0xcf8, 0x80002004);
    qtest_outw(qts, 0xcfc, 2);
    qtest_memread(qts, 0xe0000000, edid, sizeof(edid));
    for (size_t i = 0; i < sizeof(edid); i++) {
        sum += edid[i];
    }
    g_assert_cmpuint(sum, ==, 0);
    g_assert_cmpuint(dtd[0] + (dtd[1] << 8), ==, 53448);
    g_assert_cmpuint(dtd[2] + ((dtd[4] >> 4) << 8), ==, 3840);
    g_assert_cmpuint(dtd[5] + ((dtd[7] >> 4) << 8), ==, 2160);
    g_assert_cmpuint(dtd[12] + ((dtd[14] >> 4) << 8), ==, 598);
    g_assert_cmpuint(dtd[13] + ((dtd[14] & 15) << 8), ==, 336);
    qtest_quit(qts);
}

static void pci_multihead(void)
{
    QTestState *qts;

    qts = qtest_init("-vga none -device VGA -device secondary-vga");
    qtest_quit(qts);
}

static void test_vga(gconstpointer data)
{
    QTestState *qts;

    qts = qtest_initf("-vga none -device %s", (const char *)data);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    static const char *devices[] = {
        "cirrus-vga",
        "VGA",
        "secondary-vga",
        "virtio-gpu-pci",
        "virtio-vga"
    };

    g_test_init(&argc, &argv, NULL);

    for (int i = 0; i < ARRAY_SIZE(devices); i++) {
        if (qtest_has_device(devices[i])) {
            char *testpath = g_strdup_printf("/display/pci/%s", devices[i]);
            qtest_add_data_func(testpath, devices[i], test_vga);
            g_free(testpath);
        }
    }

    if (qtest_has_machine("pc") && qtest_has_device("VGA")) {
        qtest_add_func("/display/pci/fixed-edid", test_fixed_edid);
    }
    if (qtest_has_device("secondary-vga")) {
        qtest_add_func("/display/pci/multihead", pci_multihead);
    }

    return g_test_run();
}
