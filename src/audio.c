#if !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L
#endif

#include "audio.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wpedantic"
#if defined(__clang__)
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#endif

#if defined(__APPLE__)
#define MA_NO_RUNTIME_LINKING
#endif
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_WAV
#define MA_NO_FLAC
#define MA_NO_MP3
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#define MA_NO_GENERATION
#define MA_NO_STDIO
#define MA_API static
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MARKEE_AUDIO_SAMPLE_RATE 44100U
#define MARKEE_AUDIO_VOICES      4
#define MARKEE_AUDIO_QUEUE_CAP   16

static const MarkeeAlertInfo ALERT_INFO[MARKEE_ALERT_COUNT] = {
    {1, "ding",  "Warm single desk-bell ding",          650},
    {2, "chime", "Gentle two-note ascending chime",     850},
    {3, "bell",  "Soft three-note sparkling bell triad", 1050},
};

typedef struct {
    int id;
    uint8_t volume;
} AlertRequest;

typedef struct {
    bool active;
    size_t cursor;
    float volume;
} AlertVoice;

typedef struct {
    int16_t *pcm;
    size_t frames;
    size_t cursor;
    float volume;
    bool active;
} MelodyVoice;

struct MarkeeAudio {
    pthread_mutex_t lock;
    pthread_mutex_t mix_lock;
    ma_device device;
    bool device_initialized;
    bool ready;
    bool mix_muted;

    int16_t *alert_pcm[MARKEE_ALERT_COUNT];
    size_t alert_frames[MARKEE_ALERT_COUNT];
    AlertVoice voices[MARKEE_ALERT_COUNT][MARKEE_AUDIO_VOICES];
    int next_voice[MARKEE_ALERT_COUNT];

    AlertRequest queue[MARKEE_AUDIO_QUEUE_CAP];
    size_t q_head;
    size_t q_tail;
    size_t q_count;

    /* Pending custom melody PCM (installed on main thread in audio_tick) */
    int16_t *pending_melody_pcm;
    size_t pending_melody_frames;
    unsigned int pending_melody_sr;
    uint8_t pending_melody_vol;
    MelodyVoice melody;

    /* Native OS system sound callback + pending request (drained on main thread in audio_tick) */
    MarkeeSystemSoundFn sys_sound_fn;
    void *sys_sound_user;
    char pending_sys_sound[32];
    uint8_t pending_sys_vol;
    bool temp_muted;

    uint64_t trigger_count;
    int last_alert_id;
    uint8_t last_volume;
};

static void audio_data_callback(ma_device *device, void *output, const void *input, ma_uint32 frame_count) {
    (void)input;
    int16_t *out = (int16_t *)output;
    memset(out, 0, (size_t)frame_count * sizeof(int16_t));

    MarkeeAudio *audio = (MarkeeAudio *)device->pUserData;
    if (!audio) return;

    pthread_mutex_lock(&audio->mix_lock);
    if (audio->mix_muted) {
        pthread_mutex_unlock(&audio->mix_lock);
        return;
    }

    for (ma_uint32 f = 0; f < frame_count; f++) {
        float acc = 0.0f;

        for (int i = 0; i < MARKEE_ALERT_COUNT; i++) {
            const int16_t *pcm = audio->alert_pcm[i];
            size_t total = audio->alert_frames[i];
            if (!pcm || total == 0) continue;
            for (int v = 0; v < MARKEE_AUDIO_VOICES; v++) {
                AlertVoice *av = &audio->voices[i][v];
                if (!av->active) continue;
                acc += (float)pcm[av->cursor++] * av->volume;
                if (av->cursor >= total) {
                    av->active = false;
                }
            }
        }

        if (audio->melody.active && audio->melody.pcm && audio->melody.cursor < audio->melody.frames) {
            acc += (float)audio->melody.pcm[audio->melody.cursor++] * audio->melody.volume;
            if (audio->melody.cursor >= audio->melody.frames) {
                audio->melody.active = false;
            }
        }

        if (acc > 32767.0f) acc = 32767.0f;
        if (acc < -32768.0f) acc = -32768.0f;
        out[f] = (int16_t)acc;
    }
    pthread_mutex_unlock(&audio->mix_lock);
}

