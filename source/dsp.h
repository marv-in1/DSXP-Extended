#ifndef DSXP_DSP_H
#define DSXP_DSP_H

#include <stdbool.h>
#include <stdint.h>

/* Shared output-side DSP: the polyphase resampler that brings any
 * decoder's PCM to AUDIO_OUT_RATE, plus the tone / treble-cut / noise
 * shaping stages that run on the resampled signal.
 *
 * This module is format-agnostic: it takes interleaved-channel int16
 * PCM at the source rate and produces interleaved stereo at the output
 * rate. Every decoder backend (MP3, FLAC, Vorbis, ...) feeds it
 * through Dsp_ResampleFrame().
 *
 * Output is resampled to AUDIO_OUT_RATE (32768 Hz), which is maxmod's
 * documented ceiling on this hardware. */

/* Resampler operating points, ordered by cost (cheapest first), which is
 * also the order they appear on the Test page. */
enum {
    RESAMPLE_NONE = 0,   /*  nothing: the nearest sample, no arithmetic */
    RESAMPLE_RAW,        /*  no filter, 2-point linear interpolation */
    RESAMPLE_LITE,       /*  4 taps to  8.2kHz */
    RESAMPLE_FAST,       /*  8 taps to  9.8kHz, 20kHz alias at -34 dB */
    RESAMPLE_WIDE,       /* 12 taps to 14.7kHz, 20kHz alias at -25 dB */
    RESAMPLE_CLEAN,      /* 12 taps to 11.5kHz, 20kHz alias at -52 dB */
    RESAMPLE_BEST,       /* 24 taps to 14.7kHz, 20kHz alias at -73 dB */
    RESAMPLE_MODES
};

/* Worst case output frames from one input block after resampling. The
 * backends size their input blocks, the core uses this to decide whether
 * the ring has room before committing to a decode. */
#define DSP_MAX_OUT_FRAMES 4800

/* Resets the resampler's stream state (position, history) without
 * touching the filter table. Called on track open and on seek. */
void Dsp_Reset(void);

/* (Re)builds the filter for `inputRate` and sets the max input block
 * size `maxInFrames` (used to bound the per-block output estimate). */
void Dsp_Configure(uint32_t inputRate, unsigned maxInFrames);

/* Resamples one block of PCM at the configured input rate. `left` may
 * equal `right` for mono. Returns the number of output frames, which
 * are in Dsp_Out() as interleaved stereo. */
uint32_t Dsp_ResampleFrame(const int16_t *left, const int16_t *right,
                          unsigned length);

/* The output of the last Dsp_ResampleFrame call. */
int16_t *Dsp_Out(void);

/* Runs the tone / treble-cut / shaping stages over a block, in place. */
void Dsp_ApplyEffects(int16_t *buf, uint32_t frames);

/* Clears the filters' memory (tone, cut, shaping) - a seek must not carry
 * a click across. Does not touch the resampler history. */
void Dsp_ResetFilters(void);

/* The output stream's rate changed: rebuild the filter for the new
 * ratio. */
void Dsp_RateChanged(void);

/* Most recent input block, at the file's own rate, for the visualizer.
 * Valid until the next Dsp_ResampleFrame. */
const int16_t *Dsp_LastFrame(int *outCount);

void     Dsp_SetWantSamples(bool want);
void     Dsp_SetMono(bool mono);
bool     Dsp_Mono(void);

void     Dsp_SetResampleMode(int mode);
int      Dsp_ResampleMode(void);
void     Dsp_SetHighQuality(bool high);

void     Dsp_SetUpsampleGuard(bool on);
bool     Dsp_UpsampleGuard(void);

void     Dsp_SetTone(int bassDb, int midDb, int trebleDb);
bool     Dsp_ToneActive(void);

void     Dsp_SetTrebleCut(unsigned hz);
unsigned Dsp_TrebleCut(void);

#define DSP_SHAPE_STOPS 7
void     Dsp_SetNoiseFilter(int level);
void     Dsp_SetEnhance(int level);
int      Dsp_NoiseFilter(void);
int      Dsp_Enhance(void);
int      Dsp_ShapeStops(void);
int      Dsp_NoiseCutDb(void);

/* Resampler's share of real time, averaged over half a second of output. */
uint32_t Dsp_LoadResamplePercent(void);

/* Upper bound on output frames one input block of `maxInFrames` can
 * produce at `inputRate`. */
unsigned Dsp_MaxOutFrames(void);

/* Lock hooks: the core installs its decoder lock here so the mode
 * setters can rebuild the filter table safely. On the host the hooks
 * are NULL and locking is a no-op (the tests are single-threaded but
 * do check for recursive locking via the core's own guard). */
void Dsp_SetLockHooks(void (*lock)(void), void (*unlock)(void));

#endif /* DSXP_DSP_H */
