/*
 * dsp.c — the output audio chain, between the YM2610 and the host.
 *
 * ymfm renders the chip at its own rate (8 MHz / 144 = 55555 Hz) and the
 * real DAC clamps the FM+ADPCM mix to 16 bits inside the chip, so samples
 * arrive as int32 with the SSG summed on top unclipped — on the board that
 * sum happens in the analog domain, through 4558 op-amps, and does not clip
 * digitally. This file models what the analog output stage does, in float:
 *
 *   1. a DC blocker (the board's output coupling capacitors block DC;
 *      digital FM output otherwise carries a constant offset that eats
 *      headroom),
 *   2. a first-order lowpass for the op-amp feedback network (the MV1FS
 *      schematic shows a capacitor across the feedback resistor of the
 *      final 4558 stages; the exact value is uncertain, so the corner is
 *      configurable and defaults to a gentle 15 kHz),
 *   3. a windowed-sinc resampler to the host rate — the chip's 55555 Hz is
 *      not a rate sound devices or WAV files expect, and a resample done
 *      carelessly (linear, or SDL's own) aliases the ultrasonic FM content
 *      back into the audible band,
 *   4. a soft limiter, so the rare peaks of the analog sum round off
 *      instead of hard-clipping.
 *
 * None of this colors the sound beyond what the board itself does; there
 * is no reverb, echo or exciter here.
 *
 * Input is fed on demand: the caller offers one frame at a time through
 * dsp_put() but only when dsp_needs_input() says the resampler cannot
 * produce the next output frame without it, so the small delay-line ring
 * here is never overrun and the caller's own buffer keeps the backlog.
 */
#include "ng_internal.h"
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Gain applied to the normalized chip output. FM can already reach full
 * scale on its own; the analog sum with the SSG needs headroom, and the
 * limiter catches what is left. */
#define DSP_GAIN 0.7f

/* DC blocker corner, Hz. Anything below the audible band works; the
 * coupling caps on the board put it in the single digits. */
#define DSP_DC_HZ 10.0

/* Resampler: 32 taps (16 per side), fractional position quantized to 256
 * phases, coefficients precomputed at init. Cutoff at 90% of the output
 * Nyquist, scaled into input-rate units. */
#define RS_TAPS 32
#define RS_HALF (RS_TAPS / 2)
#define RS_PHASES 256
#define RS_MARGIN 0.9

/* Ring of filtered input frames, indexed by absolute input position. The
 * resampler never looks back more than RS_HALF frames, and input is fed
 * on demand, so the occupancy stays within a few frames of the taps. */
#define RS_RING 64

static struct {
    double in_rate, out_rate, step;   /* step = in/out, input frames per output frame */
    double pos;                       /* input position of the next output frame */
    int64_t in_total;                 /* input frames fed since reset */
    float ring[RS_RING * 2];
    /* input-rate filters */
    double dc_r;                      /* DC blocker coefficient */
    float dc_x1[2], dc_y1[2];
    double lp_a;                      /* one-pole lowpass blend, 0 = bypass */
    float lp_y[2];
    int raw;                          /* bypass DC blocker, lowpass and limiter */
    float coeff[RS_PHASES][RS_TAPS];
    int ready;
} s_dsp;

static double bessel_i0(double x) {
    double sum = 1.0, term = 1.0, y = (x * x) / 4.0;
    for (int k = 1; k < 30; k++) {
        term *= y / ((double)k * k);
        sum += term;
        if (term < 1e-12 * sum) break;
    }
    return sum;
}

static void build_coeffs(void) {
    double ratio = s_dsp.out_rate / s_dsp.in_rate;
    if (ratio > 1.0) ratio = 1.0;
    double fc = 0.5 * ratio * RS_MARGIN;          /* cycles per input sample */
    const double beta = 7.0;
    double i0b = bessel_i0(beta);
    for (int p = 0; p < RS_PHASES; p++) {
        double frac = (double)p / RS_PHASES;
        double sum = 0.0;
        for (int k = 0; k < RS_TAPS; k++) {
            /* tap k reads input index floor(pos) - RS_HALF + 1 + k, so its
             * distance from the interpolation point is this d; the Kaiser
             * window is centered on the same point. */
            double d = (double)(k - RS_HALF + 1) - frac;
            double sinc = d == 0.0 ? 1.0 : sin(M_PI * 2.0 * fc * d) / (M_PI * 2.0 * fc * d);
            double w = bessel_i0(beta * sqrt(fmax(0.0, 1.0 - (d / RS_HALF) * (d / RS_HALF)))) / i0b;
            s_dsp.coeff[p][k] = (float)(2.0 * fc * sinc * w);
            sum += s_dsp.coeff[p][k];
        }
        for (int k = 0; k < RS_TAPS; k++) s_dsp.coeff[p][k] /= (float)sum;
    }
}

