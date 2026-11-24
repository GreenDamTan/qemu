/*
 * USB4 / Thunderbolt 3 host emulator: QMP fault injection on ring 0
 *
 * Copyright (c) 2026 usb4-emu contributors
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Written from scratch for the usb4-emu project. Test-only controls on
 * usb4-host (docs/FAULTS.md, roadmap M6). Every property starts with
 * "x-", defaults to off and changes nothing until it is set:
 *
 *   x-reply-faults       rules that drop, delay or duplicate frames the
 *                        host interface is about to queue on RX ring 0
 *                        (control packet responses and events from the
 *                        fabric, ICM responses and events), and that
 *                        can unplug a device router or reset the host
 *                        at that moment
 *   x-reply-fault-state  per-rule match/fire counters, delayed frames
 *   x-host-reset         write "router" or "interface": a reset the
 *                        guest did not ask for
 *   x-icm-mode           the operating mode the firmware CM reports in
 *                        the outbound mailbox (ICM-PROTOCOL.md 2.3):
 *                        default 3 (connection manager mode, as
 *                        captured), 0 safe mode
 *
 * A rule is matched in usb4_host_rx_frame(), the one place every frame
 * for the guest passes, before the RX ring checks. Frames are matched as
 * the fabric or ICM produced them. Side actions that change the fabric
 * (unplug, host reset) run from a bottom half: a frame can be queued
 * from inside an MMIO write (a TX doorbell) and nothing hot-plugs from
 * MMIO context (AGENTS.md).
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qapi/qapi-events-misc.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "hw/core/qdev.h"
#include "usb4-internal.h"
#include "trace.h"

enum {
    F_A_DROP        = 1u << 0,
    F_A_DELAY       = 1u << 1,
    F_A_DUP         = 1u << 2,
    F_A_UNPLUG      = 1u << 3,
    F_A_REPLUG      = 1u << 4,
    F_A_HOST_RESET  = 1u << 5,
    F_A_HI_RESET    = 1u << 6,
    F_A_NONE        = 1u << 7,
};

static const struct {
    const char *name;
    uint32_t bit;
} f_acts[] = {
    { "drop", F_A_DROP },
    { "delay", F_A_DELAY },
    { "dup", F_A_DUP },
    { "unplug", F_A_UNPLUG },
    { "replug", F_A_REPLUG },
    { "host-reset", F_A_HOST_RESET },
    { "hi-reset", F_A_HI_RESET },
    { "none", F_A_NONE },
};

/* Frame types by name (Spec Table 6-3; ICM-PROTOCOL.md 2.4). */
static const struct {
    const char *name;
    int pdf;
} f_pdfs[] = {
    { "read", USB4_PDF_READ },
    { "write", USB4_PDF_WRITE },
    { "notify", USB4_PDF_NOTIFY },
    { "hotplug", USB4_PDF_HOTPLUG },
    { "xdomain-req", USB4_PDF_XDOMAIN_REQ },
    { "xdomain-resp", USB4_PDF_XDOMAIN_RESP },
    { "icm-event", USB4_PDF_ICM_EVENT },
    { "icm-resp", USB4_PDF_ICM_RESP },
};

#define F_ANY   (-1)

typedef struct FRule {
    char *text;
    int pdf;                /* F_ANY or a PDF */
    bool has_route;
    uint64_t route;         /* control packets: Route String */
    int code;               /* ICM frames: packet code, F_ANY */
    uint32_t nth;
    bool repeat;
    uint32_t acts;
    uint32_t delay_ms;
    char *dev;              /* unplug / replug: usb4-device id */
    uint32_t matched, fired;
} FRule;

typedef struct FDelayed {
    USB4Faults *fl;
    QEMUTimer *timer;
    uint8_t pdf;
    size_t len;
    uint8_t data[];
} FDelayed;

