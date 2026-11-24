/*
 * USB4 control packet framing: CRC32C, sealing and decode helpers
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project from the USB4
 * Specification 2.0 section 6.4 and Appendix A.2.
 */
#include "qemu/osdep.h"
#include "usb4-fabric-int.h"
#include "trace.h"

/*
 * Spec 6.4.2.2 Table 6-1: CRC-32 with polynomial 1EDC6F41h (Castagnoli),
 * init FFFFFFFFh, reflected in and out, final XOR FFFFFFFFh. It covers
 * the Route String and Control Data dwords, each fed most significant
 * byte first, i.e. the big-endian wire image. Appendix A.2 vectors are
 * checked by tests/usb4/fabric-test.c.
 */
static uint32_t crc32c_table[256];

static void crc32c_init(void)
{
    for (unsigned i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int b = 0; b < 8; b++) {
            c = (c >> 1) ^ ((c & 1) ? 0x82F63B78u : 0);
        }
        crc32c_table[i] = c;
    }
}

uint32_t usb4_crc32c(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xffffffffu;

    if (!crc32c_table[1]) {
        crc32c_init();
    }
    for (size_t i = 0; i < len; i++) {
        crc = (crc >> 8) ^ crc32c_table[(crc ^ data[i]) & 0xff];
    }
    return crc ^ 0xffffffffu;
}

bool usb4_ctl_frame_crc_ok(const uint8_t *frame, size_t len)
{
    if (len < 8 || (len & 3)) {
        return false;
    }
    return usb4_crc32c(frame, len - 4) == usb4_get_be32(frame + len - 4);
}

size_t usb4_ctl_frame_seal(uint8_t *frame, size_t len)
{
    usb4_put_be32(frame + len, usb4_crc32c(frame, len));
    return len + 4;
}

const char *usb4_ctl_cs_name(unsigned cs)
{
    static const char *const n[] = { "path", "adapter", "router",
                                     "counters" };
    return n[cs & 3];
}

const char *usb4_ctl_pdf_name(unsigned pdf)
{
    switch (pdf) {
    case USB4_PDF_READ: return "read";
    case USB4_PDF_WRITE: return "write";
    case USB4_PDF_NOTIFY: return "notify";
    case USB4_PDF_NOTIFY_ACK: return "notify-ack";
    case USB4_PDF_HOTPLUG: return "hotplug";
    case USB4_PDF_XDOMAIN_REQ: return "xdomain-req";
    case USB4_PDF_XDOMAIN_RESP: return "xdomain-resp";
    case USB4_PDF_NOTIFY_ACK_ENH: return "notify-ack-enh";
    case USB4_PDF_ICM_EVENT: return "icm-event";
    case USB4_PDF_ICM_REQ: return "icm-req";
    case USB4_PDF_ICM_RESP: return "icm-resp";
    default: return "unknown";
    }
}

const char *usb4_ctl_event_name(unsigned ev)
{
    switch (ev) {
    case USB4_ERR_CONN: return "ERR_CONN";
    case USB4_ERR_LINK: return "ERR_LINK";
    case USB4_ERR_ADDR: return "ERR_ADDR";
    case USB4_ERR_ADP: return "ERR_ADP";
    case USB4_HP_ACK: return "HP_ACK";
    case USB4_ERR_ENUM: return "ERR_ENUM";
    case USB4_ERR_NUA: return "ERR_NUA";
    case USB4_ERR_LEN: return "ERR_LEN";
    case USB4_ERR_HEC: return "ERR_HEC";
    case USB4_ERR_FC: return "ERR_FC";
    case USB4_ERR_PLUG: return "ERR_PLUG";
    case USB4_ERR_LOCK: return "ERR_LOCK";
    case USB4_EV_DP_BW: return "DP_BW";
    case USB4_EV_ROP_CMPLT: return "ROP_CMPLT";
    case USB4_EV_POP_CMPLT: return "POP_CMPLT";
    default: return "?";
    }
}

void usb4_ctl_hexdump(char *buf, size_t bufsz, const uint32_t *dw, unsigned n)
{
    size_t pos = 0;

    buf[0] = 0;
    for (unsigned i = 0; i < n && pos + 10 < bufsz; i++) {
        pos += snprintf(buf + pos, bufsz - pos, "%s%08x", i ? " " : "",
                        dw[i]);
    }
}

void usb4_ctl_send(USB4Host *h, uint8_t pdf, const uint32_t *dw,
                   unsigned ndw)
{
    uint8_t frame[USB4_CTL_MAX_FRAME];
    char hex[USB4_CTL_MAX_FRAME / 4 * 9 + 1];
    size_t len;

    assert(ndw * 4 + 4 <= sizeof(frame));
    for (unsigned i = 0; i < ndw; i++) {
        usb4_put_be32(frame + 4 * i, dw[i]);
    }
    len = usb4_ctl_frame_seal(frame, ndw * 4);
    usb4_ctl_hexdump(hex, sizeof(hex), dw, ndw);
    trace_usb4_ctl_rx(usb4_ctl_pdf_name(pdf), pdf,
                      ((uint64_t)dw[0] << 32) | dw[1], (unsigned)len, hex);
    if (h) {
        usb4_host_rx_frame(h, pdf, frame, len);
    }
}
