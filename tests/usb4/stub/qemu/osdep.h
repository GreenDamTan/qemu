/*
 * Minimal stand-in for QEMU's qemu/osdep.h used by the standalone fabric
 * test. Copyright (c) 2026 usb4-emu contributors. SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef USB4_TEST_OSDEP_H
#define USB4_TEST_OSDEP_H
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>
typedef struct Error Error;
typedef struct BusState BusState;
typedef struct PCIDevice PCIDevice;
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif
#ifndef QEMU_BUILD_BUG_ON
#define QEMU_BUILD_BUG_ON(x) _Static_assert(!(x), "not expecting: " #x)
#endif
#endif
