/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_CORE_HARDWARE_EVENTS_H
#define HW_CORE_HARDWARE_EVENTS_H

void hardware_events_enable(void);
bool hardware_events_active(void);
void hardware_sample(const char *id, const char *kind, uint32_t index,
                     int64_t previous, int64_t value, const char *source);
#endif
