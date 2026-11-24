/* Minimal byte access helpers for the standalone fabric test (usb4-icm.c).
 * Copyright (c) 2026 usb4-emu contributors. SPDX-License-Identifier: GPL-2.0-only */
#ifndef USB4_TEST_BSWAP_H
#define USB4_TEST_BSWAP_H
static inline uint32_t ldl_be_p(const void *ptr)
{
    const uint8_t *p = ptr;

    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static inline uint32_t ldl_le_p(const void *ptr)
{
    const uint8_t *p = ptr;

    return (uint32_t)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0];
}

static inline void stl_le_p(void *ptr, uint32_t v)
{
    uint8_t *p = ptr;

    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static inline void stw_le_p(void *ptr, uint16_t v)
{
    uint8_t *p = ptr;

    p[0] = v;
    p[1] = v >> 8;
}
#endif
