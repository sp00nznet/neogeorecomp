/*
 * window_3ds.c — the Nintendo 3DS in place of window_sdl.c: libctru straight.
 *
 * The 320x224 picture 1:1 in the middle of the top screen (400x240); sound
 * through the DSP at the YM2610's rate; the frame paced to the MVS's
 * 59.1856 Hz. The bottom screen is left dark.
 *
 *   d-pad / circle pad  stick       Y  A (shoot)     B  B (jump)
 *   A  C (grenade)       X  D        START  start     SELECT  coin
 *   L  select            SELECT + START  quit
 */
#include "ng_internal.h"
#include <3ds.h>
#include <stdio.h>
#include <string.h>

#define OX ((400 - NG_SCREEN_W) / 2)
#define OY ((240 - NG_SCREEN_H) / 2)
#define NBUF 8
#define BUF_FRAMES 2048                   /* a frame's sound is ~939 */

static ndspWaveBuf s_wb[NBUF];
static int16_t *s_pcm;
static int s_next, s_sound;
static u64 s_next_tick;                   /* in ticks of the system clock */
static u64 s_tlog;
static int s_frames;
static long s_samples;                    /* queued to the DSP since the last log */

int window_open(const char *title, int scale) {
    (void)title; (void)scale;
    gfxInit(GSP_RGBA8_OES, GSP_RGBA8_OES, false);
    osSetSpeedupEnable(true);
    for (int s = 0; s < 2; s++)
        for (int b = 0; b < 2; b++) {     /* black, both buffers of both screens */
            u16 w, h;
            u32 *fb = (u32 *)gfxGetFramebuffer(s ? GFX_BOTTOM : GFX_TOP, GFX_LEFT, &w, &h);
            for (int i = 0; i < w * h; i++) fb[i] = 0x000000FF;
            gfxSwapBuffers();
        }
    if (R_SUCCEEDED(ndspInit()) && (s_pcm = linearAlloc(NBUF * BUF_FRAMES * 4))) {
        ndspSetOutputMode(NDSP_OUTPUT_STEREO);
        ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
        ndspChnSetRate(0, NG_AUDIO_RATE);
        ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
        memset(s_wb, 0, sizeof s_wb);
        for (int i = 0; i < NBUF; i++) s_wb[i].data_pcm16 = s_pcm + i * BUF_FRAMES * 2;
        s_sound = 1;
    } else fprintf(stderr, "warning: no DSP (dspfirm.cdc missing?): no sound\n");
    {   int ym2610_thread_start(void);
        fprintf(stderr, "[3ds] sound synthesis %s\n", ym2610_thread_start() ? "on core 2" : "inline");
    }
    s_next_tick = svcGetSystemTick();
    s_tlog = osGetTime();
    return 0;
}

/* Each frame's samples into the next free buffer, in order; with every buffer queued (the
 * game ran ahead), they are dropped. */
void window_audio(const int16_t *samples, size_t frames) {
    if (!s_sound || !frames) return;
    ndspWaveBuf *b = &s_wb[s_next];
    if (b->status != NDSP_WBUF_FREE && b->status != NDSP_WBUF_DONE) return;
    if (frames > BUF_FRAMES) frames = BUF_FRAMES;
    s_samples += (long)frames;
    memcpy(b->data_pcm16, samples, frames * 4);
    b->nsamples = (u32)frames;
    DSP_FlushDataCache(b->data_pcm16, frames * 4);
    ndspChnWaveBufAdd(0, b);
    s_next = (s_next + 1) % NBUF;
}

static void read_input(ng_input_t *in, u32 held) {
    circlePosition c;
    hidCircleRead(&c);
    if ((held & KEY_DUP) || c.dy > 40) in->p1 |= NG_UP;
    if ((held & KEY_DDOWN) || c.dy < -40) in->p1 |= NG_DOWN;
    if ((held & KEY_DLEFT) || c.dx < -40) in->p1 |= NG_LEFT;
    if ((held & KEY_DRIGHT) || c.dx > 40) in->p1 |= NG_RIGHT;
    if (held & KEY_Y) in->p1 |= NG_A;
    if (held & KEY_B) in->p1 |= NG_B;
    if (held & KEY_A) in->p1 |= NG_C;
    if (held & KEY_X) in->p1 |= NG_D;
    in->start1 = (held & KEY_START) != 0;
    in->coin1 = (held & KEY_SELECT) != 0;
    in->select1 = (held & KEY_L) != 0;
}

bool window_frame(const uint32_t *fb, ng_input_t *in) {
    if (!aptMainLoop()) return false;
    hidScanInput();
    u32 held = hidKeysHeld();
    if ((held & KEY_SELECT) && (held & KEY_START)) return false;
    read_input(in, held);
    static int skipped;
    if (fb && !skipped) {                 /* 0x00RRGGBB rows into the column-major RGBA8 screen */
        u32 *o = (u32 *)gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
        for (int y = 0; y < NG_SCREEN_H; y++) {
            const uint32_t *row = fb + y * NG_SCREEN_W;
            u32 *p = o + OX * 240 + 239 - (OY + y);
            for (int x = 0; x < NG_SCREEN_W; x++, p += 240) *p = row[x] << 8 | 0xFF;
        }
        gfxFlushBuffers();
        gfxSwapBuffers();
    }
    s_frames++;
    if (osGetTime() - s_tlog >= 5000) {   /* log.txt: how fast it runs */
        fprintf(stderr, "[3ds] %.1f frames/s, %ld samples/s to the DSP\n", s_frames / 5.0, s_samples / 5);
        s_frames = 0; s_samples = 0; s_tlog = osGetTime();
    }
    /* Pace to the MVS refresh rate, 59.1856 Hz; a frame that ran long resets the clock. */
    s_next_tick += (u64)(SYSCLOCK_ARM11 / 59.185606);
    u64 now = svcGetSystemTick();
    if (now < s_next_tick) svcSleepThread((s64)((s_next_tick - now) * 1000000000.0 / SYSCLOCK_ARM11));
    else if (now - s_next_tick > SYSCLOCK_ARM11 / 10) s_next_tick = now;
    /* Behind: the next frame runs undrawn (at most every other one), and this one was shown. */
    skipped = !skipped && now > s_next_tick + SYSCLOCK_ARM11 / 200;
    ng_render_skip = skipped;
    return true;
}

void window_close(void) {
    if (s_sound) ndspExit();
    gfxExit();
}
