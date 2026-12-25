/*
 * Standalone test for the USB4 fabric: a minimal software connection
 * manager driving usb4-ctl.c, usb4-fabric.c, usb4-router.c,
 * usb4-drom.c and usb4-tunnel.c through ring 0 frames.
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Build and run: tests/usb4/run-fabric-test.sh (MSYS2 gcc + glib).
 * Set USB4_TRACE=1 to print the fabric trace events.
 */
#include "qemu/osdep.h"
#include "hw/usb4/usb4-fabric-int.h"

/* The standalone router harness has no XDomain transport. */
void usb4_peer_bond(struct USB4Peer *s) {}
void usb4_peer_clear(struct USB4Peer *s) {}
void usb4_peer_send(struct USB4Peer *s, unsigned hop, uint8_t pdf,
                    const uint8_t *data, size_t len) {}
void usb4_host_peer_rx(USB4Host *h, unsigned ring, uint8_t pdf,
                       const uint8_t *data, size_t len) {}
void usb4_peer_control(USB4Router *hr, uint64_t route, uint8_t pdf,
                       const uint8_t *frame, size_t len) {}

int usb4_test_trace;
static int failures, checks;

#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
        fprintf(stderr, __VA_ARGS__); \
        fputc('\n', stderr); \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* Fakes for the neighbours of the fabric                               */
/* ------------------------------------------------------------------ */

struct USB4Device {
    const char *serial;
    void *router;
    unsigned ndfp;          /* downstream USB4 ports */
    int tp;                 /* fake tunnel target behind its PCIe Down */
    USB4Dialect dialect;
    USB4DeviceModel model;
    uint64_t uid;
    bool lc_captured;       /* tb3: lc-uuid=captured */
};

typedef struct Frame {
    uint8_t pdf;
    unsigned ndw;
    uint32_t dw[64];
} Frame;

#define RXQ 256
static Frame rxq[RXQ];
static unsigned rx_head, rx_tail;
static int fake_host, fake_tp;

void usb4_host_rx_frame(USB4Host *h, uint8_t pdf, const uint8_t *frame,
                        size_t len)
{
    Frame *f = &rxq[rx_tail % RXQ];

    CHECK(usb4_ctl_frame_crc_ok(frame, len), "rx frame CRC");
    CHECK(len % 4 == 0 && len >= 12 && len <= USB4_CTL_MAX_FRAME,
          "rx len %zu", len);
    f->pdf = pdf;
    f->ndw = len / 4 - 1;
    for (unsigned i = 0; i < f->ndw; i++) {
        f->dw[i] = usb4_get_be32(frame + 4 * i);
    }
    /* ICM payloads (R5) carry no route string */
    CHECK(pdf == USB4_PDF_ICM_EVENT || pdf == USB4_PDF_ICM_RESP ||
          (f->dw[0] & 0x80000000u), "CM bit set in upstream packet");
    rx_tail++;
}

#ifndef FABRIC_TEST_ICM
/* The harness runs without the emulated ICM (f->icm stays NULL). */
void usb4_icm_hotplug(USB4ICM *icm, USB4Router *r, unsigned adapter,
                      bool unplug)
{
    CHECK(0, "ICM hot plug without an ICM");
}
#endif

void usb4_host_tx_resume(USB4Host *h)
{
}

#ifndef FABRIC_TEST_ICM
void usb4_icm_reset(USB4ICM *icm, bool wakeup)
{
    CHECK(0, "ICM reset without an ICM");
}
#endif

/* Link retrain (usb4-tunnel-slot.c): no PCIe side in the harness. */
void usb4_tunnel_retrain_recheck(void)
{
}

void usb4_tunnel_port_reattach(USB4TunnelPort *p, USB4Device *dev)
{
}

USB4Fabric *usb4_host_get_fabric(USB4Host *h)
{
    return NULL;
}

USB4TunnelPort *usb4_host_get_port_tunnel(USB4Host *h, unsigned port)
{
    return port == 1 || port == 2 ? (USB4TunnelPort *)&fake_tp : NULL;
}

static int tp_calls;
static USB4TunnelState tp_state;
static USB4TunnelReason tp_reason;
static USB4Device *tp_dev;
static USB4TunnelPort *tp_last;

/* Per-device tunnel transitions, for the daisy chain test */
#define TPLOG 16
static struct { USB4Device *dev; USB4TunnelState st; USB4TunnelReason why;
                USB4TunnelPort *tp; } tplog[TPLOG];
static unsigned n_tplog;

USB4TunnelPort *usb4_device_get_pcie_down_target(USB4Device *d,
                                                 unsigned dport)
{
    CHECK(dport == 1, "downstream port %u", dport);
    return (USB4TunnelPort *)&d->tp;
}

uint16_t usb4_device_pcie_down_rid(USB4Device *d, unsigned dport)
{
    return 0x0300 | dport;
}

bool usb4_device_dock(USB4Device *d)
{
    return true;
}

unsigned usb4_device_downstream_ports(USB4Device *d)
{
    return d->ndfp;
}

/* Device names; a replay may give the captured ones */
static const char *fake_vendor_name, *fake_model_name;

const char *usb4_device_vendor_name(USB4Device *d)
{
    if (fake_vendor_name) {
        return fake_vendor_name;
    }
    return d->dialect == USB4_DIALECT_TB3 ? "QEMU Thunderbolt" : "QEMU";
}

const char *usb4_device_model_name(USB4Device *d)
{
    return fake_model_name ? fake_model_name : "USB4 NVMe Enclosure";
}

void usb4_tunnel_port_set_state(USB4TunnelPort *p, USB4Device *dev,
                                USB4TunnelState st, USB4TunnelReason why)
{
    CHECK(dev != NULL, "tunnel transition without device");
    if (n_tplog < TPLOG) {
        tplog[n_tplog].dev = dev;
        tplog[n_tplog].st = st;
        tplog[n_tplog].why = why;
        tplog[n_tplog].tp = p;
        n_tplog++;
    }
    tp_last = p;
    if (p != (USB4TunnelPort *)&fake_tp) {
        return;
    }
    tp_calls++;
    tp_state = st;
    tp_reason = why;
    tp_dev = dev;
}

static int u3_calls;
static USB4Device *u3_dev;
static USB4TunnelState u3_state;
static USB4TunnelReason u3_reason;

void usb4_device_usb3_tunnel(USB4Device *d, USB4TunnelState st,
                             USB4TunnelReason why)
{
    CHECK(d != NULL, "USB3 transition without device");
    u3_calls++;
    u3_state = st;
    u3_reason = why;
    u3_dev = d;
}

USB4DeviceModel usb4_device_model(USB4Device *d)
{
    return d->model;
}

uint64_t usb4_device_uid(USB4Device *d)
{
    return d->uid;
}

bool usb4_device_lc_uuid_captured(USB4Device *d)
{
    return d->lc_captured;
}

USB4Dialect usb4_device_dialect(USB4Device *d)
{
    return d->dialect;
}

const char *usb4_device_nvme_drive(USB4Device *d)
{
    return "disk0";
}

const char *usb4_device_nvme_serial(USB4Device *d)
{
    return d->serial;
}

void *usb4_device_get_router(USB4Device *d)
{
    return d->router;
}

void usb4_device_set_router(USB4Device *d, void *router)
{
    d->router = router;
}

/* Fake virtual clock and timers */
struct USB4Timer {
    USB4TimerCB *cb;
    void *opaque;
    bool armed;
    int64_t deadline;
};

static int64_t now_ms;
#define MAX_TIMERS 32
static USB4Timer *timers[MAX_TIMERS];

USB4Timer *usb4_timer_new(USB4TimerCB *cb, void *opaque)
{
    USB4Timer *t = g_new0(USB4Timer, 1);

    t->cb = cb;
    t->opaque = opaque;
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (!timers[i]) {
            timers[i] = t;
            return t;
        }
    }
    abort();
}

void usb4_timer_mod_ms(USB4Timer *t, int64_t ms)
{
    t->armed = true;
    t->deadline = now_ms + ms;
}

void usb4_timer_del(USB4Timer *t)
{
    t->armed = false;
}

void usb4_timer_free(USB4Timer *t)
{
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (timers[i] == t) {
            timers[i] = NULL;
        }
    }
    g_free(t);
}

int64_t usb4_clock_ns(void)
{
    return now_ms * 1000000;
}

