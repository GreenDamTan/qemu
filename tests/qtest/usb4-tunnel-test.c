/*
 * qtest for usb4-tunnel-port: forced tunnel up/down, access gate,
 * deferred removal and fresh-endpoint generation.
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"

#define TP_PATH "/machine/peripheral/tp0"
#define TP_DEVFN (3 << 3)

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

/* Offset of the PCI Express capability of the port. */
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

static void set_tunnel(QTestState *qts, const char *state)
{
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'tunnel', "
                             "'value': %s}}", TP_PATH, state);
}

static void set_hold(QTestState *qts, bool hold)
{
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'x-hold-deferred', "
                             "'value': %i}}", TP_PATH, hold);
}

static char *endpoint_state(QTestState *qts)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': 'endpoint'}}", TP_PATH);
    char *s = g_strdup(qdict_get_str(rsp, "return"));

    qobject_unref(rsp);
    return s;
}

/* Wait for USB4_TUNNEL_ENDPOINT with the given stage. */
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

/* True if /machine/peripheral/@id exists. */
static bool peripheral_exists(QTestState *qts, const char *id)
{
    g_autofree char *path = g_strdup_printf("/machine/peripheral/%s", id);
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-list', 'arguments': "
                           "{'path': %s}}", path);
    bool ok = qdict_haskey(rsp, "return");

    qobject_unref(rsp);
    return ok;
}

static char *make_img(void)
{
    char *img = NULL;
    int fd = g_file_open_tmp("usb4-tunnel-XXXXXX", &img, NULL);

    g_assert(fd >= 0);
    g_assert(ftruncate(fd, 1024 * 1024) == 0);
    close(fd);
    return img;
}

static void test_force_tunnel(void)
{
    QTestState *qts;
    g_autofree char *img = NULL;
    int fd;
    uint64_t gen1, gen2;
    char *st;

    fd = g_file_open_tmp("usb4-tunnel-XXXXXX", &img, NULL);
    g_assert(fd >= 0);
    g_assert(ftruncate(fd, 1024 * 1024) == 0);
    close(fd);

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,nvme-drive=disk0,nvme-serial=QT1,"
                      "eject-timeout-ms=500,settle-ms=200,"
                      "orderly-admin-down=on", img);

    /* Bus numbers for the port: secondary 1, subordinate 1. */
    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    /*
     * Power the slot on as a guest hot-plug driver would (Slot Control:
     * power controller on, power indicator on). The empty slot comes out
     * of reset powered off, and that state persists across insertions.
     */
    cfg_writel(qts, 0, TP_DEVFN, find_exp_cap(qts) + 0x18, 0x0100);

    /* Gate closed and slot empty at start. */
    st = endpoint_state(qts);
    g_assert(g_str_has_prefix(st, "none"));
    g_assert(strstr(st, "gate=closed"));
    g_free(st);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0xffffffff);

    /* Up: a fresh nvme appears behind the port. */
    set_tunnel(qts, "up");
    gen1 = wait_stage(qts, "inserted");
    g_assert_cmpuint(gen1, ==, 1);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0x00101b36);

    /*
     * Down with the deferred stages held: the gate closes synchronously,
     * config reads see all-ones, the endpoint still exists.
     */
    set_hold(qts, true);
    set_tunnel(qts, "down");
    g_assert_cmpuint(wait_stage(qts, "gated"), ==, gen1);
    st = endpoint_state(qts);
    g_assert(g_str_has_prefix(st, "doomed"));
    g_free(st);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0xffffffff);
    cfg_writel(qts, 1, 0, 4, 0x6);  /* dropped */

    /*
     * Release: quiesce (cutoff), eject request; nobody answers it, so
     * the eject timeout forces removal.
     */
    set_hold(qts, false);
    g_assert_cmpuint(wait_stage(qts, "cutoff"), ==, gen1);
    g_assert_cmpuint(wait_stage(qts, "eject-requested"), ==, gen1);
    qtest_clock_step(qts, 600 * 1000 * 1000);   /* past eject-timeout-ms */
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, gen1);

    /* Reconnect: a new generation, inserted after the settle timeout. */
    set_tunnel(qts, "up");
    qtest_clock_step(qts, 300 * 1000 * 1000);   /* past settle-ms */
    wait_stage(qts, "settle-timeout");
    gen2 = wait_stage(qts, "inserted");
    g_assert_cmpuint(gen2, ==, 2);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0x00101b36);
    /* The dropped write did not reach the new endpoint either. */
    g_assert_cmphex(cfg_readl(qts, 1, 0, 4) & 0x6, ==, 0);

    /* Surprise removal. */
    set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, gen2);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0xffffffff);

    qtest_quit(qts);
    unlink(img);
}

/*
 * The guest powers the slot off with the power indicator off while the
 * endpoint is present (its eject, or a removal of its own). The stock
 * port would unrealize the endpoint inside that config write; here the
 * write only gates and updates Slot Status, and the removal runs from the
 * bottom half (held here to observe the state in between).
 */
static void test_slot_poweroff_deferred(void)
{
    g_autofree char *img = make_img();
    QTestState *qts;
    int exp;
    uint32_t sl;
    char *st;

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,nvme-drive=disk0,nvme-serial=QT7,"
                      "settle-ms=200", img);
    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    exp = find_exp_cap(qts);
    cfg_writel(qts, 0, TP_DEVFN, exp + 0x18, 0x0100);
    set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0x00101b36);

    /* Slot Control: power controller off, power indicator off. */
    set_hold(qts, true);
    cfg_writel(qts, 0, TP_DEVFN, exp + 0x18, 0x0700);
    g_assert(peripheral_exists(qts, "tp0-nvme1"));
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0xffffffff);
    sl = cfg_readl(qts, 0, TP_DEVFN, exp + 0x18);
    g_assert_cmphex((sl >> 16) & 0x40, ==, 0);          /* PDS clear */
    g_assert_cmphex((sl >> 16) & 0x08, ==, 0x08);       /* PDC set */
    st = endpoint_state(qts);
    g_assert(strstr(st, "gate=closed"));
    g_free(st);

    set_hold(qts, false);
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert(!peripheral_exists(qts, "tp0-nvme1"));
    /*
     * The guest only turned the power off: the card is still there
     * (real hardware keeps it present, unpowered), so the slot is not
     * dismissed. After the settle timeout (no acknowledgement here) the
     * replacement is presented again, gated by the persisted power-off,
     * and reachable once the guest powers the slot on (GUEST-EXITS.md
     * "M3": a Linux pciehp rebind or a late eject completion no longer
     * loses it).
     */
    st = endpoint_state(qts);
    g_assert(!strstr(st, "dismissed"));
    g_free(st);
    qtest_clock_step(qts, 300 * 1000 * 1000);   /* past settle-ms */
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 2);
    sl = cfg_readl(qts, 0, TP_DEVFN, exp + 0x18);
    g_assert_cmphex((sl >> 16) & 0x40, ==, 0x40);       /* PDS set */
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0xffffffff);
    cfg_writel(qts, 0, TP_DEVFN, exp + 0x18, 0x0100);  /* power on */
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0x00101b36);
    qtest_quit(qts);
    unlink(img);
}

/*
 * Slot power-on with the endpoint present: the power (which resets the
 * endpoint) is applied from the bottom half, and Command Completed only
 * follows it, so a guest polling CC never finds the endpoint gated.
 */
static void test_slot_poweron_cc(void)
{
    g_autofree char *img = make_img();
    QTestState *qts;
    int exp;

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,nvme-drive=disk0,nvme-serial=QT8,"
                      "settle-ms=200", img);
    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    exp = find_exp_cap(qts);
    /* Inserted into the slot left powered off by reset. */
    set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    /* Clear Command Completed (RW1C, Slot Status at +0x1a). */
    qtest_outl(qts, 0xcf8, cfg_addr(0, TP_DEVFN, exp + 0x18));
    qtest_outw(qts, 0xcfc + 2, 0x0010);
    g_assert_cmphex(cfg_readl(qts, 0, TP_DEVFN, exp + 0x18) >> 16 & 0x10,
                    ==, 0);

    /* Power on, power indicator on; the bottom half is held. */
    set_hold(qts, true);
    cfg_writel(qts, 0, TP_DEVFN, exp + 0x18, 0x0100);
    g_assert_cmphex(cfg_readl(qts, 0, TP_DEVFN, exp + 0x18) >> 16 & 0x10,
                    ==, 0);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0xffffffff);

    /* Applied: then, and only then, the command completes. */
    set_hold(qts, false);
    g_assert_cmphex(cfg_readl(qts, 0, TP_DEVFN, exp + 0x18) >> 16 & 0x10,
                    ==, 0x10);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0x00101b36);

    /* A command without a power change completes at once. */
    qtest_outl(qts, 0xcf8, cfg_addr(0, TP_DEVFN, exp + 0x18));
    qtest_outw(qts, 0xcfc + 2, 0x0010);
    cfg_writel(qts, 0, TP_DEVFN, exp + 0x18, 0x0100 | 0x0008);
    g_assert_cmphex(cfg_readl(qts, 0, TP_DEVFN, exp + 0x18) >> 16 & 0x10,
                    ==, 0x10);
    qtest_quit(qts);
    unlink(img);
}

/* ---- usb4-tunnel-bridge (i440FX, SHPC) ---- */

#define TB_PATH "/machine/peripheral/tb0"
#define TB_DEVFN (5 << 3)
#define EP_DEVFN (1 << 3)

static void tb_set_tunnel(QTestState *qts, const char *state)
{
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'tunnel', "
                             "'value': %s}}", TB_PATH, state);
}

/* Issue an SHPC slot command through the config-space DWORD window. */
static void tb_shpc_command(QTestState *qts, uint8_t code)
{
    int pos = cfg_readl(qts, 0, TB_DEVFN, 0x34) & 0xfc;
    uint32_t hdr;

    for (;;) {
        g_assert(pos);
        hdr = cfg_readl(qts, 0, TB_DEVFN, pos);
        if ((hdr & 0xff) == 0x0c) {
            break;
        }
        pos = (hdr >> 8) & 0xfc;
    }
    /* DWORD select = 5 (command register at 14h), then data. */
    cfg_writel(qts, 0, TB_DEVFN, pos, (hdr & 0xffff) | (5 << 16));
    cfg_writel(qts, 0, TB_DEVFN, pos + 4, code | (1 << 8) /* slot 1 */);
}

#define SHPC_ENABLE_PWR_ON  0x06  /* state Enabled, power LED on */
#define SHPC_DISABLE_PWR_OFF 0x0f /* state Disabled, power LED off */
#define SHPC_DISABLE        0x03  /* state Disabled, LEDs unchanged */

/* tb0 on i440FX with secondary bus 1, plus @extra command line. */
static QTestState *tb_start_extra(const char *img, bool autoenable,
                                  const char *extra)
{
    QTestState *qts = qtest_initf(
        "-machine pc "
        "-global PIIX4_PM.acpi-pci-hotplug-with-bridge-support=off "
        "-drive if=none,id=disk0,file=%s,format=raw "
        "-device usb4-tunnel-bridge,id=tb0,bus=pci.0,addr=0x5,chassis_nr=1,"
        "msi=off,nvme-drive=disk0,nvme-serial=QT2,settle-ms=200,"
        "shpc-autoenable=%s %s", img, autoenable ? "on" : "off", extra);

    cfg_writel(qts, 0, TB_DEVFN, 0x18, 0x00010100);
    return qts;
}

static QTestState *tb_start(const char *img, bool autoenable)
{
    return tb_start_extra(img, autoenable, "");
}

