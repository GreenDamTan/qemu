/*
 * QTest for the root-bus power domain of usb4-tunnel-bridge on i440FX:
 * the Thunderbolt 3 tree leaves (surprise removal, controller power-off
 * after R32) and comes back, with ACPI PCI hot-plug or the restore
 * fallback (docs/ARCHITECTURE.md 4.4a)
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. Timing of the Assist
 * power-off from docs/ICM-PROTOCOL.md 13.4 (P14s with the ORICO:
 * registers all-ones about 11 s after the departure, removal 15.4 s).
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/fw_cfg.h"
#include "qobject/qdict.h"

#define RP_DEVFN        ((6 << 3) | 0)      /* root bridge tbrp at 00:06.0 */
#define RP_PATH         "/machine/peripheral/tbrp"
#define NHI_BAR         0xe0000000u
#define FW_STS          0x39944
#define FW_STS_VAL      0x800001a1u

/* PIIX4 ACPI: GPE0 status and PCI hot-plug registers (acpi_pci_hotplug.rst) */
#define GPE0_STS        0xafe0
#define GPE_PCI_HP      0x02
#define PCIHP_UP        0xae00
#define PCIHP_DOWN      0xae04
#define PCIHP_EJ        0xae08
#define PCIHP_RMV       0xae0c
#define PCIHP_SEL       0xae10
#define SLOT_BIT        (1u << 6)

#define SEC(n)          ((int64_t)((n) * 1e9))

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

/*
 * The captured topology on i440FX as scripts/run-win98.sh builds it
 * (BIOS=OFF_OFF, ROOT_ADDR=6): root bridge 00:06.0, switch upstream
 * port, NHI downstream port, tunnel bridge, xHCI downstream port.
 */
/* As start(), with @dev_opts for the device router d0 (NULL: none). */
static QTestState *start_dev(const char *root_opts, const char *host_opts,
                             const char *dev_opts)
{
    g_autofree char *dev = dev_opts ?
        g_strdup_printf("-device usb4-device,id=d0,bus=u4.0,port=1,"
                        "dialect=tb3,%s", dev_opts) : g_strdup("");

    return qtest_initf(
        "-machine pc "
        "-global PIIX4_PM.acpi-pci-hotplug-with-bridge-support=off "
        "-drive if=none,id=disk0,file=null-co://,format=raw "
        "-drive if=none,id=disk1,file=null-co://,format=raw "
        "-device usb4-tunnel-bridge,id=tbrp,bus=pci.0,addr=0x6,"
        "chassis_nr=1,msi=off%s "
        "-device usb4-tb3-pci-bridge,id=tbusp,bus=tbrp,addr=0x1,"
        "chassis_nr=2,shpc=off,msi=off "
        "-device usb4-tb3-pci-bridge,id=tbd0,bus=tbusp,addr=0x0,"
        "chassis_nr=3,shpc=off,msi=off "
        "-device usb4-tb3-tunnel-bridge,id=tb0,bus=tbusp,addr=0x1,"
        "chassis_nr=4,shpc-autoenable=on,msi=off "
        "-device usb4-tb3-pci-bridge,id=tbd2,bus=tbusp,addr=0x2,"
        "chassis_nr=5,shpc=off,msi=off "
        "-device usb4-host,id=u4,bus=tbd0,addr=0x0,tunnel-port=tb0,"
        "msi=off,msix=off,profile=tb3-alpine-ridge%s %s",
        root_opts, host_opts, dev);
}

static QTestState *start(const char *root_opts, const char *host_opts,
                         bool dev)
{
    return start_dev(root_opts, host_opts, dev ? "drive=disk0" : NULL);
}

/*
 * What firmware does at POST: buses 1 (switch upstream port), 2-5
 * below it, the NHI at 3:0.0 with BAR0 at NHI_BAR, memory decode.
 */
static void configure(QTestState *qts)
{
    const uint32_t win = 0xe0f0e000;    /* 0xe0000000-0xe0ffffff */

    cfg_wr(qts, 0, RP_DEVFN, 0x18, 0x00050100);
    cfg_wr(qts, 0, RP_DEVFN, 0x20, win);
    cfg_wr(qts, 0, RP_DEVFN, 0x04, 0x6);
    cfg_wr(qts, 1, 0x08, 0x18, 0x00050201);
    cfg_wr(qts, 1, 0x08, 0x20, win);
    cfg_wr(qts, 1, 0x08, 0x04, 0x6);
    cfg_wr(qts, 2, 0, 0x18, 0x00030302);
    cfg_wr(qts, 2, 0, 0x20, win);
    cfg_wr(qts, 2, 0, 0x04, 0x6);
    g_assert_cmphex(cfg_rd(qts, 3, 0, 0), ==, 0x15bf8086);
    cfg_wr(qts, 3, 0, 0x10, NHI_BAR);
    cfg_wr(qts, 3, 0, 0x04, 0x6);
    g_assert_cmphex(qtest_readl(qts, NHI_BAR + FW_STS), ==, FW_STS_VAL);
}

