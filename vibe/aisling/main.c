/* SPDX-License-Identifier: GPL-3.0-only */
/* AISLING for VIBE FM: the FM-1 firmware's engine (firmware/src/dsp, the FM-1's own source, unchanged), played
 * natively. A fork of NACHTFAHRT (FartyPants), itself after DUB-1 and AMB-1 (Charles Vestal): see docs/MANUAL.md.
 *
 * The engine renders at its own 44.1 kHz, in the FM-1's blocks of 256. At 44.1 kHz its samples go out as they are, bit
 * for bit the FM-1's; at any other rate a windowed-sinc resampler takes them to the host's.
 *
 * IN 1 and IN 2 (what the FM-1 has not): their sound joins the music before the effects, so the piece's echo and plate,
 * the grid on the pads and the moves play on a voice or a guitar as they do on the harps. With no input, or a silent
 * one, the engine is not told of it, and the sound stays the FM-1's to the bit.
 *
 * Two flows (VIBE_PARALLEL_AUDIO): the events hand the audio commands through one ring (one writer, one reader); only
 * the audio calls the engine's commands (so its own queue, written and drained there, never crosses a flow); the
 * drawing reads the engine's volatile state, as the FM-1's screen does. */
#include "vibe.h"
#include "vibe_gfx.h"
#include "land.h"

VIBE_PARALLEL_AUDIO

/* the engine, as the FM-1 builds it: one translation unit. Its floating point strict (the SDK builds with
 * -ffast-math, which would let the compiler reorder the engine's sums and divide by reciprocals: the sound would no
 * longer be the FM-1's). (wasm has no fused multiply-add, so nothing contracts) */
#define EN_HOST 1
#define EN_IN 1                                  /* (the engine's one addition here: amb.h's en_in_l, en_in_r) */
#define EN_NOTES 1                               /* (and its notes to the landscape, MIDI out on or off: en_note_tap) */
#pragma clang fp reassociate(off)
#pragma clang fp reciprocal(off)
#pragma clang fp contract(off)
#include "../../firmware/src/dsp/amb.c"
#include "../../firmware/src/app/pack.h"         /* (1.7) the FM-1's packs: eight more pieces, as data */
#include "pack_ss.h"

/* ------------------------------------------------------------------------------------------------- the pack --- */
/* (1.7) Pieces 9-16, the FM-1's second bank: a sound pack's eight. Saints & Sinners is built in (pack_ss.h); a pack the
 * store holds as "pack" is played instead, if it checks (pk_check). K6's list takes another from a media folder (the
 * Packs list, below). Each flow has its own copy: ai_pack the control flow's, ai_apack the audio's. A pack taken goes
 * through the ring (AI_PACK): the audio copies it from ai_pkin, so the piece that follows it is the new pack's, and
 * neither flow reads what the other writes */
static uint8_t ai_pack[PK_MAX], ai_apack[PK_MAX];
static int ai_pack_n, ai_apack_n;                /* their lengths (0: none, so eight pieces) */
static uint8_t ai_pkin[PK_MAX + 1];              /* a pack file as it is read (one byte more: too big), then the
                                                  * audio's to copy from until the ring has passed its AI_PACK */

static int ai_packed_of(const uint8_t *b, int n, int i, pk_piece_t *pk)   /* 1: piece i (0..15) is pack b's, in *pk */
{
    return i >= EN_NPIECES && i < 2 * EN_NPIECES && n && !pk_piece(b, n, i - EN_NPIECES, pk);
}
static int ai_packed(int i, pk_piece_t *pk) { return ai_packed_of(ai_pack, ai_pack_n, i, pk); }   /* (the control flow's) */

static void ai_recipe_of(const uint8_t *b, int n, int i, int16_t *par, uint16_t *pool)   /* (project.c's recipe_of: pure,
                                                  * the tables') */
{
    pk_piece_t pk;
    if (ai_packed_of(b, n, i, &pk))
        pk_recipe(&pk, par, pool);
    else
        en_piece(i, par, pool);
}
static void ai_recipe(int i, int16_t *par, uint16_t *pool) { ai_recipe_of(ai_pack, ai_pack_n, i, par, pool); }

/* ------------------------------------------------------------------------------------------------ commands --- */
enum { AI_FX, AI_MOVE, AI_LKEY, AI_LMIDI, AI_PLAY, AI_FREEZE, AI_PIECE, AI_SET, AI_MACRO, AI_CLOCK, AI_PANIC, AI_CHORUS, AI_POOL, AI_REGROW, AI_NOTE, AI_HAND, AI_ETEMPO, AI_PATCH, AI_PACK };
typedef struct {
    uint16_t op;
    int16_t a;
    int32_t v;
} ai_cmd;
#define AI_QN 1024u                              /* (a piece with its edits is some 140; a host may send two at once) */
static ai_cmd ai_q[AI_QN];
static volatile uint32_t ai_qw, ai_qr;          /* the events write ai_q, then ai_qw; the audio reads to ai_qw, then ai_qr */

static void ai_post(int op, int a, int32_t v)   /* (the control flow only) */
{
    uint32_t w = ai_qw;
    if (w - ai_qr >= AI_QN)
        return;                                  /* full: dropped (the audio has stopped: the plugin's window, say) */
    ai_q[w % AI_QN].op = (uint16_t)op;
    ai_q[w % AI_QN].a = (int16_t)a;
    ai_q[w % AI_QN].v = v;
    VIBE_RELEASE();
    ai_qw = w + 1u;
}

/* ------------------------------------------------------------------------------------- the audio's own side --- */
static uint32_t ai_frames;                       /* output frames so far (the seed's entropy, as the FM-1's clock) */
static int16_t ai_apar[P_NPARAMS];               /* a piece's recipe, as the audio loads it */
static int ai_atempo, ai_htempo;                 /* the piece's own Tempo; the host's while it leads (0: it doesn't) */
static int ai_etempo;                            /* (1.3) a tempo a host gave as an event only (VIBE_EV_TRANSPORT; 0: none) */
static volatile uint32_t ai_gain = 2048u;        /* Q12, the FM-1's MASTER: Volume 0.5 is 2048, en_render's host's */

static void ai_piece_load(int i)                 /* ui.c's set_piece: the recipe, its scale, its loops grown afresh;
                                                  * it plays on (or rests) as it was. Tune and MIDI out are global */
{
    uint16_t pool;
    pk_piece_t pk;
    int p;
    if (ai_packed_of(ai_apack, ai_apack_n, i, &pk)) {   /* (project.c's project_apply: a pack's air before the parameters
                                                  * ask for it, and its patches; AISLING's own, the plain patches) */
        pk_air(&pk);
        pk_patch(&pk);
    } else
        pk_patch(0);
    ai_recipe_of(ai_apack, ai_apack_n, i, ai_apar, &pool);
    for (p = 0; p < P_NPARAMS; p++)
        if (p != P_TUNE && p != P_MIDI)
            en_set(p, ai_apar[p]);
    en_pool(pool);
    en_seq(0);
    en_seed(ai_frames);
    en_regrow();
}

static void ai_do(const ai_cmd *c)
{
    switch (c->op) {
    case AI_FX: en_fx((uint32_t)c->v); break;
    case AI_MOVE: en_move((uint32_t)c->v); break;
    case AI_LKEY: en_lead_key(c->a, (int)c->v); break;
    case AI_LMIDI: en_lead_midi(c->a, (int)c->v); break;
    case AI_PLAY:
        if (c->v) {
            en_seed(ai_frames);                  /* (as the FM-1's PLAY: some entropy, then it plays) */
            en_play(1);
        } else
            en_play(0);
        break;
    case AI_FREEZE: en_freeze((int)c->v); break;
    case AI_PIECE:
        ai_piece_load(c->a);
        ai_atempo = ai_apar[P_TEMPO];
        if (ai_htempo)                           /* (the host leads: its tempo still) */
            en_set(P_TEMPO, ai_htempo);
        break;
    case AI_SET:
        if (c->a == P_TEMPO) {
            ai_atempo = (int)c->v;
            if (ai_htempo)
                break;
        }
        en_set(c->a, (int)c->v);
        break;
    case AI_MACRO: en_macro(c->a, (int)c->v); break;
    case AI_CLOCK: en_clock(c->a); break;
    case AI_NOTE: en_note((int)c->v >> 8, c->a, (int)c->v & 127); break;   /* (1.3) a note as played, on its layer */
    case AI_HAND: en_hand((uint32_t)c->v); break;
    case AI_ETEMPO: ai_etempo = (int)c->v; break;
    case AI_PANIC: en_panic(); break;
    case AI_CHORUS: en_chorus((int)c->v); break;
    case AI_POOL: en_pool((uint16_t)c->v); break;
    case AI_REGROW:                              /* (a piece's saved edits set: its loops grown from them, as ui.c's
                                                  * set_piece) */
        en_seed(ai_frames);
        en_regrow();
        break;
    case AI_PATCH: {                             /* (1.7) one byte of a layer's Patch (a: layer << 8 | byte), the rest
                                                  * as the engine has them (the link's PATCH, a byte at a time) */
        uint8_t p[EN_PATCH_N];
        en_patch_get(c->a >> 8 & 3, p);
        p[c->a & 15] = (uint8_t)c->v;
        en_patch(c->a >> 8 & 3, p);
        break;
    }
    case AI_PACK:                                /* (1.7) another pack (v: its length): the audio's own copy, from
                                                  * ai_pkin, which waits for this. The piece after it is the new pack's */
        memcpy(ai_apack, ai_pkin, (size_t)c->v);
        ai_apack_n = (int)c->v;
        break;
    }
}

static void ai_drain(void)                       /* the commands into the engine's queue, while it has room for a piece */
{
    uint32_t w = ai_qw, r = ai_qr;
    VIBE_ACQUIRE();
    while (r != w && QN - (q_w - q_r) > P_NPARAMS + 16u) {
        ai_do(&ai_q[r % AI_QN]);
        r++;
    }
    VIBE_RELEASE();
    ai_qr = r;
}

/* the engine's MIDI out (it sends only while MIDI out is on): from the render, so from the audio flow alone */
/* the landscape's notes: the audio writes ai_nq, then ai_nw; the drawing reads to ai_nw, then ai_nr. Full (nothing
 * is painting): dropped */
#define AI_NN 256u
static uint32_t ai_nq[AI_NN];
static volatile uint32_t ai_nw, ai_nr;
static void ai_note(uint32_t st, uint32_t d1, uint32_t d2)
{
    const uint32_t w = ai_nw;
    if (w - ai_nr >= AI_NN)
        return;
    ai_nq[w % AI_NN] = st | d1 << 8 | d2 << 16;
    VIBE_RELEASE();
    ai_nw = w + 1u;
}
void en_note_tap(uint32_t st, uint32_t d1, uint32_t d2)
{
    if (st < 0xF0u || st == 0xFCu)               /* (notes, and the stop: not the clock) */
        ai_note(st, d1, d2);
}
void en_midi_out(uint32_t st, uint32_t d1, uint32_t d2)
{
    if ((st & 0xF0u) == 0xB0u)                   /* (all notes off: the engine sends it past its own gate) */
        ai_note(st, d1, d2);
    vibe_midi_send((uint8_t)st, (uint8_t)d1, (uint8_t)d2);
}

/* ------------------------------------------------------------------------------------------- the resampler --- */
#define AI_RQ 256u                               /* the engine's block: the FM-1's (main_fm1.c: REND_FRAMES(256)) */
#define AI_RN 1024u                              /* the engine's output at 44.1 kHz, a ring (a power of two) */
#define AI_TAPS 32                               /* a frame from input frames ip-15 .. ip+16 */
#define AI_HALF 16
#define AI_PH 256                                /* phases of the fraction, linear between them */
static int32_t ai_blk[2u * AI_RQ];
static float ai_fl[AI_RN], ai_fr[AI_RN];
static uint32_t ai_fw, ai_ip;                    /* frames written; the read position's whole part */
static double ai_fp, ai_step;                    /* its fraction; 44100 / the host's rate */
static int ai_pass;                              /* the host at 44.1 kHz: the engine's samples as they are */
static float ai_h[AI_PH + 1][AI_TAPS], ai_dh[AI_PH][AI_TAPS];
/* the inputs, the other way: the host's rate to the engine's, into a ring the engine's blocks take from. The ring
 * starts AI_LEAD frames ahead (silence), since the engine renders a block before the host has given its input */
#define AI_LEAD 384u                             /* (at 44.1 kHz: one block, 256) */
#define AI_HN 64u                                /* the inputs at the host's rate, the resampler's reach (a power of two) */
static float ai_g[AI_PH + 1][AI_TAPS], ai_dg[AI_PH][AI_TAPS];
static float ai_xl[AI_HN], ai_xr[AI_HN];
static uint32_t ai_xw, ai_xp;                    /* host frames written; the read position's whole part */
static double ai_xf, ai_xstep;                   /* its fraction; the host's rate / 44100 */
static float ai_il[AI_RN], ai_ir[AI_RN];         /* the inputs at 44.1 kHz: frame f of the engine's at f */
static uint32_t ai_iw;                           /* frames written (it starts at AI_LEAD) */
static float ai_el[AI_RQ], ai_er[AI_RQ];         /* a block's, as the engine reads them */
static volatile int ai_in_want = 1;              /* (the controls) the inputs heard */
static volatile float ai_in_lvl = 0.8f, ai_in_dry = 1.0f;   /* (the controls) their level on the bus; their dry */
static volatile int ai_in_seen;                  /* (the audio) the host gives an input */
static volatile float ai_in_pk[2];               /* (the audio) their peaks, falling: the meters */

#define AI_PI 3.14159265358979323846
static double ai_sin(double x)                   /* (no libm): to -pi .. pi, then its series */
{
    double t, s, x2;
    int i;
    long long n = (long long)(x / (2.0 * AI_PI) + (x < 0.0 ? -0.5 : 0.5));
    x -= (double)n * 2.0 * AI_PI;
    x2 = x * x;
    t = s = x;
    for (i = 1; i < 18; i++) {
        t *= -x2 / ((2.0 * i) * (2.0 * i + 1.0));
        s += t;
    }
    return s;
}

static void ai_table(float (*ai_h)[AI_TAPS], float (*ai_dh)[AI_TAPS], double cut)   /* cut: the low-pass, in cycles of
                                                  * the input's rate (0.5: Nyquist) */
{
    int p, k;
    for (p = 0; p <= AI_PH; p++) {
        double row[AI_TAPS], sum = 0.0;
        for (k = 0; k < AI_TAPS; k++) {
            const double d = (double)p / AI_PH + (AI_HALF - 1) - k, x = 2.0 * AI_PI * cut * d;
            const double s = d == 0.0 ? 1.0 : ai_sin(x) / x;
            const double w = d <= -AI_HALF || d >= AI_HALF ? 0.0
                           : 0.42 + 0.5 * ai_sin(AI_PI * d / AI_HALF + 0.5 * AI_PI) + 0.08 * ai_sin(2.0 * AI_PI * d / AI_HALF + 0.5 * AI_PI);
            row[k] = s * w;
            sum += row[k];
        }
        for (k = 0; k < AI_TAPS; k++)
            ai_h[p][k] = (float)(row[k] / sum);  /* (each phase passes DC at unity) */
    }
    for (p = 0; p < AI_PH; p++)
        for (k = 0; k < AI_TAPS; k++)
            ai_dh[p][k] = ai_h[p + 1][k] - ai_h[p][k];
}