static void test_bridge_slot_enable(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = tb_start(img, false);

    tb_set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    /* Slot Disabled (stock SHPC): the gate stays closed. */
    g_assert_cmphex(cfg_readl(qts, 1, EP_DEVFN, 0), ==, 0xffffffff);
    /* The guest enables the slot by polled SHPC command. */
    tb_shpc_command(qts, SHPC_ENABLE_PWR_ON);
    g_assert_cmphex(cfg_readl(qts, 1, EP_DEVFN, 0), ==, 0x00101b36);
    /* Tunnel down closes it again regardless of the slot. */
    tb_set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert_cmphex(cfg_readl(qts, 1, EP_DEVFN, 0), ==, 0xffffffff);
    qtest_quit(qts);
    unlink(img);
}

/* SHPC: Disabled with the power LED off removes from the bottom half. */
static void test_bridge_disable_deferred(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = tb_start(img, true);

    tb_set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    g_assert_cmphex(cfg_readl(qts, 1, EP_DEVFN, 0), ==, 0x00101b36);

    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'x-hold-deferred', "
                             "'value': true}}", TB_PATH);
    tb_shpc_command(qts, SHPC_DISABLE_PWR_OFF);
    g_assert(peripheral_exists(qts, "tb0-nvme1"));
    g_assert_cmphex(cfg_readl(qts, 1, EP_DEVFN, 0), ==, 0xffffffff);

    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'x-hold-deferred', "
                             "'value': false}}", TB_PATH);
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert(!peripheral_exists(qts, "tb0-nvme1"));
    qtest_quit(qts);
    unlink(img);
}

static void test_bridge_autoenable(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = tb_start(img, true);

    /* Unclaimed slot: reachable right after insertion. */
    tb_set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    g_assert_cmphex(cfg_readl(qts, 1, EP_DEVFN, 0), ==, 0x00101b36);

    /*
     * Reconnect, and the guest disables the empty slot in between: that
     * claims the slot, so the replacement stays inaccessible.
     */
    tb_set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    tb_shpc_command(qts, SHPC_DISABLE);
    tb_set_tunnel(qts, "up");
    qtest_clock_step(qts, 300 * 1000 * 1000);   /* past settle-ms */
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 2);
    g_assert_cmphex(cfg_readl(qts, 1, EP_DEVFN, 0), ==, 0xffffffff);

    /* Until the guest enables it. */
    tb_shpc_command(qts, SHPC_ENABLE_PWR_ON);
    g_assert_cmphex(cfg_readl(qts, 1, EP_DEVFN, 0), ==, 0x00101b36);
    qtest_quit(qts);
    unlink(img);
}

/* ---- closed-gate windows read all-ones ---- */

#define WIN_MEM     0xe0000000ull   /* 1 MiB memory window */
#define WIN_MEM_REG 0xe000e000u     /* base/limit register for it */
#define WIN_IO      0xc000          /* 4 KiB I/O window */
#define WIN_IO_REG  0xc0c0u         /* I/O base/limit bytes for it */
#define NVME_VS     0x08
#define NVME_CC     0x14
#define NVME_CSTS   0x1c
#define NVME_CC_MARK 0x00460000u    /* CC.IOCQES 4, IOSQES 6, EN 0 */

/*
 * True if "info mtree" shows @name enabled (at @range, "base-last" in
 * mtree's format, if not NULL). The all-ones regions are fallback
 * decoders: priority -1, below every BAR, window and legacy port.
 */
static bool mtree_enabled(QTestState *qts, const char *name,
                          const char *range)
{
    g_autofree char *out = qtest_hmp(qts, "info mtree");
    g_autofree char *want = range ?
        g_strdup_printf("%s (prio -1, i/o): %s", range, name) :
        g_strdup_printf("): %s", name);
    const char *p = out;

    while ((p = strstr(p, want))) {
        p += strlen(want);
        if (*p == '\r' || *p == '\n') {
            return true;
        }
    }
    return false;
}

/* Program a bridge's memory and I/O windows and enable decoding. */
static void bridge_windows(QTestState *qts, int bus, int devfn,
                           uint32_t mem_reg)
{
    cfg_writel(qts, bus, devfn, 0x20, mem_reg);
    cfg_writel(qts, bus, devfn, 0x1c, WIN_IO_REG);
    cfg_writel(qts, bus, devfn, 0x04, 0x0007);
}

/* Map an NVMe endpoint's BAR0 at @addr and enable memory decoding. */
static void nvme_map(QTestState *qts, int bus, int devfn, uint64_t addr)
{
    cfg_writel(qts, bus, devfn, 0x10, addr);
    cfg_writel(qts, bus, devfn, 0x14, addr >> 32);
    cfg_writel(qts, bus, devfn, 0x04, 0x0006);
}

/* Every read at @addr, of every size, sees a master abort. */
static void assert_all_ones(QTestState *qts, uint64_t addr)
{
    g_assert_cmphex(qtest_readb(qts, addr), ==, 0xff);
    g_assert_cmphex(qtest_readw(qts, addr), ==, 0xffff);
    g_assert_cmphex(qtest_readl(qts, addr), ==, 0xffffffff);
    g_assert_cmphex(qtest_readq(qts, addr), ==, UINT64_MAX);
}

/*
 * True if the CPU's flat view of address space @as ("memory" or "I/O")
 * in "info mtree -f" routes @addr to the region @name (a line "lo-hi
 * (prio p, type): name..."). Other flat views (bus master and secondary
 * bus address spaces) do not count: a region visible only there is not
 * reached by a CPU access.
 */
static bool flat_routes(QTestState *qts, const char *as, uint64_t addr,
                        const char *name)
{
    g_autofree char *out = qtest_hmp(qts, "info mtree -f");
    g_autofree char *as_line = g_strdup_printf(" AS \"%s\",", as);
    g_auto(GStrv) lines = g_strsplit(out, "\n", -1);
    bool in_as = false;
    int i;

    for (i = 0; lines[i]; i++) {
        const char *p = strstr(lines[i], "): ");
        uint64_t lo, hi;

        if (g_str_has_prefix(lines[i], "FlatView #")) {
            in_as = false;      /* a new view: its AS lines follow */
        } else if (g_str_has_prefix(lines[i], as_line)) {
            in_as = true;
        } else if (in_as && p &&
                   sscanf(lines[i], " %" SCNx64 "-%" SCNx64, &lo, &hi) == 2 &&
                   lo <= addr && addr <= hi && g_str_has_prefix(p + 3, name)) {
            return true;
        }
    }
    return false;
}

/*
 * Unassigned x86 I/O reads all-ones as well, so the values alone do not
 * show the I/O all-ones region at work; the flat view check does.
 */
static void assert_io_all_ones(QTestState *qts, uint16_t port)
{
    g_assert(flat_routes(qts, "I/O", port, "usb4-tunnel-gate-ones-io"));
    /* Only the I/O view counts: memory at @port is something else. */
    g_assert(!flat_routes(qts, "memory", port, "usb4-tunnel-gate-ones-io"));
    g_assert_cmphex(qtest_inb(qts, port), ==, 0xff);
    g_assert_cmphex(qtest_inw(qts, port), ==, 0xffff);
    g_assert_cmphex(qtest_inl(qts, port), ==, 0xffffffff);
}

/* True if "info mtree" has an enabled line with both @a and @b. */
static bool mtree_line(QTestState *qts, const char *a, const char *b)
{
    g_autofree char *out = qtest_hmp(qts, "info mtree");
    g_auto(GStrv) lines = g_strsplit(out, "\n", -1);
    int i;

    for (i = 0; lines[i]; i++) {
        if (strstr(lines[i], a) && strstr(lines[i], b) &&
            !strstr(lines[i], "[disabled]")) {
            return true;
        }
    }
    return false;
}

#define MTREE_MEM_WIN "00000000e0000000-00000000e00fffff"
#define MTREE_IO_WIN "000000000000c000-000000000000cfff"

/*
 * A surprise-removed endpoint reads all-ones through the closed gate, as
 * behind a dropped PCIe link (a removal-aware NVMe driver sees CSTS ==
 * 0xFFFFFFFF), and not the zeroes of unassigned memory.
 */
static void test_window_all_ones(void)
{
    g_autofree char *img = make_img();
    QTestState *qts;
    uint32_t vs;
    uint64_t cap;

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,nvme-drive=disk0,nvme-serial=QT1,"
                      "settle-ms=200", img);
    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    cfg_writel(qts, 0, TP_DEVFN, find_exp_cap(qts) + 0x18, 0x0100);

    /* Closed from the start: the programmed windows read all-ones. */
    bridge_windows(qts, 0, TP_DEVFN, WIN_MEM_REG);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-mem", MTREE_MEM_WIN));
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-io", MTREE_IO_WIN));
    /* The prefetchable window is empty (limit < base): nothing there. */
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-pref-mem", NULL));
    assert_all_ones(qts, WIN_MEM);
    assert_io_all_ones(qts, WIN_IO);

    /* Up: the endpoint answers and the all-ones regions are gone. */
    set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-mem", NULL));
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-io", NULL));
    nvme_map(qts, 1, 0, WIN_MEM);
    cap = qtest_readq(qts, WIN_MEM);
    vs = qtest_readl(qts, WIN_MEM + NVME_VS);
    g_assert_cmphex(cap, !=, 0);
    g_assert_cmphex(cap, !=, UINT64_MAX);
    g_assert_cmphex(vs, !=, 0);
    g_assert_cmphex(vs, !=, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CSTS), ==, 0);

    /* Surprise down, removal held: the endpoint exists, but is cut off. */
    set_hold(qts, true);
    set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "gated"), ==, 1);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CSTS), ==, 0xffffffff);
    assert_all_ones(qts, WIN_MEM);
    assert_all_ones(qts, WIN_MEM + NVME_VS);
    qtest_writel(qts, WIN_MEM + NVME_CC, 1);         /* dropped */
    qtest_writeq(qts, WIN_MEM + NVME_CC, 1);         /* dropped */
    qtest_outl(qts, WIN_IO, 0);                      /* dropped */
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CSTS), ==, 0xffffffff);
    assert_io_all_ones(qts, WIN_IO);

    /* The guest moves the window while closed: the all-ones follow it. */
    cfg_writel(qts, 0, TP_DEVFN, 0x20, 0xe010e010);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-mem",
                           "00000000e0100000-00000000e01fffff"));
    assert_all_ones(qts, WIN_MEM + 0x100000);
    /* An empty window (limit < base) is not decoded at all. */
    cfg_writel(qts, 0, TP_DEVFN, 0x20, 0x0000fff0);
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-mem", NULL));
    /* Memory decoding off: nothing forwarded, nothing to abort. */
    cfg_writel(qts, 0, TP_DEVFN, 0x20, WIN_MEM_REG);
    cfg_writel(qts, 0, TP_DEVFN, 0x04, 0x0001);
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-mem", NULL));
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-io", MTREE_IO_WIN));
    cfg_writel(qts, 0, TP_DEVFN, 0x04, 0x0007);
    assert_all_ones(qts, WIN_MEM);

    set_hold(qts, false);
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    assert_all_ones(qts, WIN_MEM);

    /* Reconnect: the replacement is reachable through the windows. */
    set_tunnel(qts, "up");
    qtest_clock_step(qts, 300 * 1000 * 1000);   /* past settle-ms */
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 2);
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-mem", NULL));
    nvme_map(qts, 1, 0, WIN_MEM);
    g_assert_cmphex(qtest_readq(qts, WIN_MEM), ==, cap);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_VS), ==, vs);
    /*
     * The replacement is a fresh endpoint, so CC 0 here does not show
     * that the writes dropped while closed missed the old one (it is
     * gone). The i440FX bridge test checks that on an endpoint that
     * survives the closed interval.
     */
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC), ==, 0);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CSTS), ==, 0);

    qtest_quit(qts);
    unlink(img);
}

