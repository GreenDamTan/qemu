/* Minimal QemuUUID for the standalone fabric test.
 * Copyright (c) 2026 usb4-emu contributors. SPDX-License-Identifier: GPL-2.0-only */
#ifndef USB4_TEST_UUID_H
#define USB4_TEST_UUID_H
typedef struct {
    union {
        unsigned char data[16];
    };
} QemuUUID;

/* The canonical 36-character form only (usb4-icm.c boot-acl) */
static inline int qemu_uuid_parse(const char *str, QemuUUID *uuid)
{
    unsigned k = 0;

    for (unsigned i = 0; str[i] && k < 32; i++) {
        char c = str[i];
        int v = c >= '0' && c <= '9' ? c - '0' :
                c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;

        if (c == '-' && (i == 8 || i == 13 || i == 18 || i == 23)) {
            continue;
        }
        if (v < 0) {
            return -1;
        }
        uuid->data[k / 2] = (k & 1) ? (uuid->data[k / 2] | v) : v << 4;
        k++;
    }
    return k == 32 && strlen(str) == 36 ? 0 : -1;
}
#endif