static bool root_visible(QTestState *qts)
{
    uint32_t id = cfg_rd(qts, 0, RP_DEVFN, 0);

    g_assert(id == 0x00011b36 || id == 0xffffffff);
    return id == 0x00011b36;
}

static bool nhi_alive(QTestState *qts)
{
    uint32_t v = qtest_readl(qts, NHI_BAR + FW_STS);

    g_assert(v == FW_STS_VAL || v == 0xffffffff);
    return v == FW_STS_VAL;
}

static void set_present(QTestState *qts, bool on)
{
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'present', "
                             "'value': %i}}", RP_PATH, on);
}

/* GPE0 PCI hot-plug status, cleared after reading */
static bool gpe_take(QTestState *qts)
{
    bool set = qtest_inb(qts, GPE0_STS) & GPE_PCI_HP;

    qtest_outb(qts, GPE0_STS, GPE_PCI_HP);
    return set;
}

static uint32_t pcihp_rd(QTestState *qts, uint16_t reg)
{
    qtest_outl(qts, PCIHP_SEL, 0);      /* bus 0 */
    return qtest_inl(qts, reg);
}

/* Wait for USB4_TUNNEL_ENDPOINT with the given stage. */
static void wait_stage(QTestState *qts, const char *stage)
{
    for (;;) {
        QDict *ev = qtest_qmp_eventwait_ref(qts, "USB4_TUNNEL_ENDPOINT");
        QDict *data = qdict_get_qdict(ev, "data");
        bool match = !strcmp(qdict_get_str(data, "stage"), stage);

        qobject_unref(ev);
        if (match) {
            return;
        }
    }
}

/*
 * Surprise removal (qom-set present false): the gate closes in the same
 * QMP command, before the clock moves or a bottom half runs: the NHI's
 * BAR and config space read all-ones. The root bridge (the PCH root
 * port's stand-in) stays.
 */
static void test_surprise_gate(void)
{
    QTestState *qts = start(",root-hotplug=acpi", "", true);

    configure(qts);
    /* the slot is hot-pluggable in the ACPI description (RMV bit) */
    g_assert_cmphex(pcihp_rd(qts, PCIHP_RMV) & SLOT_BIT, ==, SLOT_BIT);
    gpe_take(qts);

    set_present(qts, false);
    g_assert_false(nhi_alive(qts));
    g_assert_cmphex(cfg_rd(qts, 3, 0, 0), ==, 0xffffffff);
    g_assert_cmphex(cfg_rd(qts, 1, 0x08, 0), ==, 0xffffffff);
    g_assert_true(root_visible(qts));
    /* writes are dropped: the BAR cannot be re-enabled */
    cfg_wr(qts, 3, 0, 0x04, 0x6);
    g_assert_false(nhi_alive(qts));
    qtest_quit(qts);
}

/*
 * The ACPI side: a notification on slot 6 (a Bus Check in the AML) from
 * the bottom half (GPE status, PCIU bit) after the tree was reset; then
 * a fresh arrival with its own notification, everything below the root
 * bridge from reset (bus numbers 0, BAR 0).
 */
static void test_acpi_event_and_arrival(void)
{
    QTestState *qts = start(",root-hotplug=acpi", "", true);

    configure(qts);
    gpe_take(qts);
    set_present(qts, false);
    wait_stage(qts, "root-quiesced");
    wait_stage(qts, "root-removal-notified");
    g_assert_true(gpe_take(qts));
    g_assert_cmphex(pcihp_rd(qts, PCIHP_UP) & SLOT_BIT, ==, SLOT_BIT);
    g_assert_cmphex(pcihp_rd(qts, PCIHP_DOWN) & SLOT_BIT, ==, 0);
    g_assert_true(root_visible(qts));
    g_assert_cmphex(cfg_rd(qts, 1, 0x08, 0), ==, 0xffffffff);

    /* nothing more while it is away */
    qtest_clock_step(qts, SEC(30));
    g_assert_false(gpe_take(qts));

    set_present(qts, true);
    wait_stage(qts, "root-arrived");
    wait_stage(qts, "root-arrival-notified");
    g_assert_true(gpe_take(qts));
    g_assert_true(root_visible(qts));
    /* fresh below the root bridge, which keeps its buses (a root port) */
    g_assert_cmphex(cfg_rd(qts, 0, RP_DEVFN, 0x18), ==, 0x00050100);
    g_assert_cmphex(cfg_rd(qts, 1, 0x08, 0), ==, 0x15c08086);
    g_assert_cmphex(cfg_rd(qts, 1, 0x08, 0x18), ==, 0);
    g_assert_cmphex(cfg_rd(qts, 1, 0x08, 0x04) & 0x7, ==, 0);
    configure(qts);
    g_assert_true(nhi_alive(qts));
    qtest_quit(qts);
}