/* The same on the i440FX tunnel bridge (pci-bridge with SHPC). */
static void test_bridge_window_all_ones(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = tb_start(img, true);
    uint32_t vs;

    bridge_windows(qts, 0, TB_DEVFN, WIN_MEM_REG);
    assert_all_ones(qts, WIN_MEM);
    assert_io_all_ones(qts, WIN_IO);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-io", MTREE_IO_WIN));

    tb_set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    nvme_map(qts, 1, EP_DEVFN, WIN_MEM);
    vs = qtest_readl(qts, WIN_MEM + NVME_VS);
    g_assert_cmphex(vs, !=, 0);
    g_assert_cmphex(vs, !=, 0xffffffff);
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-mem", NULL));

    /*
     * The guest disables the slot with the power indicator left on (so
     * stock SHPC keeps the device): closed by the slot state alone.
     */
    tb_shpc_command(qts, SHPC_ENABLE_PWR_ON);
    /* CC with the controller disabled: queue entry sizes only. */
    qtest_writel(qts, WIN_MEM + NVME_CC, NVME_CC_MARK);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC), ==, NVME_CC_MARK);
    tb_shpc_command(qts, SHPC_DISABLE);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CSTS), ==, 0xffffffff);
    assert_all_ones(qts, WIN_MEM);
    /*
     * Writes to the cut-off endpoint are dropped: it keeps its CC (checked
     * below on the same endpoint, re-enabled without a reset). There is
     * no I/O counterpart: the endpoint has no I/O BAR to write to.
     */
    qtest_writel(qts, WIN_MEM + NVME_CC, 0);
    qtest_writew(qts, WIN_MEM + NVME_CC + 2, 0);
    qtest_writeq(qts, WIN_MEM + NVME_CC, 0);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC), ==, 0xffffffff);
    /* VGA forwarding enabled on the bridge: the legacy ranges abort too. */
    cfg_writel(qts, 0, TB_DEVFN, 0x3c, 0x00080000);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-vga-mem",
                           "00000000000a0000-00000000000bffff"));
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-vga-io-lo", NULL));
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-vga-io-hi", NULL));
    cfg_writel(qts, 0, TB_DEVFN, 0x3c, 0);
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-vga-mem", NULL));

    /* Enabled again: the same endpoint answers, its CC untouched. */
    tb_shpc_command(qts, SHPC_ENABLE_PWR_ON);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_VS), ==, vs);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CC), ==, NVME_CC_MARK);
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-mem", NULL));

    /* Surprise: all-ones until the replacement is back. */
    tb_set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CSTS), ==, 0xffffffff);
    tb_set_tunnel(qts, "up");
    qtest_clock_step(qts, 300 * 1000 * 1000);   /* past settle-ms */
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 2);
    nvme_map(qts, 1, EP_DEVFN, WIN_MEM);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_VS), ==, vs);
    qtest_quit(qts);
    unlink(img);
}

/* ---- the all-ones regions are fallback decoders ---- */

#define SIB_DEVFN   (6 << 3)        /* pci-testdev on the primary bus */
#define BR1_DEVFN   (7 << 3)        /* another pci-bridge, secondary bus 2 */
#define SHPC_BAR    0xe0000000ull   /* tb0's own BAR0 (SHPC registers) */
#define SIB_MEM     0xe0010000ull
#define SIB_IO      0xc100
#define BR1_MEM     0xe0100000ull   /* br1 window 0xe0100000-0xe01fffff */
#define BR1_IO      0xd000          /* br1 window 0xd000-0xdfff */
#define PIC1_IMR    0x21

#define TESTDEV_ARGS \
    "-device pci-testdev,bus=pci.0,addr=0x6,membar=4096,membar-backed=on " \
    "-device pci-bridge,id=br1,bus=pci.0,addr=0x7,chassis_nr=2,shpc=off," \
    "msi=off " \
    "-device pci-testdev,bus=br1,addr=0x1,membar=4096,membar-backed=on"

/* pci-testdev: I/O BAR1 at @io, RAM-backed 64-bit BAR2 at @mem. */
static void testdev_map(QTestState *qts, int bus, int devfn, uint64_t mem,
                        uint16_t io)
{
    cfg_writel(qts, bus, devfn, 0x14, io);
    cfg_writel(qts, bus, devfn, 0x18, mem);
    cfg_writel(qts, bus, devfn, 0x1c, mem >> 32);
    cfg_writel(qts, bus, devfn, 0x04, 0x0003);
}

/*
 * Every legitimate decoder under tb0's closed windows answers for
 * itself: tb0's own SHPC BAR at @shpc_bar (whose NSLOTS dword is
 * @shpc), the sibling device's BARs, and the device behind br1's
 * windows. pci-testdev's I/O BAR reads 0, unlike the all-ones region.
 */
static void check_decoders(QTestState *qts, uint64_t shpc_bar,
                           uint32_t shpc)
{
    g_assert_cmphex(qtest_readl(qts, shpc_bar + 0x0c), ==, shpc);
    g_assert_cmphex(qtest_readl(qts, SIB_MEM), ==, 0x11223344);
    g_assert_cmphex(qtest_readl(qts, BR1_MEM), ==, 0x55667788);
    g_assert_cmphex(qtest_inl(qts, SIB_IO), ==, 0);
    g_assert_cmphex(qtest_inl(qts, BR1_IO), ==, 0);
}

/*
 * A closed window that overlaps other decoders on the primary bus (a
 * guest mistake, or a window being reprogrammed) must not shadow them:
 * the all-ones regions only claim what nobody else decodes, in either
 * programming order. Otherwise the bridge's own registers and legacy
 * ports (PIC, CF8/CFC) vanish and the guest cannot even fix the window.
 */
static void test_bridge_ones_fallback(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = tb_start_extra(img, false, TESTDEV_ARGS);
    uint32_t shpc, id;

    /* The decoders first. */
    cfg_writel(qts, 0, TB_DEVFN, 0x10, SHPC_BAR);
    cfg_writel(qts, 0, TB_DEVFN, 0x14, 0);
    cfg_writel(qts, 0, TB_DEVFN, 0x04, 0x0002);
    shpc = qtest_readl(qts, SHPC_BAR + 0x0c);
    g_assert_cmphex(shpc, !=, 0);
    g_assert_cmphex(shpc, !=, 0xffffffff);
    testdev_map(qts, 0, SIB_DEVFN, SIB_MEM, SIB_IO);
    cfg_writel(qts, 0, BR1_DEVFN, 0x18, 0x00020200);
    cfg_writel(qts, 0, BR1_DEVFN, 0x20, 0xe010e010);
    cfg_writel(qts, 0, BR1_DEVFN, 0x1c, 0xd0d0);
    cfg_writel(qts, 0, BR1_DEVFN, 0x04, 0x0007);
    testdev_map(qts, 2, 1 << 3, BR1_MEM, BR1_IO);
    qtest_writel(qts, SIB_MEM, 0x11223344);
    qtest_writel(qts, BR1_MEM, 0x55667788);
    check_decoders(qts, SHPC_BAR, shpc);

    /*
     * Then tb0's windows (gate closed, slot never enabled) over all of
     * them: memory 0xe0000000-0xe01fffff, I/O 0xc000-0xdfff.
     */
    cfg_writel(qts, 0, TB_DEVFN, 0x20, 0xe010e000);
    cfg_writel(qts, 0, TB_DEVFN, 0x1c, 0xd0c0);
    cfg_writel(qts, 0, TB_DEVFN, 0x04, 0x0007);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-mem",
                           "00000000e0000000-00000000e01fffff"));
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-io",
                           "000000000000c000-000000000000dfff"));
    check_decoders(qts, SHPC_BAR, shpc);
    /* What nobody else decodes still aborts. */
    assert_all_ones(qts, SHPC_BAR + 0x20000);
    assert_io_all_ones(qts, 0xc800);
    /* Writes reach the decoders too. */
    qtest_writel(qts, SIB_MEM + 4, 0x99aabbcc);
    g_assert_cmphex(qtest_readl(qts, SIB_MEM + 4), ==, 0x99aabbcc);

    /* The other order: decoders enabled or moved under the windows. */
    cfg_writel(qts, 0, SIB_DEVFN, 0x04, 0);
    assert_all_ones(qts, SIB_MEM);
    cfg_writel(qts, 0, SIB_DEVFN, 0x04, 0x0003);
    cfg_writel(qts, 0, BR1_DEVFN, 0x04, 0);
    assert_all_ones(qts, BR1_MEM);
    cfg_writel(qts, 0, BR1_DEVFN, 0x04, 0x0007);
    cfg_writel(qts, 0, TB_DEVFN, 0x10, SHPC_BAR + 0x30000);
    assert_all_ones(qts, SHPC_BAR);
    check_decoders(qts, SHPC_BAR + 0x30000, shpc);

    /*
     * Legacy I/O: a closed I/O window over 0x0000-0x0fff leaves the PIC
     * and the configuration ports alone, so the guest can still read
     * and reprogram the bridge.
     */
    id = cfg_readl(qts, 0, TB_DEVFN, 0);
    cfg_writel(qts, 0, TB_DEVFN, 0x1c, 0x0000);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-io",
                           "0000000000000000-0000000000000fff"));
    qtest_outb(qts, PIC1_IMR, 0x5a);
    g_assert_cmphex(qtest_inb(qts, PIC1_IMR), ==, 0x5a);
    qtest_outb(qts, PIC1_IMR, 0xa5);
    g_assert_cmphex(qtest_inb(qts, PIC1_IMR), ==, 0xa5);
    g_assert_cmphex(cfg_readl(qts, 0, TB_DEVFN, 0), ==, id);
    cfg_writel(qts, 0, TB_DEVFN, 0x1c, WIN_IO_REG);
    g_assert_cmphex(cfg_readl(qts, 0, TB_DEVFN, 0x1c) & 0xffff, ==,
                    WIN_IO_REG);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-io", MTREE_IO_WIN));

    qtest_quit(qts);
    unlink(img);
}

/* The same on q35 under a closed usb4-tunnel-port. */
static void test_port_ones_fallback(void)
{
    g_autofree char *img = make_img();
    QTestState *qts;
    uint32_t id;

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,nvme-drive=disk0,nvme-serial=QT1 "
                      "-device pci-testdev,bus=pcie.0,addr=0x6,membar=4096,"
                      "membar-backed=on", img);
    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);

    /* Window first, then the sibling's BARs under it. */
    bridge_windows(qts, 0, TP_DEVFN, WIN_MEM_REG);
    assert_all_ones(qts, SIB_MEM);
    testdev_map(qts, 0, SIB_DEVFN, SIB_MEM, SIB_IO);
    qtest_writel(qts, SIB_MEM, 0x11223344);
    g_assert_cmphex(qtest_readl(qts, SIB_MEM), ==, 0x11223344);
    g_assert_cmphex(qtest_inl(qts, SIB_IO), ==, 0);
    assert_all_ones(qts, SIB_MEM + 0x1000);

    /* Legacy I/O and the configuration ports. */
    id = cfg_readl(qts, 0, TP_DEVFN, 0);
    cfg_writel(qts, 0, TP_DEVFN, 0x1c, 0x0000);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-io",
                           "0000000000000000-0000000000000fff"));
    qtest_outb(qts, PIC1_IMR, 0x5a);
    g_assert_cmphex(qtest_inb(qts, PIC1_IMR), ==, 0x5a);
    g_assert_cmphex(cfg_readl(qts, 0, TP_DEVFN, 0), ==, id);
    cfg_writel(qts, 0, TP_DEVFN, 0x1c, WIN_IO_REG);
    g_assert_cmphex(cfg_readl(qts, 0, TP_DEVFN, 0x1c) & 0xffff, ==,
                    WIN_IO_REG);

    qtest_quit(qts);
    unlink(img);
}

