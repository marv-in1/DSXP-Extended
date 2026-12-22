#include "dsp.h"

#include <nds.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "audio.h"

/* DSP_LOCK/DSP_UNLOCK: the core installs its decoder lock; without hooks
 * (host tests) the core's own recursion guard is bypassed and locking is
 * a no-op, which is correct because the host is single-threaded. */
static void (*s_lockFn)(void) = 0;
static void (*s_unlockFn)(void) = 0;

static void Dsp_ConfigureInner(uint32_t inputRate);

#define DSP_LOCK()   do { if (s_lockFn) s_lockFn(); } while (0)
#define DSP_UNLOCK() do { if (s_unlockFn) s_unlockFn(); } while (0)

/* ---- resampler (polyphase windowed-sinc FIR, input rate -> AUDIO_OUT_RATE) --
 *
 * This used to be linear interpolation, which is cheap but is a very poor
 * anti-aliasing filter. Going from 44100 to 32768 is a *downsample*:
 * everything in the source above the output's 16384Hz Nyquist has to be
 * removed first, or it folds back down into the audible band as
 * inharmonic tones. Linear interpolation barely attenuates that content
 * at all - a cymbal at 20kHz lands back at 12.7kHz as a whistle - which
 * is exactly the sort of "small noise" that sits on top of otherwise
 * clean playback.
 *
 * A short windowed-sinc lowpass, evaluated as a polyphase bank so no
 * work is wasted on samples that get discarded, fixes that for a few
 * percent of CPU. See tools/hosttest for the measured alias rejection. */
/* Tap count and cutoff margin are overridable so tools/hosttest can sweep
 * them; the defaults here are the measured sweet spot. More taps means a
 * steeper filter and better alias rejection, at a linear cost in CPU. */
/* Longest filter the tables are sized for. The tap count actually used
 * is a run-time value (s_taps) so the quality setting can be switched on
 * the console and compared by ear, which is the only way to judge it on
 * real hardware and real headphones. */
#ifndef RES_TAPS
#define RES_TAPS   24
#endif
#define RES_TAPS_MAX RES_TAPS
#define RES_TAPS_LOW 12
#define RES_TAPS_FAST 8
#define RES_TAPS_LITE 4
/* Not a tap count: the marker for the linear path, which uses no
 * coefficient bank at all. Kept in s_taps so one variable still selects
 * the whole resampler. */
#define RES_TAPS_NONE 1
#define RES_TAPS_RAW  2
_Static_assert(RES_TAPS_MAX % 4 == 0 && RES_TAPS_LOW % 4 == 0 &&
               RES_TAPS_FAST % 4 == 0 && RES_TAPS_LITE % 4 == 0,
               "the resampler inner loop is unrolled four taps at a time");
#ifndef RES_ROLLOFF
#define RES_ROLLOFF 0.90
#endif
/* Phase count, as a power of two so the index is a mask.
 *
 * The other dimension of the coefficient table, and the one that was
 * never a knob. At 8 taps the bank is RES_PHASES * taps * 2 bytes, which
 * at 256 phases is exactly 4096 - the whole of the ARM9's data cache,
 * leaving none of it for the decoder that has to share it. Halving the
 * phases halves the table for the same filter and the same alias
 * rejection; what it costs is resolution in where each output sample is
 * interpolated from, which shows up as noise rather than as aliasing.
 *
 * Overridable so tools/hosttest can sweep it, like RES_TAPS above. */
#ifndef RES_PHASE_BITS
#define RES_PHASE_BITS 8
#endif
#define RES_PHASES (1 << RES_PHASE_BITS)

/* Phases actually in use, chosen per mode.
 *
 * Aliasing is set by the filter; phase count only sets how finely the
 * interpolation point is resolved, so fewer phases cost noise and not one
 * decibel of alias rejection. Measured at 8 taps, 44100 -> 32768: the
 * 20kHz fold stays at -34.2dB from 256 phases down to 32, while THD+N at
 * 10kHz goes -54.9, -43.8, -37.8 dB.
 *
 * That makes it the right knob for the modes that exist to be cheap. Fast
 * at 256 phases is a 4096-byte bank - the whole data cache, leaving none
 * of it for the decoder it shares with; at 64 it is 1024, and still far
 * cleaner than dropping to no filter at all, which measures -20.4dB THD+N
 * at 10kHz. The quality modes keep every phase. */
static unsigned s_phases    = RES_PHASES;
static unsigned s_phaseBits = RES_PHASE_BITS;

/* The fraction in s_resPos is Q16, so this is what shifts its top
 * RES_PHASE_BITS down to the phase index. It was hardcoded to 8, which
 * silently assumed 256 phases and would have quietly read the wrong row
 * had anyone changed the count. */
#define RES_PHASE_SHIFT (16 - RES_PHASE_BITS)

/* Output headroom, as a linear gain applied to every coefficient.
 *
 * A windowed-sinc lowpass has unity gain at DC but overshoots on
 * transients - the same Gibbs ringing that makes the step response
 * wobble. Measured on full-scale input (tools/hosttest/overshoot.c): a
 * sine does not overshoot at all, a square wave reaches 1.19x full
 * scale, and noise-like material - which is what a loud modern master
 * looks like - reaches 1.44x. All of that used to run straight into the
 * int16 clamp, so anything mastered near 0dBFS was hard-clipping
 * continuously. That is heard as a persistent grainy edge on loud
 * passages, not as an occasional tick.
 *
 * 16-bit fixed point cannot represent above full scale, so the choice is
 * to clip or to make room. This makes room: -2.2dB, enough to absorb
 * every transient short of the pathological noise case. The cost is 2.2dB
 * of maximum loudness, which the DS's own volume slider gives back. */
#ifndef RES_HEADROOM
#define RES_HEADROOM 0.78
#endif
#define RES_COEF_BITS 14
#define RES_COEF_ONE  (1 << RES_COEF_BITS)

/* The same headroom the FIR bakes into its coefficients, as a multiplier
 * the linear path can apply directly.
 *
 * Linear interpolation cannot overshoot - every output is a weighted
 * average of two inputs, so it is bounded by them - and needs no headroom
 * of its own. It is applied anyway so that switching modes changes the
 * sound and not the volume: without it Raw would come out 2.2dB louder
 * than every other setting, which is heard as "better" whatever it does
 * to the treble, and makes the comparison useless. */
#define RES_LINEAR_GAIN ((int32_t)(RES_HEADROOM * RES_COEF_ONE))

/* Flat and packed to the tap count actually in use, not to the longest
 * one the array could hold.
 *
 * It was [RES_PHASES][RES_TAPS_MAX], so every row was 48 bytes wide no
 * matter how many of them a mode read. A four-tap filter's 2KB of
 * coefficients sat spread across 12KB, touched one row at a time at a
 * phase index that jumps pseudo-randomly through all 256 of them - and
 * the ARM9's data cache is 4KB. Fewer taps bought less arithmetic and not
 * one byte less cache pressure, which is most of why the quality setting
 * has mattered less on hardware than the tap counts suggest, and why a
 * host with megabytes of cache cannot see the difference at all.
 *
 * Packed, the table is 256 * taps * 2 bytes: 12KB at Best, 4KB at Fast,
 * 2KB at Lite - which fits the cache whole - and nothing at Raw. The row
 * address is phase * TAPS, and TAPS is a compile-time constant in each
 * instantiation of the inner loop, so the multiply folds to a shift. */
