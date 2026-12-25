#ifndef DSXP_DECODER_BACKEND_H
#define DSXP_DECODER_BACKEND_H

#include <stdbool.h>
#include <stdint.h>

/* Interface between the generic playback engine (decoder.c) and a
 * codec backend (decoder_mp3.c, decoder_flac.c, decoder_vorbis.c).
 *
 * A backend decodes one codec frame per decodeFrame() call and hands the
 * PCM to the engine via DecoderCore_Emit(); the engine owns the resampler
 * (dsp.c), the ring buffer (audio.c), the worker thread, seeking
 * bookkeeping and position reporting, so a new format only has to turn
 * bytes into int16 PCM and answer "how long is this file" / "jump to t".
 *
 * All backend calls happen under the decoder lock (DecoderCore_Lock) or
 * from the decode worker, exactly as with the MP3 engine. */

typedef struct DecoderBackend {
    const char *name;

    /* Opens `path`, parses stream headers and tags. Must call
     * DecoderCore_SetStreamInfo() once the sample rate / channel count
     * are known. Returns false when the file is not this format or
     * cannot be opened. */
    bool (*open)(const char *path);

    /* Releases the file and all decoder state. */
    void (*close)(void);

    /* Decodes one codec frame. PCM is handed over with
     * DecoderCore_Emit(left, right, n) - possibly in several chunks for
     * formats with large blocks (FLAC). Returns false when the stream is
     * exhausted or unrecoverable. */
    bool (*decodeFrame)(void);

    /* Repositions the stream to `ms`. The engine has already reset the
     * ring, the resampler and the effect filters; the backend only has
     * to move the file/codec position. */
    void (*seekToMs)(uint32_t ms);

    /* Total length in ms, and whether that figure is exact. */
    uint32_t (*totalMs)(void);
    bool     (*durationExact)(void);

    /* Stream properties, valid after open(). Filled in by the backend
     * directly. */
    uint32_t sampleRate;
    uint32_t bitrate;        /* bits per second, 0 when not meaningful */
    int      channels;
    bool     vbr;

    /* Tag title/artist for the display, or NULL/empty. Borrowed. */
    const char *(*title)(void);
    const char *(*artist)(void);

    /* Optional: called when the engine engages "relief" because the
     * decoder cannot keep up. MP3 drops to half rate; others may lower
     * the resampler a step. May be NULL. */
    void (*setRelief)(bool on);

    /* Sustained-heavy decoder (Opus): decode cost per second of audio is
     * close to what the DSi CPU can sustain, so the worker must run at
     * urgent priority the whole time a track is open - not only when the
     * ring runs low. With the adaptive boost alone the worker idles
     * whenever the (large) ring is full, which is exactly when Opus needs
     * its CPU. */
    bool sustainedHeavy;
} DecoderBackend;

/* ---- engine core hooks used by backends (implemented in decoder.c) --- */

void DecoderCore_Lock(void);
void DecoderCore_Unlock(void);

/* Hands one block of PCM at the current stream rate to the engine: it is
 * resampled to the output rate, run through the output effects and pushed
 * into the audio ring. */
void DecoderCore_Emit(const int16_t *left, const int16_t *right, unsigned n);

/* Tells the engine the stream's sample rate (and the max input block size,
 * used to bound the resampler's per-block output estimate). Call on open
 * and whenever the rate changes. */
void DecoderCore_SetStreamInfo(uint32_t sampleRate, int channels,
                               unsigned maxInFrames);

/* Marks the backend's input as exhausted; the engine reports "finished" once
 * the ring has drained. */
void DecoderCore_SetDecodeDone(void);

bool DecoderCore_IsOpen(void);

/* The active backend (NULL when idle). */
extern const DecoderBackend *Decoder_CurrentBackend(void);

/* Registered backends. */
extern DecoderBackend Mp3Backend;
extern DecoderBackend FlacBackend;
extern DecoderBackend VorbisBackend;
extern DecoderBackend OpusBackend;

#endif /* DSXP_DECODER_BACKEND_H */
