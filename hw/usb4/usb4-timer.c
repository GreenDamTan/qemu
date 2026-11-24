/*
 * USB4 fabric timer and clock glue for QEMU
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. The fabric core only
 * sees the small USB4Timer interface from usb4-fabric-int.h so that the
 * standalone test harness can replace this file with a fake clock.
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "usb4-fabric-int.h"

struct USB4Timer {
    QEMUTimer *t;
};

USB4Timer *usb4_timer_new(USB4TimerCB *cb, void *opaque)
{
    USB4Timer *t = g_new0(USB4Timer, 1);

    t->t = timer_new_ms(QEMU_CLOCK_VIRTUAL, cb, opaque);
    return t;
}

void usb4_timer_mod_ms(USB4Timer *t, int64_t ms_from_now)
{
    timer_mod(t->t, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ms_from_now);
}

void usb4_timer_del(USB4Timer *t)
{
    timer_del(t->t);
}

void usb4_timer_free(USB4Timer *t)
{
    if (t) {
        timer_free(t->t);
        g_free(t);
    }
}

int64_t usb4_clock_ns(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}
