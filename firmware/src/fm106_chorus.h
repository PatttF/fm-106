/* SPDX-License-Identifier: GPL-3.0-only */
/* FM-106: Roland MN3009 BBD Stereo Chorus & Analog Jack Board Emulation
 * Replicates the hardware:
 * - Dual 256-stage Panasonic MN3009 BBD fractional delay lines driven by MN3101 clocking
 * - Dual-filter topology (matching ngspice 2SA1015 transistor stages):
 *     Pre-BBD anti-aliasing 2nd-order Butterworth biquad (9,661 Hz) + 20 kHz tilt pole
 *     Post-BBD reconstruction 2nd-order Butterworth biquad (9,661 Hz) + 20 kHz tilt pole
 *     Plus clock-rate-dependent MN3009 CTE HF tilt & gain modulation (~1.4 dB stereo see-saw)
 * - MN3009 soft input saturation (Padé [3/2] tanh, zero <math.h> dependency)
 * - Jack Board analog output stage (17.5 kHz 1-pole TPT line driver & RF suppression model):
 *     Models op-amp summing feedback caps, output transistor slew, RF bypass caps and cable loading,
 *     providing the signature natural analog high-end smoothness across both Dry and Wet modes.
 * - LFO frequencies & hardware-calibrated modulation sweeps (at 44.1 kHz, center 3.30 ms = 145.53 samples):
 *     Chorus I:    0.514 Hz, depth ±2.13 ms (93.93 samples, 1.17 ms - 5.43 ms, antiphase)
 *     Chorus II:   0.863 Hz, depth ±1.85 ms (81.59 samples, 1.45 ms - 5.15 ms, antiphase)
 *     Chorus I+II: 9.750 Hz, depth ±0.236 ms (10.41 samples, 3.06 ms - 3.54 ms, in-phase Leslie vibrato)
 * - Per-BBD analog tolerance trim (±1.5% delay, ±4% gain) so L/R never collapse at LFO zero-crossing
 * - Click-free 5 ms crossfade on OFF <-> ON and smooth depth slew across mode switches
 * - 4-point Hermite cubic interpolation for C1-continuous fractional delay taps (zero zipper noise)
 * - Calibrated IC6 summer gains (kDry = 0.863, kWet = 1.257 = 21209 : 30892 in Q15) */
#pragma once
#include <stdint.h>
#include "fm106_tables.h"
#include "fm106_osc.h"
#include "fm106_vcf.h"

#define FM106_CHORUS_LEN 1024u
#define FM106_CHORUS_MASK (FM106_CHORUS_LEN - 1u)

enum {
    FM106_CHORUS_OFF = 0,
    FM106_CHORUS_I = 1,
    FM106_CHORUS_II = 2,
    FM106_CHORUS_I_II = 3
};

/* 2nd-order Butterworth lowpass biquad (9,661 Hz at 44.1 kHz) + 1-pole 20 kHz tilt
 * in 32-bit float: matches the ngspice 2SA1015 transistor pre/post filter response. */
typedef struct {
    float ic1;
    float ic2;
    float s_tilt;
} fm106_bbd_filter_t;

static inline void fm106_bbd_filter_init(fm106_bbd_filter_t *f)
{
    f->ic1 = 0.0f;
    f->ic2 = 0.0f;
    f->s_tilt = 0.0f;
}

/* 1-pole TPT analog line-driver model (17.5 kHz at 44.1 kHz):
 * Replicates the Jack Board RF bypass caps, op-amp slew and cable loading */
typedef struct {
    float s;
} fm106_analog_stage_t;

static inline void fm106_analog_stage_init(fm106_analog_stage_t *f)
{
    f->s = 0.0f;
}

static inline __attribute__((always_inline)) float fm106_analog_stage_process(fm106_analog_stage_t *f, float in)
{
    /* G = g / (1 + g) ~= 0.749453f for fc = 17.5 kHz at 44.1 kHz */
    float v = 0.749453f * (in - f->s);
    float y = v + f->s;
    f->s = y + v;
    if (__builtin_expect(f->s > -1.0e-15f && f->s < 1.0e-15f, 0)) f->s = 0.0f;
    return y;
}

/* Round-to-nearest float->int */
static inline __attribute__((always_inline)) int32_t fm106_f2i_round(float x)
{
    return (int32_t)(x + (x >= 0.0f ? 0.5f : -0.5f));
}

/* g ~= 0.826078f, a1 ~= 0.351990f in single-precision floating point,
 * cascaded with 1-pole TPT tilt pole (fc ~= 19,845 Hz, G = 0.86327f at 44.1 kHz) */