/* ---------------------------------------------------------------------------------------- the host's clock --- */
/* A DAW that plays (the plugin), a MIDI clock (the VIBE, the browser): vibe_transport() gives its tempo and where it
 * is, in quarters. The engine follows a clock as on the FM-1 (en_clock: 24 a quarter, six a step, START from the top):
 * the pulses are counted off the host's position, so the grid stays on the host's beat, and a loop only goes on */
static volatile uint8_t ai_hhas;                 /* the host leads (the events: MIDI's own clock bytes left alone) */
static volatile float ai_hbpm;                   /* its tempo, for the display */
static int ai_hplay;
static int ai_hsr = 48000;                       /* the host's rate */
static int32_t ai_hlast;                         /* the last pulse given */
static double ai_hpos, ai_htpf;                  /* the block's first frame in pulses; pulses a frame */

static int32_t ai_floor(double x)
{
    const int32_t i = (int32_t)x;
    return x < (double)i ? i - 1 : i;
}

static void ai_host_block(void)                  /* a host's block begins */
{
    const vibe_transport_info *t = vibe_transport();
    const int lead = t && t->has && t->bpm > 0.0f;
    ai_hhas = (uint8_t)lead;
    if (lead) {
        const en_param_t *in = en_param_info(P_TEMPO);
        int b = (int)(t->bpm + 0.5f);
        b = b < in->lo ? in->lo : b > in->hi ? in->hi : b;
        if (b != ai_htempo) {                    /* (the echo's times, the swing: by its tempo too) */
            ai_htempo = b;
            en_set(P_TEMPO, b);
        }
        ai_hbpm = t->bpm;
    } else if (ai_htempo != ai_etempo) {         /* it gave the tempo back: the piece's own again (or, 1.3, the one a
                                                  * host without a position sent as an event) */
        ai_htempo = ai_etempo;
        en_set(P_TEMPO, ai_etempo ? ai_etempo : ai_atempo);
    }
    if (lead && t->playing) {
        const double pos = t->beat * 24.0;
        const int32_t at = ai_floor(pos);
        if (!ai_hplay) {
            ai_hplay = 1;
            en_clock(EN_CLK_START);
            ai_hlast = at - 1;                   /* (the first pulse with the start) */
        } else if (at < ai_hlast - 1 || at > ai_hlast + 8)
            ai_hlast = at;                       /* (it jumped: a loop, a click in the song) */
        ai_hpos = pos;
        ai_htpf = (double)t->bpm * 24.0 / (60.0 * (double)ai_hsr);
    } else if (ai_hplay) {
        ai_hplay = 0;
        en_clock(EN_CLK_STOP);
    }
}

static void ai_host_to(int n)                    /* before an engine block: the pulses due by the host block's frame n */
{
    if (ai_hplay) {
        const int32_t at = ai_floor(ai_hpos + (double)n * ai_htpf);
        int k = 0;
        while (ai_hlast < at && k++ < 8) {
            en_clock(EN_CLK_TICK);
            ai_hlast++;
        }
    }
}

static void ai_render(void)                      /* one engine block into the ring */
{
    uint32_t k;
    int live = 0;
    ai_drain();
    for (k = 0; k < AI_RQ; k++) {                /* this block's inputs (what the host has not given yet: silence) */
        const uint32_t f = ai_fw + k, i = f & (AI_RN - 1u);
        const int have = (int32_t)(ai_iw - f) > 0;
        ai_el[k] = have ? ai_il[i] : 0.0f;
        ai_er[k] = have ? ai_ir[i] : 0.0f;
        live |= ai_el[k] != 0.0f || ai_er[k] != 0.0f;
    }
    en_in_l = live ? ai_el : 0;
    en_in_r = live ? ai_er : 0;
    en_in_dry = ai_in_dry;
    en_render(ai_blk, AI_RQ, ai_gain);
    for (k = 0; k < AI_RQ; k++) {
        const uint32_t i = (ai_fw + k) & (AI_RN - 1u);
        ai_fl[i] = (float)ai_blk[2u * k] * (1.0f / 8388608.0f);   /* (24-bit: exact in a float) */
        ai_fr[i] = (float)ai_blk[2u * k + 1u] * (1.0f / 8388608.0f);
    }
    ai_fw += AI_RQ;
}

static void ai_render_at(int n)                  /* (at the host block's frame n) */
{
    ai_host_to(n);
    ai_render();
}

static float ai_clip(float x) { return x > 1.0f ? 1.0f : x < -1.0f ? -1.0f : x; }

static float ai_sane(float x)                    /* an input's sample: within full scale; not a number: silence (by its
                                                  * bits: the build's fast maths takes a NaN test away) */
{
    union {
        float f;
        uint32_t u;
    } v;
    v.f = x;
    if ((v.u & 0x7F800000u) == 0x7F800000u)
        return 0.0f;
    return ai_clip(x);
}

static void ai_in_put(float l, float r)          /* a frame at 44.1 kHz into the engine's ring */
{
    const uint32_t i = ai_iw++ & (AI_RN - 1u);
    ai_il[i] = l;
    ai_ir[i] = r;
}

static void ai_in_frame(float l, float r)        /* a frame of the inputs, at the host's rate */
{
    if (ai_pass) {
        ai_in_put(l, r);
        return;
    }
    ai_xl[ai_xw & (AI_HN - 1u)] = l;
    ai_xr[ai_xw & (AI_HN - 1u)] = r;
    ai_xw++;
    while ((int32_t)(ai_xw - ai_xp) >= AI_HALF + 1) {
        const double ph = ai_xf * AI_PH;
        const int p = (int)ph;
        const float t = (float)(ph - p);
        const float *h = ai_g[p], *dh = ai_dg[p];
        const uint32_t base = ai_xp - (AI_HALF - 1);
        float a = 0.0f, b = 0.0f;
        uint32_t whole;
        int k;
        for (k = 0; k < AI_TAPS; k++) {
            const float c = h[k] + t * dh[k];
            const uint32_t i = (base + (uint32_t)k) & (AI_HN - 1u);
            a += c * ai_xl[i];
            b += c * ai_xr[i];
        }
        ai_in_put(a, b);
        ai_xf += ai_xstep;
        whole = (uint32_t)ai_xf;
        ai_xp += whole;
        ai_xf -= whole;
    }
}

void vibe_on_audio(const float *in, float *out_l, float *out_r, int frames)
{
    const float *in2 = vibe_input(1);
    const int heard = ai_in_want && (in || in2);
    const float lvl = ai_in_lvl;
    float pl = ai_in_pk[0], pr = ai_in_pk[1];
    int n;
    ai_in_seen = in || in2;
    ai_host_block();
    if (!in)                                     /* one jack only: it, in the middle */
        in = in2;
    if (!in2)
        in2 = in;
    if (heard)
        for (n = 0; n < frames; n++) {           /* (the meters: the inputs as they come, before their level) */
            const float a = ai_sane(in[n]), b = ai_sane(in2[n]);
            pl = (a < 0.0f ? -a : a) > pl ? (a < 0.0f ? -a : a) : pl;
            pr = (b < 0.0f ? -b : b) > pr ? (b < 0.0f ? -b : b) : pr;
        }
    {                                            /* (down 20 dB in a third of a second) */
        const float fall = 1.0f - 6.9f * (float)frames * (float)ai_step / (0.33f * 44100.0f);
        ai_in_pk[0] = pl * (fall > 0.0f ? fall : 0.0f);
        ai_in_pk[1] = pr * (fall > 0.0f ? fall : 0.0f);
    }
    if (ai_pass) {
        for (n = 0; n < frames; n++) {
            uint32_t i;
            if (heard)
                ai_in_frame(ai_sane(in[n]) * lvl, ai_sane(in2[n]) * lvl);
            else
                ai_in_frame(0.0f, 0.0f);
            if (ai_ip == ai_fw)
                ai_render_at(n);
            i = ai_ip++ & (AI_RN - 1u);
            out_l[n] = ai_clip(ai_fl[i]);
            out_r[n] = ai_clip(ai_fr[i]);
        }
    } else {
        for (n = 0; n < frames; n++) {
            const double ph = ai_fp * AI_PH;
            const int p = (int)ph;
            const float t = (float)(ph - p);
            const float *h = ai_h[p], *dh = ai_dh[p];
            const uint32_t base = ai_ip - (AI_HALF - 1);
            float l = 0.0f, r = 0.0f;
            uint32_t whole;
            int k;
            if (heard)
                ai_in_frame(ai_sane(in[n]) * lvl, ai_sane(in2[n]) * lvl);
            else
                ai_in_frame(0.0f, 0.0f);
            while ((int32_t)(ai_fw - ai_ip) < AI_HALF + 1)
                ai_render_at(n);
            for (k = 0; k < AI_TAPS; k++) {
                const float c = h[k] + t * dh[k];
                const uint32_t i = (base + (uint32_t)k) & (AI_RN - 1u);
                l += c * ai_fl[i];
                r += c * ai_fr[i];
            }
            out_l[n] = ai_clip(l);
            out_r[n] = ai_clip(r);
            ai_fp += ai_step;
            whole = (uint32_t)ai_fp;
            ai_ip += whole;
            ai_fp -= whole;
        }
    }
    ai_frames += (uint32_t)frames;
}

/* ----------------------------------------------------------------------------------- the control flow's side --- */
static int16_t ai_par[P_NPARAMS];                /* the piece's parameters as the controls last set them */
static int ai_piece;
static int ai_mac[EN_NMAC], ai_chorus;           /* the master actions, -50 .. 50 (Filter, Wet, Energy); the Chorus, 0 .. 100 */
static int ai_grp, ai_pg[6];                     /* the pages: F1-F6's group, and each group's page */
static char ai_said[40];                         /* a line for a moment (encoders A and B: what they set) */
static uint32_t ai_say_until;                    /* in output frames */
static float ai_sr;
static uint32_t ai_fxp, ai_fxb, ai_mv;           /* the effects held: on the pads, on the black keys; the moves */
static int ai_help;                              /* HOME's overview open */
static int ai_pko;                               /* (1.7) K6's Packs list open */
static void ai_pk_open(int on);
static int ai_land;                              /* K5 or MENU: the display is the landscape */
static uint8_t ai_lpal, ai_lgnd;                 /* its colours (K3: 4 of them) and its ground (K4: 3) */
#define AI_SW 960                                /* the stage: the landscape's 480 x 270, each pixel four */
#define AI_SH 540
static uint16_t ai_stage[AI_SW * AI_SH];
static float ai_acc[VE_COUNT];                   /* the encoders' fractions of a detent */
static const char *ai_piece_ch[EN_NPIECES];

/* (1.7) the pieces: AISLING's own eight (0..7), then the pack's (8..15) */
static int ai_npieces(void) { return ai_pack_n ? 2 * EN_NPIECES : EN_NPIECES; }
static const char *ai_name(int i)
{
    pk_piece_t pk;
    return ai_packed(i, &pk) ? (const char *)pk.name : en_piece_name(i % EN_NPIECES);
}
static int ai_empty(int i)                       /* (a place the pack left empty: project.c's piece_empty) */
{
    pk_piece_t pk;
    return ai_packed(i, &pk) && pk_empty(&pk);
}
static int ai_ring(int i, int e)                 /* (ui.c's set_piece_ring) e places on: past the eighth the pack's
                                                  * first, and round; a place the pack left empty passed over */
{
    const int all = ai_npieces(), d = e < 0 ? -1 : 1;
    int k;
    for (e = e < 0 ? -e : e; e > 0; e--)
        for (k = 0; k < all; k++) {              /* (the eight are never empty: it ends) */
            i = (i + d + all) % all;
            if (!ai_empty(i))
                break;
        }
    return i;
}

enum { AP_VOLUME, AP_PIECE, AP_INPUT, AP_INDRY, AP_N };
static const vibe_param AI_PARAMS0[AP_N] = {
    {"volume", "Volume", 0.0f, 1.0f, 0.5f, "", 0, 0},
    {"piece", "Piece", 0.0f, (float)(EN_NPIECES - 1), 0.0f, "", EN_NPIECES, ai_piece_ch},
    {"input", "Input", 0.0f, 1.0f, 0.8f, "", 0, 0},
    {"indry", "Input dry", 0.0f, 1.0f, 1.0f, "", 0, 0},
};

/* the effects grid: the pads, a row a group (the FM-1's grid, in its order: EN_FX_*). Echo, Filter, Space, Moves */
static const uint32_t AI_GROUP_RGB[4] = {0xFF8A1F, 0x3FD0E0, 0x9B6BFF, 0x1EA462};
static const char *const AI_FX_NAME[16] = {"Repeat", "Time", "Tape stop", "Shimmer", "Low-pass", "High-pass", "Sweep",
                                           "Phaser", "Reverb", "Ceo", "Freeze", "Wash", "Octave", "Return", "Fras", "Macalla"};
/* the black keys, as the FM-1's (ui.c BLACK_DO), the first ten: an effect each while held, or a move (100 + EN_MV_*) */
#define AI_NBLACK 10
static const uint8_t AI_BLACK_DO[AI_NBLACK] = {EN_FX_TAKEOFF, EN_FX_SUPERNOVA, EN_FX_TWITTER, EN_FX_REPEAT, EN_FX_SHIMMER,
                                               EN_FX_FREEZE, EN_FX_OCTAVE, EN_FX_RETURN, 100 + EN_MV_RISE, 100 + EN_MV_CLOSE};
static const int8_t AI_WHITE[12] = {0, -1, 1, -1, 2, 3, -1, 4, -1, 5, -1, 6};   /* a pitch class's white key, -1 black */
static const int8_t AI_BLACKPC[12] = {-1, 0, -1, 1, -1, -1, 2, -1, 3, -1, 4, -1};

static void ai_leds(void)
{
    int p;
    for (p = 0; p < 16; p++)
        vibe_led_pad(p, AI_GROUP_RGB[p >> 2], ai_fxp >> p & 1u ? 1.0f : 0.18f);
    vibe_led_button(VB_PLAY, 0x1EA462, en_playing ? 1.0f : 0.15f);
    vibe_led_button(VB_REC, 0xFF3B30, en_frozen ? 1.0f : 0.15f);
    vibe_led_button(VB_K1, 0x3FD0E0, ai_in_want && ai_in_seen ? 1.0f : 0.15f);
}