const MarkeeAlertInfo *audio_get_alert_info(int id) {
    if (id < 1 || id > MARKEE_ALERT_COUNT) return NULL;
    return &ALERT_INFO[id - 1];
}

int audio_parse_alert_id(const char *s) {
    if (!s) return 0;
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
    if (len == 0 || len >= 32) return 0;

    char tok[32];
    memcpy(tok, s, len);
    tok[len] = '\0';

    /* Match numeric ID "1".."3" */
    if (len == 1 && tok[0] >= '1' && tok[0] <= '0' + MARKEE_ALERT_COUNT) {
        return tok[0] - '0';
    }
    /* Match friendly names ("ding", "chime", "bell") */
    for (int i = 0; i < MARKEE_ALERT_COUNT; i++) {
        if (strcasecmp(tok, ALERT_INFO[i].name) == 0) {
            return ALERT_INFO[i].id;
        }
    }
    return 0;
}

const char *audio_parse_system_sound(const char *s) {
    static const char *const SYS_SOUNDS[] = {
        "Basso", "Blow", "Bottle", "Frog", "Funk", "Glass", "Hero",
        "Morse", "Ping", "Pop", "Purr", "Sosumi", "Submarine", "Tink",
    };
    if (!s) return NULL;
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
    if (len == 0 || len >= 32) return NULL;

    char tok[32];
    memcpy(tok, s, len);
    tok[len] = '\0';
    for (size_t i = 0; i < sizeof(SYS_SOUNDS) / sizeof(SYS_SOUNDS[0]); i++) {
        if (strcasecmp(tok, SYS_SOUNDS[i]) == 0) {
            return SYS_SOUNDS[i];
        }
    }
    return NULL;
}

/* --- Procedural synthesis of gentle, musical notification sounds --- */

static double raised_cosine_attack(double t, double attack_sec) {
    if (t <= 0.0) return 0.0;
    if (t >= attack_sec) return 1.0;
    return 0.5 * (1.0 - cos(M_PI * t / attack_sec));
}

/* Add a bell/celesta note into buf[0..n) starting at start_sec.
 * Combines a slightly detuned fundamental pair (natural acoustic shimmer)
 * with harmonic and subtle modal bell overtones whose decay times shorten
 * progressively with frequency. */
static void add_bell_note(double *buf, size_t n, double sr,
                          double start_sec, double freq_hz, double gain,
                          double decay_sec, double attack_sec,
                          double h2_amp, double bell_modal_amp,
                          double h3_amp, double h4_amp, double detune_hz) {
    size_t start_idx = (size_t)llround(start_sec * sr);
    if (start_idx >= n) return;

    const double two_pi = 2.0 * M_PI;
    for (size_t i = start_idx; i < n; i++) {
        double t = (double)(i - start_idx) / sr;
        double env_atk = raised_cosine_attack(t, attack_sec);

        double f_env = exp(-t / decay_sec);
        double fundamental = 0.5 * sin(two_pi * (freq_hz - detune_hz) * t) +
                             0.5 * sin(two_pi * (freq_hz + detune_hz) * t);

        double sample = fundamental * f_env;

        if (h2_amp > 0.0) {
            sample += h2_amp * sin(two_pi * (2.0 * freq_hz) * t) *
                      exp(-t / (decay_sec * 0.44));
        }
        if (bell_modal_amp > 0.0) {
            /* 2.756 is the second circular-plate / chime modal ratio: adds subtle bell warmth */
            sample += bell_modal_amp * sin(two_pi * (2.756 * freq_hz) * t) *
                      exp(-t / (decay_sec * 0.19));
        }
        if (h3_amp > 0.0) {
            sample += h3_amp * sin(two_pi * (3.0 * freq_hz) * t) *
                      exp(-t / (decay_sec * 0.22));
        }
        if (h4_amp > 0.0) {
            sample += h4_amp * sin(two_pi * (4.0 * freq_hz) * t) *
                      exp(-t / (decay_sec * 0.13));
        }

        buf[i] += gain * env_atk * sample;
    }
}

