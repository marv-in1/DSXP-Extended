#include "decoder.h"

#include <nds.h>

#include <stdio.h>
#include <string.h>

#include "audio.h"
#include "decoder_mp3.h"
#include "net.h"
#include "dsp.h"

/* ------------------------------------------------------------------ *
 *  Format dispatch                                                   *
 * ------------------------------------------------------------------ *
 *
 * The format is decided by the file's contents, not its extension: the
 * browser lists extensions, but what decodes is decided from the first
 * bytes. "fLaC" is FLAC, "OggS" is an Ogg container (Vorbis inside), and
 * anything else goes to the MP3 backend, which skips ID3 tags and
 * syncs on MPEG frame headers itself - so a mis-named file still plays
 * as what it is.
 *
 * MP3 keeps its own engine (decoder_mp3.c) - the facade forwards to it
 * unchanged. Every other format runs on the generic engine below,
 * which shares dsp.c (resampler + effects) and audio.c (ring) with it.
 */

static const DecoderBackend *g_backend = NULL;   /* NULL = idle */
static bool g_isMp3 = false;                       /* MP3 uses its own engine */

/* ---- generic engine state (non-MP3 formats) ----------------------- */

static bool  g_opened = false;
static bool  g_finished = false;
static bool  g_decodeDone = false;
static bool  g_scrubbing = false;
static uint32_t g_scrubTargetMs = 0;
static volatile bool g_seekPending = false;
static volatile bool g_resuming = false;
static uint32_t g_baseMs = 0;
static uint32_t g_seekUs = 0;

/* worker boost bookkeeping, same policy as the MP3 engine */
static bool     g_workerBoosted = false;
static uint32_t g_boostCount = 0;
static uint64_t g_boostSince = 0;
static uint64_t g_boostBlockUntil = 0;
static bool     g_reliefOn = false;
static uint32_t g_reliefCount = 0;
static uint64_t g_reliefEasySince = 0;

#define BOOST_ON_BELOW  4096u
#define BOOST_OFF_ABOVE 6144u
#define BOOST_MAX_TICKS   (TICK_FREQ / 2)
#define BOOST_COOLDOWN    (TICK_FREQ / 20)
#define RELIEF_RELEASE_TICKS (TICK_FREQ * 4)
#define PREFILL_FRAMES       4096u
#define RESUME_READY_FRAMES  8192u

#define GEN_MAX_FRAMES_PER_PUMP 8
#define GEN_BUDGET_NORMAL_US 2500
#define GEN_MAX_ATTEMPTS 32

#ifdef ARM9
#include <calico.h>
static Mutex  g_lock;
static Thread g_worker;
static bool   g_workerRunning = false;

#define WORKER_PRIO_IDLE   (MAIN_THREAD_PRIO + 4)
#define WORKER_PRIO_URGENT (MAIN_THREAD_PRIO - 1)

/* 64KB: fixed-point libopus (VAR_ARRAYS) uses a deep stack in SILK
 * decode; sized from the largest frame the decoder can take. */
alignas(8) static uint8_t g_workerStack[64 * 1024];

#define DEC_LOCK()   mutexLock(&g_lock)
#define DEC_UNLOCK() mutexUnlock(&g_lock)
#else
static int g_lockDepth = 0;
static void GenLockHost(const char *where)
{
    if (++g_lockDepth > 1) {
        fprintf(stderr, "generic decoder lock taken recursively at %s\n", where);
        abort();
    }
}
#define DEC_LOCK()   GenLockHost(__func__)
#define DEC_UNLOCK() (--g_lockDepth)
#endif

/* ---- core hooks used by backends -------------------------------- */

void DecoderCore_Lock(void)   { DEC_LOCK(); }
void DecoderCore_Unlock(void) { DEC_UNLOCK(); }
bool DecoderCore_IsOpen(void) { return g_opened; }
const DecoderBackend *Decoder_CurrentBackend(void) { return g_backend; }

void DecoderCore_SetStreamInfo(uint32_t sampleRate, int channels,
                                unsigned maxInFrames)
{
    (void)channels;
    Dsp_Configure(sampleRate, maxInFrames);
}

