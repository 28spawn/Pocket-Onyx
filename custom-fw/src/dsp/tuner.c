/* SPDX-License-Identifier: GPL-3.0-only */
/* Copyright (C) 2026 The Onyx Authors (@28spawn) */
/* Integer YIN tuner ported from Hügelton Instruments' Pendel pd_tuner.c. */

#include <math.h>
#include "pa_ui.h"
#include "pa_config.h"
#include "fixedpoint.h"

#define TUNER_FS 44100u
#define TUNER_DEC 4u
#define TUNER_N 1024u
#define TUNER_WIN 512u
#define TUNER_MAXLAG 440u
#define TUNER_HOLD_BLOCKS 2756u
#define TUNER_LEVEL_MIN 128
#define TUNER_SCALE 1023
#define TUNER_THR_NUM 18u
#define TUNER_THR_DEN 100u
#define TUNER_LOG2_C0 198663
#define TUNER_LP_A ((int32_t)(4096u * 9425u / (TUNER_FS + 9425u)))

void pa_tuner_init(pa_tuner_state_t *t)
{
    if (!t) return;
    t->active = 0;
    t->mute_output = 0;
    t->ref_a4_hz = 440u;
    t->bypass_volume = 100u;
    t->input_level_dots = 0u;
    t->signal_locked = 0u;
    t->held = 0u;
    t->note_index = 4u;
    t->octave = 2;
    t->cents = 0;
    t->cents_disp = 0;
    t->cents_q4 = 0;
    t->freq_tenths_hz = 824u;
    t->confidence = 0u;
    t->hold_blocks = 0u;
    t->quiet_blocks = 0u;
    t->dec_acc = 0;
    t->lp1 = 0;
    t->lp2 = 0;
    t->dec_n = 0u;
    t->ring_w = 0u;
    t->det_new = 0u;
    t->det_state = 0u;
    t->det_tau = 1u;
    t->hist_n = 0u;
    t->hist_i = 0u;
    for (uint32_t i = 0; i < PA_TUNER_RING; i++) t->ring[i] = 0;
}

static inline int32_t ring_at(const pa_tuner_state_t *t, uint32_t i)
{
    return t->ring[i & (PA_TUNER_RING - 1u)];
}

static int32_t log2_q16(uint32_t v)
{
    if (!v) return 0;
    int e = 31 - __builtin_clz(v);
    uint32_t m = e > 30 ? v >> (e - 30) : v << (30 - e);
    int32_t r = e << 16;
    for (int b = 15; b >= 0; b--) {
        m = (uint32_t)(((uint64_t)m * m) >> 30);
        if (m >= 2u << 30) {
            m >>= 1;
            r |= 1 << b;
        }
    }
    return r;
}

static uint32_t diff(const int16_t *x, unsigned tau)
{
    uint32_t s = 0u;
    for (unsigned j = 0; j < TUNER_WIN; j++) {
        int32_t d = (int32_t)x[j] - (int32_t)x[j + tau];
        s += (uint32_t)(d * d);
    }
    return s;
}

static uint32_t diff_by(const int16_t *x, unsigned tau)
{
    uint32_t s = 0u;
    for (unsigned j = 0; j < TUNER_WIN; j += 2u) {
        int32_t d = (int32_t)x[j] - (int32_t)x[j + tau];
        s += (uint32_t)(d * d);
    }
    return s;
}

static int32_t vertex_q16(uint32_t a, uint32_t b, uint32_t c)
{
    int64_t num = (int64_t)a - (int64_t)c;
    int64_t den = 2 * ((int64_t)a + (int64_t)c - 2 * (int64_t)b);
    if (den <= 0) return 0;
    while (den > 0x7FFF || num > 0x7FFF || num < -0x7FFF) {
        num >>= 1;
        den >>= 1;
    }
    if (den <= 0) return 0;
    int32_t v = (int32_t)(((int32_t)num * 65536) / (int32_t)den);
    if (v < -32768) v = -32768;
    if (v > 32768) v = 32768;
    return v;
}

#define TUNER_LAG_MAX (TUNER_N - TUNER_WIN - 1u)

static uint32_t valley_q16(const int16_t *x, unsigned centre)
{
    unsigned l = centre;
    uint32_t d = diff(x, l), dl, dr;
    for (int step = 0; step < 6; step++) {
        if (l < 2u || l + 1u > TUNER_LAG_MAX) return 0u;
        dl = diff(x, l - 1u);
        dr = diff(x, l + 1u);
        if (dl < d && dl <= dr) {
            l--;
            d = dl;
        } else if (dr < d) {
            l++;
            d = dr;
        } else {
            return (uint32_t)((int32_t)(l << 16) + vertex_q16(dl, d, dr));
        }
    }
    return 0u;
}