static void ai_fx_send(void)
{
    ai_post(AI_FX, 0, (int32_t)(ai_fxp | ai_fxb));
    ai_post(AI_MOVE, 0, (int32_t)ai_mv);
}

static char *ai_cat(char *d, const char *s)      /* (no libc's strcat: returns the end) */
{
    while (*s)
        *d++ = *s++;
    *d = 0;
    return d;
}

/* ----------------------------------------------------------------------------------------------- the patches --- */
/* (1.7) Patch, each layer's last voice (amb.h's sixteen bytes a layer): the control flow's copy of the four as they play,
 * each byte as en_patch keeps it (clamped; a signed one as int8_t). The piece's own: a pack piece's where it has one,
 * else the plain one (PT_DEF), as pk_patch gives the engine */
static uint8_t ai_pt[4][EN_PATCH_N];
static int8_t ai_ptlo[EN_PATCH_N], ai_pthi[EN_PATCH_N];   /* each byte's range, as en_patch clamps it */

static void ai_pt_ranges(void)                   /* (the engine's own: asked of en_patch, before en_init sets the plain
                                                  * patches again) */
{
    uint8_t p[EN_PATCH_N], lo[EN_PATCH_N], hi[EN_PATCH_N], neg[EN_PATCH_N];
    int b;
    memset(p, 0x80, sizeof p);                   /* -128 where a byte is signed (its low end), 128 where not (its high) */
    en_patch(0, p);
    en_patch_get(0, neg);
    memset(p, 0, sizeof p);
    en_patch(0, p);
    en_patch_get(0, lo);
    memset(p, 0x7F, sizeof p);                   /* (127: above every high end) */
    en_patch(0, p);
    en_patch_get(0, hi);
    for (b = 0; b < EN_PATCH_N; b++) {
        const int sgn = (int8_t)neg[b] < 0;
        ai_ptlo[b] = sgn ? (int8_t)neg[b] : (int8_t)lo[b];
        ai_pthi[b] = (int8_t)hi[b];
    }
}

static int ai_pt_signed(int b) { return ai_ptlo[b] < 0; }

static uint8_t ai_pt_cl(int b, uint8_t raw)      /* (en_patch's clamp) */
{
    const int v = ai_pt_signed(b) ? (int8_t)raw : raw;
    return (uint8_t)(v < ai_ptlo[b] ? ai_ptlo[b] : v > ai_pthi[b] ? ai_pthi[b] : v);
}

static int ai_pt_val(int l, int b) { return ai_pt_signed(b) ? (int8_t)ai_pt[l][b] : ai_pt[l][b]; }

static void ai_pt_own(int i, uint8_t own[4][EN_PATCH_N])   /* piece i's own four (pure) */
{
    pk_piece_t pk;
    const uint8_t *q = 0;
    int l, b;
    if (ai_packed(i, &pk))
        q = pk.patches;
    for (l = 0; l < 4; l++) {
        const int has = q && pk.pmask >> l & 1;
        for (b = 0; b < EN_PATCH_N; b++)
            own[l][b] = ai_pt_cl(b, has ? q[b] : (uint8_t)PT_DEF[l][b]);
        if (has)
            q += EN_PATCH_N;
    }
}

/* -------------------------------------------------------------------------------------------------- saving --- */
/* A piece's edits: a file each, "piece-1" .. "piece-8" (1.7: the pack's "pack-1" .. "pack-8"), written when the piece
 * is left, when the host keeps its state (VIBE_EV_SAVE) and two seconds after the last change; none while the piece is
 * as written. "state": the piece selected (in its bank), the page's group, Tune and MIDI out (the FM-1's: not a
 * piece's); "bank" (1.7): which eight. A piece's Patch sounds as edited (1.7): "patch-1" .. "patch-8", "pack-patch-1"
 * .. "pack-patch-8", the same way. In a DAW they travel with the song */
#define AI_MAGIC 0x4C534941u                     /* "AISL" */
#define AI_FORMAT 1u
typedef struct {
    uint32_t magic;
    uint16_t format, n;
    int16_t par[P_NPARAMS];
} ai_pfile;
typedef struct {
    uint32_t magic;
    uint16_t format;
    uint8_t piece, grp;
    int16_t tune, midi;
} ai_sfile;
typedef struct {                                 /* (1.1: the landscape. Its own file, so 1.0's state still reads) */
    uint32_t magic;
    uint16_t format;
    uint8_t view, pal, gnd, spare;
} ai_lfile;
typedef struct {                                 /* (1.7: the bank. Its own file, so 1.3's state still reads, and 1.3
                                                  * still reads this one's) */
    uint32_t magic;
    uint16_t format;
    uint8_t bank, spare;
} ai_bfile;
typedef struct {                                 /* (1.7: a piece's four patches, all sixteen bytes each) */
    uint32_t magic;
    uint16_t format, n;
    uint8_t p[4][EN_PATCH_N];
} ai_tfile;
static uint8_t ai_edited[2 * EN_NPIECES];        /* the piece has a file */
static uint8_t ai_pedited[2 * EN_NPIECES];       /* (1.7) a patch file */
static int ai_dirty, ai_sdirty;                  /* the piece's edits, the state: not written yet */
static uint32_t ai_dirty_at, ai_reset_until;     /* in output frames */

static void ai_tell_all(void);
static void ai_tell_piece(void);

static int ai_global(int p) { return p == P_TUNE || p == P_MIDI; }

static const char *ai_pname(char *b, int i)
{
    char *q = ai_cat(b, i < EN_NPIECES ? "piece-" : "pack-");
    q[0] = (char)('1' + i % EN_NPIECES);
    q[1] = 0;
    return b;
}

static const char *ai_tname(char *b, int i)      /* (1.7) its patch file's */
{
    char *q = ai_cat(b, i < EN_NPIECES ? "patch-" : "pack-patch-");
    q[0] = (char)('1' + i % EN_NPIECES);
    q[1] = 0;
    return b;
}

static int ai_patch_read(int i, uint8_t p[4][EN_PATCH_N])   /* 1: the file's patches, each byte within its range */
{
    static ai_tfile f;
    char nm[16];
    int l, b;
    if (vibe_store_read(ai_tname(nm, i), &f, (int)sizeof f) != (int)sizeof f || f.magic != AI_MAGIC
        || f.format != AI_FORMAT || f.n != EN_PATCH_N)
        return 0;
    for (l = 0; l < 4; l++)
        for (b = 0; b < EN_PATCH_N; b++)
            p[l][b] = ai_pt_cl(b, f.p[l][b]);
    return 1;
}

static int ai_piece_read(int i, int16_t *par)    /* 1: the file's parameters, each within its range */
{
    static ai_pfile f;
    char nm[12];
    int p;
    if (vibe_store_read(ai_pname(nm, i), &f, (int)sizeof f) != (int)sizeof f || f.magic != AI_MAGIC
        || f.format != AI_FORMAT || f.n != P_NPARAMS)
        return 0;
    for (p = 0; p < P_NPARAMS; p++) {
        const en_param_t *in = en_param_info(p);
        par[p] = f.par[p] < in->lo ? in->lo : f.par[p] > in->hi ? in->hi : f.par[p];
    }
    return 1;
}

static void ai_store(void)                       /* (the events and the draw: never the audio) */
{
    if (ai_dirty) {
        static ai_pfile f;
        static int16_t rec[P_NPARAMS];
        uint16_t pool;
        char nm[12];
        int p, same = 1;
        ai_recipe(ai_piece, rec, &pool);
        for (p = 0; p < P_NPARAMS; p++)
            if (!ai_global(p) && rec[p] != ai_par[p])
                same = 0;
        ai_pname(nm, ai_piece);
        if (same) {                              /* turned back to the piece as written: no file */
            if (ai_edited[ai_piece])
                vibe_store_delete(nm);
            ai_edited[ai_piece] = 0;
        } else {
            f.magic = AI_MAGIC;
            f.format = AI_FORMAT;
            f.n = P_NPARAMS;
            memcpy(f.par, ai_par, sizeof f.par);
            if (!vibe_store_write(nm, &f, (int)sizeof f))
                ai_edited[ai_piece] = 1;
        }
        {                                        /* (1.7) its patches: the same, a file of their own */
            static ai_tfile t;
            static uint8_t own[4][EN_PATCH_N];
            char tn[16];
            ai_pt_own(ai_piece, own);
            ai_tname(tn, ai_piece);
            if (!memcmp(own, ai_pt, sizeof own)) {
                if (ai_pedited[ai_piece])
                    vibe_store_delete(tn);
                ai_pedited[ai_piece] = 0;
            } else {
                t.magic = AI_MAGIC;
                t.format = AI_FORMAT;
                t.n = EN_PATCH_N;
                memcpy(t.p, ai_pt, sizeof t.p);
                if (!vibe_store_write(tn, &t, (int)sizeof t))
                    ai_pedited[ai_piece] = 1;
            }
        }
        ai_dirty = 0;
    }
    if (ai_sdirty) {
        ai_sfile f;
        memset(&f, 0, sizeof f);
        f.magic = AI_MAGIC;
        f.format = AI_FORMAT;
        f.piece = (uint8_t)(ai_piece % EN_NPIECES);
        f.grp = (uint8_t)ai_grp;
        f.tune = ai_par[P_TUNE];
        f.midi = ai_par[P_MIDI];
        vibe_store_write("state", &f, (int)sizeof f);
        {
            ai_bfile b;
            memset(&b, 0, sizeof b);
            b.magic = AI_MAGIC;
            b.format = AI_FORMAT;
            b.bank = (uint8_t)(ai_piece / EN_NPIECES);
            vibe_store_write("bank", &b, (int)sizeof b);
        }
        {
            ai_lfile l;
            memset(&l, 0, sizeof l);
            l.magic = AI_MAGIC;
            l.format = AI_FORMAT;
            l.view = (uint8_t)ai_land;
            l.pal = ai_lpal;
            l.gnd = ai_lgnd;
            vibe_store_write("land", &l, (int)sizeof l);
        }
        ai_sdirty = 0;
    }
}

/* piece i: the actions back to 0 first (ui.c's mac_home); its recipe, then its saved edits (saved: 0, as written) */
static void ai_piece_go(int i, int saved)
{
    static int16_t ed[P_NPARAMS];
    const int16_t tune = ai_par[P_TUNE], midi = ai_par[P_MIDI];
    uint16_t pool;
    int n = ai_npieces();
    ai_piece = (i % n + n) % n;
    n = 0;
    ai_recipe(ai_piece, ai_par, &pool);          /* (pure: the recipe's table) */
    for (i = 0; i < EN_NMAC; i++)
        if (ai_mac[i]) {
            ai_mac[i] = 0;
            ai_post(AI_MACRO, i, 0);
        }
    if (ai_chorus) {
        ai_chorus = 0;
        ai_post(AI_CHORUS, 0, 0);
    }
    ai_post(AI_PIECE, ai_piece, 0);              /* (the audio: the piece's own patches, pk_patch) */
    ai_pt_own(ai_piece, ai_pt);
    ai_pedited[ai_piece] = 0;
    if (saved) {                                 /* (1.7) its patches as edited: what differs, after the piece */
        static uint8_t pe[4][EN_PATCH_N];
        int l, b;
        if (ai_patch_read(ai_piece, pe))
            for (l = 0; l < 4; l++)
                for (b = 0; b < EN_PATCH_N; b++)
                    if (pe[l][b] != ai_pt[l][b]) {
                        ai_pt[l][b] = pe[l][b];
                        ai_post(AI_PATCH, l << 8 | b, ai_pt_val(l, b));
                        ai_pedited[ai_piece] = 1;
                    }
    }
    if (saved && ai_piece_read(ai_piece, ed)) {
        for (i = 0; i < P_NPARAMS; i++)
            if (!ai_global(i) && ed[i] != ai_par[i]) {
                ai_par[i] = ed[i];
                ai_post(AI_SET, i, ed[i]);
                if (i == P_MODE)
                    ai_post(AI_POOL, 0, EN_MODE_POOL[ed[i] % EN_NMODES]);
                n++;
            }
        if (n)
            ai_post(AI_REGROW, 0, 0);
    }
    ai_edited[ai_piece] = n != 0;
    ai_par[P_TUNE] = tune;                       /* (not a piece's: as they were) */
    ai_par[P_MIDI] = midi;
    ai_tell_all();
}

static void ai_set_piece(int i)
{
    ai_sdirty = 1;
    ai_store();                                  /* (the piece left: its edits kept) */
    ai_piece_go(i, 1);
    ai_sdirty = 1;
    ai_dirty_at = ai_frames;
}

static void ai_key(int k, int down)              /* the 25 keys, C to C: the white the Lead's scale degrees (ui.c's
                                                  * en_lead_key), the black the FM-1's black-key effects */
{
    const int oct = k / 12, pc = k % 12;
    if (AI_WHITE[pc] >= 0)
        ai_post(AI_LKEY, oct * 7 + AI_WHITE[pc], down);
    else {
        const int b = oct * 5 + AI_BLACKPC[pc];
        int d;
        if (b < 0 || b >= AI_NBLACK)
            return;
        d = AI_BLACK_DO[b];
        if (d >= 100)
            ai_mv = down ? ai_mv | (uint32_t)(d - 100) : ai_mv & ~(uint32_t)(d - 100);
        else
            ai_fxb = down ? ai_fxb | 1u << d : ai_fxb & ~(1u << d);
        ai_fx_send();
    }
}

static void ai_pad(int p, int down)
{
    if (p < 0 || p >= 16)
        return;
    ai_fxp = down ? ai_fxp | 1u << p : ai_fxp & ~(1u << p);
    ai_fx_send();
    ai_leds();
}

/* (ui.c's midi_in) notes: the Lead, to the scale; clock: the grid. (1.3, for a sequencer that plays it as an instrument:
 * Strudel, a DAW's clip) channel 2 the Lead, 3 the Sequence and 4 Sequence 2 with the notes as played, not to the scale
 * (en_note: the Lead holds, the Sequences are plucked, by their velocity); a program change 1..8 (0..7 on the wire)
 * chooses the piece, as on the FM-1 (1.7: 9..16, the pack's) */