static void advance(int64_t ms)
{
    int64_t end = now_ms + ms;

    while (now_ms < end) {
        now_ms++;
        for (int i = 0; i < MAX_TIMERS; i++) {
            USB4Timer *t = timers[i];
            if (t && t->armed && t->deadline <= now_ms) {
                t->armed = false;
                t->cb(t->opaque);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Minimal connection manager                                           */
/* ------------------------------------------------------------------ */

static USB4Fabric *fab;
static unsigned seq;

/* Hot plug events received while waiting for responses */
typedef struct HPEv {
    uint64_t route;
    unsigned adp;
    bool unplug;
} HPEv;
static HPEv hpev[64];
static unsigned n_hpev;
static uint32_t last_rsp_dw2;   /* DW2 of the last matching response */

static void send_raw(uint8_t pdf, const uint32_t *dw, unsigned ndw,
                     bool corrupt)
{
    uint8_t frame[USB4_CTL_MAX_FRAME];
    size_t len;

    for (unsigned i = 0; i < ndw; i++) {
        usb4_put_be32(frame + 4 * i, dw[i]);
    }
    len = usb4_ctl_frame_seal(frame, ndw * 4);
    if (corrupt) {
        frame[len - 1] ^= 1;
    }
    usb4_fabric_tx_frame(fab, pdf, frame, len);
}

static Frame *rx_pop(void)
{
    return rx_head == rx_tail ? NULL : &rxq[rx_head++ % RXQ];
}

static void rx_flush_hp(void)
{
    Frame *f;

    while ((f = rx_pop())) {
        if (f->pdf == USB4_PDF_HOTPLUG) {
            hpev[n_hpev % 64].route = ((uint64_t)(f->dw[0] & 0xffffff) << 32) |
                                      f->dw[1];
            hpev[n_hpev % 64].adp = f->dw[2] & 0x3f;
            hpev[n_hpev % 64].unplug = f->dw[2] >> 31;
            n_hpev++;
        } else {
            CHECK(0, "unexpected frame pdf %u", f->pdf);
        }
    }
}

/*
 * Issue a read or write and collect the reply. Returns 0 for a matching
 * response, 0x100 | event for an error notification, -1 for no reply.
 */
static int cm_xfer(uint8_t pdf, uint64_t route, unsigned cs, unsigned adp,
                   unsigned addr, unsigned n, uint32_t *buf)
{
    uint32_t dw[64];
    unsigned s = (seq++) & 3, ndw = 3;
    int ret = -1;
    Frame *f;

    dw[0] = route >> 32;
    dw[1] = (uint32_t)route;
    dw[2] = usb4_req_dw3(addr, n, adp, cs, s);
    if (pdf == USB4_PDF_WRITE) {
        memcpy(&dw[3], buf, n * 4);
        ndw += n;
    }
    send_raw(pdf, dw, ndw, false);
    while ((f = rx_pop())) {
        if (f->pdf == USB4_PDF_HOTPLUG) {
            hpev[n_hpev % 64].route = ((uint64_t)(f->dw[0] & 0xffffff) << 32) |
                                      f->dw[1];
            hpev[n_hpev % 64].adp = f->dw[2] & 0x3f;
            hpev[n_hpev % 64].unplug = f->dw[2] >> 31;
            n_hpev++;
            continue;
        }
        if (f->pdf == USB4_PDF_NOTIFY) {
            ret = 0x100 | (f->dw[2] & 0xff);
            continue;
        }
        CHECK(f->pdf == pdf, "response pdf %u", f->pdf);
        CHECK(USB4_REQ_SEQ(f->dw[2]) == s, "sequence number");
        CHECK(USB4_REQ_ADDR(f->dw[2]) == addr, "address echo");
        CHECK(USB4_REQ_SIZE(f->dw[2]) == n, "size echo");
        CHECK(USB4_REQ_CS(f->dw[2]) == cs, "cs echo");
        last_rsp_dw2 = f->dw[2];
        if (pdf == USB4_PDF_READ) {
            CHECK(f->ndw == 3 + n, "read response length %u", f->ndw);
            memcpy(buf, &f->dw[3], n * 4);
        }
        ret = 0;
    }
    return ret;
}

static int rd(uint64_t route, unsigned cs, unsigned adp, unsigned addr,
              unsigned n, uint32_t *buf)
{
    return cm_xfer(USB4_PDF_READ, route, cs, adp, addr, n, buf);
}

static int wr(uint64_t route, unsigned cs, unsigned adp, unsigned addr,
              unsigned n, uint32_t *buf)
{
    return cm_xfer(USB4_PDF_WRITE, route, cs, adp, addr, n, buf);
}

/* rd() into array @arr, refused at build time when @n does not fit */
#define rd_arr(route, cs, adp, addr, n, arr) ({                        \
            G_STATIC_ASSERT((n) <= G_N_ELEMENTS(arr));                   \
            rd(route, cs, adp, addr, n, arr);                            \
        })

static uint32_t rd1(uint64_t route, unsigned cs, unsigned adp, unsigned addr)
{
    uint32_t v = 0xdeadbeef;
    int r = rd(route, cs, adp, addr, 1, &v);

    CHECK(r == 0, "read route %" PRIx64 " cs %u adp %u addr 0x%x -> %d",
          route, cs, adp, addr, r);
    return v;
}

static void wr1(uint64_t route, unsigned cs, unsigned adp, unsigned addr,
                uint32_t v)
{
    int r = wr(route, cs, adp, addr, 1, &v);

    CHECK(r == 0, "write route %" PRIx64 " cs %u adp %u addr 0x%x -> %d",
          route, cs, adp, addr, r);
}

static void rmw(uint64_t route, unsigned cs, unsigned adp, unsigned addr,
                uint32_t clr, uint32_t set)
{
    wr1(route, cs, adp, addr, (rd1(route, cs, adp, addr) & ~clr) | set);
}

static void hp_ack(uint64_t route, unsigned adp, bool unplug)
{
    uint32_t dw[3] = { route >> 32, (uint32_t)route,
                       USB4_HP_ACK | (adp << 8) |
                       ((unplug ? 3u : 2u) << 30) };

    send_raw(USB4_PDF_NOTIFY, dw, 3, false);
}

/* Wait for the next hot plug event, acknowledge it and check it. */
static void expect_hp(uint64_t route, unsigned adp, bool unplug)
{
    unsigned before = n_hpev;

    for (int i = 0; i < 50 && n_hpev == before; i++) {
        rx_flush_hp();
        if (n_hpev == before) {
            advance(1);
        }
    }
    CHECK(n_hpev > before, "no hot plug event (want adp %u unplug %d)", adp,
          unplug);
    if (n_hpev > before) {
        HPEv *e = &hpev[before % 64];
        CHECK(e->route == route && e->adp == adp && e->unplug == unplug,
              "hot plug event route %" PRIx64 " adp %u unplug %d, want adp %u"
              " unplug %d", e->route, e->adp, e->unplug, adp, unplug);
        hp_ack(route, adp, unplug);
        rx_flush_hp();
        n_hpev = before;    /* consumed, retransmitted copies dropped */
    }
}

static void expect_no_hp(void)
{
    unsigned before = n_hpev;

    rx_flush_hp();
    advance(30);
    rx_flush_hp();
    CHECK(n_hpev == before, "unexpected hot plug event adp %u unplug %d",
          hpev[before % 64].adp, hpev[before % 64].unplug);
    n_hpev = before;
}

/* Router Operation (Guide 9.1). Returns ROUTER_CS_26 after completion. */
static uint32_t router_op(uint64_t route, unsigned op, uint32_t meta,
                          uint32_t *data)
{
    uint32_t regs[18];

    memset(regs, 0, sizeof(regs));
    regs[16] = meta;
    regs[17] = op | (1u << 31);
    CHECK(wr(route, USB4_CS_ROUTER, 0, 9, 18, regs) == 0, "router op write");
    CHECK(rd(route, USB4_CS_ROUTER, 0, 9, 18, regs) == 0, "router op read");
    CHECK(!(regs[17] & (1u << 31)), "operation still valid");
    if (data) {
        memcpy(data, regs, 17 * 4);     /* data[0..15] + metadata */
    }
    return regs[17];
}

/* USB4 Port Capability sideband access (Spec 4.1.1.3.2). */
static uint32_t sb_access(uint64_t route, unsigned lane0, unsigned target,
                          unsigned idx, unsigned reg, unsigned len, bool wnr,
                          uint32_t *data)
{
    unsigned p = USB4_ADP_CAP_PORT;
    uint32_t c1;

    if (wnr) {
        CHECK(wr(route, USB4_CS_ADAPTER, lane0, p + 2, (len + 3) / 4,
                 data) == 0, "SB data write");
    }
    c1 = reg | (len << 8) | (target << 16) | (idx << 20) |
         (wnr ? 1u << 24 : 0) | (1u << 31);
    wr1(route, USB4_CS_ADAPTER, lane0, p + 1, c1);
    c1 = rd1(route, USB4_CS_ADAPTER, lane0, p + 1);
    CHECK(!(c1 & (1u << 31)), "SB access pending");
    if (!wnr && data) {
        rd(route, USB4_CS_ADAPTER, lane0, p + 2, 16, data);
    }
    return c1;
}

/* ------------------------------------------------------------------ */
/* Tests                                                                */
/* ------------------------------------------------------------------ */

static void test_crc(void)
{
    /* Spec Appendix A.2 Table A-1 */
    static const uint32_t ex1[] = { 0, 0, 0x04002000 };
    static const uint32_t ex2[] = { 0x80000000, 0, 0x04282000, 0x15788086 };
    uint8_t b[16];

    for (int i = 0; i < 3; i++) {
        usb4_put_be32(b + 4 * i, ex1[i]);
    }
    CHECK(usb4_crc32c(b, 12) == 0x2FC967AC, "A.2 example 1 %08x",
          usb4_crc32c(b, 12));
    for (int i = 0; i < 4; i++) {
        usb4_put_be32(b + 4 * i, ex2[i]);
    }
    CHECK(usb4_crc32c(b, 16) == 0x5A9B0181, "A.2 example 2 %08x",
          usb4_crc32c(b, 16));

    /* DROM spec Appendix B.1 example: CRC32 0303D4F4h over 102 bytes */
    static const char *const lines[] = {
        "03", "0066", "C702", "C802", "4100008D05", "4100008E05",
        "00726F646E657620636972656E65670111",
        "006C65646F6D20636972656E65670210", "090803",
        "04000000080012000980870410090F",
        "003400330032003100" "2D00440043004204090A14",
        "0000049383039282029181010B0E",
    };
    uint8_t drom[128];
    size_t n = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(lines); i++) {
        uint8_t tmp[32];
        size_t k = 0;
        for (const char *s = lines[i]; *s; s++) {
            unsigned v;
            if (*s == ' ') {
                continue;
            }
            sscanf(s, "%2x", &v);
            tmp[k++] = v;
            s++;
        }
        while (k) {
            drom[n++] = tmp[--k];      /* listed most significant first */
        }
    }
    CHECK(n == 102, "DROM example length %zu", n);
    CHECK(usb4_drom_crc32(drom, n) == 0x0303D4F4, "DROM example CRC %08x",
          usb4_drom_crc32(drom, n));
    /* DROM spec Appendix B.2 example: CRC8 93h over the UUID bytes */
    static const uint8_t uuid[] = { 0x00, 0xbc, 0xfd, 0x45, 0x76, 0x1f,
                                    0x87, 0x80 };
    CHECK(usb4_drom_crc8(uuid, 8) == 0x93, "DROM CRC8 %02x",
          usb4_drom_crc8(uuid, 8));
}

static void test_evaluator(void)
{
    USB4TunnelInputs in = { true, true, true, true, true, true, true, true,
                            true };
    bool *f = (bool *)&in;

    CHECK(usb4_tunnel_evaluate(&in) == USB4_TUNNEL_UP, "all inputs");
    for (unsigned i = 0; i < sizeof(in) / sizeof(bool); i++) {
        USB4TunnelInputs t = in;
        ((bool *)&t)[i] = false;
        CHECK(usb4_tunnel_evaluate(&t) == USB4_TUNNEL_DOWN, "input %u", i);
    }
    (void)f;
}

#define HOST 0ULL
#define DEV1 1ULL           /* TopologyID 0,...,0,1: host adapter 1 */

static void enumerate_router(uint64_t route, unsigned depth)
{
    uint32_t v[4];

    CHECK(rd(route, USB4_CS_ROUTER, 0, 1, 4, v) == 0, "read DW1-4");
    /* Guide 3.2.1 step 4: one write of DW1..DW4 */
    v[0] = (v[0] & ~(7u << 20)) | (depth << 20);
    v[1] = (uint32_t)route;
    v[2] = (uint32_t)(route >> 32) | (1u << 31);
    v[3] = (v[3] & ~0xff00u) | (0x10 << 8);      /* CMUV 1.0 */
    CHECK(wr(route, USB4_CS_ROUTER, 0, 1, 4, v) == 0, "enumeration write");
    CHECK(rd1(route, USB4_CS_ROUTER, 0, 6) & (1u << 24), "Router Ready");
    CHECK(rd1(route, USB4_CS_ROUTER, 0, 3) & (1u << 31), "TopologyID Valid");
}

static void walk_caps(uint64_t route, unsigned cs, unsigned adp,
                      unsigned first, const uint8_t *want, unsigned nwant)
{
    unsigned ptr = first, n = 0;

    while (ptr && n < 8) {
        uint32_t h = rd1(route, cs, adp, ptr);
        CHECK(n < nwant && ((h >> 8) & 0xff) == want[n],
              "adp %u cap %u at 0x%x id 0x%x", adp, n, ptr, (h >> 8) & 0xff);
        ptr = h & 0xff;
        n++;
    }
    CHECK(n == nwant, "adp %u capability count %u want %u", adp, n, nwant);
}

static void test_host_router(void)
{
    uint32_t v[16];
    static const uint8_t lane0_caps[] = { USB4_CAP_LANE, USB4_CAP_TMU,
                                          USB4_CAP_PORT };
    static const uint8_t lane1_caps[] = { USB4_CAP_LANE, USB4_CAP_TMU };
    static const uint8_t pcie_caps[] = { USB4_CAP_PROTO };
    static const uint8_t rtr_caps[] = { USB4_CAP_TMU };

    /* Router header (Guide 3.2.1 step 1: DW0..DW4 and more) */
    CHECK(rd(HOST, USB4_CS_ROUTER, 0, 0, 9, v) == 0, "host DW0-8");
    CHECK(v[0] == 0x56781234, "vendor/product %08x", v[0]);
    CHECK(((v[1] >> 8) & 0x3f) == 5, "upstream adapter %u", (v[1] >> 8) & 63);
    CHECK(((v[1] >> 14) & 0x3f) == 9, "max adapter %u", (v[1] >> 14) & 63);
    CHECK((v[4] >> 24) == USB4_VERSION_1_0, "USB4 version %02x", v[4] >> 24);
    CHECK((v[4] & 0xff) == 0x0a, "notification timeout default");
    CHECK(v[7] >> 16 == 0x1234, "UUID vendor %08x", v[7]);
    walk_caps(HOST, USB4_CS_ROUTER, 0, v[1] & 0xff, rtr_caps, 1);

    /* Read across the 48-bit ns rollover, including the register latch. */
    {
        int64_t saved = now_ms;
        unsigned t = v[1] & 0xff;
        now_ms = (INT64_C(1) << 48) / 1000000;
        rd1(HOST, USB4_CS_ROUTER, 0, t + 1);
        now_ms++;
        CHECK(!(rd1(HOST, USB4_CS_ROUTER, 0, t + 3) & 0xffff),
              "TMU high bits remain latched");
        rd1(HOST, USB4_CS_ROUTER, 0, t + 1);
        CHECK((rd1(HOST, USB4_CS_ROUTER, 0, t + 3) & 0xffff) == 1,
              "TMU high bits advance after 78 hours");
        now_ms = saved;
    }

    enumerate_router(HOST, 0);

    /* Adapter enumeration (Guide 3.2.2) */
    static const uint32_t types[] = { 0, 0x01000001, 0x01000001, 0x01000001,
                                      0x01000001, 0x01000002, 0x01100101,
                                      0x01100101, 0x01200101, 0x01200101 };
    for (unsigned a = 1; a <= 9; a++) {
        CHECK(rd(HOST, USB4_CS_ADAPTER, a, 0, 6, v) == 0, "adp %u", a);
        CHECK(v[2] == types[a], "adp %u type %08x", a, v[2]);
        CHECK(((v[3] >> 20) & 0x3f) == a, "adapter number");
        if (a <= 4) {
            walk_caps(HOST, USB4_CS_ADAPTER, a, v[1] & 0xff,
                      (a & 1) ? lane0_caps : lane1_caps, (a & 1) ? 3 : 2);
            CHECK(v[4] & (1u << 31), "DFP lane adapter %u locked", a);
            CHECK(!(v[4] & (1u << 30)), "not plugged");
            CHECK(((rd1(HOST, USB4_CS_ADAPTER, a, USB4_ADP_CAP_LANE + 1) >>
                    26) & 0xf) == USB4_LANE_CLD, "lane %u in CLd", a);
        } else if (a >= 8) {
            walk_caps(HOST, USB4_CS_ADAPTER, a, v[1] & 0xff, pcie_caps, 1);
            wr1(HOST, USB4_CS_ADAPTER, a, USB4_ADP_CAP_USB3 + 2, 1u << 31);
            CHECK(rd1(HOST, USB4_CS_ADAPTER, a, USB4_ADP_CAP_USB3 + 1) >> 31,
                  "USB3 HCA follows CMR");
            wr1(HOST, USB4_CS_ADAPTER, a, USB4_ADP_CAP_USB3 + 2, 0);
        } else if (a >= 6) {
            walk_caps(HOST, USB4_CS_ADAPTER, a, v[1] & 0xff, pcie_caps, 1);
            CHECK((v[5] & 0x7f) == 8, "PCIe Max Input HopID");
        } else {
            CHECK((v[5] & 0x7f) == USB4_HOST_IF_TOTAL_PATHS - 1,
                  "HI Max Input HopID");
        }
    }
    CHECK(rd(HOST, USB4_CS_ADAPTER, 10, 0, 1, v) == (0x100 | USB4_ERR_ADP),
          "adapter beyond Max Adapter gives ERR_ADP");

    /* Address range checks (Spec 6.4.3.3) */
    CHECK(rd(HOST, USB4_CS_ROUTER, 0, USB4_RTR_CS_DWORDS - 1, 2, v) ==
          (0x100 | USB4_ERR_ADDR), "router CS beyond range: ERR_ADDR");
    CHECK(rd(HOST, USB4_CS_PATH, 1, 2 * 32, 2, v) == (0x100 | USB4_ERR_ADDR),
          "lane path CS beyond Max HopID: ERR_ADDR");
    CHECK(rd(HOST, USB4_CS_COUNTERS, 1, 0, 1, v) == (0x100 | USB4_ERR_ADDR),
          "no counters CS: ERR_ADDR");
    CHECK(rd(HOST, USB4_CS_ROUTER, 0, 0, 0, v) == 0, "read size 0");
    CHECK(rd(HOST, USB4_CS_ROUTER, 0, 0, 61, v) == (0x100 | USB4_ERR_LEN),
          "read size 61: ERR_LEN");
    /* Path 0 entry of a lane adapter: credits RO */
    CHECK(((rd1(HOST, USB4_CS_PATH, 1, 0) >> 17) & 0x7f) >= 2,
          "path 0 credits");

    /* Write length mismatch: ERR_LEN, no write */
    {
        uint32_t dw[5] = { 0, 0, usb4_req_dw3(9, 2, 0, USB4_CS_ROUTER, 0),
                           0x11, 0x22 };
        send_raw(USB4_PDF_WRITE, dw, 4, false);   /* one data dword short */
        Frame *f = rx_pop();
        CHECK(f && f->pdf == USB4_PDF_NOTIFY &&
              (f->dw[2] & 0xff) == USB4_ERR_LEN, "write length ERR_LEN");
        CHECK(!rx_pop(), "no write response");
    }
    /* Bad CRC dropped silently */
    {
        uint32_t dw[3] = { 0, 0, usb4_req_dw3(0, 1, 0, USB4_CS_ROUTER, 0) };
        send_raw(USB4_PDF_READ, dw, 3, true);
        CHECK(!rx_pop(), "bad CRC frame got a reply");
    }
    /* Read-only fields keep their value */
    wr1(HOST, USB4_CS_ROUTER, 0, 0, 0);
    CHECK(rd1(HOST, USB4_CS_ROUTER, 0, 0) == 0x56781234, "ROUTER_CS_0 RO");
    /* Unknown register in range: stored */
    wr1(HOST, USB4_CS_ROUTER, 0, 60, 0xcafef00d);
    CHECK(rd1(HOST, USB4_CS_ROUTER, 0, 60) == 0xcafef00d, "unknown stored");

    /* Router operations */
    uint32_t data[17], cs26;
    cs26 = router_op(HOST, 0x33, 0, data);     /* Buffer Allocation Req */
    CHECK(!(cs26 & (1u << 30)) && ((cs26 >> 24) & 0x3f) == 0, "BAR status");
    CHECK((data[16] & 0xff) == 5, "BAR length %u", data[16] & 0xff);
    CHECK((data[3] & 0xffff) == 4 && (data[3] >> 16) > 0, "baMaxPCIe");
    cs26 = router_op(HOST, 0x22, 0, NULL);     /* NVM Read: unsupported */
    CHECK(cs26 & (1u << 30), "NVM Read not supported");
    usb4_fabric_set_pcie_down_rid(fab, 1, 0x00e0);
    cs26 = router_op(HOST, 0x30, 0, data);     /* PCIe DS mapping */
    CHECK(!(cs26 & (1u << 30)), "PCIe DS mapping supported");
    CHECK((data[16] & 0xff) == 2 && ((data[16] >> 8) & 0xff) == 0,
          "mapping entries %08x", data[16]);
    CHECK(data[0] == (6u << 1) && data[1] == 0x00e0, "entry 0 %08x %08x",
          data[0], data[1]);
    router_op(HOST, 0x30, 0, data);
    CHECK(((data[16] >> 8) & 0xff) == 1 && data[0] == (7u << 1), "entry 1");
    cs26 = router_op(HOST, 0x31, 0, data);     /* Get Capabilities 0 */
    CHECK(!(cs26 & (1u << 30)) && (data[16] & 0xff) == 5, "get caps");
    cs26 = router_op(HOST, 0x32, 2 | (1u << 8), NULL);
    CHECK(((cs26 >> 24) & 0x3f) == 0, "set caps seq bit");
    cs26 = router_op(HOST, 0x24, (0 << 2) | (4 << 15), data);
    CHECK(((cs26 >> 24) & 0x3f) == 0 && ((data[3] >> 8) & 0xff) == 3,
          "host DROM version 3");

    /* USB4 port sideband (Spec 4.1.1.3.2, Guide 9.2) */
    uint32_t sb[16] = { 0 }, c1;
    c1 = sb_access(HOST, 1, 0, 0, 0, 4, false, sb);   /* local Vendor ID */
    CHECK(!(c1 & (3u << 25)) && ((c1 >> 8) & 0xff) == 4 &&
          (sb[0] & 0xffff) == 0x1234, "SB vendor %08x c1 %08x", sb[0], c1);
    c1 = sb_access(HOST, 1, 2, 1, 0, 4, false, sb);   /* retimer 1 */
    CHECK(c1 & (1u << 25), "no re-timer answers (NR)");
    c1 = sb_access(HOST, 1, 1, 0, 0, 4, false, sb);   /* link partner */
    CHECK(c1 & (1u << 25), "no link partner (NR)");
    sb[0] = 0x4d554e45;                               /* "ENUM" */
    sb_access(HOST, 1, 0, 0, 8, 4, true, sb);
    sb_access(HOST, 1, 0, 0, 8, 4, false, sb);
    CHECK(sb[0] == 0, "ENUMERATE_RE-TIMERS completed %08x", sb[0]);
    sb[0] = 0x12345678;
    sb_access(HOST, 1, 0, 0, 8, 4, true, sb);
    sb_access(HOST, 1, 0, 0, 8, 4, false, sb);
    CHECK(sb[0] == 0x444D4321, "unknown port op: !CMD %08x", sb[0]);
    c1 = sb_access(HOST, 1, 0, 0, 3, 4, false, sb);   /* undefined reg */
    CHECK((c1 & (1u << 26)) && !((c1 >> 8) & 0xff), "undefined SB reg RC");

    /* Nothing attached: route through port 1 gives ERR_CONN */
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0, 1, v) == (0x100 | USB4_ERR_CONN),
          "ERR_CONN");
    /* Protocol adapter in the route: ERR_ADP */
    CHECK(rd(6, USB4_CS_ROUTER, 0, 0, 1, v) == (0x100 | USB4_ERR_ADP),
          "route through PCIe adapter: ERR_ADP");
    expect_no_hp();
}

static USB4Device dev1 = { .serial = "USB4EMU01" };

static void check_ltssm(bool l0)
{
    uint32_t h = rd1(HOST, USB4_CS_ADAPTER, 6, USB4_ADP_CAP_PCIE);
    uint32_t d = rd1(DEV1, USB4_CS_ADAPTER, 3, USB4_ADP_CAP_PCIE);

    CHECK(((h >> 25) & 0xf) == (l0 ? 6u : 0u) && !!(h & (1u << 16)) == l0,
          "host LTSSM %08x", h);
    CHECK(((d >> 25) & 0xf) == (l0 ? 6u : 0u), "device LTSSM %08x", d);
}

static void program_path(uint64_t route, unsigned adp, unsigned hop,
                         unsigned out_adp, unsigned out_hop, unsigned credits,
                         bool lane_ingress)
{
    uint32_t e[2];

    /* Guide 5.2.1: single read then single write of the entry */
    CHECK(rd(route, USB4_CS_PATH, adp, 2 * hop, 2, e) == 0, "path read");
    e[0] = (e[0] & ~(0x7fu | 0x3fu << 11 | 0x7fu << 17)) | out_hop |
           (out_adp << 11) | (1u << 31);
    if (lane_ingress) {
        e[0] |= credits << 17;
    }
    /* Table 5-2: priority 3, weight 1, IFC/EFC per segment */
    e[1] = (e[1] & ~0x0f000f0fu) | 1 | (3 << 8) | (lane_ingress ?
           (1u << 24) : (1u << 25 | 1u << 27));
    CHECK(wr(route, USB4_CS_PATH, adp, 2 * hop, 2, e) == 0, "path write");
}

