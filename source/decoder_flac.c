/* FLAC backend for the generic decoder engine (decoder.c), built on
 * dr_flac (single-header, public domain - libs/dr_libs/dr_flac.h).
 *
 * dr_flac decodes to 32-bit PCM internally and converts to s16 for us
 * (drflac_read_pcm_frames_s16), which is exactly what the shared dsp
 * module wants. Its LPC stage uses 64-bit multiplies; on the DSi's ARM9E
 * at 134MHz that is software but cheap enough - FLAC at 44.1kHz stereo
 * typically needs well under half the CPU of a 320kbps MP3, so there is
 * headroom for the resampler.
 *
 * Cover art (PICTURE metadata blocks) is deliberately not decoded here
 * yet - the MP3 path has the JPEG thumbnail pipeline, FLAC/Vorbis can
 * share it later. Duration and seeking are exact: FLAC's STREAMINFO
 * carries the total PCM frame count and dr_flac seeks via the seektable.
 */

#include "decoder_backend.h"
#include "decoder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DR_FLAC_IMPLEMENTATION
#include "dr_flac.h"

/* Input block handed to the engine per decodeFrame() call. Kept well
 * under dsp.c's DSP_MAX_IN_SAMPLES so the resampler work buffer holds it
 * with room for the filter tail. */
#define FLAC_CHUNK_FRAMES 4096

static drflac *flac_flac = NULL;
static char flac_title[64], flac_artist[64];
static uint32_t flac_totalMs = 0;

/* Interleaved s16 read buffer, then split into planes for the engine. */
static int16_t flac_interleaved[FLAC_CHUNK_FRAMES * 2];
static int16_t flac_planeL[FLAC_CHUNK_FRAMES];
static int16_t flac_planeR[FLAC_CHUNK_FRAMES];

/* Vorbis comments arrive as "KEY=value" strings; keep TITLE and ARTIST. */
static void OnMeta(void *user, drflac_metadata *meta)
{
    (void)user;
    if (meta->type != DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT) return;

    drflac_vorbis_comment_iterator it;
    drflac_init_vorbis_comment_iterator(&it, meta->data.vorbis_comment.commentCount,
                                        meta->data.vorbis_comment.pComments);
    for (;;) {
        drflac_uint32 len = 0;
        const char *c = drflac_next_vorbis_comment(&it, &len);
        if (!c) break;

        if (len > 6 && strncasecmp(c, "TITLE=", 6) == 0) {
            size_t n = len - 6; if (n > sizeof(flac_title) - 1) n = sizeof(flac_title) - 1;
            memcpy(flac_title, c + 6, n); flac_title[n] = '\0';
        } else if (len > 7 && strncasecmp(c, "ARTIST=", 7) == 0) {
            size_t n = len - 7; if (n > sizeof(flac_artist) - 1) n = sizeof(flac_artist) - 1;
            memcpy(flac_artist, c + 7, n); flac_artist[n] = '\0';
        }
    }
}

static bool Flac_Open(const char *path)
{
    /* Cleared before opening: the metadata callback runs during open. */
    flac_title[0] = flac_artist[0] = '\0';
    flac_flac = drflac_open_file_with_metadata(path, OnMeta, NULL, NULL);
    if (!flac_flac) return false;

    uint32_t rate = flac_flac->sampleRate;
    int channels = flac_flac->channels;
    if (!rate || channels < 1 || channels > 2) {
        drflac_close(flac_flac);
        flac_flac = NULL;
        return false;
    }

    /* Exact length from STREAMINFO. */
    if (rate && flac_flac->totalPCMFrameCount)
        flac_totalMs = (uint32_t)((flac_flac->totalPCMFrameCount * 1000ull) / rate);
    else
        flac_totalMs = 0;

    /* Approximate bitrate from file size and duration, for the info row. */
    FILE *f = fopen(path, "rb");
    uint32_t bitrate = 0;
    if (f) {
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fclose(f);
        if (size > 0 && flac_totalMs)
            bitrate = (uint32_t)(((uint64_t)size * 8 * 1000) / flac_totalMs);
    }

    FlacBackend.sampleRate = rate;
    FlacBackend.channels = channels;
    FlacBackend.bitrate = bitrate;
    FlacBackend.vbr = false;

    unsigned maxBlock = flac_flac->maxBlockSizeInPCMFrames;
    if (maxBlock > FLAC_CHUNK_FRAMES) maxBlock = FLAC_CHUNK_FRAMES;

    DecoderCore_SetStreamInfo(rate, channels, maxBlock);
    return true;
}

static void Flac_Close(void)
{
    if (flac_flac) {
        drflac_close(flac_flac);
        flac_flac = NULL;
    }
    flac_totalMs = 0;
}

static bool Flac_DecodeFrame(void)
{
    if (!flac_flac) return false;

    drflac_uint64 got = drflac_read_pcm_frames_s16(flac_flac, FLAC_CHUNK_FRAMES,
                                                     flac_interleaved);
    if (got == 0)
        return false;   /* EOF or unrecoverable: engine marks decode done */

    const int ch = flac_flac->channels;
    const drflac_uint64 n = got;
    if (ch == 2) {
        for (drflac_uint64 i = 0; i < n; i++) {
            flac_planeL[i] = flac_interleaved[i * 2 + 0];
            flac_planeR[i] = flac_interleaved[i * 2 + 1];
        }
        DecoderCore_Emit(flac_planeL, flac_planeR, (unsigned)n);
    } else {
        for (drflac_uint64 i = 0; i < n; i++)
            flac_planeL[i] = flac_interleaved[i];
        DecoderCore_Emit(flac_planeL, NULL, (unsigned)n);
    }
    return true;
}

static void Flac_SeekToMs(uint32_t ms)
{
    if (!flac_flac || !flac_flac->sampleRate) return;
    drflac_uint64 frame = ((drflac_uint64)ms * flac_flac->sampleRate) / 1000ull;
    if (flac_flac->totalPCMFrameCount && frame > flac_flac->totalPCMFrameCount)
        frame = flac_flac->totalPCMFrameCount;
    drflac_seek_to_pcm_frame(flac_flac, frame);
}

static uint32_t Flac_TotalMs(void) { return flac_totalMs; }
static bool Flac_DurationExact(void) { return flac_totalMs != 0; }
static const char *Flac_Title(void)  { return flac_title[0] ? flac_title : NULL; }
static const char *Flac_Artist(void) { return flac_artist[0] ? flac_artist : NULL; }

DecoderBackend FlacBackend = {
    .name = "flac",
    .open = Flac_Open,
    .close = Flac_Close,
    .decodeFrame = Flac_DecodeFrame,
    .seekToMs = Flac_SeekToMs,
    .totalMs = Flac_TotalMs,
    .durationExact = Flac_DurationExact,
    .sampleRate = 0, .bitrate = 0, .channels = 2, .vbr = false,
    .title = Flac_Title,
    .artist = Flac_Artist,
    .setRelief = NULL,
};