static void ai_midi(const uint8_t *m)
{
    const uint32_t st = m[0], hi = st & 0xF0u, ch = st & 0x0Fu;
    if (ch >= 1u && ch <= 3u && (hi == 0x90u || hi == 0x80u)) {
        static const uint8_t LAYER[4] = {0, 2, 1, 3};
        const int vel = hi == 0x90u ? m[2] & 0x7F : 0;
        if (vel || ch == 1u)                     /* (a Sequence's note rings out by itself: no note off) */
            ai_post(AI_NOTE, m[1] & 0x7F, LAYER[ch] << 8 | vel);
        return;
    }
    if (hi == 0xC0u) {
        const int i = m[1] & 0x7F;
        if (i < ai_npieces() && i != ai_piece) {
            ai_set_piece(i);
            ai_tell_piece();
        }
        return;
    }
    if (st == 0xF8u || st == 0xFAu || st == 0xFBu || st == 0xFCu) {
        if (!ai_hhas)                            /* (the host counts the same clock into its position: once) */
            ai_post(AI_CLOCK, st == 0xF8u ? EN_CLK_TICK : st == 0xFAu ? EN_CLK_START : st == 0xFBu ? EN_CLK_CONTINUE : EN_CLK_STOP, 0);
    } else if (hi == 0x90u || hi == 0x80u)
        ai_post(AI_LMIDI, m[1] & 0x7F, hi == 0x90u && m[2]);
    else if (hi == 0xB0u && (m[1] == 120u || m[1] == 123u))
        ai_post(AI_LMIDI, -1, 0);
}

/* the pages (the FM-1's views, ui.c's VIEW_KNOB and KNOB_LABEL: its four knobs each): F1-F6 a group, pressed again its
 * next page. A knob is a parameter, or one of these */
enum { AK_FILTER = P_NPARAMS, AK_WET, AK_ENERGY, AK_CHORUS, AK_IN, AK_INDRY, AK_MODE, AK_NONE, AK_PATCH };
/* (1.7) AK_PATCH on: a layer's Patch, a byte each (layer * 16 + byte, amb.h's order) */
#define AI_PK(l, b) (AK_PATCH + (l) * EN_PATCH_N + (b))
#define AI_ISPK(k) ((k) >= AK_PATCH)
/* the modes as the knob steps through them (ui.c's MODE_ORDER: the most common first) */
static const uint8_t AI_MODE_ORDER[EN_NMODES] = {MODE_AEOLIAN, MODE_IONIAN, MODE_DORIAN, MODE_MIXOLYDIAN, MODE_PENT_MIN,
                                                 MODE_PENT_MAJ, MODE_PHRYGIAN, MODE_LYDIAN, MODE_HEX_MAJ, MODE_HEX_MIN, MODE_BLUES};
typedef struct {
    const char *name;
    uint16_t k[4];
    const char *lab[4];
} ai_page;
static const ai_page AI_PAGE[] = {
    {"Aisling", {AK_FILTER, P_EVOLVE, P_MOTION, P_DRIFT}, {"Filter", "Evolve", "Motion", "Drift"}},
    {"Perform", {AK_FILTER, AK_WET, AK_ENERGY, AK_CHORUS}, {"Filter", "Wet", "Energy", "Chorus"}},
    {"Key", {P_TEMPO, P_ROOT, AK_MODE, P_TRANS}, {"Tempo", "Root", "Mode", "Transpose"}},
    {"Arc", {P_LDIN, P_BRIDGE, P_ARC, P_LMEM}, {"Lead in", "Bridge", "Arc", "Memory"}},
    {"Mix", {P_CHORD, P_SEQ, P_LEAD, P_SEQ2}, {"Drone", "Seq", "Lead", "Seq 2"}},
    {"Drone", {P_PEDAL, P_CRES, P_PHASER, P_CATT}, {"Pedal", "Reso", "Phaser", "Attack"}},
    {"Drone sound", {P_CCOL, P_DREL, P_DRREV, P_DRECHO}, {"Colour", "Release", "Reverb", "Echo"}},
    {"Drone move", {P_MW0, P_MT0, P_MR0, P_MI0}, {"Width", "Time", "Rate", "Intro"}},
    {"Sequence", {P_DENSITY, P_SEQOCT, P_SEQLEN, P_SEQGRID}, {"Density", "Octave", "Length", "Grid"}},
    {"Seq sound", {P_CUTOFF, P_DECAY, P_SQREV, P_SQECHO}, {"Cutoff", "Decay", "Reverb", "Echo"}},
    {"Repeats", {P_TAPA, P_TAPAT, P_TAPB, P_TAPBT}, {"Repeat A", "A time", "Repeat B", "B time"}},
    {"Seq move", {P_MW1, P_MT1, P_MR1, P_MI1}, {"Width", "Time", "Rate", "Intro"}},
    {"Lead", {P_LDENS, P_LOCT, P_ORN, P_VIB}, {"Phrases", "Octave", "Ornament", "Vibrato"}},
    {"Lead sound", {P_LTONE, P_LATT, P_LDREV, P_LDECHO}, {"Tone", "Attack", "Reverb", "Echo"}},
    {"Lead style", {P_ORN, P_GLIDE, P_VIB, P_LMEM}, {"Ornament", "Glide", "Vibrato", "Memory"}},
    {"Lead move", {P_MW2, P_MT2, P_MR2, P_MI2}, {"Width", "Time", "Rate", "Intro"}},
    {"Sequence 2", {P_SCH1, P_SEQ2OCT, P_SEQ2LEN, P_SEQ2}, {"Chance", "Octave", "Length", "Level"}},
    {"Seq2 sound", {P_S2CUT, P_S2DEC, P_S2REV, P_S2ECHO}, {"Cutoff", "Decay", "Reverb", "Echo"}},
    {"Seq2 move", {P_MW3, P_MT3, P_MR3, P_MI3}, {"Width", "Time", "Rate", "Intro"}},
    {"Space", {P_ECHO, P_ETIME, P_FEEDBACK, P_REVERB}, {"Echo", "Echo time", "Feedback", "Reverb"}},
    {"Echo", {P_EBLUR, P_ETONE, P_EWIDTH, P_SIZE}, {"Blur", "Tone", "Width", "Size"}},
    {"Atmosphere", {P_NGRAIN, P_NWIDTH, P_NDRIFT, P_NROOM}, {"Density", "Width", "Drift", "Air"}},
    {"Atmos sound", {P_NCOL, P_NTUNE, P_NPLATE, P_NECHO}, {"Colour", "Ring", "Reverb", "Echo"}},
    {"Atmos move", {P_MW4, P_MT4, P_MR4, P_MI4}, {"Width", "Time", "Rate", "Intro"}},
    {"Input", {AK_IN, AK_INDRY, AK_NONE, AK_NONE}, {"Level", "Dry", "", ""}},
    {"Setup", {P_TUNE, P_MIDI, AK_NONE, AK_NONE}, {"Tune", "MIDI out", "", ""}},
};
/* a group: its first page and how many; its caption; encoder A (its voice) and encoder B (its level) */
static const struct {
    uint8_t at, n;
    const char *cap;
    uint16_t a, b;
    const char *an, *bn;
    uint32_t rgb;
} AI_GRP[6] = {
    {0, 5, "PIECE", AK_NONE, AK_ENERGY, "Piece", "Energy", 0x1EA462},
    {5, 3, "DRONE", P_CVOICE, P_CHORD, "Voice", "Level", 0x9B6BFF},
    {8, 4, "SEQ", P_SVOICE, P_SEQ, "Voice", "Level", 0xFF5FA2},
    {12, 4, "LEAD", P_LVOICE, P_LEAD, "Voice", "Level", 0xF2C14E},
    {16, 3, "SEQ 2", P_S2VOICE, P_SEQ2, "Voice", "Level", 0x3FD0E0},
    {19, 7, "SPACE", P_NCHAR, P_CRACKLE, "Atmosphere", "Atmos level", 0x9AA0A6},
};
_Static_assert(sizeof AI_PAGE / sizeof AI_PAGE[0] == 26, "the groups' pages: AI_GRP");

/* (1.7) a layer's Patch: four more pages after its own while its voice is Patch (DRONE, SEQ, LEAD, SEQ 2: layers 0-3).
 * Attack is the Sequences' alone */
#define AI_PTPAGES(l, att)                                                                                             \
    {{"Patch A", {AI_PK(l, 0), AI_PK(l, 1), AI_PK(l, 8), AI_PK(l, 9)}, {"Shape A", "Width", "Sub", "Noise"}},          \
     {"Patch B", {AI_PK(l, 2), AI_PK(l, 3), AI_PK(l, 4), AI_PK(l, 5)}, {"Shape B", "Semitones", "Cents", "Level B"}},  \
     {"Patch filter", {AI_PK(l, 10), AI_PK(l, 11), AI_PK(l, 12), AI_PK(l, 13)}, {"Offset", "Reso", "Env", "Key"}},     \
     {"Patch FM", {AI_PK(l, 6), AI_PK(l, 7), (att) ? AI_PK(l, 14) : AK_NONE, AI_PK(l, 15)},                            \
      {"FM", "FM env", (att) ? "Attack" : "", "Gain"}}}
static const ai_page AI_PTPAGE[4][4] = {AI_PTPAGES(0, 0), AI_PTPAGES(1, 1), AI_PTPAGES(2, 0), AI_PTPAGES(3, 1)};

static int ai_patched(int g)                     /* 1: group g's voice is Patch (each family's last) */
{
    return g >= 1 && g <= 4 && ai_par[AI_GRP[g].a] == en_param_info(AI_GRP[g].a)->hi;
}

static int ai_npages(int g) { return AI_GRP[g].n + (ai_patched(g) ? 4 : 0); }

static const ai_page *ai_page_now(void)
{
    const int g = ai_grp;
    if (ai_pg[g] >= ai_npages(g))                /* (the voice left Patch on one of its pages: the group's first) */
        ai_pg[g] = 0;
    return ai_pg[g] < AI_GRP[g].n ? &AI_PAGE[AI_GRP[g].at + ai_pg[g]] : &AI_PTPAGE[g - 1][ai_pg[g] - AI_GRP[g].n];
}

static void ai_param(int id, float v);
static int ai_kget(int k)
{
    if (AI_ISPK(k))
        return ai_pt_val((k - AK_PATCH) / EN_PATCH_N, (k - AK_PATCH) % EN_PATCH_N);
    if (k < P_NPARAMS)
        return ai_par[k];
    if (k >= AK_FILTER && k <= AK_ENERGY)
        return ai_mac[k - AK_FILTER];
    if (k == AK_CHORUS)
        return ai_chorus;
    if (k == AK_IN)
        return (int)(ai_in_lvl * 100.0f + 0.5f);
    if (k == AK_INDRY)
        return (int)(ai_in_dry * 100.0f + 0.5f);
    if (k == AK_MODE) {
        int i;
        for (i = 0; i < EN_NMODES && AI_MODE_ORDER[i] != ai_par[P_MODE]; i++)
            ;
        return i < EN_NMODES ? i : 0;
    }
    return 0;
}

static void ai_krange(int k, int *lo, int *hi)
{
    *lo = 0, *hi = 100;
    if (AI_ISPK(k))
        *lo = ai_ptlo[(k - AK_PATCH) % EN_PATCH_N], *hi = ai_pthi[(k - AK_PATCH) % EN_PATCH_N];
    else if (k < P_NPARAMS)
        *lo = en_param_info(k)->lo, *hi = en_param_info(k)->hi;
    else if (k <= AK_ENERGY)
        *lo = -50, *hi = 50;
    else if (k == AK_MODE)
        *hi = EN_NMODES - 1;
}

static void ai_tell(int k);

static void ai_kset(int k, int v)
{
    const int k0 = k;
    int lo, hi;
    if (k == AK_NONE)
        return;
    ai_krange(k, &lo, &hi);
    v = v < lo ? lo : v > hi ? hi : v;
    if (v == ai_kget(k))
        return;
    if (AI_ISPK(k)) {                            /* (1.7) a Patch byte: the audio's, and the piece's edits */
        const int l = (k - AK_PATCH) / EN_PATCH_N, b = (k - AK_PATCH) % EN_PATCH_N;
        ai_pt[l][b] = (uint8_t)v;
        ai_post(AI_PATCH, l << 8 | b, v);
        ai_dirty = 1;
        ai_dirty_at = ai_frames;
        return;
    }
    if (k < P_NPARAMS || k == AK_MODE) {
        if (k == AK_MODE) {                      /* (ui.c's set_mode: the mode and its scale) */
            k = P_MODE;
            v = AI_MODE_ORDER[v];
            ai_post(AI_POOL, 0, EN_MODE_POOL[v]);
        }
        ai_par[k] = (int16_t)v;
        ai_post(AI_SET, k, v);
        if (ai_global(k))
            ai_sdirty = 1;
        else
            ai_dirty = 1;
        ai_dirty_at = ai_frames;
    } else if (k <= AK_ENERGY) {
        ai_mac[k - AK_FILTER] = v;
        ai_post(AI_MACRO, k - AK_FILTER, v);
    } else if (k == AK_CHORUS) {
        ai_chorus = v;
        ai_post(AI_CHORUS, 0, v);
    } else {                                     /* (the inputs' two: the host's parameters, so a DAW's too) */
        const int id = k == AK_IN ? AP_INPUT : AP_INDRY;
        vibe_param_set(id, (float)v * 0.01f);
        ai_param(id, (float)v * 0.01f);
    }
    ai_tell(k0);
}

static void ai_ktext(int k, char *b)             /* (ui.c's knob_text) */
{
    const int v = ai_kget(k);
    *b = 0;
    if (AI_ISPK(k)) {                            /* (1.7) a Patch byte: its shape's name, its units (amb.h's) */
        static const char *const SHAPE[4] = {"Saw", "Pulse", "Sine", "Organ"};
        const int byte = (k - AK_PATCH) % EN_PATCH_N, a = v < 0 ? -v : v;
        if (byte == 0 || byte == 2) {
            ai_cat(b, SHAPE[v & 3]);
            return;
        }
        if (ai_pt_signed(byte) && v)
            *b++ = v < 0 ? '-' : '+';
        if (byte == 15) {                        /* (half dB) */
            vg_itoa(a / 2, b);
            while (*b)
                b++;
            ai_cat(b, a & 1 ? ".5 dB" : " dB");
        } else {
            vg_itoa(a, b);
            while (*b)
                b++;
            if (byte == 3 || byte == 10)
                ai_cat(b, " st");
            else if (byte == 4)
                ai_cat(b, " ct");
        }
        return;
    }
    if (k < P_NPARAMS)
        en_param_text(k, v, b);
    else if (k == AK_FILTER) {                   /* Off in the middle; Shut (the low-pass) down, Open up, 0..100 */
        if (!v)
            ai_cat(b, "Off");
        else
            vg_itoa((v < 0 ? -v : v) * 2, ai_cat(b, v < 0 ? "Shut " : "Open "));
    } else if (k <= AK_ENERGY) {                 /* 0: the piece as it is; more or less of it, -100..+100 */
        if (v)
            *b++ = v < 0 ? '-' : '+';
        vg_itoa((v < 0 ? -v : v) * 2, b);
    } else if (k == AK_CHORUS && !v)
        ai_cat(b, "Off");
    else if (k == AK_MODE)
        ai_cat(b, EN_MODE_NAME[ai_par[P_MODE] % EN_NMODES]);
    else if (k < AK_NONE)
        vg_itoa(v, b);
}

