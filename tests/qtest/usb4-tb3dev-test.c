/*
 * qtest for a Thunderbolt 3 device router (usb4-device dialect=tb3) on a
 * USB4 host (profile usb4-generic) with host-model minimal, intel-adl and
 * amd, as a software connection manager drives it (the Framework 13
 * capture with the CalDigit TS3 Plus, docs/CAPTURE-VS-LINUX.md ADL-38 to
 * ADL-54), and the amd host model's identity (docs/USB4-HOSTS.md 7).
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. Covers configuration
 * checks, the TB3 router's power-on state, plug events and link
 * controller writes, TBT3-Compatible Mode on the host's USB4 port, and
 * a PCIe tunnel to the NVMe behind an i440FX tunnel bridge with removal
 * by device_del. Register-level behaviour (lane bonding, hot plug
 * events, the Router CS gap) is in tests/usb4/fabric-test.c.
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define QEMU_NVME       0x00101b36u

/* BAR0 registers, Spec 2.0 Table 12-10 (q35 chain test: elsewhere) */
static uint32_t bar0 = 0xe0000000u;
#define BAR0            bar0
#define TX_RING(n)      (0x00000 + (n) * 0x10)
#define RX_RING(n)      (0x08000 + (n) * 0x10)
#define  RING_BASE_LO   0x0
#define  RING_INDEX     0x8
#define  RING_SIZE      0xc
#define TX_CTRL(n)      (0x19800 + (n) * 0x20)
#define RX_CTRL(n)      (0x29800 + (n) * 0x20)
#define RING_VALID      (1u << 31)
#define RING_RAW        (1u << 30)
#define DESC_DD         (1u << 21)
#define DESC_RS         (1u << 22)
#define DESC_IE         (1u << 23)

#define RING_N          8
#define MEM_TX_RING     0x00100000u
#define MEM_RX_RING     0x00101000u
#define MEM_TX_BUF      0x00102000u     /* RING_N buffers of 256 bytes */
#define MEM_RX_BUF      0x00104000u

#define NHI_DEVFN       (4 << 3)

/* Control packet PDFs (Spec Table 6-3) and config spaces (6.4.2.2) */
#define PDF_READ        1
#define PDF_WRITE       2
#define PDF_NOTIFY      3
#define PDF_HOTPLUG     5
#define CS_PATH         0
#define CS_ADAPTER      1
#define CS_ROUTER       2

#define CAP_LANE        1
#define CAP_PROTO       4
#define CAP_PORT        6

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

static void expect_error(QDict *rsp, const char *what)
{
    QDict *err = qdict_get_qdict(rsp, "error");

    g_assert(err);
    g_assert(strstr(qdict_get_str(err, "desc"), what));
    qobject_unref(rsp);
}

static void test_bad_config(void)
{
    QTestState *qts = qtest_init("-nodefaults -machine pc "
                                 "-device usb4-host,id=u4,addr=04.0");

    expect_error(qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                           "{'driver': 'usb4-host', 'addr': '05.0', "
                           "'host-model': 'intel-adl', 'host-domain': 2}}"),
                 "host-domain 0..1");
    /* amd: host-domain 0-3, usb4-generic only */
    expect_error(qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                           "{'driver': 'usb4-host', 'addr': '05.0', "
                           "'host-model': 'amd', 'host-domain': 4}}"),
                 "host-domain 0..3");
    expect_error(qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                           "{'driver': 'usb4-host', 'addr': '05.0', "
                           "'host-model': 'amd', "
                           "'profile': 'tb3-alpine-ridge'}}"),
                 "usb4-generic profile only");
    /* a TB3 device router is welcome on a USB4 host */
    qtest_qmp_assert_success(qts, "{'execute': 'device_add', 'arguments': "
                             "{'driver': 'usb4-device', 'bus': 'u4.0', "
                             "'id': 'enc0', 'dialect': 'tb3'}}");
    /* lc-uuid: derived or captured, TB3 routers only */
    expect_error(qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                           "{'driver': 'usb4-device', 'bus': 'u4.0', "
                           "'port': 2, 'lc-uuid': 'captured'}}"),
                 "lc-uuid must be");
    expect_error(qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                           "{'driver': 'usb4-device', 'bus': 'u4.0', "
                           "'port': 2, 'dialect': 'tb3', 'lc-uuid': 'x'}}"),
                 "lc-uuid must be");
    qtest_quit(qts);

    /* lc-uuid=captured is refused behind a firmware CM */
    qts = qtest_init("-nodefaults -machine pc "
                     "-device usb4-host,id=tb,addr=05.0,"
                     "profile=tb3-alpine-ridge");
    expect_error(qtest_qmp(qts, "{'execute': 'device_add', 'arguments': "
                           "{'driver': 'usb4-device', 'bus': 'tb.0', "
                           "'dialect': 'tb3', 'lc-uuid': 'captured'}}"),
                 "needs a profile=usb4-generic host");
    qtest_quit(qts);
}

/* ------------------------------------------------------------------ */
/* Ring 0 control packets                                               */
/* ------------------------------------------------------------------ */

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

/* devfn of the host interface ring0_start() programs */
static int nhi_devfn = NHI_DEVFN;

typedef struct Ring0 {
    QTestState *qts;
    unsigned tx, rx;        /* next descriptor */
    unsigned hp;            /* hot plug events acknowledged */
    /* the last 32 of them: route, adapter | unplug << 8 */
    uint64_t ev_route[32];
    unsigned ev[32];
} Ring0;

static void ring0_start(Ring0 *r, QTestState *qts)
{
    r->qts = qts;
    r->tx = r->rx = r->hp = 0;
    cfg_writel(qts, 0, nhi_devfn, 0x10, BAR0);
    cfg_writel(qts, 0, nhi_devfn, 0x04, 0x6);
    qtest_writel(qts, BAR0 + TX_RING(0) + RING_BASE_LO, MEM_TX_RING);
    qtest_writel(qts, BAR0 + TX_RING(0) + RING_SIZE, RING_N);
    qtest_writel(qts, BAR0 + TX_CTRL(0), RING_VALID | RING_RAW);
    qtest_writel(qts, BAR0 + RX_RING(0) + RING_BASE_LO, MEM_RX_RING);
    qtest_writel(qts, BAR0 + RX_RING(0) + RING_SIZE, RING_N | (256 << 16));
    qtest_writel(qts, BAR0 + RX_CTRL(0), RING_VALID | RING_RAW);
}

