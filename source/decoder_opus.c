/* Ogg Opus backend for the generic decoder engine (decoder.c), built on
 * libopusfile + libopus in FIXED-POINT mode (vendored in libs/opus, built
 * by tools/build_opus.sh).
 *
 * libopus has no FPU requirement only in its fixed-point build, which is
 * what this uses: the ARM9E has no FPU and the float build would be
 * several times slower in software. Opus decodes to 48kHz regardless of
 * the source rate, so the shared resampler brings it down to 32768Hz.
 *
 * opusfile gives the same seekable-file API as vorbisfile (op_pcm_total /
 * op_pcm_seek are sample-exact at 48kHz), which is why this backend is a
 * near-mirror of decoder_vorbis.c. Title/artist come from the OpusTags.
 *
 * Honest cost note: fixed-point Opus is the most expensive decoder here.
 * On the DSi's 134MHz ARM9E, stereo music at moderate bitrates should
 * decode in real time, but high-bitrate/complex material can approach the
 * CPU limit - the engine's relief mechanism (resampler step-down) covers
 * that case instead of dropping audio. Watch the load% on the Test page.
 */

#include "decoder_backend.h"
#include "decoder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <opusfile.h>

/* Opus always decodes to 48kHz. */
#define OPUS_DECODE_RATE 48000

#define OPUS_CHUNK_FRAMES 4096

static OggOpusFile *opus_of = NULL;
static bool opus_open = false;
static FILE *opus_file = NULL;
static char opus_title[64], opus_artist[64];
static uint32_t opus_totalMs = 0;

static int16_t opus_interleaved[OPUS_CHUNK_FRAMES * 2];
static int16_t opus_planeL[OPUS_CHUNK_FRAMES];
static int16_t opus_planeR[OPUS_CHUNK_FRAMES];

/* ---- OpusFileCallbacks over a plain FILE* ------------------------ */

static int Opus_ReadCb(void *datasource, unsigned char *ptr, int nbytes)
{
    return (int)fread(ptr, 1, (size_t)nbytes, (FILE *)datasource);
}

static int Opus_SeekCb(void *datasource, opus_int64 offset, int whence)
{
    return fseek((FILE *)datasource, (long)offset, whence);
}

static int Opus_CloseCb(void *datasource)
{
    return fclose((FILE *)datasource);
}

static opus_int64 Opus_TellCb(void *datasource)
{
    return ftell((FILE *)datasource);
}

static void ParseTags(void)
{
    const OpusTags *tags = op_tags(opus_of, -1);
    if (!tags) return;

    for (int i = 0; i < tags->comments; i++) {
        const char *c = tags->user_comments[i];
        int len = tags->comment_lengths[i];
        if (!c || len <= 0) continue;

        if (len > 6 && strncasecmp(c, "TITLE=", 6) == 0) {
            int n = len - 6; if (n > (int)sizeof(opus_title) - 1) n = sizeof(opus_title) - 1;
            memcpy(opus_title, c + 6, n); opus_title[n] = '\0';
        } else if (len > 7 && strncasecmp(c, "ARTIST=", 7) == 0) {
            int n = len - 7; if (n > (int)sizeof(opus_artist) - 1) n = sizeof(opus_artist) - 1;
            memcpy(opus_artist, c + 7, n); opus_artist[n] = '\0';
        }
    }
}

