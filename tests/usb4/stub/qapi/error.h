/* Minimal Error API for the standalone fabric test.
 * Copyright (c) 2026 usb4-emu contributors. SPDX-License-Identifier: GPL-2.0-only */
#ifndef USB4_TEST_ERROR_H
#define USB4_TEST_ERROR_H
#include <stdio.h>
#define error_setg(errp, ...) \
    do { (void)(errp); fprintf(stderr, "error: " __VA_ARGS__); \
         fputc('\n', stderr); } while (0)
#endif