/*
 * root-hotplug=restore: no ACPI event; the root bridge stays (a PCH
 * root port does), the tree below reads all-ones, and on its return the
 * configuration it had is written back, so the guest's driver finds the
 * NHI where it was.
 */
static void test_restore(void)
{
    QTestState *qts = start(",root-hotplug=restore", "", true);

    configure(qts);
    gpe_take(qts);
    g_assert_cmphex(pcihp_rd(qts, PCIHP_RMV) & SLOT_BIT, ==, 0);

    set_present(qts, false);
    g_assert_false(nhi_alive(qts));
    g_assert_true(root_visible(qts));
    wait_stage(qts, "root-quiesced");

    set_present(qts, true);
    wait_stage(qts, "root-arrived");
    g_assert_false(gpe_take(qts));
    g_assert_cmphex(cfg_rd(qts, 1, 0x08, 0x18), ==, 0x00050201);
    g_assert_cmphex(cfg_rd(qts, 2, 0, 0x18), ==, 0x00030302);
    g_assert_cmphex(cfg_rd(qts, 3, 0, 0x10) & ~0xfu, ==, NHI_BAR);
    g_assert_cmphex(cfg_rd(qts, 3, 0, 0x04) & 0x7, ==, 0x6);
    g_assert_true(nhi_alive(qts));
    qtest_quit(qts);
}

/* root-hotplug=none (default): gate only, from reset on return. */
static void test_none(void)
{
    QTestState *qts = start("", "", true);

    configure(qts);
    gpe_take(qts);
    set_present(qts, false);
    g_assert_false(nhi_alive(qts));
    g_assert_true(root_visible(qts));
    set_present(qts, true);
    wait_stage(qts, "root-arrived");
    g_assert_false(gpe_take(qts));
    g_assert_cmphex(cfg_rd(qts, 1, 0x08, 0x18), ==, 0);
    qtest_quit(qts);
}

/*
 * R32 with BIOS Assist (ICM-PROTOCOL.md 13.4): the last device leaves;
 * the controller powers off power-off-delay-ms later (registers
 * all-ones, the root port still there) and the platform removes it
 * removal-notify-ms after that (15.4 s in all on the P14s). A plug
 * powers it up as a fresh arrival.
 */
static void test_r32_timing(void)
{
    QTestState *qts = start(",root-hotplug=acpi",
                            ",bios-assist=on,power-off-delay-ms=11000",
                            true);

    configure(qts);
    gpe_take(qts);
    qtest_qmp_device_del_send(qts, "d0");
    qtest_clock_step(qts, SEC(10.9));
    g_assert_true(nhi_alive(qts));
    qtest_clock_step(qts, SEC(0.2));
    g_assert_false(nhi_alive(qts));
    g_assert_true(root_visible(qts));
    qtest_clock_step(qts, SEC(4.2));       /* 15.3 s */
    g_assert_true(root_visible(qts));
    g_assert_false(gpe_take(qts));
    qtest_clock_step(qts, SEC(0.2));       /* 15.5 s */
    g_assert_true(gpe_take(qts));
    g_assert_cmphex(pcihp_rd(qts, PCIHP_UP) & SLOT_BIT, ==, SLOT_BIT);

    /* re-plug: powered up, the tree arrives fresh */
    qtest_qmp_device_add(qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'tb3', "
                         "'drive': 'disk0'}");
    qtest_clock_step(qts, SEC(0.01));
    g_assert_true(root_visible(qts));
    g_assert_true(gpe_take(qts));
    g_assert_cmphex(cfg_rd(qts, 1, 0x08, 0x18), ==, 0);
    configure(qts);
    qtest_quit(qts);
}

/*
 * Generation check: a plug between the power-off and the removal
 * notification brings the tree back; the stale notification must not
 * remove it afterwards.
 */