struct USB4Faults {
    USB4Host *h;
    char *rules_text;
    GPtrArray *rules;       /* FRule * */
    GList *delayed;         /* FDelayed * */
    QEMUBH *bh;
    GPtrArray *bh_unplug;   /* char *: ids to unplug from the BH */
    GPtrArray *bh_replug;
    bool bh_router_reset;
    bool bh_hi_reset;
    bool redelivering;      /* a delayed frame: not matched again */
    uint8_t icm_mode;
    uint32_t resets_router, resets_hi;
    uint32_t dropped, delayed_total;
};

static void f_rule_free(gpointer p)
{
    FRule *r = p;

    g_free(r->text);
    g_free(r->dev);
    g_free(r);
}

static bool f_parse_u64(const char *v, uint64_t *out)
{
    return !qemu_strtou64(v, NULL, 0, out);
}

static FRule *f_parse_rule(const char *text, Error **errp)
{
    g_auto(GStrv) items = g_strsplit_set(text, " \t", -1);
    FRule *r = g_new0(FRule, 1);
    uint64_t v;

    r->text = g_strstrip(g_strdup(text));
    r->pdf = F_ANY;
    r->code = F_ANY;
    r->nth = 1;
    for (char **it = items; *it; it++) {
        char *eq;
        const char *key, *val;

        if (!**it) {
            continue;
        }
        eq = strchr(*it, '=');
        if (!eq) {
            error_setg(errp, "x-reply-faults: '%s' is not key=value", *it);
            goto fail;
        }
        *eq = 0;
        key = *it;
        val = eq + 1;
        if (!strcmp(key, "pdf")) {
            if (!strcmp(val, "any")) {
                r->pdf = F_ANY;
                continue;
            }
            r->pdf = -2;
            for (unsigned i = 0; i < ARRAY_SIZE(f_pdfs); i++) {
                if (!strcmp(val, f_pdfs[i].name)) {
                    r->pdf = f_pdfs[i].pdf;
                }
            }
            if (r->pdf == -2) {
                if (!f_parse_u64(val, &v) || v > 15) {
                    error_setg(errp, "x-reply-faults: bad pdf '%s'", val);
                    goto fail;
                }
                r->pdf = v;
            }
        } else if (!strcmp(key, "route")) {
            if (!f_parse_u64(val, &v)) {
                error_setg(errp, "x-reply-faults: bad route '%s'", val);
                goto fail;
            }
            r->has_route = true;
            r->route = v;
        } else if (!strcmp(key, "code")) {
            if (!f_parse_u64(val, &v) || v > 0xff) {
                error_setg(errp, "x-reply-faults: bad code '%s'", val);
                goto fail;
            }
            r->code = v;
        } else if (!strcmp(key, "nth")) {
            if (!f_parse_u64(val, &v) || v < 1 || v > UINT32_MAX) {
                error_setg(errp, "x-reply-faults: bad nth '%s'", val);
                goto fail;
            }
            r->nth = v;
        } else if (!strcmp(key, "repeat")) {
            if (strcmp(val, "on") && strcmp(val, "off")) {
                error_setg(errp, "x-reply-faults: repeat is on or off");
                goto fail;
            }
            r->repeat = !strcmp(val, "on");
        } else if (!strcmp(key, "delay")) {
            if (!f_parse_u64(val, &v) || v > 3600 * 1000) {
                error_setg(errp, "x-reply-faults: bad delay '%s'", val);
                goto fail;
            }
            r->delay_ms = v;
        } else if (!strcmp(key, "dev")) {
            g_free(r->dev);
            r->dev = g_strdup(val);
        } else if (!strcmp(key, "act")) {
            g_auto(GStrv) acts = g_strsplit(val, "+", -1);

            for (char **a = acts; *a; a++) {
                uint32_t bit = 0;

                for (unsigned i = 0; i < ARRAY_SIZE(f_acts); i++) {
                    if (!strcmp(*a, f_acts[i].name)) {
                        bit = f_acts[i].bit;
                    }
                }
                if (!bit) {
                    error_setg(errp, "x-reply-faults: unknown action '%s'",
                               *a);
                    goto fail;
                }
                r->acts |= bit;
            }
        } else {
            error_setg(errp, "x-reply-faults: unknown key '%s'", key);
            goto fail;
        }
    }
    if (!r->acts) {
        error_setg(errp, "x-reply-faults: rule '%s' has no act=", r->text);
        goto fail;
    }
    if ((r->acts & (F_A_UNPLUG | F_A_REPLUG)) && !r->dev) {
        error_setg(errp, "x-reply-faults: unplug and replug need dev=<id>");
        goto fail;
    }
    if ((r->acts & F_A_DELAY) && !r->delay_ms) {
        error_setg(errp, "x-reply-faults: delay needs delay=<ms> > 0");
        goto fail;
    }
    if (r->has_route && r->pdf != F_ANY &&
        (r->pdf == USB4_PDF_ICM_EVENT || r->pdf == USB4_PDF_ICM_RESP)) {
        error_setg(errp, "x-reply-faults: ICM frames carry no route string");
        goto fail;
    }
    return r;

fail:
    f_rule_free(r);
    return NULL;
}