void DecoderCore_Emit(const int16_t *left, const int16_t *right, unsigned n)
{
    if (!n) return;
    uint32_t out = Dsp_ResampleFrame(left, right, n);
    if (out) {
        Dsp_ApplyEffects(Dsp_Out(), out);
        Audio_Write(Dsp_Out(), out);
    }
}

void DecoderCore_SetDecodeDone(void) { g_decodeDone = true; }

/* ---- generic pump ------------------------------------------------ */

static bool GenPumpLocked(int maxFrames)
{
    if (!g_opened || !g_backend) return false;

    bool urgent = Audio_QueuedFrames() < BOOST_ON_BELOW;
    uint64_t deadline = tickGetCount() +
                        ((uint64_t)TICK_FREQ * GEN_BUDGET_NORMAL_US) / 1000000u;

    int decoded = 0, attempts = 0;

    while (!g_decodeDone && decoded < maxFrames && attempts < GEN_MAX_ATTEMPTS) {
        attempts++;

        if (Audio_FreeFrames() < Dsp_MaxOutFrames())
            break;

        if (!urgent && decoded > 0 && tickGetCount() >= deadline)
            break;

        if (!g_backend->decodeFrame()) {
            g_decodeDone = true;
            break;
        }

        decoded++;
    }

    if (g_decodeDone && Audio_QueuedFrames() == 0)
        return false;

    return true;
}

static void GenSeekLocked(uint32_t ms)
{
    if (!g_opened || !g_backend) return;

    uint32_t total = g_backend->totalMs();
    if (total && ms > total) ms = total;

    g_backend->seekToMs(ms);

    g_decodeDone = false;
    Dsp_Reset();
    Dsp_ResetFilters();
    Audio_Reset();
    g_baseMs = ms;
    g_finished = false;
}

#ifdef ARM9
static int GenWorker(void *arg)
{
    (void)arg;

    for (;;) {
        bool worked = false;
        uint32_t queued = Audio_QueuedFrames();

        /* Sustained-heavy backends (Opus) boost earlier and stand down
         * later. Forcing urgent priority for the whole track was tried and
         * reverted: a decoder that never yields starves the main thread and
         * the console appears to freeze completely. Cheaper decode
         * (resampler mode) is the right lever for Opus, not priority. */
        bool heavy = g_backend && g_backend->sustainedHeavy && g_opened &&
                     !g_finished;
        const uint32_t onBelow  = heavy ? 16384u : BOOST_ON_BELOW;
        const uint32_t offAbove = heavy ? 24576u : BOOST_OFF_ABOVE;
        if (g_scrubbing || g_resuming) {
            if (g_workerBoosted) {
                g_workerBoosted = false;
                threadSetPrio(&g_worker, WORKER_PRIO_IDLE);
            }
        } else if (!g_workerBoosted && queued < onBelow &&
                   tickGetCount() >= g_boostBlockUntil) {
            g_workerBoosted = true;
            g_boostCount++;
            g_boostSince = tickGetCount();
            threadSetPrio(&g_worker, WORKER_PRIO_URGENT);
        } else if (g_workerBoosted && queued > offAbove) {
            g_workerBoosted = false;
            threadSetPrio(&g_worker, WORKER_PRIO_IDLE);
        } else if (g_workerBoosted &&
                   tickGetCount() - g_boostSince > BOOST_MAX_TICKS) {
            g_workerBoosted = false;
            g_boostBlockUntil = tickGetCount() + BOOST_COOLDOWN;
            threadSetPrio(&g_worker, WORKER_PRIO_IDLE);

            /* Relief: make the work smaller, not just re-prioritise it.
             * For non-MP3 formats that means stepping the resampler down a
             * quality level (via the backend hook if it has one, else by
             * lowering the resample mode directly). */
            if (!g_reliefOn) {
                g_reliefOn = true;
                g_reliefCount++;
                if (g_backend->setRelief) g_backend->setRelief(true);
                else {
                    int m = Dsp_ResampleMode();
                    if (m > RESAMPLE_FAST) Dsp_SetResampleMode(m - 1);
                }
            }
        }

        if (g_reliefOn) {
            if (queued > BOOST_OFF_ABOVE * 2) {
                if (!g_reliefEasySince) g_reliefEasySince = tickGetCount();
                else if (tickGetCount() - g_reliefEasySince > RELIEF_RELEASE_TICKS) {
                    g_reliefOn = false;
                    g_reliefEasySince = 0;
                    if (g_backend->setRelief) g_backend->setRelief(false);
                    else Dsp_SetResampleMode(
                        (g_backend && g_backend->sustainedHeavy)
                            ? RESAMPLE_FAST : RESAMPLE_BEST);
                }
            } else {
                g_reliefEasySince = 0;
            }
        }

        if (g_scrubbing) {
            threadSleep(2000);
            continue;
        }

        Decoder_RunPendingSeek();

        if (g_resuming && Audio_QueuedFrames() >= RESUME_READY_FRAMES) {
            g_resuming = false;
            Audio_SetMuted(false);
        }

        /* MP3 keeps its own engine (Mp3Decoder_*): its pump takes DEC_LOCK
         * itself, so it must run outside the lock the generic path uses. */
        if (g_isMp3 || g_backend == &Mp3Backend) {
            if (Mp3Decoder_IsOpen() && !Mp3Decoder_Finished() &&
                Audio_FreeFrames() >= Dsp_MaxOutFrames()) {
                Mp3Decoder_Pump();
                worked = true;
            }
        } else {
            DEC_LOCK();
            if (g_opened && !g_finished) {
                if (g_decodeDone) {
                    if (Audio_QueuedFrames() == 0) g_finished = true;
                } else if (Audio_FreeFrames() >= Dsp_MaxOutFrames()) {
                    if (!GenPumpLocked(1)) g_finished = true;
                    worked = true;
                }
            }
            DEC_UNLOCK();
        }

        if (!worked)
            threadSleep(2000);
    }
    return 0;
}
#endif