static int tuner_detect(int16_t *x, uint32_t *freq_tenths, int8_t *octave,
                        uint8_t *note_index, int8_t *cents)
{
    int32_t sum = 0;
    int32_t peak = 0;
    for (uint32_t i = 0; i < TUNER_N; i++) sum += x[i];
    int32_t mean = sum / (int32_t)TUNER_N;
    for (uint32_t i = 0; i < TUNER_N; i++) {
        int32_t v = (int32_t)x[i] - mean;
        int32_t a = v < 0 ? -v : v;
        if (a > peak) peak = a;
    }
    if (peak < TUNER_LEVEL_MIN) return 0;

    int32_t s = (TUNER_SCALE << 16) / peak;
    for (uint32_t i = 0; i < TUNER_N; i++)
        x[i] = (int16_t)(((x[i] - mean) * s) >> 16);

    uint64_t cum = 0u;
    uint32_t d1 = 0u, d2 = 0u, d = 0u;
    unsigned tau, t0 = 0u;
    int hit = 0;
    for (tau = 1u; tau <= TUNER_MAXLAG; tau++) {
        d = diff_by(x, tau);
        cum += d;
        if (hit && d >= d1) {
            t0 = tau - 1u;
            break;
        }
        if (!hit && tau >= 2u && (uint64_t)d * tau * TUNER_THR_DEN < (uint64_t)TUNER_THR_NUM * cum)
            hit = 1;
        d2 = d1;
        d1 = d;
    }
    if (!t0 || t0 < 2u) return 0;
    uint32_t per = (uint32_t)((int32_t)(t0 << 16) + vertex_q16(d2, d1, d));

    unsigned n = 1u;
    for (;;) {
        unsigned nmax = (unsigned)(((uint32_t)(TUNER_LAG_MAX - 7u) << 16) / per);
        if (nmax <= n) break;
        unsigned m = 2u * n < nmax ? 2u * n : nmax;
        uint32_t v = valley_q16(x, (unsigned)((m * per + 32768u) >> 16));
        if (!v) break;
        per = v / m;
        n = m;
    }

    uint32_t pf = per * TUNER_DEC;
    int32_t l2 = log2_q16(TUNER_FS) - log2_q16(pf) + (16 << 16) - TUNER_LOG2_C0;
    if (pf < (1u << 16) || l2 <= 0) return 0;
    int32_t c16 = (l2 * 1200) >> 12;
    int32_t note = (c16 + 800) / 1600;
    if (note > 127) return 0;
    int32_t off = c16 - note * 1600;

    uint32_t fs16 = TUNER_FS << 16;
    *freq_tenths = fs16 / pf * 10u + fs16 % pf * 10u / pf;

    /* Convert absolute MIDI pitch to Pocket-Onyx note/octave/cents with the selected A4 reference. */
    const float f_hz = (float)(*freq_tenths) / 10.0f;
    if (f_hz <= 0.0f) return 0;
    return 1;
}

static void tuner_show(pa_tuner_state_t *t, float f_hz)
{
    const float ref = (t->ref_a4_hz >= 430u && t->ref_a4_hz <= 450u) ? (float)t->ref_a4_hz : 440.0f;
    const float semis = 12.0f * (logf(f_hz / ref) * 1.44269504f);
    int midi = 69 + (int)floorf(semis + 0.5f);
    float cents = (semis - (float)(midi - 69)) * 100.0f;

    if (t->signal_locked) {
        const int cur_midi = ((int)t->octave + 1) * 12 + (int)t->note_index;
        if (midi != cur_midi) {
            const float c_cur = (semis - (float)(cur_midi - 69)) * 100.0f;
            if (c_cur > -62.0f && c_cur < 62.0f) {
                midi = cur_midi;
                cents = c_cur;
            }
        }
    }
    if (cents > 50.0f) cents = 50.0f;
    if (cents < -50.0f) cents = -50.0f;
    if (midi < 0) midi = 0;
    t->note_index = (uint8_t)(midi % 12);
    t->octave = (int8_t)(midi / 12 - 1);
    t->cents = (int8_t)(cents >= 0.0f ? cents + 0.5f : cents - 0.5f);
    t->freq_tenths_hz = (uint16_t)(f_hz * 10.0f + 0.5f);
    t->signal_locked = 1u;
    t->held = 0u;
}

static float median5(const float *h, uint8_t n)
{
    float a[5];
    for (uint8_t i = 0; i < n; i++) a[i] = h[i];
    for (uint8_t i = 1u; i < n; i++) {
        float v = a[i];
        int j = (int)i - 1;
        while (j >= 0 && a[j] > v) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = v;
    }
    return a[n / 2u];
}

