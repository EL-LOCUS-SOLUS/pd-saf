#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

#include <m_pd.h>
#include <panner.h>

static t_class *panner_tilde_class;

typedef struct _panner_direction {
    float azimuth;
    float elevation;
    bool set;
} t_panner_direction;

typedef struct _panner_tilde {
    t_object obj;
    t_sample sample;
    void *panner;

    t_clock *codecClock;
    pthread_t codecThread;
    bool codecThreadStarted;
    atomic_bool codecBusy;
    bool settingsPending;

    t_panner_direction sources[MAX_NUM_INPUTS];
    t_panner_direction pendingSpeakers[MAX_NUM_OUTPUTS];
    float dtt;
    float spread;
    float yaw;
    float pitch;
    float roll;
    bool flipYaw;
    bool flipPitch;
    bool flipRoll;
    bool rotationPending;

    float *frames;
    float *saf_ins[MAX_NUM_INPUTS];
    float *saf_outs[MAX_NUM_OUTPUTS];
    t_sample *pd_ins[MAX_NUM_INPUTS];
    t_sample *pd_outs[MAX_NUM_OUTPUTS];
    int frameSize;
    int frameOffset;
    int sampleRate;
    int inputCapacity;
    int outputCapacity;
    int speakerCount;
    int nIn;
    int nOut;
    bool multichannel;
} t_panner_tilde;

static bool panner_tilde_is_integer(const t_atom *atom, int min, int max) {
    t_float value = atom_getfloat(atom);
    return atom->a_type == A_FLOAT && value >= min && value <= max && value == (int)value;
}

static bool panner_tilde_is_float(const t_atom *atom) {
    t_float value = atom_getfloat(atom);
    return atom->a_type == A_FLOAT && value >= -FLT_MAX && value <= FLT_MAX;
}

static bool panner_tilde_apply_settings(t_panner_tilde *x) {
    for (int i = 0; i < x->nIn; i++) {
        const t_panner_direction *source = &x->sources[i];
        if (source->set) {
            panner_setSourceAzi_deg(x->panner, i, source->azimuth);
            panner_setSourceElev_deg(x->panner, i, source->elevation);
        } else if (x->multichannel) {
            panner_setSourceAzi_deg(x->panner, i, 360.0f * i / x->nIn);
            panner_setSourceElev_deg(x->panner, i, 0.0f);
        }
    }
    bool rebuildTable = x->spread != panner_getSpread(x->panner);
    for (int i = 0; i < x->nOut; i++) {
        t_panner_direction *speaker = &x->pendingSpeakers[i];
        if (speaker->set) {
            panner_setLoudspeakerAzi_deg(x->panner, i, speaker->azimuth);
            panner_setLoudspeakerElev_deg(x->panner, i, speaker->elevation);
            speaker->set = false;
            rebuildTable = true;
        }
    }
    panner_setDTT(x->panner, x->dtt);
    panner_setSpread(x->panner, x->spread);
    if (x->rotationPending) {
        panner_setYaw(x->panner, x->flipYaw ? -x->yaw : x->yaw);
        panner_setPitch(x->panner, x->flipPitch ? -x->pitch : x->pitch);
        panner_setRoll(x->panner, x->flipRoll ? -x->roll : x->roll);
        x->rotationPending = false;
    }
    x->settingsPending = false;
    return rebuildTable;
}

static void *panner_tilde_build_codec(void *arg) {
    t_panner_tilde *x = arg;
    panner_initCodec(x->panner);
    atomic_store_explicit(&x->codecBusy, false, memory_order_release);
    return NULL;
}

static void panner_tilde_join_codec(t_panner_tilde *x) {
    if (x->codecThreadStarted) {
        pthread_join(x->codecThread, NULL);
        x->codecThreadStarted = false;
    }
}

static void panner_tilde_update_codec(t_panner_tilde *x) {
    // Only the worker accesses SAF while the gain table is being built.
    if (atomic_load_explicit(&x->codecBusy, memory_order_acquire)) {
        clock_delay(x->codecClock, 1);
        return;
    }
    panner_tilde_join_codec(x);
    if (!x->settingsPending) {
        return;
    }

    bool rebuildTable = panner_tilde_apply_settings(x);
    if (panner_getCodecStatus(x->panner) != CODEC_STATUS_NOT_INITIALISED) {
        return;
    }
    if (!rebuildTable) {
        panner_initCodec(x->panner);
        return;
    }

    atomic_store_explicit(&x->codecBusy, true, memory_order_relaxed);
    if (pthread_create(&x->codecThread, NULL, panner_tilde_build_codec, x) != 0) {
        panner_tilde_build_codec(x);
        return;
    }
    x->codecThreadStarted = true;
    clock_delay(x->codecClock, 1);
}

