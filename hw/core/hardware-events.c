/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/util.h"
#include "qapi/qapi-commands-misc.h"
#include "qemu/timer.h"
#include "system/reset.h"
#include "hw/core/hardware-events.h"

/*
 * All writers run under the BQL. The history belongs to this process,
 * not the guest's migration or reset state.
 */
#define HISTORY_SIZE 4096
static HardwareSample *samples;
static uint64_t sequence;

bool hardware_events_active(void)
{
    return samples != NULL;
}

void hardware_sample(const char *id, const char *kind, uint32_t index,
                     int64_t previous, int64_t value, const char *source)
{
    HardwareSample *s;

    if (!samples || !id) {
        return;
    }
    s = &samples[sequence % HISTORY_SIZE];
    g_free(s->device);
    g_free(s->kind);
    g_free(s->source);
    s->seq = ++sequence;
    s->time = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    s->device = g_strdup(id);
    s->kind = g_strdup(kind);
    s->index = index;
    s->previous = previous;
    s->value = value;
    s->source = g_strdup(source);
}

static void record_reset(void *opaque)
{
    hardware_sample("machine", "reset", 0, 0, 0, "system");
}

void hardware_events_enable(void)
{
    if (!samples) {
        samples = g_new0(HardwareSample, HISTORY_SIZE);
        qemu_register_reset(record_reset, NULL);
    }
}

HardwarePage *qmp_query_hardware_events(uint64_t after, uint32_t limit,
                                        const char *device, const char *kind,
                                        Error **errp)
{
    HardwarePage *page;
    HardwareSampleList **tail;

    if (!limit || limit > 500) {
        error_setg(errp, "Event limit must be between 1 and 500");
        return NULL;
    }
    page = g_new0(HardwarePage, 1);
    page->oldest = sequence >= HISTORY_SIZE ? sequence - HISTORY_SIZE + 1 : 1;
    page->latest = sequence;
    page->cursor = MAX(page->oldest - 1, MIN(sequence, after));
    tail = &page->items;
    while (page->cursor < sequence && limit) {
        HardwareSample *s = &samples[page->cursor++ % HISTORY_SIZE];
        HardwareSample *copy;

        if ((device && strcmp(device, s->device)) ||
            (kind && strcmp(kind, s->kind))) {
            continue;
        }
        copy = g_new(HardwareSample, 1);
        *copy = *s;
        copy->device = g_strdup(s->device);
        copy->kind = g_strdup(s->kind);
        copy->source = g_strdup(s->source);
        QAPI_LIST_APPEND(tail, copy);
        limit--;
    }
    return page;
}