static void test_r32_replug_before_removal(void)
{
    QTestState *qts = start(",root-hotplug=acpi,removal-notify-ms=4400",
                            ",bios-assist=on,power-off-delay-ms=11000",
                            true);

    configure(qts);
    qtest_qmp_device_del_send(qts, "d0");
    qtest_clock_step(qts, SEC(12));
    g_assert_false(nhi_alive(qts));
    qtest_qmp_device_add(qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'tb3', "
                         "'drive': 'disk0'}");
    qtest_clock_step(qts, SEC(0.01));
    gpe_take(qts);
    qtest_clock_step(qts, SEC(10));
    g_assert_true(root_visible(qts));
    g_assert_false(gpe_take(qts));
    configure(qts);
    qtest_quit(qts);
}

/*
 * The guest ejects the slot (_EJ0 writes B0EJ): the tree leaves without
 * being unrealized, the slot reads empty, and the tree comes back with
 * qom-set present true, the root bridge from reset too.
 */
static void test_guest_eject(void)
{
    QTestState *qts = start(",root-hotplug=acpi", "", true);
    QDict *rsp;

    configure(qts);
    qtest_outl(qts, PCIHP_SEL, 0);
    qtest_outl(qts, PCIHP_EJ, SLOT_BIT);
    g_assert_false(nhi_alive(qts));
    g_assert_false(root_visible(qts));
    rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                    "{'path': %s, 'property': 'present'}}", RP_PATH);
    g_assert_false(qdict_get_bool(rsp, "return"));
    qobject_unref(rsp);
    set_present(qts, true);
    wait_stage(qts, "root-arrival-notified");
    g_assert_true(root_visible(qts));
    g_assert_cmphex(cfg_rd(qts, 0, RP_DEVFN, 0x18), ==, 0);
    configure(qts);
    qtest_quit(qts);
}

/* present is refused on a bridge that is no controller's power domain */
static void test_not_a_domain(void)
{
    QTestState *qts = qtest_init(
        "-machine pc "
        "-device usb4-tunnel-bridge,id=tbrp,bus=pci.0,addr=0x6,"
        "chassis_nr=1,msi=off,root-hotplug=acpi");
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-set', 'arguments': "
                           "{'path': %s, 'property': 'present', "
                           "'value': false}}", RP_PATH);

    g_assert_true(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);
    qtest_quit(qts);
}

/* ---- review fixes ---- */

#define TB0_DEVFN       ((1 << 3) | 0)      /* tunnel bridge tb0 at 2:01.0 */
#define EP_DEVFN        ((1 << 3) | 0)      /* its endpoint at 4:01.0 */
#define NVME_BAR        0xe0100000u
#define TB0_PATH        "/machine/peripheral/tb0"

/*
 * Step the clock until the endpoint behind tb0 answers config, or fail.
 * Real time passes too: an insertion waiting for the previous endpoint
 * to release its drive retries on the realtime clock.
 */
static bool wait_ep(QTestState *qts, bool present)
{
    for (int i = 0; i < 200; i++) {
        uint32_t id = cfg_rd(qts, 4, EP_DEVFN, 0);

        if ((id != 0xffffffff) == present) {
            return true;
        }
        qtest_clock_step(qts, SEC(0.1));
        g_usleep(20 * 1000);
    }
    return false;
}

/*
 * configure(), then tb0 (2:01.0) to bus 4 with a window for the NVMe
 * the pre-boot tunnel put behind it, and the NVMe's BAR0 and Command.
 */
static void configure_tunnel(QTestState *qts)
{
    configure(qts);
    cfg_wr(qts, 2, TB0_DEVFN, 0x18, 0x00040402);
    cfg_wr(qts, 2, TB0_DEVFN, 0x20, 0xe010e010);
    cfg_wr(qts, 2, TB0_DEVFN, 0x04, 0x6);
    g_assert_true(wait_ep(qts, true));
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0), ==, 0x00101b36);
    cfg_wr(qts, 4, EP_DEVFN, 0x10, NVME_BAR);
    cfg_wr(qts, 4, EP_DEVFN, 0x14, 0);
    cfg_wr(qts, 4, EP_DEVFN, 0x04, 0x6);
}

/* SHPC of tb0 (2:01.0): config-space window (dword select at cap+2) */
static uint32_t shpc_rd(QTestState *qts, int reg)
{
    int cap = cfg_rd(qts, 2, TB0_DEVFN, 0x34) & 0xfc;

    while ((cfg_rd(qts, 2, TB0_DEVFN, cap) & 0xff) != 0x0c) {
        cap = (cfg_rd(qts, 2, TB0_DEVFN, cap) >> 8) & 0xfc;
    }
    qtest_outl(qts, 0xcf8, 0x80000000 | (2 << 16) | (TB0_DEVFN << 8) |
               (cap & ~3));
    qtest_outb(qts, 0xcfc + 2, reg / 4);
    return cfg_rd(qts, 2, TB0_DEVFN, cap + 4);
}