/* Apply a 45 ms raised-cosine tail fade-out, peak-normalize to -6 dBFS, and quantize to int16. */
static bool finalize_mix_to_pcm(double *mix, size_t n, unsigned int sr,
                                int16_t **out_samples, size_t *out_frame_count,
                                unsigned int *out_sample_rate) {
    size_t fade_out = (size_t)(sr * 45U / 1000U);
    if (fade_out > n / 4) fade_out = n / 4;
    for (size_t i = 0; i < fade_out; i++) {
        double frac = (double)(i + 1) / (double)fade_out;
        mix[n - fade_out + i] *= 0.5 * (1.0 + cos(M_PI * frac));
    }

    double peak = 0.0;
    for (size_t i = 0; i < n; i++) {
        double a = fabs(mix[i]);
        if (a > peak) peak = a;
    }
    double scale = (peak > 1e-9) ? (0.50 / peak) : 0.0;

    int16_t *pcm = malloc(n * sizeof(int16_t));
    if (!pcm) {
        free(mix);
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        double v = mix[i] * scale * 32767.0;
        if (v > 32767.0) v = 32767.0;
        if (v < -32767.0) v = -32767.0;
        pcm[i] = (int16_t)llround(v);
    }

    free(mix);
    *out_samples = pcm;
    *out_frame_count = n;
    *out_sample_rate = sr;
    return true;
}

bool audio_synthesize_pcm(int id, int16_t **out_samples, size_t *out_frame_count,
                          unsigned int *out_sample_rate) {
    const MarkeeAlertInfo *info = audio_get_alert_info(id);
    if (!info || !out_samples || !out_frame_count || !out_sample_rate) return false;

    const unsigned int sr = MARKEE_AUDIO_SAMPLE_RATE;
    const size_t n = (size_t)((uint64_t)sr * (uint64_t)info->duration_ms / 1000U);
    if (n == 0) return false;

    double *mix = calloc(n, sizeof(double));
    if (!mix) return false;

    switch (id) {
        case 1:
            /* "ding": Single clear, warm desk-bell / glass celesta note (G5 = 783.99 Hz) */
            add_bell_note(mix, n, (double)sr,
                          0.000, 783.99, 1.00,
                          0.21, 0.0035,
                          0.28, 0.075, 0.09, 0.00, 0.60);
            break;

        case 2:
            /* "chime": Gentle two-note ascending perfect fifth (C5 -> G5), warm marimba/vibe timbre */
            add_bell_note(mix, n, (double)sr,
                          0.000, 523.25, 0.85,
                          0.24, 0.0050,
                          0.22, 0.00, 0.06, 0.00, 0.40);
            add_bell_note(mix, n, (double)sr,
                          0.145, 783.99, 1.00,
                          0.26, 0.0045,
                          0.25, 0.03, 0.07, 0.00, 0.55);
            break;

        case 3:
            /* "bell": Soft three-note ascending major triad (D5 -> F#5 -> A5), sparkling wind-chime */
            add_bell_note(mix, n, (double)sr,
                          0.000, 587.33, 0.78,
                          0.25, 0.0035,
                          0.28, 0.060, 0.05, 0.055, 0.55);
            add_bell_note(mix, n, (double)sr,
                          0.105, 739.99, 0.88,
                          0.26, 0.0035,
                          0.30, 0.065, 0.05, 0.060, 0.65);
            add_bell_note(mix, n, (double)sr,
                          0.210, 880.00, 1.00,
                          0.31, 0.0035,
                          0.30, 0.065, 0.05, 0.065, 0.75);
            break;

        default:
            free(mix);
            return false;
    }

    return finalize_mix_to_pcm(mix, n, sr, out_samples, out_frame_count, out_sample_rate);
}