/* the DAW's parameters: the four of the list above, then these knobs (their ids for ever: a song's automation hangs
 * on them). A knob turned tells the host; the host's value turns the knob */
static const struct {
    const char *id, *name;
    uint16_t k;
} AI_AUTO[] = {
    {"filter", "Filter", AK_FILTER}, {"wet", "Wet", AK_WET}, {"energy", "Energy", AK_ENERGY},
    {"chorus", "Chorus", AK_CHORUS}, {"evolve", "Evolve", P_EVOLVE}, {"motion", "Motion", P_MOTION},
    {"drone", "Drone level", P_CHORD}, {"seq", "Sequence level", P_SEQ}, {"lead", "Lead level", P_LEAD},
    {"seq2", "Sequence 2 level", P_SEQ2}, {"atmos", "Atmosphere level", P_CRACKLE}, {"echo", "Echo", P_ECHO},
    {"feedback", "Echo feedback", P_FEEDBACK}, {"reverb", "Reverb", P_REVERB},
    {"density", "Sequence density", P_DENSITY}, {"phrases", "Lead phrases", P_LDENS}, {"tempo", "Tempo", P_TEMPO},
    {"root", "Root", P_ROOT}, {"mode", "Mode", AK_MODE}, {"transpose", "Transpose", P_TRANS},
};
#define AI_NAUTO ((int)(sizeof AI_AUTO / sizeof AI_AUTO[0]))
#define AP_OWN (AP_N + AI_NAUTO)                 /* (1.3) the piece's own Sequence notes: appended, the ids before it as
                                                  * they were */
#define AP_BANK (AP_OWN + 1)                     /* (1.7) the bank: AISLING's eight or the pack's. Piece stays 1..8 within
                                                  * it, so a 1.3 song's automation still means what it did */
static const char *const ai_own_ch[4] = {"All", "No Sequence", "No Sequence 2", "No Sequences"};
static const char *ai_bank_ch[2];
static vibe_param AI_PARAMS[AP_BANK + 1];
static const char *ai_mode_ch[EN_NMODES];
static int ai_from_host;

static void ai_tell(int k)
{
    int i;
    if (ai_from_host)
        return;
    for (i = 0; i < AI_NAUTO; i++)
        if (AI_AUTO[i].k == k)
            vibe_param_set(AP_N + i, (float)ai_kget(k));
}

static void ai_tell_piece(void)                  /* (the host: the piece, in its bank, and the bank) */
{
    vibe_param_set(AP_PIECE, (float)(ai_piece % EN_NPIECES));
    vibe_param_set(AP_BANK, (float)(ai_piece / EN_NPIECES));
}

static void ai_tell_all(void)                    /* (a piece chosen: every knob is another) */
{
    int i;
    for (i = 0; i < AI_NAUTO; i++)
        vibe_param_set(AP_N + i, (float)ai_kget(AI_AUTO[i].k));
}

static void ai_params_init(void)                 /* (their defaults: the first piece as written) */
{
    static int16_t rec[P_NPARAMS];
    uint16_t pool;
    int i, m;
    en_piece(0, rec, &pool);
    memcpy(AI_PARAMS, AI_PARAMS0, sizeof AI_PARAMS0);
    for (i = 0; i < EN_NMODES; i++)
        ai_mode_ch[i] = EN_MODE_NAME[AI_MODE_ORDER[i]];
    for (i = 0; i < AI_NAUTO; i++) {
        vibe_param *p = &AI_PARAMS[AP_N + i];
        const int k = AI_AUTO[i].k;
        int lo, hi, d = 0;
        ai_krange(k, &lo, &hi);
        if (k < P_NPARAMS)
            d = rec[k];
        else if (k == AK_MODE)
            for (m = 0; m < EN_NMODES; m++)
                if (AI_MODE_ORDER[m] == rec[P_MODE])
                    d = m;
        p->id = AI_AUTO[i].id;
        p->name = AI_AUTO[i].name;
        p->min = (float)lo;
        p->max = (float)hi;
        p->def = (float)(d < lo ? lo : d > hi ? hi : d);
        p->unit = "";
        p->steps = k == AK_MODE ? EN_NMODES : 0;
        p->choices = k == AK_MODE ? ai_mode_ch : 0;
    }
    {
        vibe_param *p = &AI_PARAMS[AP_OWN];
        p->id = "own";
        p->name = "Own notes";
        p->min = 0.0f;
        p->max = 3.0f;
        p->def = 0.0f;
        p->unit = "";
        p->steps = 4;
        p->choices = ai_own_ch;
    }
    {
        vibe_param *p = &AI_PARAMS[AP_BANK];
        ai_bank_ch[0] = "AISLING";
        ai_bank_ch[1] = ai_pack_n ? pk_name(ai_pack) : "No pack";
        p->id = "bank";
        p->name = "Bank";
        p->min = 0.0f;
        p->max = 1.0f;
        p->def = 0.0f;
        p->unit = "";
        p->steps = 2;
        p->choices = ai_bank_ch;
    }
    vibe_params(AI_PARAMS, AP_BANK + 1);
}

static void ai_say(const char *a, const char *b)
{
    char *q = ai_cat(ai_said, a);
    q = ai_cat(q, "  ");
    ai_cat(q, b);
    ai_say_until = ai_frames + (uint32_t)(1.5f * ai_sr);
}

static void ai_enc(int id, float turn)
{
    char t[16];
    int steps, k;
    if (id < VE_1 || id > VE_B)
        return;
    ai_acc[id] += turn;
    steps = (int)ai_acc[id];
    ai_acc[id] -= (float)steps;
    if (!steps)
        return;
    if (id <= VE_4) {
        ai_kset(ai_page_now()->k[id], ai_kget(ai_page_now()->k[id]) + steps);
        return;
    }
    k = id == VE_A ? AI_GRP[ai_grp].a : AI_GRP[ai_grp].b;
    if (k == AK_NONE) {                          /* (PIECE's A: the piece) */
        ai_set_piece(ai_ring(ai_piece, steps));
        ai_tell_piece();
        ai_say("Piece", ai_name(ai_piece));
        return;
    }
    ai_kset(k, ai_kget(k) + steps);
    ai_ktext(k, t);
    ai_say(id == VE_A ? AI_GRP[ai_grp].an : AI_GRP[ai_grp].bn, t);
}

static void ai_button(int b, int down)
{
    if (!down)
        return;
    switch (b) {
    case VB_PLAY: ai_post(AI_PLAY, 0, !en_playing); break;
    case VB_STOP: ai_post(AI_PLAY, 0, 0); break;
    case VB_REC: ai_post(AI_FREEZE, 0, !en_frozen); break;   /* (the FM-1's REC tapped: the dub held) */
    case VB_LEFT:
    case VB_RIGHT:
        ai_set_piece(ai_ring(ai_piece, b == VB_RIGHT ? 1 : -1));
        ai_tell_piece();
        break;
    case VB_K1:                                  /* the inputs: asked for (a browser asks its user), then on and off */
        if (!ai_in_seen) {
            ai_in_want = 1;
            vibe_request(VIBE_REQ_AUDIO_INPUT);
        } else
            ai_in_want = !ai_in_want;
        break;
    case VB_F1:
    case VB_F2:
    case VB_F3:
    case VB_F4:
    case VB_F5:
    case VB_F6:                                  /* a group; pressed again, its next page */
        if (ai_help)
            ai_help = 0;
        else if (b - VB_F1 == ai_grp)            /* (1.7: a Patch layer's four more too) */
            ai_pg[ai_grp] = ai_pg[ai_grp] + 1 < ai_npages(ai_grp) ? ai_pg[ai_grp] + 1 : 0;
        ai_grp = b - VB_F1;
        ai_sdirty = 1;
        ai_dirty_at = ai_frames;
        break;
    case VB_K2:                                  /* twice: the piece as it was written, its files gone */
        if (ai_frames < ai_reset_until) {
            char nm[16];
            if (ai_edited[ai_piece])
                vibe_store_delete(ai_pname(nm, ai_piece));
            if (ai_pedited[ai_piece])            /* (1.7: its patches too) */
                vibe_store_delete(ai_tname(nm, ai_piece));
            ai_dirty = 0;
            ai_reset_until = 0;
            ai_piece_go(ai_piece, 0);
            ai_say("As written:", ai_name(ai_piece));
        } else {
            ai_reset_until = ai_frames + (uint32_t)(1.5f * ai_sr);
            ai_say("K2 again:", "the piece as written");
        }
        break;
    case VB_K5:                                  /* the display: the landscape, the panel. MENU too, where a */
    case VB_MENU:                                /* device has the key (the Playground's has not) */
        ai_help = 0;
        ai_land = !ai_land;
        ai_sdirty = 1;
        ai_dirty_at = ai_frames;
        break;
    case VB_K3:
        ai_lpal = (uint8_t)((ai_lpal + 1) % 4);
        ai_say("Colours:", land_next_palette());
        ai_sdirty = 1;
        ai_dirty_at = ai_frames;
        break;
    case VB_K4:
        ai_lgnd = (uint8_t)((ai_lgnd + 1) % 3);
        ai_say("Ground:", land_next_ground());
        ai_sdirty = 1;
        ai_dirty_at = ai_frames;
        break;
    case VB_K6: ai_pk_open(!ai_pko); break;      /* (1.7) the Packs list, open and shut */
    case VB_HOME: ai_help = !ai_help; break;
    case VB_RETURN: ai_help = 0; break;
    }
}

static void ai_param(int id, float v)
{
    if (id == AP_VOLUME) {
        v = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
        ai_gain = (uint32_t)(v * 4096.0f + 0.5f);
    } else if (id == AP_PIECE || id == AP_BANK) {   /* (1.7: the piece within its bank, and the bank) */
        int i = (int)(v + 0.5f), bank = ai_piece / EN_NPIECES, in = ai_piece % EN_NPIECES;
        if (id == AP_PIECE)
            in = i < 0 ? 0 : i >= EN_NPIECES ? EN_NPIECES - 1 : i;
        else if (i == 0 || ai_pack_n)            /* (no pack: the second bank is not there) */
            bank = i > 0;
        i = bank * EN_NPIECES + in;
        if (i != ai_piece)
            ai_set_piece(i);
    } else if (id == AP_INPUT)
        ai_in_lvl = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
    else if (id == AP_INDRY)
        ai_in_dry = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
    else if (id == AP_OWN) {                     /* (bit 0 the Sequence's own notes held back, bit 1 Sequence 2's) */
        const int i = (int)(v + 0.5f);
        ai_post(AI_HAND, 0, i < 0 ? 0 : i > 3 ? 3 : i);
    } else if (id >= AP_N && id < AP_N + AI_NAUTO) {   /* (the host's value: the knob, and nothing said back) */
        ai_from_host = 1;
        ai_kset(AI_AUTO[id - AP_N].k, (int)(v + (v < 0.0f ? -0.5f : 0.5f)));
        ai_from_host = 0;
    }
}

/* -------------------------------------------------------------------------------------------- the Packs list --- */
/* (1.7) K6: a sound pack of one's own, from a media folder the host gives (the VIBE's card or a USB stick; in the
 * browser a folder picked or dropped on the page; in the plugin the folder its settings name). First Saints & Sinners,
 * as built in; then the sources, and in them their folders and their .aispack files. A pack chosen is read whole into
 * ai_pkin and checked (pk_check), then kept as the store's "pack" and played from its first piece. The pack's edits
 * (pack-N, pack-patch-N) were made in the last pack's places: they go with it. The host's media is asked for nothing
 * until K6 is first pressed; from then on the list runs from the events (READY too: the plugin, its window shut, does
 * not draw) and the draw, never the audio */
#define AI_PKL 48                                /* the entries a page of the list holds */
#define AI_PKROOM 320u                           /* the ring's room a pack and its first piece need */
typedef struct {
    char kind;                                   /* 's' a source, 'd' a folder, 'f' a pack file */
    char flags[6];                               /* (a source's: 'u' a USB stick, 'n' the network) */
    uint32_t bytes;
    char name[256];                              /* (a source: its key) */
    char label[48];                              /* (a source's name for people) */
} ai_pkent;
static ai_pkent ai_pke[AI_PKL];
static int ai_pkn, ai_pkmore;                    /* the entries; another page after them */
static int ai_pkscan;                            /* the folder's lines read so far (vibe_media_list's skip) */
static int ai_pksel, ai_pktop;
static int ai_pkasked;                           /* K6 pressed: the host's media asked for */
static int ai_pkmedia;                           /* the host has media (vibe_media_sources is not -1) */
static int ai_pkadd;                             /* "+ Add a folder" offered (vibe_media_add(0)) */
static int ai_pksrc_want, ai_pklist_want;
static char ai_pkcur[VIBE_MEDIA_PATH];           /* the folder shown ("": the sources) */
static char ai_pksrcl[48];                       /* its source's label, for the path line */
static char ai_pkpath[VIBE_MEDIA_PATH];          /* the pack being read */
static char ai_pkmsg[64];
enum { AI_PK_IDLE, AI_PK_READ, AI_PK_TAKE };
static int ai_pkst, ai_pkoff, ai_pkbuilt;        /* reading, or read and waiting for the ring's room; the bytes so far;
                                                  * the one built in */
static int ai_pkbusy;                            /* ai_pkin is the audio's until the ring has passed ai_pkat */
static uint32_t ai_pkat;

static int ai_slen(const char *s)
{
    int n = 0;
    while (s[n])
        n++;
    return n;
}

static void ai_pk_say(const char *m)             /* the list's line, and the log's (the tests read "packs: ...") */
{
    char b[96];
    int n = ai_slen(m);
    n = n < (int)sizeof ai_pkmsg - 1 ? n : (int)sizeof ai_pkmsg - 1;
    memcpy(ai_pkmsg, m, (size_t)n);
    ai_pkmsg[n] = 0;
    ai_cat(ai_cat(b, "packs: "), ai_pkmsg);
    vibe_log(b);
}

static void ai_pk_reset(void)                    /* (vibe_on_init) */
{
    ai_pko = ai_pkasked = ai_pkmedia = ai_pkadd = 0;
    ai_pkn = ai_pkmore = ai_pkscan = ai_pksel = ai_pktop = 0;
    ai_pksrc_want = ai_pklist_want = 0;
    ai_pkcur[0] = ai_pkmsg[0] = ai_pksrcl[0] = 0;
    ai_pkst = AI_PK_IDLE;
    ai_pkbusy = 0;
}

static int ai_pk_rows(void) { return ai_pkcur[0] ? ai_pkn + ai_pkmore : 1 + ai_pkn + ai_pkadd; }

static int ai_pk_fields(char *l, char **f)       /* a line's three tab-separated fields, in place */
{
    int k = 0;
    f[0] = l;
    for (; *l; l++)
        if (*l == '\t' && k < 2) {
            *l = 0;
            f[++k] = l + 1;
        }
    return k == 2;
}