/* ---- reset rebuilds the window mappings ---- */

#define MTREE_ALIAS_MEM "alias pci_bridge_mem"

/* Nothing of the bridge's old windows survives a reset. */
static void assert_windows_gone(QTestState *qts)
{
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-mem", NULL));
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-io", NULL));
    g_assert(!mtree_line(qts, MTREE_MEM_WIN, MTREE_ALIAS_MEM));
    /* Unassigned memory: zeroes, not all-ones. */
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CSTS), ==, 0);
    g_assert(!flat_routes(qts, "I/O", WIN_IO, "usb4-tunnel-gate-ones-io"));
}

/*
 * Machine reset clears the bridge's command register and windows. The
 * mappings follow at once, with the gate closed (no stale all-ones) and
 * open (no stale forwarding alias), before any later config write.
 */
static void test_port_reset_windows(void)
{
    g_autofree char *img = make_img();
    QTestState *qts;

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,nvme-drive=disk0,nvme-serial=QT1,"
                      "settle-ms=200", img);

    /* Closed. */
    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    bridge_windows(qts, 0, TP_DEVFN, WIN_MEM_REG);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-mem", MTREE_MEM_WIN));
    assert_all_ones(qts, WIN_MEM);
    qtest_system_reset(qts);
    assert_windows_gone(qts);

    /* Open. */
    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    cfg_writel(qts, 0, TP_DEVFN, find_exp_cap(qts) + 0x18, 0x0100);
    set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    bridge_windows(qts, 0, TP_DEVFN, WIN_MEM_REG);
    nvme_map(qts, 1, 0, WIN_MEM);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CSTS), ==, 0);
    g_assert(mtree_line(qts, MTREE_MEM_WIN, MTREE_ALIAS_MEM));
    qtest_system_reset(qts);
    assert_windows_gone(qts);

    qtest_quit(qts);
    unlink(img);
}

/* The same for the i440FX tunnel bridge (SHPC reset closes the slot). */
static void test_bridge_reset_windows(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = tb_start(img, true);

    /* Closed. */
    bridge_windows(qts, 0, TB_DEVFN, WIN_MEM_REG);
    assert_all_ones(qts, WIN_MEM);
    qtest_system_reset(qts);
    assert_windows_gone(qts);

    /* Open: slot autoenabled on insertion. */
    cfg_writel(qts, 0, TB_DEVFN, 0x18, 0x00010100);
    tb_set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    bridge_windows(qts, 0, TB_DEVFN, WIN_MEM_REG);
    nvme_map(qts, 1, EP_DEVFN, WIN_MEM);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + NVME_CSTS), ==, 0);
    g_assert(mtree_line(qts, MTREE_MEM_WIN, MTREE_ALIAS_MEM));
    qtest_system_reset(qts);
    assert_windows_gone(qts);

    qtest_quit(qts);
    unlink(img);
}

/* ---- migration ---- */

/* Migration (and savevm) refuse to start while a tunnel bridge exists. */
static void assert_migration_blocked(QTestState *qts)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'migrate', 'arguments': "
                           "{'uri': 'tcp:127.0.0.1:1'}}");
    QDict *err = qdict_get_qdict(rsp, "error");

    g_assert(err);
    g_assert(strstr(qdict_get_str(err, "desc"), "non-migratable"));
    g_assert(strstr(qdict_get_str(err, "desc"), "usb4-tunnel"));
    qobject_unref(rsp);
}

static void test_tunnel_unmigratable(void)
{
    g_autofree char *img = make_img();
    QTestState *qts;

    qts = qtest_initf("-machine q35 "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,nvme-drive=disk0,nvme-serial=QT1", img);
    assert_migration_blocked(qts);
    qtest_quit(qts);

    qts = tb_start(img, false);
    assert_migration_blocked(qts);
    qtest_quit(qts);
    unlink(img);
}

static void run_qemu_img(const char **argv)
{
    int status;

    g_assert(g_spawn_sync(NULL, (char **)argv, NULL,
                          G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL,
                          NULL, NULL, &status, NULL));
    g_assert_cmpint(status, ==, 0);     /* exited with 0 */
}

/* A 1 MiB qcow2 image (snapshots need it), or NULL without qemu-img. */
static char *make_qcow2(void)
{
    const char *qemu_img = g_getenv("QTEST_QEMU_IMG");
    char *img = NULL;
    int fd;

    if (!qemu_img) {
        return NULL;
    }
    fd = g_file_open_tmp("usb4-tunnel-XXXXXX", &img, NULL);
    g_assert(fd >= 0);
    close(fd);
    {
        const char *argv[] = { qemu_img, "create", "-q", "-f", "qcow2",
                               img, "1M", NULL };

        run_qemu_img(argv);
    }
    return img;
}

/* The first byte of the current (not snapshot) content of a qcow2 image. */
static uint8_t qcow2_byte0(const char *img)
{
    const char *qemu_img = g_getenv("QTEST_QEMU_IMG");
    g_autofree char *raw = NULL;
    g_autofree char *data = NULL;
    int fd = g_file_open_tmp("usb4-tunnel-XXXXXX", &raw, NULL);
    const char *argv[] = { qemu_img, "convert", "-f", "qcow2", "-O", "raw",
                           img, raw, NULL };

    g_assert(fd >= 0);
    close(fd);
    run_qemu_img(argv);
    g_assert(g_file_get_contents(raw, &data, NULL, NULL));
    unlink(raw);
    return data[0];
}

/*
 * loadvm of a snapshot taken before the tunnel bridge existed fails,
 * like migration, and fails before it rolls the disks back to the
 * snapshot or resets the machine: guest state and disk are untouched.
 */
static void test_tunnel_loadvm_blocked(void)
{
    g_autofree char *img = make_qcow2();
    g_autofree char *out = NULL;
    QTestState *qts;

    if (!img) {
        g_test_skip("QTEST_QEMU_IMG not set");
        return;
    }

    /* The old snapshot: disk content 0xaa, VM state of a plain machine. */
    qts = qtest_initf("-machine q35 "
                      "-drive if=none,id=disk0,file=%s,format=qcow2", img);
    g_free(qtest_hmp(qts, "qemu-io disk0 \"write -q -P 0xaa 0 512\""));
    out = qtest_hmp(qts, "savevm old");
    g_assert_cmpstr(out, ==, "");
    qtest_quit(qts);
    g_clear_pointer(&out, g_free);

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=qcow2 "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,nvme-drive=disk0,nvme-serial=QT1", img);
    /* Guest-visible markers: bus numbers (reset clears them), disk. */
    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    g_free(qtest_hmp(qts, "qemu-io disk0 \"write -q -P 0xbb 0 512\""));

    out = qtest_hmp(qts, "loadvm old");
    g_assert(strstr(out, "non-migratable"));
    g_assert(strstr(out, "usb4-tunnel"));

    g_assert_cmphex(cfg_readl(qts, 0, TP_DEVFN, 0x18), ==, 0x00010100);
    qtest_quit(qts);
    g_assert_cmphex(qcow2_byte0(img), ==, 0xbb);    /* not rolled back */
    unlink(img);
}

/* ---- 64-bit prefetchable window ---- */

#define PREF64_MEM  0x100000000ull
#define MTREE_PREF64_WIN "0000000100000000-00000001000fffff"

/*
 * A populated prefetchable window above 4 GiB (upper 32 base/limit bits
 * set): forwarded while open, all-ones at the same 64-bit address once
 * closed.
 */
static void test_window_pref64(void)
{
    g_autofree char *img = make_img();
    QTestState *qts;

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,nvme-drive=disk0,nvme-serial=QT1,"
                      "settle-ms=200", img);
    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    cfg_writel(qts, 0, TP_DEVFN, find_exp_cap(qts) + 0x18, 0x0100);
    /* Only the prefetchable window: 0x1_0000_0000-0x1_000f_ffff. */
    cfg_writel(qts, 0, TP_DEVFN, 0x20, 0x0000fff0);
    cfg_writel(qts, 0, TP_DEVFN, 0x24, 0x00000000);
    cfg_writel(qts, 0, TP_DEVFN, 0x28, 1);
    cfg_writel(qts, 0, TP_DEVFN, 0x2c, 1);
    cfg_writel(qts, 0, TP_DEVFN, 0x04, 0x0006);
    g_assert_cmphex(cfg_readl(qts, 0, TP_DEVFN, 0x24) & 0xf, ==, 1);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-pref-mem",
                           MTREE_PREF64_WIN));
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-mem", NULL));
    assert_all_ones(qts, PREF64_MEM);

    set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-pref-mem", NULL));
    nvme_map(qts, 1, 0, PREF64_MEM);
    g_assert_cmphex(qtest_readl(qts, PREF64_MEM + NVME_VS), !=, 0);
    g_assert_cmphex(qtest_readl(qts, PREF64_MEM + NVME_VS), !=, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, PREF64_MEM + NVME_CSTS), ==, 0);

    set_hold(qts, true);
    set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "gated"), ==, 1);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-pref-mem",
                           MTREE_PREF64_WIN));
    g_assert_cmphex(qtest_readl(qts, PREF64_MEM + NVME_CSTS), ==,
                    0xffffffff);
    assert_all_ones(qts, PREF64_MEM);
    /*
     * The low 32 bits alone are not decoded. RAM hides address 0 from the
     * CPU, so check the region's own placement, not the flat view.
     */
    g_assert(!mtree_enabled(qts, "usb4-tunnel-gate-ones-pref-mem",
                            "0000000000000000-00000000000fffff"));
    set_hold(qts, false);
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);

    qtest_quit(qts);
    unlink(img);
}

/* ---- dock mode (usb4-device dock=on behind usb4-tunnel-port) ---- */

/* Program bus numbers and check the dock's tree is visible. */
static void dock_check_tree(QTestState *qts)
{
    static const uint32_t ids[] = { 0x00101b36, 0x10d38086, 0x000d1b36 };
    int i;

    /* Upstream switch port (bus 1 dev 0): secondary 2, subordinate 5. */
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0x8232104c);
    cfg_writel(qts, 1, 0, 0x18, 0x00050201);
    for (i = 0; i < 3; i++) {
        /* Downstream port i: secondary/subordinate 3 + i. */
        g_assert_cmphex(cfg_readl(qts, 2, i << 3, 0), ==, 0x8233104c);
        cfg_writel(qts, 2, i << 3, 0x18, 0x00000002 | ((3 + i) << 8) |
                   ((3 + i) << 16));
        g_assert_cmphex(cfg_readl(qts, 3 + i, 0, 0), ==, ids[i]);
    }
}