static void ring0_send(Ring0 *r, unsigned pdf, const uint32_t *dw,
                       unsigned ndw)
{
    QTestState *qts = r->qts;
    uint64_t txd = MEM_TX_RING + 16 * r->tx, txb = MEM_TX_BUF + 256 * r->tx;
    uint8_t f[256];
    unsigned flen;

    for (unsigned i = 0; i < ndw; i++) {
        put_be32(f + 4 * i, dw[i]);
    }
    put_be32(f + 4 * ndw, crc32c(f, 4 * ndw));
    flen = 4 * ndw + 4;
    qtest_memwrite(qts, txb, f, flen);
    desc_write(qts, txd, txb, flen | (pdf << 12) | DESC_RS);
    r->tx = (r->tx + 1) % RING_N;
    qtest_writel(qts, BAR0 + TX_RING(0) + RING_INDEX, r->tx << 16);
}

/* Post one RX buffer; returns its slot. */
static unsigned ring0_post(Ring0 *r)
{
    unsigned slot = r->rx;

    desc_write(r->qts, MEM_RX_RING + 16 * slot, MEM_RX_BUF + 256 * slot,
               DESC_RS | DESC_IE);
    r->rx = (r->rx + 1) % RING_N;
    qtest_writel(r->qts, BAR0 + RX_RING(0) + RING_INDEX, r->rx);
    return slot;
}

/*
 * One request on ring 0, its answer back. Hot plug events that arrive
 * first (Spec 6.8) are acknowledged (HP_ACK, Table 6-12) and counted.
 * Returns the answer's PDF and fills @rsp / *len.
 */
static unsigned ring0_xfer(Ring0 *r, unsigned pdf, uint64_t route,
                           unsigned cs, unsigned adp, unsigned off,
                           unsigned n, const uint32_t *wdata, uint8_t *rsp,
                           unsigned *len)
{
    QTestState *qts = r->qts;
    uint32_t dw[64];
    unsigned ndw = 3;

    dw[0] = route >> 32;
    dw[1] = (uint32_t)route;
    dw[2] = off | (n << 13) | (adp << 19) | (cs << 25);
    if (pdf == PDF_WRITE) {
        memcpy(&dw[3], wdata, 4 * n);
        ndw += n;
    }
    for (;;) {
        unsigned slot = ring0_post(r), rpdf;
        uint64_t rxd = MEM_RX_RING + 16 * slot;
        uint32_t dw2;

        if (ndw) {
            ring0_send(r, pdf, dw, ndw);
            ndw = 0;
        }
        dw2 = qtest_readl(qts, rxd + 8);
        g_assert_cmphex(dw2 & DESC_DD, ==, DESC_DD);
        *len = dw2 & 0xfff;
        qtest_memread(qts, MEM_RX_BUF + 256 * slot, rsp, *len);
        g_assert_cmphex(get_be32(rsp + *len - 4), ==,
                        crc32c(rsp, *len - 4));
        rpdf = (dw2 >> 12) & 0xf;
        if (rpdf != PDF_HOTPLUG) {
            return rpdf;
        }
        /* Acknowledge: route, then event 7 with the adapter and PG */
        {
            uint32_t a[3] = {
                get_be32(rsp) & 0x7fffffffu, get_be32(rsp + 4),
                7 | ((get_be32(rsp + 8) & 0x3f) << 8) |
                ((get_be32(rsp + 8) >> 31 ? 3u : 2u) << 30),
            };

            ring0_send(r, PDF_NOTIFY, a, 3);
            r->ev_route[r->hp % 32] = ((uint64_t)(a[0] & 0xffffff) << 32) |
                                      a[1];
            r->ev[r->hp % 32] = (get_be32(rsp + 8) & 0x3f) |
                                (get_be32(rsp + 8) >> 31 << 8);
            r->hp++;
        }
    }
}

static void ring0_read(Ring0 *r, uint64_t route, unsigned cs, unsigned adp,
                       unsigned off, unsigned n, uint32_t *out)
{
    uint8_t rsp[256];
    unsigned len;

    g_assert_cmpuint(ring0_xfer(r, PDF_READ, route, cs, adp, off, n, NULL,
                                rsp, &len), ==, PDF_READ);
    g_assert_cmpuint(len, ==, 16 + 4 * n);
    for (unsigned i = 0; i < n; i++) {
        out[i] = get_be32(rsp + 12 + 4 * i);
    }
}

static uint32_t rd1(Ring0 *r, uint64_t route, unsigned cs, unsigned adp,
                    unsigned off)
{
    uint32_t v;

    ring0_read(r, route, cs, adp, off, 1, &v);
    return v;
}

static void ring0_write(Ring0 *r, uint64_t route, unsigned cs, unsigned adp,
                        unsigned off, unsigned n, const uint32_t *in)
{
    uint8_t rsp[256];
    unsigned len;

    g_assert_cmpuint(ring0_xfer(r, PDF_WRITE, route, cs, adp, off, n, in,
                                rsp, &len), ==, PDF_WRITE);
}

static void wr1(Ring0 *r, uint64_t route, unsigned cs, unsigned adp,
                unsigned off, uint32_t v)
{
    ring0_write(r, route, cs, adp, off, 1, &v);
}

static void rmw(Ring0 *r, uint64_t route, unsigned cs, unsigned adp,
                unsigned off, uint32_t clr, uint32_t set)
{
    wr1(r, route, cs, adp, off, (rd1(r, route, cs, adp, off) & ~clr) | set);
}

/* Capability @id in an adapter's chain (Guide 3.2.2) */
static unsigned adp_cap(Ring0 *r, uint64_t route, unsigned adp, unsigned id)
{
    unsigned ptr = rd1(r, route, CS_ADAPTER, adp, 1) & 0xff;

    for (int n = 0; ptr && n < 16; n++) {
        uint32_t h = rd1(r, route, CS_ADAPTER, adp, ptr);

        if (((h >> 8) & 0xff) == id) {
            return ptr;
        }
        ptr = h & 0xff;
    }
    g_assert_not_reached();
}

/* Path entry (Spec Table 8-22): @adp HopID 8 -> @out HopID 8 */
static void path8(Ring0 *r, uint64_t route, unsigned adp, unsigned out,
                  unsigned credits)
{
    uint32_t e[2] = {
        8 | (out << 11) | (credits << 17) | (1u << 31),
        1 | (3 << 8) | (credits ? 1u << 24 : (1u << 25 | 1u << 27)),
    };

    ring0_write(r, route, CS_PATH, adp, 16, 2, e);
}

/*
 * The slot's "endpoint" property, or "(gone)" when the slot device no
 * longer exists (qom-get answers with an error, e.g. a dock switch port
 * removed with its switch).
 */
static char *endpoint_state(QTestState *qts, const char *id)
{
    g_autofree char *path = g_strdup_printf("/machine/peripheral/%s", id);
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': 'endpoint'}}", path);
    char *s;

    s = g_strdup(qdict_haskey(rsp, "return") ?
                 qdict_get_str(rsp, "return") : "(gone)");

    qobject_unref(rsp);
    return s;
}