static void shpc_wr(QTestState *qts, int reg, uint32_t v)
{
    int cap = cfg_rd(qts, 2, TB0_DEVFN, 0x34) & 0xfc;

    while ((cfg_rd(qts, 2, TB0_DEVFN, cap) & 0xff) != 0x0c) {
        cap = (cfg_rd(qts, 2, TB0_DEVFN, cap) >> 8) & 0xfc;
    }
    qtest_outl(qts, 0xcf8, 0x80000000 | (2 << 16) | (TB0_DEVFN << 8) |
               (cap & ~3));
    qtest_outb(qts, 0xcfc + 2, reg / 4);
    cfg_wr(qts, 2, TB0_DEVFN, cap + 4, v);
}

#define SHPC_CMD        0x14    /* code byte, target byte */
#define SHPC_SLOT0      0x24    /* slot 0 status: state in bits 0-1 */
#define SHPC_DISABLED   0x3
#define SHPC_ENABLED    0x2

/* Force tb0's tunnel (the debug override; a CM's approval in real use). */
static void tb0_tunnel(QTestState *qts, const char *state)
{
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'tunnel', "
                             "'value': %s}}", TB0_PATH, state);
}

/*
 * Review P1 #1: with root-hotplug=restore and a pre-boot tunnel, the
 * departure resets the tree and removes the tunnelled NVMe. After the
 * arrival the controller starts as after a power-up (no pre-boot), so
 * the NVMe comes back only when the tunnel is up again, as a new
 * object. It must get the configuration the old one had (keyed by
 * position and model) before the guest reaches it, not come up
 * unconfigured. Once that endpoint leaves again, the record is spent:
 * the next one starts from reset.
 */
static void test_restore_replaced_endpoint(void)
{
    QTestState *qts = start(",root-hotplug=restore", ",preboot=on", true);

    configure_tunnel(qts);
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0x10) & ~0xfu, ==, NVME_BAR);

    set_present(qts, false);
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0), ==, 0xffffffff);
    wait_stage(qts, "root-quiesced");
    set_present(qts, true);
    wait_stage(qts, "root-arrived");
    g_assert_cmphex(cfg_rd(qts, 2, TB0_DEVFN, 0x18), ==, 0x00040402);
    tb0_tunnel(qts, "up");
    g_assert_true(wait_ep(qts, true));
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0x10), ==, NVME_BAR | 0x4);
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0x04) & 0x7, ==, 0x6);
    /* NVMe CAP readable at the restored BAR */
    g_assert_cmphex(qtest_readl(qts, NVME_BAR), !=, 0xffffffff);

    /* the next replacement in that slot starts from reset */
    tb0_tunnel(qts, "surprise");
    g_assert_true(wait_ep(qts, false));
    tb0_tunnel(qts, "up");
    g_assert_true(wait_ep(qts, true));
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0x10), ==, 0x4);
    qtest_quit(qts);
}

/*
 * Review P1 #2: the guest disabled tb0's SHPC slot (the NVMe goes away
 * and the slot is claimed). A present cycle in restore mode must bring
 * the slot back Disabled and keep the NVMe unreachable, with
 * shpc-autoenable not re-armed, until the guest enables the slot.
 */
static void test_restore_shpc_state(void)
{
    QTestState *qts = start(",root-hotplug=restore", ",preboot=on", true);

    configure_tunnel(qts);
    /* Set Slot State command: Disabled (code 0x3 << 0 in the state field) */
    shpc_wr(qts, SHPC_CMD, (1 << 8) | SHPC_DISABLED);
    qtest_clock_step(qts, SEC(1));
    g_assert_true(wait_ep(qts, false));
    g_assert_cmphex(shpc_rd(qts, SHPC_SLOT0) & 0x3, ==, SHPC_DISABLED);

    set_present(qts, false);
    wait_stage(qts, "root-quiesced");
    set_present(qts, true);
    wait_stage(qts, "root-arrived");
    /* a new endpoint arrives in the disabled, claimed slot */
    tb0_tunnel(qts, "up");
    qtest_clock_step(qts, SEC(5));
    g_assert_cmphex(shpc_rd(qts, SHPC_SLOT0) & 0x3, ==, SHPC_DISABLED);
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0), ==, 0xffffffff);

    /* the guest enables it: the NVMe is reachable again */
    shpc_wr(qts, SHPC_CMD, (1 << 8) | SHPC_ENABLED);
    g_assert_true(wait_ep(qts, true));
    qtest_quit(qts);
}