/* ------------------------------------------------------------------ *
 *  Public facade                                                     *
 * ------------------------------------------------------------------ */

bool Decoder_Open(const char *path)
{
    Decoder_Close();

    /* Sniff the contents: the extension is only what the browser lists. */
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    /* 64 bytes: the Ogg codec magic ("OpusHead" / "\x01vorbis") sits in
     * the first page's first packet, up to offset ~28+. */
    unsigned char magic[64] = {0};
    size_t got = fread(magic, 1, sizeof(magic), f);
    fclose(f);
    (void)got;

    const DecoderBackend *be = NULL;
    if (memcmp(magic, "fLaC", 4) == 0)
        be = &FlacBackend;
    else if (memcmp(magic, "OggS", 4) == 0) {
        /* Ogg container: Opus and Vorbis share it. The codec is named in
         * the first page's first packet: "OpusHead" vs "\x01vorbis". */
        if (memmem(magic, got, "OpusHead", 8))
            be = &OpusBackend;
        else
            be = &VorbisBackend;
    }

    if (!be) {
        /* MP3 (with or without an ID3v2 tag in front). */
        g_isMp3 = true;
        g_backend = &Mp3Backend;
        bool ok = Mp3Decoder_Open(path);
        if (ok) Audio_SetRingFrames(AUDIO_RING_FRAMES);   /* ring empty now */
        return ok;
    }

    g_isMp3 = false;
    g_backend = be;

    DEC_LOCK();
    g_finished = false;
    g_opened = false;
    g_decodeDone = false;
    g_scrubbing = false;
    g_seekPending = false;
    g_resuming = false;
    g_baseMs = 0;
    g_workerBoosted = false;
    g_boostSince = tickGetCount();
    g_boostBlockUntil = 0;
    g_reliefOn = false;
    g_reliefCount = 0;
    g_reliefEasySince = 0;

    bool ok = be->open(path);
    if (ok) {
        g_opened = true;
        Dsp_Reset();
        Audio_Reset();
        /* Opus is the one format whose decode can lag realtime on the DSi
         * CPU, so it alone gets the doubled ring (2 s instead of 1 s).
         * After Audio_Reset the ring is empty, so resizing is allowed. */
        Audio_SetRingFrames(be == &OpusBackend ? AUDIO_RING_FRAMES_MAX
                                              : AUDIO_RING_FRAMES);
        /* Opus decodes at 48 kHz and is near the DSi CPU's limit; the
         * 24-tap best resampler is a large share of the per-frame cost.
         * Start Opus on the 8-tap fast resampler - the relief mechanism
         * can still step further down if the ring runs dry. */
        if (be == &OpusBackend) Dsp_SetResampleMode(RESAMPLE_FAST);
    } else {
        g_backend = NULL;
    }
    DEC_UNLOCK();
    return ok;
}