/*
 * i440FX, TB3 router on port 1 of a usb4-generic host with @model: the
 * software CM steps of the Framework capture over ring 0, then the PCIe
 * tunnel to the NVMe behind the tunnel bridge, then device_del.
 */
static void run_model(const char *model, uint32_t host_id)
{
    QTestState *qts = qtest_initf(
        "-nodefaults -machine pc -global PIIX4_PM.acpi-pci-hotplug-with-"
        "bridge-support=off -drive if=none,id=disk0,file=null-co://,"
        "format=raw "
        "-device usb4-tunnel-bridge,id=tp0,bus=pci.0,addr=0x5,chassis_nr=1,"
        "shpc-autoenable=on,msi=off,settle-ms=200 "
        "-device usb4-host,id=u4,bus=pci.0,addr=0x4,tunnel-port=tp0,"
        "msi=off,msix=off,host-model=%s "
        "-device usb4-device,id=enc0,bus=u4.0,port=1,drive=disk0,"
        "serial=QTTB3,dialect=tb3,lc-uuid=captured", model);
    static const uint32_t lc_uuid[4] = {
        0x000003c6, 0x18879000, 0x30efca23, 0x26d04222,
    };
    unsigned hport, hpd = 0, hpcie;
    uint32_t v[8];
    char *st;
    Ring0 r;

    ring0_start(&r, qts);
    g_assert_cmphex(rd1(&r, 0, CS_ROUTER, 0, 0), ==, host_id);
    /* Enumerate the host router (Guide 3.2.1): Valid, CMUV 1.0 */
    ring0_read(&r, 0, CS_ROUTER, 0, 1, 4, v);
    v[2] |= 1u << 31;
    v[3] = (v[3] & ~0xff00u) | 0x1000;
    ring0_write(&r, 0, CS_ROUTER, 0, 1, 4, v);

    /* TBT3-Compatible Mode on host USB4 port 1 (observed 0x00003301) */
    hport = adp_cap(&r, 0, 1, CAP_PORT);
    v[0] = rd1(&r, 0, CS_ADAPTER, 1, hport + 18);
    g_assert_cmphex(v[0] & 0x6ff, ==, 0x201);           /* TCM, ver 01h */
    g_assert_cmphex(v[0] & (1u << 13), ==, 1u << 13);   /* Router Detected */
    rmw(&r, 0, CS_ADAPTER, 1, 4, 1u << 31, 0);          /* clear Lock */

    /* Power-on state, then switch.c tb_switch_configure */
    ring0_read(&r, 1, CS_ROUTER, 0, 0, 5, v);
    g_assert_cmphex(v[0], ==, 0x15d38086);
    g_assert_cmphex(v[1], ==, 0x0602c005);
    g_assert_cmphex(v[4], ==, 0x0200000a);
    v[0] = 0x0612c105;
    v[1] = 1;
    v[2] = 1u << 31;
    v[3] = 0x020000ff;
    ring0_write(&r, 1, CS_ROUTER, 0, 1, 4, v);
    /* tb_plug_events_active(sw, true) */
    g_assert_cmphex(rd1(&r, 1, CS_ROUTER, 0, 0x29), ==, 0x4e05);
    wr1(&r, 1, CS_ROUTER, 0, 0x29, 0x4e01);
    g_assert_cmphex(rd1(&r, 1, CS_ROUTER, 0, 0x29), ==, 0x4e01);
    /* lc.c: UUID and SX_CTRL */
    ring0_read(&r, 1, CS_ROUTER, 0, 0x102, 4, v);
    g_assert(!memcmp(v, lc_uuid, sizeof(lc_uuid)));
    g_assert_cmphex(rd1(&r, 1, CS_ROUTER, 0, 0x1a9), ==, 0x160);
    wr1(&r, 1, CS_ROUTER, 0, 0x1a9, 0x40010160);
    g_assert_cmphex(rd1(&r, 1, CS_ROUTER, 0, 0x1a9), ==, 0x40010160);
    /* Plug events from the TB3 router (ADL-39) were acknowledged */
    g_assert_cmpuint(r.hp, >=, 3);

    /* PCIe tunnel: host PCIe Down of port 1 <-> TB3 PCIe Up (adapter 6) */
    for (unsigned a = 3; a < 16 && !hpd; a++) {
        uint8_t rsp[256];
        unsigned len;

        if (ring0_xfer(&r, PDF_READ, 0, CS_ADAPTER, a, 2, 1, NULL, rsp,
                       &len) == PDF_READ &&
            (get_be32(rsp + 12) & 0xffffff) == 0x100101) {
            hpd = a;
        }
    }
    g_assert(hpd);
    hpcie = adp_cap(&r, 0, hpd, CAP_PROTO);
    g_assert_cmphex(rd1(&r, 1, CS_ADAPTER, 6, 2), ==, 0x01100102);
    path8(&r, 0, hpd, 1, 0);
    path8(&r, 1, 1, 6, 32);
    path8(&r, 1, 6, 1, 0);
    path8(&r, 0, 1, hpd, 64);
    rmw(&r, 1, CS_ADAPTER, 6, 0x39, 0, 1u << 31);
    rmw(&r, 0, CS_ADAPTER, hpd, hpcie, 0, 1u << 31);
    g_assert_cmphex(rd1(&r, 1, CS_ADAPTER, 6, 0x39), ==, 0xc6210400);

    qtest_clock_step(qts, 300 * 1000 * 1000);           /* past settle-ms */
    st = endpoint_state(qts, "tp0");
    g_assert(strstr(st, "gate=open"));
    g_free(st);
    cfg_writel(qts, 0, 5 << 3, 0x18, 0x00010100);
    g_assert_cmphex(cfg_readl(qts, 1, 1 << 3, 0), ==, QEMU_NVME);

    /* device_del: the gate closes at once (AGENTS.md "Gate before...") */
    qtest_qmp_assert_success(qts, "{'execute': 'device_del', 'arguments': "
                             "{'id': 'enc0'}}");
    st = endpoint_state(qts, "tp0");
    g_assert(strstr(st, "gate=closed"));
    g_free(st);
    g_assert_cmphex(cfg_readl(qts, 1, 1 << 3, 0), ==, 0xffffffff);
    qtest_quit(qts);
}

static void test_minimal(void)
{
    run_model("minimal", 0x404046f4);
}

static void test_intel_adl(void)
{
    run_model("intel-adl", 0x463e8087);
}

static void test_amd(void)
{
    run_model("amd", 0x02080438);
}