/*
 * Review P2 #3: an eject while the tree is already down (after the
 * Assist power-off, before the removal notification; or after present
 * off) empties the slot and cancels the pending notification.
 */
static void test_eject_while_down(void)
{
    QTestState *qts = start(",root-hotplug=acpi",
                            ",bios-assist=on,power-off-delay-ms=11000",
                            true);

    configure(qts);
    qtest_qmp_device_del_send(qts, "d0");
    qtest_clock_step(qts, SEC(12));         /* powered off, not notified */
    g_assert_false(nhi_alive(qts));
    g_assert_true(root_visible(qts));
    gpe_take(qts);
    qtest_outl(qts, PCIHP_SEL, 0);
    qtest_outl(qts, PCIHP_EJ, SLOT_BIT);
    g_assert_false(root_visible(qts));
    qtest_clock_step(qts, SEC(10));         /* past the notification */
    g_assert_false(gpe_take(qts));
    g_assert_false(root_visible(qts));
    qtest_quit(qts);

    /* present off first (notified), then the guest's eject */
    qts = start(",root-hotplug=acpi", "", true);
    configure(qts);
    set_present(qts, false);
    wait_stage(qts, "root-removal-notified");
    g_assert_true(root_visible(qts));
    qtest_outl(qts, PCIHP_SEL, 0);
    qtest_outl(qts, PCIHP_EJ, SLOT_BIT);
    g_assert_false(root_visible(qts));
    set_present(qts, true);
    wait_stage(qts, "root-arrived");
    g_assert_true(root_visible(qts));
    g_assert_cmphex(cfg_rd(qts, 0, RP_DEVFN, 0x18), ==, 0);
    qtest_quit(qts);
}

/* ---- DSDT (review P2 #4) ---- */

/* The DSDT from fw_cfg "etc/acpi/tables" (all tables, as built). */
static unsigned dsm_count_in(QTestState *qts)
{
    QFWCFG *fw = pc_fw_cfg_init(qts);
    size_t len = qfw_cfg_get_file(fw, "etc/acpi/tables", NULL, 0);
    g_autofree uint8_t *buf = g_malloc0(len);
    unsigned n = 0;

    g_assert_cmpuint(len, >, 0);
    qfw_cfg_get_file(fw, "etc/acpi/tables", buf, len);
    for (size_t i = 0; i + 4 <= len; i++) {
        /* a _DSM method declaration: MethodOp (0x14), PkgLength, "_DSM" */
        if (!memcmp(buf + i, "_DSM", 4) && i >= 3 &&
            (buf[i - 2] == 0x14 || buf[i - 3] == 0x14)) {
            n++;
        }
    }
    pc_fw_cfg_uninit(fw);
    qtest_quit(qts);
    return n;
}

static unsigned dsm_count(const char *root_opts)
{
    return dsm_count_in(start(root_opts, "", false));
}

/*
 * The root bridge as function 1 of slot 6, next to a multifunction
 * device at 6.0, with acpi-index: only function 0 takes part in the
 * hot-plug description.
 */
static unsigned dsm_count_fn1(const char *root_opts)
{
    return dsm_count_in(qtest_initf(
        "-machine pc "
        "-global PIIX4_PM.acpi-pci-hotplug-with-bridge-support=off "
        "-device pci-testdev,bus=pci.0,addr=0x6.0,multifunction=on "
        "-device usb4-tunnel-bridge,id=tbrp,bus=pci.0,addr=0x6.1,"
        "chassis_nr=1,msi=off,acpi-index=7%s", root_opts));
}

/*
 * A slot owner with acpi-index: its hot-plug description already has a
 * _DSM; the static path must not add a second one to the same device.
 */
static void test_acpi_index_single_dsm(void)
{
    unsigned plain = dsm_count(",root-hotplug=acpi");
    unsigned indexed = dsm_count(",root-hotplug=acpi,acpi-index=7");

    g_assert_cmpuint(plain, >, 0);
    g_assert_cmpuint(indexed, ==, plain);
    /* not a slot owner: the static _DSM is still emitted */
    g_assert_cmpuint(dsm_count(",acpi-index=7"), ==, dsm_count("") + 1);
}