bool Decoder_OpenStream(StreamBuf *sb)
{
    Decoder_Close();
    if (!sb) return false;
    g_isMp3 = true;
    g_backend = &Mp3Backend;
    bool ok = Mp3Decoder_OpenStream(sb);
    if (ok) Audio_SetRingFrames(AUDIO_RING_FRAMES);
    return ok;
}

bool Decoder_IsStream(void)
{
    return g_isMp3 && g_backend == &Mp3Backend && Mp3Decoder_IsStream();
}

void Decoder_Close(void)
{
    if (g_isMp3 || (g_backend == &Mp3Backend)) {
        Mp3Decoder_Close();
        g_backend = NULL;
        g_isMp3 = false;
        return;
    }
    if (!g_backend) return;

    DEC_LOCK();
    g_opened = false;
    g_finished = false;
    g_backend->close();
    g_backend = NULL;
    DEC_UNLOCK();
}

bool Decoder_IsOpen(void)
{
    return (!g_backend || g_isMp3) ? Mp3Decoder_IsOpen() : g_opened;
}

bool Decoder_Pump(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_Pump();
    DEC_LOCK();
    bool more = GenPumpLocked(GEN_MAX_FRAMES_PER_PUMP);
    DEC_UNLOCK();
    if (!more) g_finished = true;
    return more;
}

bool Decoder_PumpIfIdle(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_PumpIfIdle();
#ifdef ARM9
    return g_opened && !g_finished;
#else
    DEC_LOCK();
    bool more = GenPumpLocked(2);
    DEC_UNLOCK();
    if (!more) g_finished = true;
    return more;
#endif
}

void Decoder_StartWorker(void)
{
    if (g_isMp3) { Mp3Decoder_StartWorker(); return; }
#ifdef ARM9
    if (g_workerRunning) return;
    g_workerRunning = true;
    threadPrepare(&g_worker, GenWorker, NULL,
                  &g_workerStack[sizeof(g_workerStack)], WORKER_PRIO_IDLE);
    threadStart(&g_worker);
#endif
}

bool Decoder_Finished(void)
{
    return (!g_backend || g_isMp3) ? Mp3Decoder_Finished() : g_finished;
}

bool     Decoder_ReliefActive(void) { return (!g_backend || g_isMp3) ? Mp3Decoder_ReliefActive() : g_reliefOn; }
uint32_t Decoder_ReliefCount(void)  { return (!g_backend || g_isMp3) ? Mp3Decoder_ReliefCount() : g_reliefCount; }

bool Decoder_IsCatchingUp(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_IsCatchingUp();
#ifdef ARM9
    return g_workerBoosted;
#else
    return false;
#endif
}

uint32_t Decoder_CatchUpCount(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_CatchUpCount();
#ifdef ARM9
    return g_boostCount;
#else
    return 0;
#endif
}

void Decoder_ResetCatchUpCount(void)
{
    if (g_isMp3) { Mp3Decoder_ResetCatchUpCount(); return; }
#ifdef ARM9
    g_boostCount = 0;
#endif
}

uint32_t Decoder_SeekUs(void)
{
    return (!g_backend || g_isMp3) ? Mp3Decoder_SeekUs() : g_seekUs;
}

uint32_t Decoder_ElapsedMs(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_ElapsedMs();
    if (!g_opened) return 0;
    if (g_scrubbing || g_seekPending) return g_scrubTargetMs;
    return g_baseMs + (uint32_t)(((uint64_t)Audio_PlayedFrames() * 1000) / Audio_OutputRate());
}