static int ai_pk_named(const char *nm, int n)    /* 1: a name ending in .aispack, in any case */
{
    static const char x[] = ".aispack";
    int k;
    if (n <= 8)
        return 0;
    for (k = 0; k < 8; k++) {
        char c = nm[n - 8 + k];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c + 32);
        if (c != x[k])
            return 0;
    }
    return 1;
}

static void ai_pk_into(const char *path)         /* the list: that folder's */
{
    ai_cat(ai_pkcur, path);
    ai_pklist_want = 1;
    ai_pkn = ai_pkmore = ai_pkscan = ai_pksel = ai_pktop = 0;
}

static void ai_pk_up(void)                       /* a folder up; from a source's own, the sources */
{
    int n = ai_slen(ai_pkcur);
    while (n > 0 && ai_pkcur[n - 1] != '/')
        n--;
    ai_pkcur[n > 0 ? n - 1 : 0] = 0;
    ai_pklist_want = n > 0;
    ai_pksrc_want = n == 0;
    ai_pkn = ai_pkmore = ai_pkscan = ai_pksel = ai_pktop = 0;
}

static int ai_pk_sources(void)
{
    static char b[2048];
    char *p, *f[3];
    const int r = vibe_media_sources(b, (int)sizeof b - 1);
    ai_pksrc_want = 0;
    ai_pkn = 0;
    ai_pkmedia = r >= 0;
    ai_pkadd = r >= 0 && vibe_media_add(0) == 1;
    if (r < 0)
        return 1;
    b[r] = 0;
    for (p = b; *p && ai_pkn < AI_PKL;) {
        char *nl = p;
        while (*nl && *nl != '\n')
            nl++;
        if (!*nl)
            break;
        *nl = 0;
        if (ai_pk_fields(p, f) && f[0][0] && ai_slen(f[0]) < (int)sizeof ai_pke[0].name) {
            ai_pkent *e = &ai_pke[ai_pkn++];
            int k;
            e->kind = 's';
            e->bytes = 0;
            ai_cat(e->name, f[0]);
            for (k = 0; k < (int)sizeof e->flags - 1 && f[1][k]; k++)
                e->flags[k] = f[1][k];
            e->flags[k] = 0;
            for (k = 0; k < (int)sizeof e->label - 1 && f[2][k]; k++)
                e->label[k] = f[2][k];
            while (k > 0 && (e->label[k] & 0xC0) == 0x80)   /* (not in the middle of a character) */
                k--;
            e->label[k] = 0;
        }
        p = nl + 1;
    }
    return 1;
}

static uint32_t ai_pk_num(const char *s)
{
    uint32_t v = 0;
    for (; *s >= '0' && *s <= '9'; s++)
        if (v < 100000000u)                      /* (past that, too big for a pack all the same) */
            v = v * 10u + (uint32_t)(*s - '0');
    return v;
}

static int ai_pk_list(void)                      /* 0: the host has not got it yet */
{
    static char b[4096];
    char *p, *f[3];
    int calls;
    const int cl = ai_slen(ai_pkcur);
    for (calls = 0; calls < 8; calls++) {
        const int r = vibe_media_list(ai_pkcur, ai_pkscan, b, (int)sizeof b - 1);
        int got = 0;
        if (r == VIBE_MEDIA_PENDING)
            return calls > 0;
        if (r < 0) {
            ai_pk_say("That folder is gone");
            ai_pk_up();
            return 1;
        }
        if (r == 0) {                            /* (the folder's end) */
            ai_pklist_want = 0;
            return 1;
        }
        b[r] = 0;
        for (p = b; *p;) {
            char *nl = p;
            while (*nl && *nl != '\n')
                nl++;
            if (!*nl)
                break;                           /* (not whole: asked for again from here) */
            *nl = 0;
            if (ai_pk_fields(p, f)) {
                const int n = ai_slen(f[2]), dir = f[0][0] == 'd';
                if ((dir || (f[0][0] == 'f' && ai_pk_named(f[2], n))) && n < (int)sizeof ai_pke[0].name
                    && cl + 1 + n < VIBE_MEDIA_PATH) {
                    ai_pkent *e;
                    if (ai_pkn == AI_PKL) {      /* (the next page's first: it starts here) */
                        ai_pkmore = 1;
                        ai_pklist_want = 0;
                        return 1;
                    }
                    e = &ai_pke[ai_pkn++];
                    e->kind = dir ? 'd' : 'f';
                    e->flags[0] = e->label[0] = 0;
                    e->bytes = ai_pk_num(f[1]);
                    ai_cat(e->name, f[2]);
                }
            }
            ai_pkscan++;
            got++;
            p = nl + 1;
        }
        if (!got) {                              /* (a line longer than b: there is no more to show) */
            ai_pklist_want = 0;
            return 1;
        }
    }
    return 1;
}

static int ai_pk_checked(void)                   /* ai_pkin read whole: taken, or why not */
{
    static const char *const why[4] = {"", "That isn't an AISLING sound pack", "That pack needs a newer AISLING",
                                       "That pack is damaged"};
    const int c = pk_check(ai_pkin, ai_pkoff);
    ai_pkst = AI_PK_IDLE;
    if (c)
        ai_pk_say(why[c < 4 ? c : 3]);
    else if (ai_pkoff == ai_pack_n && !memcmp(ai_pkin, ai_pack, (size_t)ai_pkoff))
        ai_pk_say("Already playing");
    else
        ai_pkst = AI_PK_TAKE;
    return 1;
}

static int ai_pk_read(void)                      /* (a pack is at most PK_MAX: one byte more is too big) */
{
    int k;
    if (ai_pkbuilt) {
        memcpy(ai_pkin, AI_PACK_SS, AI_PACK_SS_N);
        ai_pkoff = AI_PACK_SS_N;
        return ai_pk_checked();
    }
    for (k = 0; k < 8; k++) {
        const int want = PK_MAX + 1 - ai_pkoff;
        const int r = vibe_media_read(ai_pkpath, (uint64_t)ai_pkoff, ai_pkin + ai_pkoff, want);
        if (r == VIBE_MEDIA_PENDING)
            return k > 0;
        if (r < 0 || r > want) {
            ai_pkst = AI_PK_IDLE;
            ai_pk_say("That file is gone");
            return 1;
        }
        if (r == 0)
            return ai_pk_checked();
        ai_pkoff += r;
        if (ai_pkoff > PK_MAX) {
            ai_pkst = AI_PK_IDLE;
            ai_pk_say("Too big to be a sound pack");
            return 1;
        }
    }
    return 1;
}

static int ai_pk_take(void)                      /* the pack checked: kept, then played (0: the ring has no room yet) */
{
    char nm[16], b[48];
    int i;
    if (AI_QN - (ai_qw - ai_qr) < AI_PKROOM)     /* (the sound is not running: it waits for it) */
        return 0;
    ai_store();                                  /* (the piece's edits, against the pack they were made in) */
    if (ai_pkbuilt)
        vibe_store_delete("pack");               /* (the one built in: no file. -1 is none there already) */
    else if (vibe_store_write("pack", ai_pkin, ai_pkoff)) {
        ai_pkst = AI_PK_IDLE;
        ai_pk_say("Couldn't keep that pack: nothing changed");
        return 1;
    }
    for (i = EN_NPIECES; i < 2 * EN_NPIECES; i++) {   /* (the last pack's places' edits, kept or not) */
        vibe_store_delete(ai_pname(nm, i));
        vibe_store_delete(ai_tname(nm, i));
        ai_edited[i] = ai_pedited[i] = 0;
    }
    memcpy(ai_pack, ai_pkin, (size_t)ai_pkoff);
    ai_pack_n = ai_pkoff;
    ai_pkat = ai_qw;                             /* (the audio's copy: before the piece) */
    ai_post(AI_PACK, 0, ai_pkoff);
    ai_pkbusy = 1;
    ai_piece_go(ai_ring(EN_NPIECES - 1, 1), 0);  /* (the pack's first piece) */
    ai_sdirty = 1;
    ai_store();                                  /* (the piece and the bank, now: they go with the pack) */
    ai_tell_piece();
    ai_pkst = AI_PK_IDLE;
    ai_pko = 0;
    ai_pkmsg[0] = 0;
    ai_say("Pack:", pk_name(ai_pack));
    ai_cat(ai_cat(b, "packs: playing "), pk_name(ai_pack));
    vibe_log(b);
    return 1;
}

static int ai_pk_step(void)                      /* 1: something done (there may be more) */
{
    int did = 0;
    if (ai_pkbusy) {
        const uint32_t r = ai_qr;
        VIBE_ACQUIRE();
        if ((int32_t)(r - ai_pkat) > 0)
            ai_pkbusy = 0;
    }
    if (ai_pksrc_want)
        did |= ai_pk_sources();
    if (ai_pklist_want && ai_pkcur[0])
        did |= ai_pk_list();
    if (ai_pkst == AI_PK_READ && !ai_pkbusy)
        did |= ai_pk_read();
    if (ai_pkst == AI_PK_TAKE)
        did |= ai_pk_take();
    return did;
}

static void ai_pk_work(void)                     /* (as the SDK's media example: until the host says "not yet") */
{
    int k;
    if (!ai_pkasked)
        return;
    for (k = 0; k < 8 && ai_pk_step(); k++) {
    }
}

static void ai_pk_choose(void)                   /* ENTER: the row chosen */
{
    const int s = ai_pksel;
    char p[VIBE_MEDIA_PATH];
    if (ai_pkst != AI_PK_IDLE)
        return;                                  /* (one at a time) */
    ai_pkmsg[0] = 0;
    if (!ai_pkcur[0]) {                          /* the sources */
        if (s == 0) {
            ai_pkbuilt = 1;
            ai_pkst = AI_PK_READ;
        } else if (s <= ai_pkn) {
            ai_cat(ai_pksrcl, ai_pke[s - 1].label);
            ai_pk_into(ai_pke[s - 1].name);
        }
        else if (ai_pkadd)
            ai_pk_say(vibe_media_add(1) == 1 ? "Pick a folder: it comes into the list" : "No folder can be added here");
        return;
    }
    if (s >= ai_pkn) {                           /* More */
        if (ai_pkmore) {
            ai_pkn = ai_pkmore = ai_pksel = ai_pktop = 0;
            ai_pklist_want = 1;
        }
        return;
    }
    ai_cat(ai_cat(ai_cat(p, ai_pkcur), "/"), ai_pke[s].name);   /* (its length was seen to fit) */
    if (ai_pke[s].kind == 'd') {
        ai_pkcur[0] = 0;
        ai_pk_into(p);
    } else if (ai_pke[s].bytes > PK_MAX)
        ai_pk_say("Too big to be a sound pack");
    else {
        ai_cat(ai_pkpath, p);
        ai_pkbuilt = ai_pkoff = 0;
        ai_pkst = AI_PK_READ;
    }
}

static void ai_pk_open(int on)
{
    ai_pko = on;
    if (!on) {                                   /* (shut before a pack chosen was read and kept: it is not taken.
                                                  * Once handed to the audio, ai_pkst is IDLE already) */
        if (ai_pkst != AI_PK_IDLE)
            vibe_log("packs: shut before it was read: nothing changed");
        ai_pkst = AI_PK_IDLE;
        return;
    }
    ai_help = 0;
    ai_pkasked = 1;                              /* (the first media call: K6's, never at boot) */
    ai_pkmsg[0] = 0;
    if (ai_pkcur[0]) {                           /* (where it was left, afresh) */
        ai_pklist_want = 1;
        ai_pkn = ai_pkmore = ai_pkscan = 0;
    } else
        ai_pksrc_want = 1;
    ai_pk_work();
}

static int ai_pk_event(const vibe_event *e)      /* 1: the list's own (DATA, ENTER or its push, RETURN) */
{
    if (e->type == VIBE_EV_ENCODER && e->id == VE_DATA) {
        const int n = ai_pk_rows();
        ai_pksel += e->value > 0.0f ? 1 : e->value < 0.0f ? -1 : 0;
        ai_pksel = ai_pksel >= n ? n - 1 : ai_pksel;
        ai_pksel = ai_pksel < 0 ? 0 : ai_pksel;
        return 1;
    }
    if (e->type == VIBE_EV_BUTTON && (e->id == VB_ENTER || e->id == VB_DATA_PUSH || e->id == VB_RETURN)) {
        if (!e->down)
            return 1;
        if (ai_help)
            ai_help = 0;
        else if (e->id != VB_RETURN)
            ai_pk_choose();
        else if (ai_pkcur[0])
            ai_pk_up();
        else
            ai_pk_open(0);
        return 1;
    }
    return 0;
}

void vibe_on_event(const vibe_event *e)
{
    int id;
    if (e->type == VIBE_EV_MEDIA) {              /* (1.7) the Packs list's: a source came or went; what it waited for */
        if (e->id == VIBE_MEDIA_EV_SOURCES && ai_pkasked) {
            if (ai_pkcur[0]) {
                ai_pklist_want = 1;
                ai_pkn = ai_pkmore = ai_pkscan = 0;
            } else
                ai_pksrc_want = 1;
        }
        ai_pk_work();
        return;
    }
    ai_pk_work();                                /* (what waits: the host's answer, the ring's room) */
    if (ai_pko && ai_pk_event(e)) {
        ai_pk_work();
        return;
    }
    if (!ai_help && !ai_land && !ai_pko && vf_event(e, &id) != VF_NO)   /* (FOCUS: DATA walks the knobs and F1-F6; theirs come back as events) */
        return;
    switch (e->type) {
    case VIBE_EV_KEY: ai_key(e->id, e->down); break;
    case VIBE_EV_PAD: ai_pad(e->id, e->down); break;
    case VIBE_EV_BUTTON: ai_button(e->id, e->down); break;
    case VIBE_EV_ENCODER: ai_enc(e->id, e->value); break;
    case VIBE_EV_MIDI: ai_midi(e->midi); break;
    case VIBE_EV_PARAM: ai_param(e->id, e->value); break;
    case VIBE_EV_TRANSPORT:                      /* (1.3) a host that gives its tempo as an event and no position: its
                                                  * tempo, in the Tempo's range (0: the piece's own again). With a
                                                  * position (vibe_transport) that leads, as before. Its PLAY is left
                                                  * alone: such a host's MIDI clock starts and stops the piece */
        if (e->id == VIBE_TRANSPORT_TEMPO) {
            const en_param_t *in = en_param_info(P_TEMPO);
            int b = (int)(e->value + 0.5f);
            ai_post(AI_ETEMPO, 0, e->value > 0.0f ? b < in->lo ? in->lo : b > in->hi ? in->hi : b : 0);
        }
        break;
    case VIBE_EV_SAVE:                           /* the host keeps the state now */
        ai_sdirty = 1;
        ai_store();
        break;
    default: break;
    }
}