static bool parse_note_freq(const char *tok, double *out_hz, bool *out_rest) {
    *out_hz = 0.0;
    *out_rest = false;
    if (!tok || !*tok) return false;
    if ((tok[0] == 'R' || tok[0] == 'r' || tok[0] == '-') && tok[1] == '\0') {
        *out_rest = true;
        return true;
    }
    int semi = -1;
    switch (toupper((unsigned char)tok[0])) {
        case 'C': semi = 0; break;
        case 'D': semi = 2; break;
        case 'E': semi = 4; break;
        case 'F': semi = 5; break;
        case 'G': semi = 7; break;
        case 'A': semi = 9; break;
        case 'B': semi = 11; break;
        default: return false;
    }
    const char *p = tok + 1;
    if (*p == '#') { semi++; p++; }
    else if (*p == 'b' || *p == 'B') { semi--; p++; }
    if (!isdigit((unsigned char)*p) || p[1] != '\0') return false;
    int oct = *p - '0';
    if (oct < 2 || oct > 7) return false;
    int midi = (oct + 1) * 12 + semi;
    *out_hz = 440.0 * pow(2.0, (double)(midi - 69) / 12.0);
    return true;
}

bool audio_synthesize_melody_pcm(const char *melody, int16_t **out_samples,
                                 size_t *out_frame_count, unsigned int *out_sample_rate) {
    if (!melody || !*melody || !out_samples || !out_frame_count || !out_sample_rate) return false;

    typedef struct {
        double hz;
        bool rest;
        int dur_ms;
    } MelodyNote;

    MelodyNote notes[32];
    size_t count = 0;
    int total_ms = 0;

    const char *p = melody;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (!*p) break;
        if (count >= 32) return false;

        const char *end = p;
        while (*end && *end != ',' && !isspace((unsigned char)*end)) end++;
        size_t len = (size_t)(end - p);
        if (len == 0 || len >= 24) return false;

        char tok[24];
        memcpy(tok, p, len);
        tok[len] = '\0';
        p = end;

        int dur_ms = 160;
        char *colon = strchr(tok, ':');
        if (colon) {
            *colon = '\0';
            char *dend = NULL;
            long d = strtol(colon + 1, &dend, 10);
            if (dend == colon + 1 || *dend != '\0' || d < 30 || d > 2000) return false;
            dur_ms = (int)d;
        }

        double hz = 0.0;
        bool rest = false;
        if (!parse_note_freq(tok, &hz, &rest)) return false;

        notes[count].hz = hz;
        notes[count].rest = rest;
        notes[count].dur_ms = dur_ms;
        count++;
        total_ms += dur_ms;
        if (total_ms > 5000) return false;
    }

    if (count == 0) return false;

    const unsigned int sr = MARKEE_AUDIO_SAMPLE_RATE;
    const int tail_ms = 260;
    const size_t n = (size_t)((uint64_t)sr * (uint64_t)(total_ms + tail_ms) / 1000U);
    double *mix = calloc(n, sizeof(double));
    if (!mix) return false;

    double cursor_sec = 0.0;
    for (size_t i = 0; i < count; i++) {
        double dur_sec = (double)notes[i].dur_ms / 1000.0;
        if (!notes[i].rest) {
            double decay = dur_sec * 1.1;
            if (decay < 0.14) decay = 0.14;
            if (decay > 0.35) decay = 0.35;
            add_bell_note(mix, n, (double)sr, cursor_sec, notes[i].hz, 0.90,
                          decay, 0.004, 0.25, 0.04, 0.06, 0.00, 0.50);
        }
        cursor_sec += dur_sec;
    }

    return finalize_mix_to_pcm(mix, n, sr, out_samples, out_frame_count, out_sample_rate);
}