static inline float fm106_bbd_filter_process(fm106_bbd_filter_t *f, float in)
{
    float v3 = in - f->ic2;
    float v1 = 0.35198975f * f->ic1 + 0.29074097f * v3;
    float v2 = f->ic2 + 0.8260784f * v1;
    f->ic1 = 2.0f * v1 - f->ic1;
    f->ic2 = 2.0f * v2 - f->ic2;
    if (__builtin_expect(f->ic1 > -1.0e-15f && f->ic1 < 1.0e-15f, 0)) f->ic1 = 0.0f;
    if (__builtin_expect(f->ic2 > -1.0e-15f && f->ic2 < 1.0e-15f, 0)) f->ic2 = 0.0f;

    float vt = 0.86327f * (v2 - f->s_tilt);
    float y = vt + f->s_tilt;
    f->s_tilt = y + vt;
    if (__builtin_expect(f->s_tilt > -1.0e-15f && f->s_tilt < 1.0e-15f, 0)) f->s_tilt = 0.0f;
    return y;
}

/* Subtle MN3009 input soft-saturation via Padé [3/2] tanh (zero <math.h>) */
static inline __attribute__((always_inline)) float fm106_bbd_sat(float x)
{
    float u = x * (0.30f / 32768.0f);
    float t;
    if (u > 3.0f) {
        t = 1.0f;
    } else if (u < -3.0f) {
        t = -1.0f;
    } else {
        float u2 = u * u;
        t = (u * (27.0f + u2)) / (27.0f + 9.0f * u2);
    }
    return t * (32768.0f / 0.30f);
}

/* 4-point Hermite interpolation on the single-precision FPU:
 * Exact C1-continuous fractional delay read returning float */
static inline __attribute__((always_inline)) float fm106_hermite_f(float t, float y0, float y1, float y2, float y3)
{
    float c1 = 0.5f * (y2 - y0);
    float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return (((c3 * t + c2) * t + c1) * t) + y1;
}

typedef struct {
    int16_t buf[FM106_CHORUS_LEN];
    uint32_t wr_idx;
    uint32_t lfo_ph;
    uint8_t mode;                /* FM106_CHORUS_* */
    uint8_t active_mode;         /* latched mode while fading out to OFF */
    float fade;                  /* 0..1 click-free wet/dry crossfade (~5 ms) */
    float depth_smooth;          /* smoothed modulation depth in samples */
    float cte_lpf_l;             /* clock-tracking BBD HF transfer-loss LPF Left */
    float cte_lpf_r;             /* clock-tracking BBD HF transfer-loss LPF Right */
    fm106_bbd_filter_t filt_in;  /* Pre-BBD anti-aliasing filter */
    fm106_bbd_filter_t filt_l;   /* Post-BBD reconstruction filter Left */
    fm106_bbd_filter_t filt_r;   /* Post-BBD reconstruction filter Right */
    fm106_analog_stage_t line_l; /* Jack Board analog line driver Left */
    fm106_analog_stage_t line_r; /* Jack Board analog line driver Right */
} fm106_chorus_t;

static inline void fm106_chorus_init(fm106_chorus_t *c)
{
    c->wr_idx = 0;
    c->lfo_ph = 0;
    c->mode = FM106_CHORUS_I;
    c->active_mode = FM106_CHORUS_I;
    c->fade = 1.0f;
    c->depth_smooth = 93.93f;
    c->cte_lpf_l = 0.0f;
    c->cte_lpf_r = 0.0f;
    fm106_bbd_filter_init(&c->filt_in);
    fm106_bbd_filter_init(&c->filt_l);
    fm106_bbd_filter_init(&c->filt_r);
    fm106_analog_stage_init(&c->line_l);
    fm106_analog_stage_init(&c->line_r);
    for (uint32_t i = 0; i < FM106_CHORUS_LEN; i++) {
        c->buf[i] = 0;
    }
}

