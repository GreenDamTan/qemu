/*
 * qtest for host-model=asm4242: the ASMedia ASM4242 USB4 host of AM5
 * X870 boards, modelled from public sources (docs/USB4-HOSTS.md 5,
 * docs/research/AM5-USB4.md 7).
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. Covers the PCI identity
 * of every function, the switch topology on q35 and its conventional PCI
 * stand-in on i440FX with a PCIe tunnel brought up by the pre-OS CM, the
 * router identity seen over ring 0, the USB4 interrupt clearing rule,
 * INTx, and quirk b (Tx E2E). Router-level behaviour (layout, router
 * operations, quirks a and c) is in tests/usb4/fabric-test.c.
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/fw_cfg.h"
#include "qobject/qdict.h"

#define ASM_NHI         0x24251b21u
#define ASM_USP         0x24211b21u
#define ASM_DSP         0x24231b21u
#define ASM_XHCI        0x24261b21u
#define QEMU_NVME       0x00101b36u

/* BAR0 registers, Spec 2.0 Table 12-10 */
#define BAR0            0xe0000000u
#define TX_RING(n)      (0x00000 + (n) * 0x10)
#define RX_RING(n)      (0x08000 + (n) * 0x10)
#define  RING_BASE_LO   0x0
#define  RING_BASE_HI   0x4
#define  RING_INDEX     0x8
#define  RING_SIZE      0xc
#define TX_CTRL(n)      (0x19800 + (n) * 0x20)
#define RX_CTRL(n)      (0x29800 + (n) * 0x20)
#define RING_VALID      (1u << 31)
#define RING_RAW        (1u << 30)
#define RING_E2E        (1u << 28)
#define ISR0            0x37800
#define ISC0            0x37808
#define HI_CONTROL      0x39864
#define DISABLE_ISR_AUTOCLR (1u << 17)
#define DESC_DD         (1u << 21)
#define DESC_RS         (1u << 22)
#define DESC_IE         (1u << 23)
#define CAUSE_TX(n)     (1u << (n))

/* Guest memory used for rings and buffers (below the 128 MiB default) */
#define MEM_TX_RING     0x00100000u
#define MEM_RX_RING     0x00101000u
#define MEM_TX_BUF      0x00102000u
#define MEM_RX_BUF      0x00103000u
#define MEM_TX1_RING    0x00104000u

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

/* Primary/secondary/subordinate bus numbers of a bridge */
static void bridge_buses(QTestState *qts, int bus, int devfn, int sec,
                         int sub)
{
    cfg_writel(qts, bus, devfn, 0x18, bus | (sec << 8) | (sub << 16));
}

/* Offset of the PCI Express capability of a device */
static int find_exp_cap(QTestState *qts, int bus, int devfn)
{
    int pos = cfg_readl(qts, bus, devfn, 0x34) & 0xfc;

    while (pos) {
        uint32_t hdr = cfg_readl(qts, bus, devfn, pos);

        if ((hdr & 0xff) == 0x10) {
            return pos;
        }
        pos = (hdr >> 8) & 0xfc;
    }
    g_assert_not_reached();
}

static char *endpoint_state(QTestState *qts, const char *id)
{
    g_autofree char *path = g_strdup_printf("/machine/peripheral/%s", id);
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': 'endpoint'}}", path);
    char *s = g_strdup(qdict_get_str(rsp, "return"));

    qobject_unref(rsp);
    return s;
}

/* ------------------------------------------------------------------ */
/* Host interface on the root bus: identity, INTx, rings                */
/* ------------------------------------------------------------------ */

#define NHI_DEVFN       (4 << 3)

static QTestState *nhi_start(const char *machine, const char *extra)
{
    QTestState *qts = qtest_initf("-nodefaults -machine %s -device usb4-host,"
                                  "id=u4,addr=04.0,host-model=asm4242%s",
                                  machine, extra);

    cfg_writel(qts, 0, NHI_DEVFN, 0x10, BAR0);
    cfg_writel(qts, 0, NHI_DEVFN, 0x04, 0x6);    /* memory, bus master */
    return qts;
}

