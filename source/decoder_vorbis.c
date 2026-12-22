/* Ogg Vorbis backend for the generic decoder engine (decoder.c), built on
 * Tremor (libvorbisidec, the fixed-point integer Vorbis decoder - vendored
 * in libs/tremor, built by tools/build_tremor.sh).
 *
 * Tremor is the right choice for this target: it is integer-only, needs no
 * floating point and a fraction of libvorbis's RAM, and it decodes 44.1kHz
 * stereo comfortably within the DSi's 134MHz ARM9E budget (roughly a third
 * to a half of the CPU, leaving headroom for the resampler). Duration and
 * seeking are sample-exact via ov_pcm_total / ov_pcm_seek.
 *
 * Cover art (METADATA_BLOCK_PICTURE vorbis comments, base64) is not
 * decoded yet - same as FLAC; the JPEG thumbnail pipeline in the MP3 path
 * can be shared later.
 */

#include "decoder_backend.h"
#include "decoder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ivorbisfile.h>

/* Frames per decodeFrame() call; bounded well below dsp.c's
 * DSP_MAX_IN_SAMPLES. */
#define VORBIS_CHUNK_FRAMES 4096

static OggVorbis_File vorbis_vf;
static bool vorbis_vfOpen = false;
static FILE *vorbis_file = NULL;
static char vorbis_title[64], vorbis_artist[64];
static uint32_t vorbis_totalMs = 0;

static int16_t vorbis_interleaved[VORBIS_CHUNK_FRAMES * 2];
static int16_t vorbis_planeL[VORBIS_CHUNK_FRAMES];
static int16_t vorbis_planeR[VORBIS_CHUNK_FRAMES];

/* ---- ov_callbacks over a plain FILE* ----------------------------- */

static size_t Vorbis_Read(void *ptr, size_t size, size_t nmemb, void *datasource)
{
    return fread(ptr, size, nmemb, (FILE *)datasource);
}

static int Vorbis_Seek(void *datasource, ogg_int64_t offset, int whence)
{
    return fseek((FILE *)datasource, (long)offset, whence);
}

static int Vorbis_CloseCb(void *datasource)
{
    return fclose((FILE *)datasource);
}

static long Vorbis_Tell(void *datasource)
{
    return ftell((FILE *)datasource);
}

static void ParseComments(void)
{
    vorbis_comment *vc = ov_comment(&vorbis_vf, -1);
    if (!vc) return;

    for (int i = 0; i < vc->comments; i++) {
        const char *c = vc->user_comments[i];
        int len = vc->comment_lengths[i];
        if (!c || len <= 0) continue;

        if (len > 6 && strncasecmp(c, "TITLE=", 6) == 0) {
            int n = len - 6; if (n > (int)sizeof(vorbis_title) - 1) n = sizeof(vorbis_title) - 1;
            memcpy(vorbis_title, c + 6, n); vorbis_title[n] = '\0';
        } else if (len > 7 && strncasecmp(c, "ARTIST=", 7) == 0) {
            int n = len - 7; if (n > (int)sizeof(vorbis_artist) - 1) n = sizeof(vorbis_artist) - 1;
            memcpy(vorbis_artist, c + 7, n); vorbis_artist[n] = '\0';
        }
    }
}