static inline void fm106_chorus_process(fm106_chorus_t *c, int32_t mono_in, int32_t *out_l, int32_t *out_r)
{
    if (c->mode == FM106_CHORUS_OFF && c->fade <= 0.0f) {
        float mono_f = (float)fm106_soft_limit(mono_in);
        float out_l_f = fm106_analog_stage_process(&c->line_l, mono_f);
        float out_r_f = fm106_analog_stage_process(&c->line_r, mono_f);
        /* The 17.5 kHz line-driver biquad has a negative bilinear pole near
         * Nyquist and can overshoot a hot, already-limited input by ~12%.
         * Limit again after the stage so the dry path cannot exceed full
         * scale (and hard-clip at the platform output) with loud polyphony. */
        *out_l = fm106_soft_limit_f32(out_l_f);
        *out_r = fm106_soft_limit_f32(out_r_f);
        return;
    }

    /* Resolve active mode and 5 ms click-free crossfade */
    const float fade_step = 1.0f / 220.0f;
    uint8_t run_mode;
    if (c->mode != FM106_CHORUS_OFF) {
        if (c->fade <= 0.0f) {
            c->active_mode = c->mode;
            c->depth_smooth = (c->mode == FM106_CHORUS_I) ? 93.93f
                            : (c->mode == FM106_CHORUS_II) ? 81.59f : 10.41f;
        }
        c->active_mode = c->mode;
        c->fade += fade_step;
        if (c->fade > 1.0f) c->fade = 1.0f;
        run_mode = c->active_mode;
    } else {
        c->fade -= fade_step;
        if (c->fade <= 0.0f) {
            c->fade = 0.0f;
            float mono_f = (float)fm106_soft_limit(mono_in);
            float out_l_f = fm106_analog_stage_process(&c->line_l, mono_f);
            float out_r_f = fm106_analog_stage_process(&c->line_r, mono_f);
            *out_l = fm106_soft_limit_f32(out_l_f);
            *out_r = fm106_soft_limit_f32(out_r_f);
            return;
        }
        run_mode = c->active_mode ? c->active_mode : FM106_CHORUS_I;
    }

    /* Soft limit input to preserve analog headroom and dry:wet ratio */
    int32_t in_sat = fm106_soft_limit(mono_in);

    /* Pre-BBD anti-aliasing filter (9,661 Hz Butterworth + 20 kHz tilt) + MN3009 soft sat */
    float in_filtered = fm106_bbd_filter_process(&c->filt_in, (float)in_sat);
    int32_t in_bbd = fm106_f2i_round(fm106_bbd_sat(in_filtered));

    /* Store incoming anti-aliased audio in delay ring (shared buffer for L/R antiphase taps).
     * Clamp before the int16 store: the Butterworth pre-filter can overshoot the
     * already-soft-limited input, and an unclamped cast would wrap to the opposite
     * polarity and click on hot polyphonic peaks. */
    uint32_t wr = c->wr_idx;
    c->buf[wr] = (int16_t)(in_bbd > 32767 ? 32767 : (in_bbd < -32768 ? -32768 : in_bbd));
    c->wr_idx = (wr + 1u) & FM106_CHORUS_MASK;

    /* Hardware-calibrated LFO rates & depths (center = 3.30 ms = 145.53 samples at 44.1 kHz) */
    uint32_t lfo_inc;
    const float center_samples = 145.53f;
    float target_depth;

    switch (run_mode) {
    case FM106_CHORUS_I:
        lfo_inc = 50098u;           /* 0.514 Hz (Juno-106 hardware rate) */
        target_depth = 93.93f;      /* ±2.13 ms (1.17 ms - 5.43 ms, 4.64:1 ratio) */
        break;
    case FM106_CHORUS_II:
        lfo_inc = 84114u;           /* 0.863 Hz (Juno-106 hardware rate) */
        target_depth = 81.59f;      /* ±1.85 ms (1.45 ms - 5.15 ms) */
        break;
    case FM106_CHORUS_I_II:
    default:
        lfo_inc = 950112u;          /* 9.75 Hz fast Leslie rotary vibrato */
        target_depth = 10.41f;      /* ±0.236 ms (3.06 ms - 3.54 ms) */
        break;
    }

    c->depth_smooth += (target_depth - c->depth_smooth) * 0.0045f;
    c->lfo_ph += lfo_inc;

    /* Triangle LFO: -1.0f .. +1.0f in floating-point */
    int32_t lfo_tri = (int32_t)(c->lfo_ph >> 16) - 32768;
    if (lfo_tri < 0) lfo_tri = -lfo_tri;
    lfo_tri = (lfo_tri - 16384) << 1;
    float lfo_f = (float)lfo_tri * (1.0f / 32768.0f);

    /* For Chorus I+II (fast rotary mode at 9.75 Hz), smooth triangle corners into sine-like curve */
    if (run_mode == FM106_CHORUS_I_II) {
        lfo_f = lfo_f * (1.5f - 0.5f * lfo_f * lfo_f);
    }

    float mod_samples = lfo_f * c->depth_smooth;
    /* Per-BBD analog tolerance trim (±1.5%): L/R never collapse identically at zero-crossing */
    float delay_l = (center_samples + mod_samples) * 0.985f;
    float delay_r = ((run_mode == FM106_CHORUS_I_II)
                  ? (center_samples + mod_samples)
                  : (center_samples - mod_samples)) * 1.015f;
    if (delay_l < 4.41f) delay_l = 4.41f;
    if (delay_r < 4.41f) delay_r = 4.41f;

    /* 4-point Hermite interpolation for C1-continuous fractional delay taps (eliminates zipper noise) */
    int32_t int_del_l = (int32_t)delay_l;
    float frac_l_f = delay_l - (float)int_del_l;
    uint32_t rd_l1 = (wr - 1u - (uint32_t)int_del_l) & FM106_CHORUS_MASK;
    uint32_t rd_l0 = (rd_l1 + 1u) & FM106_CHORUS_MASK;
    uint32_t rd_l2 = (rd_l1 - 1u) & FM106_CHORUS_MASK;
    uint32_t rd_l3 = (rd_l1 - 2u) & FM106_CHORUS_MASK;
    float wet_l = fm106_hermite_f(frac_l_f, (float)c->buf[rd_l0], (float)c->buf[rd_l1], (float)c->buf[rd_l2], (float)c->buf[rd_l3]);

    /* Read Right tap */
    int32_t int_del_r = (int32_t)delay_r;
    float frac_r_f = delay_r - (float)int_del_r;
    uint32_t rd_r1 = (wr - 1u - (uint32_t)int_del_r) & FM106_CHORUS_MASK;
    uint32_t rd_r0 = (rd_r1 + 1u) & FM106_CHORUS_MASK;
    uint32_t rd_r2 = (rd_r1 - 1u) & FM106_CHORUS_MASK;
    uint32_t rd_r3 = (rd_r1 - 2u) & FM106_CHORUS_MASK;
    float wet_r = fm106_hermite_f(frac_r_f, (float)c->buf[rd_r0], (float)c->buf[rd_r1], (float)c->buf[rd_r2], (float)c->buf[rd_r3]);

    /* Clock-rate-dependent BBD HF transfer-loss tilt (dynamic spectral swirl):
     * 0.88 (~16 kHz wide open at fast clock) -> 0.58 (~6.8 kHz warm at slow clock) */
    float u_l = (delay_l - 50.0f) * (1.0f / 200.0f);
    if (u_l < 0.0f) u_l = 0.0f; else if (u_l > 1.0f) u_l = 1.0f;
    float g_l = 0.88f - 0.30f * u_l;
    float vl = g_l * (wet_l - c->cte_lpf_l);
    wet_l = vl + c->cte_lpf_l;
    c->cte_lpf_l = wet_l + vl;
    if (__builtin_expect(c->cte_lpf_l > -1.0e-15f && c->cte_lpf_l < 1.0e-15f, 0)) c->cte_lpf_l = 0.0f;

    float u_r = (delay_r - 50.0f) * (1.0f / 200.0f);
    if (u_r < 0.0f) u_r = 0.0f; else if (u_r > 1.0f) u_r = 1.0f;
    float g_r = 0.88f - 0.30f * u_r;
    float vr = g_r * (wet_r - c->cte_lpf_r);
    wet_r = vr + c->cte_lpf_r;
    c->cte_lpf_r = wet_r + vr;
    if (__builtin_expect(c->cte_lpf_r > -1.0e-15f && c->cte_lpf_r < 1.0e-15f, 0)) c->cte_lpf_r = 0.0f;

    /* Apply Butterworth reconstruction + 20 kHz tilt filter in float */
    wet_l = fm106_bbd_filter_process(&c->filt_l, wet_l);
    wet_r = fm106_bbd_filter_process(&c->filt_r, wet_r);

    /* MN3009 clock-rate-dependent CTE gain modulation (~1.4 dB stereo wet amplitude see-saw)
     * plus per-BBD gain trim (±4%). 1/(128*44100) = 1.7715423e-7f */
    float inv_clk_l = delay_l * 1.7715423e-7f;
    float inv_clk_r = delay_r * 1.7715423e-7f;
    float gain_l = 1.04f * (1.0f - 4468.0f * (inv_clk_l - 2.5e-5f));
    float gain_r = 0.96f * (1.0f - 4468.0f * (inv_clk_r - 2.5e-5f));

    /* IC6 summer output: authentic Roland dry:wet ratio (0.863 : 1.257 = 21209 : 30892 in Q15)
     * smoothly crossfaded by c->fade */
    float dry_g = 1.0f - c->fade * (1.0f - (21209.0f / 32768.0f));
    float wet_g = c->fade * (30892.0f / 32768.0f);
    float dry_f = (float)in_sat * dry_g;
    float mix_l = dry_f + wet_l * gain_l * wet_g;
    float mix_r = dry_f + wet_r * gain_r * wet_g;

    /* Jack Board analog output stage (17.5 kHz 1-pole line driver & RF suppression model) */
    float out_smooth_l = fm106_analog_stage_process(&c->line_l, mix_l);
    float out_smooth_r = fm106_analog_stage_process(&c->line_r, mix_r);

    *out_l = fm106_soft_limit_f32(out_smooth_l);
    *out_r = fm106_soft_limit_f32(out_smooth_r);
}

