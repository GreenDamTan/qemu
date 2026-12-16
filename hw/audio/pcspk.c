/*
 * QEMU PC speaker emulation
 *
 * Copyright (c) 2006 Joachim Henke
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "qapi/visitor.h"
#include "qobject/qdict.h"
#include "hw/core/hardware-events.h"
#include "hw/isa/isa.h"
#include "hw/audio/model.h"
#include "qemu/audio.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "hw/timer/i8254.h"
#include "migration/vmstate.h"
#include "hw/audio/pcspk.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "trace.h"

#define PCSPK_BUF_LEN 1792
#define PCSPK_SAMPLE_RATE 32000
#define PCSPK_MAX_FREQ (PCSPK_SAMPLE_RATE >> 1)
#define PCSPK_MIN_COUNT DIV_ROUND_UP(PIT_FREQ, PCSPK_MAX_FREQ)

OBJECT_DECLARE_SIMPLE_TYPE(PCSpkState, PC_SPEAKER)

struct PCSpkState {
    ISADevice parent_obj;

    MemoryRegion ioport;
    uint32_t iobase;
    uint8_t sample_buf[PCSPK_BUF_LEN];
    AudioBackend *audio_be;
    SWVoiceOut *voice;
    PITCommonState *pit;
    unsigned int pit_count;
    unsigned int samples;
    unsigned int play_pos;
    uint8_t data_on;
    QEMUTimer *pitch_timer;
    int64_t started_ms;
    uint32_t active_hz;
    uint32_t last_hz;
    int64_t last_ms;
    uint64_t completed;
    uint8_t dummy_refresh_clock;
};

static const char *s_spk = "pcspk";

static inline void generate_samples(PCSpkState *s)
{
    unsigned int i;

    if (s->pit_count) {
        const uint32_t m = PCSPK_SAMPLE_RATE * s->pit_count;
        const uint32_t n = ((uint64_t)PIT_FREQ << 32) / m;

        /* multiple of wavelength for gapless looping */
        s->samples = (QEMU_ALIGN_DOWN(PCSPK_BUF_LEN * PIT_FREQ, m) / (PIT_FREQ >> 1) + 1) >> 1;
        for (i = 0; i < s->samples; ++i)
            s->sample_buf[i] = (64 & (n * i >> 25)) - 32;
    } else {
        s->samples = PCSPK_BUF_LEN;
        for (i = 0; i < PCSPK_BUF_LEN; ++i)
            s->sample_buf[i] = 128; /* silence */
    }
}

static void pcspk_callback(void *opaque, int free)
{
    PCSpkState *s = opaque;
    PITChannelInfo ch;
    unsigned int n;

    pit_get_channel_info(s->pit, 2, &ch);

    if (ch.mode != 3) {
        return;
    }

    n = ch.initial_count;
    /* avoid frequencies that are not reproducible with sample rate */
    if (n < PCSPK_MIN_COUNT)
        n = 0;

    if (s->pit_count != n) {
        s->pit_count = n;
        s->play_pos = 0;
        generate_samples(s);
    }

    while (free > 0) {
        n = MIN(s->samples - s->play_pos, (unsigned int)free);
        n = audio_be_write(s->audio_be, s->voice, &s->sample_buf[s->play_pos], n);
        if (!n)
            break;
        s->play_pos = (s->play_pos + n) % s->samples;
        free -= n;
    }
}

static int pcspk_audio_init(PCSpkState *s)
{
    struct audsettings as = {PCSPK_SAMPLE_RATE, 1, AUDIO_FORMAT_U8, 0};

    if (s->voice) {
        /* already initialized */
        return 0;
    }

    s->voice = audio_be_open_out(s->audio_be, s->voice, s_spk, s, pcspk_callback, &as);
    if (!s->voice) {
        error_report("pcspk: Could not open voice");
        return -1;
    }

    return 0;
}

static uint64_t pcspk_io_read(void *opaque, hwaddr addr,
                              unsigned size)
{
    PCSpkState *s = opaque;
    PITChannelInfo ch;
    uint8_t val;

    pit_get_channel_info(s->pit, 2, &ch);

    s->dummy_refresh_clock ^= (1 << 4);

    val = ch.gate | (s->data_on << 1) | s->dummy_refresh_clock |
       (ch.out << 5);

    trace_pcspk_io_read(s->iobase, val);

    return val;
}

static uint32_t speaker_hz(PCSpkState *s)
{
    PITChannelInfo ch;

    if (!s->pit || !s->data_on) {
        return 0;
    }
    pit_get_channel_info(s->pit, 2, &ch);
    return ch.gate && ch.initial_count ? PIT_FREQ / ch.initial_count : 0;
}

static void speaker_get(Object *obj, Visitor *v, const char *name,
                        void *opaque, Error **errp)
{
    uint32_t hz = speaker_hz(PC_SPEAKER(obj));

    visit_type_uint32(v, name, &hz, errp);
}

static void speaker_status(Object *obj, Visitor *v, const char *name,
                           void *opaque, Error **errp)
{
    PCSpkState *s = PC_SPEAKER(obj);
    QDict *state = qdict_new();
    QObject *result = QOBJECT(state);

    qdict_put_int(state, "value", speaker_hz(s));
    qdict_put_int(state, "completed", s->completed);
    if (s->completed) {
        qdict_put_int(state, "last-hz", s->last_hz);
        qdict_put_int(state, "last-ms", s->last_ms);
    }
    visit_type_any(v, name, &result, errp);
    qobject_unref(result);
}