MarkeeAudio *audio_create(bool open_device) {
    MarkeeAudio *audio = calloc(1, sizeof(*audio));
    if (!audio) return NULL;

    if (pthread_mutex_init(&audio->lock, NULL) != 0) {
        free(audio);
        return NULL;
    }
    if (pthread_mutex_init(&audio->mix_lock, NULL) != 0) {
        pthread_mutex_destroy(&audio->lock);
        free(audio);
        return NULL;
    }

    if (!open_device) {
        return audio;
    }

    bool all_loaded = true;
    for (int i = 0; i < MARKEE_ALERT_COUNT; i++) {
        int16_t *pcm = NULL;
        size_t frames = 0;
        unsigned int sr = 0;
        if (!audio_synthesize_pcm(i + 1, &pcm, &frames, &sr) || sr != MARKEE_AUDIO_SAMPLE_RATE) {
            free(pcm);
            all_loaded = false;
            break;
        }
        audio->alert_pcm[i] = pcm;
        audio->alert_frames[i] = frames;
    }

    if (!all_loaded) {
        fprintf(stderr, "Failed to load synthesized alert sounds\n");
        return audio;
    }

    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_s16;
    cfg.playback.channels = 1;
    cfg.sampleRate = MARKEE_AUDIO_SAMPLE_RATE;
    cfg.dataCallback = audio_data_callback;
    cfg.pUserData = audio;

    if (ma_device_init(NULL, &cfg, &audio->device) != MA_SUCCESS) {
        fprintf(stderr, "Audio device unavailable; alert sounds will be silent\n");
        return audio;
    }
    audio->device_initialized = true;

    if (ma_device_start(&audio->device) != MA_SUCCESS) {
        ma_device_uninit(&audio->device);
        audio->device_initialized = false;
        fprintf(stderr, "Audio device unavailable; alert sounds will be silent\n");
        return audio;
    }

    audio->ready = true;
    return audio;
}

void audio_destroy(MarkeeAudio *audio) {
    if (!audio) return;

    if (audio->device_initialized) {
        ma_device_uninit(&audio->device);
        audio->device_initialized = false;
    }

    for (int i = 0; i < MARKEE_ALERT_COUNT; i++) {
        free(audio->alert_pcm[i]);
        audio->alert_pcm[i] = NULL;
        audio->alert_frames[i] = 0;
    }

    free(audio->melody.pcm);
    audio->melody.pcm = NULL;
    audio->melody.frames = 0;
    audio->melody.active = false;

    free(audio->pending_melody_pcm);
    audio->pending_melody_pcm = NULL;

    pthread_mutex_destroy(&audio->mix_lock);
    pthread_mutex_destroy(&audio->lock);
    free(audio);
}

void audio_set_system_sound_handler(MarkeeAudio *audio, MarkeeSystemSoundFn fn, void *user) {
    if (!audio) return;
    pthread_mutex_lock(&audio->lock);
    audio->sys_sound_fn = fn;
    audio->sys_sound_user = user;
    pthread_mutex_unlock(&audio->lock);
}

void audio_set_temp_muted(MarkeeAudio *audio, bool muted) {
    if (!audio) return;
    pthread_mutex_lock(&audio->lock);
    audio->temp_muted = muted;
    if (muted) {
        audio->q_count = 0;
        audio->q_head = audio->q_tail = 0;
        audio->pending_sys_sound[0] = '\0';
        free(audio->pending_melody_pcm);
        audio->pending_melody_pcm = NULL;
        audio->pending_melody_frames = 0;
    }
    pthread_mutex_unlock(&audio->lock);

    pthread_mutex_lock(&audio->mix_lock);
    audio->mix_muted = muted;
    if (muted) {
        for (int i = 0; i < MARKEE_ALERT_COUNT; i++) {
            for (int v = 0; v < MARKEE_AUDIO_VOICES; v++) {
                audio->voices[i][v].active = false;
            }
        }
        audio->melody.active = false;
    }
    pthread_mutex_unlock(&audio->mix_lock);
}

