/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define BAT_STATUS 0x560
#define BAT_REMAINING 0x56c
#define EC_DATA 0x62
#define EC_COMMAND 0x66
#define EC_SMB_BASE 0x10

static void set_state(QTestState *qts, const char *state)
{
    qtest_qmp_assert_success(qts,
                             "{'execute': 'qom-set', 'arguments': {"
                             "'path': '/machine/peripheral/battery0', "
                             "'property': 'state', 'value': %s}}", state);
}

static void test_acpi(gconstpointer data)
{
    const char *machine = data;
    QTestState *qts = qtest_initf("-M %s -nodefaults -device "
                                 "isa-acpi-battery,id=battery0,"
                                 "state=0:60000:58000:39000:0:0:11400",
                                 machine);
    QDict *failure;

    g_assert_cmpuint(qtest_inl(qts, BAT_STATUS), ==, 0x0f);
    set_state(qts, "1:60000:58000:39000:1:5000:11400");
    g_assert_cmpuint(qtest_inl(qts, BAT_STATUS), ==, 0x1f);
    g_assert_cmpuint(qtest_inl(qts, BAT_REMAINING), ==, 39000);
    failure = qtest_qmp_assert_failure_ref(qts,
        "{'execute': 'qom-set', 'arguments': {"
        "'path': '/machine/peripheral/battery0', 'property': 'state', "
        "'value': '1:60000:58000:60000:1:5000:11400'}}");
    qobject_unref(failure);
    g_assert_cmpuint(qtest_inl(qts, BAT_REMAINING), ==, 39000);
    set_state(qts, "0:60000:58000:34000:1:5000:11400");
    g_assert_cmpuint(qtest_inl(qts, BAT_STATUS), ==, 0x0f);
    set_state(qts, "1:60000:58000:34000:1:5000:11400");
    g_assert_cmpuint(qtest_inl(qts, BAT_REMAINING), ==, 34000);
    qtest_quit(qts);
}

static void ec_write(QTestState *qts, uint8_t reg, uint8_t val)
{
    qtest_outb(qts, EC_COMMAND, 0x81);
    qtest_outb(qts, EC_DATA, EC_SMB_BASE + reg);
    qtest_outb(qts, EC_DATA, val);
}

static uint8_t ec_read(QTestState *qts, uint8_t reg)
{
    qtest_outb(qts, EC_COMMAND, 0x80);
    qtest_outb(qts, EC_DATA, EC_SMB_BASE + reg);
    return qtest_inb(qts, EC_DATA);
}

static void sbs_read_word(QTestState *qts, uint8_t addr, uint8_t cmd,
                          uint8_t expected_status, uint16_t expected_word)
{
    ec_write(qts, 2, addr << 1);
    ec_write(qts, 3, cmd);
    ec_write(qts, 0, 0x09); /* SMBus read word */
    g_assert_cmpuint(qtest_inb(qts, EC_COMMAND) & 0x20, ==, 0x20);
    qtest_outb(qts, EC_COMMAND, 0x84); /* EC query */
    g_assert_cmpuint(qtest_inb(qts, EC_DATA), ==, 0x80);
    g_assert_cmpuint(ec_read(qts, 1) & ~0x40, ==, expected_status);
    if (expected_status == 0x80) {
        uint16_t word = ec_read(qts, 4);

        word |= (uint16_t)ec_read(qts, 5) << 8;
        g_assert_cmpuint(word, ==, expected_word);
    }
}

static void test_sbs(gconstpointer data)
{
    const char *machine = data;
    QTestState *qts = qtest_initf("-M %s -nodefaults -device "
                                 "isa-acpi-battery,id=battery0,interface=sbs,"
                                 "serial=988,state=0:60000:58000:39000:0:0:10000",
                                 machine);

    sbs_read_word(qts, 0x0a, 0x01, 0x80, 0);
    sbs_read_word(qts, 0x0b, 0x0f, 0x90, 0);
    set_state(qts, "1:60000:58000:39000:1:5000:10000");
    g_assert_cmpuint(ec_read(qts, 1) & 0x40, ==, 0x40);
    sbs_read_word(qts, 0x0a, 0x01, 0x80, 1);
    sbs_read_word(qts, 0x0b, 0x0f, 0x80, 3900);
    sbs_read_word(qts, 0x0b, 0x1c, 0x80, 988);
    set_state(qts, "1:62000:60000:33000:2:4000:10000");
    sbs_read_word(qts, 0x0b, 0x18, 0x80, 6200);
    sbs_read_word(qts, 0x0b, 0x10, 0x80, 6000);
    sbs_read_word(qts, 0x0b, 0x0f, 0x80, 3300);
    set_state(qts, "0:62000:60000:33000:2:4000:10000");
    sbs_read_word(qts, 0x0a, 0x01, 0x80, 0);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    if (qtest_has_machine("q35")) {
        qtest_add_data_func("/acpi-battery/q35/acpi", "q35", test_acpi);
        qtest_add_data_func("/acpi-battery/q35/sbs", "q35", test_sbs);
    }
    if (qtest_has_machine("pc")) {
        qtest_add_data_func("/acpi-battery/pc/acpi", "pc", test_acpi);
        qtest_add_data_func("/acpi-battery/pc/sbs", "pc", test_sbs);
    }
    return g_test_run();
}