static void bring_up_device(void)
{
    uint32_t v[8], data[17], cs26;
    static const uint8_t lane0_caps[] = { USB4_CAP_LANE, USB4_CAP_TMU,
                                          USB4_CAP_PORT };

    /* Hot plug events for both lanes of port 1 (Spec 6.8.1.1) */
    expect_hp(HOST, 1, false);
    expect_hp(HOST, 2, false);
    expect_no_hp();
    CHECK(((rd1(HOST, USB4_CS_ADAPTER, 1, USB4_ADP_CAP_LANE + 1) >> 26) &
           0xf) == USB4_LANE_CL0, "lane 0 CL0");
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 1, 4) & (1u << 30), "plugged");
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 1, USB4_ADP_CAP_PORT + 18) &
          (1u << 13), "Router Detected");

    /* Locked DFP: ERR_LOCK; unlock (Guide 3.2.1) */
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0, 5, v) == (0x100 | USB4_ERR_LOCK),
          "ERR_LOCK while locked");
    rmw(HOST, USB4_CS_ADAPTER, 1, 4, 1u << 31, 0);

    /*
     * Uninitialized router: router CS answers with the request route,
     * other spaces are dropped (Spec 6.4.3.2).
     */
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0, 5, v) == 0, "device DW0-4");
    CHECK(v[0] == (0x46f4 | (0x0004u << 16)), "device id %08x", v[0]);
    CHECK(((v[1] >> 8) & 0x3f) == 1, "device upstream adapter");
    CHECK(((v[1] >> 14) & 0x3f) == 4, "device max adapter");
    CHECK(rd(DEV1, USB4_CS_ADAPTER, 1, 0, 1, v) == -1,
          "uninitialized router drops adapter CS read");

    enumerate_router(DEV1, 1);

    /* Device adapters */
    CHECK(rd(DEV1, USB4_CS_ADAPTER, 1, 0, 6, v) == 0, "dev adp 1");
    CHECK(v[2] == 0x01000001 && !(v[4] & (1u << 31)), "dev lane, no lock");
    walk_caps(DEV1, USB4_CS_ADAPTER, 1, v[1] & 0xff, lane0_caps, 3);
    CHECK(rd(DEV1, USB4_CS_ADAPTER, 3, 0, 6, v) == 0, "dev adp 3");
    CHECK(v[2] == 0x01100102, "dev PCIe up type %08x", v[2]);
    CHECK(rd(DEV1, USB4_CS_ADAPTER, 4, 0, 6, v) == 0, "dev adp 4");
    CHECK(v[2] == 0x01200102, "dev USB3 up type %08x", v[2]);
    CHECK(rd(DEV1, USB4_CS_ADAPTER, 5, 0, 1, v) == (0x100 | USB4_ERR_ADP),
          "dev adp 5 beyond max");

    /* DROM via DROM Read router operation (Guide 2.5, Spec 8.3.1.2.5) */
    cs26 = router_op(DEV1, 0x24, (0 << 2) | (4 << 15), data);
    CHECK(!(cs26 & (1u << 30)) && ((cs26 >> 24) & 0x3f) == 0, "DROM read");
    {
        uint8_t drom[512];
        unsigned len = ((data[3] >> 16) & 0xfff) + 13, got = 0;
        uint32_t crc = (data[2] >> 8) | (data[3] << 24);

        CHECK(((data[3] >> 8) & 0xff) == 3, "DROM version");
        while (got < len) {
            router_op(DEV1, 0x24, ((got / 4) << 2) | (16 << 15), data);
            for (unsigned i = 0; i < 64 && got + i < sizeof(drom); i++) {
                drom[got + i] = data[i / 4] >> (8 * (i % 4));
            }
            got += 64;
        }
        CHECK(usb4_drom_crc32(drom + 13, len - 13) == crc,
              "DROM CRC32 %08x", crc);
        CHECK(drom[17] == 0x01 && !strcmp((char *)drom + 18, "QEMU"),
              "DROM vendor name");
        unsigned m = 16 + drom[16];
        CHECK(drom[m + 1] == 0x02 &&
              !strcmp((char *)drom + m + 2, "USB4 NVMe Enclosure"),
              "DROM model name");
    }
    /* Device has no PCIe downstream ports */
    cs26 = router_op(DEV1, 0x30, 0, data);
    CHECK(!(cs26 & (1u << 30)) && (data[16] & 0xff) == 0, "dev mapping");

    /* Retimer enumeration on the device side and link partner access */
    {
        uint32_t sb[16];
        uint32_t c1 = sb_access(HOST, 1, 1, 0, 0, 4, false, sb);
        CHECK(!(c1 & (1u << 25)) && (sb[0] & 0xffff) == 0x46f4,
              "link partner vendor via AT %08x", sb[0]);
    }

    /* Enable PCIe tunneling, CV -> CR (Guide 3.2.3) */
    CHECK(!(rd1(DEV1, USB4_CS_ROUTER, 0, 6) & (1u << 25)), "CR before CV");
    rmw(DEV1, USB4_CS_ROUTER, 0, 5, 0, 1u << 24);
    rmw(DEV1, USB4_CS_ROUTER, 0, 5, 0, 1u << 31);
    CHECK(rd1(DEV1, USB4_CS_ROUTER, 0, 6) & (1u << 25), "Configuration Ready");

    /* Lane bonding (Guide 7.1) */
    for (unsigned a = 1; a <= 2; a++) {
        rmw(HOST, USB4_CS_ADAPTER, a, USB4_ADP_CAP_LANE + 1, 3u << 4, 3u << 4);
        rmw(DEV1, USB4_CS_ADAPTER, a, USB4_ADP_CAP_LANE + 1, 3u << 4, 3u << 4);
    }
    rmw(HOST, USB4_CS_ADAPTER, 1, USB4_ADP_CAP_LANE + 1, 0, 1u << 15);
    expect_hp(HOST, 2, true);       /* lane 1 hot unplug after bonding */
    {
        uint32_t l1 = rd1(HOST, USB4_CS_ADAPTER, 1, USB4_ADP_CAP_LANE + 1);
        CHECK(((l1 >> 20) & 0x3f) == 2 && !(l1 & (1u << 15)),
              "x2 after bonding %08x", l1);
        l1 = rd1(DEV1, USB4_CS_ADAPTER, 1, USB4_ADP_CAP_LANE + 1);
        CHECK(((l1 >> 20) & 0x3f) == 2, "device side x2");
    }

    /* PCIe paths (Guide 5.3.1) */
    check_ltssm(false);
    CHECK(tp_state == USB4_TUNNEL_DOWN, "tunnel down before paths");
    program_path(HOST, 6, 8, 1, 8, 0, false);      /* down: PCIe -> lane */
    program_path(DEV1, 1, 8, 3, 8, 32, true);      /* down: lane -> PCIe */
    program_path(DEV1, 3, 8, 1, 9, 0, false);      /* up: PCIe -> lane */
    program_path(HOST, 1, 9, 6, 8, 32, true);      /* up: lane -> PCIe */
    CHECK(tp_state == USB4_TUNNEL_DOWN, "tunnel down before PE");
    rmw(DEV1, USB4_CS_ADAPTER, 3, USB4_ADP_CAP_PCIE, 0, 1u << 31);
    CHECK(tp_state == USB4_TUNNEL_DOWN, "tunnel down with one PE");
    rmw(HOST, USB4_CS_ADAPTER, 6, USB4_ADP_CAP_PCIE, 0, 1u << 31);
    CHECK(tp_state == USB4_TUNNEL_UP && tp_reason == USB4_TUNNEL_REASON_UP &&
          tp_dev == &dev1, "tunnel UP");
    CHECK(usb4_fabric_tunnel_state(fab, 1) == USB4_TUNNEL_UP, "query");
    check_ltssm(true);

    /* USB3 Gen X paths (Guide 5.5.1, Table 5-4): host adp 8 <-> dev 4 */
    CHECK(u3_state == USB4_TUNNEL_DOWN, "USB3 down before paths");
    CHECK(!(rd1(HOST, USB4_CS_ADAPTER, 8, USB4_ADP_CAP_USB3 + 4) &
            (1u << 7)), "ULV 0 before tunnel");
    program_path(HOST, 8, 8, 1, 10, 0, false);
    program_path(DEV1, 1, 10, 4, 8, 32, true);
    program_path(DEV1, 4, 8, 1, 11, 0, false);
    program_path(HOST, 1, 11, 8, 8, 32, true);
    rmw(HOST, USB4_CS_ADAPTER, 8, USB4_ADP_CAP_USB3, 0, 3u << 30);
    rmw(DEV1, USB4_CS_ADAPTER, 4, USB4_ADP_CAP_USB3, 0, 3u << 30);
    CHECK(u3_state == USB4_TUNNEL_DOWN, "USB3 down without UTO");
    rmw(DEV1, USB4_CS_ROUTER, 0, 5, 0, 1u << 25);
    CHECK(u3_state == USB4_TUNNEL_UP && u3_reason == USB4_TUNNEL_REASON_UP,
          "USB3 tunnel UP");
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 8, USB4_ADP_CAP_USB3 + 4) & (1u << 7),
          "host ULV");
    CHECK(rd1(DEV1, USB4_CS_ADAPTER, 4, USB4_ADP_CAP_USB3 + 4) & (1u << 7),
          "device ULV");
    /* Teardown clears PE, keeps V (Guide 5.5.2); then back up */
    rmw(DEV1, USB4_CS_ADAPTER, 4, USB4_ADP_CAP_USB3, 1u << 31, 0);
    CHECK(u3_state == USB4_TUNNEL_DOWN &&
          u3_reason == USB4_TUNNEL_REASON_ADMIN_DOWN, "USB3 admin down");
    CHECK(tp_state == USB4_TUNNEL_UP, "PCIe unaffected by USB3");
    rmw(DEV1, USB4_CS_ADAPTER, 4, USB4_ADP_CAP_USB3, 0, 1u << 31);
    CHECK(u3_state == USB4_TUNNEL_UP, "USB3 up again");
    /* CM bandwidth handshake: CMR -> HCA (Spec 9.1.2) */
    rmw(HOST, USB4_CS_ADAPTER, 8, USB4_ADP_CAP_USB3 + 2, 0, 1u << 31);
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 8, USB4_ADP_CAP_USB3 + 1) & (1u << 31),
          "HCA follows CMR");
    rmw(HOST, USB4_CS_ADAPTER, 8, USB4_ADP_CAP_USB3 + 2, 1u << 31, 0);
}

static void expect_tunnel(USB4TunnelState st, USB4TunnelReason why,
                          const char *what)
{
    CHECK(tp_state == st && (st == USB4_TUNNEL_UP || tp_reason == why),
          "%s: state %d reason %d", what, tp_state, tp_reason);
}

static void test_device(void)
{
    int calls;

    CHECK(usb4_fabric_attach(fab, 1, &dev1, NULL), "attach");
    CHECK(dev1.router != NULL, "device router handle");
    bring_up_device();

    /*
     * Spec-derived routers: Router CS responses carry the Upstream
     * Adapter, for writes as for reads (Table 6-3).
     */
    wr1(DEV1, USB4_CS_ROUTER, 0, 4, rd1(DEV1, USB4_CS_ROUTER, 0, 4));
    CHECK(USB4_REQ_ADP(last_rsp_dw2) == 1, "device write reply adapter %u",
          USB4_REQ_ADP(last_rsp_dw2));
    rd1(DEV1, USB4_CS_ROUTER, 0, 5);
    CHECK(USB4_REQ_ADP(last_rsp_dw2) == 1, "device read reply adapter %u",
          USB4_REQ_ADP(last_rsp_dw2));
    wr1(HOST, USB4_CS_ROUTER, 0, 4, rd1(HOST, USB4_CS_ROUTER, 0, 4));
    CHECK(USB4_REQ_ADP(last_rsp_dw2) == fab->hr->upstream_adapter,
          "host write reply adapter %u", USB4_REQ_ADP(last_rsp_dw2));

    /* Admin-down by Path Enable, then back up */
    rmw(HOST, USB4_CS_ADAPTER, 6, USB4_ADP_CAP_PCIE, 1u << 31, 0);
    expect_tunnel(USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_ADMIN_DOWN,
                  "clear host PE");
    check_ltssm(false);
    rmw(HOST, USB4_CS_ADAPTER, 6, USB4_ADP_CAP_PCIE, 0, 1u << 31);
    expect_tunnel(USB4_TUNNEL_UP, 0, "set host PE");

    /* Missing PTO */
    rmw(DEV1, USB4_CS_ROUTER, 0, 5, 1u << 24, 0);
    expect_tunnel(USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_ADMIN_DOWN, "no PTO");
    rmw(DEV1, USB4_CS_ROUTER, 0, 5, 0, 1u << 24);
    expect_tunnel(USB4_TUNNEL_UP, 0, "PTO again");

    /* Missing CR: clearing CV drops Configuration Ready */
    rmw(DEV1, USB4_CS_ROUTER, 0, 5, 1u << 31, 0);
    CHECK(!(rd1(DEV1, USB4_CS_ROUTER, 0, 6) & (1u << 25)), "CR cleared");
    expect_tunnel(USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_ADMIN_DOWN, "no CR");
    rmw(DEV1, USB4_CS_ROUTER, 0, 5, 0, 1u << 31);
    expect_tunnel(USB4_TUNNEL_UP, 0, "CV again");

    /*
     * Incomplete path: invalidate the device lane hop (teardown order of
     * Guide 5.2.2 writes only DW0)
     */
    rmw(DEV1, USB4_CS_PATH, 1, 16, 1u << 31, 0);
    expect_tunnel(USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_ADMIN_DOWN,
                  "invalid hop");
    rmw(DEV1, USB4_CS_PATH, 1, 16, 0, 1u << 31);
    expect_tunnel(USB4_TUNNEL_UP, 0, "hop valid again");

    /* Lock bit gates control packets only, not the tunnel */
    calls = tp_calls;
    rmw(HOST, USB4_CS_ADAPTER, 1, 4, 0, 1u << 31);
    uint32_t v;
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0, 1, &v) == (0x100 | USB4_ERR_LOCK),
          "locked again");
    CHECK(tp_calls == calls && tp_state == USB4_TUNNEL_UP,
          "lock does not touch the tunnel");
    rmw(HOST, USB4_CS_ADAPTER, 1, 4, 1u << 31, 0);

    /*
     * Downstream Port Reset: link drops, device router resets, then
     * retrains unbonded (Guide 7.3, Spec 6.9)
     */
    rmw(HOST, USB4_CS_ADAPTER, 1, USB4_ADP_CAP_PORT + 19, 0, 1);
    expect_tunnel(USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_SURPRISE, "DPR");
    expect_hp(HOST, 1, true);
    expect_no_hp();
    CHECK(((rd1(HOST, USB4_CS_ADAPTER, 1, USB4_ADP_CAP_LANE + 1) >> 26) &
           0xf) == USB4_LANE_CLD, "CLd during DPR");
    CHECK(!(rd1(HOST, USB4_CS_ADAPTER, 6, USB4_ADP_CAP_PCIE) & (3u << 25)),
          "LTSSM back to Detect");
    /* Guide 3.4.1 / 5.3.2: tear down the host side of the paths */
    rmw(HOST, USB4_CS_ADAPTER, 6, USB4_ADP_CAP_PCIE, 1u << 31, 0);
    rmw(HOST, USB4_CS_PATH, 6, 16, 1u << 31, 0);
    rmw(HOST, USB4_CS_PATH, 1, 18, 1u << 31, 0);
    advance(10);
    rmw(HOST, USB4_CS_ADAPTER, 1, USB4_ADP_CAP_PORT + 19, 1, 0);
    bring_up_device();

    /* Surprise removal */
    calls = tp_calls;
    {
        int u3 = u3_calls;

        usb4_fabric_detach(fab, 1);
        CHECK(u3_calls == u3 + 1 && u3_state == USB4_TUNNEL_DOWN &&
              u3_reason == USB4_TUNNEL_REASON_SURPRISE, "USB3 down on detach");
    }
    CHECK(tp_calls == calls + 1, "one transition on detach");
    expect_tunnel(USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_SURPRISE, "detach");
    CHECK(dev1.router == NULL, "router handle cleared");
    expect_hp(HOST, 1, true);
    expect_no_hp();
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0, 1, &v) == (0x100 | USB4_ERR_CONN),
          "ERR_CONN after detach");
    CHECK(((rd1(HOST, USB4_CS_ADAPTER, 1, USB4_ADP_CAP_LANE + 1) >> 26) &
           0xf) == USB4_LANE_CLD, "CLd after detach");
}

/* Device already attached when the CM starts (Guide 3.1.1) */
static void test_boot_attached(void)
{
    USB4FabricConfig cfg = {
        .profile = USB4_PROFILE_USB4_GENERIC, .dialect = USB4_DIALECT_USB4,
        .router_vendor_id = 0x1234, .router_device_id = 0x5678,
        .num_usb4_ports = 2,
    };
    USB4Device dev2 = { .serial = "BOOT" };

    usb4_fabric_free(fab);
    fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
    CHECK(usb4_fabric_attach(fab, 2, &dev2, NULL), "attach port 2");
    expect_no_hp();     /* host router not enumerated: no events */
    CHECK(((rd1(HOST, USB4_CS_ADAPTER, 3, USB4_ADP_CAP_LANE + 1) >> 26) &
           0xf) == USB4_LANE_CL0, "scan finds port 2 in CL0");
    enumerate_router(HOST, 0);
    expect_hp(HOST, 3, false);
    expect_hp(HOST, 4, false);
    expect_no_hp();

    /*
     * Unacknowledged events are retransmitted; a host interface reset
     * drops them
     */
    usb4_fabric_detach(fab, 2);
    rx_flush_hp();
    CHECK(n_hpev >= 1, "unplug sent");
    n_hpev = 0;
    advance(25);
    rx_flush_hp();
    CHECK(n_hpev >= 2, "retransmitted %u", n_hpev);
    usb4_fabric_host_reset(fab);
    n_hpev = 0;
    expect_no_hp();

    /* Fabric reset: host router back to defaults */
    usb4_fabric_reset(fab);
    CHECK(!(rd1(HOST, USB4_CS_ROUTER, 0, 3) & (1u << 31)), "TIDV reset");
}

/* ------------------------------------------------------------------ */
/* Daisy chain: host port 1 -> hub (one downstream port) -> leaf        */
/* ------------------------------------------------------------------ */

#define HUB  0x01ULL        /* host adapter 1 */
#define LEAF 0x0301ULL      /* host adapter 1, then hub adapter 3 */

static USB4Device hub = { .serial = "HUB", .ndfp = 1 };
static USB4Device leaf = { .serial = "LEAF" };

static void expect_tplog(unsigned i, USB4Device *d, USB4TunnelState st,
                         USB4TunnelReason why, USB4TunnelPort *tp)
{
    CHECK(i < n_tplog && tplog[i].dev == d && tplog[i].st == st &&
          (st == USB4_TUNNEL_UP || tplog[i].why == why) && tplog[i].tp == tp,
          "transition %u of %u: dev %s state %d reason %d", i, n_tplog,
          i < n_tplog ? tplog[i].dev->serial : "-",
          i < n_tplog ? (int)tplog[i].st : -1,
          i < n_tplog ? (int)tplog[i].why : -1);
}

/* CV/PTO -> CR and x2 bonding of the link above @route (Guide 3.2.3) */
static void chain_config(uint64_t route, uint64_t up, unsigned up_lane0)
{
    rmw(route, USB4_CS_ROUTER, 0, 5, 0, 1u << 24);
    rmw(route, USB4_CS_ROUTER, 0, 5, 0, 1u << 31);
    CHECK(rd1(route, USB4_CS_ROUTER, 0, 6) & (1u << 25), "CR %" PRIx64,
          route);
    for (unsigned l = 0; l < 2; l++) {
        rmw(up, USB4_CS_ADAPTER, up_lane0 + l, USB4_ADP_CAP_LANE + 1,
            3u << 4, 3u << 4);
        rmw(route, USB4_CS_ADAPTER, 1 + l, USB4_ADP_CAP_LANE + 1,
            3u << 4, 3u << 4);
    }
    rmw(up, USB4_CS_ADAPTER, up_lane0, USB4_ADP_CAP_LANE + 1, 0, 1u << 15);
    expect_hp(up, up_lane0 + 1, true);
    CHECK(((rd1(route, USB4_CS_ADAPTER, 1, USB4_ADP_CAP_LANE + 1) >> 20) &
           0x3f) == 2, "x2 %" PRIx64, route);
}

/* PCIe paths between parent PCIe Down @pd / lane @pl and child @route */
static void chain_paths(uint64_t parent, unsigned pd, unsigned pl,
                        uint64_t route, unsigned pu)
{
    program_path(parent, pd, 8, pl, 8, 0, false);
    program_path(route, 1, 8, pu, 8, 32, true);
    program_path(route, pu, 8, 1, 9, 0, false);
    program_path(parent, pl, 9, pd, 8, 32, true);
    rmw(route, USB4_CS_ADAPTER, pu, USB4_ADP_CAP_PCIE, 0, 1u << 31);
    rmw(parent, USB4_CS_ADAPTER, pd, USB4_ADP_CAP_PCIE, 0, 1u << 31);
}