static void assert_dock_namespace(QTestState *qts, bool present)
{
    /* The removed namespace can retain its backend until RCU finalization. */
    for (int i = 0; i < 200; i++) {
        g_autoptr(QDict) rsp = qtest_qmp(qts, "{'execute': 'query-block'}");
        QList *blocks = qdict_get_qlist(rsp, "return");
        const QListEntry *entry;
        bool found = false;

        QLIST_FOREACH_ENTRY(blocks, entry) {
            QDict *block = qobject_to(QDict, qlist_entry_obj(entry));
            QDict *inserted = qdict_get_qdict(block, "inserted");

            if (inserted &&
                !g_strcmp0(qdict_get_try_str(inserted, "node-name"),
                           "disk0") &&
                qdict_haskey(block, "qdev")) {
                found = true;
            }
        }
        if (found == present) {
            return;
        }
        g_usleep(1000);
    }
    g_error("Dock NVMe namespace did not become %s",
            present ? "attached" : "detached");
}

static void test_dock_pcie(const void *data)
{
    const char *source = data;
    QTestState *qts = qtest_initf(
        "-machine q35 "
        "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
        "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,chassis=1 "
        "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,tunnel-port=tp0,"
        "preos-cm=on "
        "-global usb4-tunnel-port.settle-ms=100 "
        "-device usb4-device,id=dock0,bus=u4.0,dock=on,downstream-ports=3,"
        "x-pcie-slot1='[{\"id\":\"card0.0\",,\"host\":\"test\"},,"
        "{\"id\":\"card0.1\",,\"host\":\"test\"}]',"
        "x-pcie-slot2='[{\"id\":\"card1\",,%s}]'", source);

    for (int i = 0; i < 2; i++) {
        g_assert_true(peripheral_exists(qts, "card0.0"));
        g_assert_true(peripheral_exists(qts, "card0.1"));
        g_assert_true(peripheral_exists(qts, "card1"));
        set_tunnel(qts, "surprise");
        wait_stage(qts, "removed");
        g_assert_false(peripheral_exists(qts, "card0.0"));
        g_assert_false(peripheral_exists(qts, "card0.1"));
        g_assert_false(peripheral_exists(qts, "card1"));
        set_tunnel(qts, "up");
        qtest_clock_step(qts, 1000 * 1000 * 1000);
        wait_stage(qts, "inserted");
    }
    g_assert_true(peripheral_exists(qts, "card1"));
    qtest_quit(qts);
}

static void test_dock_nvme_connection(void)
{
    QTestState *qts = qtest_init(
        "-machine q35 "
        "-blockdev driver=null-co,node-name=disk0,size=16777216 "
        "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,chassis=1 "
        "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,tunnel-port=tp0,"
        "preos-cm=on "
        "-device usb4-device,id=dock0,bus=u4.0,dock=on,drive=disk0,"
        "x-dock-nvme-hotplug=on,x-nvme-disconnected=on");
    g_autoptr(QDict) before = qtest_qmp(qts, "{'execute': 'query-pci'}");
    g_autoptr(QDict) after = NULL;

    assert_dock_namespace(qts, false);
    for (int i = 0; i < 2; i++) {
        qtest_qmp_assert_success(
            qts, "{'execute': 'qom-set', 'arguments': "
            "{'path': 'dock0', 'property': 'x-nvme-disconnected', "
            "'value': false}}");
        assert_dock_namespace(qts, true);
        qtest_qmp_assert_success(
            qts, "{'execute': 'qom-set', 'arguments': "
            "{'path': 'dock0', 'property': 'x-nvme-disconnected', "
            "'value': true}}");
        assert_dock_namespace(qts, false);
    }
    after = qtest_qmp(qts, "{'execute': 'query-pci'}");
    g_assert_true(qobject_is_equal(QOBJECT(before), QOBJECT(after)));
    qtest_quit(qts);
}

static void test_dock(void)
{
    g_autofree char *img = make_img();
    g_autofree char *uimg = make_img();
    QTestState *qts;
    char *st;
    int i;

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-blockdev driver=file,node-name=usbdisk,filename=%s "
                      "-netdev user,id=dnet,restrict=on "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,settle-ms=200 "
                      "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,"
                      "tunnel-port=tp0 "
                      "-device usb4-device,id=dock0,bus=u4.0,port=1,dock=on,"
                      "drive=disk0,serial=QTD,nic-netdev=dnet,"
                      "usb-drive=usbdisk", img, uimg);

    /* Root port: secondary 1, subordinate 5; slot powered on. */
    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00050100);
    cfg_writel(qts, 0, TP_DEVFN, find_exp_cap(qts) + 0x18, 0x0100);

    set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    dock_check_tree(qts);
    st = endpoint_state(qts);
    g_assert(g_str_has_prefix(st, "live"));
    g_free(st);

    /*
     * Down with the deferred stages held: the gate on the tunnel port's
     * secondary bus also closes config access to every bus below the
     * switch.
     */
    set_hold(qts, true);
    set_tunnel(qts, "down");
    g_assert_cmpuint(wait_stage(qts, "gated"), ==, 1);
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0xffffffff);
    for (i = 0; i < 3; i++) {
        g_assert_cmphex(cfg_readl(qts, 2, i << 3, 0), ==, 0xffffffff);
        g_assert_cmphex(cfg_readl(qts, 3 + i, 0, 0), ==, 0xffffffff);
        cfg_writel(qts, 3 + i, 0, 4, 0x6);      /* dropped */
    }

    /* Admin-down is a surprise removal: the whole tree goes. */
    set_hold(qts, false);
    g_assert_cmpuint(wait_stage(qts, "cutoff"), ==, 1);
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert(!peripheral_exists(qts, "tp0-dock1-nvme"));
    g_assert(!peripheral_exists(qts, "tp0-dock1-usb"));

    /* Up again: a fresh dock, with the same drives and netdev. */
    set_tunnel(qts, "up");
    qtest_clock_step(qts, 300 * 1000 * 1000);   /* past settle-ms */
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 2);
    dock_check_tree(qts);
    g_assert(peripheral_exists(qts, "tp0-dock2-usb"));
    for (i = 0; i < 3; i++) {
        g_assert_cmphex(cfg_readl(qts, 3 + i, 0, 4) & 0x6, ==, 0);
    }

    set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 2);
    qtest_quit(qts);
    unlink(img);
    unlink(uimg);
}

/* ---- daisy chain: usb4-device downstream-ports behind the tunnel ---- */

#define DSP_PATH "/machine/peripheral/tp0-sw1-usb4dp1"

static void dsp_set_tunnel(QTestState *qts, const char *state)
{
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'tunnel', "
                             "'value': %s}}", DSP_PATH, state);
}

static void dsp_set_hold(QTestState *qts, bool hold)
{
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'x-hold-deferred', "
                             "'value': %i}}", DSP_PATH, hold);
}

/*
 * usb4-tunnel-port with a usb4-device switch behind it, bus numbers
 * programmed: upstream port (bus 1), downstream port 0 with the NVMe
 * (bus 3), usb4-tunnel-dsp for USB4 port 1 (bus 4, empty).
 */
static QTestState *switch_start(const char *img)
{
    QTestState *qts;

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,settle-ms=200 "
                      "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,"
                      "tunnel-port=tp0 "
                      "-device usb4-device,id=enc0,bus=u4.0,port=1,"
                      "drive=disk0,serial=QTC,downstream-ports=1", img);

    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00050100);
    cfg_writel(qts, 0, TP_DEVFN, find_exp_cap(qts) + 0x18, 0x0100);
    set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);

    /*
     * The device's switch: upstream port (bus 1), downstream port 0 with
     * the NVMe (bus 3), usb4-tunnel-dsp for USB4 port 1 (bus 4, empty).
     */
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, 0x8232104c);
    cfg_writel(qts, 1, 0, 0x18, 0x00050201);
    g_assert_cmphex(cfg_readl(qts, 2, 0, 0), ==, 0x8233104c);
    cfg_writel(qts, 2, 0, 0x18, 0x00030302);
    g_assert_cmphex(cfg_readl(qts, 3, 0, 0), ==, 0x00101b36);
    g_assert_cmphex(cfg_readl(qts, 2, 1 << 3, 0), ==, 0x8233104c);
    cfg_writel(qts, 2, 1 << 3, 0x18, 0x00040402);
    g_assert(peripheral_exists(qts, "tp0-sw1-usb4dp1"));
    g_assert_cmphex(cfg_readl(qts, 4, 0, 0), ==, 0xffffffff);
    return qts;
}

static void test_chain_switch(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = switch_start(img);

    /*
     * Memory windows: 0xe0000000-0xe01fffff through the tunnel port and
     * the switch's upstream port, the upper half through the DSP.
     */
    bridge_windows(qts, 0, TP_DEVFN, 0xe010e000);
    bridge_windows(qts, 1, 0, 0xe010e000);
    bridge_windows(qts, 2, 1 << 3, 0xe010e010);
    assert_all_ones(qts, WIN_MEM + 0x100000);     /* DSP gate closed */

    /* Chained tunnel up (forced): an endpoint behind the DSP. */
    cfg_writel(qts, 2, 1 << 3, 0x90 + 0x18, 0x0100);
    dsp_set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    g_assert_cmphex(cfg_readl(qts, 4, 0, 0), ==, 0x00101b36);
    nvme_map(qts, 4, 0, WIN_MEM + 0x100000);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + 0x100000 + NVME_CSTS), ==, 0);

    /* Chained tunnel down: only the DSP's gate closes. */
    dsp_set_hold(qts, true);
    dsp_set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "gated"), ==, 1);
    g_assert_cmphex(cfg_readl(qts, 4, 0, 0), ==, 0xffffffff);
    g_assert_cmphex(cfg_readl(qts, 3, 0, 0), ==, 0x00101b36);
    g_assert_cmphex(qtest_readl(qts, WIN_MEM + 0x100000 + NVME_CSTS), ==,
                    0xffffffff);
    assert_all_ones(qts, WIN_MEM + 0x100000);

    /* The outer tunnel goes: the switch and the DSP with it. */
    set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert(!peripheral_exists(qts, "tp0-sw1-usb4dp1"));
    g_assert(!peripheral_exists(qts, "tp0-sw1-nvme"));

    qtest_quit(qts);
    unlink(img);
}

#define DSP_MEM     (WIN_MEM + 0x100000)
#define MTREE_DSP_WIN "00000000e0100000-00000000e01fffff"

/* Windows down to the DSP, its slot powered and its tunnel up. */
static void chain_dsp_up(QTestState *qts, uint64_t gen)
{
    bridge_windows(qts, 0, TP_DEVFN, 0xe010e000);
    bridge_windows(qts, 1, 0, 0xe010e000);
    bridge_windows(qts, 2, 1 << 3, 0xe010e010);
    cfg_writel(qts, 2, 1 << 3, 0x90 + 0x18, 0x0100);
    dsp_set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, gen);
    nvme_map(qts, 4, 0, DSP_MEM);
    g_assert_cmphex(qtest_readl(qts, DSP_MEM + NVME_CSTS), ==, 0);
}

/*
 * The outer tunnel's gate closes while the DSP's stays open: the nested
 * endpoint is cut off at the tunnel port, reads all-ones there, and its
 * config space reads all-ones too.
 */
static void test_chain_nested_gate(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = switch_start(img);

    chain_dsp_up(qts, 1);
    set_hold(qts, true);
    set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "gated"), ==, 1);
    g_assert(peripheral_exists(qts, "tp0-sw1-usb4dp1"));
    /* The DSP's own gate is still open: its stand-ins stay off. */
    g_assert(!mtree_line(qts, MTREE_DSP_WIN, "usb4-tunnel-gate-ones"));
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-mem",
                           "00000000e0000000-00000000e01fffff"));
    g_assert_cmphex(qtest_readl(qts, DSP_MEM + NVME_CSTS), ==, 0xffffffff);
    assert_all_ones(qts, DSP_MEM);
    g_assert_cmphex(cfg_readl(qts, 4, 0, 0), ==, 0xffffffff);
    qtest_writel(qts, DSP_MEM + NVME_CC, 1);         /* dropped */

    set_hold(qts, false);
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert(!peripheral_exists(qts, "tp0-sw1-usb4dp1"));
    assert_all_ones(qts, DSP_MEM);
    qtest_quit(qts);
    unlink(img);
}