bool audio_trigger_system(MarkeeAudio *audio, const char *name, uint8_t volume,
                          bool *out_played) {
    if (out_played) *out_played = false;
    const char *canon = audio_parse_system_sound(name);
    if (!canon) return false;
    if (volume > 100) volume = 100;
    if (!audio) return true;

    pthread_mutex_lock(&audio->lock);
    audio->trigger_count++;
    audio->last_alert_id = 0;
    audio->last_volume = volume;
    if (audio->ready && !audio->temp_muted && audio->sys_sound_fn) {
        snprintf(audio->pending_sys_sound, sizeof(audio->pending_sys_sound), "%s", canon);
        audio->pending_sys_vol = volume;
        if (out_played) *out_played = true;
    }
    pthread_mutex_unlock(&audio->lock);
    return true;
}

bool audio_is_ready(const MarkeeAudio *audio) {
    if (!audio) return false;
    return audio->ready;
}

bool audio_trigger(MarkeeAudio *audio, int id, uint8_t volume) {
    if (!audio || id < 1 || id > MARKEE_ALERT_COUNT) return false;
    if (volume > 100) volume = 100;

    pthread_mutex_lock(&audio->lock);
    audio->trigger_count++;
    audio->last_alert_id = id;
    audio->last_volume = volume;

    bool queued = false;
    if (audio->ready && !audio->temp_muted) {
        if (audio->q_count == MARKEE_AUDIO_QUEUE_CAP) {
            /* Drop oldest pending trigger if flooded */
            audio->q_head = (audio->q_head + 1) % MARKEE_AUDIO_QUEUE_CAP;
            audio->q_count--;
        }
        audio->queue[audio->q_tail].id = id;
        audio->queue[audio->q_tail].volume = volume;
        audio->q_tail = (audio->q_tail + 1) % MARKEE_AUDIO_QUEUE_CAP;
        audio->q_count++;
        queued = true;
    }
    pthread_mutex_unlock(&audio->lock);
    return queued;
}

bool audio_trigger_melody(MarkeeAudio *audio, const char *melody, uint8_t volume,
                          bool *out_played) {
    if (out_played) *out_played = false;
    if (!melody || !*melody) return false;
    if (volume > 100) volume = 100;

    int16_t *pcm = NULL;
    size_t frames = 0;
    unsigned int sr = 0;
    if (!audio_synthesize_melody_pcm(melody, &pcm, &frames, &sr)) {
        return false;
    }
    if (!audio) {
        free(pcm);
        return true;
    }

    pthread_mutex_lock(&audio->lock);
    audio->trigger_count++;
    audio->last_alert_id = 0;
    audio->last_volume = volume;
    if (audio->ready && !audio->temp_muted) {
        free(audio->pending_melody_pcm);
        audio->pending_melody_pcm = pcm;
        audio->pending_melody_frames = frames;
        audio->pending_melody_sr = sr;
        audio->pending_melody_vol = volume;
        if (out_played) *out_played = true;
    } else {
        free(pcm);
    }
    pthread_mutex_unlock(&audio->lock);
    return true;
}