static void bring_up_leaf(void)
{
    uint32_t v[6], data[17], cs26;

    expect_hp(HUB, 3, false);
    expect_hp(HUB, 4, false);
    expect_no_hp();
    CHECK(rd(LEAF, USB4_CS_ROUTER, 0, 0, 1, v) == (0x100 | USB4_ERR_LOCK),
          "leaf behind locked hub DFP");
    rmw(HUB, USB4_CS_ADAPTER, 3, 4, 1u << 31, 0);
    CHECK(rd(LEAF, USB4_CS_ROUTER, 0, 0, 2, v) == 0, "leaf uninitialized");
    CHECK(((v[1] >> 14) & 0x3f) == 4, "leaf max adapter");
    enumerate_router(LEAF, 2);
    CHECK(((rd1(LEAF, USB4_CS_ROUTER, 0, 1) >> 20) & 7) == 2, "leaf depth");
    cs26 = router_op(LEAF, 0x24, (0 << 2) | (4 << 15), data);
    CHECK(!(cs26 & (1u << 30)) && ((cs26 >> 24) & 0x3f) == 0 &&
          ((data[3] >> 8) & 0xff) == 3, "leaf DROM");
    /* Errors at depth 2 come from the leaf */
    CHECK(rd(0x020301, USB4_CS_ROUTER, 0, 0, 1, v) ==
          (0x100 | USB4_ERR_CONN), "route through the leaf UFP lane 1");
    CHECK(rd(0x040301, USB4_CS_ROUTER, 0, 0, 1, v) ==
          (0x100 | USB4_ERR_ADP), "route through the leaf PCIe adapter");
    chain_config(LEAF, HUB, 3);
    expect_no_hp();
}

static void test_chain(void)
{
    USB4FabricConfig cfg = {
        .profile = USB4_PROFILE_USB4_GENERIC, .dialect = USB4_DIALECT_USB4,
        .router_vendor_id = 0x1234, .router_device_id = 0x5678,
        .num_usb4_ports = 2,
    };
    USB4TunnelPort *hub_tp = (USB4TunnelPort *)&hub.tp;
    USB4TunnelPort *host_tp = (USB4TunnelPort *)&fake_tp;
    uint32_t v[6], data[17], cs26;
    int t0;

    usb4_fabric_free(fab);
    fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
    n_hpev = 0;
    n_tplog = 0;
    CHECK(usb4_fabric_attach(fab, 1, &hub, NULL), "attach hub");
    CHECK(usb4_fabric_attach_chained(fab, &hub, 1, &leaf, NULL),
          "attach leaf");
    CHECK(!usb4_fabric_attach_chained(fab, &hub, 2, &dev1, NULL),
          "no second downstream port");
    CHECK(!usb4_fabric_attach_chained(fab, &leaf, 1, &dev1, NULL),
          "leaf has no downstream port");
    enumerate_router(HOST, 0);
    expect_hp(HOST, 1, false);
    expect_hp(HOST, 2, false);
    expect_no_hp();
    rmw(HOST, USB4_CS_ADAPTER, 1, 4, 1u << 31, 0);

    /*
     * Hub layout (usb4-router.c): lanes 1-4, PCIe Up 5, USB3 Up 6,
     * PCIe Down 7, USB3 Down 8
     */
    CHECK(rd(HUB, USB4_CS_ROUTER, 0, 0, 2, v) == 0, "hub DW0-1");
    CHECK(((v[1] >> 14) & 0x3f) == 8, "hub max adapter %u",
          (v[1] >> 14) & 0x3f);
    /*
     * Spec 6.4.3.2: an uninitialized router consumes any Router CS
     * request, whatever the rest of the Route String says.
     */
    CHECK(rd(LEAF, USB4_CS_ROUTER, 0, 0, 1, v) == 0 &&
          v[0] == (0x46f4 | (0x0004u << 16)),
          "uninitialized hub answers a deeper request");
    CHECK(rd(LEAF, USB4_CS_ADAPTER, 1, 0, 1, v) == -1,
          "uninitialized hub drops a deeper adapter request");
    enumerate_router(HUB, 1);
    {
        static const uint32_t type[] = { 0, 0x01000001, 0x01000001,
                                         0x01000001, 0x01000001,
                                         0x01100102, 0x01200102,
                                         0x01100101, 0x01200101 };
        for (unsigned a = 1; a <= 8; a++) {
            CHECK(rd1(HUB, USB4_CS_ADAPTER, a, 2) == type[a],
                  "hub adapter %u type", a);
        }
        CHECK(rd1(HUB, USB4_CS_ADAPTER, 3, 4) & (1u << 31),
              "hub DFP locked");
        CHECK(!(rd1(HUB, USB4_CS_ADAPTER, 1, 4) & (1u << 31)),
              "hub UFP not locked");
    }
    cs26 = router_op(HUB, 0x30, 0, data);
    CHECK(!(cs26 & (1u << 30)) && (data[16] & 0xff) == 1 &&
          ((data[0] >> 1) & 0x3f) == 7 && data[1] == 0x0301,
          "hub PCIe DS mapping %08x %08x", data[16], data[0]);
    chain_config(HUB, HOST, 1);
    bring_up_leaf();

    /* Leaf paths first: its tunnel waits for the hub tunnel */
    chain_paths(HUB, 7, 3, LEAF, 3);
    CHECK(n_tplog == 0, "leaf tunnel waits for the hub tunnel");
    chain_paths(HOST, 6, 1, HUB, 5);
    expect_tplog(0, &hub, USB4_TUNNEL_UP, 0, host_tp);
    expect_tplog(1, &leaf, USB4_TUNNEL_UP, 0, hub_tp);
    CHECK(n_tplog == 2, "two tunnels up (%u)", n_tplog);
    CHECK(usb4_fabric_tunnel_state(fab, 1) == USB4_TUNNEL_UP, "hub up");
    CHECK(((rd1(HUB, USB4_CS_ADAPTER, 7, USB4_ADP_CAP_PCIE) >> 25) & 0xf) ==
          6, "hub PCIe Down L0");
    CHECK(((rd1(LEAF, USB4_CS_ADAPTER, 3, USB4_ADP_CAP_PCIE) >> 25) & 0xf) ==
          6, "leaf PCIe Up L0");

    /*
     * USB3 Gen X through the hub (Guide 5.5.1): host USB3 Down 8 <-> hub
     * USB3 Up 6, hub USB3 Down 8 <-> leaf USB3 Up 4. The leaf waits for
     * the hub's USB3 tunnel.
     */
    {
        int c = u3_calls;

        rmw(LEAF, USB4_CS_ROUTER, 0, 5, 0, 1u << 25);
        program_path(HUB, 8, 8, 3, 10, 0, false);
        program_path(LEAF, 1, 10, 4, 8, 32, true);
        program_path(LEAF, 4, 8, 1, 10, 0, false);
        program_path(HUB, 3, 10, 8, 8, 32, true);
        rmw(LEAF, USB4_CS_ADAPTER, 4, USB4_ADP_CAP_USB3, 0, 3u << 30);
        rmw(HUB, USB4_CS_ADAPTER, 8, USB4_ADP_CAP_USB3, 0, 3u << 30);
        CHECK(u3_calls == c, "leaf USB3 waits for the hub USB3 tunnel");
        rmw(HUB, USB4_CS_ROUTER, 0, 5, 0, 1u << 25);
        program_path(HOST, 8, 8, 1, 10, 0, false);
        program_path(HUB, 1, 10, 6, 8, 32, true);
        program_path(HUB, 6, 8, 1, 10, 0, false);
        program_path(HOST, 1, 10, 8, 8, 32, true);
        rmw(HUB, USB4_CS_ADAPTER, 6, USB4_ADP_CAP_USB3, 0, 3u << 30);
        rmw(HOST, USB4_CS_ADAPTER, 8, USB4_ADP_CAP_USB3, 0, 3u << 30);
        CHECK(u3_calls == c + 2 && u3_state == USB4_TUNNEL_UP &&
              u3_dev == &leaf, "hub then leaf USB3 up (%d)", u3_calls - c);
        CHECK(rd1(HUB, USB4_CS_ADAPTER, 8, USB4_ADP_CAP_USB3 + 4) &
              (1u << 7), "hub USB3 Down link valid");
        CHECK(rd1(LEAF, USB4_CS_ADAPTER, 4, USB4_ADP_CAP_USB3 + 4) &
              (1u << 7), "leaf USB3 Up link valid");
        c = u3_calls;
        rmw(HOST, USB4_CS_ADAPTER, 8, USB4_ADP_CAP_USB3, 1u << 31, 0);
        CHECK(u3_calls == c + 2 && u3_state == USB4_TUNNEL_DOWN &&
              u3_dev == &hub, "USB3 down leaf first, then hub");
        CHECK(tp_state == USB4_TUNNEL_UP, "PCIe unaffected");
        rmw(HOST, USB4_CS_ADAPTER, 8, USB4_ADP_CAP_USB3, 0, 1u << 31);
        CHECK(u3_calls == c + 4 && u3_dev == &leaf, "USB3 up again");
    }

    /* Outer tunnel admin down takes the inner one with it, leaf first */
    n_tplog = 0;
    rmw(HOST, USB4_CS_ADAPTER, 6, USB4_ADP_CAP_PCIE, 1u << 31, 0);
    expect_tplog(0, &leaf, USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_ADMIN_DOWN,
                 hub_tp);
    expect_tplog(1, &hub, USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_ADMIN_DOWN,
                 host_tp);
    rmw(HOST, USB4_CS_ADAPTER, 6, USB4_ADP_CAP_PCIE, 0, 1u << 31);
    expect_tplog(2, &hub, USB4_TUNNEL_UP, 0, host_tp);
    expect_tplog(3, &leaf, USB4_TUNNEL_UP, 0, hub_tp);

    /* Inner path hop broken: only the leaf goes down */
    n_tplog = 0;
    rmw(HUB, USB4_CS_PATH, 3, 18, 1u << 31, 0);
    expect_tplog(0, &leaf, USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_ADMIN_DOWN,
                 hub_tp);
    CHECK(n_tplog == 1, "hub tunnel untouched");
    rmw(HUB, USB4_CS_PATH, 3, 18, 0, 1u << 31);
    expect_tplog(1, &leaf, USB4_TUNNEL_UP, 0, hub_tp);

    /* DPR on the hub DFP resets the leaf (Spec 6.9) */
    n_tplog = 0;
    rmw(HUB, USB4_CS_ADAPTER, 3, USB4_ADP_CAP_PORT + 19, 0, 1);
    expect_tplog(0, &leaf, USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_SURPRISE,
                 hub_tp);
    expect_hp(HUB, 3, true);
    expect_no_hp();
    CHECK(rd(LEAF, USB4_CS_ROUTER, 0, 0, 1, v) == (0x100 | USB4_ERR_CONN),
          "leaf unreachable during DPR");
    rmw(HUB, USB4_CS_ADAPTER, 7, USB4_ADP_CAP_PCIE, 1u << 31, 0);
    rmw(HUB, USB4_CS_ADAPTER, 3, USB4_ADP_CAP_PORT + 19, 1, 0);
    bring_up_leaf();
    chain_paths(HUB, 7, 3, LEAF, 3);
    expect_tplog(1, &leaf, USB4_TUNNEL_UP, 0, hub_tp);

    /* Detach only the leaf: the hub reports it, its tunnel stays */
    n_tplog = 0;
    usb4_fabric_detach_device(fab, &leaf);
    expect_tplog(0, &leaf, USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_SURPRISE,
                 hub_tp);
    CHECK(n_tplog == 1 && leaf.router == NULL && hub.router != NULL,
          "leaf detached alone");
    CHECK(usb4_fabric_tunnel_state(fab, 1) == USB4_TUNNEL_UP,
          "hub tunnel still up");
    expect_hp(HUB, 3, true);
    expect_no_hp();
    CHECK(rd(LEAF, USB4_CS_ROUTER, 0, 0, 1, v) == (0x100 | USB4_ERR_CONN),
          "ERR_CONN from the hub");
    CHECK(((rd1(HUB, USB4_CS_ADAPTER, 7, USB4_ADP_CAP_PCIE) >> 25) & 0xf) ==
          0, "hub PCIe Down back to Detect");

    /* Plug it back in; the CM rebuilds the hub side */
    rmw(HUB, USB4_CS_ADAPTER, 7, USB4_ADP_CAP_PCIE, 1u << 31, 0);
    CHECK(usb4_fabric_attach_chained(fab, &hub, 1, &leaf, NULL), "replug");
    bring_up_leaf();
    chain_paths(HUB, 7, 3, LEAF, 3);
    expect_tplog(1, &leaf, USB4_TUNNEL_UP, 0, hub_tp);

    /* Detach the middle router: both go away, leaf first, silently */
    n_tplog = 0;
    t0 = tp_calls;
    usb4_fabric_detach(fab, 1);
    expect_tplog(0, &leaf, USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_SURPRISE,
                 hub_tp);
    expect_tplog(1, &hub, USB4_TUNNEL_DOWN, USB4_TUNNEL_REASON_SURPRISE,
                 host_tp);
    CHECK(n_tplog == 2 && tp_calls == t0 + 1, "two downs");
    CHECK(hub.router == NULL && leaf.router == NULL, "both detached");
    expect_hp(HOST, 1, true);
    expect_no_hp();
    CHECK(rd(HUB, USB4_CS_ROUTER, 0, 0, 1, v) == (0x100 | USB4_ERR_CONN),
          "hub gone");
    CHECK(fab->ndr == 0, "no routers left");
}

/* ------------------------------------------------------------------ */
/* tb3 dialect (docs/ICM-PROTOCOL.md 5, R17-R21)                        */
/* ------------------------------------------------------------------ */

/* Captured CalDigit TS3 Plus DROM, snap-6-approved/debugfs .../0-1/drom */
static const uint8_t dock_drom[112] = {
    0xe1, 0x00, 0x11, 0x21, 0xa0, 0xfc, 0x0e, 0x3d, 0x00, 0x49, 0x1d, 0x8a,
    0xbc, 0x01, 0x63, 0x00, 0x3d, 0x00, 0x11, 0x00, 0x01, 0x01, 0x08, 0x81,
    0x80, 0x02, 0x80, 0x00, 0x00, 0x00, 0x08, 0x82, 0x90, 0x01, 0x80, 0x00,
    0x00, 0x00, 0x08, 0x83, 0x80, 0x04, 0x80, 0x01, 0x00, 0x00, 0x08, 0x84,
    0x90, 0x03, 0x80, 0x01, 0x00, 0x00, 0x02, 0xc5, 0x0b, 0x86, 0x20, 0x01,
    0x00, 0x8a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x87, 0x80, 0x05, 0x88,
    0x50, 0x40, 0x00, 0x02, 0xc9, 0x02, 0xca, 0x05, 0x8b, 0x50, 0x40, 0x00,
    0x11, 0x01, 0x43, 0x61, 0x6c, 0x44, 0x69, 0x67, 0x69, 0x74, 0x2c, 0x20,
    0x49, 0x6e, 0x63, 0x2e, 0x00, 0x0b, 0x02, 0x54, 0x53, 0x33, 0x20, 0x50,
    0x6c, 0x75, 0x73, 0x00,
};

static void test_tb3_drom(void)
{
    /* Captured host EEPROM UID read (5.4): CRC-8 then UID */
    static const uint8_t host_uid[9] = {
        0x49, 0x00, 0x88, 0x50, 0x98, 0x15, 0xa6, 0x09, 0x01,
    };
    USB4Router r;

    CHECK(usb4_drom_crc8(host_uid + 1, 8) == host_uid[0], "host UID CRC-8");
    /* The builder reproduces the captured dock DROM byte for byte (R19) */
    memset(&r, 0, sizeof(r));
    r.uuid = 0x003d0efca0211100ULL;
    r.drom_vendor_id = 0x3d;
    r.drom_model_id = 0x11;
    r.vendor_name = "CalDigit, Inc.";
    r.model_name = "TS3 Plus";
    usb4_drom_build_tb3(&r);
    CHECK(r.drom_len == sizeof(dock_drom), "dock DROM length %zu",
          r.drom_len);
    CHECK(r.drom_len == sizeof(dock_drom) &&
          !memcmp(r.drom, dock_drom, sizeof(dock_drom)), "dock DROM bytes");
    g_free(r.drom);
}

/*
 * Maximal vendor and model names (251 bytes each with the terminator)
 * must fit the builders' scratch buffer: 540 bytes generic, 590 tb3.
 */
static void test_drom_long_names(void)
{
    char *name = g_strnfill(400, 'x');
    USB4Router r;

    memset(&r, 0, sizeof(r));
    r.vendor_name = name;
    r.model_name = name;
    usb4_drom_build(&r);
    CHECK(r.drom_len == 16 + 2 * 253 + 18, "long-name DROM length %zu",
          r.drom_len);
    CHECK(r.drom[13 + 3] == 253 && r.drom[13 + 3 + 253] == 253 &&
          r.drom[13 + 3 + 252] == 0, "long-name entries truncated to 253");
    CHECK((r.drom[9] | r.drom[10] << 8 | r.drom[11] << 16 |
           (uint32_t)r.drom[12] << 24) ==
          usb4_drom_crc32(r.drom + 13, r.drom_len - 13), "long-name DROM CRC");
    g_free(r.drom);
    r.drom = NULL;
    r.is_host = false;
    usb4_drom_build_tb3(&r);
    CHECK(r.drom_len == 22 + 62 + 2 * 253, "long-name tb3 DROM length %zu",
          r.drom_len);
    g_free(r.drom);
    g_free(name);
}

#define TB3_EE 0x2c

static void ee_wr(uint64_t route, uint32_t *v, uint32_t clr, uint32_t set)
{
    *v = (*v & ~clr) | set;
    wr1(route, USB4_CS_ROUTER, 0, TB3_EE, *v);
}

/* EEPROM bit-bang read as in docs/ICM-PROTOCOL.md 5.4 */
static void ee_read(uint64_t route, unsigned addr, uint8_t *buf, unsigned n)
{
    uint32_t v = rd1(route, USB4_CS_ROUTER, 0, TB3_EE);
    uint8_t cmd[3] = { 0x03, addr >> 8, addr & 0xff };

    CHECK((v & 0xa0) == 0x80, "EEPROM present %08x", v);
    ee_wr(route, &v, 0, 0x10);              /* enable */
    ee_wr(route, &v, 0x02, 0);              /* chip select */
    for (unsigned i = 0; i < 3; i++) {
        for (int b = 7; b >= 0; b--) {
            ee_wr(route, &v, 0x04, ((cmd[i] >> b) & 1) ? 0x04 : 0);
            ee_wr(route, &v, 0, 0x01);
            ee_wr(route, &v, 0x01, 0);
        }
    }
    for (unsigned i = 0; i < n; i++) {
        uint8_t byte = 0;

        for (int b = 7; b >= 0; b--) {
            ee_wr(route, &v, 0, 0x01);
            byte = (byte << 1) |
                   !!(rd1(route, USB4_CS_ROUTER, 0, TB3_EE) & 0x08);
            ee_wr(route, &v, 0x01, 0);
        }
        buf[i] = byte;
    }
    ee_wr(route, &v, 0, 0x02);              /* deselect */
    ee_wr(route, &v, 0x10, 0);              /* disable */
}

