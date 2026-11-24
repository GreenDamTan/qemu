/*
 * USB4 tunnel test harness: deterministic fault injection for the NVMe
 * endpoint behind a tunnel bridge (docs/HARNESS.md).
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project.
 */

#ifndef HW_USB4_HARNESS_H
#define HW_USB4_HARNESS_H

#include "usb4-tunnel-slot.h"

/* Registers the x-* harness properties on a tunnel target class. */
void usb4_harness_class_init(ObjectClass *klass);
/*
 * From the slot's realize, once it succeeded: the harness takes part in
 * debug-port stages from now on.
 */
void usb4_harness_realize(USB4TunnelSlot *ts);
/* Install the harness hook on the slot's (new) NVMe controller. */
void usb4_harness_attach(USB4TunnelSlot *ts, PCIDevice *nvme);
/* The slot's endpoint was removed. */
void usb4_harness_endpoint_gone(USB4TunnelSlot *ts);
/*
 * From the slot's unrealize and again from the bridge's instance
 * finalize (properties may have created a harness on a bridge that was
 * never realized); idempotent.
 */
void usb4_harness_free(USB4TunnelSlot *ts);
/*
 * A stage code written to the debug port (usb4-debug-port): fires the
 * "at=stage" rules of every slot synchronously, before returning.
 */
void usb4_harness_stage(uint32_t code, uint32_t arg);
/*
 * Deferred harness work (a reopen that releases held commands, the end of
 * a deferred disable) for the slot's bottom half, which runs it with the
 * lifecycle serialization held: it drains the endpoint's block I/O.
 */
bool usb4_harness_has_work(USB4TunnelSlot *ts);
void usb4_harness_bh_work(USB4TunnelSlot *ts);

#endif