static void tuner_commit(pa_tuner_state_t *t, float f_hz)
{
    if (f_hz <= 0.0f) {
        if (t->confidence > 0u) t->confidence--;
        return;
    }
    t->hist[t->hist_i] = f_hz;
    t->hist_i = (uint8_t)((t->hist_i + 1u) % 5u);
    if (t->hist_n < 5u) t->hist_n++;

    const uint8_t prev_i = (uint8_t)((t->hist_i + 4u) % 5u);
    const uint8_t prev2_i = (uint8_t)((t->hist_i + 3u) % 5u);
    int agree = 0;
    if (t->hist_n >= 2u) {
        const float a = t->hist[prev_i], b = t->hist[prev2_i];
        const float r = a > b ? a / b : b / a;
        agree = r < 1.05f;
    }
    if (agree) {
        if (t->confidence < 32u) t->confidence++;
    } else if (t->confidence > 0u) {
        t->confidence = t->confidence > 1u ? 1u : 0u;
    }
    if (t->hist_n == 1u || t->confidence >= 2u ||
        (t->signal_locked && t->confidence >= 1u))
        tuner_show(t, t->signal_locked ? t->hist[(t->hist_i + 4u) % 5u] :
                                         median5(t->hist, t->hist_n));
}

void pa_tuner_process_block(pa_tuner_state_t *t, int32_t *buf, int n)
{
    if (!t || !t->active) return;

    int32_t peak = 0;
    int32_t bypass_gain_q21 = (int32_t)(((uint64_t)t->bypass_volume * PA_Q21_ONE) / 100u);

    for (int i = 0; i < n; i++) {
        int32_t x = buf[i];
        int32_t abs_x = x < 0 ? -x : x;
        if (abs_x > peak) peak = abs_x;

        int32_t input = (x / 64) * 16;
        t->lp1 += ((input - t->lp1) * TUNER_LP_A) >> 12;
        t->lp2 += ((t->lp1 - t->lp2) * TUNER_LP_A) >> 12;
        t->dec_acc += t->lp2;
        if (++t->dec_n >= TUNER_DEC) {
            int32_t v = t->dec_acc / (16 * (int32_t)TUNER_DEC);
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            t->ring[t->ring_w & (PA_TUNER_RING - 1u)] = (int16_t)v;
            t->ring_w++;
            t->det_new++;
            t->dec_acc = 0;
            t->dec_n = 0u;
        }
        buf[i] = q21_mul(x, bypass_gain_q21);
    }

    uint32_t dots = (uint32_t)peak >> 16;
    if (dots > 7u) dots = 7u;
    t->input_level_dots = (uint8_t)dots;

    const int active_sig = peak >= 500;
    if (active_sig) {
        t->quiet_blocks = 0u;
        t->held = 0u;
        t->hold_blocks = 0u;
    } else if (t->quiet_blocks < 65535u) {
        t->quiet_blocks++;
    }

    if (active_sig && t->det_state == 0u && t->ring_w >= TUNER_N &&
        t->det_new >= TUNER_N) {
        t->det_new = 0u;
        t->det_state = 1u;

        int16_t frame[TUNER_N];
        const uint32_t base = t->ring_w - TUNER_N;
        for (uint32_t i = 0; i < TUNER_N; i++)
            frame[i] = (int16_t)ring_at(t, base + i);

        uint32_t freq10 = 0u;
        int8_t octave = 0;
        uint8_t note = 0;
        int8_t cents = 0;
        if (tuner_detect(frame, &freq10, &octave, &note, &cents))
            tuner_commit(t, (float)freq10 / 10.0f);
        else
            tuner_commit(t, 0.0f);
        t->det_state = 0u;
    }

    if (!active_sig && t->quiet_blocks > 70u && t->signal_locked) {
        if (!t->held) {
            t->held = 1u;
            t->hold_blocks = 0u;
        }
        if (t->hold_blocks < 65535u) t->hold_blocks++;
        if (t->hold_blocks >= TUNER_HOLD_BLOCKS) {
            t->signal_locked = 0u;
            t->held = 0u;
            t->confidence = 0u;
            t->hist_n = 0u;
            t->hist_i = 0u;
        }
    } else if (!t->signal_locked && !active_sig && t->quiet_blocks > 70u) {
        t->confidence = 0u;
        t->hist_n = 0u;
        t->hist_i = 0u;
    }
}

void pa_tuner_ui_tick(pa_tuner_state_t *t)
{
    if (!t) return;
    static uint8_t s_prev_locked, s_prev_note;
    const int32_t dq = (int32_t)t->cents * 16 - t->cents_q4;
    if (!t->signal_locked || !s_prev_locked || t->note_index != s_prev_note ||
        dq > 160 || dq < -160)
        t->cents_q4 = (int16_t)((int32_t)t->cents * 16);
    else
        t->cents_q4 = (int16_t)(t->cents_q4 + (dq >> 2));
    s_prev_locked = t->signal_locked;
    s_prev_note = t->note_index;
    t->cents_disp = (int8_t)((t->cents_q4 + (t->cents_q4 >= 0 ? 8 : -8)) / 16);
}