/* amd: host-domain picks one of the four router device IDs; DROM name */
static void test_amd_identity(void)
{
    QTestState *qts = qtest_init("-nodefaults -machine pc "
                                 "-device usb4-host,id=u4,addr=04.0,"
                                 "host-model=amd,host-domain=3");
    uint32_t v[18];
    Ring0 r;

    ring0_start(&r, qts);
    g_assert_cmphex(rd1(&r, 0, CS_ROUTER, 0, 0), ==, 0x020b0438);
    /* Pink Sardine NHI #2 */
    g_assert_cmphex(cfg_readl(qts, 0, NHI_DEVFN, 0), ==, 0x16691022);
    /* DROM Read, 16 dwords at 0: vendor ID in the UID's top bits */
    memset(v, 0, sizeof(v));
    v[16] = 0x00080000;
    v[17] = 0x80000024;
    ring0_write(&r, 0, CS_ROUTER, 0, 9, 18, v);
    ring0_read(&r, 0, CS_ROUTER, 0, 9, 18, v);
    g_assert_cmphex(v[17] & 0x4000ffff, ==, 0x24);
    qtest_quit(qts);
}

/* Events of route @route since event number @from, as adapter | unplug << 8 */
static bool saw_ev(Ring0 *r, unsigned from, uint64_t route, unsigned ev)
{
    for (unsigned i = from; i < r->hp; i++) {
        if (r->ev_route[i % 32] == route && r->ev[i % 32] == ev) {
            return true;
        }
    }
    return false;
}

static unsigned count_ev(Ring0 *r, unsigned from, uint64_t route)
{
    unsigned n = 0;

    for (unsigned i = from; i < r->hp; i++) {
        n += r->ev_route[i % 32] == route;
    }
    return n;
}

/* Collect pending events: a harmless read lets them in */
static void settle(Ring0 *r)
{
    for (int i = 0; i < 4; i++) {
        qtest_clock_step(r->qts, 20 * 1000 * 1000);
        rd1(r, 0, CS_ROUTER, 0, 0);
    }
}

static void host_enumerate(Ring0 *r)
{
    uint32_t v[4];

    ring0_read(r, 0, CS_ROUTER, 0, 1, 4, v);
    v[2] |= 1u << 31;
    v[3] = (v[3] & ~0xff00u) | 0x1000;
    ring0_write(r, 0, CS_ROUTER, 0, 1, 4, v);
}

/* Unlock host lane 0 of the port, Plug Events + 1 = @pe, configure */
static void tb3_configure(Ring0 *r, uint64_t route, unsigned hlane,
                          uint32_t pe)
{
    uint32_t v[4] = { 0x0612c105, (uint32_t)route, 1u << 31, 0x020000ff };

    rmw(r, 0, CS_ADAPTER, hlane, 4, 1u << 31, 0);
    wr1(r, route, CS_ROUTER, 0, 0x29, pe);
    ring0_write(r, route, CS_ROUTER, 0, 1, 4, v);
    settle(r);
}

/* Bond host port 1 with the TB3 router at route 1 */
static void tb3_bond(Ring0 *r)
{
    unsigned l1 = adp_cap(r, 0, 1, CAP_LANE) + 1;
    unsigned l2 = adp_cap(r, 0, 2, CAP_LANE) + 1;

    rmw(r, 1, CS_ADAPTER, 1, 0x37, 0, 0x30);
    rmw(r, 1, CS_ADAPTER, 2, 0x37, 0, 0x30);
    rmw(r, 0, CS_ADAPTER, 1, l1, 0, 3u << 4);
    rmw(r, 0, CS_ADAPTER, 2, l2, 0, 3u << 4);
    rmw(r, 0, CS_ADAPTER, 1, l1, 0, 1u << 15);
    settle(r);
}

/*
 * Plug Events dword 1 disables (Linux tb_regs.h TB_PLUG_EVENTS_*): with
 * bits 3 and 4 set the TB3 router sends no lane or DP OUT events, also
 * not after bonding; with bit 4 only its lane 1 plug still comes; events
 * flow again once the bits are cleared.
 */
static void test_events(void)
{
    QTestState *qts = qtest_init("-nodefaults -machine pc "
                                 "-device usb4-host,id=u4,addr=04.0 "
                                 "-device usb4-device,id=enc0,bus=u4.0,"
                                 "port=1,dialect=tb3");
    unsigned from;
    Ring0 r;

    ring0_start(&r, qts);
    host_enumerate(&r);
    settle(&r);

    /* lane and DP OUT events disabled */
    from = r.hp;
    tb3_configure(&r, 1, 1, 0x4e19);
    g_assert_cmpuint(count_ev(&r, from, 1), ==, 0);
    from = r.hp;
    tb3_bond(&r);
    g_assert(saw_ev(&r, from, 0, 2 | 1 << 8));      /* host lane 1 unplug */
    g_assert_cmpuint(count_ev(&r, from, 1), ==, 0);

    /* a new dock with DP OUT events disabled: only its lane 1 plug */
    qtest_qmp_assert_success(qts, "{'execute': 'device_del', 'arguments': "
                             "{'id': 'enc0'}}");
    settle(&r);
    qtest_qmp_assert_success(qts, "{'execute': 'device_add', 'arguments': "
                             "{'driver': 'usb4-device', 'bus': 'u4.0', "
                             "'id': 'enc1', 'port': 1, 'dialect': 'tb3'}}");
    settle(&r);
    from = r.hp;
    tb3_configure(&r, 1, 1, 0x4e15);
    g_assert_cmpuint(count_ev(&r, from, 1), ==, 1);
    g_assert(saw_ev(&r, from, 1, 2));

    /* lane events disabled, then enabled again before bonding */
    qtest_qmp_assert_success(qts, "{'execute': 'device_del', 'arguments': "
                             "{'id': 'enc1'}}");
    settle(&r);
    qtest_qmp_assert_success(qts, "{'execute': 'device_add', 'arguments': "
                             "{'driver': 'usb4-device', 'bus': 'u4.0', "
                             "'id': 'enc2', 'port': 1, 'dialect': 'tb3'}}");
    settle(&r);
    from = r.hp;
    tb3_configure(&r, 1, 1, 0x4e0d);
    g_assert_cmpuint(count_ev(&r, from, 1), ==, 2);
    g_assert(saw_ev(&r, from, 1, 9) && saw_ev(&r, from, 1, 10));
    wr1(&r, 1, CS_ROUTER, 0, 0x29, 0x4e01);
    from = r.hp;
    tb3_bond(&r);
    g_assert(saw_ev(&r, from, 1, 2 | 1 << 8));      /* TB3 lane 1 unplug */
    qtest_quit(qts);
}

/*
 * DMA port flash read (docs/ICM-PROTOCOL.md 5.2) on the dock's Host
 * Interface adapter 5: @n dwords from flash byte @addr into @out.
 */