/*
 * Review N1: the endpoint from before the departure is still there
 * (its removal held) when the tree comes back and the tunnel is up
 * again. It must not consume the record; the replacement inserted once
 * the held removal completes gets the old BAR and Command.
 */
static void test_restore_held_departure(void)
{
    QTestState *qts = start(",root-hotplug=restore", ",preboot=on", true);
    QDict *rsp;

    configure_tunnel(qts);
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'x-hold-deferred', "
                             "'value': true}}", TB0_PATH);
    set_present(qts, false);
    wait_stage(qts, "root-quiesced");
    set_present(qts, true);
    wait_stage(qts, "root-arrived");
    tb0_tunnel(qts, "up");
    qtest_clock_step(qts, SEC(1));
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'x-hold-deferred', "
                             "'value': false}}", TB0_PATH);
    g_assert_true(wait_ep(qts, true));
    rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                    "{'path': %s, 'property': 'endpoint'}}", TB0_PATH);
    g_assert_true(g_str_has_prefix(qdict_get_str(rsp, "return"), "live"));
    g_assert_null(strstr(qdict_get_str(rsp, "return"), "gen=1 "));
    qobject_unref(rsp);
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0x10), ==, NVME_BAR | 0x4);
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0x04) & 0x7, ==, 0x6);
    qtest_quit(qts);
}

/*
 * Review N2: while the tree is away, a different device router (another
 * disk) takes the port. Its NVMe must start from reset, not inherit the
 * departed disk's configuration.
 */
static void test_restore_other_device(void)
{
    QTestState *qts = start(",root-hotplug=restore", ",preboot=on", true);

    configure_tunnel(qts);
    set_present(qts, false);
    wait_stage(qts, "root-quiesced");
    qtest_qmp_device_del(qts, "d0");
    qtest_qmp_device_add(qts, "usb4-device", "d1",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'tb3', "
                         "'drive': 'disk1', 'serial': 'OTHER-DISK'}");
    set_present(qts, true);
    wait_stage(qts, "root-arrived");
    /* the controller's own functions are back as they were */
    g_assert_cmphex(cfg_rd(qts, 2, TB0_DEVFN, 0x18), ==, 0x00040402);
    tb0_tunnel(qts, "up");
    g_assert_true(wait_ep(qts, true));
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0x10), ==, 0x4);
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0x04) & 0x7, ==, 0);
    qtest_quit(qts);
}

/*
 * Review 3: the same router id on the same port, recreated while the
 * tree is away with a namespace layout on another backend (no drive or
 * serial either time). It presents a different disk and must start from
 * reset.
 */
static void test_restore_other_namespaces(void)
{
    QTestState *qts = start_dev(",root-hotplug=restore", ",preboot=on",
                                "nvme-namespaces=1:disk0");

    configure_tunnel(qts);
    set_present(qts, false);
    wait_stage(qts, "root-quiesced");
    qtest_qmp_device_del(qts, "d0");
    qtest_qmp_device_add(qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'tb3', "
                         "'nvme-namespaces': '1:disk1'}");
    set_present(qts, true);
    wait_stage(qts, "root-arrived");
    tb0_tunnel(qts, "up");
    g_assert_true(wait_ep(qts, true));
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0x10), ==, 0x4);
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0x04) & 0x7, ==, 0);
    qtest_quit(qts);

    /* the same layout on the same backend does get its configuration */
    qts = start_dev(",root-hotplug=restore", ",preboot=on",
                    "nvme-namespaces=1:disk0");
    configure_tunnel(qts);
    set_present(qts, false);
    wait_stage(qts, "root-quiesced");
    qtest_qmp_device_del(qts, "d0");
    qtest_qmp_device_add(qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'dialect': 'tb3', "
                         "'nvme-namespaces': '1:disk0'}");
    set_present(qts, true);
    wait_stage(qts, "root-arrived");
    tb0_tunnel(qts, "up");
    g_assert_true(wait_ep(qts, true));
    g_assert_cmphex(cfg_rd(qts, 4, EP_DEVFN, 0x10), ==, NVME_BAR | 0x4);
    qtest_quit(qts);
}

static char *qom_str(QTestState *qts, const char *path, const char *prop)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': %s}}", path, prop);
    char *v = g_strdup(qdict_get_str(rsp, "return"));

    qobject_unref(rsp);
    return v;
}

/*
 * The identity of the endpoint behind a q35 tunnel port with nvme-nn
 * @port_nn, for an ASM2464 router (a PCIe switch, then the NVMe) with
 * nvme-nn @dev_nn, tunnelled by the pre-OS CM at power-on.
 */