/* The bank lives in DTCM whenever it fits there.
 *
 * DTCM is 16KB of tightly-coupled RAM wired straight to the ARM9: single
 * cycle, no wait states, and - the point - it is not the cache, so a
 * table held there costs the decoder nothing at all. Calico's linker
 * script leaves 0x3e80 of it for data, of which the build was using 152
 * bytes.
 *
 * 2KB is reserved, which at 64 phases holds both cheap modes - Lite at
 * 512 bytes, Fast at 1024. The quality modes ask for 6KB and 12KB, do not
 * fit, and stay in main RAM where they were: those are the settings
 * chosen for quality over headroom.
 *
 * The test is the bank's size and not the mode, so any combination of
 * taps and phases that fits gets DTCM.
 *
 * Reintroduced alone. This and putting the inner loop in ITCM went out as
 * one commit, that build did not boot, and one commit changing two
 * separate things about where code and data live at startup cannot say
 * which of them did it. */
#define FIR_DTCM_BYTES 2048

#ifdef ARM9
#define FIR_DTCM DTCM_BSS
#else
#define FIR_DTCM                    /* the host has no TCM; plain RAM */
#endif

static int16_t s_firDtcm[FIR_DTCM_BYTES / sizeof(int16_t)]
    FIR_DTCM __attribute__((aligned(4)));
static int16_t s_firMain[RES_PHASES * RES_TAPS_MAX] __attribute__((aligned(4)));

/* Points at whichever of the two the current filter was built into. */
static int16_t *s_fir = s_firMain;
static uint32_t s_firRate = 0;      /* input rate the table was built for, 0 = none */
static uint32_t s_firOutRate = 0;   /* and the output rate, which sets the cutoff */
static unsigned s_taps = RES_TAPS_MAX;

/* What the chosen mode asked for, which is not always what runs.
 *
 * The filter has to answer to the ratio as well as to the setting: a
 * window that is merely cheap when the stream is being slowed down is
 * broken when it is being sped up. Kept apart from s_taps so that
 * choosing a mode compares against the mode, not against whatever the
 * current ratio made of the last one. */
static unsigned s_tapsWanted = RES_TAPS_MAX;
static float    s_rolloffWanted = 0.90f;

/* On. See ApplyUpsampleGuard - off is there to hear what it prevents. */
static bool s_upsampleGuard = true;

/* The selected mode, remembered rather than reconstructed.
 *
 * It used to be derived from (s_taps, s_rolloff) on the way out, which
 * only works while every mode has a distinct filter - and Raw and Lite do
 * not differ from the others in any way that projection could see. Both
 * came back as Clean, so choosing either applied it correctly and then
 * immediately reported it as something else: the segment snapped back and
 * the setting looked like it could not be changed at all.
 *
 * Initialised to match s_taps above, so the two never disagree even
 * before a mode has been set. */
static int s_resampleMode = RESAMPLE_BEST;

/* How close to the output Nyquist the passband reaches.
 *
 * The second knob on the filter, and the cheaper one. Taps buy a steeper
 * transition; rolloff buys a wider one to be steep across. A short filter
 * cannot be made steep, so pulling the passband in is the only way to get
 * real stopband rejection out of it - and it costs nothing at runtime,
 * because it only changes the coefficients baked once at startup.
 *
 * Measured at 12 taps, 44100 -> 32768:
 *     0.90   passband to 14.7kHz   20kHz folds back at -25 dB
 *     0.70   passband to 11.5kHz   20kHz folds back at -52 dB
 * 27dB of artifact for treble the DS speakers do not reproduce anyway -
 * though on headphones it is a real trade, which is why it is a switch
 * and not a decision made here. */
static float s_rolloff = (float)RES_ROLLOFF;
static unsigned s_firTaps = 0;      /* tap count the table was built for */
static unsigned s_firPhases = 0;    /* phase count the table was built for */

static uint32_t s_resStep = 0;      /* Q16 input samples per output sample */
static uint32_t s_resPos = 0;       /* Q16 position of next output within the work buffer */

/* Work buffer: leftover tail from the previous frame (always fewer than
 * RES_TAPS samples) followed by the frame just decoded. */
#define DSP_MAX_IN_SAMPLES 8192
#define RES_WORK_MAX (RES_TAPS_MAX + DSP_MAX_IN_SAMPLES + 8)
static int16_t  s_workL[RES_WORK_MAX];
static int16_t  s_workR[RES_WORK_MAX];
static unsigned s_workCount = 0;

static unsigned s_maxOutPerFrame = DSP_MAX_OUT_FRAMES;

static int16_t s_outBuf[DSP_MAX_OUT_FRAMES * 2];

/* ---- noise reduction (downward expander) ---------------------------
 *
 * Deliberately an expander rather than a gate. A gate has one threshold
 * and slams shut, which "chatters" on anything hovering near it and
 * chops off reverb tails; an expander leans on the level progressively,
 * so quiet music just gets quieter instead of disappearing.
 *
 * Above the threshold nothing happens at all - this must be inaudible on
 * normal material or it is worse than the noise it removes. Below it the
 * gain falls roughly 2dB per 1dB of level, bottoming out at a floor
 * rather than full silence, because a passage that mutes completely
 * sounds more broken than one that is merely quiet.
 *
 * Thresholds are picked from where hiss actually lives: music peaks near
 * 0dBFS, while tape and encoder noise sit around -60..-45dBFS. */



/* most recent decoded frame, kept at the file's own rate for the visualizer */
static int16_t s_lastFrame[DSP_MAX_IN_SAMPLES * 2];
static int     s_lastFrameCount = 0;

/* ------------------------------------------------------------------ */

static bool s_mono = false;

/* Resampler time metering: ticks spent in Dsp_ResampleFrame against the
 * duration of the audio that came out, averaged over half a second. */
static uint64_t s_resTicks = 0;
static uint32_t s_loadFrames = 0;
static uint32_t s_resPct = 0;

void Dsp_SetMono(bool mono) { s_mono = mono; }

static bool s_wantSamples = true;

void Dsp_SetWantSamples(bool want) { s_wantSamples = want; }

static void ResetShaping(void);

void Dsp_Reset(void)
{
    s_resPos = 0;
    ResetShaping();

    /* Start with the history primed to silence rather than to whatever
     * the previous track left behind, so a seek or a track change cannot
     * ring the filter with stale samples. */
    memset(s_workL, 0, sizeof(int16_t) * s_taps);
    memset(s_workR, 0, sizeof(int16_t) * s_taps);
    s_workCount = s_taps;
}

static float Sincf(float x)
{
    if (x > -1e-6f && x < 1e-6f) return 1.0f;
    float pix = (float)M_PI * x;
    return sinf(pix) / pix;
}

/* Builds the polyphase bank for one input rate.
 *
 * This is the one genuinely expensive piece of start-up work, and the
 * ARM9 has no FPU, so every sinf/cosf is a software routine costing
 * thousands of cycles. Two things keep it to something you would not
 * notice rather than half a second of frozen console:
 *
 *  - single precision, which is roughly twice the speed of double here
 *    and far more accuracy than Q14 coefficients can hold anyway;
 *  - and the filter's own symmetry. A linear-phase windowed sinc obeys
 *    h[P-p][taps-1-t] == h[p][t] exactly, because the tap distance for
 *    that pair is the exact negative and both sinc and Blackman are even
 *    functions. So only half the bank has to be evaluated; the rest is a
 *    copy. (tools/hosttest checks this identity holds to 0 LSB.)
 *
 * The result is cached by (input rate, output rate, taps, phases), so an
 * album of 44.1kHz files pays for it once, on the first track.
 *
 * The output rate belongs in that key and was missing from it. It was
 * harmless while the stream ran at one fixed rate, and became a real
 * fault the moment the rate-cut slider could change it: the cutoff is
 * derived from the ratio between the two rates, so lowering the output
 * rate should narrow the filter - and instead the old bank was kept and
 * the setting did nothing at all. A response measurement caught it,
 * reporting two different stops as bit-identical. */