static void dma_read(Ring0 *r, uint64_t route, uint32_t addr, unsigned n,
                     uint32_t *out)
{
    uint32_t in = (2u << 28) | ((n & 0xf) << 24) | (addr & 0xfffffc) | 1;

    wr1(r, route, CS_ADAPTER, 5, 0x4f, in);
    /* request bit cleared, outbound valid with the command, status 0 */
    g_assert_cmphex(rd1(r, route, CS_ADAPTER, 5, 0x4f), ==, in & ~1u);
    g_assert_cmphex(rd1(r, route, CS_ADAPTER, 5, 0x50), ==, 0x20000020);
    ring0_read(r, route, CS_ADAPTER, 5, 0x3f, n, out);
}

/* Data window dwords as flash bytes: little-endian, as the port fills it */
static void put_le32s(uint8_t *p, const uint32_t *v, unsigned nbytes)
{
    for (unsigned i = 0; i < nbytes; i++) {
        p[i] = v[i / 4] >> (8 * (i % 4));
    }
}

static uint8_t drom_crc8(const uint8_t *p, size_t n)
{
    uint8_t c = 0xff;

    while (n--) {
        c ^= *p++;
        for (int b = 0; b < 8; b++) {
            c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x07) : c << 1;
        }
    }
    return c;
}

/*
 * The TS3 Plus's DMA port under a software CM. Observed (Framework 13,
 * linux-ts3plus): adapter 5 is Host Interface typed with dword 0
 * 0x15788086, the outbound word reads 0 at power-on, and flash reads give
 * the flash size dwords at 0x44 and NVM version 44.0 at 0x08. Windows'
 * built-in CM reads the DROM from the flash at the offset of router dword
 * 0x34 and the eGPU dword at 0x734, whose bit 8 must be clear for a
 * dock (inferred from Windows' behaviour, docs/USB4-HOSTS.md 8).
 */
static void test_dma_port(void)
{
    QTestState *qts = qtest_init("-nodefaults -machine pc "
                                 "-device usb4-host,id=u4,addr=04.0 "
                                 "-device usb4-device,id=enc0,bus=u4.0,"
                                 "port=1,dialect=tb3");
    uint8_t drom[256];
    uint32_t v[16], base;
    unsigned len;
    Ring0 r;

    ring0_start(&r, qts);
    host_enumerate(&r);
    settle(&r);
    tb3_configure(&r, 1, 1, 0x4e01);

    ring0_read(&r, 1, CS_ADAPTER, 5, 0, 3, v);
    g_assert_cmphex(v[0], ==, 0x15788086);
    g_assert_cmphex(v[1] & 0xff, ==, 0x3e);
    g_assert_cmphex(v[2], ==, 0x01000002);
    g_assert_cmphex(rd1(&r, 1, CS_ADAPTER, 5, 0x3e), ==, 0x13010552);
    g_assert_cmphex(rd1(&r, 1, CS_ADAPTER, 5, 0x50), ==, 0);

    dma_read(&r, 1, 0x44, 2, v);
    g_assert_cmphex(v[0], ==, 0xaaaa2b2d);
    g_assert_cmphex(v[1], ==, 0x0428a804);
    dma_read(&r, 1, 0x08, 1, v);
    g_assert_cmphex(v[0], ==, 0x10440000);
    dma_read(&r, 1, 0x734, 1, v);
    g_assert_cmphex(v[0] & 0x100, ==, 0);

    /* The DROM at the EEPROM offset: header, then the rest, CRCs valid */
    base = rd1(&r, 1, CS_ROUTER, 0, 0x34);
    g_assert_cmphex(base, ==, 0x210);
    dma_read(&r, 1, base, 4, v);
    put_le32s(drom, v, 16);
    len = 13 + ((drom[14] | drom[15] << 8) & 0xfff);
    g_assert_cmpuint(len, <=, sizeof(drom));
    for (unsigned off = 16; off < len; off += 64) {
        dma_read(&r, 1, base + off, 16, v);
        put_le32s(drom + off, v, MIN(64, sizeof(drom) - off));
    }
    g_assert_cmphex(drom_crc8(drom + 1, 8), ==, drom[0]);
    g_assert_cmphex(crc32c(drom + 13, len - 13), ==,
                    drom[9] | drom[10] << 8 | drom[11] << 16 |
                    (uint32_t)drom[12] << 24);

    /* Other commands fail with an access error; reset clears outbound */
    wr1(&r, 1, CS_ADAPTER, 5, 0x4f, (1u << 28) | 1);
    g_assert_cmphex(rd1(&r, 1, CS_ADAPTER, 5, 0x50), ==, 0x20000012);
    qtest_qmp_assert_success(qts, "{'execute': 'device_del', 'arguments': "
                             "{'id': 'enc0'}}");
    settle(&r);
    qtest_qmp_assert_success(qts, "{'execute': 'device_add', 'arguments': "
                             "{'driver': 'usb4-device', 'bus': 'u4.0', "
                             "'id': 'enc1', 'port': 1, 'dialect': 'tb3'}}");
    settle(&r);
    tb3_configure(&r, 1, 1, 0x4e01);
    g_assert_cmphex(rd1(&r, 1, CS_ADAPTER, 5, 0x50), ==, 0);
    qtest_quit(qts);
}

/*
 * Two default TB3 docks get two link controller UUIDs (what Linux shows
 * as unique_id and bolt stores), neither the captured one, and keep them
 * across a re-plug; lc-uuid=captured is covered by run_model().
 */
static void test_two_docks(void)
{
    QTestState *qts = qtest_init("-nodefaults -machine pc "
                                 "-device usb4-host,id=u4,addr=04.0 "
                                 "-device usb4-device,id=enc0,bus=u4.0,"
                                 "port=1,dialect=tb3,serial=A "
                                 "-device usb4-device,id=enc1,bus=u4.0,"
                                 "port=2,dialect=tb3,serial=B");
    uint32_t a[4], b[4], a2[4];
    Ring0 r;

    ring0_start(&r, qts);
    rmw(&r, 0, CS_ADAPTER, 1, 4, 1u << 31, 0);
    rmw(&r, 0, CS_ADAPTER, 3, 4, 1u << 31, 0);
    ring0_read(&r, 1, CS_ROUTER, 0, 0x102, 4, a);
    ring0_read(&r, 3, CS_ROUTER, 0, 0x102, 4, b);
    g_assert(memcmp(a, b, sizeof(a)));
    g_assert_cmphex(a[0], !=, 0x000003c6);
    g_assert_cmphex(b[0], !=, 0x000003c6);
    qtest_qmp_assert_success(qts, "{'execute': 'device_del', 'arguments': "
                             "{'id': 'enc0'}}");
    qtest_qmp_assert_success(qts, "{'execute': 'device_add', 'arguments': "
                             "{'driver': 'usb4-device', 'bus': 'u4.0', "
                             "'id': 'enc0', 'port': 1, 'dialect': 'tb3', "
                             "'serial': 'A'}}");
    rmw(&r, 0, CS_ADAPTER, 1, 4, 1u << 31, 0);
    ring0_read(&r, 1, CS_ROUTER, 0, 0x102, 4, a2);
    g_assert(!memcmp(a, a2, sizeof(a)));
    qtest_quit(qts);
}

