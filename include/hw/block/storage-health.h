/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_STORAGE_HEALTH_H
#define HW_STORAGE_HEALTH_H

#include "qom/object.h"

typedef struct StorageHealth StorageHealth;

void storage_health_init(Object *obj);
StorageHealth *storage_health(Object *obj);
uint64_t health_get(StorageHealth *h, const char *key, uint64_t fallback);
void health_ata(StorageHealth *h, uint8_t *buf, bool thresholds);

#endif
