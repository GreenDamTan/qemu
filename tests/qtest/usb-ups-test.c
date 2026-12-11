/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

static void set_state(QTestState *qts, const char *state, bool accepted)
{
    QDict *response = qtest_qmp(qts,
        "{'execute': 'qom-set', 'arguments': {"
        "'path': '/machine/peripheral/ups0', 'property': 'state', "
        "'value': %s}}", state);

    g_assert_true(qdict_haskey(response, accepted ? "return" : "error"));
    qobject_unref(response);
}

static void check_state(QTestState *qts, const char *expected, bool attached)
{
    QDict *response;

    response = qtest_qmp(qts,
        "{'execute': 'qom-get', 'arguments': {"
        "'path': '/machine/peripheral/ups0', 'property': 'state'}}");
    g_assert_cmpstr(qdict_get_str(response, "return"), ==, expected);
    qobject_unref(response);

    response = qtest_qmp(qts,
        "{'execute': 'qom-get', 'arguments': {"
        "'path': '/machine/peripheral/ups0', 'property': 'attached'}}");
    g_assert_true(qdict_haskey(response, "return"));
    g_assert_cmpint(qdict_get_bool(response, "return"), ==, attached);
    qobject_unref(response);
}

static void test_ups(void)
{
    QTestState *qts = qtest_init("-M q35 -nodefaults "
                                "-device qemu-xhci,id=ups-xhci,p2=1,p3=0 "
                                "-device usb-hid-ups,id=ups0,bus=ups-xhci.0,"
                                "port=1,state=0:1:0:80:20:1900:20");

    check_state(qts, "0:1:0:80:20:1900:20", false);
    set_state(qts, "1:1:0:80:20:1900:20", true);
    check_state(qts, "1:1:0:80:20:1900:20", true);
    set_state(qts, "1:0:0:15:40:600:20", true);
    check_state(qts, "1:0:0:15:40:600:20", true);
    set_state(qts, "0:0:1:10:40:600:20", false);
    check_state(qts, "1:0:0:15:40:600:20", true);
    set_state(qts, "0:1:1:15:40:600:20", true);
    check_state(qts, "0:1:1:15:40:600:20", false);
    set_state(qts, "1:1:1:15:40:600:20", true);
    check_state(qts, "1:1:1:15:40:600:20", true);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    if (qtest_has_machine("q35") && qtest_has_device("usb-hid-ups") &&
        qtest_has_device("qemu-xhci")) {
        qtest_add_func("/usb-ups/connection-state", test_ups);
    }
    return g_test_run();
}
