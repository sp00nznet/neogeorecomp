/*
 * ym2610.cpp — YM2610 sound synthesis, through ymfm (ext/ymfm, BSD-3).
 *
 * audio.c keeps modelling the timers, status and IRQ the sound driver
 * syncs to; this file only turns register writes into samples. FM and
 * ADPCM-A/B come out in stereo, the SSG in mono, mixed here. ADPCM
 * samples are read from the V ROMs, which on the Neo Geo serve both
 * ADPCM-A and ADPCM-B.
 *
 * With NG_YM_THREAD (the 3DS) the synthesis can run on a thread of its own:
 * see the block below.
 */
#include "ymfm_opn.h"
#include <stdint.h>
#include <stddef.h>

namespace {

class neogeo_ym : public ymfm::ymfm_interface {
public:
    neogeo_ym() : chip(*this) {}

    uint8_t ymfm_external_read(ymfm::access_class type, uint32_t address) override {
        if (type != ymfm::ACCESS_ADPCM_A && type != ymfm::ACCESS_ADPCM_B) return 0;
        for (int i = 0; i < nvrom; i++) {
            if (address < vsize[i]) return vrom[i][address];
            address -= (uint32_t)vsize[i];
        }
        return 0;
    }

    ymfm::ym2610 chip;
    const uint8_t *vrom[8] = {};
    size_t vsize[8] = {};
    int nvrom = 0;
};

neogeo_ym *s_chip;

inline int16_t clamp16(int32_t v) { return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); }

void generate_direct(int16_t *out, size_t n) {
    ymfm::ym2610::output_data o;
    for (size_t i = 0; i < n; i++) {
        int32_t l = 0, r = 0;
        if (s_chip) {
            s_chip->chip.generate(&o);
            l = o.data[0] + o.data[2];
            r = o.data[1] + o.data[2];
        }
        out[i * 2] = clamp16(l);
        out[i * 2 + 1] = clamp16(r);
    }
}

#ifdef NG_YM_THREAD
/* The synthesis on a thread of its own (the 3DS: a New 3DS's core 2; an old 3DS has none and
 * keeps the direct calls). The emulation thread queues register writes and "n samples" in
 * order; the worker replays them into a sample ring the frame loop drains. The ADPCM end
 * flags it reads are the worker's latest, a few milliseconds behind. One producer, one
 * consumer: each index is written by one side only, published with release/acquire. */
}
#include <3ds.h>
namespace {
struct ym_cmd { uint32_t n; uint8_t kind, port, v; };   /* kind 0: write, 1: generate n, 2: reset */
const uint32_t QN = 16384, RN = 32768;                  /* both powers of two */
ym_cmd s_q[QN];
uint32_t s_qhead, s_qtail;                              /* worker reads at head, emulation writes at tail */
int16_t s_r[RN * 2];
uint32_t s_rhead, s_rtail;                              /* emulation reads at head, worker writes at tail */
volatile uint8_t s_endflags;
volatile int s_async;
LightEvent s_ev;
Thread s_th;

void worker(void *) {
    static int16_t buf[1024 * 2];
    for (;;) {
        uint32_t h = s_qhead;
        if (h == __atomic_load_n(&s_qtail, __ATOMIC_ACQUIRE)) {
            LightEvent_Wait(&s_ev);
            continue;
        }
        ym_cmd c = s_q[h & (QN - 1)];
        if (c.kind == 0) s_chip->chip.write(c.port, c.v);
        else if (c.kind == 2) s_chip->chip.reset();
        else {
            for (uint32_t left = c.n; left; ) {
                uint32_t k = left > 1024 ? 1024 : left;
                generate_direct(buf, k);
                uint32_t t = s_rtail, rh = __atomic_load_n(&s_rhead, __ATOMIC_ACQUIRE);
                for (uint32_t i = 0; i < k && t - rh < RN; i++, t++) {   /* full: the newest are dropped */
                    s_r[(t & (RN - 1)) * 2] = buf[i * 2];
                    s_r[(t & (RN - 1)) * 2 + 1] = buf[i * 2 + 1];
                }
                __atomic_store_n(&s_rtail, t, __ATOMIC_RELEASE);
                left -= k;
            }
            s_endflags = s_chip->chip.read(2);
        }
        __atomic_store_n(&s_qhead, h + 1, __ATOMIC_RELEASE);
    }
}

void push(const ym_cmd &c) {
    uint32_t t = s_qtail;
    while (t - __atomic_load_n(&s_qhead, __ATOMIC_ACQUIRE) >= QN) svcSleepThread(100000);   /* full: wait */
    s_q[t & (QN - 1)] = c;
    __atomic_store_n(&s_qtail, t + 1, __ATOMIC_RELEASE);
    LightEvent_Signal(&s_ev);
}
#endif

}

extern "C" {

void ym2610_init(const uint8_t *const *vroms, const size_t *sizes, int n) {
    if (!s_chip) s_chip = new neogeo_ym();
    s_chip->nvrom = n > 8 ? 8 : n;
    for (int i = 0; i < s_chip->nvrom; i++) { s_chip->vrom[i] = vroms[i]; s_chip->vsize[i] = sizes[i]; }
    s_chip->chip.set_fidelity(ymfm::OPN_FIDELITY_MED);
    s_chip->chip.reset();
}

void ym2610_reset(void) {
#ifdef NG_YM_THREAD
    if (s_async) { push(ym_cmd{ 0, 2, 0, 0 }); return; }   /* in order with the writes */
#endif
    if (s_chip) s_chip->chip.reset();
}

void ym2610_write(int port, uint8_t v) {
#ifdef NG_YM_THREAD
    if (s_async) { push(ym_cmd{ 0, 0, (uint8_t)port, v }); return; }
#endif
    if (s_chip) s_chip->chip.write((uint32_t)port, v);
}

/* The ADPCM end flags (port 2 reads status 1). */
uint8_t ym2610_read(int port) {
#ifdef NG_YM_THREAD
    if (s_async) return s_endflags;
#endif
    return s_chip ? s_chip->chip.read((uint32_t)port) : 0;
}

/* `n` stereo samples at the chip's rate (8 MHz / 144). */
void ym2610_generate(int16_t *out, size_t n) { generate_direct(out, n); }

#ifdef NG_YM_THREAD
/* Starts the worker on core 2 of a New 3DS; 0 where there is none (calls stay direct). */
int ym2610_thread_start(void) {
    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    if (!n3ds || !s_chip) return 0;
    LightEvent_Init(&s_ev, RESET_ONESHOT);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    s_th = threadCreate(worker, NULL, 64 * 1024, prio, 2, true);
    s_async = s_th != NULL;
    return s_async;
}
int ym2610_async(void) { return s_async; }
void ym2610_generate_async(size_t n) { if (n) push(ym_cmd{ (uint32_t)n, 1, 0, 0 }); }
/* The samples the worker has made, at most max. */
size_t ym2610_take(int16_t *out, size_t max) {
    uint32_t h = s_rhead, t = __atomic_load_n(&s_rtail, __ATOMIC_ACQUIRE), n = t - h;
    if (n > max) n = (uint32_t)max;
    for (uint32_t i = 0; i < n; i++, h++) {
        out[i * 2] = s_r[(h & (RN - 1)) * 2];
        out[i * 2 + 1] = s_r[(h & (RN - 1)) * 2 + 1];
    }
    __atomic_store_n(&s_rhead, h, __ATOMIC_RELEASE);
    return n;
}
#endif

}