/* in_rate: the chip's rate. out_rate: what the host is fed. lp_hz: the
 * analog lowpass corner; 0 disables it. raw bypasses everything but the
 * resampler. */
void dsp_init(double in_rate, double out_rate, double lp_hz, int raw) {
    memset(&s_dsp, 0, sizeof(s_dsp));
    s_dsp.in_rate = in_rate;
    s_dsp.out_rate = out_rate;
    s_dsp.step = in_rate / out_rate;
    s_dsp.raw = raw;
    s_dsp.dc_r = exp(-2.0 * M_PI * DSP_DC_HZ / in_rate);
    s_dsp.lp_a = lp_hz > 0.0 ? 1.0 - exp(-2.0 * M_PI * lp_hz / in_rate) : 0.0;
    build_coeffs();
    s_dsp.ready = 1;
}

/* Clear the signal state (on a machine reset) without touching the rates
 * or the coefficient table. */
void dsp_reset(void) {
    s_dsp.pos = 0.0;
    s_dsp.in_total = 0;
    memset(s_dsp.ring, 0, sizeof(s_dsp.ring));
    memset(s_dsp.dc_x1, 0, sizeof(s_dsp.dc_x1));
    memset(s_dsp.dc_y1, 0, sizeof(s_dsp.dc_y1));
    memset(s_dsp.lp_y, 0, sizeof(s_dsp.lp_y));
}

/* True when producing one more output frame requires more input than has
 * been fed. The caller should dsp_put() one frame and re-check. */
int dsp_needs_input(void) {
    if (!s_dsp.ready) return 1;
    int64_t base = (int64_t)floor(s_dsp.pos);
    return base + RS_HALF >= s_dsp.in_total;
}

/* Feed one stereo input frame: unclipped int32, full scale = 32768. */
void dsp_put(int32_t l, int32_t r) {
    float x[2] = { (float)l * (1.0f / 32768.0f), (float)r * (1.0f / 32768.0f) };
    if (!s_dsp.raw) {
        for (int ch = 0; ch < 2; ch++) {
            /* DC blocker: y = x - x1 + R*y1 */
            float y = x[ch] - s_dsp.dc_x1[ch] + (float)s_dsp.dc_r * s_dsp.dc_y1[ch];
            s_dsp.dc_x1[ch] = x[ch];
            s_dsp.dc_y1[ch] = y;
            x[ch] = y;
            if (s_dsp.lp_a > 0.0) {
                s_dsp.lp_y[ch] += (float)s_dsp.lp_a * (x[ch] - s_dsp.lp_y[ch]);
                x[ch] = s_dsp.lp_y[ch];
            }
        }
    }
    float *slot = s_dsp.ring + (size_t)(s_dsp.in_total % RS_RING) * 2;
    slot[0] = x[0];
    slot[1] = x[1];
    s_dsp.in_total++;
}

static float soft_limit(float x) {
    const float t = 0.89f;            /* -1 dB: linear below, rounded above */
    float a = x < 0 ? -x : x;
    if (a <= t) return x;
    float over = (a - t) / (1.0f - t);
    float lim = t + (1.0f - t) * tanhf(over);
    return x < 0 ? -lim : lim;
}

/* Produce up to max_frames stereo output frames. Returns the count,
 * which is zero when more input is needed first. */
size_t dsp_get(int16_t *out, size_t max_frames) {
    if (!s_dsp.ready) return 0;
    size_t produced = 0;
    while (produced < max_frames) {
        int64_t base = (int64_t)floor(s_dsp.pos);
        /* the taps reach input index base + RS_HALF; it must have been fed */
        if (base + RS_HALF >= s_dsp.in_total) break;
        double frac = s_dsp.pos - (double)base;
        int phase = (int)(frac * RS_PHASES + 0.5);
        if (phase >= RS_PHASES) phase = RS_PHASES - 1;
        const float *c = s_dsp.coeff[phase];
        float acc[2] = { 0.0f, 0.0f };
        for (int k = 0; k < RS_TAPS; k++) {
            int64_t idx = base - RS_HALF + 1 + k;
            /* idx is negative for the first few outputs after a reset, and
             * C's % keeps the sign; & works because RS_RING is a power of
             * two, and those slots hold the reset silence either way. */
            const float *s = s_dsp.ring + (size_t)(idx & (RS_RING - 1)) * 2;
            acc[0] += c[k] * s[0];
            acc[1] += c[k] * s[1];
        }
        for (int ch = 0; ch < 2; ch++) {
            float v = acc[ch] * DSP_GAIN;
            if (!s_dsp.raw) v = soft_limit(v);
            v *= 32767.0f;
            int iv = (int)lrintf(v);
            out[produced * 2 + ch] = (int16_t)(iv < -32768 ? -32768 : iv > 32767 ? 32767 : iv);
        }
        produced++;
        s_dsp.pos += s_dsp.step;
    }
    return produced;
}