static void panner_tilde_schedule_settings(t_panner_tilde *x) {
    x->settingsPending = true;
    if (x->nOut > 1 && x->sampleRate > 0) {
        clock_delay(x->codecClock, 0);
    }
}

static void panner_tilde_numspeakers(t_panner_tilde *x, t_symbol *s, int argc, t_atom *argv) {
    (void)s;
    int maxSpeakers = panner_getMaxNumLoudspeakers();
    if (argc != 1 || !panner_tilde_is_integer(argv, 1, maxSpeakers)) {
        pd_error(x, "[saf.panner~] Speaker count must be between 1 and %d", maxSpeakers);
        return;
    }

    int count = (int)atom_getfloat(argv);
    if (count == x->speakerCount) {
        return;
    }
    if (!x->multichannel) {
        pd_error(x, "[saf.panner~] Use -m to change the speaker count after creation");
        return;
    }
    x->speakerCount = count;
    canvas_update_dsp();
}

static void panner_tilde_set_direction(t_panner_tilde *x, t_symbol *s, int argc, t_atom *argv) {
    if (argc != 3 || !panner_tilde_is_float(argv + 1) || !panner_tilde_is_float(argv + 2)) {
        pd_error(x, "[saf.panner~] %s expects an index, azimuth and elevation", s->s_name);
        return;
    }

    bool isSource = strcmp(s->s_name, "source") == 0;
    int count = isSource ? x->inputCapacity : x->speakerCount;
    if (!panner_tilde_is_integer(argv, 1, count)) {
        pd_error(x, "[saf.panner~] %s index must be between 1 and %d", s->s_name, count);
        return;
    }
    t_panner_direction *directions = isSource ? x->sources : x->pendingSpeakers;
    int index = (int)atom_getfloat(argv) - 1;
    directions[index] =
        (t_panner_direction){atom_getfloat(argv + 1), atom_getfloat(argv + 2), true};
    panner_tilde_schedule_settings(x);
}

static void panner_tilde_set(t_panner_tilde *x, t_symbol *s, int argc, t_atom *argv) {
    const char *method = s->s_name;
    if (argc != 1 || !panner_tilde_is_float(argv)) {
        pd_error(x, "[saf.panner~] %s expects a number", method);
        return;
    }

    float value = atom_getfloat(argv);
    if (strcmp(method, "dtt") == 0) {
        if (value < 0.0f || value > 1.0f) {
            pd_error(x, "[saf.panner~] dtt must be between 0 and 1");
            return;
        }
        x->dtt = value;
    } else if (strcmp(method, "spread") == 0) {
        x->spread = fminf(fmaxf(value, PANNER_SPREAD_MIN_VALUE), PANNER_SPREAD_MAX_VALUE);
    } else {
        if (strncmp(method, "flip", 4) == 0 && !panner_tilde_is_integer(argv, 0, 1)) {
            pd_error(x, "[saf.panner~] %s expects 0 or 1", method);
            return;
        }
        if (strcmp(method, "yaw") == 0) {
            x->yaw = value;
        } else if (strcmp(method, "pitch") == 0) {
            x->pitch = value;
        } else if (strcmp(method, "roll") == 0) {
            x->roll = value;
        } else if (strcmp(method, "flipYaw") == 0) {
            x->flipYaw = value != 0.0f;
        } else if (strcmp(method, "flipPitch") == 0) {
            x->flipPitch = value != 0.0f;
        } else if (strcmp(method, "flipRoll") == 0) {
            x->flipRoll = value != 0.0f;
        }
        x->rotationPending = true;
    }
    panner_tilde_schedule_settings(x);
}

static void panner_tilde_process_frame(t_panner_tilde *x) {
    if (x->nOut == 1) {
        // A single speaker plays the sum of all sources.
        float *out = x->saf_outs[0];
        memcpy(out, x->saf_ins[0], x->frameSize * sizeof(float));
        for (int ch = 1; ch < x->nIn; ch++) {
            for (int i = 0; i < x->frameSize; i++) {
                out[i] += x->saf_ins[ch][i];
            }
        }
    } else if (atomic_load_explicit(&x->codecBusy, memory_order_acquire)) {
        memset(x->saf_outs[0], 0, (size_t)x->nOut * x->frameSize * sizeof(float));
    } else {
        panner_process(x->panner, (const float *const *)x->saf_ins, x->saf_outs, x->nIn, x->nOut,
                       x->frameSize);
    }
}