void vibe_on_init(float sample_rate)
{
    uint16_t pool;
    int i;
    ai_pass = sample_rate > 44099.5f && sample_rate < 44100.5f;
    ai_step = 44100.0 / (double)sample_rate;
    ai_hsr = sample_rate;
    ai_hplay = ai_htempo = 0;
    ai_hhas = 0;
    ai_xstep = (double)sample_rate / 44100.0;
    if (!ai_pass) {
        ai_table(ai_h, ai_dh, sample_rate < 44100.0f ? 0.45 * (double)sample_rate / 44100.0 : 0.45);
        ai_table(ai_g, ai_dg, sample_rate > 44100.0f ? 0.45 * 44100.0 / (double)sample_rate : 0.45);
    }
    memset(ai_xl, 0, sizeof ai_xl);
    memset(ai_xr, 0, sizeof ai_xr);
    memset(ai_il, 0, sizeof ai_il);
    memset(ai_ir, 0, sizeof ai_ir);
    ai_xw = ai_xp = AI_HALF;
    ai_xf = 0.0;
    ai_iw = ai_pass ? AI_RQ : AI_LEAD;
    ai_fw = ai_ip = 0;
    ai_fp = 0.0;
    memset(ai_fl, 0, sizeof ai_fl);
    memset(ai_fr, 0, sizeof ai_fr);
    ai_qw = ai_qr = 0;
    {                                            /* (1.7) the pack: the store's, if it checks; else the one built in */
        const int n = vibe_store_read("pack", ai_pack, (int)sizeof ai_pack);
        ai_pack_n = n > 0 && !pk_check(ai_pack, n) ? n : 0;
        if (!ai_pack_n && !pk_check(AI_PACK_SS, AI_PACK_SS_N)) {
            memcpy(ai_pack, AI_PACK_SS, AI_PACK_SS_N);
            ai_pack_n = AI_PACK_SS_N;
        }
        memcpy(ai_apack, ai_pack, (size_t)ai_pack_n);   /* (the audio's: before it runs, so set here) */
        ai_apack_n = ai_pack_n;
        ai_pk_reset();
    }
    for (i = 0; i < EN_NPIECES; i++)
        ai_piece_ch[i] = en_piece_name(i);
    ai_params_init();
    ai_gain = (uint32_t)(vibe_param_get(AP_VOLUME) * 4096.0f + 0.5f);
    ai_param(AP_INPUT, vibe_param_get(AP_INPUT));
    ai_param(AP_INDRY, vibe_param_get(AP_INDRY));
    vibe_input_link(1);                          /* IN 1 and IN 2: left and right */
    vibe_label(VB_K1, "INPUT");
    vibe_label(VB_K2, "RESET");
    vibe_label(VB_K3, "COLOURS");
    vibe_label(VB_K4, "GROUND");
    vibe_label(VB_K5, "LAND");
    vibe_label(VB_K6, "PACKS");
    vibe_label(VB_MENU, "LAND");
    ai_nw = ai_nr = 0;
    ai_land = 0;
    ai_lpal = ai_lgnd = 0;
    land_init(0x9e3779b9u);
    {
        ai_lfile l;
        if (vibe_store_read("land", &l, (int)sizeof l) == (int)sizeof l && l.magic == AI_MAGIC && l.format == AI_FORMAT
            && l.pal < 4 && l.gnd < 3) {
            ai_land = l.view != 0;
            for (ai_lpal = 0; ai_lpal < l.pal; ai_lpal++)
                land_next_palette();
            for (ai_lgnd = 0; ai_lgnd < l.gnd; ai_lgnd++)
                land_next_ground();
        }
    }
    vibe_stage(ai_stage, AI_SW, AI_SH, 0x101613, 0);   /* (above the device: the panel stays in view) */
    for (i = 0; i < 6; i++)
        vibe_label(VB_F1 + i, AI_GRP[i].cap);
    ai_sr = sample_rate;
    ai_grp = 0;
    ai_dirty = ai_sdirty = 0;
    ai_reset_until = 0;
    memset(ai_edited, 0, sizeof ai_edited);
    memset(ai_pedited, 0, sizeof ai_pedited);
    memset(ai_pg, 0, sizeof ai_pg);
    ai_pt_ranges();                              /* (1.7: before en_init, which sets the plain patches again) */
    memset(ai_mac, 0, sizeof ai_mac);
    ai_chorus = 0;
    ai_say_until = 0;
    /* (host/en_render.c's boot, call for call: the FM-1's sound from the first sample. With files kept: the piece
     * left, its edits, Tune and MIDI out) */
    {
        static int16_t ed[P_NPARAMS];
        ai_sfile st;
        ai_bfile bk;
        pk_piece_t pk;
        const int have = vibe_store_read("state", &st, (int)sizeof st) == (int)sizeof st && st.magic == AI_MAGIC
            && st.format == AI_FORMAT && st.piece < EN_NPIECES && st.grp < 6;
        ai_piece = have ? st.piece : 0;
        if (have && ai_pack_n && vibe_store_read("bank", &bk, (int)sizeof bk) == (int)sizeof bk
            && bk.magic == AI_MAGIC && bk.format == AI_FORMAT && bk.bank == 1)
            ai_piece += EN_NPIECES;
        if (have)
            ai_grp = st.grp;
        en_init();
        ai_recipe(ai_piece, ai_par, &pool);
        if (ai_packed(ai_piece, &pk)) {          /* (en_render's pack boot: the air and the patches, then the rest) */
            pk_air(&pk);
            pk_patch(&pk);
        }
        ai_pt_own(ai_piece, ai_pt);              /* (1.7) its patches, and as edited (en_render's patch=) */
        {
            static uint8_t pe[4][EN_PATCH_N];
            int l;
            if (ai_patch_read(ai_piece, pe) && memcmp(pe, ai_pt, sizeof pe)) {
                memcpy(ai_pt, pe, sizeof pe);
                for (l = 0; l < 4; l++)
                    en_patch(l, ai_pt[l]);
                ai_pedited[ai_piece] = 1;
            }
        }
        if (ai_piece_read(ai_piece, ed))
            for (i = 0; i < P_NPARAMS; i++)
                if (!ai_global(i) && ed[i] != ai_par[i]) {
                    ai_par[i] = ed[i];
                    ai_edited[ai_piece] = 1;
                    if (i == P_MODE)
                        pool = EN_MODE_POOL[ed[i] % EN_NMODES];
                }
        for (i = 0; i < P_NPARAMS; i++)
            if (!ai_global(i))
                en_set(i, ai_par[i]);
        if (have)
            for (i = P_TUNE; i <= P_MIDI; i += P_MIDI - P_TUNE) {
                const en_param_t *in = en_param_info(i);
                const int16_t v = i == P_TUNE ? st.tune : st.midi;
                ai_par[i] = v < in->lo ? in->lo : v > in->hi ? in->hi : v;
                en_set(i, ai_par[i]);
            }
        en_pool(pool);
        en_regrow();
        if (have)
            ai_tell_piece();
        ai_atempo = ai_par[P_TEMPO];
        ai_from_host = 0;
        ai_tell_all();
    }
    en_play(1);
    ai_leds();
}

/* ---------------------------------------------------------------------------------------------- the display --- */
#define AI_GREEN 0x1EA462
#define AI_BG 0x0B110E
#define AI_DIM 0x6E7A74
#define AI_TEXT 0xE8EEEA
static const uint32_t AI_LAYER_RGB[5] = {0x9B6BFF, 0xFF5FA2, 0xF2C14E, 0x3FD0E0, 0x9AA0A6};
static const char *const AI_LAYER_NAME[5] = {"Drone", "Sequence", "Lead", "Seq 2", "Atmos"};

static const char *ai_chord(char *nm)            /* (ui.c's chord_now) the chord's name, "Em7" */
{
    const int slot = en_chord_slot;
    int pcs[EN_NPAD + 1], k;
    if (slot >= 0 && slot < 8 && ai_par[P_CQ0 + slot])
        return en_chord_label(ai_par[P_CR0 + slot], ai_par[P_CQ0 + slot], ai_par[P_CX0 + slot], nm);
    pcs[0] = en_chord_root % 12;
    for (k = 0; k < EN_NPAD; k++)
        pcs[k + 1] = en_chord[k] % 12;
    return en_chord_name(pcs, EN_NPAD + 1, nm);
}

static const char *const AI_HELP[] = {
    "WHITE KEYS", "play the Lead",           /* (the overview's cells hold about 20 characters) */
    "BLACK KEYS", "an effect or a move",
    "PADS", "hold an effect",
    "F1 - F6", "a layer's pages",
    "F again", "its next page",
    "ENCODERS 1-4", "the page's four",
    "ENCODER A", "the layer's voice",
    "ENCODER B", "the layer's level",
    "DATA", "walk the page",
    "< >", "the piece (and pack)",
    "PLAY", "play / rest",
    "STOP", "rest (tails ring on)",
    "REC", "hold the dub",
    "MIDI IN", "Lead notes, clock",
    "K1", "IN 1/2 into the FX",
    "K2 twice", "piece as written",
    "K5, MENU", "the landscape",
    "K3, K4", "its colours, ground",
    "K6", "sound packs",
};

static void ai_trim(char *d, const char *t, int n)   /* (Link's names: up to n characters) */
{
    while (n-- && *t)
        *d++ = *t++;
    *d = 0;
}

static void ai_pk_fit(char *d, const char *t, int n) /* (1.7) a name in up to n bytes, never half a character; cut: "..." */
{
    int k = ai_slen(t);
    if (k <= n) {
        ai_cat(d, t);
        return;
    }
    k = n - 3;
    while (k > 0 && ((unsigned char)t[k] & 0xC0u) == 0x80u)
        k--;
    memcpy(d, t, (size_t)k);
    ai_cat(d + k, "...");
}

static void ai_pk_draw(void)                     /* (1.7) K6's Packs list: what plays, where it is, eight rows */
{
    char s[96], t[16], *q;
    const int rows = ai_pk_rows();
    const int ss = ai_pack_n == AI_PACK_SS_N && !memcmp(ai_pack, AI_PACK_SS, AI_PACK_SS_N);
    int i;
    vg_clear(AI_BG);
    vg_rect(0, 0, 480, 36, AI_GREEN);
    vg_text("PACKS", 12, 10, VG_BOLD, 0x06140C, VG_LEFT);
    q = ai_cat(s, "Playing: ");
    ai_pk_fit(q, pk_name(ai_pack), 24);
    vg_text(s, 468, 9, VG_MED, 0x06140C, VG_RIGHT);
    if (ai_pkcur[0]) {                           /* (its source by label; a long path: its end) */
        char w[VIBE_MEDIA_PATH + 48];
        const char *p = w;
        int n = 0;
        while (ai_pkcur[n] && ai_pkcur[n] != '/')
            n++;
        ai_cat(ai_cat(w, ai_pksrcl[0] ? ai_pksrcl : ""), ai_pksrcl[0] ? ai_pkcur + n : ai_pkcur);
        n = ai_slen(p);
        if (n > 60) {
            p += n - 57;
            while (((unsigned char)*p & 0xC0u) == 0x80u)
                p++;
            ai_cat(ai_cat(s, "..."), p);
        } else
            ai_cat(s, p);
    } else
        ai_cat(s, "Sound packs: built in, and the media folders");
    vg_text(s, 12, 46, VG_MED, AI_TEXT, VG_LEFT);
    if (ai_pksel >= rows)
        ai_pksel = rows > 0 ? rows - 1 : 0;
    if (ai_pksel < ai_pktop)
        ai_pktop = ai_pksel;
    if (ai_pksel >= ai_pktop + 8)
        ai_pktop = ai_pksel - 7;
    for (i = ai_pktop; i < rows && i < ai_pktop + 8; i++) {
        const int y = 74 + (i - ai_pktop) * 22;
        const char *right = "";
        uint32_t rc = AI_DIM;
        int ind = 0;                             /* (a folder's mark) */
        if (i == ai_pksel)
            vg_round(10, y - 2, 460, 21, 4, 0x1C3A2B);
        if (!ai_pkcur[0]) {
            if (i == 0) {
                ai_pk_fit(s, pk_name(AI_PACK_SS), 30);
                ai_cat(s + ai_slen(s), " (built in)");
                if (ss) {
                    right = "PLAYING";
                    rc = AI_GREEN;
                }
            } else if (i <= ai_pkn) {
                const ai_pkent *e = &ai_pke[i - 1];
                ai_pk_fit(s, e->label[0] ? e->label : e->name, 52);
                ind = 1;
                right = e->flags[0] == 'u' || e->flags[1] == 'u' || e->flags[2] == 'u' ? "USB" : "";
            } else
                ai_cat(s, "+ Add a folder");
        } else if (i < ai_pkn) {
            const ai_pkent *e = &ai_pke[i];
            ai_pk_fit(s, e->name, 52);
            ind = e->kind == 'd';
            if (e->kind == 'f') {
                if (e->bytes > PK_MAX)
                    right = "too big";
                else {
                    vg_itoa((int)e->bytes, t);
                    ai_cat(t + ai_slen(t), " B");
                    right = t;
                }
            }
        } else
            ai_cat(s, "More...");
        if (ind)
            vg_text("\xE2\x96\xB6", 18, y, VG_SMALL, AI_GREEN, VG_LEFT);
        vg_text(s, 34, y, VG_SMALL, AI_TEXT, VG_LEFT);
        if (*right)
            vg_text(right, 462, y, VG_SMALL, rc, VG_RIGHT);
    }
    if (!ai_pkcur[0] && !ai_pkn)                 /* (the second row's place) */
        vg_text(ai_pkmedia ? "No media folders yet" : "This host has no media folders", 34, 96 + 22 * ai_pkadd, VG_SMALL, AI_DIM, VG_LEFT);
    else if (ai_pkcur[0] && !rows)
        vg_text(ai_pklist_want ? "Looking..." : "No packs or folders here", 34, 74, VG_SMALL, AI_DIM, VG_LEFT);
    if (ai_pkst == AI_PK_READ)
        vg_text("Reading...", 12, 262, VG_MED, 0xFF8A1F, VG_LEFT);
    else if (ai_pkst == AI_PK_TAKE)
        vg_text("Waiting for the sound...", 12, 262, VG_MED, 0xFF8A1F, VG_LEFT);
    else if (ai_pkmsg[0])
        vg_text(ai_pkmsg, 12, 262, VG_MED, 0xFF8A1F, VG_LEFT);
    vg_text("DATA choose \xC2\xB7 ENTER open \xC2\xB7 RETURN back \xC2\xB7 K6 close", 240, 292, VG_SMALL, AI_DIM, VG_CENTER);
}

/* --------------------------------------------------------------------------------------------- the landscape --- */
/* The piece painted (land.c, from the AISLING visualiser box, itself from the web visualiser's Land scene): the Lead
 * in the sky, Sequence 2 in the hills, the Sequence in the fields, the Drone in the bog; pitch across, velocity the
 * paint, tempo the wind. On the display (K5 or MENU) and, twice the size, on the stage. It runs only while one of them is
 * drawn, on the output's clock; the sound never waits on it or hears of it. */