static void f_set_rules(USB4Faults *fl, const char *text, Error **errp)
{
    g_auto(GStrv) parts = g_strsplit(text ? text : "", ";", -1);
    GPtrArray *rules = g_ptr_array_new_with_free_func(f_rule_free);

    for (char **p = parts; *p; p++) {
        FRule *r;

        if (!*g_strstrip(*p)) {
            continue;
        }
        r = f_parse_rule(*p, errp);
        if (!r) {
            g_ptr_array_free(rules, true);
            return;             /* the previous rules stay in force */
        }
        g_ptr_array_add(rules, r);
    }
    g_ptr_array_free(fl->rules, true);
    fl->rules = rules;
    g_free(fl->rules_text);
    fl->rules_text = g_strdup(text ? text : "");
}

/* ------------------------------------------------------------------ */
/* Matching                                                             */
/* ------------------------------------------------------------------ */

static bool f_is_ctl(uint8_t pdf)
{
    return pdf >= USB4_PDF_READ && pdf <= USB4_PDF_NOTIFY_ACK_ENH;
}

static bool f_match(FRule *r, uint8_t pdf, const uint8_t *f, size_t len)
{
    if (r->pdf != F_ANY && r->pdf != pdf) {
        return false;
    }
    if (r->has_route) {
        uint64_t route;

        /* Spec 6.4.1: Route String High (bit 31 is the CM bit), Low */
        if (!f_is_ctl(pdf) || len < 8) {
            return false;
        }
        route = ((uint64_t)(ldl_be_p(f) & 0x7fffffffu) << 32) |
                ldl_be_p(f + 4);
        if (route != r->route) {
            return false;
        }
    }
    if (r->code != F_ANY) {
        /* ICM-PROTOCOL.md 3.1: the code is bits 7:0 of the first word */
        if ((pdf != USB4_PDF_ICM_EVENT && pdf != USB4_PDF_ICM_RESP) ||
            len < 4 || f[3] != r->code) {
            return false;
        }
    }
    return true;
}

