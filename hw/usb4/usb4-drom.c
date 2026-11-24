/*
 * USB4 DROM image builder
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project from the USB4 DROM
 * Specification (November 2025), sections 5 and 7 and Appendix A.
 */
#include "qemu/osdep.h"
#include "usb4-fabric-int.h"

/* DROM spec Appendix A.1: x^8 + x^2 + x + 1, init FFh (TBT3 UUID CRC). */
uint8_t usb4_drom_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xff;

    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : crc << 1;
        }
    }
    return crc;
}

/*
 * DROM spec Table 5-1 and Appendix A.2: the CRC32 is the Castagnoli
 * CRC (same as control packets) over the bytes starting at Version.
 */
uint32_t usb4_drom_crc32(const uint8_t *data, size_t len)
{
    return usb4_crc32c(data, len);
}

/*
 * Worst case of one ASCII entry: 2-byte header + 251 bytes of name with
 * its terminator (the entry Length field is one byte, DROM Table 7-2).
 */
#define DROM_ASCII_MAX  253
/*
 * Scratch size for either builder: header (16 or 22 bytes), the fixed
 * entries (generic 18 bytes, tb3 at most sizeof(tb3_dev_entries)) and
 * two maximal ASCII entries. Names are guest-independent properties but
 * can be arbitrarily long, so the bound is static, not the 512 bytes a
 * typical DROM needs.
 */
#define DROM_BUF_MAX    (22 + 64 + 2 * DROM_ASCII_MAX)

static size_t put_ascii(uint8_t *p, unsigned type, const char *s)
{
    size_t n = strlen(s) + 1;   /* null terminated, DROM Table 7-2 */

    if (n > 251) {
        n = 251;
    }
    p[0] = n + 2;
    p[1] = type & 0x3f;         /* AE = 0: generic entry */
    memcpy(p + 2, s, n - 1);
    p[n + 1] = 0;
    return n + 2;
}

/*
 * Generic entries start after the header: 16 bytes in a version 3 DROM
 * (Table 5-1), 22 in a TBT3-compatible header (version 1, the
 * ASM2464's captured DROM and docs/ICM-PROTOCOL.md 5.3). An entry is
 * Length (including the 2-byte header), then AE in bit 7 (0: generic)
 * and the type in bits 5:0 (Table 7-1).
 */
const uint8_t *usb4_drom_entry(USB4Router *r, unsigned type, unsigned *len)
{
    size_t end, pos;

    if (!r->drom || r->drom_len < 16) {
        return NULL;
    }
    end = MIN(r->drom_len, 13 + ((r->drom[14] | (r->drom[15] << 8)) & 0xfff));
    pos = r->drom[13] >= 3 ? 16 : 22;
    while (pos + 2 <= end) {
        unsigned n = r->drom[pos];

        if (n < 2 || pos + n > end) {
            break;
        }
        if (!(r->drom[pos + 1] & 0x80) && (r->drom[pos + 1] & 0x3f) == type) {
            *len = n - 2;
            return r->drom + pos + 2;
        }
        pos += n;
    }
    return NULL;
}

bool usb4_drom_ids(USB4Router *r, uint16_t *vendor, uint16_t *model)
{
    const uint8_t *pd;
    unsigned len;

    if (r->drom && r->drom_len >= 22 && r->drom[13] < 3) {
        *vendor = r->drom[16] | (r->drom[17] << 8);
        *model = r->drom[18] | (r->drom[19] << 8);
        return true;
    }
    /* Product Descriptor, Table 7-5: idVendor, idProduct after bcdUSB */
    pd = usb4_drom_entry(r, 0x9, &len);
    if (!pd || len < 6) {
        return false;
    }
    *vendor = pd[2] | (pd[3] << 8);
    *model = pd[4] | (pd[5] << 8);
    return true;
}

/*
 * Build a USB4 DROM (version 3) with the mandatory generic entries
 * (DROM spec 7.1): ASCII vendor and model name, TMU Minimum Requested
 * Mode (Off: PCIe-only product without PTM) and Product Descriptor.
 */
