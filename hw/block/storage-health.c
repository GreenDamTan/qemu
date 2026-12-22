/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Per-device overrides. The same string is used at realize and by qom-set. */
#include "qemu/osdep.h"
#include "hw/block/storage-health.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/cutils.h"
#include "qemu/bswap.h"

static const uint8_t smart_attributes[][12] = {
    /* id,  flags, hflags, val, wrst, raw (6 bytes), threshold */
    /* raw read error rate*/
    { 0x01, 0x03, 0x00, 0x64, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06},
    /* spin up */
    { 0x03, 0x03, 0x00, 0x64, 0x64, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* start stop count */
    { 0x04, 0x02, 0x00, 0x64, 0x64, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x14},
    /* remapped sectors */
    { 0x05, 0x03, 0x00, 0x64, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x24},
    /* power on hours */
    { 0x09, 0x03, 0x00, 0x64, 0x64, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* power cycle count */
    { 0x0c, 0x03, 0x00, 0x64, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* airflow-temperature-celsius */
    { 190,  0x03, 0x00, 0x45, 0x45, 0x1f, 0x00, 0x1f, 0x1f, 0x00, 0x00, 0x32},
};

struct StorageHealth {
    char *spec;
    GHashTable *values;
    uint8_t attrs[30][12];
    unsigned count;
};

static void health_read(Object *obj, Visitor *v, const char *name,
                        void *opaque, Error **errp);

StorageHealth *storage_health(Object *obj)
{
    ObjectProperty *p = obj ? object_property_find(obj, "storage-health") : NULL;
    StorageHealth *h = p && p->get == health_read ? p->opaque : NULL;

    return h && h->spec ? h : NULL;
}

uint64_t health_get(StorageHealth *h, const char *key, uint64_t fallback)
{
    uint64_t *v = h ? g_hash_table_lookup(h->values, key) : NULL;

    return v ? *v : fallback;
}

static void health_clear(StorageHealth *h)
{
    g_free(h->spec);
    g_clear_pointer(&h->values, g_hash_table_unref);
}

static void health_release(Object *obj, const char *name, void *opaque)
{
    health_clear(opaque);
    g_free(opaque);
}

static void health_read(Object *obj, Visitor *v, const char *name,
                        void *opaque, Error **errp)
{
    StorageHealth *h = opaque;
    char empty[] = "";
    char *str = h->spec ?: empty;

    visit_type_str(v, name, &str, errp);
}

/* a:id:flags:value:worst:threshold:raw. Replace the table as a unit. */
static bool health_attr(StorageHealth *h, char **parts)
{
    static const uint64_t max[] = { 254, 65535, 255, 255, 255, 0xffffffffffff };
    uint64_t v[6];
    uint8_t *row;

    if (h->count >= 30 || g_strv_length(parts) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (qemu_strtou64(parts[i], NULL, 10, &v[i]) || v[i] > max[i]) {
            return false;
        }
    }
    if (!v[0]) {
        return false;
    }
    for (int i = 0; i < h->count; i++) {
        if (h->attrs[i][0] == v[0]) {
            return false;
        }
    }
    row = h->attrs[h->count++];
    row[0] = v[0];
    stw_le_p(row + 1, v[1]);
    row[3] = v[2];
    row[4] = v[3];
    for (int i = 0; i < 6; i++) {
        row[5 + i] = v[5] >> (8 * i);
    }
    row[11] = v[4];
    return true;
}

static void health_write(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    StorageHealth *h = opaque;
    StorageHealth next = { 0 };
    g_auto(GStrv) entries = NULL;

    if (!visit_type_str(v, name, &next.spec, errp)) {
        return;
    }
    if (!*next.spec) {
        g_clear_pointer(&next.spec, g_free);
    } else {
        if (strlen(next.spec) > 8192) {
            goto invalid;
        }
        entries = g_strsplit(next.spec, ";", -1);
        next.values = g_hash_table_new_full(g_str_hash, g_str_equal,
                                            g_free, g_free);
        for (int i = 0; entries[i]; i++) {
            g_auto(GStrv) parts = g_strsplit(entries[i], ":", 8);
            uint64_t val;

            if (!parts[0] || !parts[1]) {
                goto invalid;
            }
            if (!strcmp(parts[0], "a")) {
                if (!health_attr(&next, parts + 1)) {
                    goto invalid;
                }
            } else {
                if (parts[2] || qemu_strtou64(parts[1], NULL, 10, &val) ||
                    g_hash_table_contains(next.values, parts[0])) {
                    goto invalid;
                }
                g_hash_table_insert(next.values, g_strdup(parts[0]),
                                    g_memdup2(&val, sizeof(val)));
            }
        }
    }
    health_clear(h);
    *h = next;
    return;
invalid:
    health_clear(&next);
    error_setg(errp, "Invalid storage health profile");
}

void storage_health_init(Object *obj)
{
    object_property_add(obj, "storage-health", "str", health_read,
                        health_write, health_release, g_new0(StorageHealth, 1));
}

void health_ata(StorageHealth *h, uint8_t *buf, bool thresholds)
{
    bool custom = h && (h->count || health_get(h, "table", 0));
    int count = custom ? h->count : ARRAY_SIZE(smart_attributes);

    buf[0] = 1;
    for (int i = 0; i < count; i++) {
        const uint8_t *row = custom ? h->attrs[i] : smart_attributes[i];
        uint8_t *out = buf + 2 + 12 * i;

        if (thresholds) {
            out[0] = row[0];
            out[1] = row[11];
        } else {
            memcpy(out, row, 11);
        }
    }
}