/*
 * Two hosts, each with a default dock (no serial) on port 1: the docks'
 * link controller UUIDs differ (review P2: the per-device seed alone has
 * no host identity).
 */
static void test_two_hosts(void)
{
    QTestState *qts = qtest_init("-nodefaults -machine pc "
                                 "-device usb4-host,id=u4,addr=04.0 "
                                 "-device usb4-host,id=u5,addr=05.0 "
                                 "-device usb4-device,bus=u4.0,port=1,"
                                 "dialect=tb3 "
                                 "-device usb4-device,bus=u5.0,port=1,"
                                 "dialect=tb3");
    uint32_t a[4], b[4];
    Ring0 r;

    nhi_devfn = 4 << 3;
    ring0_start(&r, qts);
    rmw(&r, 0, CS_ADAPTER, 1, 4, 1u << 31, 0);
    ring0_read(&r, 1, CS_ROUTER, 0, 0x102, 4, a);
    cfg_writel(qts, 0, 4 << 3, 0x04, 0);        /* host u4 off the bus */
    nhi_devfn = 5 << 3;
    ring0_start(&r, qts);
    rmw(&r, 0, CS_ADAPTER, 1, 4, 1u << 31, 0);
    ring0_read(&r, 1, CS_ROUTER, 0, 0x102, 4, b);
    nhi_devfn = NHI_DEVFN;
    g_assert(memcmp(a, b, sizeof(a)));
    qtest_quit(qts);
}

/*
 * A two-deep chain as in the linux-ts3plus-orico capture: the ASM2464
 * (USB4 device router) behind the TB3 dock's downstream port, reached at
 * route 0x301 once the dock is configured.
 */
static void test_chain(void)
{
    QTestState *qts = qtest_init("-nodefaults -machine pc "
                                 "-device usb4-host,id=u4,addr=04.0 "
                                 "-device usb4-device,id=enc0,bus=u4.0,"
                                 "port=1,dialect=tb3,downstream-ports=1 "
                                 "-device usb4-device,id=enc1,bus=u4.0,"
                                 "parent=enc0,port=1,device-model=asm2464");
    uint32_t v[5];
    Ring0 r;

    ring0_start(&r, qts);
    host_enumerate(&r);
    settle(&r);
    tb3_configure(&r, 1, 1, 0x4e01);
    ring0_read(&r, 0x301, CS_ROUTER, 0, 0, 5, v);
    g_assert_cmphex(v[0], ==, 0x2463174c);
    g_assert_cmphex(v[1], ==, 0x000101c0);
    /* the dock's downstream lane is in CL0 */
    g_assert_cmphex(rd1(&r, 1, CS_ADAPTER, 3, 0x37) >> 26, ==, 2);
    qtest_quit(qts);
}

/* ------------------------------------------------------------------ */
/* Chained PCIe tunnel: host -> TB3 dock -> ASM2464 -> NVMe (q35)       */
/* ------------------------------------------------------------------ */

#define CHAIN_BAR0      0xd0000000u     /* host interface, off the window */
#define CHAIN_WIN       0xe0000000u     /* 1 MiB window down to the NVMe */
#define CHAIN_WIN_REG   0xe000e000u
#define NVME_CSTS       0x1c
#define TP0             "/machine/peripheral/tp0"
#define DOCK_DSP        "tp0-sw1-usb4dp1"   /* dock's PCIe Down 7, PCI side */
#define DOCK_DSP_PATH   "/machine/peripheral/" DOCK_DSP
/* PCI buses as the test numbers them */
#define BUS_DOCK_USP    1   /* dock switch upstream port */
#define BUS_DOCK_DSP    2   /* its downstream ports: NVMe slot, usb4dp1 */
#define BUS_DOCK_NVME   3
#define BUS_ASM_USP     4   /* behind usb4dp1: ASM2464 upstream port */
#define BUS_ASM_DSP     5
#define BUS_NVME        6

/* Wait for USB4_TUNNEL_ENDPOINT @stage from the slot at @path */
static uint64_t wait_ep_stage(QTestState *qts, const char *path,
                              const char *stage)
{
    for (;;) {
        QDict *ev = qtest_qmp_eventwait_ref(qts, "USB4_TUNNEL_ENDPOINT");
        QDict *data = qdict_get_qdict(ev, "data");
        bool match = !strcmp(qdict_get_str(data, "stage"), stage) &&
                     !strcmp(qdict_get_str(data, "qom-path"), path);
        uint64_t gen = qdict_get_int(data, "generation");

        qobject_unref(ev);
        if (match) {
            return gen;
        }
    }
}

static char *slot_identity(QTestState *qts, const char *id)
{
    g_autofree char *path = g_strdup_printf("/machine/peripheral/%s", id);
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-get', 'arguments': "
                           "{'path': %s, 'property': 'x-identity'}}", path);
    char *s;

    g_assert(qdict_haskey(rsp, "return"));
    s = g_strdup(qdict_get_str(rsp, "return"));

    qobject_unref(rsp);
    return s;
}

static bool gate_open(QTestState *qts, const char *id)
{
    g_autofree char *st = endpoint_state(qts, id);

    return strstr(st, "gate=open") != NULL;
}

/* The slot still exists and its gate is closed */
static bool gate_closed(QTestState *qts, const char *id)
{
    g_autofree char *st = endpoint_state(qts, id);

    return strstr(st, "gate=closed") != NULL;
}

/* Bus numbers and the one memory window of a bridge on the path */
static void chain_bridge(QTestState *qts, int bus, int devfn, int sec,
                         int sub)
{
    cfg_writel(qts, bus, devfn, 0x18, (sub << 16) | (sec << 8) | bus);
    cfg_writel(qts, bus, devfn, 0x20, CHAIN_WIN_REG);
    cfg_writel(qts, bus, devfn, 0x04, 0x0006);
}

/* PCIe capability (ID 10h) of a function */
static int exp_cap(QTestState *qts, int bus, int devfn)
{
    int pos = cfg_readl(qts, bus, devfn, 0x34) & 0xfc;

    while (pos) {
        uint32_t h = cfg_readl(qts, bus, devfn, pos);

        if ((h & 0xff) == 0x10) {
            return pos;
        }
        pos = (h >> 8) & 0xfc;
    }
    g_assert_not_reached();
}

/* Slot Control: power on, power indicator on (as pciehp does) */
static void slot_power(QTestState *qts, int bus, int devfn)
{
    cfg_writel(qts, bus, devfn, exp_cap(qts, bus, devfn) + 0x18, 0x0100);
}