static void BuildFirTable(uint32_t inputRate)
{
    const uint32_t outRate = Audio_OutputRate();

    if (s_firRate == inputRate && s_firOutRate == outRate &&
        s_firTaps == s_taps && s_firPhases == s_phases) return;

    /* The linear path reads no coefficients. The cache is still marked as
     * built, or this would recompute nothing on every single frame. */
    if (s_taps < RES_TAPS_LITE) {
        s_firRate = inputRate;
        s_firOutRate = outRate;
        s_firTaps = s_taps;
        s_firPhases = s_phases;
        return;
    }

    /* Pick the home before writing a single coefficient, so the build
     * below and every later read agree about where the bank is. */
    s_fir = ((size_t)s_phases * s_taps * sizeof(int16_t) <= sizeof(s_firDtcm))
          ? s_firDtcm : s_firMain;

    /* Cut off below whichever Nyquist is lower - the output's when
     * downsampling, the input's when not - with a margin for the
     * transition band a 12-tap filter cannot make steep. */
    float limit = (inputRate <= Audio_OutputRate())
                ? 0.5f
                : 0.5f * (float)Audio_OutputRate() / (float)inputRate;
    float fc = limit * s_rolloff;

    const int taps = (int)s_taps;

    /* Only the first half of the bank is evaluated; see the note above. */
    const int phases = (int)s_phases;

    for (int p = 0; p <= phases / 2; p++) {
        float frac = (float)p / (float)phases;
        float coef[RES_TAPS_MAX];
        float sum = 0.0f;

        for (int t = 0; t < taps; t++) {
            /* Distance from this tap to the reconstruction point, which
             * sits (RES_TAPS/2 - 1) + frac samples into the window. The
             * resulting constant group delay is harmless. */
            float d = (float)(taps / 2 - 1) + frac - (float)t;
            float a = (float)M_PI * d / (float)(taps / 2);

            float w = 0.42f + 0.50f * cosf(a) + 0.08f * cosf(2.0f * a);  /* Blackman */

            coef[t] = 2.0f * fc * Sincf(2.0f * fc * d) * w;
            sum += coef[t];
        }

        /* Normalise each phase to the same DC gain. Without this the
         * phases differ slightly in level and the output picks up a buzz
         * at the phase-cycle rate. The headroom factor rides along here
         * so it costs nothing at run time. */
        for (int t = 0; t < taps; t++) {
            float v = (sum != 0.0f) ? (coef[t] / sum) * (float)RES_HEADROOM : 0.0f;
            int q = (int)((v * RES_COEF_ONE) + (v >= 0 ? 0.5f : -0.5f));
            if (q > 32767) q = 32767;
            if (q < -32768) q = -32768;
            s_fir[p * taps + t] = (int16_t)q;
        }
    }

    /* Mirror the half that was computed onto the half that was not. */
    for (int p = phases / 2 + 1; p < phases; p++)
        for (int t = 0; t < taps; t++)
            s_fir[p * taps + t] = s_fir[(phases - p) * taps + taps - 1 - t];

    s_firRate = inputRate;
    s_firOutRate = outRate;
    s_firTaps = s_taps;
    s_firPhases = s_phases;
}

/* The rate the resampler is currently set up for.
 *
 * Kept because the rate libmad actually produces is not always the one
 * in the frame header: at half rate it is halved, and that can be
 * switched on and off while a track is playing. Reconfiguring when the
 * two disagree is what makes the switch take effect - without it the
 * filter keeps stepping at the old ratio and the music comes out at the
 * wrong speed. */
static uint32_t s_resInRate = 0;
static bool s_configured = false;



/* Two taps cannot upsample, and four are not much better.
 *
 * Going up in rate, the thing the filter has to remove is the image: a
 * mirror of the whole signal sitting just above the *input* rate. Coming
 * down it has to remove aliases instead, and those are far away and easy
 * - which is why the cheap windows have always measured fine and why
 * nothing caught this. Measured on a tone at 22050 into 32768, which is
 * exactly what the rate cut at fifty does:
 *
 *      tone      Raw     Lite     Fast     Best
 *    5000Hz    -26dB    -32dB    -32dB    -32dB
 *    7000Hz    -11dB    -23dB    -32dB    -32dB
 *    9000Hz     -5dB    -11dB    -32dB    -32dB      (-32 is the floor)
 *
 * Five decibels down is not an artefact, it is a second copy of the
 * music an octave and a half up. On hi-hats and sibilance - which live
 * exactly where it is worst - it is a swishing ghost that follows the
 * track, obvious on headphones and inaudible on the console's speakers,
 * which is why it survived this long.
 *
 * Eight taps remove the ghost and take the treble with it - the window
 * is too short to separate a tone at 9kHz from its image at 13kHz, so
 * the passband has to be pulled down to 6kHz to get the stopband there.
 * Measured against the same tone, signal level by frequency:
 *
 *                 2kHz     6kHz     8kHz    9.5kHz
 *      8 taps    -0.2dB   -4.5dB  -10.5dB  -17.6dB
 *     24 taps     0.0dB    0.0dB    0.0dB   -3.2dB
 *
 * So it is the long window or nothing: twenty-four taps is what it takes
 * to keep the music and drop its reflection. That is expensive, and the
 * answer to the expense is not to upsample in the first place - the rate
 * cut no longer asks for it (see kRateCutOut in main.c, where the middle
 * stop now leaves the output at the decoder's own rate and the resampler
 * becomes a pass-through). What is left for this to catch is the file
 * that arrives below the output rate on its own - a 22kHz or 24kHz MP3 -
 * where there is no choice about upsampling, and where the decode is
 * cheap enough to afford the filter. */
static void ApplyUpsampleGuard(uint32_t inputRate)
{
    unsigned taps = s_tapsWanted;
    float roll = s_rolloffWanted;

    if (s_upsampleGuard && inputRate != 0 &&
        inputRate < Audio_OutputRate() && taps < RES_TAPS_MAX) {
        taps = RES_TAPS_MAX;
        roll = 0.90f;
    }

    if (taps == s_taps && roll == s_rolloff) return;

    s_taps = taps;
    s_rolloff = roll;
    s_firRate = 0;                      /* the bank no longer matches */
}

void Dsp_SetUpsampleGuard(bool on)
{
    if (on == s_upsampleGuard) return;
    s_upsampleGuard = on;
    DSP_LOCK();
    if (s_configured) {
        Dsp_ConfigureInner(s_resInRate ? s_resInRate : Audio_OutputRate());
        Dsp_Reset();
    }
    DSP_UNLOCK();
}

bool Dsp_UpsampleGuard(void) { return s_upsampleGuard; }

static unsigned s_maxInFrames = 1152;

void Dsp_SetMaxInFrames(unsigned n) { s_maxInFrames = n ? n : 1152; }

static void Dsp_ConfigureInner(uint32_t inputRate)
{
    if (inputRate == 0) inputRate = Audio_OutputRate();
    s_resInRate = inputRate;
    s_configured = true;

    /* Before the step and the bank, both of which are derived from the
     * window this picks. */
    ApplyUpsampleGuard(inputRate);

    s_resStep = (uint32_t)(((uint64_t)inputRate << 16) / Audio_OutputRate());
    if (s_resStep == 0) s_resStep = 1;

    /* A pass-through has no filter window, so the silence Dsp_Reset
     * primes as history is not history - it is twenty-four samples of
     * silence that would be played, once, at the head of the stream. The
     * test measured it exactly: RES_TAPS_MAX frames more than the ratio
     * allows. */
    if (s_resStep == (1u << 16)) {
        s_workCount = 0;
        s_resPos = 0;
    }

    BuildFirTable(inputRate);

    /* How many output frames one MPEG frame can turn into. Pump() uses
     * this to decide whether the ring has room before committing to a
     * decode, so it must be an over-estimate, never an under-estimate: if
     * more comes out than the ring can take, Audio_Write silently drops
     * the excess and that is an audible glitch. The slack covers the
     * fractional phase carried across the frame boundary and the filter
     * tail held back in the work buffer. */
    uint64_t maxOut = ((uint64_t)s_maxInFrames * Audio_OutputRate()) / inputRate + RES_TAPS_MAX + 8;
    s_maxOutPerFrame = (maxOut > DSP_MAX_OUT_FRAMES) ? DSP_MAX_OUT_FRAMES : (unsigned)maxOut;
}