void audio_tick(MarkeeAudio *audio) {
    if (!audio || !audio->ready) return;

    AlertRequest batch[MARKEE_AUDIO_QUEUE_CAP];
    size_t count = 0;
    int16_t *mel_pcm = NULL;
    size_t mel_frames = 0;
    unsigned int mel_sr = 0;
    uint8_t mel_vol = 100;
    char sys_name[32] = {0};
    uint8_t sys_vol = 100;
    MarkeeSystemSoundFn sys_fn = NULL;
    void *sys_user = NULL;

    pthread_mutex_lock(&audio->lock);
    while (audio->q_count > 0 && count < MARKEE_AUDIO_QUEUE_CAP) {
        batch[count++] = audio->queue[audio->q_head];
        audio->q_head = (audio->q_head + 1) % MARKEE_AUDIO_QUEUE_CAP;
        audio->q_count--;
    }
    if (audio->pending_melody_pcm) {
        mel_pcm = audio->pending_melody_pcm;
        mel_frames = audio->pending_melody_frames;
        mel_sr = audio->pending_melody_sr;
        mel_vol = audio->pending_melody_vol;
        audio->pending_melody_pcm = NULL;
        audio->pending_melody_frames = 0;
    }
    if (audio->pending_sys_sound[0] && audio->sys_sound_fn) {
        snprintf(sys_name, sizeof(sys_name), "%s", audio->pending_sys_sound);
        sys_vol = audio->pending_sys_vol;
        sys_fn = audio->sys_sound_fn;
        sys_user = audio->sys_sound_user;
        audio->pending_sys_sound[0] = '\0';
    }
    bool muted = audio->temp_muted;
    pthread_mutex_unlock(&audio->lock);

    if (muted) {
        free(mel_pcm);
        return;
    }
    if (sys_name[0] && sys_fn) {
        sys_fn(sys_name, sys_vol, sys_user);
    }

    if (mel_pcm) {
        int16_t *old_pcm = NULL;
        pthread_mutex_lock(&audio->mix_lock);
        old_pcm = audio->melody.pcm;
        if (mel_sr == MARKEE_AUDIO_SAMPLE_RATE && mel_frames > 0) {
            audio->melody.pcm = mel_pcm;
            audio->melody.frames = mel_frames;
            audio->melody.cursor = 0;
            audio->melody.volume = (float)mel_vol / 100.0f;
            audio->melody.active = true;
            mel_pcm = NULL;
        } else {
            audio->melody.pcm = NULL;
            audio->melody.frames = 0;
            audio->melody.active = false;
        }
        pthread_mutex_unlock(&audio->mix_lock);
        free(old_pcm);
        free(mel_pcm);
    }

    if (count > 0) {
        pthread_mutex_lock(&audio->mix_lock);
        for (size_t k = 0; k < count; k++) {
            int idx = batch[k].id - 1;
            if (idx < 0 || idx >= MARKEE_ALERT_COUNT || !audio->alert_pcm[idx]) continue;

            /* Prefer an idle voice so rapid consecutive alerts ring out smoothly together */
            int chosen = -1;
            for (int v = 0; v < MARKEE_AUDIO_VOICES; v++) {
                int cand = (audio->next_voice[idx] + v) % MARKEE_AUDIO_VOICES;
                if (!audio->voices[idx][cand].active) {
                    chosen = cand;
                    break;
                }
            }
            if (chosen < 0) {
                chosen = audio->next_voice[idx];
            }
            audio->next_voice[idx] = (chosen + 1) % MARKEE_AUDIO_VOICES;

            audio->voices[idx][chosen].active = true;
            audio->voices[idx][chosen].cursor = 0;
            audio->voices[idx][chosen].volume = (float)batch[k].volume / 100.0f;
        }
        pthread_mutex_unlock(&audio->mix_lock);
    }
}

uint64_t audio_get_trigger_count(const MarkeeAudio *audio) {
    if (!audio) return 0;
    pthread_mutex_lock((pthread_mutex_t *)&audio->lock);
    uint64_t c = audio->trigger_count;
    pthread_mutex_unlock((pthread_mutex_t *)&audio->lock);
    return c;
}

int audio_get_last_alert_id(const MarkeeAudio *audio) {
    if (!audio) return 0;
    pthread_mutex_lock((pthread_mutex_t *)&audio->lock);
    int id = audio->last_alert_id;
    pthread_mutex_unlock((pthread_mutex_t *)&audio->lock);
    return id;
}

uint8_t audio_get_last_volume(const MarkeeAudio *audio) {
    if (!audio) return 0;
    pthread_mutex_lock((pthread_mutex_t *)&audio->lock);
    uint8_t v = audio->last_volume;
    pthread_mutex_unlock((pthread_mutex_t *)&audio->lock);
    return v;
}