/* Secondary bus reset from the switch's upstream port: resets the DSP. */
static void chain_sbr(QTestState *qts)
{
    cfg_writel(qts, 1, 0, 0x3c, 0x00400000);
    cfg_writel(qts, 1, 0, 0x3c, 0);
}

/*
 * A usb4-tunnel-dsp reset (secondary bus reset above it) rebuilds its
 * mappings: no stale all-ones with the gate closed, no stale forwarding
 * alias with the gate open.
 */
static void test_chain_dsp_reset(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = switch_start(img);

    /* Closed. */
    bridge_windows(qts, 0, TP_DEVFN, 0xe010e000);
    bridge_windows(qts, 1, 0, 0xe010e000);
    bridge_windows(qts, 2, 1 << 3, 0xe010e010);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-mem", MTREE_DSP_WIN));
    assert_all_ones(qts, DSP_MEM);
    chain_sbr(qts);
    g_assert(!mtree_line(qts, MTREE_DSP_WIN, "usb4-tunnel-gate-ones"));
    g_assert_cmphex(qtest_readl(qts, DSP_MEM + NVME_CSTS), ==, 0);

    /* Open. */
    cfg_writel(qts, 2, 1 << 3, 0x18, 0x00040402);
    chain_dsp_up(qts, 1);
    g_assert(mtree_line(qts, MTREE_DSP_WIN, MTREE_ALIAS_MEM));
    chain_sbr(qts);
    g_assert(!mtree_line(qts, MTREE_DSP_WIN, MTREE_ALIAS_MEM));
    g_assert(!mtree_line(qts, MTREE_DSP_WIN, "usb4-tunnel-gate-ones"));
    g_assert_cmphex(qtest_readl(qts, DSP_MEM + NVME_CSTS), ==, 0);

    qtest_quit(qts);
    unlink(img);
}

/* Function Level Reset of the DSP (it advertises FLR, as xio3130 does). */
static void chain_dsp_flr(QTestState *qts)
{
    cfg_writel(qts, 2, 1 << 3, 0x90 + 0x08, 0x8000);
}

#define MTREE_LOW_MEM "0000000000000000-00000000000fffff"
#define MTREE_LOW_IO "0000000000000000-0000000000000fff"

/*
 * An FLR of a usb4-tunnel-dsp clears its windows and, last, its Command
 * register (pci_device_reset() runs the device reset before the generic
 * PCI reset). The mappings follow the final state: decoding is off, so
 * no forwarding alias over the cleared (zero) windows with the gate open
 * and no all-ones stand-ins with it closed.
 */
static void test_chain_dsp_flr(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = switch_start(img);

    /* Closed. */
    bridge_windows(qts, 0, TP_DEVFN, 0xe010e000);
    bridge_windows(qts, 1, 0, 0xe010e000);
    bridge_windows(qts, 2, 1 << 3, 0xe010e010);
    g_assert(mtree_enabled(qts, "usb4-tunnel-gate-ones-mem", MTREE_DSP_WIN));
    chain_dsp_flr(qts);
    g_assert_cmphex(cfg_readl(qts, 2, 1 << 3, 0x04) & 0xffff, ==, 0);
    g_assert(!mtree_line(qts, MTREE_DSP_WIN, "usb4-tunnel-gate-ones"));
    g_assert(!mtree_line(qts, MTREE_LOW_MEM, "usb4-tunnel-gate-ones"));
    g_assert(!mtree_line(qts, MTREE_LOW_IO, "usb4-tunnel-gate-ones"));

    /* Open. */
    cfg_writel(qts, 2, 1 << 3, 0x18, 0x00040402);
    chain_dsp_up(qts, 1);
    g_assert(mtree_line(qts, MTREE_DSP_WIN, MTREE_ALIAS_MEM));
    chain_dsp_flr(qts);
    g_assert_cmphex(cfg_readl(qts, 2, 1 << 3, 0x04) & 0xffff, ==, 0);
    g_assert(!mtree_line(qts, MTREE_DSP_WIN, MTREE_ALIAS_MEM));
    g_assert(!mtree_line(qts, MTREE_LOW_MEM, MTREE_ALIAS_MEM));
    g_assert(!mtree_line(qts, MTREE_LOW_IO, "alias pci_bridge_io"));
    g_assert(!mtree_line(qts, MTREE_LOW_MEM, "usb4-tunnel-gate-ones"));
    g_assert_cmphex(qtest_readl(qts, DSP_MEM + NVME_CSTS), ==, 0);

    qtest_quit(qts);
    unlink(img);
}

/* ---- Data Link Layer State Changed on hot insertion and reset ---- */

#define SLTCTL_HPIE     (1u << 5)
#define SLTCTL_PWR_IND_ON 0x0100u
#define SLTCTL_DLLSCE   (1u << 12)
#define SLTSTA_PDC      (1u << 3)
#define SLTSTA_DLLSC    (1u << 8)
#define SLTSTA_EVENTS   0x011fu     /* RW1C status bits (ABP..DLLSC) */
#define LNKSTA_DLLLA    (1u << 13)

/* Slot Status of the slot at @bus/@devfn (PCI Express capability @exp). */
static uint16_t slot_status(QTestState *qts, int bus, int devfn, int exp)
{
    return cfg_readl(qts, bus, devfn, exp + 0x18) >> 16;
}

/*
 * Only link-change interrupts: Hot-Plug Interrupt Enable and Data Link
 * Layer State Changed Enable, no Presence Detect Changed or Attention
 * Button Pressed enables (what pciehp leaves on a port with an
 * attention button, docs/LINUX-TEST.md). Slot powered, indicator on.
 */
static void slot_link_irq_only(QTestState *qts, int bus, int devfn, int exp)
{
    cfg_writel(qts, bus, devfn, exp + 0x18,
               SLTCTL_PWR_IND_ON | SLTCTL_HPIE | SLTCTL_DLLSCE);
}

/*
 * Acknowledge the pending slot events (RW1C) with a 16-bit write to Slot
 * Status only: a Slot Control write would complete a command, and the
 * port ignores a write that also clears events which were not pending.
 */
static void slot_ack(QTestState *qts, int bus, int devfn, int exp)
{
    uint16_t sta = slot_status(qts, bus, devfn, exp) & SLTSTA_EVENTS;

    qtest_outl(qts, 0xcf8, cfg_addr(bus, devfn, exp + 0x18));
    qtest_outw(qts, 0xcfc + 2, sta);
    g_assert_cmphex(slot_status(qts, bus, devfn, exp) & SLTSTA_EVENTS, ==,
                    0);
}

static bool link_active(QTestState *qts, int bus, int devfn, int exp)
{
    return (cfg_readl(qts, bus, devfn, exp + 0x10) >> 16) & LNKSTA_DLLLA;
}

/*
 * Hot insertion on the tunnel root port signals the link coming up as
 * DLLSC (PCIe Base 4.0 7.5.3.11), so a guest with only link-change
 * interrupts enabled sees it; so does a reinsertion after a surprise
 * removal.
 */
static void test_port_dllsc_insert(void)
{
    g_autofree char *img = make_img();
    QTestState *qts;
    int exp;

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,nvme-drive=disk0,nvme-serial=QTL,"
                      "settle-ms=200", img);
    exp = find_exp_cap(qts);
    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    slot_link_irq_only(qts, 0, TP_DEVFN, exp);
    g_assert_cmphex(slot_status(qts, 0, TP_DEVFN, exp) & SLTSTA_DLLSC, ==, 0);

    set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    g_assert(link_active(qts, 0, TP_DEVFN, exp));
    g_assert_cmphex(slot_status(qts, 0, TP_DEVFN, exp) & SLTSTA_DLLSC, ==,
                    SLTSTA_DLLSC);
    slot_ack(qts, 0, TP_DEVFN, exp);

    set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert(!link_active(qts, 0, TP_DEVFN, exp));
    g_assert_cmphex(slot_status(qts, 0, TP_DEVFN, exp) & SLTSTA_DLLSC, ==,
                    SLTSTA_DLLSC);
    slot_ack(qts, 0, TP_DEVFN, exp);

    set_tunnel(qts, "up");
    qtest_clock_step(qts, 300 * 1000 * 1000);   /* past settle-ms */
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 2);
    g_assert(link_active(qts, 0, TP_DEVFN, exp));
    g_assert_cmphex(slot_status(qts, 0, TP_DEVFN, exp) & SLTSTA_DLLSC, ==,
                    SLTSTA_DLLSC);
    qtest_quit(qts);
    unlink(img);
}

#define SLTCTL_PWR_IND_OFF 0x0300u
#define SLTCTL_PCC      (1u << 10)
#define SLTSTA_ABP      (1u << 0)

/* Bitmask of the asserted q35 PIRQ inputs (IOAPIC GSIs 16 to 23). */
static unsigned pirq_level(QTestState *qts)
{
    unsigned m = 0;

    for (int i = 0; i < 8; i++) {
        m |= qtest_get_irq(qts, 16 + i) << i;
    }
    return m;
}

/*
 * The tunnel root port without MSI signals its hot-plug interrupt on
 * INTx (PCIe Base 4.0 6.7.3.4), a level that follows the pending,
 * enabled slot events. With only HPIE and DLLSCE enabled it goes up on
 * insertion, surprise removal and reinsertion, and down when the guest
 * clears DLLSC.
 *
 * Then the already-pending path: an orderly removal (eject request, the
 * guest powers the slot off) leaves Attention Button Pressed and
 * Presence Detect Changed set and reports no link change. A reinsertion
 * that finds both still pending has no new presence event to signal,
 * but the link coming up is new, and that alone must raise the line.
 */