static void test_identity_model(const char *machine)
{
    QTestState *qts = nhi_start(machine, "");

    g_assert_cmphex(cfg_readl(qts, 0, NHI_DEVFN, 0x00), ==, ASM_NHI);
    /* class 0C0340, revision 01 */
    g_assert_cmphex(cfg_readl(qts, 0, NHI_DEVFN, 0x08), ==, 0x0c034001);
    g_assert_cmphex(cfg_readl(qts, 0, NHI_DEVFN, 0x2c), ==, ASM_NHI);
    g_assert_cmphex((cfg_readl(qts, 0, NHI_DEVFN, 0x3c) >> 8) & 0xff, ==, 1);
    qtest_quit(qts);
}

static void test_identity(void)
{
    test_identity_model("pc");
    test_identity_model("q35");
}

static void test_no_intx(void)
{
    QTestState *qts = nhi_start("pc", ",intx=off");

    g_assert_cmphex((cfg_readl(qts, 0, NHI_DEVFN, 0x3c) >> 8) & 0xff, ==, 0);
    qtest_quit(qts);
}

static void test_bad_layout(void)
{
    QTestState *qts = qtest_init("-nodefaults -machine pc");
    QDict *rsp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                           "{'driver': 'usb4-host', 'id': 'u4', "
                           "'host-model': 'asm4242', 'asm-adp-pcie': 9}}");

    /* PCIe Down 9-10 overlaps USB3 Down 10-11 */
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);
    rsp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                    "{'driver': 'usb4-host', 'id': 'u5', "
                    "'host-model': 'asm4242', 'profile': "
                    "'tb3-alpine-ridge'}}");
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);
    qtest_quit(qts);
}