static t_int *panner_tilde_perform(t_int *w) {
    t_panner_tilde *x = (t_panner_tilde *)w[1];
    int blockSize = (int)w[2];
    int offset = 0;

    while (offset < blockSize) {
        int samples = x->frameSize - x->frameOffset;
        if (samples > blockSize - offset) {
            samples = blockSize - offset;
        }

        for (int ch = 0; ch < x->nIn; ch++) {
            for (int i = 0; i < samples; i++) {
                x->saf_ins[ch][x->frameOffset + i] = (float)x->pd_ins[ch][offset + i];
            }
        }
        for (int ch = 0; ch < x->nOut; ch++) {
            for (int i = 0; i < samples; i++) {
                x->pd_outs[ch][offset + i] = (t_sample)x->saf_outs[ch][x->frameOffset + i];
            }
        }

        offset += samples;
        x->frameOffset += samples;
        if (x->frameOffset == x->frameSize) {
            panner_tilde_process_frame(x);
            x->frameOffset = 0;
        }
    }
    return w + 3;
}

static void panner_tilde_dsp(t_panner_tilde *x, t_signal **sp) {
    int nInlets = x->multichannel ? 1 : x->nIn;
    int nOutlets = x->multichannel ? 1 : x->speakerCount;
    int nInputs = x->multichannel ? sp[0]->s_nchans : x->nIn;
    for (int i = 0; i < nOutlets; i++) {
        signal_setmultiout(&sp[nInlets + i], x->multichannel ? x->speakerCount : 1);
    }

    bool valid = nInputs >= 1 && nInputs <= x->inputCapacity;
    if (!valid) {
        pd_error(x, "[saf.panner~] Expected 1 to %d input channels, got %d", x->inputCapacity,
                 nInputs);
    } else if (!x->multichannel) {
        for (int i = 0; i < nInlets; i++) {
            if (sp[i]->s_nchans != 1) {
                pd_error(x, "[saf.panner~] Inlet %d expects one channel. Use -m for multichannel",
                         i + 1);
                valid = false;
                break;
            }
        }
    }
    if (!valid) {
        for (int i = 0; i < nOutlets; i++) {
            t_signal *out = sp[nInlets + i];
            dsp_add_zero(out->s_vec, out->s_n * out->s_nchans);
        }
        return;
    }

    int sampleRate = sp[0]->s_sr > 0 ? (int)sp[0]->s_sr : 44100;
    bool rateChanged = sampleRate != x->sampleRate;
    if (nInputs != x->nIn || x->speakerCount != x->nOut || rateChanged) {
        bool wasSingleSpeaker = x->nOut == 1;
        x->nIn = nInputs;
        x->nOut = x->speakerCount;
        if (x->codecClock) {
            clock_unset(x->codecClock);
            panner_tilde_join_codec(x);
        }
        if (x->nOut > 1) {
            panner_setNumSources(x->panner, x->nIn);
            panner_setNumLoudspeakers(x->panner, x->nOut);
            panner_tilde_apply_settings(x);
            panner_initCodec(x->panner);
            if (rateChanged || wasSingleSpeaker) {
                // Use the initialized filter bank to get the actual band frequencies.
                panner_init(x->panner, sampleRate);
            }
        }
        x->sampleRate = sampleRate;
    }

    int blockSize = sp[0]->s_n;
    for (int ch = 0; ch < x->nIn; ch++) {
        x->pd_ins[ch] = x->multichannel ? sp[0]->s_vec + ch * blockSize : sp[ch]->s_vec;
    }
    for (int ch = 0; ch < x->nOut; ch++) {
        x->pd_outs[ch] = x->multichannel ? sp[1]->s_vec + ch * blockSize : sp[x->nIn + ch]->s_vec;
    }
    x->frameOffset = 0;
    memset(x->saf_outs[0], 0, (size_t)x->nOut * x->frameSize * sizeof(float));
    dsp_add(panner_tilde_perform, 2, (t_int)x, (t_int)blockSize);
}