void usb4_drom_build(USB4Router *r)
{
    uint8_t buf[DROM_BUF_MAX];
    size_t pos = 13;            /* Version field offset, Table 5-1 */
    uint32_t crc;

    memset(buf, 0, sizeof(buf));
    buf[pos++] = 3;             /* Version */
    pos += 2;                   /* Length, filled below */

    pos += put_ascii(buf + pos, 0x1, r->vendor_name);
    pos += put_ascii(buf + pos, 0x2, r->model_name);

    /* TMU Minimum Requested Mode, Table 7-4: Mode Off. */
    buf[pos++] = 3;
    buf[pos++] = 0x8;
    buf[pos++] = 0x00;

    /* Product Descriptor, Table 7-5 (15 bytes, multi-byte fields LE). */
    buf[pos++] = 15;
    buf[pos++] = 0x9;
    buf[pos++] = 0x00;          /* bcdUSBSpec 0x0400: USB4 Version 1.0 */
    buf[pos++] = 0x04;
    buf[pos++] = r->vendor_id & 0xff;
    buf[pos++] = r->vendor_id >> 8;
    buf[pos++] = r->product_id & 0xff;
    buf[pos++] = r->product_id >> 8;
    buf[pos++] = 0x00;          /* bcdProductFWRevision 1.00 */
    buf[pos++] = 0x01;
    pos += 4;                   /* TID 0: not certified */
    buf[pos++] = 1;             /* productHWRevision */
    assert(pos <= sizeof(buf));

    buf[14] = (pos - 13) & 0xff;
    buf[15] = ((pos - 13) >> 8) & 0x0f;
    crc = usb4_drom_crc32(buf + 13, pos - 13);
    buf[9] = crc;
    buf[10] = crc >> 8;
    buf[11] = crc >> 16;
    buf[12] = crc >> 24;

    g_free(r->drom);
    r->drom = g_malloc(pos);
    memcpy(r->drom, buf, pos);
    r->drom_len = pos;
}

/*
 * Thunderbolt 3 DROM (docs/ICM-PROTOCOL.md 5.3, 5.4, R19), laid out as
 * the captured DROMs (tests/captures/p14s-gen1, snap-6 debugfs drom
 * files): CRC-8 over the UID, 8-byte UID, CRC-32C over the bytes from
 * Version on, Version 1, data length, DROM vendor and model IDs,
 * hardware and NVM revision, then one entry per adapter and the ASCII
 * vendor and model name entries. The adapter entries are the captured
 * bytes of the matching adapter layout (usb4-router-tb3.c): host router
 * as the P14s Alpine Ridge, device router as the TS3 Plus dock.
 */
static const uint8_t tb3_host_entries[] = {
    0x08, 0x81, 0x80, 0x02, 0x80, 0x00, 0x00, 0x00,     /* lane 1 */
    0x08, 0x82, 0x80, 0x02, 0x80, 0x00, 0x00, 0x00,     /* lane 2 */
    0x02, 0x83,                                         /* NHI 3 */
    0x0b, 0x84, 0x20, 0x01, 0x00, 0x3c, 0x00, 0x00,     /* PCIe down 4 */
    0x00, 0x00, 0x00,
    0x05, 0x85, 0x50, 0x00, 0x00,                       /* DP in 5 */
};

QEMU_BUILD_BUG_ON(sizeof(tb3_host_entries) > 64);

/*
 * Titan Ridge host router (docs/ICM-TITAN-RIDGE.md 4): not captured.
 * Entries follow the layout of usb4-router-tb3.c in the format of the
 * captured entries above (lane pairs as on the dock); a port-B adapter
 * of a 2C controller is listed as disabled. Linux reads only the UID of
 * a host DROM when no DMA port exists, so these bytes are inferred and
 * unchecked.
 */
static const uint8_t tb3_tr_host_entries[] = {
    0x08, 0x81, 0x80, 0x02, 0x80, 0x00, 0x00, 0x00,     /* lane 1 */
    0x08, 0x82, 0x90, 0x01, 0x80, 0x00, 0x00, 0x00,     /* lane 2 */
    0x08, 0x83, 0x80, 0x04, 0x80, 0x01, 0x00, 0x00,     /* lane 3 */
    0x08, 0x84, 0x90, 0x03, 0x80, 0x01, 0x00, 0x00,     /* lane 4 */
    0x02, 0x85,                                         /* NHI 5 */
    0x02, 0xc6,                                         /* 6 disabled */
    0x02, 0xc7,                                         /* 7 disabled */
    0x03, 0x88, 0x80,                                   /* PCIe down 8 */
    0x03, 0x89, 0x80,                                   /* PCIe down 9 */
    0x05, 0x8a, 0x50, 0x00, 0x00,                       /* DP in 10 */
    0x05, 0x8b, 0x50, 0x00, 0x00,                       /* DP in 11 */
};