static void f_acts_str(GString *s, uint32_t acts)
{
    for (unsigned i = 0; i < ARRAY_SIZE(f_acts); i++) {
        if (acts & f_acts[i].bit) {
            g_string_append_printf(s, "%s%s", s->len ? "+" : "",
                                   f_acts[i].name);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Delayed delivery                                                     */
/* ------------------------------------------------------------------ */

static void f_delayed_free(FDelayed *d)
{
    timer_free(d->timer);
    g_free(d);
}

static void f_delayed_fire(void *opaque)
{
    FDelayed *d = opaque;
    USB4Faults *fl = d->fl;

    fl->delayed = g_list_remove(fl->delayed, d);
    trace_usb4_fault_deliver(d->pdf, d->len, "delayed",
                             qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    /* a delayed frame is not matched again: it goes to the RX path */
    usb4_host_rx_deliver(fl->h, d->pdf, d->data, d->len);
    f_delayed_free(d);
}

static void f_delay(USB4Faults *fl, uint8_t pdf, const uint8_t *frame,
                    size_t len, uint32_t ms)
{
    FDelayed *d = g_malloc0(sizeof(*d) + len);

    d->fl = fl;
    d->pdf = pdf;
    d->len = len;
    memcpy(d->data, frame, len);
    d->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, f_delayed_fire, d);
    fl->delayed = g_list_append(fl->delayed, d);
    fl->delayed_total++;
    timer_mod(d->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ms);
}

void usb4_faults_hi_reset(USB4Faults *fl)
{
    if (!fl) {
        return;
    }
    while (fl->delayed) {
        FDelayed *d = fl->delayed->data;

        fl->delayed = g_list_delete_link(fl->delayed, fl->delayed);
        trace_usb4_fault_deliver(d->pdf, d->len, "discarded by reset",
                                 qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        f_delayed_free(d);
    }
}

/* ------------------------------------------------------------------ */
/* Side actions (bottom half)                                           */
/* ------------------------------------------------------------------ */

static USB4Device *f_find_dev(USB4Faults *fl, const char *id)
{
    Object *per = object_resolve_path("/machine/peripheral", NULL);
    Object *o = per ? object_resolve_path_component(per, id) : NULL;
    USB4Device *d = o ? (USB4Device *)object_dynamic_cast(o,
                                                          TYPE_USB4_DEVICE)
                      : NULL;

    return d && usb4_device_host(d) == fl->h ? d : NULL;
}

static void f_cable(USB4Faults *fl, const char *id, bool in)
{
    USB4Device *d = f_find_dev(fl, id);
    Error *err = NULL;

    if (!d) {
        trace_usb4_fault_cable(id, in, "no such usb4-device on this host");
        return;
    }
    if (!usb4_device_set_cable(d, in, &err)) {
        trace_usb4_fault_cable(id, in, error_get_pretty(err));
        error_free(err);
    }
}

static void f_bh(void *opaque)
{
    USB4Faults *fl = opaque;

    if (fl->bh_router_reset || fl->bh_hi_reset) {
        bool router = fl->bh_router_reset;

        fl->bh_router_reset = fl->bh_hi_reset = false;
        if (router) {
            fl->resets_router++;
        } else {
            fl->resets_hi++;
        }
        usb4_host_inject_reset(fl->h, router);
    }
    while (fl->bh_unplug->len) {
        g_autofree char *id = g_ptr_array_steal_index(fl->bh_unplug, 0);

        f_cable(fl, id, false);
    }
    while (fl->bh_replug->len) {
        g_autofree char *id = g_ptr_array_steal_index(fl->bh_replug, 0);

        f_cable(fl, id, true);
    }
}

/*
 * Called for every frame the fabric or ICM queues for RX ring 0. True
 * if the frame was consumed (dropped, or delayed for later delivery).
 */
bool usb4_faults_rx(USB4Faults *fl, uint8_t pdf, const uint8_t *frame,
                    size_t len)
{
    uint32_t acts = 0, delay_ms = 0, dup_ms = 0;
    bool dup = false;

    if (!fl->rules->len) {
        return false;
    }
    for (unsigned i = 0; i < fl->rules->len; i++) {
        FRule *r = g_ptr_array_index(fl->rules, i);
        g_autoptr(GString) s = NULL;
        g_autofree char *path = NULL;

        if (!f_match(r, pdf, frame, len)) {
            continue;
        }
        r->matched++;
        if (r->matched < r->nth || (!r->repeat && r->matched > r->nth)) {
            continue;
        }
        r->fired++;
        acts |= r->acts;
        if (r->acts & F_A_DELAY) {
            delay_ms = MAX(delay_ms, r->delay_ms);
        }
        if (r->acts & F_A_DUP) {
            dup = true;
            dup_ms = MAX(dup_ms, r->delay_ms);
        }
        if (r->acts & F_A_UNPLUG) {
            g_ptr_array_add(fl->bh_unplug, g_strdup(r->dev));
        }
        if (r->acts & F_A_REPLUG) {
            g_ptr_array_add(fl->bh_replug, g_strdup(r->dev));
        }
        if (r->acts & F_A_HOST_RESET) {
            fl->bh_router_reset = true;
        }
        if (r->acts & F_A_HI_RESET) {
            fl->bh_hi_reset = true;
        }
        s = g_string_new("");
        f_acts_str(s, r->acts);
        trace_usb4_fault_fire(i, pdf, len, s->str,
                              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        path = object_get_canonical_path(OBJECT(fl->h));
        qapi_event_send_usb4_reply_fault(path, i, pdf, s->str);
    }
    if (acts & (F_A_UNPLUG | F_A_REPLUG | F_A_HOST_RESET | F_A_HI_RESET)) {
        /*
         * QOM introspection can construct a host before the main AioContext
         * exists. Allocate the BH only when a running host needs it.
         */
        if (!fl->bh) {
            fl->bh = qemu_bh_new(f_bh, fl);
        }
        qemu_bh_schedule(fl->bh);
    }
    if (acts & F_A_DROP) {
        /* drop wins over delay and dup */
        fl->dropped++;
        trace_usb4_fault_deliver(pdf, len, "dropped",
                                 qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        return true;
    }
    if (dup) {
        /* a second, stale copy after dup_ms (0: right behind this one) */
        f_delay(fl, pdf, frame, len, dup_ms);
    }
    if (acts & F_A_DELAY) {
        f_delay(fl, pdf, frame, len, delay_ms);
        return true;
    }
    return false;
}

uint8_t usb4_faults_icm_mode(USB4Faults *fl)
{
    return fl->icm_mode;
}

/* ------------------------------------------------------------------ */
/* Properties                                                           */
/* ------------------------------------------------------------------ */

static void f_get_str(Visitor *v, const char *name, char *str, Error **errp)
{
    visit_type_str(v, name, &str, errp);
    g_free(str);
}

static void f_get_rules(Object *obj, Visitor *v, const char *name,
                        void *opaque, Error **errp)
{
    USB4Faults *fl = opaque;

    f_get_str(v, name, g_strdup(fl->rules_text), errp);
}

static void f_set_rules_prop(Object *obj, Visitor *v, const char *name,
                             void *opaque, Error **errp)
{
    g_autofree char *val = NULL;

    if (visit_type_str(v, name, &val, errp)) {
        f_set_rules(opaque, val, errp);
    }
}

static void f_get_state(Object *obj, Visitor *v, const char *name,
                        void *opaque, Error **errp)
{
    USB4Faults *fl = opaque;
    GString *s = g_string_new("");

    for (unsigned i = 0; i < fl->rules->len; i++) {
        FRule *r = g_ptr_array_index(fl->rules, i);

        g_string_append_printf(s, "rule%u=%u/%u ", i, r->matched, r->fired);
    }
    g_string_append_printf(s, "dropped=%u delayed=%u pending=%u "
                           "resets=router:%u,interface:%u icm-mode=%u",
                           fl->dropped, fl->delayed_total,
                           g_list_length(fl->delayed), fl->resets_router,
                           fl->resets_hi, fl->icm_mode);
    f_get_str(v, name, g_string_free(s, false), errp);
}

static void f_get_reset(Object *obj, Visitor *v, const char *name,
                        void *opaque, Error **errp)
{
    USB4Faults *fl = opaque;

    f_get_str(v, name, g_strdup_printf("router=%u interface=%u",
                                       fl->resets_router, fl->resets_hi),
              errp);
}

static void f_set_reset(Object *obj, Visitor *v, const char *name,
                        void *opaque, Error **errp)
{
    USB4Faults *fl = opaque;
    g_autofree char *val = NULL;
    bool router;

    if (!visit_type_str(v, name, &val, errp)) {
        return;
    }
    if (!strcmp(val, "router")) {
        router = true;
    } else if (!strcmp(val, "interface")) {
        router = false;
    } else {
        error_setg(errp, "x-host-reset: router or interface");
        return;
    }
    if (!DEVICE(fl->h)->realized) {
        error_setg(errp, "x-host-reset: the host is not realized");
        return;
    }
    trace_usb4_fault_reset(val);
    if (router) {
        fl->resets_router++;
    } else {
        fl->resets_hi++;
    }
    /* QMP runs outside MMIO context: reset now, as an MMIO write would */
    usb4_host_inject_reset(fl->h, router);
}

static void f_get_mode(Object *obj, Visitor *v, const char *name,
                       void *opaque, Error **errp)
{
    USB4Faults *fl = opaque;

    visit_type_uint8(v, name, &fl->icm_mode, errp);
}

static void f_set_mode(Object *obj, Visitor *v, const char *name,
                       void *opaque, Error **errp)
{
    USB4Faults *fl = opaque;
    uint8_t m;

    if (!visit_type_uint8(v, name, &m, errp)) {
        return;
    }
    if (m > 15) {
        error_setg(errp, "x-icm-mode: 0..15 (bits 11:8 of the outbound "
                   "mailbox)");
        return;
    }
    fl->icm_mode = m;
}

USB4Faults *usb4_faults_new(USB4Host *h)
{
    USB4Faults *fl = g_new0(USB4Faults, 1);
    Object *obj = OBJECT(h);

    fl->h = h;
    fl->rules = g_ptr_array_new_with_free_func(f_rule_free);
    fl->rules_text = g_strdup("");
    fl->bh_unplug = g_ptr_array_new_with_free_func(g_free);
    fl->bh_replug = g_ptr_array_new_with_free_func(g_free);
    fl->icm_mode = 3;       /* connection manager mode, observed (2.3) */

    object_property_add(obj, "x-reply-faults", "str", f_get_rules,
                        f_set_rules_prop, NULL, fl);
    object_property_set_description(obj, "x-reply-faults",
        "Test-only ring 0 RX fault rules, separated by ';' "
        "(docs/FAULTS.md)");
    object_property_add(obj, "x-reply-fault-state", "str", f_get_state,
                        NULL, NULL, fl);
    object_property_set_description(obj, "x-reply-fault-state",
        "Rule match/fire counters, dropped and delayed frames, resets");
    object_property_add(obj, "x-host-reset", "str", f_get_reset,
                        f_set_reset, NULL, fl);
    object_property_set_description(obj, "x-host-reset",
        "Test-only: write 'router' (host router reset) or 'interface' "
        "(host interface reset); reads the counts");
    object_property_add(obj, "x-icm-mode", "uint8", f_get_mode, f_set_mode,
                        NULL, fl);
    object_property_set_description(obj, "x-icm-mode",
        "Test-only: operating mode in the outbound mailbox, bits 11:8 "
        "(3 connection manager, 0 safe mode)");
    return fl;
}

void usb4_faults_free(USB4Faults *fl)
{
    if (!fl) {
        return;
    }
    usb4_faults_hi_reset(fl);
    if (fl->bh) {
        qemu_bh_delete(fl->bh);
    }
    g_ptr_array_free(fl->rules, true);
    g_ptr_array_free(fl->bh_unplug, true);
    g_ptr_array_free(fl->bh_replug, true);
    g_free(fl->rules_text);
    g_free(fl);
}