/*
 * PIT channel 2 can change pitch without another write to port 0x61.
 * KVM may handle those writes in the kernel. Sample only while a tone
 * is active, and check once more before a guest stop closes the gate.
 */
static void speaker_sample_pitch(PCSpkState *s)
{
    uint32_t hz = speaker_hz(s);

    if (hz && hz != s->active_hz) {
        hardware_sample("speaker", "beep", 0, s->active_hz, hz, "guest");
        s->active_hz = hz;
    }
}

static void speaker_watch_pitch(PCSpkState *s)
{
    if (s->active_hz) {
        timer_mod(s->pitch_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 5);
    } else {
        timer_del(s->pitch_timer);
    }
}

static void speaker_pitch_tick(void *opaque)
{
    PCSpkState *s = opaque;

    speaker_sample_pitch(s);
    speaker_watch_pitch(s);
}

static void pcspk_io_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    PCSpkState *s = opaque;
    const int gate = val & 1;

    trace_pcspk_io_write(s->iobase, val);

    if (s->active_hz && (val & 3) != 3) {
        speaker_sample_pitch(s);
    }
    s->data_on = (val >> 1) & 1;
    pit_set_gate(s->pit, 2, gate);
    if (hardware_events_active()) {
        uint32_t old = s->active_hz;
        uint32_t hz = speaker_hz(s);
        int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);

        if (!old && hz) {
            s->started_ms = now;
        }
        if (old != hz) {
            s->active_hz = hz;
            speaker_watch_pitch(s);
            hardware_sample("speaker", "beep", 0, old, hz, "guest");
        }
        if (old && !hz) {
            s->completed++;
            s->last_hz = old;
            s->last_ms = MAX(0, now - s->started_ms);
            hardware_sample("speaker", "duration-ms", 0, 0,
                            s->last_ms, "guest");
        }
    }
    if (s->voice) {
        if (gate) /* restart */
            s->play_pos = 0;
        audio_be_set_active_out(s->audio_be, s->voice, gate & s->data_on);
    }
}

static const MemoryRegionOps pcspk_io_ops = {
    .read = pcspk_io_read,
    .write = pcspk_io_write,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void pcspk_initfn(Object *obj)
{
    PCSpkState *s = PC_SPEAKER(obj);

    s->pitch_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, speaker_pitch_tick, s);
    object_property_add(obj, "frequency", "uint32", speaker_get,
                        NULL, NULL, NULL);
    object_property_add(obj, "speaker-status", "any", speaker_status,
                        NULL, NULL, NULL);
    memory_region_init_io(&s->ioport, OBJECT(s), &pcspk_io_ops, s, "pcspk", 1);
}

static void pcspk_finalize(Object *obj)
{
    timer_free(PC_SPEAKER(obj)->pitch_timer);
}

static void pcspk_realizefn(DeviceState *dev, Error **errp)
{
    ISADevice *isadev = ISA_DEVICE(dev);
    PCSpkState *s = PC_SPEAKER(dev);

    if (!s->pit) {
        error_setg(errp, "pcspk: No \"pit\" set or available");
        return;
    }

    isa_register_ioport(isadev, &s->ioport, s->iobase);

    if (s->audio_be && audio_be_check(&s->audio_be, errp)) {
        pcspk_audio_init(s);
        return;
    }
}

/*
 * A reset interrupts an observed tone. Only guest stops count as completed
 * tones. Rebuild the process-local observation state after loading the PIT.
 */
static void pcspk_reset_hold(Object *obj, ResetType type)
{
    PCSpkState *s = PC_SPEAKER(obj);

    timer_del(s->pitch_timer);
    if (type != RESET_TYPE_SNAPSHOT_LOAD && s->active_hz) {
        hardware_sample("speaker", "beep", 0, s->active_hz, 0, "system");
        s->active_hz = 0;
    }
}

static int pcspk_post_load(void *opaque, int version_id)
{
    PCSpkState *s = opaque;

    if (hardware_events_active()) {
        uint32_t hz = speaker_hz(s);

        /* Even a silent snapshot can invalidate queued, completed tones. */
        if (hz || s->active_hz || s->completed) {
            hardware_sample("speaker", "beep", 0, s->active_hz, hz, "system");
            s->active_hz = hz;
            s->started_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
            speaker_watch_pitch(s);
        }
    }
    return 0;
}

static const VMStateDescription vmstate_spk = {
    .name = "pcspk",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = pcspk_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(data_on, PCSpkState),
        VMSTATE_UINT8(dummy_refresh_clock, PCSpkState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property pcspk_properties[] = {
    DEFINE_AUDIO_PROPERTIES(PCSpkState, audio_be),
    DEFINE_PROP_UINT32("iobase", PCSpkState, iobase,  0x61),
    DEFINE_PROP_LINK("pit", PCSpkState, pit, TYPE_PIT_COMMON, PITCommonState *),
};

static void pcspk_class_initfn(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = pcspk_realizefn;
    rc->phases.hold = pcspk_reset_hold;
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
    dc->vmsd = &vmstate_spk;
    device_class_set_props(dc, pcspk_properties);
    /* Reason: pit object link */
    dc->user_creatable = false;
}

static const TypeInfo pcspk_info = {
    .name           = TYPE_PC_SPEAKER,
    .parent         = TYPE_ISA_DEVICE,
    .instance_size  = sizeof(PCSpkState),
    .instance_init  = pcspk_initfn,
    .instance_finalize = pcspk_finalize,
    .class_init     = pcspk_class_initfn,
};

static void pcspk_register(void)
{
    type_register_static(&pcspk_info);
}
type_init(pcspk_register)