static void test_port_dllsc_intx(void)
{
    g_autofree char *img = make_img();
    QTestState *qts;
    unsigned line;
    int exp;

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,nvme-drive=disk0,nvme-serial=QTL,"
                      "settle-ms=200,orderly-admin-down=on", img);
    qtest_irq_intercept_in(qts, "ioapic");
    exp = find_exp_cap(qts);
    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    slot_link_irq_only(qts, 0, TP_DEVFN, exp);
    g_assert_cmphex(pirq_level(qts), ==, 0);

    set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    line = pirq_level(qts);
    g_assert_cmphex(line, !=, 0);
    g_assert_cmphex(line & (line - 1), ==, 0);      /* one INTx line */
    slot_ack(qts, 0, TP_DEVFN, exp);
    g_assert_cmphex(pirq_level(qts), ==, 0);

    set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert_cmphex(pirq_level(qts), ==, line);
    slot_ack(qts, 0, TP_DEVFN, exp);
    g_assert_cmphex(pirq_level(qts), ==, 0);

    set_tunnel(qts, "up");
    qtest_clock_step(qts, 300 * 1000 * 1000);   /* past settle-ms */
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 2);
    g_assert_cmphex(pirq_level(qts), ==, line);
    slot_ack(qts, 0, TP_DEVFN, exp);
    g_assert_cmphex(pirq_level(qts), ==, 0);

    /* orderly removal: the guest answers the eject by powering off */
    set_tunnel(qts, "down");
    g_assert_cmpuint(wait_stage(qts, "eject-requested"), ==, 2);
    g_assert_cmphex(slot_status(qts, 0, TP_DEVFN, exp) & SLTSTA_ABP, ==,
                    SLTSTA_ABP);
    g_assert_cmphex(pirq_level(qts), ==, 0);        /* ABPE is off */
    cfg_writel(qts, 0, TP_DEVFN, exp + 0x18, SLTCTL_PWR_IND_OFF |
               SLTCTL_PCC | SLTCTL_HPIE | SLTCTL_DLLSCE);
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 2);
    g_assert(!link_active(qts, 0, TP_DEVFN, exp));
    g_assert_cmphex(slot_status(qts, 0, TP_DEVFN, exp) &
                    (SLTSTA_ABP | SLTSTA_PDC | SLTSTA_DLLSC), ==,
                    SLTSTA_ABP | SLTSTA_PDC);
    g_assert_cmphex(pirq_level(qts), ==, 0);

    /* slot powered again, PDC and ABP left pending: the link change */
    slot_link_irq_only(qts, 0, TP_DEVFN, exp);
    g_assert_cmphex(pirq_level(qts), ==, 0);
    set_tunnel(qts, "up");
    qtest_clock_step(qts, 300 * 1000 * 1000);   /* past settle-ms */
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 3);
    g_assert(link_active(qts, 0, TP_DEVFN, exp));
    g_assert_cmphex(slot_status(qts, 0, TP_DEVFN, exp) & SLTSTA_DLLSC, ==,
                    SLTSTA_DLLSC);
    g_assert_cmphex(pirq_level(qts), ==, line);
    slot_ack(qts, 0, TP_DEVFN, exp);
    g_assert_cmphex(pirq_level(qts), ==, 0);
    qtest_quit(qts);
    unlink(img);
}

#define DSP_DEVFN       (1 << 3)
#define DSP_MSI         0x70        /* xio3130 MSI capability */
#define DSP_EXP         0x90        /* xio3130 PCI Express capability */
#define MSI_ADDR        0x00200000u /* guest RAM: catches the MSI write */
#define MSI_DATA        0x4242u

/*
 * Point the chained DSP's MSI at guest RAM and enable bus mastering on
 * the path up (tunnel port, switch upstream port, DSP): a hot-plug
 * interrupt then shows up as MSI_DATA at MSI_ADDR.
 */
static void dsp_msi_to_ram(QTestState *qts)
{
    uint32_t cmd;

    cmd = cfg_readl(qts, 0, TP_DEVFN, 0x04) & 0xffff;
    cfg_writel(qts, 0, TP_DEVFN, 0x04, cmd | 0x4);
    cmd = cfg_readl(qts, 1, 0, 0x04) & 0xffff;
    cfg_writel(qts, 1, 0, 0x04, cmd | 0x4);
    cmd = cfg_readl(qts, 2, DSP_DEVFN, 0x04) & 0xffff;
    cfg_writel(qts, 2, DSP_DEVFN, 0x04, cmd | 0x4);
    g_assert_cmphex(cfg_readl(qts, 2, DSP_DEVFN, DSP_MSI) & 0xff, ==, 0x05);
    cfg_writel(qts, 2, DSP_DEVFN, DSP_MSI + 4, MSI_ADDR);
    cfg_writel(qts, 2, DSP_DEVFN, DSP_MSI + 8, 0);      /* 64-bit address */
    cfg_writel(qts, 2, DSP_DEVFN, DSP_MSI + 12, MSI_DATA);
    cfg_writel(qts, 2, DSP_DEVFN, DSP_MSI,
               (cfg_readl(qts, 2, DSP_DEVFN, DSP_MSI) & 0xffff) | (1u << 16));
    qtest_writel(qts, MSI_ADDR, 0);
}

/*
 * Count the DSP's MSI writes step by step: before each step the message
 * data gets a value of its own (MSI_DATA plus a sequence number) and the
 * target is cleared, so a message seen after the step was written in
 * it, not left over from an earlier one. dsp_msi_written() returns the
 * number of messages the step wrote (0 or 1: a step is one slot event).
 */
static unsigned dsp_msi_seq;

static void dsp_msi_arm(QTestState *qts)
{
    dsp_msi_seq++;
    cfg_writel(qts, 2, DSP_DEVFN, DSP_MSI + 12, MSI_DATA + dsp_msi_seq);
    qtest_writel(qts, MSI_ADDR, 0);
}

static unsigned dsp_msi_written(QTestState *qts)
{
    uint32_t v = qtest_readl(qts, MSI_ADDR) & 0xffff;

    g_assert(v == 0 || v == MSI_DATA + dsp_msi_seq);
    return v != 0;
}

/*
 * The same on a usb4-tunnel-dsp of a device router, checked down to the
 * interrupt: with only HPIE and DLLSCE enabled, insertion, surprise
 * removal and reinsertion each raise the slot's MSI, as a distinct
 * write. MSI is sent on the transition to an interrupt being pending
 * (PCIe Base 4.0 6.7.3.4): an acknowledgment sends nothing, and neither
 * does a link change while DLLSC is still pending.
 */
static void test_chain_dsp_dllsc_insert(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = switch_start(img);
    unsigned msgs = 0;

    g_assert_cmphex(cfg_readl(qts, 2, DSP_DEVFN, DSP_EXP) & 0xff, ==, 0x10);
    dsp_msi_seq = 0;
    dsp_msi_to_ram(qts);
    dsp_msi_arm(qts);
    slot_link_irq_only(qts, 2, DSP_DEVFN, DSP_EXP);
    g_assert_cmpuint(dsp_msi_written(qts), ==, 0);

    dsp_msi_arm(qts);
    dsp_set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    g_assert(link_active(qts, 2, DSP_DEVFN, DSP_EXP));
    g_assert_cmphex(slot_status(qts, 2, DSP_DEVFN, DSP_EXP) & SLTSTA_DLLSC,
                    ==, SLTSTA_DLLSC);
    msgs += dsp_msi_written(qts);
    g_assert_cmpuint(msgs, ==, 1);
    dsp_msi_arm(qts);
    slot_ack(qts, 2, DSP_DEVFN, DSP_EXP);
    g_assert_cmpuint(dsp_msi_written(qts), ==, 0);

    dsp_msi_arm(qts);
    dsp_set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert(!link_active(qts, 2, DSP_DEVFN, DSP_EXP));
    g_assert_cmphex(slot_status(qts, 2, DSP_DEVFN, DSP_EXP) & SLTSTA_DLLSC,
                    ==, SLTSTA_DLLSC);
    msgs += dsp_msi_written(qts);
    g_assert_cmpuint(msgs, ==, 2);

    /* reinsertion with the removal's DLLSC still pending: no new MSI */
    dsp_msi_arm(qts);
    dsp_set_tunnel(qts, "up");
    qtest_clock_step(qts, 2500ll * 1000 * 1000);   /* past settle-ms */
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 2);
    g_assert(link_active(qts, 2, DSP_DEVFN, DSP_EXP));
    g_assert_cmphex(slot_status(qts, 2, DSP_DEVFN, DSP_EXP) & SLTSTA_DLLSC,
                    ==, SLTSTA_DLLSC);
    g_assert_cmpuint(dsp_msi_written(qts), ==, 0);
    dsp_msi_arm(qts);
    slot_ack(qts, 2, DSP_DEVFN, DSP_EXP);
    g_assert_cmpuint(dsp_msi_written(qts), ==, 0);

    /* with everything acknowledged the next link change interrupts */
    dsp_msi_arm(qts);
    dsp_set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 2);
    g_assert_cmphex(slot_status(qts, 2, DSP_DEVFN, DSP_EXP) & SLTSTA_DLLSC,
                    ==, SLTSTA_DLLSC);
    msgs += dsp_msi_written(qts);
    g_assert_cmpuint(msgs, ==, 3);
    qtest_quit(qts);
    unlink(img);
}

/*
 * A surprise removal the guest never acknowledged leaves DLLSC (and
 * PDC) pending; a secondary bus reset above the DSP resets its slot and
 * clears every slot event, the link change included (PCIe Base 4.0
 * 7.5.3.11: RW1C status bits default to 0).
 */
static void test_chain_dsp_dllsc_reset(void)
{
    g_autofree char *img = make_img();
    QTestState *qts = switch_start(img);

    slot_link_irq_only(qts, 2, DSP_DEVFN, DSP_EXP);
    dsp_set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    slot_ack(qts, 2, DSP_DEVFN, DSP_EXP);
    dsp_set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert_cmphex(slot_status(qts, 2, DSP_DEVFN, DSP_EXP) &
                    (SLTSTA_DLLSC | SLTSTA_PDC), ==,
                    SLTSTA_DLLSC | SLTSTA_PDC);

    chain_sbr(qts);
    g_assert_cmphex(slot_status(qts, 2, DSP_DEVFN, DSP_EXP) & SLTSTA_EVENTS,
                    ==, 0);
    qtest_quit(qts);
    unlink(img);
}

static void dev_del(QTestState *qts, const char *id)
{
    qtest_qmp_assert_success(qts, "{'execute': 'device_del', 'arguments': "
                             "{'id': %s}}", id);
}

static char *qom_get_str(QTestState *qts, const char *path,
                         const char *prop)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': %s}}", path, prop);
    char *v = g_strdup(qdict_get_str(rsp, "return"));

    qobject_unref(rsp);
    return v;
}

/*
 * A switch downstream port (usb4-tunnel-dsp) whose removal was held
 * while its usb4-device was deleted and re-created with the same id on
 * another host port must not unregister the replacement's tunnel target.
 */
static void test_chain_stale_dsp(void)
{
    g_autofree char *img = make_img();
    g_autofree char *img1 = make_img();
    QTestState *qts;
    char *v;

    qts = qtest_initf("-machine q35 "
                      "-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off "
                      "-drive if=none,id=disk0,file=%s,format=raw "
                      "-drive if=none,id=disk1,file=%s,format=raw "
                      "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                      "chassis=1,settle-ms=200 "
                      "-device usb4-tunnel-port,id=tp1,bus=pcie.0,addr=0x5,"
                      "chassis=2,settle-ms=200 "
                      "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,"
                      "tunnel-port=tp0,tunnel-port2=tp1 "
                      "-device usb4-device,id=X,bus=u4.0,port=1,"
                      "drive=disk0,serial=QTS,downstream-ports=1", img, img1);

    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00050100);
    cfg_writel(qts, 0, TP_DEVFN, find_exp_cap(qts) + 0x18, 0x0100);
    set_tunnel(qts, "up");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    v = qom_get_str(qts, "/machine/peripheral/X", "x-pcie-down");
    g_assert_cmpstr(v, ==, "/machine/peripheral/tp0-sw1-usb4dp1");
    g_free(v);

    /*
     * tp0's switch stays (held) while X moves to host port 2, with another
     * drive: the held endpoint still owns disk0.
     */
    set_hold(qts, true);
    set_tunnel(qts, "surprise");
    g_assert_cmpuint(wait_stage(qts, "gated"), ==, 1);
    dev_del(qts, "X");
    qtest_qmp_assert_success(qts, "{'execute': 'device_add', 'arguments': "
                             "{'driver': 'usb4-device', 'id': 'X', "
                             "'bus': 'u4.0', 'port': 2, 'drive': 'disk1', "
                             "'serial': 'QTS', 'downstream-ports': 1}}");
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': '/machine/peripheral/tp1', "
                             "'property': 'tunnel', 'value': 'up'}}");
    g_assert_cmpuint(wait_stage(qts, "inserted"), ==, 1);
    v = qom_get_str(qts, "/machine/peripheral/X", "x-pcie-down");
    g_assert_cmpstr(v, ==, "/machine/peripheral/tp1-sw1-usb4dp1");
    g_free(v);

    /* The old switch goes; the replacement keeps its registration. */
    set_hold(qts, false);
    g_assert_cmpuint(wait_stage(qts, "removed"), ==, 1);
    g_assert(!peripheral_exists(qts, "tp0-sw1-usb4dp1"));
    v = qom_get_str(qts, "/machine/peripheral/X", "x-pcie-down");
    g_assert_cmpstr(v, ==, "/machine/peripheral/tp1-sw1-usb4dp1");
    g_free(v);

    qtest_quit(qts);
    unlink(img);
    unlink(img1);
}