void Decoder_Prefill(void)
{
    if (g_isMp3) { Mp3Decoder_Prefill(); return; }
    if (!g_opened) return;

    /* Opus decodes slower than realtime on the DSi CPU, so it starts with a
     * 3 s cushion (98304 frames @ 32768 Hz) instead of the usual ring/8:
     * playback begins about three seconds after the file is clicked,
     * with enough buffer that a slow stretch does not empty it. */
    const uint32_t target = (g_backend == &OpusBackend)
                                ? 98304u : Audio_RingFrames() / 8;
#ifdef ARM9
    for (int guard = 0; guard < 1200; guard++) {
        if (Audio_QueuedFrames() >= target) break;
        if (g_decodeDone || g_finished) break;
        threadSleep(1000);
    }
#else
    for (int guard = 0; guard < 400; guard++) {
        if (Audio_QueuedFrames() >= target) break;
        if (!Decoder_Pump()) break;
        if (g_decodeDone) break;
    }
#endif
}

uint32_t Decoder_TotalMs(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_TotalMs();
    return (g_opened && g_backend) ? g_backend->totalMs() : 0;
}

bool Decoder_DurationIsExact(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_DurationIsExact();
    return (g_opened && g_backend) ? g_backend->durationExact() : false;
}

uint32_t Decoder_SampleRate(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_SampleRate();
    return (g_opened && g_backend) ? g_backend->sampleRate : 0;
}

uint32_t Decoder_BitrateKbps(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_BitrateKbps();
    return (g_opened && g_backend) ? g_backend->bitrate / 1000 : 0;
}

int Decoder_Channels(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_Channels();
    return (g_opened && g_backend) ? g_backend->channels : 0;
}

bool Decoder_IsVbr(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_IsVbr();
    return (g_opened && g_backend) ? g_backend->vbr : false;
}

void Decoder_SeekToMs(uint32_t ms)
{
    if (g_isMp3) { Mp3Decoder_SeekToMs(ms); return; }
    if (!g_opened) return;

    if (g_scrubbing) {
        uint32_t total = Decoder_TotalMs();
        if (total && ms > total) ms = total;
        g_scrubTargetMs = ms;
        return;
    }

    DEC_LOCK();
    g_finished = false;
    GenSeekLocked(ms);
    DEC_UNLOCK();

    if (!g_scrubbing) Decoder_Prefill();
}

bool Decoder_IsScrubbing(void)
{
    return (!g_backend || g_isMp3) ? Mp3Decoder_IsScrubbing() : g_scrubbing;
}

void Decoder_RunPendingSeek(void)
{
    if (g_isMp3) { Mp3Decoder_RunPendingSeek(); return; }
    if (!g_seekPending) return;

#ifdef ARM9
    uint64_t t0 = tickGetCount();
#endif
    DEC_LOCK();
    GenSeekLocked(g_scrubTargetMs);
    g_seekPending = false;
    DEC_UNLOCK();
#ifdef ARM9
    g_seekUs = (uint32_t)(((tickGetCount() - t0) * 1000000u) / TICK_FREQ);
#endif
}

void Decoder_SetScrubbing(bool on)
{
    if (g_isMp3) { Mp3Decoder_SetScrubbing(on); return; }
    if (on == g_scrubbing) return;

    if (on)
        g_scrubTargetMs = Decoder_ElapsedMs();

    g_scrubbing = on;

    if (on) Audio_SetMuted(true);
    if (!on && g_opened) {
        g_seekPending = true;
        g_resuming = true;
    }
}

void Decoder_SeekBy(int32_t deltaMs)
{
    if (!Decoder_IsOpen()) return;
    int64_t target = (int64_t)Decoder_ElapsedMs() + deltaMs;
    if (target < 0) target = 0;
    Decoder_SeekToMs((uint32_t)target);
}

const int16_t *Decoder_LastFrameSamples(int *outFrameCount)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_LastFrameSamples(outFrameCount);
    return Dsp_LastFrame(outFrameCount);
}

const char *Decoder_Title(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_Title();
    const char *t = (g_opened && g_backend && g_backend->title) ? g_backend->title() : NULL;
    return t ? t : "";
}

const char *Decoder_Artist(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_Artist();
    const char *a = (g_opened && g_backend && g_backend->artist) ? g_backend->artist() : NULL;
    return a ? a : "";
}

/* ---- DSP-owned settings: both engines share dsp.c, so these always
 *      go straight to the dsp module. ---- */