static USB4Device tb3dev = { .serial = "TB3EMU01",
                             .dialect = USB4_DIALECT_TB3 };

static void test_tb3_host(void)
{
    /* Captured values, docs/ICM-PROTOCOL.md 5.1 */
    static const uint32_t hdr[5] = {
        0x15c08086, 0x01014305, 0x00000000, 0x80000000, 0x020000fe,
    };
    static const struct { unsigned off; uint32_t v; } chain[] = {
        { 0x05, 0x03200320 }, { 0x20, 0x07000528 }, { 0x28, 0x35010563 },
        { 0x63, 0x08020579 }, { 0x79, 0x320305ac }, { 0xac, 0x220405cf },
        { 0xcf, 0x110505ff }, { 0xff, 0x00060500 },
    };
    static const uint32_t plug[13] = {
        0x35010563, 0x00005281, 0x00000000, 0x00ff0000, 0x0002018a,
        0xe4454321, 0x00000000, 0x00000000, 0x93563562, 0x00007ffe,
        0x00000000, 0x00000000, 0x00000210,
    };
    static const uint32_t lc_uuid[4] = {
        0x000001cd, 0x88808200, 0x8a6159a0, 0x0220a110,
    };
    static const uint32_t adp_type[6] = {
        0, 0x01000001, 0x01000001, 0, 0x01100101, 0x010e0101,
    };
    static const uint32_t pcie_hdr[6] = {
        0x15c08086, 0x01080239, 0x01100101, 0x80400008, 0x00800000,
        0x00004008,
    };
    uint32_t v[60];
    uint8_t ee[9];
    USB4Router *hr = fab->hr;

    CHECK(rd(HOST, USB4_CS_ROUTER, 0, 0, 5, v) == 0 &&
          !memcmp(v, hdr, sizeof(hdr)), "tb3 host header %08x %08x %08x "
          "%08x %08x", v[0], v[1], v[2], v[3], v[4]);
    CHECK(USB4_REQ_ADP(last_rsp_dw2) == 3, "reply adapter %u (R17)",
          USB4_REQ_ADP(last_rsp_dw2));
    for (unsigned i = 0; i < ARRAY_SIZE(chain); i++) {
        CHECK(rd1(HOST, USB4_CS_ROUTER, 0, chain[i].off) == chain[i].v,
              "capability header at 0x%x", chain[i].off);
    }
    CHECK((rd1(HOST, USB4_CS_ROUTER, 0, 0x100) & 0xffff) == 0,
          "link controller ends the chain");
    CHECK(rd(HOST, USB4_CS_ROUTER, 0, 0x28, 13, v) == 0 &&
          !memcmp(v, plug, sizeof(plug)), "plug events capability");
    CHECK(rd(HOST, USB4_CS_ROUTER, 0, 0x102, 4, v) == 0 &&
          !memcmp(v, lc_uuid, sizeof(lc_uuid)), "link controller UUID");
    /* Captured: a 60-dword read at 0x1b3 fails with code 2, 1 dword not */
    CHECK(rd(HOST, USB4_CS_ROUTER, 0, 0x1b3, 60, v) == 0x102,
          "read past the router space");
    CHECK(rd(HOST, USB4_CS_ROUTER, 0, 0x1b3, 1, v) == 0, "read 0x1b3");
    for (unsigned a = 1; a <= 5; a++) {
        CHECK(rd1(HOST, USB4_CS_ADAPTER, a, 2) == adp_type[a],
              "host adapter %u type (R18)", a);
        CHECK(USB4_REQ_ADP(last_rsp_dw2) == a, "adapter reply echo");
    }
    CHECK(rd(HOST, USB4_CS_ADAPTER, 4, 0, 6, v) == 0 &&
          !memcmp(v, pcie_hdr, sizeof(pcie_hdr)), "PCIe down header");
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 4, 0x39) == 0x01260400,
          "idle PCIe adapter capability");
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 1, 0x0a) == 0x00000336 &&
          rd1(HOST, USB4_CS_ADAPTER, 1, 0x36) == 0x003c013e &&
          rd1(HOST, USB4_CS_ADAPTER, 1, 0x3e) == 0x10000500,
          "lane capability chain");
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 5, 0x39) == 0x0000044f, "DP IN cap");
    /* Unlinked lane, captured snapshot 7 */
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 1, 0x37) == 0x1c14001c &&
          rd1(HOST, USB4_CS_ADAPTER, 1, 4) == 0x03c00000, "lane unlinked");
    CHECK(rd(HOST, USB4_CS_ADAPTER, 3, 9, 1, v) == 0x102,
          "NHI adapter has no DMA port (ARCHITECTURE 4.2)");

    /* EEPROM: CRC-8 and UID at 0x210 (R19) */
    ee_read(HOST, 0x210, ee, sizeof(ee));
    CHECK(!memcmp(ee, hr->drom, sizeof(ee)), "host EEPROM UID bytes");
    CHECK(usb4_drom_crc8(ee + 1, 8) == ee[0], "host EEPROM UID CRC-8");
    CHECK(((uint64_t)ee[8] << 8 | ee[7]) == USB4_TB3_DROM_VENDOR,
          "UID carries the DROM vendor ID");
    CHECK(rd1(HOST, USB4_CS_ROUTER, 0, TB3_EE) == 0x0002018a,
          "EEPROM control idle again");
}

static void tb3_path(uint64_t route, unsigned adp, uint32_t e0, uint32_t e1,
                     bool internal)
{
    uint32_t e[2] = { e0, e1 };

    if (internal) {
        CHECK(usb4_fabric_cfg_write(fab, route, USB4_CS_PATH, adp, 16, 2, e),
              "internal path write");
        CHECK(usb4_fabric_cfg_read(fab, route, USB4_CS_PATH, adp, 16, 2, e) &&
              e[0] == e0 && e[1] == e1, "internal path read back");
    } else {
        CHECK(wr(route, USB4_CS_PATH, adp, 16, 2, e) == 0, "path write");
    }
}

static void test_tb3_device(void)
{
    static const uint32_t hdr[5] = {
        0x15d38086, 0x0612c105, 0x00000001, 0x80000000, 0x020000fe,
    };
    static const uint32_t dev_type[12] = {
        0, 0x01000001, 0x01000001, 0x01000001, 0x01000001, 0,
        0x01100102, 0x01100101, 0x010e0102, 0x010e0102, 0x010e0102,
        0x010e0102,
    };
    uint32_t v[8], one = 1;
    uint8_t drom[256], uuid[16];
    USB4Router *r;
    unsigned len;
    Error *err = NULL;

    tp_calls = 0;
    CHECK(usb4_fabric_attach(fab, 1, &tb3dev, &err), "attach tb3 device");
    r = tb3dev.router;
    CHECK(r && r->dialect == USB4_DIALECT_TB3, "tb3 device router");
    rx_flush_hp();

    /* Linked lanes, captured snapshot 6 */
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 1, 0x37) == 0x0824003c &&
          rd1(HOST, USB4_CS_ADAPTER, 1, 4) == 0x07800000 &&
          rd1(HOST, USB4_CS_ADAPTER, 1, 3) == 0x80100078 &&
          rd1(HOST, USB4_CS_ADAPTER, 2, 3) == 0x80200000, "lanes linked");

    /* Enumerate as the firmware CM does: depth, route, configured */
    CHECK(!usb4_fabric_cfg_read(fab, DEV1, USB4_CS_ADAPTER, 1, 0, 1, v),
          "uninitialized router: router CS only");
    CHECK(usb4_fabric_cfg_read(fab, DEV1, USB4_CS_ROUTER, 0, 1, 1, v),
          "internal read of an uninitialized router");
    v[0] |= 1u << 20;
    CHECK(usb4_fabric_cfg_write(fab, DEV1, USB4_CS_ROUTER, 0, 1, 1, v),
          "depth");
    v[0] = 1;
    v[1] = 1u << 31;
    CHECK(usb4_fabric_cfg_write(fab, DEV1, USB4_CS_ROUTER, 0, 2, 2, v),
          "route and configured");
    CHECK(usb4_router_ready_for_pcie(r), "no CV handshake (R21)");

    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0, 5, v) == 0 &&
          !memcmp(v, hdr, sizeof(hdr)), "tb3 device header %08x %08x "
          "%08x %08x %08x", v[0], v[1], v[2], v[3], v[4]);
    CHECK(USB4_REQ_ADP(last_rsp_dw2) == 1, "device reply adapter (R21)");
    CHECK(rd1(DEV1, USB4_CS_ROUTER, 0, 0x28) == 0x35010563 &&
          rd1(DEV1, USB4_CS_ROUTER, 0, 0x34) == 0x210 &&
          rd1(DEV1, USB4_CS_ROUTER, 0, TB3_EE) == 0x0002218e,
          "device plug events capability");
    for (unsigned a = 1; a <= 11; a++) {
        CHECK(rd1(DEV1, USB4_CS_ADAPTER, a, 2) == dev_type[a],
              "device adapter %u type", a);
    }
    CHECK(rd1(DEV1, USB4_CS_ADAPTER, 7, 0x39) == 0x01260400,
          "device PCIe down cap");
    CHECK(rd1(DEV1, USB4_CS_ADAPTER, 3, 0x37) == 0x1c14001c,
          "unlinked DFP lane");

    /* DROM by bit-bang: size, then everything (5.4 transfers) */
    ee_read(DEV1, 0x21e, drom, 2);
    len = drom[0] | drom[1] << 8;
    CHECK(len + 13 == r->drom_len, "DROM length %u", len);
    ee_read(DEV1, 0x210, drom, MIN(len + 13, sizeof(drom)));
    CHECK(!memcmp(drom, r->drom, r->drom_len), "DROM via EEPROM");
    CHECK(usb4_drom_crc8(drom + 1, 8) == drom[0], "DROM CRC-8");
    CHECK(usb4_drom_crc32(drom + 13, len) ==
          (drom[9] | drom[10] << 8 | drom[11] << 16 |
           (uint32_t)drom[12] << 24), "DROM CRC-32");
    CHECK(!memcmp(drom + 0x56, "QEMU Thunderbolt", 17), "DROM vendor name");

    /* Identity for the ICM (4.4, R11) */
    usb4_router_tb3_uuid(r, uuid);
    for (unsigned i = 0; i < 8; i++) {
        CHECK(uuid[i] == drom[1 + i] && uuid[8 + i] == 0xff, "UUID byte %u",
              i);
    }
    CHECK(usb4_router_link_info(r) == 0x11, "link info %04x",
          usb4_router_link_info(r));
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0x102, 2, v) == 0 &&
          v[0] == (uint32_t)r->uuid && v[1] == r->uuid >> 32,
          "device link controller UUID = DROM UID");

    /*
     * PCIe tunnel programmed with the captured path entries (host
     * adapter 4 and lane 1, dock lane 1 and adapter 6, snap-6 path
     * files); the host side over ring 0, the device side through the
     * internal API as the emulated ICM will.
     */
    tb3_path(HOST, 4, 0x800e0808, 0x03800301, false);
    tb3_path(HOST, 1, 0x80402008, 0x01801301, false);
    tb3_path(DEV1, 1, 0x80403008, 0x01801301, true);
    tb3_path(DEV1, 6, 0x800e0808, 0x03800301, true);
    CHECK(tp_calls == 0, "no tunnel before Path Enable");
    v[0] = rd1(HOST, USB4_CS_ADAPTER, 4, 0x39) | (1u << 31);
    wr1(HOST, USB4_CS_ADAPTER, 4, 0x39, v[0]);
    CHECK(tp_calls == 0, "no tunnel with one Path Enable");
    v[0] = 0x80000000;
    CHECK(usb4_fabric_cfg_write(fab, DEV1, USB4_CS_ADAPTER, 6, 0x39, 1, v),
          "device Path Enable");
    CHECK(tp_calls == 1 && tp_state == USB4_TUNNEL_UP && tp_dev == &tb3dev,
          "tb3 PCIe tunnel up");
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 4, 0x39) == 0xc6210400 &&
          rd1(DEV1, USB4_CS_ADAPTER, 6, 0x39) == 0xc6210400,
          "PCIe caps as captured with the tunnel up");
    CHECK(rd1(HOST, USB4_CS_PATH, 4, 16) == 0x800e0808, "path read back");

    /* Teardown by clearing Path Enable, then unplug */
    wr1(HOST, USB4_CS_ADAPTER, 4, 0x39, 0);
    CHECK(tp_calls == 2 && tp_state == USB4_TUNNEL_DOWN &&
          tp_reason == USB4_TUNNEL_REASON_ADMIN_DOWN, "tunnel admin down");
    wr1(HOST, USB4_CS_ADAPTER, 4, 0x39, 1u << 31);
    CHECK(tp_calls == 3 && tp_state == USB4_TUNNEL_UP, "tunnel up again");
    usb4_fabric_detach(fab, 1);
    CHECK(tp_calls == 4 && tp_state == USB4_TUNNEL_DOWN &&
          tp_reason == USB4_TUNNEL_REASON_SURPRISE, "surprise removal");
    CHECK(!usb4_fabric_cfg_write(fab, DEV1, USB4_CS_ROUTER, 0, 2, 1, &one),
          "internal write to a detached router fails");
    rx_flush_hp();
}

static void test_tb3_tr(void);

static void test_tb3(void)
{
    USB4FabricConfig cfg = {
        .profile = USB4_PROFILE_TB3_ALPINE_RIDGE, .dialect = USB4_DIALECT_TB3,
        .router_vendor_id = 0x8086, .router_device_id = 0x15c0,
        .num_usb4_ports = 1,
        .uuid.data = { 0xcd, 0x01, 0x00, 0x00, 0x00, 0x82, 0x80, 0x88,
                       0xa0, 0x59, 0x61, 0x8a, 0x10, 0xa1, 0x20, 0x02 },
    };
    USB4Fabric *saved = fab;

    test_tb3_drom();
    fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
    rx_flush_hp();
    test_tb3_host();
    test_tb3_device();
    usb4_fabric_free(fab);
    fab = saved;
    test_tb3_tr();
}

/*
 * Titan Ridge host routers (docs/ICM-TITAN-RIDGE.md 4, inferred): 4C with
 * two ports, 2C with one; adapter numbers, router ID and host DROM.
 */
static void test_tb3_tr(void)
{
    static const struct { unsigned adp; USB4AdpKind kind; unsigned port; }
    exp[] = {
        { 5, USB4_ADP_HI, 0 }, { 6, USB4_ADP_NONE, 0 },
        { 7, USB4_ADP_NONE, 0 }, { 8, USB4_ADP_PCIE_DOWN, 1 },
        { 9, USB4_ADP_PCIE_DOWN, 2 }, { 10, USB4_ADP_DP_IN, 0 },
        { 11, USB4_ADP_DP_IN, 0 },
    };
    USB4Fabric *saved = fab;

    for (int four = 1; four >= 0; four--) {
        USB4FabricConfig cfg = {
            .profile = USB4_PROFILE_TB3_ALPINE_RIDGE,
            .dialect = USB4_DIALECT_TB3,
            .router_vendor_id = 0x8086,
            .router_device_id = four ? 0x15ea : 0x15e7,
            .num_usb4_ports = 2,
            .tb3_host = four ? USB4_TB3_HOST_TR_4C : USB4_TB3_HOST_TR_2C,
        };
        USB4Router *hr;
        const uint8_t *d;

        fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
        hr = fab->hr;
        rx_flush_hp();
        CHECK(hr->nports == (four ? 2 : 1) &&
              fab->cfg.num_usb4_ports == hr->nports, "TR ports (4C %d)", four);
        CHECK(hr->max_adapter == 11 && hr->upstream_adapter == 5,
              "TR max adapter / upstream adapter");
        CHECK(rd1(HOST, USB4_CS_ROUTER, 0, 0) ==
              (four ? 0x15ea8086u : 0x15e78086u), "TR router ID");
        CHECK(((rd1(HOST, USB4_CS_ROUTER, 0, 1) >> 8) & 0x3f) == 5,
              "TR router header upstream adapter");
        for (unsigned i = 0; i < ARRAY_SIZE(exp); i++) {
            bool b = exp[i].port == 2 || exp[i].adp == 11;
            USB4AdpKind k = (!four && b) ? USB4_ADP_NONE : exp[i].kind;

            CHECK(hr->adp[exp[i].adp].kind == k &&
                  (k == USB4_ADP_NONE ||
                   hr->adp[exp[i].adp].usb4_port == exp[i].port),
                  "TR adapter %u kind (4C %d)", exp[i].adp, four);
        }
        CHECK(usb4_router_find_kind(hr, USB4_ADP_PCIE_DOWN, 1) == &hr->adp[8],
              "TR port A PCIe Down 8");
        CHECK((hr->adp[3].kind == USB4_ADP_LANE &&
               hr->adp[4].kind == USB4_ADP_LANE) == four, "TR port B lanes");
        /* host DROM: valid CRC, port B entries disabled on 2C */
        d = hr->drom;
        CHECK((d[9] | d[10] << 8 | d[11] << 16 | (uint32_t)d[12] << 24) ==
              usb4_drom_crc32(d + 13, hr->drom_len - 13), "TR DROM CRC");
        CHECK(d[22 + 17] == (four ? 0x83 : 0xc3) &&
              d[22 + 42] == (four ? 0x89 : 0xc9), "TR DROM port B entries");
        usb4_fabric_free(fab);
    }
    fab = saved;
}

/*
 * preos-cm=on: the emulated firmware CM tunnels a device attached before
 * the OS takes over, leaves no hot plug event pending, and keeps the
 * tunnel up across a power-on reset (docs/USB4-HOSTS.md).
 */
static USB4Device predev = { .serial = "PREOS01" };

/* asm4242 defaults, as the usb4-host properties set them */
#define ASM_CFG_DEFAULT { .adp_dp = 5, .adp_hi = 7, .adp_pcie = 8, \
    .adp_usb3 = 10, .quirk_pending = true, .quirk_credits = true, \
    .nvm_version = 0x200011, .nvm_date = 0x250708 }