static bool Opus_Open(const char *path)
{
    opus_title[0] = opus_artist[0] = '\0';
    opus_file = fopen(path, "rb");
    if (!opus_file) return false;

    OpusFileCallbacks cb = {
        .read  = Opus_ReadCb,
        .seek  = Opus_SeekCb,
        .close = Opus_CloseCb,
        .tell  = Opus_TellCb,
    };

    int err = 0;
    opus_of = op_open_callbacks(opus_file, &cb, NULL, 0, &err);
    if (!opus_of) {
        fclose(opus_file);
        opus_file = NULL;
        return false;
    }
    opus_open = true;

    const OpusHead *head = op_head(opus_of, -1);
    if (!head || head->channel_count < 1 || head->channel_count > 2) {
        op_free(opus_of);
        opus_open = false;
        return false;
    }

    ParseTags();

    opus_int64 total = op_pcm_total(opus_of, -1);   /* 48kHz samples/channel */
    if (total > 0)
        opus_totalMs = (uint32_t)((total * 1000ll) / OPUS_DECODE_RATE);
    else
        opus_totalMs = 0;

    /* Approximate bitrate from file size for the info row. */
    long size = 0;
    {
        FILE *f = fopen(path, "rb");
        if (f) { fseek(f, 0, SEEK_END); size = ftell(f); fclose(f); }
    }
    uint32_t bitrate = (size > 0 && opus_totalMs)
                     ? (uint32_t)(((uint64_t)size * 8 * 1000) / opus_totalMs) : 0;

    OpusBackend.sampleRate = OPUS_DECODE_RATE;
    OpusBackend.channels = head->channel_count;
    OpusBackend.bitrate = bitrate;
    OpusBackend.vbr = true;

    DecoderCore_SetStreamInfo(OPUS_DECODE_RATE, head->channel_count,
                              OPUS_CHUNK_FRAMES);
    return true;
}

static void Opus_Close(void)
{
    if (opus_open) {
        op_free(opus_of);    /* also closes opus_file via the close callback */
        opus_open = false;
        opus_file = NULL;
    } else if (opus_file) {
        fclose(opus_file);
        opus_file = NULL;
    }
    opus_totalMs = 0;
}

static bool Opus_DecodeFrame(void)
{
    if (!opus_open) return false;

    int li = 0;
    int got = op_read(opus_of, opus_interleaved, OPUS_CHUNK_FRAMES * 2, &li);
    if (got == 0)
        return false;                       /* EOF */
    if (got < 0)
        return true;                        /* hole/corrupt packet: skip on */

    const int ch = OpusBackend.channels;
    const unsigned frames = (unsigned)got;

    if (ch == 2) {
        for (unsigned i = 0; i < frames; i++) {
            opus_planeL[i] = opus_interleaved[i * 2 + 0];
            opus_planeR[i] = opus_interleaved[i * 2 + 1];
        }
        DecoderCore_Emit(opus_planeL, opus_planeR, frames);
    } else {
        for (unsigned i = 0; i < frames; i++)
            opus_planeL[i] = opus_interleaved[i];
        DecoderCore_Emit(opus_planeL, NULL, frames);
    }
    return true;
}

static void Opus_SeekToMs(uint32_t ms)
{
    if (!opus_open) return;
    opus_int64 frame = ((opus_int64)ms * OPUS_DECODE_RATE) / 1000ll;
    opus_int64 total = op_pcm_total(opus_of, -1);
    if (total > 0 && frame > total) frame = total;
    op_pcm_seek(opus_of, frame);
}

static uint32_t Opus_TotalMs(void) { return opus_totalMs; }
static bool Opus_DurationExact(void) { return opus_totalMs != 0; }
static const char *Opus_Title(void)  { return opus_title[0] ? opus_title : NULL; }
static const char *Opus_Artist(void) { return opus_artist[0] ? opus_artist : NULL; }

DecoderBackend OpusBackend = {
    .name = "opus",
    .open = Opus_Open,
    .close = Opus_Close,
    .decodeFrame = Opus_DecodeFrame,
    .seekToMs = Opus_SeekToMs,
    .totalMs = Opus_TotalMs,
    .durationExact = Opus_DurationExact,
    .sampleRate = 0, .bitrate = 0, .channels = 2, .vbr = true,
    .title = Opus_Title,
    .artist = Opus_Artist,
    .setRelief = NULL,
    .sustainedHeavy = true,
};