static bool Vorbis_Open(const char *path)
{
    vorbis_title[0] = vorbis_artist[0] = '\0';
    vorbis_file = fopen(path, "rb");
    if (!vorbis_file) return false;

    ov_callbacks cb = {
        .read_func  = Vorbis_Read,
        .seek_func  = Vorbis_Seek,
        .close_func = Vorbis_CloseCb,
        .tell_func  = Vorbis_Tell,
    };

    if (ov_open_callbacks(vorbis_file, &vorbis_vf, NULL, 0, cb) < 0) {
        fclose(vorbis_file);
        vorbis_file = NULL;
        return false;
    }
    vorbis_vfOpen = true;

    vorbis_info *vi = ov_info(&vorbis_vf, -1);
    if (!vi || !vi->rate || vi->channels < 1 || vi->channels > 2) {
        ov_clear(&vorbis_vf);
        vorbis_vfOpen = false;
        return false;
    }

    ParseComments();

    ogg_int64_t total = ov_pcm_total(&vorbis_vf, -1);
    if (vi->rate && total > 0)
        vorbis_totalMs = (uint32_t)((total * 1000ll) / vi->rate);
    else
        vorbis_totalMs = 0;

    VorbisBackend.sampleRate = vi->rate;
    VorbisBackend.channels = vi->channels;
    VorbisBackend.bitrate = vi->bitrate_nominal ? (uint32_t)vi->bitrate_nominal : 0;
    VorbisBackend.vbr = true;

    DecoderCore_SetStreamInfo(vi->rate, vi->channels, VORBIS_CHUNK_FRAMES);
    return true;
}

static void Vorbis_Close(void)
{
    if (vorbis_vfOpen) {
        ov_clear(&vorbis_vf);    /* also closes vorbis_file via the close callback */
        vorbis_vfOpen = false;
        vorbis_file = NULL;
    } else if (vorbis_file) {
        fclose(vorbis_file);
        vorbis_file = NULL;
    }
    vorbis_totalMs = 0;
}

static bool Vorbis_DecodeFrame(void)
{
    if (!vorbis_vfOpen) return false;

    int bitstream = 0;
    long got = ov_read(&vorbis_vf, (char *)vorbis_interleaved,
                       VORBIS_CHUNK_FRAMES * 2 * 2, &bitstream);
    if (got == 0)
        return false;                       /* EOF */
    if (got < 0) {
        if (got == OV_HOLE || got == OV_EBADLINK)
            return true;                    /* recoverable: keep going */
        return false;                       /* unrecoverable */
    }

    const int ch = VorbisBackend.channels;
    const unsigned frames = (unsigned)(got / (2 * ch));
    if (frames == 0)
        return true;

    if (ch == 2) {
        for (unsigned i = 0; i < frames; i++) {
            vorbis_planeL[i] = vorbis_interleaved[i * 2 + 0];
            vorbis_planeR[i] = vorbis_interleaved[i * 2 + 1];
        }
        DecoderCore_Emit(vorbis_planeL, vorbis_planeR, frames);
    } else {
        for (unsigned i = 0; i < frames; i++)
            vorbis_planeL[i] = vorbis_interleaved[i];
        DecoderCore_Emit(vorbis_planeL, NULL, frames);
    }
    return true;
}

static void Vorbis_SeekToMs(uint32_t ms)
{
    if (!vorbis_vfOpen || !VorbisBackend.sampleRate) return;
    ogg_int64_t frame = ((ogg_int64_t)ms * VorbisBackend.sampleRate) / 1000ll;
    ogg_int64_t total = ov_pcm_total(&vorbis_vf, -1);
    if (total > 0 && frame > total) frame = total;
    ov_pcm_seek(&vorbis_vf, frame);
}

static uint32_t Vorbis_TotalMs(void) { return vorbis_totalMs; }
static bool Vorbis_DurationExact(void) { return vorbis_totalMs != 0; }
static const char *Vorbis_Title(void)  { return vorbis_title[0] ? vorbis_title : NULL; }
static const char *Vorbis_Artist(void) { return vorbis_artist[0] ? vorbis_artist : NULL; }

DecoderBackend VorbisBackend = {
    .name = "vorbis",
    .open = Vorbis_Open,
    .close = Vorbis_Close,
    .decodeFrame = Vorbis_DecodeFrame,
    .seekToMs = Vorbis_SeekToMs,
    .totalMs = Vorbis_TotalMs,
    .durationExact = Vorbis_DurationExact,
    .sampleRate = 0, .bitrate = 0, .channels = 2, .vbr = true,
    .title = Vorbis_Title,
    .artist = Vorbis_Artist,
    .setRelief = NULL,
};