static void test_preos_model(USB4HostModel model)
{
    USB4FabricConfig cfg = {
        .profile = USB4_PROFILE_USB4_GENERIC, .dialect = USB4_DIALECT_USB4,
        .router_vendor_id = 0x1234, .router_device_id = 0x5678,
        .num_usb4_ports = 2, .preos_cm = true, .host_model = model,
        .asm4242 = ASM_CFG_DEFAULT,
    };
    USB4Fabric *saved = fab;
    unsigned calls;

    fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
    tp_state = USB4_TUNNEL_DOWN;
    CHECK(usb4_fabric_attach(fab, 1, &predev, NULL), "preos attach");
    CHECK(tp_state == USB4_TUNNEL_UP && tp_dev == &predev,
          "preos: tunnel up at attach (model %d)", model);
    CHECK(usb4_router_enumerated(fab->hr), "preos: host enumerated");
    CHECK(fab->hr->ports[0].bonded, "preos: lanes bonded");
    rx_flush_hp();
    advance(100);
    {
        unsigned before = n_hpev;

        rx_flush_hp();
        CHECK(n_hpev == before, "preos: no hot plug event left pending");
    }
    calls = tp_calls;
    usb4_fabric_reset(fab);
    CHECK(tp_state == USB4_TUNNEL_UP && tp_calls == calls,
          "preos: tunnel kept across power-on reset without a flap");
    /* After the OS took over, a new device is the OS CM's business. */
    usb4_fabric_preos_end(fab);
    usb4_fabric_detach(fab, 1);
    CHECK(tp_state == USB4_TUNNEL_DOWN, "preos: down on detach");
    CHECK(usb4_fabric_attach(fab, 1, &predev, NULL), "re-attach");
    CHECK(tp_state == USB4_TUNNEL_DOWN, "preos: OS CM in charge after end");
    usb4_fabric_free(fab);
    fab = saved;
}

/*
 * intel-adl sideband reads (Spec 4.1.1.3.1): every byte the response
 * Length advertises in PORT_CS_2-17 holds register data, none of it is
 * left over from what the CM wrote there before.
 */
static void adl_sb_read(unsigned target, unsigned idx, unsigned reg,
                        unsigned len, const uint8_t *want, unsigned wlen)
{
    uint32_t fill[16], c1, data[16];
    unsigned rlen;

    memset(fill, 0xaa, sizeof(fill));
    CHECK(wr(HOST, USB4_CS_ADAPTER, 1, 0x92, 16, fill) == 0, "fill");
    wr1(HOST, USB4_CS_ADAPTER, 1, 0x91, reg | (len << 8) | (target << 16) |
        (idx << 20) | (1u << 31));
    advance(5);
    c1 = rd1(HOST, USB4_CS_ADAPTER, 1, 0x91);
    rlen = (c1 >> 8) & 0xff;
    CHECK(!(c1 & (3u << 25 | 1u << 31)) && rlen >= len,
          "adl sb reg %u: c1 %08x", reg, c1);
    rd(HOST, USB4_CS_ADAPTER, 1, 0x92, 16, data);
    for (unsigned i = 0; i < rlen && i < 64; i++) {
        uint8_t b = data[i / 4] >> (8 * (i % 4));

        CHECK(b == (i < wlen ? want[i] : 0),
              "adl sb tgt %u reg %u len %u: byte %u = %02x", target, reg,
              len, i, b);
    }
}

static void adl_rt_transfer(unsigned reg, unsigned len, bool write, uint32_t *data)
{
    if (write) {
        CHECK(wr(HOST, USB4_CS_ADAPTER, 1, 0x92, len / 4, data) == 0,
              "retimer data");
    }
    wr1(HOST, USB4_CS_ADAPTER, 1, 0x91, reg | (len << 8) | (2u << 16) |
        (1u << 20) | (write ? 1u << 24 : 0) | (1u << 31));
    advance(5);
    CHECK(!(rd1(HOST, USB4_CS_ADAPTER, 1, 0x91) & (3u << 25 | 1u << 31)),
          "retimer command completed");
    if (!write) {
        rd(HOST, USB4_CS_ADAPTER, 1, 0x92, len / 4, data);
    }
}

static void test_adl_sideband(void)
{
    USB4FabricConfig cfg = {
        .profile = USB4_PROFILE_USB4_GENERIC, .dialect = USB4_DIALECT_USB4,
        .num_usb4_ports = 2, .host_model = USB4_HOST_MODEL_INTEL_ADL,
    };
    static const uint8_t pid[] = { 0x3e, 0x46 }, rtpid[] = { 0xee, 0x15 };
    USB4Fabric *saved = fab;

    fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
    adl_sb_read(0, 0, 1, 1, pid, 2);        /* local Product ID, 1 byte */
    adl_sb_read(0, 0, 1, 4, pid, 2);
    CHECK(usb4_fabric_attach(fab, 1, &predev, NULL), "adl attach");
    adl_sb_read(2, 1, 1, 1, rtpid, 2);      /* retimer Product ID */
    {
        uint32_t dw[16] = { 0x44 };

        adl_rt_transfer(9, 4, true, dw);
        dw[0] = 0x53504f42; /* BOPS */
        adl_rt_transfer(8, 4, true, dw);
        dw[0] = 0x00112233;
        adl_rt_transfer(18, 4, true, dw);
        dw[0] = 0x574b4c42; /* BLKW */
        adl_rt_transfer(8, 4, true, dw);
        for (int active = 0; active <= 1; active++) {
            if (active) {
                dw[0] = 0x48545541; /* AUTH */
                adl_rt_transfer(8, 4, true, dw);
            }
            dw[0] = 0x02000044;
            adl_rt_transfer(9, 4, true, dw);
            dw[0] = 0x52524641; /* AFRR */
            adl_rt_transfer(8, 4, true, dw);
            adl_rt_transfer(18, 8, false, dw);
            CHECK(dw[0] == (active ? 0x00112233 : 0xaaaa2b2d) &&
                  dw[1] == 0x0428a800, "retimer bank %d", active);
        }
    }
    usb4_fabric_free(fab);
    fab = saved;
}

static void test_preos(void)
{
    test_preos_model(USB4_HOST_MODEL_MINIMAL);
    test_preos_model(USB4_HOST_MODEL_INTEL_ADL);
    test_preos_model(USB4_HOST_MODEL_ASM4242);
}

/*
 * asm4242 host model (docs/USB4-HOSTS.md 5): identity, inferred layout,
 * router operations and quirks a and c, from public sources only.
 */
static USB4Fabric *asm_fabric(const USB4AsmConfig *ac)
{
    USB4FabricConfig cfg = {
        .profile = USB4_PROFILE_USB4_GENERIC, .dialect = USB4_DIALECT_USB4,
        .router_vendor_id = 0x174c, .router_device_id = 0x2428,
        .num_usb4_ports = 2, .host_model = USB4_HOST_MODEL_ASM4242,
        .asm4242 = *ac,
    };

    return usb4_fabric_new((USB4Host *)&fake_host, &cfg);
}

/* Program and tear down Host Interface path @hop; returns PATH_CS_1. */
static uint32_t asm_hi_path_cycle(unsigned hi, unsigned hop)
{
    uint32_t e[2] = { 0x80000000u | (1u << 11) | 8, 0x00000301 };

    CHECK(wr(HOST, USB4_CS_PATH, hi, 2 * hop, 2, e) == 0, "HI path write");
    CHECK(!(rd1(HOST, USB4_CS_PATH, hi, 2 * hop + 1) & (1u << 28)),
          "PP clear while valid");
    e[0] &= ~(1u << 31);
    CHECK(wr(HOST, USB4_CS_PATH, hi, 2 * hop, 2, e) == 0, "HI path clear");
    advance(600);           /* longer than a CM's drain timeout */
    return rd1(HOST, USB4_CS_PATH, hi, 2 * hop + 1);
}

static void test_asm4242(void)
{
    USB4AsmConfig ac = ASM_CFG_DEFAULT;
    USB4Fabric *saved = fab;
    uint32_t v[16], data[17], cs26;
    static const uint32_t types[] = { 0, 0x01000001, 0x01000001, 0x01000001,
                                      0x01000001, 0x010e0101, 0x010e0101,
                                      0x01000002, 0x01100101, 0x01100101,
                                      0x01200101, 0x01200101 };
    static const uint8_t dp_caps[] = { USB4_CAP_PROTO };

    CHECK(usb4_asm_config_check(&ac, NULL), "asm default layout valid");
    ac.adp_usb3 = 9;
    CHECK(!usb4_asm_config_check(&ac, NULL), "asm overlap rejected");
    ac.adp_usb3 = 10;
    ac.adp_hi = 3;
    CHECK(!usb4_asm_config_check(&ac, NULL), "asm lane clash rejected");
    ac.adp_hi = 7;

    fab = asm_fabric(&ac);
    CHECK(rd(HOST, USB4_CS_ROUTER, 0, 0, 5, v) == 0, "asm DW0-4");
    CHECK(v[0] == 0x2428174c, "asm router id %08x", v[0]);
    CHECK(((v[1] >> 8) & 0x3f) == 7, "asm upstream adapter");
    CHECK(((v[1] >> 14) & 0x3f) == 11, "asm max adapter");
    CHECK((v[4] >> 24) == USB4_VERSION_1_0, "asm USB4 1.0 router");
    enumerate_router(HOST, 0);
    for (unsigned a = 1; a <= 11; a++) {
        CHECK(rd(HOST, USB4_CS_ADAPTER, a, 0, 6, v) == 0, "asm adp %u", a);
        CHECK(v[2] == types[a], "asm adp %u type %08x", a, v[2]);
        if (a <= 4) {
            CHECK(((v[4] >> 20) & 0x3ff) == 174, "asm lane buffers %u",
                  (v[4] >> 20) & 0x3ff);
        } else if (a <= 6) {
            walk_caps(HOST, USB4_CS_ADAPTER, a, v[1] & 0xff, dp_caps, 1);
            CHECK((v[5] & 0x7f) == 9, "DP IN Max HopID");
        }
    }
    CHECK(rd(HOST, USB4_CS_ADAPTER, 12, 0, 1, v) == (0x100 | USB4_ERR_ADP),
          "asm adapter 12 beyond max");

    /* Buffer Allocation: baMaxHI 32 (quirk c) */
    router_op(HOST, 0x33, 0, data);
    CHECK((data[16] & 0xff) == 5 && data[4] == 0x00200005,
          "asm baMaxHI %08x", data[4]);
    /* NVM: sector size, version and date dwords (ASMedia offsets) */
    cs26 = router_op(HOST, 0x25, 0, data);
    CHECK(!(cs26 & (1u << 30)) && !((cs26 >> 24) & 0x3f) &&
          data[16] == 0x1000, "asm NVM sector size %08x", data[16]);
    router_op(HOST, 0x22, (0x28 / 4) << 2 | (1u << 24), data);
    CHECK(data[0] == 0x00110020, "asm NVM version dword %08x", data[0]);
    router_op(HOST, 0x22, (0x1c / 4) << 2 | (1u << 24), data);
    CHECK(data[0] == 0x00080725, "asm NVM date dword %08x", data[0]);
    /* DP resource operations on the DP IN adapters only */
    cs26 = router_op(HOST, 0x10, 5, data);
    CHECK(!(cs26 & (1u << 30)) && !((cs26 >> 24) & 0x3f), "DP query 5");
    cs26 = router_op(HOST, 0x10, 7, data);
    CHECK(((cs26 >> 24) & 0x3f) == 1, "DP query on HI fails");
    cs26 = router_op(HOST, 0x21, 0, data);
    CHECK(cs26 & (1u << 30), "NVM authenticate not supported");

    /* Quirk a: HI path Pending Packets never clears after teardown */
    CHECK(asm_hi_path_cycle(7, 1) & (1u << 28), "asm PP stuck");
    CHECK(rd1(HOST, USB4_CS_PATH, 7, 3) & (1u << 28), "asm PP still stuck");
    {
        uint32_t e[2] = { 0x80000000u | (1u << 11) | 8, 0x00000301 };

        CHECK(wr(HOST, USB4_CS_PATH, 7, 2, 2, e) == 0, "HI path again");
        CHECK(!(rd1(HOST, USB4_CS_PATH, 7, 3) & (1u << 28)),
              "PP clear when valid again");
    }
    /* a lane adapter path drains as usual */
    {
        uint32_t e[2] = { 0x80000000u | (7u << 11) | 1, 0x01000301 };

        CHECK(wr(HOST, USB4_CS_PATH, 1, 16, 2, e) == 0, "lane path");
        e[0] &= ~(1u << 31);
        CHECK(wr(HOST, USB4_CS_PATH, 1, 16, 2, e) == 0, "lane path clear");
        CHECK(!(rd1(HOST, USB4_CS_PATH, 1, 17) & (1u << 28)),
              "lane path drains");
    }
    /* Torn down again: stuck once more, until the router is reset */
    {
        uint32_t e[2] = { (1u << 11) | 8, 0x00000301 };

        CHECK(wr(HOST, USB4_CS_PATH, 7, 2, 2, e) == 0, "HI path clear again");
        advance(600);
        CHECK(rd1(HOST, USB4_CS_PATH, 7, 3) & (1u << 28),
              "asm PP stuck again");
    }
    usb4_fabric_reset(fab);
    CHECK(!(rd1(HOST, USB4_CS_PATH, 7, 3) & (1u << 28)), "PP clear at reset");
    usb4_fabric_free(fab);

    /* Quirks off, no DP IN, another layout, no NVM */
    ac = (USB4AsmConfig){ .adp_dp = 0, .adp_hi = 5, .adp_pcie = 6,
                          .adp_usb3 = 12 };
    CHECK(usb4_asm_config_check(&ac, NULL), "asm alt layout valid");
    fab = asm_fabric(&ac);
    CHECK(rd(HOST, USB4_CS_ROUTER, 0, 1, 1, v) == 0, "asm alt DW1");
    CHECK(((v[0] >> 8) & 0x3f) == 5 && ((v[0] >> 14) & 0x3f) == 13,
          "asm alt upstream/max %08x", v[0]);
    enumerate_router(HOST, 0);
    CHECK(rd(HOST, USB4_CS_ADAPTER, 8, 0, 1, v) == (0x100 | USB4_ERR_ADDR),
          "asm alt gap adapter 8 not implemented (as adl 10-11)");
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 7, 2) == 0x01100101, "asm alt PCIe 2");
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 13, 2) == 0x01200101, "asm alt USB3 2");
    CHECK(((rd1(HOST, USB4_CS_ADAPTER, 1, 4) >> 20) & 0x3ff) == 120,
          "lane buffers without quirk c");
    router_op(HOST, 0x33, 0, data);
    CHECK(data[4] == 0x000e0005, "baMaxHI without quirk c %08x", data[4]);
    cs26 = router_op(HOST, 0x25, 0, data);
    CHECK(cs26 & (1u << 30), "no NVM: sector size not supported");
    CHECK(!(asm_hi_path_cycle(5, 1) & (1u << 28)),
          "PP drains without quirk a");
    usb4_fabric_free(fab);
    fab = saved;
}

#ifndef FABRIC_TEST_NO_MAIN
/*
 * asm2464 device model (docs/captures/ORICO-ASM2464.md): the captured
 * ASMedia ASM2464PD on USB4 port 2 of an intel-adl host (domain 1, route
 * 3, as in the capture). Offsets are the captured ones.
 */
static USB4Device asmdev = { .serial = "ORICO01",
                             .model = USB4_DEVICE_MODEL_ASM2464 };
#define ASMD 3ULL

static uint32_t asm2464_sb(unsigned target, unsigned idx, unsigned reg,
                           bool wnr, uint32_t op, uint32_t *data)
{
    uint32_t c1;

    if (wnr) {
        wr1(ASMD, USB4_CS_ADAPTER, 1, 0xc2, op);
    }
    wr1(ASMD, USB4_CS_ADAPTER, 1, 0xc1, reg | (4 << 8) | (target << 16) |
        (idx << 20) | (wnr ? 1u << 24 : 0) | (1u << 31));
    for (int i = 0; i < 200; i++) {
        c1 = rd1(ASMD, USB4_CS_ADAPTER, 1, 0xc1);
        if (!(c1 & (1u << 31))) {
            break;
        }
        advance(1);
    }
    if (data) {
        *data = rd1(ASMD, USB4_CS_ADAPTER, 1, 0xc2);
    }
    return c1;
}