static uint16_t ai_lpx[LAND_W * LAND_H];         /* the landscape now, for both */
static uint32_t ai_lat;                          /* painted up to this output frame */

static void ai_land_run(void)
{
    const uint32_t now = ai_frames, w = ai_nw;
    uint32_t r = ai_nr;
    float dt = (float)(now - ai_lat) * 60.0f / ai_sr;
    const int stale = dt > 30.0f;                /* (not drawn for half a second: what waited is old) */
    if (dt < 0.05f && now != 0u)                 /* (the display and the stage in one frame: once) */
        return;
    VIBE_ACQUIRE();
    for (; r != w; r++) {
        const uint32_t m = ai_nq[r % AI_NN], st = m & 255u, d1 = m >> 8 & 127u, d2 = m >> 16 & 127u;
        if (stale)
            continue;
        if ((st & 0xF0u) == 0x90u)
            land_note_on((uint8_t)(st & 15u), (uint8_t)d1, (uint8_t)d2);
        else if ((st & 0xF0u) == 0x80u)
            land_note_off((uint8_t)(st & 15u), (uint8_t)d1);
        else if ((st & 0xF0u) == 0xB0u && (st & 15u) < 4u)
            land_all_off((int)(st & 15u));
        else if (st == 0xFCu)
            land_all_off(-1);
    }
    ai_nr = r;
    if (stale) {
        land_all_off(-1);
        dt = 1.0f;
    }
    ai_lat = now;
    land_set_bpm(en_playing ? ai_hhas ? ai_hbpm : (float)ai_par[P_TEMPO] : 0.0f);
    land_step(dt > 15.0f ? 15.0f : dt < 0.05f ? 0.05f : dt);
    land_prepare(true);
    land_render(0, 0, LAND_W, LAND_H, ai_lpx);
}

void vibe_on_stage(uint16_t *fb, int w, int h)   /* the stage: the landscape, each pixel four; the piece and its chord */
{
    char s[48], *q;
    int x, y;
    if (w != AI_SW || h != AI_SH)
        return;
    ai_land_run();
    for (y = 0; y < AI_SH; y++) {
        const uint16_t *const p = ai_lpx + (y >> 1) * LAND_W;
        uint16_t *const o = fb + y * AI_SW;
        for (x = 0; x < LAND_W; x++)
            o[2 * x] = o[2 * x + 1] = p[x];
    }
    q = ai_cat(s, ai_name(ai_piece));
    q = ai_cat(q, "   ");
    ai_chord(q);
    vg_rect(0, AI_SH - 52, AI_SW, 52, 0x0E1512); /* (a strip, as the display's: the paint may be any colour) */
    vg_rect(0, AI_SH - 52, AI_SW, 2, AI_GREEN);
    vg_text(s, 24, AI_SH - 40, VG_MED | VG_X2, AI_TEXT, VG_LEFT);
    vg_text("AISLING", AI_SW - 24, AI_SH - 40, VG_BOLD | VG_X2, AI_GREEN, VG_RIGHT);
}

static void ai_land_draw(uint16_t *fb)           /* the display: the landscape; under it the piece, its chord, the arc */
{
    char s[48], *q;
    int i;
    ai_land_run();
    memcpy(fb, ai_lpx, sizeof ai_lpx);
    vg_rect(0, LAND_H, 480, 320 - LAND_H, 0x0E1512);
    vg_rect(0, LAND_H, 480, 1, AI_GREEN);
    q = ai_cat(s, ai_name(ai_piece));
    if (ai_dirty || ai_edited[ai_piece] || ai_pedited[ai_piece])
        ai_cat(q, " *");
    vg_text(s, 10, 278, VG_BOLD, AI_GREEN, VG_LEFT);
    vg_text(ai_chord(s), 240, 276, VG_BIG, AI_TEXT, VG_CENTER);
    q = ai_cat(s, EN_NOTE_NAME[ai_par[P_ROOT] % 12]);
    q = ai_cat(q, " ");
    q = ai_cat(q, EN_MODE_NAME[ai_par[P_MODE] % EN_NMODES]);
    q = ai_cat(q, "  ");
    vg_itoa(ai_hhas ? (int)(ai_hbpm + 0.5f) : ai_par[P_TEMPO], q);
    vg_text(s, 470, 278, VG_BOLD, AI_TEXT, VG_RIGHT);
    vg_text(EN_SEC_NAME[en_section % EN_NSEC], 10, 300, VG_SMALL, AI_DIM, VG_LEFT);
    for (i = 0; i < 8; i++)
        vg_rect(84 + i * 12, 304, 9, 7, i == (int)(en_phrase_bar % 8u) ? AI_GREEN : i < (int)(en_phrase_bar % 8u) ? 0x2F5A44 : 0x1C2621);
    if (ai_frames < ai_say_until)
        vg_text(ai_said, 240, 300, VG_SMALL, AI_TEXT, VG_CENTER);
    else
        vg_text("K5: the panel", 240, 300, VG_SMALL, AI_DIM, VG_CENTER);
    vg_text(en_frozen ? "HOLD" : en_playing ? "PLAYING" : "RESTING", 470, 300, VG_SMALL,
        en_frozen ? 0xFF3B30 : en_playing ? AI_GREEN : AI_DIM, VG_RIGHT);
}

static int ai_drawn;

void vibe_on_draw(uint16_t *fb)
{
    const ai_page *const pg = ai_page_now();
    char s[48], t[16], *q;
    int i, x;
    (void)fb;
    ai_pk_work();                                /* (1.7) the Packs list's media: the draw carries it on too */
    if (!ai_drawn) {
        ai_drawn = 1;
        ai_leds();
    }
    vibe_led_button(VB_PLAY, AI_GREEN, en_playing ? 1.0f : 0.15f);
    vibe_led_button(VB_REC, 0xFF3B30, en_frozen ? 1.0f : 0.15f);
    vibe_led_button(VB_K1, 0x3FD0E0, ai_in_want && ai_in_seen ? 1.0f : 0.15f);
    for (i = 0; i < 6; i++)
        vibe_led_button(VB_F1 + i, AI_GRP[i].rgb, i == ai_grp ? 1.0f : 0.15f);
    /* (Link: a controller's screen, the page and its knobs) */
    vibe_link_page(pg->name);
    for (i = 0; i < 4; i++) {
        ai_ktext(pg->k[i], s);
        ai_trim(t, s, 11);
        vibe_link_encoder(VE_1 + i, pg->lab[i], t);
    }
    for (i = 0; i < 2; i++) {
        const int k = i ? AI_GRP[ai_grp].b : AI_GRP[ai_grp].a;
        if (k == AK_NONE)
            ai_cat(s, ai_name(ai_piece));
        else
            ai_ktext(k, s);
        ai_trim(t, s, 11);
        vibe_link_encoder(VE_A + i, i ? AI_GRP[ai_grp].bn : AI_GRP[ai_grp].an, t);
    }
    vibe_led_button(VB_K6, AI_GREEN, ai_pko ? 1.0f : 0.15f);
    if (ai_help) {
        vg_controls("AISLING", AI_HELP, (int)(sizeof AI_HELP / sizeof AI_HELP[0] / 2));
        return;
    }
    vibe_led_button(VB_K5, AI_GREEN, ai_land ? 1.0f : 0.15f);
    vibe_led_button(VB_MENU, AI_GREEN, ai_land ? 1.0f : 0.15f);
    if (ai_pko) {                                /* (1.7) K6's Packs list, over the page */
        if ((ai_dirty || ai_sdirty) && ai_frames - ai_dirty_at > (uint32_t)(2.0f * ai_sr))
            ai_store();
        ai_pk_draw();
        return;
    }
    if (ai_land) {
        if ((ai_dirty || ai_sdirty) && ai_frames - ai_dirty_at > (uint32_t)(2.0f * ai_sr))
            ai_store();
        ai_land_draw(fb);
        return;
    }
    vg_clear(AI_BG);

    /* the header: the page's colour; the piece; its key and tempo */
    vg_rect(0, 0, 480, 36, AI_GREEN);
    vg_text("AISLING", 12, 10, VG_BOLD, 0x06140C, VG_LEFT);
    if ((ai_dirty || ai_sdirty) && ai_frames - ai_dirty_at > (uint32_t)(2.0f * ai_sr))
        ai_store();                              /* (two seconds after the last change) */
    q = ai_cat(s, ai_name(ai_piece));
    if (ai_dirty || ai_edited[ai_piece] || ai_pedited[ai_piece])         /* (edited: not as written) */
        ai_cat(q, " *");
    vg_text(s, 240, 9, VG_MED, 0x06140C, VG_CENTER);
    q = ai_cat(s, EN_NOTE_NAME[ai_par[P_ROOT] % 12]);
    q = ai_cat(q, " ");
    q = ai_cat(q, EN_MODE_NAME[ai_par[P_MODE] % EN_NMODES]);
    q = ai_cat(q, "  ");
    vg_itoa(ai_hhas ? (int)(ai_hbpm + 0.5f) : ai_par[P_TEMPO], q);   /* (the host leads: its tempo) */
    vg_text(s, 468, 10, VG_BOLD, 0x06140C, VG_RIGHT);

    /* the arc: the section, its eight bars; playing or resting, the dub held */
    vg_text(EN_SEC_NAME[en_section % EN_NSEC], 12, 46, VG_BOLD, AI_TEXT, VG_LEFT);
    for (i = 0; i < 8; i++)
        vg_rect(96 + i * 18, 49, 14, 10, i == en_phrase_bar % 8u ? AI_GREEN : i < (int)(en_phrase_bar % 8u) ? 0x2F5A44 : 0x1C2621);
    vg_text(en_playing ? "PLAYING" : "RESTING", 468, 46, VG_BOLD, en_playing ? AI_GREEN : AI_DIM, VG_RIGHT);
    if (en_frozen)
        vg_text("HOLD", 380, 46, VG_BOLD, 0xFF3B30, VG_RIGHT);

    /* the inputs, while they are heard: IN, and their two meters (red at full scale) */
    if (ai_in_want && ai_in_seen) {
        vg_text("IN", 262, 46, VG_BOLD, 0x3FD0E0, VG_LEFT);
        for (i = 0; i < 2; i++) {
            const float a = ai_in_pk[i] < 0.0f ? 0.0f : ai_in_pk[i] > 1.0f ? 1.0f : ai_in_pk[i];
            vg_rect(284, 48 + i * 7, 44, 5, 0x1C2621);
            vg_rect(284, 48 + i * 7, (int)(44.0f * a), 5, a > 0.98f ? 0xFF3B30 : 0x3FD0E0);
        }
    }

    /* the chord, and how near the next */
    vg_text(ai_chord(s), 240, 74, VG_BIG | VG_X2, AI_TEXT, VG_CENTER);
    vg_rect(170, 128, 140, 3, 0x1C2621);
    vg_rect(170, 128, (int)(140.0f * (en_drift < 0.0f ? 0.0f : en_drift > 1.0f ? 1.0f : en_drift)), 3, AI_GREEN);

    /* the effects held */
    q = s;
    *q = 0;
    for (i = 0; i < 16 && q < s + 30; i++)
        if ((ai_fxp | ai_fxb) >> i & 1u) {
            if (q != s)
                q = ai_cat(q, " + ");
            q = ai_cat(q, AI_FX_NAME[i]);
        }
    for (i = 0; i < 2; i++)
        if (ai_mv >> i & 1u && q < s + 30) {
            if (q != s)
                q = ai_cat(q, " + ");
            q = ai_cat(q, i ? "Close" : "Rise");
        }
    if (ai_frames < ai_say_until)                /* (encoder A or B turned: what it set, for a moment) */
        vg_text(ai_said, 240, 138, VG_MED, AI_GRP[ai_grp].rgb, VG_CENTER);
    else if (*s)
        vg_text(s, 240, 138, VG_MED, 0xFF8A1F, VG_CENTER);

    /* the sound: the scope */
    {
        const uint32_t w = en_scope_w;
        float y0 = 180.0f;
        for (x = 0; x < 240; x++) {
            const float v = (float)en_scope[(w + (uint32_t)x) % EN_SCOPE_N] * (1.0f / 32768.0f);
            const float y = 180.0f - 20.0f * (v < -1.0f ? -1.0f : v > 1.0f ? 1.0f : v);
            if (x)
                vg_line((float)(x - 1) * 2.0f, y0, (float)x * 2.0f, y, 1.5f, 0x2F7A55);
            y0 = y;
        }
    }

    /* the five layers */
    for (i = 0; i < 5; i++) {
        const float a = en_layer_act[i];
        x = 12 + i * 92;
        vg_text(AI_LAYER_NAME[i], x, 200, VG_SMALL, AI_LAYER_RGB[i], VG_LEFT);
        vg_rect(x, 218, 84, 4, 0x1C2621);
        vg_rect(x, 218, (int)(84.0f * (a < 0.0f ? 0.0f : a > 1.0f ? 1.0f : a)), 4, AI_LAYER_RGB[i]);
    }

    /* the page: encoders 1-4, their names and values; under them F1-F6's groups, this one's page and how many */
    vf_begin();
    for (i = 0; i < 4; i++) {
        x = i * 120;
        vg_rect(x + 4, 230, 112, 46, 0x131C17);
        vg_rect(x + 4, 230, 112, 2, AI_GRP[ai_grp].rgb);
        if (pg->k[i] == AK_NONE)
            continue;
        vg_text(pg->lab[i], x + 60, 236, VG_SMALL, AI_DIM, VG_CENTER);
        ai_ktext(pg->k[i], s);
        vg_text(s, x + 60, 252, VG_MED, AI_TEXT, VG_CENTER);
        vf_encoder(VE_1 + i, x + 4, 230, 112, 46);
    }
    for (i = 0; i < 6; i++) {
        const int on = i == ai_grp;
        x = i * 80;
        vg_rect(x + 2, 282, 76, 36, on ? AI_GRP[i].rgb : 0x131C17);
        if (on) {
            const int np = ai_npages(i);         /* (1.7: a Patch layer's four more) */
            int k;
            vg_text(pg->name, x + 40, 285, VG_SMALL, 0x06140C, VG_CENTER);
            for (k = 0; k < np; k++)             /* its pages: a pip each */
                vg_rect(x + 40 - np * 4 + k * 8, 307, 6, 4, k == ai_pg[i] ? 0x06140C : 0x4A5A52);
        } else
            vg_text(AI_GRP[i].cap, x + 40, 292, VG_BOLD, AI_GRP[i].rgb, VG_CENTER);
        vf_key(VB_F1 + i, x + 2, 282, 76, 36);
    }
    vf_end(AI_TEXT);
}