/*
 * The linux-ts3plus-orico capture (tests/captures/framework13-12th):
 * intel-adl host, the TS3 Plus on host port 2 (lane adapter 3, router
 * 3), the ORICO ASM2464 on the dock's downstream port (lane adapter 3,
 * router 303). A software CM enumerates both routers and builds the two
 * PCIe tunnels Linux built, with the HopIDs and credits of the capture
 * (dmesg 34.65 s): 0:9 <-> 3:6, then 3:7 <-> 303:3.
 */
static QTestState *chain_start(Ring0 *r)
{
    QTestState *qts = qtest_init(
        "-machine q35 -global ICH9-LPC.acpi-pci-hotplug-with-bridge-support"
        "=off -drive if=none,id=disk0,file=null-co://,format=raw "
        "-device usb4-tunnel-port,id=tp0,bus=pcie.0,addr=0x3,chassis=1,"
        "settle-ms=200 "
        "-device usb4-host,id=u4,bus=pcie.0,addr=0x4,tunnel-port2=tp0,"
        "host-model=intel-adl "
        "-device usb4-device,id=enc0,bus=u4.0,port=2,dialect=tb3,"
        "downstream-ports=1,lc-uuid=captured "
        "-device usb4-device,id=enc1,bus=u4.0,parent=enc0,port=1,"
        "drive=disk0,serial=QTCHAIN,device-model=asm2464");
    uint32_t v[5];
    unsigned hpcie;
    int i;

    bar0 = CHAIN_BAR0;
    ring0_start(r, qts);
    host_enumerate(r);
    settle(r);
    /* the dock at route 3 (host lane adapter 3) */
    tb3_configure(r, 3, 3, 0x4e01);
    g_assert_cmphex(rd1(r, 3, CS_ROUTER, 0, 0), ==, 0x15d38086);
    /* the dock's downstream lane (adapter 3) is in CL0 */
    g_assert_cmphex(rd1(r, 3, CS_ADAPTER, 3, 0x37) >> 26, ==, 2);

    /* the ASM2464 at route 0x303, depth 2 (captured writes at 34.368 s) */
    ring0_read(r, 0x303, CS_ROUTER, 0, 0, 5, v);
    g_assert_cmphex(v[0], ==, 0x2463174c);
    v[0] = 0x002101c0;
    v[1] = 0x303;
    v[2] = 1u << 31;
    v[3] = 0x2000100a;
    ring0_write(r, 0x303, CS_ROUTER, 0, 1, 4, v);
    wr1(r, 0x303, CS_ROUTER, 0, 5, 0x01000000);         /* PTO */
    wr1(r, 0x303, CS_ROUTER, 0, 5, 0x81000000);         /* CV */
    for (i = 0; i < 40 && !(rd1(r, 0x303, CS_ROUTER, 0, 6) & (1u << 25));
         i++) {
        qtest_clock_step(qts, 50 * 1000 * 1000);
    }
    g_assert_cmphex(rd1(r, 0x303, CS_ROUTER, 0, 6) & (1u << 25), ==,
                    1u << 25);                          /* CR */

    /*
     * Bond the dock-ASM2464 link as the capture shows (34.38 s): Target
     * Link Width dual on 3:3, 3:4, 303:1, 303:2, then LB on 3:3; the
     * dock reports its lane 1 (adapter 4) unplugged and its lane 0 reads
     * dual.
     */
    rmw(r, 3, CS_ADAPTER, 3, 0x37, 0, 0x30);
    rmw(r, 3, CS_ADAPTER, 4, 0x37, 0, 0x30);
    rmw(r, 0x303, CS_ADAPTER, 1, 0x81, 0, 0x30);
    rmw(r, 0x303, CS_ADAPTER, 2, 0x81, 0, 0x30);
    i = r->hp;
    rmw(r, 3, CS_ADAPTER, 3, 0x37, 0, 1u << 15);
    settle(r);
    g_assert(saw_ev(r, i, 3, 4 | 1 << 8));
    g_assert_cmphex(rd1(r, 3, CS_ADAPTER, 3, 0x37) & 0x03f08000, ==,
                    0x00200000);                        /* dual, LB clear */

    /* PCI side: the tunnel port's slot powered */
    slot_power(qts, 0, 3 << 3);

    /* PCIe tunnel 0:9 <-> 3:6 (Down 0:9 -> 0:3 -> 3:1 -> 3:6) */
    hpcie = adp_cap(r, 0, 9, CAP_PROTO);
    path8(r, 3, 1, 6, 32);
    path8(r, 0, 9, 3, 0);
    path8(r, 0, 3, 9, 64);
    path8(r, 3, 6, 1, 0);
    rmw(r, 3, CS_ADAPTER, 6, 0x39, 0, 1u << 31);
    rmw(r, 0, CS_ADAPTER, 9, hpcie, 0, 1u << 31);
    g_assert_cmphex(rd1(r, 3, CS_ADAPTER, 6, 0x39), ==, 0xc6210400);
    wait_ep_stage(qts, TP0, "inserted");
    g_assert(gate_open(qts, "tp0"));

    /*
     * The dock's PCIe switch: upstream port on bus 1, its downstream
     * ports on bus 2 (device 0: the dock's own endpoint slot, device 1:
     * the hot-plug port that stands for PCIe Down adapter 7).
     */
    chain_bridge(qts, 0, 3 << 3, BUS_DOCK_USP, BUS_NVME);
    chain_bridge(qts, BUS_DOCK_USP, 0, BUS_DOCK_DSP, BUS_NVME);
    cfg_writel(qts, BUS_DOCK_DSP, 0, 0x18,
               (BUS_DOCK_NVME << 16) | (BUS_DOCK_NVME << 8) | BUS_DOCK_DSP);
    chain_bridge(qts, BUS_DOCK_DSP, 1 << 3, BUS_ASM_USP, BUS_NVME);
    slot_power(qts, BUS_DOCK_DSP, 1 << 3);
    g_assert(!gate_open(qts, DOCK_DSP));       /* nothing behind it yet */
    g_assert_cmphex(cfg_readl(qts, BUS_ASM_USP, 0, 0), ==, 0xffffffff);

    /*
     * PCIe tunnel 3:7 <-> 303:3: HopID 8 on 303:1, 3:7, 3:3 and 303:3,
     * then PCIe Path Enable on 303:3 and 3:7 (captured order).
     */
    path8(r, 0x303, 1, 3, 64);
    path8(r, 3, 7, 3, 0);
    path8(r, 0x303, 3, 1, 0);
    path8(r, 3, 3, 7, 32);
    rmw(r, 0x303, CS_ADAPTER, 3, 9, 0, 1u << 31);
    g_assert(!gate_open(qts, DOCK_DSP));       /* 3:7 not enabled yet */
    rmw(r, 3, CS_ADAPTER, 7, 0x39, 0, 1u << 31);
    wait_ep_stage(qts, DOCK_DSP_PATH, "inserted");
    g_assert(gate_open(qts, DOCK_DSP));

    /*
     * Both slot identities (usb4_tunnel_slot_identity(), what restore
     * records are keyed by) name the chain inputs: the dock with its
     * downstream port at the tunnel port, the ASM2464 and its drive at
     * the dock's port.
     */
    {
        g_autofree char *id0 = slot_identity(qts, "tp0");
        g_autofree char *id1 = slot_identity(qts, DOCK_DSP);

        g_assert(strstr(id0, "/enc0;") && strstr(id0, "ndfp=1") &&
                 strstr(id0, "asm2464=0"));
        g_assert(strstr(id1, "/enc1;") && strstr(id1, "drive=disk0;") &&
                 strstr(id1, "serial=QTCHAIN;") &&
                 strstr(id1, "asm2464=1") && strstr(id1, "ndfp=0"));
    }

    /* ASM2464 switch behind the dock's port, then the NVMe */
    g_assert_cmphex(cfg_readl(qts, BUS_ASM_USP, 0, 0), ==, 0x24631b21);
    chain_bridge(qts, BUS_ASM_USP, 0, BUS_ASM_DSP, BUS_NVME);
    chain_bridge(qts, BUS_ASM_DSP, 0, BUS_NVME, BUS_NVME);
    g_assert_cmphex(cfg_readl(qts, BUS_NVME, 0, 0), ==, QEMU_NVME);
    cfg_writel(qts, BUS_NVME, 0, 0x10, CHAIN_WIN);
    cfg_writel(qts, BUS_NVME, 0, 0x14, 0);
    cfg_writel(qts, BUS_NVME, 0, 0x04, 0x0006);
    g_assert_cmphex(qtest_readl(qts, CHAIN_WIN + NVME_CSTS), ==, 0);
    return qts;
}