static void test_asm2464(void)
{
    USB4FabricConfig cfg = {
        .profile = USB4_PROFILE_USB4_GENERIC, .dialect = USB4_DIALECT_USB4,
        .num_usb4_ports = 2, .host_model = USB4_HOST_MODEL_INTEL_ADL,
        .host_domain = 1,
    };
    static const uint8_t drom_head[] = {
        0x5e, 0x00, 0x27, 0x91, 0x70, 0x8e, 0x60, 0x4c, 0x17, 0x38, 0x4a,
        0xab, 0xda, 0x01, 0x49, 0x00, 0xb8, 0x00, 0x63, 0x24,
    };
    static const uint8_t rtr_caps[] = { USB4_CAP_TMU, USB4_CAP_VS,
                                        USB4_CAP_VS, USB4_CAP_VS };
    static const uint8_t lane0_caps[] = { USB4_CAP_TMU, USB4_CAP_LANE,
                                          USB4_CAP_PORT };
    static const uint8_t lane1_caps[] = { USB4_CAP_TMU, USB4_CAP_LANE };
    static const uint8_t pcie_caps[] = { USB4_CAP_PROTO };
    USB4Fabric *saved = fab;
    USB4Router *r;
    uint32_t v[21], data[17], c1, d;
    uint8_t drom[20];

    fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
    enumerate_router(HOST, 0);
    expect_hp(HOST, 5, false);      /* intel-adl: DP IN on enumeration */
    expect_hp(HOST, 6, false);
    CHECK(usb4_fabric_attach(fab, 2, &asmdev, NULL), "asm2464 attach");
    expect_hp(HOST, 3, false);
    expect_hp(HOST, 4, false);
    rmw(HOST, USB4_CS_ADAPTER, 3, 4, 1u << 31, 0);  /* clear Lock */
    r = asmdev.router;
    CHECK(r && r->asm2464, "asm2464 router model");

    /* Identity and layout before enumeration (first reads, observed) */
    CHECK(rd_arr(ASMD, USB4_CS_ROUTER, 0, 0, 9, v) == 0, "asm2464 DW0-8");
    CHECK(v[0] == 0x2463174c, "router id %08x", v[0]);
    CHECK(v[1] == 0x000101c0, "ROUTER_CS_1 %08x", v[1]);
    CHECK(v[4] == 0x2000000a && v[5] == 0 && v[6] == 0,
          "ROUTER_CS_4-6 %08x %08x %08x", v[4], v[5], v[6]);
    CHECK(v[7] == 0x174c608e && v[8] == 0x70912700, "UID %08x %08x", v[7],
          v[8]);
    /* Enumeration: Router Ready a few ms later (observed 0 at 0.4 ms) */
    v[0] = 0x001101c0;
    v[1] = (uint32_t)ASMD;
    v[2] = 1u << 31;
    v[3] = 0x2000100a;
    CHECK(wr(ASMD, USB4_CS_ROUTER, 0, 1, 4, v) == 0, "enumerate");
    /*
     * Captured routers answer a Router CS write with the request's
     * Adapter Num (0) and a read with the Upstream Adapter (observed).
     */
    CHECK(USB4_REQ_ADP(last_rsp_dw2) == 0, "asm2464 write reply adapter %u",
          USB4_REQ_ADP(last_rsp_dw2));
    rd1(ASMD, USB4_CS_ROUTER, 0, 5);
    CHECK(USB4_REQ_ADP(last_rsp_dw2) == 1, "asm2464 read reply adapter %u",
          USB4_REQ_ADP(last_rsp_dw2));
    wr1(HOST, USB4_CS_ROUTER, 0, 4, rd1(HOST, USB4_CS_ROUTER, 0, 4));
    CHECK(USB4_REQ_ADP(last_rsp_dw2) == 0, "intel-adl write reply adapter %u",
          USB4_REQ_ADP(last_rsp_dw2));
    rd1(HOST, USB4_CS_ROUTER, 0, 5);
    CHECK(USB4_REQ_ADP(last_rsp_dw2) == fab->hr->upstream_adapter,
          "intel-adl read reply adapter %u", USB4_REQ_ADP(last_rsp_dw2));
    CHECK(rd1(ASMD, USB4_CS_ROUTER, 0, 6) == 0, "RR not yet");
    advance(10);
    CHECK(rd1(ASMD, USB4_CS_ROUTER, 0, 6) == 0x01000000, "RR");

    walk_caps(ASMD, USB4_CS_ROUTER, 0, rd1(ASMD, USB4_CS_ROUTER, 0, 1) & 0xff,
              rtr_caps, 4);
    CHECK(rd1(ASMD, USB4_CS_ROUTER, 0, 0xc0) == 0x43200328, "TMU at 0xc0");
    CHECK(rd(ASMD, USB4_CS_ROUTER, 0, 0x1ff, 1, v) == 0, "Router CS 0x1ff");
    CHECK(rd(ASMD, USB4_CS_ROUTER, 0, 0x200, 1, v) == (0x100 | USB4_ERR_ADDR),
          "Router CS ends at 0x1ff");
    for (unsigned a = 1; a <= 3; a++) {
        static const uint32_t types[] = { 0, 0x01000001, 0x01000001,
                                          0x01100102 };

        CHECK(rd_arr(ASMD, USB4_CS_ADAPTER, a, 0, 6, v) == 0, "adp %u", a);
        CHECK(v[0] == 0 && v[2] == types[a], "adp %u CS0 %08x CS2 %08x", a,
              v[0], v[2]);
        walk_caps(ASMD, USB4_CS_ADAPTER, a, v[1] & 0xff,
                  a == 1 ? lane0_caps : a == 2 ? lane1_caps : pcie_caps,
                  a == 1 ? 3 : a == 2 ? 2 : 1);
        if (a < 3) {
            CHECK(v[4] == 0x44200000, "lane ADP_CS_4 %08x (66 buffers)", v[4]);
            CHECK((v[5] & 0x7ff) == 27, "lane Max HopID 27");
        }
    }
    CHECK(rd1(ASMD, USB4_CS_ADAPTER, 4, 0) == 0, "adapter 4 ADP_CS_0 0");
    CHECK(rd(ASMD, USB4_CS_ADAPTER, 5, 0, 1, v) == (0x100 | USB4_ERR_ADP),
          "adapter 5 beyond Max Adapter");
    CHECK(rd1(ASMD, USB4_CS_ADAPTER, 1, 0x80) == 0x003c01c0,
          "LANE_ADP_CS_0: Gen 2/3, x1/x2, no CL0s/CL1/CL2");
    CHECK(rd1(ASMD, USB4_CS_ADAPTER, 1, 0x81) == 0x4814001c,
          "LANE_ADP_CS_1 %08x", rd1(ASMD, USB4_CS_ADAPTER, 1, 0x81));
    CHECK(rd1(ASMD, USB4_CS_ADAPTER, 1, 0xd2) == 0x00003110,
          "PORT_CS_18 %08x (no Cable Gen 3 Support)",
          rd1(ASMD, USB4_CS_ADAPTER, 1, 0xd2));
    CHECK(rd1(ASMD, USB4_CS_ADAPTER, 1, 0xd3) == 0x00040006, "PORT_CS_19");
    CHECK(rd1(ASMD, USB4_CS_ADAPTER, 3, 9) == 0x000e0400,
          "ADP_PCIE_CS_0 idle with RST");
    CHECK(rd1(ASMD, USB4_CS_PATH, 1, 0) == 0x00040000, "lane path 0");
    CHECK(rd1(ASMD, USB4_CS_PATH, 3, 16) == 0x00000008, "PCIe HopID 8");
    CHECK(rd_arr(ASMD, USB4_CS_COUNTERS, 1, 0, 21, v) == 0, "7 counter sets");
    CHECK(rd_arr(ASMD, USB4_CS_COUNTERS, 3, 0, 3, v) == 0, "1 counter set");

    /* Router operations as observed */
    router_op(ASMD, 0x33, 0, data);
    CHECK(data[16] == 1 && data[0] == 0x00400004,
          "Buffer Allocation meta %08x data %08x", data[16], data[0]);
    router_op(ASMD, 0x24, 0x00080000, data);    /* 16 dwords at 0 */
    for (unsigned i = 0; i < sizeof(drom); i++) {
        drom[i] = data[i / 4] >> (8 * (i % 4));
    }
    CHECK(!memcmp(drom, drom_head, sizeof(drom)), "DROM header");
    router_op(ASMD, 0x24, (21 << 2) | (1 << 15), data);  /* bytes 84-87 */
    CHECK(data[0] == 0x02235ac0, "DROM tail %08x", data[0]);
    CHECK(router_op(ASMD, 0x25, 0, NULL) == 0x02000025,
          "NVM Sector Size: status 2");
    CHECK((router_op(ASMD, 0x26, 0, NULL) >> 30) == 1, "unknown op: ONS");

    /* Configuration Valid -> Configuration Ready at once */
    wr1(ASMD, USB4_CS_ROUTER, 0, 5, 0x03000000);
    wr1(ASMD, USB4_CS_ROUTER, 0, 5, 0x83000000);
    CHECK(rd1(ASMD, USB4_CS_ROUTER, 0, 6) == 0x03000000, "CR");

    /* Sideband: local IDs, Debug Configuration not defined */
    c1 = asm2464_sb(0, 0, 0, false, 0, &d);
    CHECK(c1 == 0x00000400 && d == 0x174c, "SB vendor %08x %08x", c1, d);
    c1 = asm2464_sb(0, 0, 1, false, 0, &d);
    CHECK(c1 == 0x00000401 && d == 0x2463, "SB product %08x %08x", c1, d);
    c1 = asm2464_sb(0, 0, 5, false, 0, NULL);
    CHECK(c1 == 0x04000005, "SB Debug Configuration RC %08x", c1);
    /* The host's on-board retimer from the device side: index 1 only */
    c1 = asm2464_sb(2, 1, 8, true, 0x5453414c, NULL);       /* LAST */
    CHECK(c1 == 0x01120408, "RT LAST %08x", c1);
    c1 = asm2464_sb(2, 1, 9, false, 0, &d);
    CHECK(c1 == 0x00120409 && d == 0, "RT LAST metadata %08x %08x", c1, d);
    c1 = asm2464_sb(2, 2, 8, false, 0, NULL);
    CHECK(c1 == 0x02220408, "RT index 2: NR, no RC, Length kept %08x", c1);

    /* Downstream Port Reset: the router comes back about 590 ms later */
    wr1(HOST, USB4_CS_ADAPTER, 3, 0xa3, 0x0004000f);
    expect_hp(HOST, 3, true);
    expect_hp(HOST, 4, true);
    advance(12);
    wr1(HOST, USB4_CS_ADAPTER, 3, 0xa3, 0x0004000e);
    advance(300);
    CHECK(!(rd1(HOST, USB4_CS_ADAPTER, 3, 4) & (1u << 30)),
          "link still down 300 ms after DPR release");
    rx_flush_hp();
    n_hpev = 0;             /* retransmissions of the acknowledged unplugs */
    advance(400);
    CHECK(rd1(HOST, USB4_CS_ADAPTER, 3, 4) & (1u << 30), "link back");
    expect_hp(HOST, 3, false);
    expect_hp(HOST, 4, false);
    rmw(HOST, USB4_CS_ADAPTER, 3, 4, 1u << 31, 0);
    CHECK(rd1(ASMD, USB4_CS_ROUTER, 0, 1) == 0x000101c0 &&
          !rd1(ASMD, USB4_CS_ROUTER, 0, 9), "router reset by the DPR");
    CHECK(rd1(ASMD, USB4_CS_ROUTER, 0, 7) == 0x174c608e, "same UID");

    usb4_fabric_detach(fab, 2);
    expect_hp(HOST, 3, true);
    expect_hp(HOST, 4, true);       /* not bonded: lane 1 reports too */
    asmdev.uid = 0x1122334455667788ULL;
    CHECK(usb4_fabric_attach(fab, 2, &asmdev, NULL), "asm2464 uid");
    expect_hp(HOST, 3, false);
    expect_hp(HOST, 4, false);
    rmw(HOST, USB4_CS_ADAPTER, 3, 4, 1u << 31, 0);
    CHECK(rd1(ASMD, USB4_CS_ROUTER, 0, 7) == 0x11223344 &&
          rd1(ASMD, USB4_CS_ROUTER, 0, 8) == 0x55667788, "uid property");
    router_op(ASMD, 0x24, 0x00008000 | (0 << 2), data);
    CHECK((data[0] & 0xff) == usb4_drom_crc8(asmdev.router ?
          ((USB4Router *)asmdev.router)->drom + 1 : drom, 8) &&
          ((data[0] >> 8) & 0xff) == 0x88, "DROM UID and CRC-8 follow uid");
    asmdev.uid = 0;
    usb4_fabric_free(fab);

    /* The pre-OS CM tunnels the asm2464 like any USB4 device router */
    cfg.preos_cm = true;
    fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
    tp_state = USB4_TUNNEL_DOWN;
    CHECK(usb4_fabric_attach(fab, 1, &asmdev, NULL), "preos asm2464 attach");
    CHECK(tp_state == USB4_TUNNEL_UP && tp_dev == &asmdev,
          "preos: asm2464 tunnel up");
    CHECK(rd1(1, USB4_CS_ADAPTER, 3, 9) == 0x8c010400,
          "ADP_PCIE_CS_0 in L0 %08x", rd1(1, USB4_CS_ADAPTER, 3, 9));
    /*
     * A power-on reset while the router is recovering from a Downstream
     * Port Reset: the reset ends the recovery, the link comes back at
     * once and the pre-OS CM tunnels the router again.
     */
    wr1(HOST, USB4_CS_ADAPTER, 1, 0xa3, 0x0004000f);
    CHECK(tp_state == USB4_TUNNEL_DOWN, "preos: asm2464 down on DPR");
    advance(12);
    wr1(HOST, USB4_CS_ADAPTER, 1, 0xa3, 0x0004000e);
    advance(100);
    usb4_fabric_reset(fab);
    rx_flush_hp();
    advance(700);
    rx_flush_hp();
    CHECK(tp_state == USB4_TUNNEL_UP && tp_dev == &asmdev,
          "preos: asm2464 tunnel up after reset during DPR recovery");
    CHECK(usb4_router_enumerated(asmdev.router),
          "preos: asm2464 enumerated after reset during DPR recovery");
    usb4_fabric_free(fab);
    fab = saved;
}

/*
 * A Thunderbolt 3 device router on a USB4 host (usb4-generic profile),
 * enumerated the way the Linux software CM did on the Framework 13 with
 * the TS3 Plus (docs/CAPTURE-VS-LINUX.md ADL-38..ADL-54): power-on
 * state, plug events and link controller configuration, lane bonding,
 * the PCIe tunnel through PCIe Up adapter 6, and surprise removal.
 */
static USB4Device tb3sw = { .serial = "TB3SW01", .dialect = USB4_DIALECT_TB3,
                             .lc_captured = true };

/*
 * Acknowledge every hot plug event received since @mark (n_hpev before
 * the requests that cause them) and within ~20 ms after.
 */
static unsigned collect_hp_from(unsigned mark, HPEv *out, unsigned max)
{
    unsigned n = 0;

    for (int t = 0; t < 20; t++) {
        rx_flush_hp();
        for (unsigned i = mark; i < n_hpev; i++) {
            HPEv *e = &hpev[i % 64];

            hp_ack(e->route, e->adp, e->unplug);
            if (n < max) {
                out[n++] = *e;
            }
        }
        n_hpev = mark;
        advance(1);
    }
    return n;
}

#define collect_hp(ev, max) collect_hp_from(n_hpev, ev, max)

static bool saw_hp(const HPEv *ev, unsigned n, uint64_t route, unsigned adp,
                   bool unplug)
{
    for (unsigned i = 0; i < n; i++) {
        if (ev[i].route == route && ev[i].adp == adp &&
            ev[i].unplug == unplug) {
            return true;
        }
    }
    return false;
}

/* Capability @id in an adapter's chain (Guide 3.2.2), 0: none */
static unsigned adp_cap(uint64_t route, unsigned adp, unsigned id)
{
    unsigned ptr = rd1(route, USB4_CS_ADAPTER, adp, 1) & 0xff;

    for (int n = 0; ptr && n < 16; n++) {
        uint32_t h = rd1(route, USB4_CS_ADAPTER, adp, ptr);

        if (((h >> 8) & 0xff) == id) {
            return ptr;
        }
        ptr = h & 0xff;
    }
    return 0;
}

/* Router VSE capability @vsec as Linux switch.c tb_switch_find_vse_cap */
static unsigned tb3_vsec(uint64_t route, unsigned vsec)
{
    unsigned ptr = rd1(route, USB4_CS_ROUTER, 0, 1) & 0xff;

    for (int n = 0; ptr && n < 16; n++) {
        uint32_t h = rd1(route, USB4_CS_ROUTER, 0, ptr);
        bool lng = !(h & 0xff) && !(h >> 24);

        if (((h >> 8) & 0xff) == 5 && ((h >> 16) & 0xff) == vsec) {
            return ptr;
        }
        ptr = lng ? rd1(route, USB4_CS_ROUTER, 0, ptr + 1) & 0xffff
                  : h & 0xff;
    }
    return 0;
}