static inline int16_t ClampS16(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

/* The stream's rate changed underneath the resampler.
 *
 * Everything about the filter - its step, its coefficients, how many
 * outputs a frame can produce - is derived from the ratio between the
 * file's rate and the stream's. Rebuilding is not optional: left alone
 * it would keep stepping at the old ratio and the music would play at
 * the wrong speed. */
void Dsp_RateChanged(void)
{
    DSP_LOCK();
    Dsp_Reset();
    Dsp_ConfigureInner(s_resInRate ? s_resInRate : Audio_OutputRate());
    DSP_UNLOCK();
}

/* Resamples one decoded MPEG frame from the file's rate to
 * AUDIO_OUT_RATE. maxmod caps a stream at 32768Hz, so a 44.1kHz file
 * genuinely has to be resampled - handing 44100 to mmStreamOpen() just
 * plays it at the wrong speed.
 *
 * Built in ARM mode rather than the Thumb the rest of the project uses.
 * This is the one genuinely hot loop in the program - RES_TAPS
 * multiply-accumulates per output sample, times two channels, 32768
 * times a second - and ARM mode gets a real three-operand multiply and
 * better addressing instead of Thumb-1's cramped two-operand forms. */
/* The multiply-accumulate loop, with the tap count arriving as a compile
 * time constant.
 *
 * It used to run off `s_taps`, a variable, and that one detail was
 * costing most of what this loop spends. A runtime trip count means the
 * compiler cannot unroll: every tap pays an increment, a compare, a
 * branch and three separately indexed loads. With the count constant it
 * unrolls the whole thing, folds the indices into load offsets, and
 * schedules the multiplies against them - and the coefficient load is
 * shared between the two channels either way.
 *
 * Called twice below with the two lengths the quality switch can select,
 * so both come out fully unrolled. always_inline rather than a hint:
 * inlining is the entire point, and a compiler that declined would
 * silently give back the speedup. */
__attribute__((always_inline))
static inline uint32_t ResampleRunTaps(int TAPS, bool mono)
{
    uint32_t outCount = 0;

    /* An output can only be produced once every tap it needs is present. */
    while (outCount < DSP_MAX_OUT_FRAMES) {
        unsigned base = s_resPos >> 16;
        if (base + (unsigned)TAPS > s_workCount) break;

        const int16_t *cl = &s_workL[base];
        const int16_t *cr = &s_workR[base];
        const int16_t *h =
            &s_fir[((s_resPos >> (16 - s_phaseBits)) & (s_phases - 1)) * TAPS];

        /* Seeded with half a coefficient step so the shift below rounds to
         * nearest instead of truncating.
         *
         * An arithmetic shift always rounds down, which is not a symmetric
         * error: it biases every sample by about -0.5 LSB regardless of
         * sign, and a constant offset on the output is a DC term the
         * speaker has to sit against, audible as a small click when
         * playback starts or stops. Pre-adding half the step centres the
         * error on zero and halves its average magnitude, for one add per
         * sample against the taps multiply-accumulates already here. */
        int32_t accL = RES_COEF_ONE / 2, accR = RES_COEF_ONE / 2;

        /* Unrolled by hand rather than left to the compiler. -O2 does
         * not turn on -funroll-loops, so a constant trip count alone got
         * the indices folded but still paid a compare and a branch per
         * tap. Four at a time is what the register file holds comfortably
         * with both channels live, and both selectable lengths are
         * multiples of four.
         *
         * The mono path runs one channel instead of two, which is half
         * the multiply-accumulates in the most expensive loop the
         * decoder has. The branch is per output sample, not per tap. */
        if (mono) {
            for (int t = 0; t < TAPS; t += 4) {
                accL += (int32_t)cl[t + 0] * (int32_t)h[t + 0]
                      + (int32_t)cl[t + 1] * (int32_t)h[t + 1]
                      + (int32_t)cl[t + 2] * (int32_t)h[t + 2]
                      + (int32_t)cl[t + 3] * (int32_t)h[t + 3];
            }
            accR = accL;
        } else {
            for (int t = 0; t < TAPS; t += 4) {
                int32_t c0 = h[t + 0], c1 = h[t + 1];
                int32_t c2 = h[t + 2], c3 = h[t + 3];

                accL += (int32_t)cl[t + 0] * c0 + (int32_t)cl[t + 1] * c1
                      + (int32_t)cl[t + 2] * c2 + (int32_t)cl[t + 3] * c3;
                accR += (int32_t)cr[t + 0] * c0 + (int32_t)cr[t + 1] * c1
                      + (int32_t)cr[t + 2] * c2 + (int32_t)cr[t + 3] * c3;
            }
        }

        s_outBuf[outCount * 2 + 0] = ClampS16(accL >> RES_COEF_BITS);
        s_outBuf[outCount * 2 + 1] = ClampS16(accR >> RES_COEF_BITS);
        outCount++;

        s_resPos += s_resStep;
    }

    return outCount;
}

/* The no-filter path: straight two-point linear interpolation.
 *
 * Two multiplies per output sample per channel against Fast's eight, and
 * it exists for one reason - the resampler runs on the decoder thread, so
 * every cycle saved here is a cycle the decoder is not short of. At 320
 * kbps full stereo that is the difference between the ring holding its
 * level and dipping below the boost threshold.
 *
 * What it gives up is real. Linear interpolation is a very poor lowpass:
 * its response droops across the top of the band and it folds everything
 * above Nyquist back with only about 6dB of rejection, so 44.1kHz
 * material aliases audibly on cymbals and sibilance. That is the trade,
 * and it is offered as a setting rather than made here.
 *
 * No clamp on the output: |sample| <= 32768 and the gain is below unity,
 * so the result cannot leave int16. */
/* The cheapest thing that can change a rate at all: take the nearest
 * sample and take nothing else.
 *
 * No multiply, no window, no coefficients - a step through the input and
 * a pair of copies. On this processor that is the difference between a
 * stage that costs a fifth of the decoder and one that barely registers.
 *
 * What it gives up is everything a filter was doing. Dropping samples on
 * an uneven ratio puts a jitter on the waveform, and jitter is
 * broadband: it does not fold one tone to one other place the way a
 * proper alias does, it spreads a little noise everywhere. On a
 * 44100 to 32768 downsample about one output sample in four is a
 * repeat, so the error is at a quarter of the rate and lands high.
 *
 * Offered because the measurement on the console said the resampler was
 * a fifth of the budget, and a fifth is worth being able to spend
 * somewhere else if the ears say it is affordable. */
static uint32_t ResampleRunNearest(void)
{
    uint32_t outCount = 0;

    while (outCount < DSP_MAX_OUT_FRAMES) {
        const unsigned base = s_resPos >> 16;
        if (base + 1 > s_workCount) break;

        /* The same headroom every other path applies, so switching
         * between them is not also a change in level. */
        const int32_t l = ((int32_t)s_workL[base] * RES_LINEAR_GAIN) >> RES_COEF_BITS;
        const int32_t r = s_mono ? l
                        : (((int32_t)s_workR[base] * RES_LINEAR_GAIN) >> RES_COEF_BITS);

        s_outBuf[outCount * 2 + 0] = (int16_t)l;
        s_outBuf[outCount * 2 + 1] = (int16_t)r;
        outCount++;

        s_resPos += s_resStep;
    }

    return outCount;
}

static uint32_t ResampleRunLinear(void)
{
    uint32_t outCount = 0;

    while (outCount < DSP_MAX_OUT_FRAMES) {
        unsigned base = s_resPos >> 16;
        if (base + 2 > s_workCount) break;

        int32_t f  = (int32_t)(s_resPos & 0xFFFF);
        int32_t l0 = s_workL[base], l1 = s_workL[base + 1];
        int32_t r0 = s_workR[base], r1 = s_workR[base + 1];

        int32_t l = l0 + (((l1 - l0) * f) >> 16);
        int32_t r = r0 + (((r1 - r0) * f) >> 16);

        s_outBuf[outCount * 2 + 0] =
            (int16_t)((l * RES_LINEAR_GAIN) >> RES_COEF_BITS);
        s_outBuf[outCount * 2 + 1] =
            (int16_t)((r * RES_LINEAR_GAIN) >> RES_COEF_BITS);
        outCount++;

        s_resPos += s_resStep;
    }

    return outCount;
}

#define ResampleRun(n) ResampleRunTaps(n, s_mono)

/* Slides whatever libmad has not consumed to the front and tops the
 * buffer up. Returns false when the input is genuinely exhausted.
 *
 * The "no progress" check is what makes end-of-file terminate: at EOF
 * with a partial frame still in the buffer, fread returns 0 forever, and
 * a refill that keeps handing libmad the same unchanged tail would spin
 * for as long as the track is left playing. */

/* ---- tone ---------------------------------------------------------
 *
 * Three bands, split by two one-pole lowpasses.
 *
 * A proper parametric equaliser is four biquads a channel and this
 * processor is already spending most of itself decoding; a one-pole is
 * one multiply and one add, and three bands out of two of them is enough
 * to be the difference between a preset called Jazz and one called Hip
 * Hop. Which is what the setting is for - it is a tone control with
 * names on it, not a mastering tool.
 *
 * Split by subtraction rather than by three separate filters:
 *
 *   bass   = lp(200Hz)
 *   mid    = lp(3kHz) - lp(200Hz)
 *   treble = x - lp(3kHz)
 *
 * The three sum back to x exactly, so at unity gain the output is the
 * input to the bit - which is why Flat can bypass the whole stage and be
 * provably the same audio rather than nearly the same.
 *
 * The corner coefficients depend on the output rate, which is a setting
 * on the Test page, so they are looked up rather than fixed. */
static const struct { uint32_t rate; int32_t a1, a2; } kToneCoef[] = {
    { 32768,  1233, 14334 },
    { 22050,  1815, 18830 },
    { 16384,  2419, 22397 },
};

/* Gains in twelfths of a bit - 4096 is unity - and the filter's memory.
 * Off by default, and Flat turns it off rather than running it with
 * nothing to do. */
static bool    s_toneOn = false;
static int32_t s_toneGB = 4096, s_toneGM = 4096, s_toneGT = 4096;
static int32_t s_toneA1 = 1233, s_toneA2 = 14334;
static uint32_t s_toneRate = 0;
static int32_t s_lp1L, s_lp1R, s_lp2L, s_lp2R;

/* -12dB to +12dB in Q12. Written out rather than computed: there is no
 * floating point on this processor worth spending on twenty-five
 * constants. */
static const uint16_t kToneGain[25] = {
     1029,  1154,  1295,  1453,  1631,  1830,  2053,  2303,  2584,
     2900,  3254,  3651,  4096,  4596,  5157,  5786,  6492,  7284,
     8173,  9170, 10289, 11544, 12953, 14533, 16306,
};

static int32_t ToneGain(int db)
{
    if (db < -12) db = -12;
    if (db >  12) db =  12;
    return kToneGain[db + 12];
}

/* Under the lock, like the resampler beside it: these are the tone
 * stage's gains and its filter history, and the pump reads all of them
 * while it runs. Set from the UI thread without it, a preset change
 * landing mid-block gave one channel the old gain and the other the new,
 * over a history that had been zeroed underneath both - a click rather
 * than the smooth change it looks like from the Sound page.
 *
 * Bounded where the resampler's race was not: no pointer moves and no
 * array grows, so the worst of it was always audible rather than out of
 * bounds. Locking it is still the cheaper answer than reasoning about
 * which of the six writes can be torn. */
void Dsp_SetTone(int bassDb, int midDb, int trebleDb)
{
    DSP_LOCK();

    s_toneGB = ToneGain(bassDb);
    s_toneGM = ToneGain(midDb);
    s_toneGT = ToneGain(trebleDb);
    s_toneOn = (bassDb || midDb || trebleDb);

    s_lp1L = s_lp1R = s_lp2L = s_lp2R = 0;
    s_toneRate = 0;                     /* re-read the rate on the next block */

    DSP_UNLOCK();
}

bool Dsp_ToneActive(void) { return s_toneOn; }

/* A plain lowpass across the top of the band.
 *
 * Not a tone control - that is the Sound page, and this composes with
 * it. This is for the case where something high and thin is riding on
 * the music and the cause is not in the audio at all: interference
 * picked up after the samples were correct, a decoder artefact that
 * cannot be tuned out, a source that was always hissy. A first-order
 * lowpass will not remove any of those cleanly, and it does not pretend
 * to - it takes the whole top of the band down, noise and cymbals
 * together, and whether that trade is worth it is something only the
 * person listening can say.
 *
 * One pole, the same shape the tone stage uses, so it costs a multiply
 * and an add per sample per channel and nothing else. Off is a genuine
 * bypass. */
static int32_t s_cutA = 0;          /* Q15; zero means off */
static uint32_t s_cutHz = 0, s_cutRate = 0;
static int32_t s_cutL, s_cutR;

/* ---- output shaping: the noise filter and the enhancer -------------
 *
 * Two opt-in effects that share one crossover, which is why they are
 * written together: the band split is most of the per-sample cost and
 * doing it once serves both. Both are off by default and the whole stage
 * returns immediately when they are, so a player nobody has switched
 * them on in pays nothing at all.
 *
 * They are on the Test page rather than in Setup because both cost
 * processor on a machine that has been measured not to have much spare,
 * and because what they do is a matter of taste rather than of the
 * player working properly.
 *
 * The crossover is a single pole at about 3.6kHz - a shift rather than a
 * multiply, so it is two adds. That is gentle for a filter but it is the
 * right shape here: neither effect wants a clean split, they want to
 * know roughly which half of the spectrum they are looking at.
 */
#ifndef DSP_SHAPE_STOPS
#define DSP_SHAPE_STOPS 7
#endif

/* Where the expander stops leaning, as a sixteen-bit amplitude.
 *
 * Music peaks near full scale; tape and encoder noise sit around -66 to
 * -36dBFS, which is the range these cover. Below the threshold the gain
 * falls one for one with the level, so a sound 10dB under comes out
 * 20dB under - a 2:1 downward expander rather than a gate, because a
 * gate chatters on anything hovering near its threshold and chops the
 * tails off reverb. */
static const int32_t kNoiseThreshold[DSP_SHAPE_STOPS] =
    { 0, 16, 33, 65, 130, 260, 519 };

/* And how much synthesised harmonic the enhancer mixes back, in Q16. */
static const int32_t kEnhanceAmount[DSP_SHAPE_STOPS] =
    { 0, 6554, 13107, 19661, 26214, 39322, 52429 };

static int     s_nfLevel = 0;          /* 0 = off */
static int     s_exLevel = 0;          /* 0 = off */
static int32_t s_nfRecip = 0;          /* 1/threshold, Q24, from the level */

/* Per-channel filter state. Reset wherever the resampler is, because the
 * same moments matter: a seek or a new track must not carry the previous
 * audio's envelope into the first block of the next. */
static int32_t s_shLp[2], s_shLp2[2], s_nfEnv[2], s_exDc[2];

/* What the expander is currently doing, smoothed, so the row can show
 * it. Q16, 65536 meaning it is not pulling anything down. */
static int32_t s_nfShown = 65536;

static void ResetShaping(void)
{
    s_shLp[0] = s_shLp[1] = 0;
    s_shLp2[0] = s_shLp2[1] = 0;
    s_nfEnv[0] = s_nfEnv[1] = 0;
    s_exDc[0] = s_exDc[1] = 0;
    s_nfShown = 65536;
}

void Dsp_SetNoiseFilter(int level)
{
    if (level < 0) level = 0;
    if (level >= DSP_SHAPE_STOPS) level = DSP_SHAPE_STOPS - 1;

    DSP_LOCK();
    s_nfLevel = level;
    /* The reciprocal once here rather than a divide per sample: the
     * ARM9 has no divider and this is the only division the stage would
     * otherwise need. Q24 so that a threshold-sized envelope comes back
     * out as exactly unity in Q16. */
    s_nfRecip = level ? ((int32_t)1 << 24) / kNoiseThreshold[level] : 0;
    if (!level) s_nfShown = 65536;
    DSP_UNLOCK();
}

void Dsp_SetEnhance(int level)
{
    if (level < 0) level = 0;
    if (level >= DSP_SHAPE_STOPS) level = DSP_SHAPE_STOPS - 1;
    DSP_LOCK();
    s_exLevel = level;
    DSP_UNLOCK();
}

int Dsp_NoiseFilter(void) { return s_nfLevel; }
int Dsp_Enhance(void)     { return s_exLevel; }
int Dsp_ShapeStops(void)  { return DSP_SHAPE_STOPS; }

/* How far the expander is pulling the top end down right now, in whole
 * decibels, so the row can say whether it is doing anything. Six per
 * halving, interpolated across the last one. */
int Dsp_NoiseCutDb(void)
{
    int32_t g = s_nfShown;
    if (!s_nfLevel || g >= 65536) return 0;

    int db = 0;
    while (g < 32768 && db > -60) { g <<= 1; db -= 6; }
    db -= (int)((6 * (65536 - g)) / 32768);
    return db < -60 ? -60 : db;
}

/* Both effects over one block of interleaved stereo.
 *
 * Costed to be skippable: the test at the top is the whole price when
 * neither is on, and neither is on unless somebody went to the Test page
 * and moved a slider. */
static void ApplyShaping(int16_t *buf, uint32_t frames)
{
    if ((!s_nfLevel && !s_exLevel) || frames == 0) return;

    const int32_t thr    = kNoiseThreshold[s_nfLevel];
    const int32_t recip  = s_nfRecip;
    const int32_t amount = kEnhanceAmount[s_exLevel];
    int32_t worst = 65536;

    for (unsigned c = 0; c < 2; c++) {
        int32_t lp = s_shLp[c], lp2 = s_shLp2[c], env = s_nfEnv[c];
        int32_t dc = s_exDc[c];

        for (uint32_t i = 0; i < frames; i++) {
            const int32_t x = buf[i * 2 + c];

            /* The split, and a second, slower pole that leaves a middle
             * band between them for the enhancer to work from. */
            lp  += (x  - lp)  >> 1;      /* ~3.6kHz */
            lp2 += (lp - lp2) >> 4;      /* ~340Hz  */

            int32_t hi = x - lp;
            if (hi >  32767) hi =  32767;
            if (hi < -32767) hi = -32767;

            if (s_nfLevel) {
                const int32_t a = hi < 0 ? -hi : hi;

                /* Fast up, slow down: the attack has to catch a cymbal
                 * before it is over, the release has to not breathe. */
                env += (a > env) ? ((a - env) >> 3) : ((a - env) >> 11);

                int32_t e = env > thr ? thr : env;
                int32_t g = (e * recip) >> 8;        /* Q16, <= 65536 */

                /* A floor rather than silence: a passage that mutes
                 * completely sounds more broken than one that is merely
                 * quiet. */
                if (g < 6554) g = 6554;              /* -20dB */
                if (g > 65536) g = 65536;
                if (g < worst) worst = g;

                hi = (hi * g) >> 16;
            }

            if (s_exLevel) {
                /* Harmonics made from the middle band, so that what they
                 * add lands in the top one.
                 *
                 * A true square, not the signed one. x*|x| keeps the
                 * sign and so keeps the period, which makes odd
                 * harmonics and - overwhelmingly - more of the
                 * fundamental: measured, it simply turned the slider
                 * into a midrange volume control, doubling a 3kHz tone
                 * while adding nothing at 6kHz. Squaring halves the
                 * period, which is what puts energy an octave up.
                 *
                 * It also makes the result positive everywhere, so it
                 * carries a large DC term that has to come back off or
                 * the effect is an offset rather than a harmonic. A slow
                 * pole tracks it. */
                const int32_t mid = lp - lp2;
                const int32_t sq  = (mid * mid) >> 15;
                dc += (sq - dc) >> 6;
                hi += ((sq - dc) * amount) >> 16;
            }

            int32_t y = lp + hi;
            if (y >  32767) y =  32767;
            if (y < -32768) y = -32768;
            buf[i * 2 + c] = (int16_t)y;
        }

        s_shLp[c] = lp; s_shLp2[c] = lp2; s_nfEnv[c] = env; s_exDc[c] = dc;
    }

    /* Eased toward what the block actually did, so the readout settles
     * instead of flickering between blocks. */
    s_nfShown += (worst - s_nfShown) >> 2;
}

void Dsp_SetTrebleCut(unsigned hz)
{
    DSP_LOCK();                     /* the pump reads all three */
    s_cutHz = hz;
    s_cutRate = 0;                  /* recompute against the live rate */
    s_cutL = s_cutR = 0;
    DSP_UNLOCK();
}

unsigned Dsp_TrebleCut(void) { return s_cutHz; }

static void ApplyTrebleCut(int16_t *buf, uint32_t frames)
{
    if (s_cutHz == 0 || frames == 0) return;

    const uint32_t rate = Audio_OutputRate();
    if (rate != s_cutRate) {
        s_cutRate = rate;
        /* a = 1 - exp(-2*pi*fc/fs), near enough as 2*pi*fc/fs for the
         * corners on offer, which are all well under a fifth of the
         * rate. Clamped so a silly pairing cannot make it unstable. */
        int64_t a = ((int64_t)s_cutHz * 411774) / (int64_t)rate;  /* 2pi in Q16 */
        a = (a * 32768) >> 16;
        if (a > 32768) a = 32768;
        if (a < 1) a = 1;
        s_cutA = (int32_t)a;
    }

    const int32_t a = s_cutA;
    int32_t l = s_cutL, r = s_cutR;

    for (uint32_t i = 0; i < frames; i++) {
        l += ((buf[i * 2 + 0] - l) * a) >> 15;
        r += ((buf[i * 2 + 1] - r) * a) >> 15;
        buf[i * 2 + 0] = ClampS16(l);
        buf[i * 2 + 1] = ClampS16(r);
    }

    s_cutL = l; s_cutR = r;
}

/* Shapes one block of finished audio, in place.
 *
 * After the resampler, so it runs once per output sample whatever the
 * rate ladder is doing, and before the ring, so nothing downstream has
 * to know about it. */
static void ApplyTone(int16_t *buf, uint32_t frames)
{
    if (!s_toneOn || frames == 0) return;

    const uint32_t rate = Audio_OutputRate();
    if (rate != s_toneRate) {
        s_toneRate = rate;
        s_toneA1 = kToneCoef[0].a1;
        s_toneA2 = kToneCoef[0].a2;
        for (unsigned i = 0; i < sizeof(kToneCoef) / sizeof(kToneCoef[0]); i++)
            if (kToneCoef[i].rate == rate) {
                s_toneA1 = kToneCoef[i].a1;
                s_toneA2 = kToneCoef[i].a2;
                break;
            }
    }

    const int32_t a1 = s_toneA1, a2 = s_toneA2;
    const int32_t gb = s_toneGB, gm = s_toneGM, gt = s_toneGT;
    int32_t lp1L = s_lp1L, lp1R = s_lp1R, lp2L = s_lp2L, lp2R = s_lp2R;

    for (uint32_t i = 0; i < frames; i++) {
        const int32_t xl = buf[i * 2 + 0], xr = buf[i * 2 + 1];

        lp1L += ((xl - lp1L) * a1) >> 15;
        lp2L += ((xl - lp2L) * a2) >> 15;
        lp1R += ((xr - lp1R) * a1) >> 15;
        lp2R += ((xr - lp2R) * a2) >> 15;

        const int32_t yl = (lp1L * gb + (lp2L - lp1L) * gm
                            + (xl - lp2L) * gt) >> 12;
        const int32_t yr = (lp1R * gb + (lp2R - lp1R) * gm
                            + (xr - lp2R) * gt) >> 12;

        buf[i * 2 + 0] = ClampS16(yl);
        buf[i * 2 + 1] = ClampS16(yr);
    }

    s_lp1L = lp1L; s_lp1R = lp1R; s_lp2L = lp2L; s_lp2R = lp2R;
}

#ifdef ARM9
/* noinline as well as target("arm"): inlined into its Thumb caller, the
 * instruction-set attribute is simply dropped.
 *
 * And in ITCM, for the reason the coefficients are in DTCM. This is the
 * hottest loop in the program; held in tightly-coupled memory it fetches
 * in one cycle and stops competing with libmad for an 8KB instruction
 * cache - which is decode throughput, not drawing time. ITCM is 32KB and
 * the build was using two.
 *
 * This and the DTCM bank went out together once and that build showed a
 * black screen. DTCM has since gone in alone and boots, so this is the
 * remaining half and it goes in alone too. If a build carrying this one
 * fails to boot, this commit is the whole of it - revert it and the
 * player is back to a known-good state with the DTCM half intact. */
__attribute__((target("arm"), noinline))
#endif

uint32_t Dsp_ResampleFrame(const int16_t *left, const int16_t *right,
                          unsigned length)
{
    const uint64_t t0 = tickGetCount();
    const int taps = (int)s_taps;

    if (length > DSP_MAX_IN_SAMPLES) length = DSP_MAX_IN_SAMPLES;

    /* Append the new samples after whatever tail the previous frame left
     * behind, so the filter window can straddle the frame boundary. */
    if (s_workCount + length > RES_WORK_MAX)
        length = RES_WORK_MAX - s_workCount;

    /* Mono is folded here, before the filter, so the filter has one
     * channel to do rather than two. Folding it afterwards would save
     * nothing - the expensive part is already done by then. */
    if (s_mono) {
        for (unsigned i = 0; i < length; i++) {
            const int32_t l = left[i];
            const int32_t r = right ? right[i] : l;
            s_workL[s_workCount + i] = (int16_t)((l + r) / 2);
            s_workR[s_workCount + i] = s_workL[s_workCount + i];
        }
    } else {
        for (unsigned i = 0; i < length; i++) {
            const int16_t l = left[i];
            s_workL[s_workCount + i] = l;
            s_workR[s_workCount + i] = right ? right[i] : l;
        }
    }
    s_workCount += length;

    /* Nothing to resample.
     *
     * When the stream runs at the rate libmad is producing - half rate
     * on a 44.1kHz file into a 22050Hz stream, say - the filter would be
     * computing a weighted average of samples in order to arrive back at
     * the sample it started from. The whole stage disappears instead,
     * which is the largest saving available to it by a wide margin. */
    uint32_t outCount;

    if (s_resStep == (1u << 16)) {
        uint32_t out = s_workCount;
        if (out > DSP_MAX_OUT_FRAMES) out = DSP_MAX_OUT_FRAMES;

        /* The same headroom every other path applies, for the same
         * reason: a pass-through cannot overshoot and does not need it,
         * but without it this one setting would come out 2.2dB louder
         * than the rest, and louder is heard as better whatever it costs.
         * The test caught exactly that. */
        for (uint32_t i = 0; i < out; i++) {
            const int32_t l = ((int32_t)s_workL[i] * RES_LINEAR_GAIN) >> RES_COEF_BITS;
            const int32_t r = s_mono ? l
                            : (((int32_t)s_workR[i] * RES_LINEAR_GAIN) >> RES_COEF_BITS);
            s_outBuf[i * 2 + 0] = (int16_t)l;
            s_outBuf[i * 2 + 1] = (int16_t)r;
        }

        /* Position advanced as the filter would have advanced it, so the
         * trim below consumes exactly what was taken. Returning from here
         * instead would leave the work buffer never emptied, and one
         * frame later it would be full and accepting nothing. */
        s_resPos += (uint32_t)out << 16;
        outCount = out;
    } else {
        outCount = (taps == RES_TAPS_NONE) ? ResampleRunNearest()
                 : (taps == RES_TAPS_RAW)  ? ResampleRunLinear()
                 : (taps == RES_TAPS_LITE) ? ResampleRun(RES_TAPS_LITE)
                 : (taps == RES_TAPS_FAST) ? ResampleRun(RES_TAPS_FAST)
                 : (taps == RES_TAPS_LOW)  ? ResampleRun(RES_TAPS_LOW)
                                           : ResampleRun(RES_TAPS_MAX);
    }

    /* Drop everything the filter window has moved past, keeping the few
     * samples the next window still needs.
     *
     * Clamped, because the position can legitimately end up past the end
     * of the buffer. The linear path stops when base + 2 exceeds what it
     * has, so base can be workCount - 2 with a fraction just under one -
     * and it has already added the step by then. Above 65536Hz in the
     * source the step exceeds 2, so that lands beyond workCount: at 96kHz
     * it is 2.93, and consumed came out one greater than the count.
     *
     * `keep` is unsigned, so one too many became four billion and the
     * memmove below read the whole address space. The FIR paths never hit
     * this - their guard reserves `taps` samples, and four is already
     * more than the largest step - so it took a 96kHz file played on the
     * Raw setting to find, which is exactly the pair in the test now.
     *
     * The subtraction replaces `s_resPos &= 0xFFFF` and is the same thing
     * whenever consumed was not clamped. Where it was, it keeps the
     * overshoot instead of discarding it, so the next window resumes at
     * the position the step actually reached rather than a fraction of a
     * sample behind it. */
    unsigned consumed = s_resPos >> 16;
    if (consumed > s_workCount) consumed = s_workCount;

    if (consumed > 0) {
        unsigned keep = s_workCount - consumed;
        memmove(s_workL, &s_workL[consumed], keep * sizeof(int16_t));
        memmove(s_workR, &s_workR[consumed], keep * sizeof(int16_t));
        s_workCount = keep;
        s_resPos -= (uint32_t)consumed << 16;
    }

    /* The visualizer's copy, and only when something is going to look at it. */
    if (s_wantSamples) {
        unsigned n = length < DSP_MAX_IN_SAMPLES ? length : DSP_MAX_IN_SAMPLES;
        for (unsigned i = 0; i < n; i++) {
            s_lastFrame[i * 2 + 0] = left[i];
            s_lastFrame[i * 2 + 1] = right ? right[i] : left[i];
        }
        s_lastFrameCount = (int)n;
    } else {
        s_lastFrameCount = 0;
    }

    /* Resampler load: ticks spent in this stage against the duration of the
     * audio it produced, averaged over half a second of output. */
    s_resTicks += tickGetCount() - t0;
    s_loadFrames += outCount;
    if (s_loadFrames >= Audio_OutputRate() / 2) {
        const uint64_t realTicks =
            ((uint64_t)s_loadFrames * TICK_FREQ) / Audio_OutputRate();
        if (realTicks)
            s_resPct = (uint32_t)((s_resTicks * 100u) / realTicks);
        s_resTicks = 0;
        s_loadFrames = 0;
    }

    return outCount;
}


/* ------------------------------------------------------------------ */

static void ApplyResampleMode(int mode)
{
    unsigned wantTaps;
    float wantRolloff;

    /* Six phase bits for the cheap modes, eight for the rest. The bank is
     * phases * taps * 2 bytes, so this is what actually makes Fast and
     * Lite small enough to share a 4KB cache with the decoder - 1024 and
     * 512 bytes against 4096 - and it costs noise rather than aliasing. */
    unsigned wantBits = (mode == RESAMPLE_RAW || mode == RESAMPLE_LITE ||
                         mode == RESAMPLE_FAST) ? 6 : RES_PHASE_BITS;

    switch (mode) {
        /* Eight taps only earns its place with the passband pulled well
         * in. At the usual 0.90 it rejects a 20kHz tone by just 17dB,
         * which is worse than anything else on offer for a saving under
         * one percent - the wrong trade in both directions. At 0.60 the
         * same eight taps reach -34dB, better than the twelve-tap default
         * manages, and cost less. What it gives up is treble: everything
         * above about 10kHz starts coming down. */
        /* Rolloff is meaningless for the linear path - it builds no
         * coefficients - but it still has to differ from every other
         * mode's pair, or SetResampleMode's "nothing changed" early-out
         * would decline to switch between two modes that share taps. */
        /* Nothing at all: the nearest sample, no arithmetic. Its rolloff
         * has to differ from every other mode's for the same reason the
         * linear path's does - the early-out below compares the pair. */
        case RESAMPLE_NONE:  wantTaps = RES_TAPS_NONE; wantRolloff = -1.0f; break;
        case RESAMPLE_RAW:   wantTaps = RES_TAPS_RAW;  wantRolloff = 0.0f;  break;

        /* Four taps cannot be made steep, so the passband comes in
         * further still than Fast's - the same trade as the comment
         * above, one step harder. */
        case RESAMPLE_LITE:  wantTaps = RES_TAPS_LITE; wantRolloff = 0.50f; break;
        case RESAMPLE_FAST:  wantTaps = RES_TAPS_FAST; wantRolloff = 0.60f; break;
        case RESAMPLE_CLEAN: wantTaps = RES_TAPS_LOW;  wantRolloff = 0.70f; break;
        case RESAMPLE_BEST:  wantTaps = RES_TAPS_MAX;  wantRolloff = 0.90f; break;
        default:             wantTaps = RES_TAPS_LOW;  wantRolloff = 0.90f; break;
    }

    /* Recorded before the early-out below, which compares the filter and
     * not the mode. */
    /* The reported mode follows the ceiling, not this - what is asked for
     * is what Setup should keep showing, even while the filter has been
     * stepped down under it. */
    s_resampleMode = (mode >= 0 && mode < RESAMPLE_MODES) ? mode : RESAMPLE_WIDE;

    if (wantBits > RES_PHASE_BITS) wantBits = RES_PHASE_BITS;

    /* Everything past here is the filter itself, so it runs under the
     * lock - the same lock, around the same two calls, that
     * Dsp_RateChanged and Dsp_SetUpsampleGuard already
     * take. This one did not, and it is the one that changes the shape
     * of the bank rather than just its contents.
     *
     * The pump indexes the bank with the live s_phaseBits, s_phases and
     * tap count, while which of the two buffers s_fir points at is only
     * decided later, inside BuildFirTable. So between publishing the new
     * numbers and repointing the pointer the two disagreed, and a worker
     * that preempted in that window read the bank with the new geometry
     * out of the old buffer: stepping up from Fast to Best, that is 256
     * phases of 24 taps indexed into the 2KB DTCM buffer, ten kilobytes
     * past its end and into the same DTCM the main thread's stack lives
     * in, used as filter coefficients. Nothing is written there, so
     * nothing is corrupted - it comes out as noise, at whatever the
     * volume happens to be.
     *
     * And the worker is not a background thread at the moment it
     * matters: it boosts above the UI whenever the ring runs low, which
     * is exactly when somebody is on the Diagnostics page changing the
     * resampler.
     *
     * The early-out is inside too: it compares s_phases, which is the
     * shared state this is protecting.
     *
     * Not called with the lock held. Its one caller is the public
     * setter, and calico's mutex is not recursive. */
    DSP_LOCK();

    if (wantTaps == s_tapsWanted && wantRolloff == s_rolloffWanted &&
        (1u << wantBits) == s_phases) { DSP_UNLOCK(); return; }

    s_tapsWanted = wantTaps;
    s_rolloffWanted = wantRolloff;
    s_taps = wantTaps;
    s_rolloff = wantRolloff;
    s_phaseBits = wantBits;
    s_phases = 1u << wantBits;

    /* Force a rebuild, and restart the filter history: the window length
     * just changed, so the samples held over from the old one no longer
     * line up with it. */
    s_firRate = 0;
    if (s_configured) {
        Dsp_ConfigureInner(s_resInRate ? s_resInRate : Audio_OutputRate());
        Dsp_Reset();
    }

    DSP_UNLOCK();
}

void Dsp_SetResampleMode(int mode)
{
    ApplyResampleMode(mode);
}

void Dsp_SetHighQuality(bool high)
{
    Dsp_SetResampleMode(high ? RESAMPLE_BEST : RESAMPLE_WIDE);
}

int Dsp_ResampleMode(void)
{
    return s_resampleMode;
}

/* ---- module glue ------------------------------------------------- */

void Dsp_SetLockHooks(void (*lock)(void), void (*unlock)(void))
{
    s_lockFn = lock;
    s_unlockFn = unlock;
}

int16_t *Dsp_Out(void) { return s_outBuf; }

unsigned Dsp_MaxOutFrames(void) { return s_maxOutPerFrame; }

const int16_t *Dsp_LastFrame(int *outCount)
{
    *outCount = s_lastFrameCount;
    return s_lastFrame;
}

bool Dsp_Mono(void) { return s_mono; }

/* Resampler's share of real time, averaged over half a second of output. */
uint32_t Dsp_LoadResamplePercent(void) { return s_resPct; }

void Dsp_ApplyEffects(int16_t *buf, uint32_t frames)
{
    ApplyTone(buf, frames);
    ApplyTrebleCut(buf, frames);
    ApplyShaping(buf, frames);
}

void Dsp_ResetFilters(void)
{
    s_lp1L = s_lp1R = s_lp2L = s_lp2R = 0;
    s_cutL = s_cutR = 0;
    ResetShaping();
}

void Dsp_Configure(uint32_t inputRate, unsigned maxInFrames)
{
    if (maxInFrames) s_maxInFrames = maxInFrames;
    Dsp_ConfigureInner(inputRate);
}