static void *panner_tilde_new(t_symbol *s, int argc, t_atom *argv) {
    (void)s;
    if (argc < 1 || argc > 2) {
        pd_error(NULL, "[saf.panner~] Use [saf.panner~ <sources> <speakers>] or "
                       "[saf.panner~ -m <speakers>]");
        return NULL;
    }

    int maxSources = panner_getMaxNumSources();
    int maxSpeakers = panner_getMaxNumLoudspeakers();
    bool multichannel = argv[0].a_type == A_SYMBOL && atom_getsymbol(argv) == gensym("-m");
    int sources = 0;
    if (!multichannel) {
        if (!panner_tilde_is_integer(argv, 1, maxSources)) {
            pd_error(NULL, "[saf.panner~] Expected -m or a source count from 1 to %d", maxSources);
            return NULL;
        }
        sources = (int)atom_getfloat(argv);
    }
    int speakers = 2;
    if (argc == 2) {
        if (!panner_tilde_is_integer(argv + 1, 1, maxSpeakers)) {
            pd_error(NULL, "[saf.panner~] Speaker count must be between 1 and %d", maxSpeakers);
            return NULL;
        }
        speakers = (int)atom_getfloat(argv + 1);
    }

    t_panner_tilde *x = (t_panner_tilde *)pd_new(panner_tilde_class);
    x->multichannel = multichannel;
    x->nIn = sources;
    x->nOut = speakers;
    x->speakerCount = speakers;
    x->inputCapacity = multichannel ? maxSources : sources;
    x->outputCapacity = multichannel ? maxSpeakers : speakers;
    x->frameSize = panner_getFrameSize();
    atomic_init(&x->codecBusy, false);

    size_t frameBytes = (size_t)x->frameSize * sizeof(float);
    x->frames = getbytes((x->inputCapacity + x->outputCapacity) * frameBytes);
    if (!x->frames) {
        pd_error(x, "[saf.panner~] Could not allocate audio buffers");
        pd_free(&x->obj.ob_pd);
        return NULL;
    }
    for (int ch = 0; ch < x->inputCapacity; ch++) {
        x->saf_ins[ch] = x->frames + ch * x->frameSize;
    }
    for (int ch = 0; ch < x->outputCapacity; ch++) {
        x->saf_outs[ch] = x->frames + (x->inputCapacity + ch) * x->frameSize;
    }

    if (multichannel || speakers > 1) {
        panner_create(&x->panner);
        int sampleRate = (int)sys_getsr();
        panner_init(x->panner, sampleRate > 0 ? sampleRate : 44100);
        x->dtt = panner_getDTT(x->panner);
        x->spread = panner_getSpread(x->panner);
        x->codecClock = clock_new(x, (t_method)panner_tilde_update_codec);
    }

    if (x->multichannel) {
        outlet_new(&x->obj, &s_signal);
    } else {
        for (int i = 1; i < x->nIn; i++) {
            signalinlet_new(&x->obj, 0);
        }
        for (int i = 0; i < x->nOut; i++) {
            outlet_new(&x->obj, &s_signal);
        }
    }
    return x;
}

static void panner_tilde_free(t_panner_tilde *x) {
    if (x->codecClock) {
        clock_free(x->codecClock);
    }
    panner_tilde_join_codec(x);
    panner_destroy(&x->panner);
    if (x->frames) {
        size_t frameBytes = (size_t)x->frameSize * sizeof(float);
        freebytes(x->frames, (x->inputCapacity + x->outputCapacity) * frameBytes);
    }
}

// clang-format off
void setup_saf0x2epanner_tilde(void) {
    panner_tilde_class =
        class_new(gensym("saf.panner~"), (t_newmethod)panner_tilde_new, (t_method)panner_tilde_free,
                  sizeof(t_panner_tilde), CLASS_DEFAULT | CLASS_MULTICHANNEL, A_GIMME, 0);

    CLASS_MAINSIGNALIN(panner_tilde_class, t_panner_tilde, sample);
    class_addmethod(panner_tilde_class, (t_method)panner_tilde_dsp, gensym("dsp"), A_CANT, 0);

    class_addmethod(panner_tilde_class, (t_method)panner_tilde_set_direction, gensym("source"), A_GIMME, 0);
    class_addmethod(panner_tilde_class, (t_method)panner_tilde_set_direction, gensym("speaker"), A_GIMME, 0);
    class_addmethod(panner_tilde_class, (t_method)panner_tilde_numspeakers, gensym("numspeakers"), A_GIMME, 0);
    class_addmethod(panner_tilde_class, (t_method)panner_tilde_set, gensym("dtt"), A_GIMME, 0);
    class_addmethod(panner_tilde_class, (t_method)panner_tilde_set, gensym("spread"), A_GIMME, 0);

    class_addmethod(panner_tilde_class, (t_method)panner_tilde_set, gensym("yaw"), A_GIMME, 0);
    class_addmethod(panner_tilde_class, (t_method)panner_tilde_set, gensym("pitch"), A_GIMME, 0);
    class_addmethod(panner_tilde_class, (t_method)panner_tilde_set, gensym("roll"), A_GIMME, 0);

    class_addmethod(panner_tilde_class, (t_method)panner_tilde_set, gensym("flipYaw"), A_GIMME, 0);
    class_addmethod(panner_tilde_class, (t_method)panner_tilde_set, gensym("flipPitch"), A_GIMME, 0);
    class_addmethod(panner_tilde_class, (t_method)panner_tilde_set, gensym("flipRoll"), A_GIMME, 0);
}