/* ---- usb4-device daisy-chain lifecycle ---- */

static QTestState *chain_start(const char *extra)
{
    return qtest_initf("-machine q35 "
                       "-device usb4-host,id=u4,bus=pcie.0,addr=0x4 "
                       "-device usb4-device,id=A,bus=u4.0,port=2,"
                       "serial=A,downstream-ports=1 "
                       "-device usb4-device,id=B,bus=u4.0,parent=A,port=1,"
                       "serial=B,downstream-ports=1 %s", extra);
}

/* Re-adding a deleted router below its own orphan is refused. */
static void test_chain_cycle(void)
{
    QTestState *qts = chain_start("");
    QDict *rsp;

    dev_del(qts, "A");
    rsp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                    "{'driver': 'usb4-device', 'id': 'A', 'bus': 'u4.0', "
                    "'parent': 'B', 'port': 1, 'downstream-ports': 1}}");
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);
    /* Still alive, and A can come back where it was. */
    qtest_qmp_assert_success(qts, "{'execute': 'device_add', 'arguments': "
                             "{'driver': 'usb4-device', 'id': 'A', "
                             "'bus': 'u4.0', 'port': 2, "
                             "'downstream-ports': 1}}");
    qtest_quit(qts);
}

static bool dev_attached(QTestState *qts, const char *id)
{
    g_autofree char *path = g_strdup_printf("/machine/peripheral/%s", id);
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': 'x-attached'}}", path);
    bool on = qdict_get_bool(rsp, "return");

    qobject_unref(rsp);
    return on;
}

/*
 * A failed re-add of an orphan's parent must not leave the orphan bound
 * to the freed object: once there is room again, a successful re-add
 * adopts and plugs it.
 */
static void test_chain_failed_adopt(void)
{
    GString *s = g_string_new("");
    QTestState *qts;
    QDict *rsp;
    int i;

    /* Port 1: X, X1..X3, Y1..Y9 below them, Z1..Z3 below Y1 (16). */
    g_string_append(s, "-device usb4-device,id=X,bus=u4.0,port=1,"
                    "downstream-ports=3 ");
    for (i = 1; i <= 3; i++) {
        g_string_append_printf(s, "-device usb4-device,id=X%d,bus=u4.0,"
                               "parent=X,port=%d,downstream-ports=3 ", i, i);
    }
    for (i = 1; i <= 9; i++) {
        g_string_append_printf(s, "-device usb4-device,id=Y%d,bus=u4.0,"
                               "parent=X%d,port=%d,downstream-ports=3 ",
                               i, (i + 2) / 3, (i - 1) % 3 + 1);
    }
    qts = chain_start(s->str);
    g_string_free(s, true);
    /* With A and B present there is room for only 1 + 3 + 9. */
    g_assert(dev_attached(qts, "B"));
    dev_del(qts, "A");
    g_assert(!dev_attached(qts, "B"));
    for (i = 1; i <= 3; i++) {
        g_autofree char *id = g_strdup_printf("Z%d", i);
        QDict *args = qdict_new();

        qdict_put_str(args, "driver", "usb4-device");
        qdict_put_str(args, "id", id);
        qdict_put_str(args, "bus", "u4.0");
        qdict_put_str(args, "parent", "Y1");
        qdict_put_int(args, "port", i);
        qtest_qmp_assert_success(qts, "{'execute': 'device_add', "
                                 "'arguments': %p}", args);
    }
    /* 16 routers: A cannot attach, its realize fails. */
    rsp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                    "{'driver': 'usb4-device', 'id': 'A', 'bus': 'u4.0', "
                    "'port': 2, 'downstream-ports': 1}}");
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);
    /* Room for A and B again: the re-add plugs both. */
    dev_del(qts, "Z2");
    dev_del(qts, "Z3");
    qtest_qmp_assert_success(qts, "{'execute': 'device_add', 'arguments': "
                             "{'driver': 'usb4-device', 'id': 'A', "
                             "'bus': 'u4.0', 'port': 2, "
                             "'downstream-ports': 1}}");
    g_assert(dev_attached(qts, "A"));
    g_assert(dev_attached(qts, "B"));
    qtest_quit(qts);
}

/*
 * preos-cm=on (docs/USB4-HOSTS.md): the endpoint of a tunnel the emulated
 * firmware CM built is on the bus, powered, before the guest runs,
 * whatever the device order and also after a later machine reset.
 */
/* Device order host -> device router -> tunnel port (review 3 #1a) */
static QTestState *preos_start(const char *model)
{
    const char *tp = "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,"
                     "chassis=1,settle-ms=200";
    g_autofree char *host = g_strdup_printf(
        "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,tunnel-port=tp0,"
        "preos-cm=on,host-model=%s", model);
    const char *dev = "-device usb4-device,id=d0,bus=u4.0,port=1,"
                      "drive=disk0,serial=QTPREOS";

    return qtest_initf("-machine q35 -global ICH9-LPC.acpi-pci-hotplug-"
                       "with-bridge-support=off -drive if=none,id=disk0,"
                       "file=null-co://,format=raw %s %s %s",
                       host, dev, tp);
}

static bool preos_nvme_visible(QTestState *qts)
{
    g_autofree char *st = endpoint_state(qts);
    int exp = find_exp_cap(qts);
    uint16_t sltctl = cfg_readl(qts, 0, TP_DEVFN, exp + 0x18) & 0xffff;

    cfg_writel(qts, 0, TP_DEVFN, 0x18, 0x00010100);
    return strstr(st, "gate=open") && !(sltctl & (1u << 10)) &&
           cfg_readl(qts, 1, 0, 0) == 0x00101b36;
}

/* The OS driver touches the host interface: the firmware CM is done. */
static void preos_os_takeover(QTestState *qts)
{
    int devfn = 4 << 3;

    cfg_writel(qts, 0, devfn, 0x10, 0xe0000000);
    cfg_writel(qts, 0, devfn, 0x14, 0);
    cfg_writel(qts, 0, devfn, 0x04, 0x6);
    qtest_readl(qts, 0xe0000000);
}

static void test_preos_order_model(const char *model)
{
    QTestState *qts = preos_start(model);

    g_assert_true(preos_nvme_visible(qts));
    qtest_quit(qts);
}

static void test_preos_order(void)
{
    test_preos_order_model("minimal");
    test_preos_order_model("intel-adl");
}

static void test_preos_reset_model(const char *model)
{
    QTestState *qts = qtest_initf(
        "-machine q35 -global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
        "support=off -drive if=none,id=disk0,file=null-co://,format=raw "
        "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,chassis=1,"
        "settle-ms=200 -device usb4-host,id=u4,bus=pcie.0,addr=0x4,"
        "tunnel-port=tp0,preos-cm=on,host-model=%s", model);

    preos_os_takeover(qts);
    qtest_qmp_device_add(qts, "usb4-device", "d0",
                         "{'bus': 'u4.0', 'port': 1, 'drive': 'disk0', "
                         "'serial': 'QTPREOS'}");
    qtest_qmp_assert_success(qts, "{'execute': 'system_reset'}");
    qtest_qmp_eventwait(qts, "RESET");
    g_assert_true(preos_nvme_visible(qts));
    qtest_quit(qts);
}

static void test_preos_reset(void)
{
    test_preos_reset_model("minimal");
    test_preos_reset_model("intel-adl");
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/usb4-tunnel-port/preos-order", test_preos_order);
    qtest_add_func("/usb4-tunnel-port/preos-reset", test_preos_reset);
    qtest_add_func("/usb4-tunnel-port/force-tunnel", test_force_tunnel);
    qtest_add_func("/usb4-tunnel-bridge/slot-enable", test_bridge_slot_enable);
    qtest_add_func("/usb4-tunnel-bridge/autoenable", test_bridge_autoenable);
    qtest_add_func("/usb4-tunnel-port/poweroff-deferred",
                   test_slot_poweroff_deferred);
    qtest_add_func("/usb4-tunnel-port/poweron-cc", test_slot_poweron_cc);
    qtest_add_func("/usb4-tunnel-bridge/disable-deferred",
                   test_bridge_disable_deferred);
    qtest_add_data_func("/usb4-tunnel-port/dock-pcie", "\"host\":\"test\"",
                        test_dock_pcie);
    /* The nil UUID denotes a test instance only under qtest. */
    qtest_add_data_func("/usb4-tunnel-port/dock-mdev",
                        "\"sysfsdev\":\"/sys/bus/mdev/devices/"
                        "00000000-0000-0000-0000-000000000000\"",
                        test_dock_pcie);
    qtest_add_func("/usb4-tunnel-port/dock", test_dock);
    qtest_add_func("/usb4-tunnel-port/dock-nvme-connection",
                   test_dock_nvme_connection);
    qtest_add_func("/usb4-tunnel-port/window-all-ones",
                   test_window_all_ones);
    qtest_add_func("/usb4-tunnel-bridge/window-all-ones",
                   test_bridge_window_all_ones);
    qtest_add_func("/usb4-tunnel-bridge/ones-fallback",
                   test_bridge_ones_fallback);
    qtest_add_func("/usb4-tunnel-port/ones-fallback",
                   test_port_ones_fallback);
    qtest_add_func("/usb4-tunnel-port/reset-windows",
                   test_port_reset_windows);
    qtest_add_func("/usb4-tunnel-bridge/reset-windows",
                   test_bridge_reset_windows);
    qtest_add_func("/usb4-tunnel/unmigratable", test_tunnel_unmigratable);
    qtest_add_func("/usb4-tunnel/loadvm-blocked",
                   test_tunnel_loadvm_blocked);
    qtest_add_func("/usb4-tunnel-port/window-pref64", test_window_pref64);
    qtest_add_func("/usb4-tunnel-port/chain-switch", test_chain_switch);
    qtest_add_func("/usb4-tunnel-port/chain-nested-gate",
                   test_chain_nested_gate);
    qtest_add_func("/usb4-tunnel-dsp/reset-windows", test_chain_dsp_reset);
    qtest_add_func("/usb4-tunnel-dsp/flr-windows", test_chain_dsp_flr);
    qtest_add_func("/usb4-tunnel-port/dllsc-insert", test_port_dllsc_insert);
    qtest_add_func("/usb4-tunnel-port/dllsc-intx", test_port_dllsc_intx);
    qtest_add_func("/usb4-tunnel-dsp/dllsc-insert",
                   test_chain_dsp_dllsc_insert);
    qtest_add_func("/usb4-tunnel-dsp/dllsc-reset", test_chain_dsp_dllsc_reset);
    qtest_add_func("/usb4-device/chain-cycle", test_chain_cycle);
    qtest_add_func("/usb4-device/chain-failed-adopt",
                   test_chain_failed_adopt);
    qtest_add_func("/usb4-tunnel-dsp/stale-unregister", test_chain_stale_dsp);
    return g_test_run();
}