QEMU_BUILD_BUG_ON(sizeof(tb3_tr_host_entries) > 64);

/* Byte offsets of the port-B entries, disabled on a 2C controller. */
static const uint8_t tb3_tr_host_port_b[] = { 17, 25, 42, 50 };

static const uint8_t tb3_dev_entries[] = {
    0x08, 0x81, 0x80, 0x02, 0x80, 0x00, 0x00, 0x00,     /* lane 1 */
    0x08, 0x82, 0x90, 0x01, 0x80, 0x00, 0x00, 0x00,     /* lane 2 */
    0x08, 0x83, 0x80, 0x04, 0x80, 0x01, 0x00, 0x00,     /* lane 3 */
    0x08, 0x84, 0x90, 0x03, 0x80, 0x01, 0x00, 0x00,     /* lane 4 */
    0x02, 0xc5,                                         /* 5 disabled */
    0x0b, 0x86, 0x20, 0x01, 0x00, 0x8a, 0x00, 0x00,     /* PCIe up 6 */
    0x00, 0x00, 0x00,
    0x03, 0x87, 0x80,                                   /* PCIe down 7 */
    0x05, 0x88, 0x50, 0x40, 0x00,                       /* DP out 8 */
    0x02, 0xc9,                                         /* 9 disabled */
    0x02, 0xca,                                         /* 10 disabled */
    0x05, 0x8b, 0x50, 0x40, 0x00,                       /* DP out 11 */
};

QEMU_BUILD_BUG_ON(sizeof(tb3_dev_entries) > 64);

void usb4_drom_build_tb3(USB4Router *r)
{
    uint8_t buf[DROM_BUF_MAX];
    size_t pos = 0;
    uint32_t crc;
    USB4Tb3Host host = r->fabric ? r->fabric->cfg.tb3_host
                                 : USB4_TB3_HOST_AR_LP;
    const uint8_t *ent = r->is_host ? tb3_host_entries : tb3_dev_entries;
    size_t nent = r->is_host ? sizeof(tb3_host_entries)
                             : sizeof(tb3_dev_entries);
    uint8_t tr[sizeof(tb3_tr_host_entries)];

    if (r->is_host && host != USB4_TB3_HOST_AR_LP) {
        memcpy(tr, tb3_tr_host_entries, sizeof(tr));
        for (unsigned i = 0; host == USB4_TB3_HOST_TR_2C &&
                             i < ARRAY_SIZE(tb3_tr_host_port_b); i++) {
            tr[tb3_tr_host_port_b[i]] |= 0x40;  /* port disabled */
        }
        ent = tr;
        nent = sizeof(tr);
    }

    memset(buf, 0, sizeof(buf));
    for (unsigned i = 0; i < 8; i++) {
        buf[1 + i] = r->uuid >> (8 * i);        /* UID, little-endian */
    }
    buf[0] = usb4_drom_crc8(buf + 1, 8);
    pos = 13;
    buf[pos++] = 1;                             /* Version */
    pos += 2;                                   /* Length, below */
    buf[pos++] = r->drom_vendor_id & 0xff;
    buf[pos++] = r->drom_vendor_id >> 8;
    buf[pos++] = r->drom_model_id & 0xff;
    buf[pos++] = r->drom_model_id >> 8;
    buf[pos++] = 1;                             /* hardware revision */
    buf[pos++] = 1;                             /* NVM revision */
    memcpy(buf + pos, ent, nent);
    pos += nent;
    pos += put_ascii(buf + pos, 0x1, r->vendor_name ? r->vendor_name : "");
    pos += put_ascii(buf + pos, 0x2, r->model_name ? r->model_name : "");
    assert(pos <= sizeof(buf));

    buf[14] = (pos - 13) & 0xff;
    buf[15] = ((pos - 13) >> 8) & 0xff;
    crc = usb4_drom_crc32(buf + 13, pos - 13);
    buf[9] = crc;
    buf[10] = crc >> 8;
    buf[11] = crc >> 16;
    buf[12] = crc >> 24;

    g_free(r->drom);
    r->drom = g_malloc(pos);
    memcpy(r->drom, buf, pos);
    r->drom_len = pos;
}