/* Hold or release stages 2-4 of the slot at @path (x-hold-deferred) */
static void hold_deferred(QTestState *qts, const char *path, bool hold)
{
    qtest_qmp_assert_success(qts, "{'execute': 'qom-set', 'arguments': "
                             "{'path': %s, 'property': 'x-hold-deferred', "
                             "'value': %i}}", path, hold);
}

/*
 * Leaf first: device_del of the ASM2464 closes the dock port's gate in
 * the same call (config, MMIO), the dock stays reachable; then device_del
 * of the dock closes the tunnel port's gate.
 */
static void test_chain_pcie(void)
{
    Ring0 r;
    QTestState *qts = chain_start(&r);

    hold_deferred(qts, DOCK_DSP_PATH, true);
    qtest_qmp_assert_success(qts, "{'execute': 'device_del', 'arguments': "
                             "{'id': 'enc1'}}");
    g_assert(gate_closed(qts, DOCK_DSP));
    g_assert(gate_open(qts, "tp0"));
    g_assert_cmphex(cfg_readl(qts, BUS_NVME, 0, 0), ==, 0xffffffff);
    g_assert_cmphex(cfg_readl(qts, BUS_ASM_USP, 0, 0), ==, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, CHAIN_WIN + NVME_CSTS), ==, 0xffffffff);
    g_assert_cmphex(cfg_readl(qts, BUS_DOCK_USP, 0, 0), !=, 0xffffffff);
    g_assert_cmphex(cfg_readl(qts, BUS_DOCK_DSP, 1 << 3, 0), !=, 0xffffffff);
    /* the dock's PCIe Down adapter 7: no tunnel any more */
    g_assert_cmphex(rd1(&r, 3, CS_ADAPTER, 7, 0x39), !=, 0xc6210400);
    hold_deferred(qts, DOCK_DSP_PATH, false);
    wait_ep_stage(qts, DOCK_DSP_PATH, "removed");
    g_assert_cmphex(cfg_readl(qts, BUS_ASM_USP, 0, 0), ==, 0xffffffff);

    hold_deferred(qts, TP0, true);
    qtest_qmp_assert_success(qts, "{'execute': 'device_del', 'arguments': "
                             "{'id': 'enc0'}}");
    g_assert(gate_closed(qts, "tp0"));
    g_assert_cmphex(cfg_readl(qts, BUS_DOCK_USP, 0, 0), ==, 0xffffffff);
    hold_deferred(qts, TP0, false);
    wait_ep_stage(qts, TP0, "removed");
    bar0 = 0xe0000000u;
    qtest_quit(qts);
}

/*
 * Root first: device_del of the dock with the chained tunnel up closes
 * both gates in the same call (the chained tunnel goes down first, leaf
 * first), before either level is quiesced or removed. Stages 2-4 are
 * held at the tunnel port, so the dock's switch, whose port is checked,
 * is still there afterwards.
 */
static void test_chain_pcie_dock(void)
{
    Ring0 r;
    QTestState *qts = chain_start(&r);

    hold_deferred(qts, TP0, true);
    qtest_qmp_assert_success(qts, "{'execute': 'device_del', 'arguments': "
                             "{'id': 'enc0'}}");
    g_assert(gate_closed(qts, "tp0"));
    g_assert(gate_closed(qts, DOCK_DSP));
    g_assert_cmphex(qtest_readl(qts, CHAIN_WIN + NVME_CSTS), ==, 0xffffffff);
    g_assert_cmphex(cfg_readl(qts, BUS_NVME, 0, 0), ==, 0xffffffff);
    g_assert_cmphex(cfg_readl(qts, BUS_DOCK_USP, 0, 0), ==, 0xffffffff);
    hold_deferred(qts, TP0, false);
    wait_ep_stage(qts, TP0, "removed");
    bar0 = 0xe0000000u;
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/usb4-tb3dev/bad-config", test_bad_config);
    qtest_add_func("/usb4-tb3dev/minimal", test_minimal);
    qtest_add_func("/usb4-tb3dev/intel-adl", test_intel_adl);
    qtest_add_func("/usb4-tb3dev/amd", test_amd);
    qtest_add_func("/usb4-tb3dev/amd-identity", test_amd_identity);
    qtest_add_func("/usb4-tb3dev/events", test_events);
    qtest_add_func("/usb4-tb3dev/dma-port", test_dma_port);
    qtest_add_func("/usb4-tb3dev/two-docks", test_two_docks);
    qtest_add_func("/usb4-tb3dev/two-hosts", test_two_hosts);
    qtest_add_func("/usb4-tb3dev/chain", test_chain);
    qtest_add_func("/usb4-tb3dev/chain-pcie", test_chain_pcie);
    qtest_add_func("/usb4-tb3dev/chain-pcie-dock", test_chain_pcie_dock);
    return g_test_run();
}