static void test_tb3_sw_model(USB4HostModel model, uint16_t rvid,
                              uint16_t rdid)
{
    USB4FabricConfig cfg = {
        .profile = USB4_PROFILE_USB4_GENERIC, .dialect = USB4_DIALECT_USB4,
        .router_vendor_id = rvid, .router_device_id = rdid,
        .num_usb4_ports = 2, .host_model = model,
    };
    static const uint32_t lc_uuid[4] = {
        0x000003c6, 0x18879000, 0x30efca23, 0x26d04222,
    };
    USB4Fabric *saved = fab;
    unsigned hlane, hport, hpd = 0, hpcie, pe, lc, n, mark;
    uint32_t v[8], data[17], cs26;
    HPEv ev[16];
    Error *err = NULL;
    USB4Router *r;

    fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
    rx_flush_hp();
    enumerate_router(HOST, 0);
    collect_hp(ev, ARRAY_SIZE(ev));
    CHECK(rd1(HOST, USB4_CS_ROUTER, 0, 0) == (rvid | (uint32_t)rdid << 16),
          "model %d host router ID %08x", model,
          rd1(HOST, USB4_CS_ROUTER, 0, 0));

    /* (i) PCIe Downstream Entry Mapping: intel-adl has no observed answer */
    memset(data, 0, sizeof(data));
    data[16] = 0x30 | (1u << 31);       /* Opcode, Operation Valid */
    CHECK(wr(HOST, USB4_CS_ROUTER, 0, 26, 1, &data[16]) == 0, "op 0x30");
    advance(2);                         /* intel-adl completes after 1 ms */
    cs26 = rd1(HOST, USB4_CS_ROUTER, 0, 26);
    CHECK(!(cs26 & (1u << 31)), "op 0x30 completed");
    CHECK(!!(cs26 & (1u << 30)) == (model == USB4_HOST_MODEL_INTEL_ADL),
          "model %d: op 0x30 not supported only on intel-adl (%08x)", model,
          cs26);

    tp_calls = 0;
    tp_state = USB4_TUNNEL_DOWN;
    CHECK(usb4_fabric_attach(fab, 1, &tb3sw, &err), "attach tb3 on usb4");
    r = tb3sw.router;
    CHECK(r && r->dialect == USB4_DIALECT_TB3 && usb4_router_tb3_sw_cm(r),
          "tb3 router under a software CM");
    n = collect_hp(ev, ARRAY_SIZE(ev));
    CHECK(saw_hp(ev, n, HOST, 1, false) && saw_hp(ev, n, HOST, 2, false),
          "host lane plug events");

    /* Host side: TBT3-Compatible Mode on the USB4 port (observed 0x3301) */
    hlane = adp_cap(HOST, 1, USB4_CAP_LANE);
    hport = adp_cap(HOST, 1, USB4_CAP_PORT);
    CHECK(hlane && hport, "host lane and port capabilities");
    v[0] = rd1(HOST, USB4_CS_ADAPTER, 1, hport + 18);
    CHECK((v[0] & (1u << 9)) && (v[0] & 0xff) == 0x01 &&
          !(v[0] & (1u << 10 | 1u << 20)) && (v[0] & (1u << 13)),
          "model %d PORT_CS_18 %08x", model, v[0]);
    if (model == USB4_HOST_MODEL_INTEL_ADL) {
        CHECK(v[0] == 0x00003301, "intel-adl PORT_CS_18 as captured %08x",
              v[0]);
        CHECK(((rd1(HOST, USB4_CS_ADAPTER, 1, 4) >> 20) & 0x3ff) == 60,
              "intel-adl: 60 buffers before bonding with a TB3 partner");
    }
    rmw(HOST, USB4_CS_ADAPTER, 1, 4, 1u << 31, 0);        /* clear Lock */

    /* Power-on state as the Framework capture shows it */
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0, 5, v) == 0, "tb3 DW0-4");
    CHECK(v[0] == 0x15d38086 && v[1] == 0x0602c005 && v[2] == 0 &&
          v[3] == 0 && v[4] == 0x0200000a,
          "power-on header %08x %08x %08x %08x %08x", v[0], v[1], v[2],
          v[3], v[4]);
    pe = tb3_vsec(DEV1, 1);
    lc = tb3_vsec(DEV1, 6);
    CHECK(pe == 0x28 && lc == 0xff, "plug events 0x%x, LC 0x%x", pe, lc);

    /* switch.c tb_switch_configure: DW1-4 */
    v[0] = 0x0612c105;
    v[1] = 1;
    v[2] = 1u << 31;
    v[3] = 0x020000ff;
    mark = n_hpev;
    CHECK(wr(DEV1, USB4_CS_ROUTER, 0, 1, 4, v) == 0, "configure");
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 1, 4, v) == 0 && v[0] == 0x0612c105 &&
          v[1] == 1 && v[2] == 0x80000000 && v[3] == 0x020000ff,
          "configured %08x %08x %08x %08x", v[0], v[1], v[2], v[3]);
    n = collect_hp_from(mark, ev, ARRAY_SIZE(ev));
    CHECK(n == 3 && saw_hp(ev, n, DEV1, 9, false) &&
          saw_hp(ev, n, DEV1, 2, false) && saw_hp(ev, n, DEV1, 10, false),
          "plug events 9, 2, 10 after configuration (%u)", n);

    /* tb_plug_events_active(sw, true) */
    v[0] = rd1(DEV1, USB4_CS_ROUTER, 0, pe + 1);
    CHECK(v[0] == 0x4e05, "plug events power-on %08x", v[0]);
    wr1(DEV1, USB4_CS_ROUTER, 0, pe + 1, v[0] & 0xffffff83);
    CHECK(rd1(DEV1, USB4_CS_ROUTER, 0, pe + 1) == 0x4e01, "plug events on");

    /* lc.c: UUID, descriptor, SX_CTRL of both port blocks */
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, lc + 3, 4, v) == 0 &&
          !memcmp(v, lc_uuid, sizeof(lc_uuid)), "link controller UUID");
    CHECK(rd1(DEV1, USB4_CS_ROUTER, 0, lc + 2) == 0x01001402, "LC desc");
    CHECK(rd1(DEV1, USB4_CS_ROUTER, 0, 0x1a9) == 0x160 &&
          rd1(DEV1, USB4_CS_ROUTER, 0, 0x2a9) == 0x160, "SX_CTRL power-on");
    CHECK(rd1(DEV1, USB4_CS_ROUTER, 0, 0x23d) == 0x02c00010,
          "port 3 LC CS_42: no USB plugged (ADL-52)");
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0x1ed, 1, v) == (0x100 | USB4_ERR_ADDR),
          "gap 0x1ed not accessible");
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0x1e8, 8, v) ==
          (0x100 | USB4_ERR_ADDR), "read across the gap fails");
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0x2ed, 1, v) == (0x100 | USB4_ERR_ADDR),
          "0x2ed not accessible");

    /* Adapters before bonding */
    CHECK(rd1(DEV1, USB4_CS_ADAPTER, 1, 0x37) == 0x0814001c &&
          rd1(DEV1, USB4_CS_ADAPTER, 1, 4) == 0x03c00000 &&
          rd1(DEV1, USB4_CS_ADAPTER, 2, 4) == 0x03c00000 &&
          (rd1(DEV1, USB4_CS_ADAPTER, 1, 3) & 0xff) == 0x3c,
          "single lanes %08x", rd1(DEV1, USB4_CS_ADAPTER, 1, 0x37));
    CHECK(rd1(DEV1, USB4_CS_ADAPTER, 6, 0x39) == 0x012e0400,
          "PCIe Up at power-on %08x", rd1(DEV1, USB4_CS_ADAPTER, 6, 0x39));
    CHECK(rd1(DEV1, USB4_CS_ADAPTER, 6, 2) == 0x01100102, "PCIe Up type");

    /* switch.c tb_switch_lane_bonding_enable (ADL-44, ADL-46) */
    rmw(DEV1, USB4_CS_ADAPTER, 1, 0x37, 0, 0x30);
    rmw(DEV1, USB4_CS_ADAPTER, 2, 0x37, 0, 0x30);
    CHECK(rd1(DEV1, USB4_CS_ADAPTER, 1, 0x37) == 0x0814003c, "target x2");
    rmw(HOST, USB4_CS_ADAPTER, 1, hlane + 1, 0, 3u << 4);
    rmw(HOST, USB4_CS_ADAPTER, 2, adp_cap(HOST, 2, USB4_CAP_LANE) + 1, 0,
        3u << 4);
    mark = n_hpev;
    rmw(HOST, USB4_CS_ADAPTER, 1, hlane + 1, 0, 1u << 15);
    n = collect_hp_from(mark, ev, ARRAY_SIZE(ev));
    CHECK(saw_hp(ev, n, HOST, 2, true) && saw_hp(ev, n, DEV1, 2, true),
          "lane 1 unplug on both ends after bonding (%u events)", n);
    CHECK(((rd1(HOST, USB4_CS_ADAPTER, 1, hlane + 1) >> 20) & 0x3f) == 2,
          "host x2");
    CHECK(rd1(DEV1, USB4_CS_ADAPTER, 1, 0x37) == 0x0824003c &&
          rd1(DEV1, USB4_CS_ADAPTER, 1, 4) == 0x07800000 &&
          rd1(DEV1, USB4_CS_ADAPTER, 2, 4) == 0 &&
          (rd1(DEV1, USB4_CS_ADAPTER, 1, 3) & 0xff) == 0x78, "bonded lanes");
    if (model == USB4_HOST_MODEL_INTEL_ADL) {
        CHECK(((rd1(HOST, USB4_CS_ADAPTER, 1, 4) >> 20) & 0x3ff) == 120,
              "intel-adl: 120 buffers once bonded");
    }

    /* tb_switch_configure_link: SX_CTRL L1C | UPSTREAM (ADL-43) */
    rmw(DEV1, USB4_CS_ROUTER, 0, 0x1a9, 0, (1u << 16) | (1u << 30));
    CHECK(rd1(DEV1, USB4_CS_ROUTER, 0, 0x1a9) == 0x40010160,
          "SX_CTRL configured");
    rmw(HOST, USB4_CS_ADAPTER, 1, hport + 19, 0, 1u << 2);    /* PC */

    /* PCIe tunnel (ADL-50, ADL-51) */
    for (unsigned a = 1; a <= r->fabric->hr->max_adapter && !hpd; a++) {
        if (rd(HOST, USB4_CS_ADAPTER, a, 2, 1, v) == 0 &&
            (v[0] & 0xffffff) == 0x100101) {
            hpd = a;
        }
    }
    hpcie = hpd ? adp_cap(HOST, hpd, USB4_CAP_PROTO) : 0;
    CHECK(hpd && hpcie, "host PCIe Down adapter %u cap 0x%x", hpd, hpcie);
    program_path(HOST, hpd, 8, 1, 8, 0, false);
    program_path(DEV1, 1, 8, 6, 8, 32, true);
    program_path(DEV1, 6, 8, 1, 8, 0, false);
    program_path(HOST, 1, 8, hpd, 8, 64, true);
    rmw(DEV1, USB4_CS_ADAPTER, 6, 0x39, 0, 1u << 31);
    CHECK(tp_state == USB4_TUNNEL_DOWN, "down with one Path Enable");
    rmw(HOST, USB4_CS_ADAPTER, hpd, hpcie, 0, 1u << 31);
    CHECK(tp_state == USB4_TUNNEL_UP && tp_dev == &tb3sw,
          "model %d: PCIe tunnel to the TB3 router", model);
    CHECK(rd1(DEV1, USB4_CS_ADAPTER, 6, 0x39) == 0xc6210400,
          "PCIe Up with the tunnel up");
    rmw(HOST, USB4_CS_ADAPTER, hpd, hpcie, 1u << 31, 0);
    CHECK(tp_state == USB4_TUNNEL_DOWN &&
          tp_reason == USB4_TUNNEL_REASON_ADMIN_DOWN, "admin down");
    CHECK(rd1(DEV1, USB4_CS_ADAPTER, 6, 0x39) == 0x81260400 &&
          rd1(DEV1, USB4_CS_ADAPTER, 7, 0x39) == 0x01260400,
          "PCIe adapters out of reset once trained (%08x)",
          rd1(DEV1, USB4_CS_ADAPTER, 6, 0x39));
    rmw(HOST, USB4_CS_ADAPTER, hpd, hpcie, 0, 1u << 31);
    CHECK(tp_state == USB4_TUNNEL_UP, "up again");

    /* Unplug (ADL-54) */
    usb4_fabric_detach(fab, 1);
    CHECK(tp_state == USB4_TUNNEL_DOWN &&
          tp_reason == USB4_TUNNEL_REASON_SURPRISE, "surprise removal");
    collect_hp(ev, ARRAY_SIZE(ev));
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0, 1, v) == (0x100 | USB4_ERR_CONN),
          "gone");

    /* A second session starts from power-on again, own uid */
    tb3sw.uid = 0x1122334455667788ULL;
    CHECK(usb4_fabric_attach(fab, 1, &tb3sw, &err), "re-attach");
    collect_hp(ev, ARRAY_SIZE(ev));
    rmw(HOST, USB4_CS_ADAPTER, 1, 4, 1u << 31, 0);
    CHECK(rd1(DEV1, USB4_CS_ROUTER, 0, 1) == 0x0602c005 &&
          rd1(DEV1, USB4_CS_ROUTER, 0, 0x1a9) == 0x160 &&
          rd1(DEV1, USB4_CS_ROUTER, 0, 0x29) == 0x4e05, "power-on again");
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, lc + 3, 4, v) == 0 &&
          v[0] == 0x55667788 && v[1] == 0x11223344 && v[2] == lc_uuid[2],
          "uid replaces LC UUID dwords 0-1");
    usb4_fabric_detach(fab, 1);
    tb3sw.uid = 0;
    rx_flush_hp();
    usb4_fabric_free(fab);
    fab = saved;
}

/* Bond host port 1 with the TB3 router at DEV1 (switch.c lane bonding) */
static void tb3_bond(void)
{
    rmw(DEV1, USB4_CS_ADAPTER, 1, 0x37, 0, 0x30);
    rmw(DEV1, USB4_CS_ADAPTER, 2, 0x37, 0, 0x30);
    rmw(HOST, USB4_CS_ADAPTER, 1, USB4_ADP_CAP_LANE + 1, 0, 3u << 4);
    rmw(HOST, USB4_CS_ADAPTER, 2, USB4_ADP_CAP_LANE + 1, 0, 3u << 4);
    rmw(HOST, USB4_CS_ADAPTER, 1, USB4_ADP_CAP_LANE + 1, 0, 1u << 15);
}

/*
 * Attach @d at port 1, unlock, write Plug Events + 1 = @pe, then
 * configure it; returns the hot plug events seen in @ev.
 */
static unsigned tb3_configure_with_pe(USB4Device *d, uint32_t pe, HPEv *ev,
                                      unsigned max)
{
    uint32_t v[4] = { 0x0612c105, 1, 1u << 31, 0x020000ff };
    unsigned mark;

    CHECK(usb4_fabric_attach(fab, 1, d, NULL), "attach");
    collect_hp(ev, max);
    rmw(HOST, USB4_CS_ADAPTER, 1, 4, 1u << 31, 0);
    wr1(DEV1, USB4_CS_ROUTER, 0, 0x29, pe);
    mark = n_hpev;
    CHECK(wr(DEV1, USB4_CS_ROUTER, 0, 1, 4, v) == 0, "configure");
    return collect_hp_from(mark, ev, max);
}

/*
 * Plug Events dword 1 disables (Linux tb_regs.h TB_PLUG_EVENTS_*): bit 3
 * lane adapter events, bit 4 DP OUT events; clearing them enables again.
 * And the link controller UUID: derived per device by default, the
 * captured one with lc-uuid=captured.
 */
static USB4Device tb3a = { .serial = "TB3A", .dialect = USB4_DIALECT_TB3 };
static USB4Device tb3b = { .serial = "TB3B", .dialect = USB4_DIALECT_TB3 };

static void test_tb3_sw_events_uuid(void)
{
    USB4FabricConfig cfg = {
        .profile = USB4_PROFILE_USB4_GENERIC, .dialect = USB4_DIALECT_USB4,
        .router_vendor_id = 0x1234, .router_device_id = 0x5678,
        .num_usb4_ports = 2,
    };
    USB4Fabric *saved = fab;
    uint32_t ua[4], ub[4], ua2[4];
    HPEv ev[16];
    unsigned n, mark;

    fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
    rx_flush_hp();
    enumerate_router(HOST, 0);
    collect_hp(ev, ARRAY_SIZE(ev));

    /* Lane and DP OUT events disabled: nothing from the TB3 router */
    n = tb3_configure_with_pe(&tb3a, 0x4e19, ev, ARRAY_SIZE(ev));
    CHECK(n == 0, "lane and DP OUT events disabled: %u events", n);
    mark = n_hpev;
    tb3_bond();
    n = collect_hp_from(mark, ev, ARRAY_SIZE(ev));
    CHECK(saw_hp(ev, n, HOST, 2, true) && !saw_hp(ev, n, DEV1, 2, true),
          "bonding: host lane 1 unplug only (%u events)", n);
    usb4_fabric_detach(fab, 1);
    collect_hp(ev, ARRAY_SIZE(ev));

    /* DP OUT only disabled: lane 1 plug comes, 9 and 10 do not */
    n = tb3_configure_with_pe(&tb3a, 0x4e15, ev, ARRAY_SIZE(ev));
    CHECK(n == 1 && saw_hp(ev, n, DEV1, 2, false),
          "DP OUT events disabled: %u events", n);
    usb4_fabric_detach(fab, 1);
    collect_hp(ev, ARRAY_SIZE(ev));

    /* Lane events disabled at configuration, enabled again before bonding */
    n = tb3_configure_with_pe(&tb3a, 0x4e0d, ev, ARRAY_SIZE(ev));
    CHECK(n == 2 && saw_hp(ev, n, DEV1, 9, false) &&
          saw_hp(ev, n, DEV1, 10, false) && !saw_hp(ev, n, DEV1, 2, false),
          "lane events disabled: %u events", n);
    wr1(DEV1, USB4_CS_ROUTER, 0, 0x29, 0x4e01);
    mark = n_hpev;
    tb3_bond();
    n = collect_hp_from(mark, ev, ARRAY_SIZE(ev));
    CHECK(saw_hp(ev, n, DEV1, 2, true),
          "lane events enabled again: lane 1 unplug after bonding");

    /* Link controller UUIDs of two default docks: distinct, stable */
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0x102, 4, ua) == 0, "UUID a");
    CHECK(usb4_fabric_attach(fab, 2, &tb3b, NULL), "attach b");
    collect_hp(ev, ARRAY_SIZE(ev));
    rmw(HOST, USB4_CS_ADAPTER, 3, 4, 1u << 31, 0);
    CHECK(rd(3, USB4_CS_ROUTER, 0, 0x102, 4, ub) == 0, "UUID b");
    CHECK(memcmp(ua, ub, sizeof(ua)), "two docks, two link controller UUIDs");
    CHECK(ua[0] != 0x000003c6 && ub[0] != 0x000003c6 &&
          ua[0] != (uint32_t)((USB4Router *)tb3a.router)->uuid,
          "derived, neither captured nor the DROM UID");
    usb4_fabric_detach(fab, 1);
    collect_hp(ev, ARRAY_SIZE(ev));
    CHECK(usb4_fabric_attach(fab, 1, &tb3a, NULL), "re-attach a");
    collect_hp(ev, ARRAY_SIZE(ev));
    rmw(HOST, USB4_CS_ADAPTER, 1, 4, 1u << 31, 0);
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0x102, 4, ua2) == 0 &&
          !memcmp(ua, ua2, sizeof(ua)), "stable across a re-plug");
    usb4_fabric_detach(fab, 1);
    collect_hp(ev, ARRAY_SIZE(ev));
    tb3a.lc_captured = true;
    CHECK(usb4_fabric_attach(fab, 1, &tb3a, NULL), "attach a captured");
    collect_hp(ev, ARRAY_SIZE(ev));
    rmw(HOST, USB4_CS_ADAPTER, 1, 4, 1u << 31, 0);
    CHECK(rd(DEV1, USB4_CS_ROUTER, 0, 0x102, 4, ua2) == 0 &&
          ua2[0] == 0x000003c6 && ua2[1] == 0x18879000 &&
          ua2[2] == 0x30efca23 && ua2[3] == 0x26d04222,
          "lc-uuid=captured");
    tb3a.lc_captured = false;
    usb4_fabric_detach(fab, 1);
    usb4_fabric_detach(fab, 2);
    rx_flush_hp();
    usb4_fabric_free(fab);
    fab = saved;
}

static void test_tb3_sw(void)
{
    test_tb3_sw_model(USB4_HOST_MODEL_MINIMAL, 0x1234, 0x5678);
    test_tb3_sw_model(USB4_HOST_MODEL_INTEL_ADL, 0x8087, 0x463e);
    test_tb3_sw_model(USB4_HOST_MODEL_AMD, 0x0438, 0x0208);
    test_tb3_sw_events_uuid();
}

static void test_link_budget(void)
{
    USB4Port p = { .single_lane = true, .gen2_only = true };
    int64_t start = usb4_clock_ns();

    CHECK(usb4_link_reserve(&p, true, 1250) == start + 1000,
          "10 Gb/s upstream");
    CHECK(usb4_link_reserve(&p, true, 1250) == start + 2000,
          "second endpoint shares the upstream clock");
    p.display_mbps = 3564;
    CHECK(usb4_link_reserve(&p, false, 6436) == start + 8000,
          "display reservation on independent downstream clock");
    p.bonded = true;
    p.single_lane = p.gen2_only = false;
    CHECK(usb4_link_reserve(&p, true, 5000) == start + 3000,
          "40 Gb/s after retraining");
}

int main(int argc, char **argv)
{
    USB4FabricConfig cfg = {
        .profile = USB4_PROFILE_USB4_GENERIC, .dialect = USB4_DIALECT_USB4,
        .router_vendor_id = 0x1234, .router_device_id = 0x5678,
        .num_usb4_ports = 2,
    };

    usb4_test_trace = getenv("USB4_TRACE") != NULL;
    test_link_budget();
    test_crc();
    test_evaluator();
    test_drom_long_names();
    fab = usb4_fabric_new((USB4Host *)&fake_host, &cfg);
    test_host_router();
    test_device();
    test_boot_attached();
    test_chain();
    usb4_fabric_free(fab);
    test_tb3();
    test_tb3_sw();
    test_preos();
    test_adl_sideband();
    test_asm4242();
    test_asm2464();

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
#endif /* FABRIC_TEST_NO_MAIN */