static uint32_t crc32c(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffffu;

    while (n--) {
        c ^= *p++;
        for (int b = 0; b < 8; b++) {
            c = (c >> 1) ^ ((c & 1) ? 0x82f63b78u : 0);
        }
    }
    return c ^ 0xffffffffu;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

static void desc_write(QTestState *qts, uint64_t d, uint64_t addr,
                       uint32_t dw2)
{
    qtest_writel(qts, d, (uint32_t)addr);
    qtest_writel(qts, d + 4, addr >> 32);
    qtest_writel(qts, d + 8, dw2);
    qtest_writel(qts, d + 12, 0);
}

/*
 * Read Router CS dwords 0-1 of the host router (route 0) over ring 0
 * (Spec 6.4.2, raw mode Spec 12.1) and check the identity 174c:2428.
 */
static void test_ring0_router_id(void)
{
    QTestState *qts = nhi_start("pc", "");
    uint8_t f[16], r[64];
    uint32_t dw2;

    /* rings of 4 descriptors, RX buffers of 256 bytes */
    qtest_writel(qts, BAR0 + TX_RING(0) + RING_BASE_LO, MEM_TX_RING);
    qtest_writel(qts, BAR0 + TX_RING(0) + RING_SIZE, 4);
    qtest_writel(qts, BAR0 + TX_CTRL(0), RING_VALID | RING_RAW);
    qtest_writel(qts, BAR0 + RX_RING(0) + RING_BASE_LO, MEM_RX_RING);
    qtest_writel(qts, BAR0 + RX_RING(0) + RING_SIZE, 4 | (256 << 16));
    qtest_writel(qts, BAR0 + RX_CTRL(0), RING_VALID | RING_RAW);
    desc_write(qts, MEM_RX_RING, MEM_RX_BUF, DESC_RS | DESC_IE);
    qtest_writel(qts, BAR0 + RX_RING(0) + RING_INDEX, 1);

    /* Read Request: route 0, Router CS, address 0, 2 dwords, seq 1 */
    put_be32(f, 0);
    put_be32(f + 4, 0);
    put_be32(f + 8, (2 << 13) | (2 << 25) | (1 << 27));
    put_be32(f + 12, crc32c(f, 12));
    qtest_memwrite(qts, MEM_TX_BUF, f, sizeof(f));
    desc_write(qts, MEM_TX_RING, MEM_TX_BUF, 16 | (1 << 12) | DESC_RS);
    qtest_writel(qts, BAR0 + TX_RING(0) + RING_INDEX, 1 << 16);

    dw2 = qtest_readl(qts, MEM_RX_RING + 8);
    g_assert_cmphex(dw2 & DESC_DD, ==, DESC_DD);
    g_assert_cmpuint((dw2 >> 12) & 0xf, ==, 1);      /* Read Response */
    g_assert_cmpuint(dw2 & 0xfff, ==, 24);
    qtest_memread(qts, MEM_RX_BUF, r, 24);
    g_assert_cmphex(get_be32(r + 12), ==, 0x2428174c);
    /* ROUTER_CS_1: Upstream Adapter 7, Max Adapter 11 (inferred layout) */
    g_assert_cmphex((get_be32(r + 16) >> 8) & 0x3f, ==, 7);
    g_assert_cmphex((get_be32(r + 16) >> 14) & 0x3f, ==, 11);
    g_assert_cmphex(get_be32(r + 20), ==, crc32c(r, 20));

    /*
     * USB4 (non-Intel) clearing rule: with Disable ISR Auto-Clear set a
     * read leaves the status, only the explicit clear register clears.
     */
    qtest_writel(qts, BAR0 + HI_CONTROL, DISABLE_ISR_AUTOCLR);
    g_assert_cmphex(qtest_readl(qts, BAR0 + ISR0) & (1u << 16), !=, 0);
    g_assert_cmphex(qtest_readl(qts, BAR0 + ISR0) & (1u << 16), !=, 0);
    qtest_writel(qts, BAR0 + ISC0, 1u << 16);
    g_assert_cmphex(qtest_readl(qts, BAR0 + ISR0) & (1u << 16), ==, 0);
    qtest_quit(qts);
}

/*
 * Quirk b: a TX ring other than ring 0 with E2E flow control never gets
 * its descriptors completed; without E2E, or with the quirk off, it does.
 */
static unsigned tx1_send(QTestState *qts, uint32_t ctrl)
{
    qtest_writel(qts, BAR0 + TX_CTRL(1), 0);
    qtest_writel(qts, BAR0 + TX_RING(1) + RING_BASE_LO, MEM_TX1_RING);
    qtest_writel(qts, BAR0 + TX_RING(1) + RING_SIZE, 4);
    qtest_writel(qts, BAR0 + TX_CTRL(1), RING_VALID | ctrl);
    desc_write(qts, MEM_TX1_RING, MEM_TX_BUF, 64 | (1 << 12) | DESC_RS);
    qtest_writel(qts, BAR0 + TX_RING(1) + RING_INDEX, 1 << 16);
    return qtest_readl(qts, BAR0 + TX_RING(1) + RING_INDEX) & 0xffff;
}

static void test_quirk_tx_e2e(void)
{
    QTestState *qts = nhi_start("pc", "");

    g_assert_cmpuint(tx1_send(qts, RING_E2E), ==, 0);
    g_assert_cmphex(qtest_readl(qts, MEM_TX1_RING + 8) & DESC_DD, ==, 0);
    g_assert_cmpuint(tx1_send(qts, 0), ==, 1);
    qtest_quit(qts);

    qts = nhi_start("pc", ",asm-quirk-tx-e2e=off");
    g_assert_cmpuint(tx1_send(qts, RING_E2E), ==, 1);
    g_assert_cmphex(qtest_readl(qts, MEM_TX1_RING + 8) & DESC_DD, ==,
                    DESC_DD);
    qtest_quit(qts);
}

/* ------------------------------------------------------------------ */
/* Switch topology with a PCIe tunnel (pre-OS CM)                       */
/* ------------------------------------------------------------------ */

/*
 * q35: CPU root port -> USP 1b21:2421 -> DSP 0/1 tunnels, DSP 2 xHCI,
 * DSP 3 host interface (AM5-USB4.md 2.2). Buses as a firmware would
 * number them here: root port 1, internal 2, DSPs 3-6.
 */
static void test_switch_q35(void)
{
    QTestState *qts = qtest_init(
        "-nodefaults -machine q35 -global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
        "support=off -drive if=none,id=disk0,file=null-co://,format=raw "
        "-device pcie-root-port,id=rp,bus=pcie.0,addr=0x2,chassis=1,"
        "bus-reserve=100 "
        "-device usb4-asm-usp,id=usp,bus=rp "
        "-device usb4-asm-tunnel-dsp,id=tp0,bus=usp,addr=0.0,chassis=2,"
        "slot=0,settle-ms=200 "
        "-device usb4-asm-tunnel-dsp,id=tp1,bus=usp,addr=1.0,chassis=3,"
        "slot=1,usb4-port=1,settle-ms=200 "
        "-device usb4-asm-dsp,id=d2,bus=usp,addr=2.0,chassis=4,slot=2 "
        "-device usb4-asm-dsp,id=d3,bus=usp,addr=3.0,chassis=5,slot=3 "
        "-device usb4-asm-xhci,id=xhci,bus=d2 "
        "-device usb4-host,id=u4,bus=d3,host-model=asm4242,"
        "tunnel-port=tp0,tunnel-port2=tp1,preos-cm=on "
        "-device usb4-device,id=enc0,bus=u4.0,port=1,drive=disk0,"
        "serial=QTASM");
    g_autofree char *st = NULL;

    bridge_buses(qts, 0, 2 << 3, 1, 6);
    bridge_buses(qts, 1, 0, 2, 6);
    for (int d = 0; d < 4; d++) {
        bridge_buses(qts, 2, d << 3, 3 + d, 3 + d);
    }
    g_assert_cmphex(cfg_readl(qts, 1, 0, 0), ==, ASM_USP);
    for (int d = 0; d < 4; d++) {
        g_assert_cmphex(cfg_readl(qts, 2, d << 3, 0), ==, ASM_DSP);
        g_assert_cmphex(cfg_readl(qts, 2, d << 3, 0x08) >> 8, ==, 0x060400);
    }
    g_assert_cmphex(cfg_readl(qts, 5, 0, 0), ==, ASM_XHCI);
    g_assert_cmphex(cfg_readl(qts, 5, 0, 0x08), ==, 0x0c033001);
    g_assert_cmphex(cfg_readl(qts, 6, 0, 0), ==, ASM_NHI);
    /* The pre-OS CM tunnelled port 1: NVMe behind DSP 0, DSP 1 empty */
    st = endpoint_state(qts, "tp0");
    g_assert(strstr(st, "gate=open"));
    g_assert_cmphex(cfg_readl(qts, 3, 0, 0), ==, QEMU_NVME);
    g_assert_cmphex(cfg_readl(qts, 4, 0, 0), ==, 0xffffffff);

    /*
     * The tunnel DSP reports Data Link Layer Link Active and signals a
     * tunnel loss as DLLSC, which is what Linux pciehp waits for.
     */
    {
        int exp = find_exp_cap(qts, 2, 0);
        uint32_t ctl;

        g_assert(cfg_readl(qts, 2, 0, exp + 0x0c) & (1u << 20));  /* DLLLARC */
        g_assert(cfg_readl(qts, 2, 0, exp + 0x10) & (1u << 29));  /* DLLLA */
        /* Cold insertion (pre-OS CM at power-on) is no link change */
        g_assert(!(cfg_readl(qts, 2, 0, exp + 0x18) & (1u << 24)));
        ctl = cfg_readl(qts, 2, 0, exp + 0x18) & 0xffff;
        cfg_writel(qts, 2, 0, exp + 0x18, ctl | (1u << 12));      /* DLLSCE */
        g_assert(cfg_readl(qts, 2, 0, exp + 0x18) & (1u << 12));
        qtest_qmp_device_del_send(qts, "enc0");
        for (int i = 0; i < 200; i++) {     /* removal runs from a BH */
            if (cfg_readl(qts, 2, 0, exp + 0x18) & (1u << 24)) {
                break;
            }
            g_usleep(10 * 1000);
        }
        g_assert(cfg_readl(qts, 2, 0, exp + 0x18) & (1u << 24));  /* DLLSC */
        g_assert(!(cfg_readl(qts, 2, 0, exp + 0x10) & (1u << 29)));

        /*
         * Not acknowledged: a secondary bus reset from the switch's
         * upstream port resets the DSP's slot, stale link change included.
         */
        cfg_writel(qts, 1, 0, 0x3c, 0x00400000);
        cfg_writel(qts, 1, 0, 0x3c, 0);
        g_assert_cmphex((cfg_readl(qts, 2, 0, exp + 0x18) >> 16) & 0x011f, ==,
                        0);
    }
    qtest_quit(qts);
}

/* ------------------------------------------------------------------ */
/* ACPI: USB4 _DSD port mapping of the switch's tunnel DSPs             */
/* ------------------------------------------------------------------ */

/*
 * The DSDT as the firmware gets it (fw_cfg "etc/acpi/tables", before the
 * table loader patches pointers, which the DSDT body does not contain).
 */
static uint8_t *fetch_dsdt(QTestState *qts, size_t *len)
{
    QFWCFG *fw_cfg = pc_fw_cfg_init(qts);
    size_t cap = 1024 * 1024, n;
    g_autofree uint8_t *blob = g_malloc0(cap);
    uint8_t *dsdt = NULL;

    n = qfw_cfg_get_file(fw_cfg, "etc/acpi/tables", blob, cap);
    g_assert(n > 0 && n <= cap);
    for (size_t i = 0; i + 36 <= n; i++) {
        uint32_t l = blob[i + 4] | (blob[i + 5] << 8) | (blob[i + 6] << 16) |
                     ((uint32_t)blob[i + 7] << 24);

        if (!memcmp(blob + i, "DSDT", 4) && l >= 36 && i + l <= n) {
            *len = l;
            dsdt = g_memdup2(blob + i, l);
            break;
        }
    }
    pc_fw_cfg_uninit(fw_cfg);
    g_assert(dsdt);
    return dsdt;
}

/* AML PkgLength (ACPI 6.4 20.2.4) at @p: its value, @size its bytes. */
static uint32_t aml_pkglen(const uint8_t *p, int *size)
{
    int extra = p[0] >> 6;
    uint32_t len = extra ? p[0] & 0x0f : p[0] & 0x3f;

    for (int i = 0; i < extra; i++) {
        len |= (uint32_t)p[1 + i] << (4 + 8 * i);
    }
    *size = 1 + extra;
    return len;
}

typedef struct AmlDevice {
    size_t start, end;      /* extent of the DefDevice package */
    char name[5];
} AmlDevice;

/* Every DefDevice (ExtOpPrefix 0x5B, DeviceOp 0x82) with a NameSeg name. */
static GArray *aml_devices(const uint8_t *aml, size_t len)
{
    GArray *devs = g_array_new(false, false, sizeof(AmlDevice));

    for (size_t i = 36; i + 8 < len; i++) {
        AmlDevice d = { 0 };
        uint32_t plen;
        int sz;

        if (aml[i] != 0x5b || aml[i + 1] != 0x82) {
            continue;
        }
        plen = aml_pkglen(aml + i + 2, &sz);
        d.start = i + 2;
        d.end = i + 2 + plen;
        if (d.end > len) {
            continue;
        }
        memcpy(d.name, aml + i + 2 + sz, 4);
        if (!g_ascii_isupper(d.name[0]) && d.name[0] != '_') {
            continue;
        }
        g_array_append_val(devs, d);
    }
    return devs;
}

/*
 * "S10.S00": the Device nesting at @off, ACPI names with '_' trimmed
 * (PCI devices sit in a separate Scope(\_SB.PCI0), not under PCI0).
 */
static char *aml_scope_at(GArray *devs, size_t off)
{
    GString *s = g_string_new("");

    for (guint i = 0; i < devs->len; i++) {
        AmlDevice *d = &g_array_index(devs, AmlDevice, i);

        if (d->start <= off && off < d->end) {
            g_string_append_printf(s, "%s%.*s", s->len ? "." : "",
                                   d->name[3] == '_' ? 3 : 4, d->name);
        }
    }
    return g_string_free(s, false);
}

static const uint8_t *aml_find(const uint8_t *from, const uint8_t *end,
                               const char *str)
{
    size_t n = strlen(str) + 1;

    for (const uint8_t *p = from; p + n <= end; p++) {
        if (!memcmp(p, str, n)) {
            return p;
        }
    }
    return NULL;
}

/* NameString with RootChar and MultiNamePrefix, as aml_name() emits it */
static char *aml_namestring(const uint8_t *p)
{
    GString *s = g_string_new("\\");

    g_assert_cmphex(p[0], ==, '\\');
    if (p[1] == 0x2f) {
        for (int i = 0; i < p[2]; i++) {
            const char *seg = (const char *)p + 3 + 4 * i;

            g_string_append_printf(s, "%s%.*s", i ? "." : "",
                                   seg[3] == '_' ? 3 : 4, seg);
        }
    } else {
        g_assert_cmphex(p[1], ==, 0x2e);    /* DualNamePrefix */
        g_string_append_printf(s, "%.4s.%.*s", p + 2,
                               p[9] == '_' ? 3 : 4, p + 6);
    }
    return g_string_free(s, false);
}

/* ByteData-sized integer object: ZeroOp, OneOp or BytePrefix */
static int aml_small_int(const uint8_t *p)
{
    switch (p[0]) {
    case 0x00:
        return 0;
    case 0x01:
        return 1;
    case 0x0a:
        return p[1];
    }
    g_assert_not_reached();
}

static int cmp_str(gconstpointer a, gconstpointer b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/*
 * Every Name(_DSD, ...) in @aml as "scope: host=<path> port=<n>" (or
 * "scope: no-host" without a usb4-host-interface), sorted.
 */
static GPtrArray *usb4_dsds(const uint8_t *aml, size_t len)
{
    g_autoptr(GArray) devs = aml_devices(aml, len);
    GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
    static const uint8_t name_dsd[] = { 0x08, '_', 'D', 'S', 'D', 0x12 };

    for (size_t i = 36; i + sizeof(name_dsd) < len; i++) {
        g_autofree char *scope = NULL, *host = NULL;
        const uint8_t *pkg, *end, *h, *n;
        uint32_t plen;
        int sz;

        if (memcmp(aml + i, name_dsd, sizeof(name_dsd))) {
            continue;
        }
        scope = aml_scope_at(devs, i);
        pkg = aml + i + sizeof(name_dsd);
        plen = aml_pkglen(pkg, &sz);
        end = pkg + plen;
        h = aml_find(pkg, end, "usb4-host-interface");
        if (!h) {
            g_ptr_array_add(out, g_strdup_printf("%s: no-host", scope));
            continue;
        }
        n = aml_find(pkg, end, "usb4-port-number");
        g_assert(n);
        host = aml_namestring(h + sizeof("usb4-host-interface"));
        g_ptr_array_add(out, g_strdup_printf("%s: host=%s port=%d", scope,
                        host,
                        aml_small_int(n + sizeof("usb4-port-number"))));
    }
    g_ptr_array_sort(out, cmp_str);
    return out;
}

/* True if the DSDT has Device nodes along @path ("S10.S00..."). */
static bool aml_has_device_path(const uint8_t *aml, size_t len,
                                const char *path)
{
    g_autoptr(GArray) devs = aml_devices(aml, len);

    for (guint i = 0; i < devs->len; i++) {
        AmlDevice *d = &g_array_index(devs, AmlDevice, i);
        g_autofree char *scope = aml_scope_at(devs, d->start);

        if (!strcmp(scope, path)) {
            return true;
        }
    }
    return false;
}

/*
 * q35 with the ASM4242 switch behind root port 02.0 (\_SB.PCI0.S10), a
 * device router with a downstream USB4 port on USB4 port 1 (its
 * usb4-tunnel-dsp is a daisy-chain port), and an Alpine Ridge switch on
 * root port 1c.0 whose tunnel DSP belongs to the tb3 host. Only the two
 * ASM4242 tunnel DSPs get the USB4 _DSD, each with its own port number
 * and a host reference that resolves to the host interface behind
 * switch DSP 3 (\_SB.PCI0.S10.S00.S18.S00).
 */
static void test_acpi_dsd(void)
{
    QTestState *qts = qtest_init(
        "-nodefaults -machine q35 -global ICH9-LPC.acpi-pci-hotplug-with-bridge-"
        "support=off -drive if=none,id=disk0,file=null-co://,format=raw "
        "-drive if=none,id=disk1,file=null-co://,format=raw "
        "-device pcie-root-port,id=rp,bus=pcie.0,addr=0x2,chassis=1,"
        "bus-reserve=100 "
        "-device usb4-asm-usp,id=usp,bus=rp "
        "-device usb4-asm-tunnel-dsp,id=tp0,bus=usp,addr=0.0,chassis=2,"
        "slot=0,usb4-port=0,settle-ms=200 "
        "-device usb4-asm-tunnel-dsp,id=tp1,bus=usp,addr=1.0,chassis=3,"
        "slot=1,usb4-port=1,settle-ms=200 "
        "-device usb4-asm-dsp,id=d2,bus=usp,addr=2.0,chassis=4,slot=2 "
        "-device usb4-asm-dsp,id=d3,bus=usp,addr=3.0,chassis=5,slot=3 "
        "-device usb4-asm-xhci,id=xhci,bus=d2 "
        "-device usb4-host,id=u4,bus=d3,host-model=asm4242,"
        "tunnel-port=tp0,tunnel-port2=tp1,preos-cm=on "
        "-device usb4-device,id=enc0,bus=u4.0,port=1,drive=disk0,"
        "serial=QTASM,downstream-ports=1 "
        "-device usb4-tunnel-port,id=tbrp,bus=pcie.0,addr=1c.0,chassis=10,"
        "usb4-dvsec=off "
        "-device usb4-tb3-usp,id=tbusp,bus=tbrp "
        "-device usb4-tb3-dsp,id=tbd0,bus=tbusp,addr=0.0,chassis=11,slot=0 "
        "-device usb4-tb3-tunnel-dsp,id=tbtp,bus=tbusp,addr=1.0,chassis=12,"
        "slot=1 "
        "-device usb4-host,id=tb,bus=tbd0,tunnel-port=tbtp,"
        "profile=tb3-alpine-ridge "
        "-device usb4-device,id=tbdev,bus=tb.0,port=1,dialect=tb3,"
        "drive=disk1");
    g_autofree char *st = endpoint_state(qts, "tp0");
    g_autoptr(GPtrArray) dsds = NULL;
    g_autofree uint8_t *dsdt = NULL;
    size_t len;

    /* The pre-OS CM tunnelled the device router at power-on. */
    g_assert(strstr(st, "gate=open"));
    dsdt = fetch_dsdt(qts, &len);
    /* Its switch is described: the daisy-chain DSP has a node */
    g_assert(aml_has_device_path(dsdt, len, "S10.S00.S00.S00.S08"));
    g_assert(aml_has_device_path(dsdt, len, "S10.S00.S18.S00"));
    g_assert(aml_has_device_path(dsdt, len, "SE0.S00.S08"));

    dsds = usb4_dsds(dsdt, len);
    for (guint i = 0; i < dsds->len; i++) {
        g_test_message("_DSD %s", (char *)dsds->pdata[i]);
    }
    g_assert_cmpuint(dsds->len, ==, 3);
    g_assert_cmpstr(dsds->pdata[0], ==, "S10.S00.S00: "
                    "host=\\_SB.PCI0.S10.S00.S18.S00 port=0");
    g_assert_cmpstr(dsds->pdata[1], ==, "S10.S00.S08: "
                    "host=\\_SB.PCI0.S10.S00.S18.S00 port=1");
    /* The tb3 host's root port: hot-plug in D3 and external, no host */
    g_assert_cmpstr(dsds->pdata[2], ==, "SE0: no-host");
    qtest_quit(qts);
}

/*
 * i440FX: the conventional PCI stand-in for legacy guests. Bridges carry
 * the switch port IDs; the tunnels are SHPC bridges with autoenable.
 */
static void test_switch_pc(void)
{
    QTestState *qts = qtest_init(
        "-nodefaults -machine pc -global PIIX4_PM.acpi-pci-hotplug-with-bridge-"
        "support=off -drive if=none,id=disk0,file=null-co://,format=raw "
        "-device pci-bridge,id=rp,bus=pci.0,addr=0x5,chassis_nr=1,shpc=off,"
        "msi=off "
        "-device usb4-asm-pci-usp,id=usp,bus=rp,addr=0x1,chassis_nr=2,"
        "shpc=off,msi=off "
        "-device usb4-asm-tunnel-bridge,id=tp0,bus=usp,addr=0x0,"
        "chassis_nr=3,shpc-autoenable=on,msi=off,settle-ms=200 "
        "-device usb4-asm-tunnel-bridge,id=tp1,bus=usp,addr=0x1,"
        "chassis_nr=4,shpc-autoenable=on,msi=off,settle-ms=200 "
        "-device usb4-asm-pci-bridge,id=d2,bus=usp,addr=0x2,chassis_nr=5,"
        "shpc=off,msi=off "
        "-device usb4-asm-pci-bridge,id=d3,bus=usp,addr=0x3,chassis_nr=6,"
        "shpc=off,msi=off "
        "-device usb4-asm-xhci,id=xhci,bus=d2,addr=0x0,msi=off,msix=off "
        "-device usb4-host,id=u4,bus=d3,addr=0x0,host-model=asm4242,"
        "tunnel-port=tp0,tunnel-port2=tp1,preos-cm=on,msi=off,msix=off "
        "-device usb4-device,id=enc0,bus=u4.0,port=1,drive=disk0,"
        "serial=QTASM");
    g_autofree char *st = NULL;

    bridge_buses(qts, 0, 5 << 3, 1, 6);
    bridge_buses(qts, 1, 1 << 3, 2, 6);
    for (int d = 0; d < 4; d++) {
        bridge_buses(qts, 2, d << 3, 3 + d, 3 + d);
    }
    g_assert_cmphex(cfg_readl(qts, 1, 1 << 3, 0), ==, ASM_USP);
    for (int d = 0; d < 4; d++) {
        g_assert_cmphex(cfg_readl(qts, 2, d << 3, 0), ==, ASM_DSP);
    }
    g_assert_cmphex(cfg_readl(qts, 5, 0, 0), ==, ASM_XHCI);
    g_assert_cmphex(cfg_readl(qts, 6, 0, 0), ==, ASM_NHI);
    /* INTx only: no MSI capability, pin INTA# */
    g_assert_cmphex((cfg_readl(qts, 6, 0, 0x3c) >> 8) & 0xff, ==, 1);
    st = endpoint_state(qts, "tp0");
    g_assert(strstr(st, "gate=open"));
    /* SHPC slot 1 of the tunnel bridge */
    g_assert_cmphex(cfg_readl(qts, 3, 1 << 3, 0), ==, QEMU_NVME);
    g_assert_cmphex(cfg_readl(qts, 4, 1 << 3, 0), ==, 0xffffffff);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/usb4-asm4242/identity", test_identity);
    qtest_add_func("/usb4-asm4242/no-intx", test_no_intx);
    qtest_add_func("/usb4-asm4242/bad-layout", test_bad_layout);
    qtest_add_func("/usb4-asm4242/ring0-router-id", test_ring0_router_id);
    qtest_add_func("/usb4-asm4242/quirk-tx-e2e", test_quirk_tx_e2e);
    qtest_add_func("/usb4-asm4242/switch-q35", test_switch_q35);
    qtest_add_func("/usb4-asm4242/switch-pc", test_switch_pc);
    qtest_add_func("/usb4-asm4242/acpi-dsd", test_acpi_dsd);
    return g_test_run();
}