static char *switch_identity(unsigned port_nn, unsigned dev_nn)
{
    QTestState *qts = qtest_initf(
        "-nodefaults -machine q35 -global ICH9-LPC.acpi-pci-hotplug-with-"
        "bridge-support=off -drive if=none,id=disk0,file=null-co://,"
        "format=raw "
        "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,chassis=1,"
        "settle-ms=200,nvme-nn=%u "
        "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,tunnel-port=tp0,"
        "host-model=intel-adl,preos-cm=on "
        "-device usb4-device,id=enc0,bus=u4.0,port=1,drive=disk0,"
        "serial=QTORICO,device-model=asm2464,nvme-nn=%u", port_nn, dev_nn);
    char *id = qom_str(qts, "/machine/peripheral/tp0", "x-identity");
    g_autofree char *ep = qom_str(qts, "/machine/peripheral/tp0",
                                  "endpoint");

    g_assert_nonnull(strstr(ep, "live"));
    qtest_quit(qts);
    return id;
}

/*
 * Review 4: the identity records the namespace count the build path
 * actually gives the NVMe. Behind a switch only the router's nvme-nn
 * counts (0: NVMe's default), not the tunnel port's fallback; on the
 * direct path the port's nvme-nn is the fallback, as before.
 */
static void test_identity_nn(void)
{
    g_autofree char *dflt = switch_identity(8, 0);
    g_autofree char *eight = switch_identity(8, 8);
    g_autofree char *direct = NULL;
    QTestState *qts;

    g_assert_nonnull(strstr(dflt, ";nn=0;"));
    g_assert_nonnull(strstr(eight, ";nn=8;"));
    g_assert_cmpstr(dflt, !=, eight);

    qts = qtest_init(
        "-machine pc -drive if=none,id=disk0,file=null-co://,format=raw "
        "-device usb4-tunnel-bridge,id=tb0,bus=pci.0,addr=0x5,chassis_nr=1,"
        "msi=off,nvme-nn=8 "
        "-device usb4-host,id=u4,bus=pci.0,addr=0x4,tunnel-port=tb0,"
        "msi=off,msix=off "
        "-device usb4-device,id=d0,bus=u4.0,port=1,drive=disk0");
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': '/machine/peripheral/tb0', "
                             "'property': 'tunnel', 'value': 'up'}}");
    direct = qom_str(qts, "/machine/peripheral/tb0", "x-identity");
    g_assert_nonnull(strstr(direct, ";nn=8;"));
    qtest_quit(qts);
}

/*
 * Review N3: an owner at a nonzero function is not in the hot-plug
 * description, so it keeps its static acpi-index _DSM.
 */
static void test_acpi_index_fn1(void)
{
    g_assert_cmpuint(dsm_count_fn1(",root-hotplug=acpi"), ==,
                     dsm_count_fn1(""));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/usb4-root-hotplug/surprise-gate", test_surprise_gate);
    qtest_add_func("/usb4-root-hotplug/acpi-event-arrival",
                   test_acpi_event_and_arrival);
    qtest_add_func("/usb4-root-hotplug/restore", test_restore);
    qtest_add_func("/usb4-root-hotplug/none", test_none);
    qtest_add_func("/usb4-root-hotplug/r32-timing", test_r32_timing);
    qtest_add_func("/usb4-root-hotplug/r32-replug-before-removal",
                   test_r32_replug_before_removal);
    qtest_add_func("/usb4-root-hotplug/guest-eject", test_guest_eject);
    qtest_add_func("/usb4-root-hotplug/not-a-domain", test_not_a_domain);
    qtest_add_func("/usb4-root-hotplug/restore-replaced-endpoint",
                   test_restore_replaced_endpoint);
    qtest_add_func("/usb4-root-hotplug/restore-shpc-state",
                   test_restore_shpc_state);
    qtest_add_func("/usb4-root-hotplug/eject-while-down",
                   test_eject_while_down);
    qtest_add_func("/usb4-root-hotplug/acpi-index-single-dsm",
                   test_acpi_index_single_dsm);
    qtest_add_func("/usb4-root-hotplug/restore-held-departure",
                   test_restore_held_departure);
    qtest_add_func("/usb4-root-hotplug/restore-other-device",
                   test_restore_other_device);
    qtest_add_func("/usb4-root-hotplug/acpi-index-fn1", test_acpi_index_fn1);
    qtest_add_func("/usb4-root-hotplug/restore-other-namespaces",
                   test_restore_other_namespaces);
    qtest_add_func("/usb4-root-hotplug/identity-nn", test_identity_nn);
    return g_test_run();
}