void     Decoder_SetResampleMode(int mode)   { Dsp_SetResampleMode(mode); }
int      Decoder_ResampleMode(void)            { return Dsp_ResampleMode(); }
void     Decoder_SetHighQuality(bool high)   { Dsp_SetHighQuality(high); }
void     Decoder_SetUpsampleGuard(bool on)    { Dsp_SetUpsampleGuard(on); }
bool     Decoder_UpsampleGuard(void)          { return Dsp_UpsampleGuard(); }
void     Decoder_RateChanged(void)           { Dsp_RateChanged(); }
void     Decoder_SetMono(bool mono)           { Dsp_SetMono(mono); }
void     Decoder_SetWantSamples(bool want)   { Dsp_SetWantSamples(want); }
void     Decoder_SetTone(int b, int m, int t) { Dsp_SetTone(b, m, t); }
bool     Decoder_ToneActive(void)           { return Dsp_ToneActive(); }
void     Decoder_SetTrebleCut(unsigned hz)    { Dsp_SetTrebleCut(hz); }
unsigned Decoder_TrebleCut(void)            { return Dsp_TrebleCut(); }
void     Decoder_SetNoiseFilter(int level)   { Dsp_SetNoiseFilter(level); }
void     Decoder_SetEnhance(int level)      { Dsp_SetEnhance(level); }
int      Decoder_NoiseFilter(void)           { return Dsp_NoiseFilter(); }
int      Decoder_Enhance(void)              { return Dsp_Enhance(); }
int      Decoder_ShapeStops(void)           { return Dsp_ShapeStops(); }
int      Decoder_NoiseCutDb(void)            { return Dsp_NoiseCutDb(); }

uint32_t Decoder_LoadPercent(void)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_LoadPercent();
    return Dsp_LoadResamplePercent();
}

void Decoder_LoadSplit(uint32_t *mad, uint32_t *synth, uint32_t *resample)
{
    if (g_isMp3) { Mp3Decoder_LoadSplit(mad, synth, resample); return; }
    /* the generic engine has no separate huffman/synthesis stages */
    *mad = 0; *synth = 0; *resample = Dsp_LoadResamplePercent();
}

/* ---- MP3-only features: forwarded when MP3 is active, no-op otherwise */

void Decoder_SetHalfRate(bool on)      { if (!g_backend || g_isMp3) Mp3Decoder_SetHalfRate(on); }
void Decoder_SetIgnoreCrc(bool on)     { if (!g_backend || g_isMp3) Mp3Decoder_SetIgnoreCrc(on); }
void Decoder_SetFastWindow(bool on)    { if (!g_backend || g_isMp3) Mp3Decoder_SetFastWindow(on); }
bool Decoder_FastWindow(void)           { return (!g_backend || g_isMp3) ? Mp3Decoder_FastWindow() : false; }
void Decoder_SetReadChunk(unsigned b)  { if (!g_backend || g_isMp3) Mp3Decoder_SetReadChunk(b); }
unsigned Decoder_ReadChunk(void)       { return (!g_backend || g_isMp3) ? Mp3Decoder_ReadChunk() : 0; }

void Decoder_SetWantArt(bool want)    { if (!g_backend || g_isMp3) Mp3Decoder_SetWantArt(want); }
bool Decoder_LoadArtNow(void)           { return (!g_backend || g_isMp3) ? Mp3Decoder_LoadArtNow() : false; }
const uint16_t *Decoder_Art(int *w, int *h)
{
    if (!g_backend || g_isMp3) return Mp3Decoder_Art(w, h);
    if (w) *w = 0;
    if (h) *h = 0;
    return NULL;
}
uint32_t Decoder_ArtGeneration(void)  { return (!g_backend || g_isMp3) ? Mp3Decoder_ArtGeneration() : 0; }
void Decoder_GetArtReport(DecoderArtReport *out)
{
    if (g_isMp3) { Mp3Decoder_GetArtReport(out); return; }
    if (out) memset(out, 0, sizeof(*out));
}
void Decoder_SetArtPace(int pace)         { if (!g_backend || g_isMp3) Mp3Decoder_SetArtPace(pace); }
void Decoder_SetArtBudgetMs(uint32_t ms)   { if (!g_backend || g_isMp3) Mp3Decoder_SetArtBudgetMs(ms); }
