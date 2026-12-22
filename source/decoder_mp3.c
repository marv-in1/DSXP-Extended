#include "decoder_mp3.h"
#include "decoder_backend.h"
#include "dsp.h"
#include "jpeg.h"

#include <nds.h>

#include <mad.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "net.h"

/* Input is read in 8KB bites. libmad also wants MAD_BUFFER_GUARD zero
 * bytes past the end of whatever we hand it, so its bit reader can look
 * ahead across the final frame boundary without a bounds check on every
 * bit - hence the oversized array. Skipping that is a real, if rare,
 * crash rather than a style point. */
/* Deliberately small, and it must stay that way.
 *
 * The obvious optimisation here is a bigger buffer: a 320 kbps frame is
 * 1044 bytes against 417 at 128 kbps, so this empties two and a half
 * times as often on high-bitrate files, and every refill is a card read
 * through DLDI - the slowest thing the decoder does. Going to 32KB does
 * cut the number of reads to a quarter.
 *
 * It also breaks playback, and the reason is worth keeping written down.
 * The refill happens inside the decoder lock and produces no audio while
 * it runs, so the read time is dead air the ring has to cover. DLDI reads
 * run somewhere around 100-500 KB/s depending on the card, which puts a
 * 32KB read at anywhere up to ~300ms against a ring that holds 500ms.
 * Fewer, larger stalls is the wrong trade when the buffer has to absorb
 * each one whole: 8KB stalls are comfortably swallowed, 32KB ones are not
 * and the mixer starves. Read frequency is not the constraint - worst-case
 * stall length is. */
/* The most the file buffer can hold. How much of it is actually asked
 * for per refill is a run-time setting - see Mp3Decoder_SetReadChunk. */
#define INPUT_BUFFER_SIZE (64 * 1024)

/* Eight, which is what the paragraph above concludes.
 *
 * It said 32KB "also breaks playback" and then defined the default as
 * 32KB, which is the state this shipped in. The runtime setter below
 * once had a row on the Test page and the row was removed; the constant
 * it had been overriding was left behind at the wrong value, so nothing
 * called the setter any more and every refill read four times what the
 * reasoning allows. At 249kbps that is a stall of up to a third of a
 * second arriving about once per second of audio - which is both the
 * starvation the comment predicts and, at that cadence, exactly what it
 * sounds like. */
#define INPUT_CHUNK_DEFAULT (8 * 1024)

/* How much of it a refill asks for; see Mp3Decoder_SetReadChunk. */
static size_t s_readChunk = INPUT_CHUNK_DEFAULT;

/* Worst case output frames from one MPEG frame after resampling: 1152
 * input samples (layer II) from an 8kHz MPEG 2.5 stream stretch to
 * 1152 * 32768/8000 = 4719 frames. Everything realistic is far smaller,
 * but the buffer has to survive the pathological case. */
#define MAX_OUT_FRAMES 4800

/* Max samples one decoded MPEG frame can produce per channel. libmad
 * hardcodes this as the size of mad_pcm.samples[]; it does not export a
 * constant for it. */
#define MAD_MAX_SAMPLES 1152

static struct mad_stream s_stream;
static struct mad_frame  s_frame;
static struct mad_synth  s_synth;

static unsigned char s_inputBuf[INPUT_BUFFER_SIZE + MAD_BUFFER_GUARD];
static int16_t s_pcmL[MAD_MAX_SAMPLES];
static int16_t s_pcmR[MAD_MAX_SAMPLES];
static FILE *s_file = NULL;

/* Stream mode (internet radio): when s_sb is set, all input comes from the
 * network ring buffer instead of a file. Seeking is then limited to the
 * buffered window, which is all libmad's refill pattern needs. */
static StreamBuf *s_sb = NULL;

static size_t io_read(void *p, size_t n)
{
#ifdef ARM9
    if (s_sb) return Stream_Read(s_sb, (uint8_t *)p, n);
#else
    (void)s_sb;
#endif
    return fread(p, 1, n, s_file);
}
static int io_seek(long pos, int whence)
{
#ifdef ARM9
    if (s_sb) return Stream_Seek(s_sb, pos, whence) ? 0 : -1;
#else
    (void)s_sb;
#endif
    return fseek(s_file, pos, whence);
}
static long io_tell(void)
{
#ifdef ARM9
    if (s_sb) return Stream_Tell(s_sb);
#else
    (void)s_sb;
#endif
    return ftell(s_file);
}
/* ---- decode worker -------------------------------------------------
 *
 * Everything that touches decoder state runs under s_lock. There are only
 * two parties: the worker thread, which holds it for the length of one
 * pump, and the main thread, which takes it to open, seek or close. The
 * ring buffer between the decoder and maxmod is untouched by this - it
 * was already single-producer/single-consumer and still is, the producer
 * has simply moved off the main thread. */
/* Absolute frame counts, not fractions of the ring.
 *
 * As fractions they tracked the ring size, so doubling the ring would
 * have doubled how much surplus a boost has to rebuild before it stands
 * down - making every episode twice as long to buy episodes that are
 * rarer. The point of the larger ring is more margin before boosting, not
 * a longer boost, and these are the levels that behaved well at 125ms and
 * 187ms of queued audio. */
#define BOOST_ON_BELOW  4096u   /* 125ms at 32768Hz */
#define BOOST_OFF_ABOVE 6144u   /* 187ms */

/* A refill has to fit in the audio that is left when things are already
 * going badly.
 *
 * The read happens under the decoder lock and produces nothing while it
 * runs, so its length is dead air the ring has to cover. The moment that
 * matters is not the comfortable one - it is when the ring has fallen to
 * the boost mark and the next refill still has to happen. If one read
 * can outlast what is left at that point, the mixer starves however the
 * priorities are arranged.
 *
 * Checked against the slowest DLDI speed the note at the top of this
 * file cites, because the fast cards were never the problem. Written as
 * an assertion so that raising the chunk size fails here, next to the
 * reasoning, rather than on somebody's card. */
#define SLOWEST_CARD_BYTES_PER_SEC (100u * 1024u)
_Static_assert(
    (INPUT_CHUNK_DEFAULT * 1000ull) / SLOWEST_CARD_BYTES_PER_SEC
        <= (BOOST_ON_BELOW * 1000ull) / AUDIO_OUT_RATE,
    "one refill can last longer than the audio left when the decoder "
    "boosts - the mixer will starve on a slow card");

/* How long the worker may hold priority over the UI before standing down
 * whether the ring recovered or not, and how long it must then stay down.
 *
 * The boost is a latch: on below 4096 frames, off above 6144. That works
 * when the decoder is faster than realtime and the ring is merely behind
 * - it catches up, crosses the upper mark, and lets go. It does not work
 * when the decoder is slower than realtime, because then the ring never
 * reaches the upper mark, the worker never lets go, and it sits above the
 * main thread forever. The console stops drawing and stops reading
 * buttons: the music you cannot keep up with is also the music you cannot
 * pause.
 *
 * A decoder that cannot keep up should stutter, not take the console with
 * it. So the boost is capped in time as well as by the ring, and the
 * cooldown after it is long enough for the main thread to actually do a
 * frame's work rather than being immediately preempted again. */
#define BOOST_MAX_TICKS   (TICK_FREQ / 2)      /* half a second held */
#define BOOST_COOLDOWN    (TICK_FREQ / 20)     /* 50ms yielded */

/* Relief: what to do about the stutter the cap above accepts.
 *
 * Standing down is right - a console that cannot be paused is worse than
 * one that skips - but on its own it only decides who gets the processor,
 * and the problem at that point is that there is not enough of it. So the
 * cap fires, the ring is still empty, fifty milliseconds go by
 * unprotected, the ring drains further, and the cap fires again: a cycle
 * of about half a second that is heard as a rasp repeating roughly twice
 * a second, for as long as the passage lasts.
 *
 * Measured, that is not a hypothetical. A 48kHz file holding 249kbps
 * across five seconds costs about 1.46 times a 44.1kHz CBR 192 that
 * plays perfectly - and half rate takes it to 0.66 of its own cost,
 * which is below the file that works. So the answer to "there is not
 * enough processor" is to need less of it, and only while it is true.
 *
 * Released on a real surplus held for several seconds, not the moment
 * the ring recovers: coming straight back up would re-enter the same
 * shortfall and swap one rasp for a wobble between two bandwidths. The
 * rate change costs a filter rebuild at each end, which is the other
 * reason not to do it often. */
#define RELIEF_RELEASE_TICKS (TICK_FREQ * 4)

/* And the same pair for a decoder that is not merely behind but slower
 * than the audio it produces.
 *
 * Boosting exists to let the decoder catch up. If a step costs more than
 * the audio it made, there is nothing to catch up to - the ring will
 * never reach the upper mark however long the worker holds priority, so
 * holding it only takes the console away from the person using it while
 * the sound breaks up anyway.
 *
 * Half and half rather than nine parts to one. The audio is going to
 * stutter either way; what this decides is whether the buttons still
 * work while it does. */
#define BOOST_LOST_HOLD   (TICK_FREQ / 10)     /* 100ms held */
#define BOOST_LOST_YIELD  (TICK_FREQ / 10)     /* 100ms yielded */
_Static_assert(BOOST_OFF_ABOVE < AUDIO_RING_FRAMES,
               "the boost could never stand down");

/* Also absolute, and for the same reason: how much has to be buffered
 * before a track starts and before a resume unmutes is a question about
 * milliseconds of audio, not about what fraction of the ring that is. */
#define PREFILL_FRAMES       4096u   /* 125ms */
#define RESUME_READY_FRAMES  8192u   /* 250ms */

/* Set while the decoder is being given less to do because it could not
 * keep up. Separate from s_halfRate, which is the user's own setting:
 * relief never engages on top of a rate cut that is already in force,
 * and never takes one away.
 *
 * Outside the worker's #ifdef even though only the worker engages it:
 * Mp3Decoder_Open clears it and the Test page reads it, and both of
 * those are built on the host where there is no worker at all. */
static bool     s_reliefOn = false;
static uint32_t s_reliefCount = 0;
static uint64_t s_reliefEasySince = 0;

/* The worker's priority boost, and the clock that turns a boost which
 * is not working into relief.
 *
 * Out here for the same reason as the three above, and it is the same
 * reason: Mp3Decoder_Open resets them, and Open is built on the host
 * where there is no worker. Left inside the worker's #ifdef, the reset
 * could not be written at all - which is how the clock came to survive
 * a track change and cut the next one's bandwidth. */
static bool     s_workerBoosted = false;
static uint32_t s_boostCount = 0;
static uint64_t s_boostSince = 0;     /* when the current boost started */
static uint64_t s_boostBlockUntil = 0;/* no boosting before this tick */

#ifdef ARM9
#include <calico.h>
static Mutex   s_lock;
static Thread  s_worker;
static bool    s_workerRunning = false;

/* The worker's two priorities.
 *
 * Below the UI while the buffer is comfortable, so decoding fills the
 * time the main thread spends blocked on vblank and never delays a
 * frame. Above the UI once the buffer is genuinely at risk, so it
 * preempts drawing and recovers.
 *
 * This replaces the main thread pitching in with a decode of its own,
 * which is how the buffer used to be defended. That worked - audio always
 * won - but it won by blocking the UI on the decoder lock for as long as
 * a twelve-frame catch-up burst, and simply removing it left decoding
 * with whatever CPU the UI happened not to use. At 320 kbps that is not
 * enough, and the shortfall never recovers. Priority says the same thing
 * the blocking backstop said - audio outranks drawing when it has to -
 * without anybody waiting on a lock to hear it.
 *
 * The mixer thread stays above both, so it can never be starved by
 * either. */
#define WORKER_PRIO_IDLE   (MAIN_THREAD_PRIO + 4)
#define WORKER_PRIO_URGENT (MAIN_THREAD_PRIO - 1)

/* Boost when a quarter of the ring is left (~125ms of audio), release at
 * three eighths (~190ms). A single threshold would flip priority every
 * few milliseconds around the boundary; a much wider band would be worse
 * in the other direction, because the whole boosted stretch is time the
 * UI is not being scheduled. Recovering 62ms of audio is about three
 * MPEG frames, so a burst is short enough to read as a hitch rather than
 * a freeze. */

/* 16KB, which is libmad and a margin.
 *
 * It was 64KB while four other codecs were here, sized from the largest
 * stack frame each of them had: FAAD2 needed 40960 bytes in one function
 * and dr_flac 16384, against libmad's 7104. With those gone the number
 * that matters is libmad's again.
 *
 * The decode still happens on this thread rather than the main one. That
 * is not about libmad - 7104 fits the 13800 bytes DTCM leaves below
 * __sp_usr - but the main thread's stack is DTCM, and a decoder is the
 * wrong thing to run on a stack that small even when it fits today. */
alignas(8) static uint8_t s_workerStack[16 * 1024];

#define DEC_LOCK()   mutexLock(&s_lock)
#define DEC_UNLOCK() mutexUnlock(&s_lock)
#else
/* No threads on the host, so there is nothing to serialise - but there
 * is something to check. Calico's mutex is not recursive, so a path that
 * takes this lock while already holding it hangs the console and does it
 * nowhere near the line that caused it. The host cannot reproduce that,
 * and it can notice it: the depth is counted, and going above one is a
 * failure at the call site rather than a lock-up on hardware.
 *
 * Worth having because the set of functions that take the lock just
 * grew, and the ones it grew by are called from the UI thread with no
 * obvious sign of what else might be holding it. */
static int s_lockDepth = 0;
static void DecLockHost(const char *where)
{
    if (++s_lockDepth > 1) {
        fprintf(stderr, "decoder lock taken recursively at %s - "
                        "this deadlocks on hardware\n", where);
        abort();
    }
}
#define DEC_LOCK()   DecLockHost(__func__)
#define DEC_UNLOCK() (--s_lockDepth)
#endif

static bool  s_finished = false;
static bool     s_scrubbing = false;
static uint32_t s_scrubTargetMs = 0;
static bool     s_committing = false;

/* Set when a scrub ends: the worker owes a seek, and the output stays
 * muted until the ring has recovered from it. */
static volatile bool s_seekPending = false;
static volatile bool s_resuming = false;
static uint32_t s_seekUs = 0;

static void SeekLocked(uint32_t ms);

static bool  s_opened = false;

static long s_fileSize   = 0;
static long s_dataStart  = 0;   /* first byte after any ID3v2 tag */

/* What the tags said, or empty. Shown in place of the filename when
 * present - a file called "03.mp3" is not a track name. */
static char s_title[64], s_artist[64];

/* The embedded cover, decoded to a thumbnail.
 *
 * Kept here rather than handed out as bytes because this is where the
 * tag is already being walked. The UI collects the result the same way
 * it collects the title.
 *
 * A hundred and sixteen on a side, which is the square the card gives it
 * beside the column of details. If the card and this ever disagree the
 * picture is simply centred in the space with a margin, which is a
 * cosmetic mismatch rather than an overrun.
 *
 * Written only by the fetch below, and only ever while s_artW is zero -
 * which is published before any byte of it is touched, so the UI is
 * showing the stand-in rather than reading a buffer being filled in
 * underneath it. That is what makes one buffer enough. */
#define ART_BOX 116
static uint16_t s_art[ART_BOX * ART_BOX];

/* volatile because these are the handoff, not just numbers.
 *
 * The rule above - the fetcher writes the buffer only while s_artW is
 * zero, and zero is published before a byte of it is touched - is a
 * rule about what the other thread can observe, and it only holds if
 * the compiler is made to actually load and store these where the code
 * says to. Without it the UI is entitled to read s_artW once and keep
 * the answer, which is the one thing the rule forbids. */
static volatile int      s_artW = 0, s_artH = 0;
static volatile uint32_t s_artGen = 0;

/* Where this track's picture is, found while the tag was walked. */
static char s_artPath[512];
static long s_artOffset = 0, s_artSize = 0;
static bool s_artV22 = false;

/* The request, and what has been answered.
 *
 * A number rather than a flag, so a fetch that is still running when the
 * next track starts can see that it has been overtaken and throw its
 * work away instead of publishing a cover for a track that has already
 * finished. Skipping through a folder with L and R does exactly that. */
static volatile uint32_t s_artSeq = 0, s_artDone = 0;

/* The largest picture worth reading off a card.
 *
 * Cover art in the wild runs from twenty kilobytes to about two hundred;
 * past this it is a scan of a gatefold that somebody embedded by
 * accident, and reading it costs a visible pause at the start of every
 * track for a picture that will be shown ninety-six pixels wide. */
#define ART_MAX_BYTES (320u * 1024u)

static void ReadArtFrame(const unsigned char *body, size_t n, bool v22);

/* Reads the recorded picture off the card and decodes it.
 *
 * Everything about this is arranged so that it never delays anything
 * else. The card is read in chunks so the sequence number can be checked
 * between them, and the decode itself is pure arithmetic on a heap
 * buffer.
 *
 * `seq` is checked before it starts, between chunks and again before
 * publishing. A track skipped away from stops being fetched partway
 * through rather than finishing and putting the wrong cover on screen.
 *
 * No lock is held for any of it - see the reasoning at the read below.
 * This used to say the opposite: that the decoder's lock was taken
 * around each chunk, and that this was what kept two threads out of
 * libfat at once. The read stopped taking it deliberately and correctly
 * - libfat has its own lock, and taking the decoder's as well was what
 * made a cover take twenty seconds to appear - but this paragraph was
 * left behind stating the safety argument backwards, which is worse than
 * having none. */
/* Eight kilobytes, and the size still matters even though this thread
 * holds no lock of its own.
 *
 * libfat takes its own lock for the duration of a read, so while this
 * one runs the decoder cannot touch the card either - and a decoder that
 * cannot read is a ring that drains, which ends in the worker preempting
 * the UI to catch up. A card managing 300KB a second is about thirty
 * milliseconds over eight kilobytes, which the ring absorbs; it is a
 * fifth of a second over sixty-four, which it does not.
 *
 * Chunking also lets the sequence number be checked between reads, so a
 * track skipped away from stops being fetched partway through. */
#define ART_CHUNK 8192

static volatile Mp3ArtReport s_artReport;

void Mp3Decoder_GetArtReport(Mp3ArtReport *out)
{
    if (!out) return;
    out->outcome  = s_artReport.outcome;
    out->bytes    = s_artReport.bytes;
    out->readMs   = s_artReport.readMs;
    out->decodeMs = s_artReport.decodeMs;
}

static uint32_t ElapsedMsSince(uint64_t t0)
{
    const uint64_t now = tickGetCount();
    return (uint32_t)(((now - t0) * 1000u) / TICK_FREQ);
}

/* Stands the cover decode down whenever the audio buffer is not
 * comfortable.
 *
 * This is what makes it safe for the fetcher to hold a priority above
 * the decoder at rest. Without it, the cover simply took the processor
 * for the eight hundred milliseconds it needed and the ring drained -
 * which is precisely the stutter this thread caused once already.
 *
 * With it, the cover runs on genuine surplus: full speed while the
 * buffer is above half, and out of the way the moment it is not. The
 * decoder is higher priority than this thread only when boosted, so
 * sleeping here is what actually hands it the time. */
/* How hard the fetcher competes: 0 patient, 1 balanced, 2 eager.
 * Declared here because the yield below reads it and the thread that
 * acts on it is further down. Eager by default, which is what main.c
 * applies at startup too - the two agree so a build that never called
 * the setter still behaves the way the Test page says it does. */
static int s_artPace = 2;

/* When this decode started, and how long it may take. */
static uint64_t s_artDeadline = 0;
static uint32_t s_artBudgetMs = 1000;

void Mp3Decoder_SetArtBudgetMs(uint32_t ms) { s_artBudgetMs = ms; }

/* Standing down is a pause, not a surrender.
 *
 * Two thousand microseconds at a time, and never more than this many in
 * one go. The cap is the whole point: the condition being waited on is
 * the audio buffer, and on a track the decoder cannot keep ahead of, the
 * buffer never does come back - so a wait with no end to it is a cover
 * that never loads at all, which is the one outcome worth ruling out.
 *
 * Pushing on anyway is safe because the priorities already cover the
 * case this was guarding: below an eighth of the ring the decoder boosts
 * itself above the fetcher and takes the processor whether the fetcher
 * yields or not. This stand-down is the softer, earlier measure, and a
 * soft measure should not be able to stop the picture arriving.
 *
 * Twenty-five stand-downs of two milliseconds is fifty per row of
 * blocks, so a cover of forty rows waits at most two seconds even if the
 * buffer is flat on the floor for the whole decode. */
#define ART_STAND_DOWN_US  2000
#define ART_STAND_DOWN_MAX 25

#ifdef ARM9
#define ART_SLEEP(us) threadSleep(us)
#else
/* No threads on the host, so it counts what it would have slept. The
 * loop below is then the same loop in both builds, which is the only way
 * a test can watch it stop waiting. */
static uint32_t s_artSleptUs = 0;
#define ART_SLEEP(us) (s_artSleptUs += (us))
#endif

static bool ArtYield(void)
{
    /* Out of the way while the buffer is low. A quarter, not a half: the
     * decoder boosts above everything at an eighth of the ring, so a
     * quarter leaves twice that much runway - and standing down at a
     * half meant the cover spent most of a freshly started track asleep
     * waiting for a buffer that had not filled yet, which is exactly
     * when it is wanted.
     *
     * Eager skips this entirely. It is the fastest the cover can arrive
     * and it is why the list used to stutter, which is the trade being
     * offered rather than hidden. */
    int waited = 0;
    while (s_artPace < 2 && Audio_QueuedFrames() < (AUDIO_RING_FRAMES / 4)) {
        if (waited >= ART_STAND_DOWN_MAX) break;      /* a row anyway */
        ART_SLEEP(ART_STAND_DOWN_US);
        waited++;
        if (s_artDeadline && tickGetCount() > s_artDeadline) break;
    }

    /* And give up on this attempt if it has gone on too long.
     *
     * There is no way to make a large picture quick. The entropy decode
     * walks every bit the encoder wrote and that is proportional to the
     * file, so a cover twice the size takes twice as long whatever scale
     * it is decoded at - the scale only governs the transform, which is a
     * twentieth of the cost. The choice is therefore to wait or to stop,
     * and a stand-in on screen now beats the real cover in four seconds.
     *
     * This attempt, not the picture: a decode stopped here is tried
     * again with no deadline at all, so the budget buys a quick stand-in
     * rather than a cover that never arrives.
     *
     * Reported as its own outcome, so the Test page says "too slow"
     * rather than leaving it looking like a file with no picture. */
    if (s_artDeadline && tickGetCount() > s_artDeadline) return false;
    return true;
}

static void FetchArt(uint32_t seq, int attempt)
{
    /* Everything the fetch needs, taken once. The next track may
     * overwrite these while this is still running, and the seq check
     * below is what stops the result being published - but the parse
     * must not be steered by a different track's numbers on its way to
     * being thrown away. */
    const long size = s_artSize, at = s_artOffset;
    const bool v22 = s_artV22;
    if (size <= 0 || !s_artPath[0]) return;

    s_artReport.bytes = (uint32_t)size;
    s_artReport.readMs = s_artReport.decodeMs = 0;
    s_artReport.outcome = ART_READ_FAILED;

    unsigned char *body = malloc((size_t)size);
    if (!body) return;

    FILE *f = fopen(s_artPath, "rb");
    if (!f) { free(body); return; }

    const uint64_t readAt = tickGetCount();

    /* Read without the decoder's lock.
     *
     * Taking it was the reason a cover could take twenty seconds to
     * appear. It is not the card's lock - libfat has its own, and it is
     * real: ff_mutex_take goes to __libc_lock_acquire and from there to
     * calico's mutexLock, so the volume is already serialised per
     * operation. Taking the decoder's lock as well meant every eight
     * kilobytes of picture had to win a race against the pump, which
     * holds that lock for long stretches, and this is the lowest
     * priority thread in the program - so it lost, over and over.
     *
     * Serialising against the pump was never buying safety. It was
     * buying a queue, at the back of which sat the only thread that had
     * nothing else to do.
     *
     * Seek once, then read forward. Seeking to an absolute offset before
     * every chunk walks the file's cluster chain from the beginning each
     * time, so the twentieth chunk cost twenty times the walk of the
     * first. */
    const bool placed = (fseek(f, at, SEEK_SET) == 0);

    long got = 0;
    while (placed && got < size && seq == s_artSeq) {
        long want = size - got;
        if (want > ART_CHUNK) want = ART_CHUNK;

        size_t n = fread(body + got, 1, (size_t)want, f);
        if (n == 0) break;
        got += (long)n;
    }

    fclose(f);
    s_artReport.readMs = ElapsedMsSince(readAt);

    if (got == size && seq == s_artSeq) {
        /* The budget is for the first attempt only. Anything that gave
         * up against it is tried again with no clock on it at all,
         * which is what makes the setting a deadline for the stand-in
         * rather than a limit on whether the cover ever appears. */
        s_artDeadline = (s_artBudgetMs && attempt == 0)
                      ? tickGetCount() + ((uint64_t)s_artBudgetMs * TICK_FREQ) / 1000u
                      : 0;

        Jpeg_SetYieldHook(ArtYield);
        ReadArtFrame(body, (size_t)size, v22);
        Jpeg_SetYieldHook(NULL);

        if (s_artW == 0 && s_artReport.outcome == ART_UNDECODABLE &&
            s_artDeadline && tickGetCount() > s_artDeadline)
            s_artReport.outcome = ART_TOO_SLOW;

        s_artDeadline = 0;
    }

    free(body);
}

/* Whether an outcome is worth another go.
 *
 * Two of them are: a read the card refused, and a decode that ran out of
 * budget. Both are about the moment rather than the file, and both leave
 * a track that plainly has a picture showing the stand-in disc instead.
 *
 * The rest are not. A file with no picture frame, a picture that is a
 * PNG, a JPEG that is progressive - none of those become anything else
 * on a second reading, and retrying them would be a background thread
 * reading the same bytes off the card for the length of the track. */
static bool ArtWorthRetry(void)
{
    return s_artReport.outcome == ART_READ_FAILED ||
           s_artReport.outcome == ART_TOO_SLOW;
}

/* Enough to get past a card that was busy, and few enough that a picture
 * which genuinely will not decode is not read three times over. */
#define ART_ATTEMPTS 3

/* The picture, and what it takes to actually get it.
 *
 * This is the guarantee, in one place because it is worth being able to
 * point at: a track whose picture can be decoded ends up with it on
 * screen, whatever pace the fetcher is set to and whatever budget was
 * put on the first attempt. The budget shortens the wait for a stand-in;
 * it does not decide whether the cover ever appears.
 *
 * Shared by both builds rather than living in the thread, so the tests
 * run the same policy the console does.
 */
static void FetchArtWithRetries(uint32_t seq)
{
    for (int attempt = 0; attempt < ART_ATTEMPTS; attempt++) {
        FetchArt(seq, attempt);

        /* The picture arrived, the track moved on underneath this, or
         * there is nothing here that another read would change. */
        if (s_artW || seq != s_artSeq || !ArtWorthRetry()) return;

#ifdef ARM9
        /* A moment before trying again, so a card that is busy is not
         * asked twice in the same breath. */
        threadSleep(200000);
#endif
    }
}

#ifdef ARM9
/* Below the decoder's idle priority, which is itself below the UI.
 *
 * So the order of precedence is: the mixer, then audio decoding when it
 * is short, then drawing, then - with whatever is left over - the
 * cover. Which is the right order: nobody has ever wanted a picture
 * more than they wanted the music to keep playing. */
/* Above the decoder at rest, and it stands down when the buffer says to.
 *
 * This has been moved twice. Below the decoder it was safe and far too
 * slow: at 320 kbps the decoder wants nearly the whole processor, so a
 * cover needing eight hundred milliseconds of it waited the better part
 * of a minute. Above the decoder it was fast and caused a stutter, for
 * exactly the reason it was fast - it held the processor for the whole
 * decode and the ring drained.
 *
 * What was missing both times was a way to give the time back partway
 * through. ArtYield is that: the decode checks the audio buffer once per
 * row of blocks and sleeps while it is below half. So the cover runs at
 * full speed on genuine surplus and steps aside the instant there is
 * none, which is the behaviour that was wanted from the start and that
 * neither priority alone could produce. */
#define ART_PRIO (MAIN_THREAD_PRIO + 2)

/* Three places the fetcher can sit, so the trade can be measured rather
 * than argued about. The wall-clock time a cover takes is its work
 * divided by the share of the processor it gets, and at 320 kbps the
 * decoder wants nearly all of it - so this is the setting that moves the
 * number, far more than anything about the decoding itself.
 *
 *   Patient   below the decoder at rest. Never disturbs anything and can
 *             take most of a minute on a busy track.
 *   Balanced  above the decoder at rest, standing down whenever the
 *             audio buffer drops below a quarter.
 *   Eager     the same priority and no standing down. Fastest by a wide
 *             margin, and the setting that made the list stutter when it
 *             was the only behaviour on offer.
 */
#define ART_PRIO_PATIENT  (MAIN_THREAD_PRIO + 8)
#define ART_PRIO_ACTIVE   (MAIN_THREAD_PRIO + 2)

_Static_assert(ART_PRIO > MAIN_THREAD_PRIO && ART_PRIO < WORKER_PRIO_IDLE,
               "the cover fetcher belongs between the UI and the decoder at "
               "rest - a larger number is a lower priority here, so this "
               "reads as: below the UI, above the decoder when it is idle");

static Thread s_artThread;
static bool   s_artRunning = false;
alignas(8) static uint8_t s_artStack[8 * 1024];

static int ArtWorker(void *arg)
{
    (void)arg;

    for (;;) {
        const uint32_t seq = s_artSeq;

        /* Five milliseconds, not fifty. Nothing here is urgent, but
         * fifty was up to three frames of doing nothing before the fetch
         * even started, added to a wait the user was already calling
         * late. The poll itself is a compare. */
        if (seq == s_artDone) { threadSleep(5000); continue; }

        FetchArtWithRetries(seq);
        s_artDone = seq;
    }
    return 0;
}
#endif

/* Out here rather than beside the thread it steers: the pace is what
 * the stand-down above reads, and a host build that could not set it
 * could not test the stand-down. */
void Mp3Decoder_SetArtPace(int pace)
{
    if (pace < 0) pace = 0;
    if (pace > 2) pace = 2;
    s_artPace = pace;

#ifdef ARM9
    if (s_artRunning)
        threadSetPrio(&s_artThread,
                      pace == 0 ? ART_PRIO_PATIENT : ART_PRIO_ACTIVE);
#endif
}

/* Asks for this track's picture. Returns at once; the cover turns up
 * when it turns up. */
static void RequestArt(void)
{
    if (s_artSize <= 0) return;
    s_artSeq++;

#ifndef ARM9
    /* No threads on the host, so the tests get it synchronously - the
     * only difference between the two builds, and it is here rather than
     * inside the fetch so that the fetch is the same code either way.
     * Retries included: they are the guarantee, not a detail of the
     * thread. */
    FetchArtWithRetries(s_artSeq);
    s_artDone = s_artSeq;
#endif
}

const uint16_t *Mp3Decoder_Art(int *w, int *h)
{
    if (w) *w = s_artW;
    if (h) *h = s_artH;
    return s_artW ? s_art : NULL;
}

uint32_t Mp3Decoder_ArtGeneration(void) { return s_artGen; }

/* Whether anything on screen is going to look at the picture.
 *
 * Reading it is not free and neither is decoding it, and both happen on
 * the thread that opens the track - which is the UI thread, holding the
 * decoder lock. With a meter on the top screen that work bought
 * absolutely nothing and still cost a pause at the start of every track.
 *
 * Off by default, so a build that forgets to ask never pays. */
static bool s_wantArt = false;

void Mp3Decoder_SetWantArt(bool want) { s_wantArt = want; }

static void ClearArt(void)
{
    s_artW = s_artH = 0;
    s_artGen++;
}

/* Finds the picture inside an APIC frame body and decodes it.
 *
 * The body is a header of variable length - an encoding byte, a MIME
 * string, a picture type, and a description in whichever encoding the
 * first byte named - followed by the file itself. Parsing that exactly
 * means knowing how a UTF-16 description terminates, which taggers do
 * not always agree on, and a description parsed a byte short leaves the
 * decoder pointed into the middle of a JPEG header.
 *
 * So it is parsed, and then checked: if the computed offset is not
 * sitting on a JPEG's start marker, the first few hundred bytes are
 * scanned for one instead. Either way the decoder is handed something
 * that begins where a JPEG begins. */
static void ReadArtFrame(const unsigned char *body, size_t n, bool v22)
{
    if (n < 16) return;

    size_t at = 1;                       /* past the encoding byte */
    const unsigned char enc = body[0];

    if (v22) {
        at += 3;                         /* a three-character format tag */
    } else {
        while (at < n && body[at]) at++; /* the MIME string */
        at++;
    }
    if (at >= n) return;
    at++;                                /* the picture type */

    /* The description. Two-byte terminated for the UTF-16 encodings. */
    if (enc == 1 || enc == 2) {
        while (at + 1 < n && (body[at] || body[at + 1])) at += 2;
        at += 2;
    } else {
        while (at < n && body[at]) at++;
        at++;
    }

    const size_t limit = (n < 512) ? n : 512;
    if (at + 3 >= n ||
        !(body[at] == 0xFF && body[at + 1] == 0xD8 && body[at + 2] == 0xFF)) {
        size_t scan = 0;
        for (; scan + 3 < limit; scan++)
            if (body[scan] == 0xFF && body[scan + 1] == 0xD8 &&
                body[scan + 2] == 0xFF) break;
        if (scan + 3 >= limit) {
            /* No JPEG start marker anywhere near the front of the frame.
             * A PNG cover is the usual reason, and there are plenty of
             * them: several taggers write PNG by default. Recorded
             * rather than passed over in silence, because from the
             * outside it is indistinguishable from a cover that is
             * merely taking its time. */
            s_artReport.outcome = ART_NOT_JPEG;
            return;
        }
        at = scan;
    }

    const uint64_t decodeAt = tickGetCount();

    int w = 0, h = 0;
    if (Jpeg_Thumbnail(body + at, n - at, s_art, ART_BOX, ART_BOX, &w, &h)) {
        s_artW = w;
        s_artH = h;
        s_artGen++;
        s_artReport.outcome = ART_OK;
    } else {
        s_artReport.outcome = ART_UNDECODABLE;
    }
    s_artReport.decodeMs = ElapsedMsSince(decodeAt);
}

/* Where the embedded picture lives in the file, not the picture itself.
 * Art runs to tens of kilobytes and only one track's is ever wanted, so
 * it is located during the tag walk and read on demand. */
static bool s_inputEof   = false;
static size_t s_prevRemaining = (size_t)-1;
static bool s_decodeDone = false;
static bool s_sawFirstFrame = false;

/* Whether libmad has run out of bytes and needs another RefillInput().
 * This is tracked here rather than read back out of s_stream.error
 * because libmad only ever *sets* that field - it is never cleared on a
 * successful decode, so a single MAD_ERROR_BUFLEN would otherwise look
 * like a permanent request to refill on every frame from then on. */
static bool s_needRefill = true;

/* stream properties, filled in from the first decoded frame */
static uint32_t s_sampleRate = 0;
static uint32_t s_bitrate    = 0;   /* bits per second */
static int      s_channels   = 2;
static unsigned s_samplesPerFrame = 1152;

/* Xing/Info/VBRI header contents, when the file has one */
static bool     s_hasVbrHeader = false;
static bool     s_isVbr        = false;
static uint32_t s_vbrFrames    = 0;
static uint32_t s_vbrBytes     = 0;
static bool     s_hasToc       = false;
static uint8_t  s_toc[100];

/* playback clock: position of the start of the queued audio, plus what
 * the mixer has consumed since */
static uint32_t s_baseMs = 0;

/* Track length, worked out once. The calculation is a 64-bit divide by a
 * value that is not a power of two, and the UI asks for it several times
 * every frame - it is constant for the whole track, so it is computed
 * when the first frame reveals the rate and cached from then on. */
static uint32_t s_totalMs = 0;

static void ComputeTotalMs(void);


static inline int16_t ScaleToS16(mad_fixed_t sample)
{
    /* libmad's own round/clip/quantize sequence, straight out of its
     * example decoder. */
    sample += (1L << (MAD_F_FRACBITS - 16));

    if (sample >= MAD_F_ONE)
        sample = MAD_F_ONE - 1;
    else if (sample < -MAD_F_ONE)
        sample = -MAD_F_ONE;

    return (int16_t)(sample >> (MAD_F_FRACBITS + 1 - 16));
}

static uint32_t ReadBE32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static void ReadId3v2(long tagEnd, unsigned char ver);
static void ReadId3v1(void);

/* ID3v2 tags sit in front of the audio and can be a hundred kilobytes
 * once album art is involved. libmad would resync past one on its own,
 * but skipping it explicitly keeps that cost off the first Pump() and,
 * more importantly, keeps the tag out of the byte<->time arithmetic that
 * duration and seeking are built on. On a stream there is no tag and no
 * file size to clamp against. */
static long SkipId3v2(void)
{
    unsigned char h[10];

    if (io_read(h, sizeof(h)) != sizeof(h)) {
        io_seek(0, SEEK_SET);
        return 0;
    }

    bool looksLikeId3 = memcmp(h, "ID3", 3) == 0 && h[3] != 0xFF && h[4] != 0xFF &&
                        !((h[6] | h[7] | h[8] | h[9]) & 0x80); /* syncsafe size */
    if (!looksLikeId3) {
        io_seek(0, SEEK_SET);
        return 0;
    }

    long size = ((long)h[6] << 21) | ((long)h[7] << 14) |
                ((long)h[8] << 7)  | (long)h[9];
    long total = 10 + size;
    if (h[5] & 0x10) total += 10;   /* footer present */

    if (!s_sb && total > s_fileSize) total = s_fileSize;

    ReadId3v2(total, h[3]);

    io_seek(total, SEEK_SET);
    return total;
}

/* ---- ID3 text tags -------------------------------------------------- */

/* The transliteration lives in textfold.c now - the file browser needs
 * the same table for filenames, and two copies of it would drift. */
#include "textfold.h"

/* Decodes one ID3v2 text frame body into `out`. `enc` is the frame's
 * leading encoding byte. */
static void DecodeTextFrame(const unsigned char *p, size_t n,
                            char *out, size_t cap)
{
    if (!n) { out[0] = '\0'; return; }

    unsigned enc = p[0];
    p++; n--;
    size_t len = 0;
    out[0] = '\0';

    if (enc == 1 || enc == 2) {                 /* UTF-16, with or without BOM */
        bool big = (enc == 2);
        if (enc == 1 && n >= 2) {
            if (p[0] == 0xFF && p[1] == 0xFE)      { big = false; p += 2; n -= 2; }
            else if (p[0] == 0xFE && p[1] == 0xFF) { big = true;  p += 2; n -= 2; }
        }
        for (size_t i = 0; i + 1 < n; i += 2) {
            unsigned cp = big ? (p[i] << 8 | p[i + 1]) : (p[i + 1] << 8 | p[i]);
            if (!cp) break;
            TextFold_Append(out, cap, &len, cp);
        }
    } else if (enc == 3) {                      /* UTF-8 */
        for (size_t i = 0; i < n && p[i]; ) {
            unsigned cp = p[i];
            int extra = (cp >= 0xF0) ? 3 : (cp >= 0xE0) ? 2 : (cp >= 0xC0) ? 1 : 0;
            if (extra) {
                cp &= (0x3F >> extra);
                for (int k = 0; k < extra && i + 1 + k < n; k++)
                    cp = (cp << 6) | (p[i + 1 + k] & 0x3F);
            }
            i += 1 + extra;
            TextFold_Append(out, cap, &len, cp);
        }
    } else {                                    /* ISO-8859-1 */
        for (size_t i = 0; i < n && p[i]; i++)
            TextFold_Append(out, cap, &len, p[i]);
    }

    while (len && out[len - 1] == ' ') out[--len] = '\0';
}

/* Walks the frames of an ID3v2 tag, reading only the three that are worth
 * showing and seeking over everything else.
 *
 * Seeking rather than reading matters: embedded album art is routinely
 * larger than this program's entire heap, and it usually sits before the
 * text frames rather than after. Reading the whole tag to find a title
 * would be both slow and impossible. */
static void ReadId3v2(long tagEnd, unsigned char ver)
{
    const int idLen = (ver == 2) ? 3 : 4;
    const int hdrLen = (ver == 2) ? 6 : 10;

    io_seek(10, SEEK_SET);

    for (int guard = 0; guard < 128; guard++) {
        unsigned char h[10];
        long here = io_tell();
        if (here + hdrLen > tagEnd) break;
        if (io_read(h, (size_t)hdrLen) != (size_t)hdrLen) break;
        if (h[0] == 0) break;                    /* padding */

        long size;
        if (ver == 2) {
            size = ((long)h[3] << 16) | ((long)h[4] << 8) | h[5];
        } else if (ver == 4) {
            /* 2.4 sizes are syncsafe. Some taggers write 2.3-style sizes
             * into a 2.4 tag anyway; if the syncsafe reading does not land
             * on a plausible next frame, fall back to the flat one. */
            size = ((long)h[4] << 21) | ((long)h[5] << 14) |
                   ((long)h[6] << 7)  | h[7];
            if ((h[4] | h[5] | h[6] | h[7]) & 0x80)
                size = ((long)h[4] << 24) | ((long)h[5] << 16) |
                       ((long)h[6] << 8)  | h[7];
        } else {
            size = ((long)h[4] << 24) | ((long)h[5] << 16) |
                   ((long)h[6] << 8)  | h[7];
        }

        if (size <= 0 || here + hdrLen + size > tagEnd) break;

        /* The attached picture, which is the cover.
         *
         * Read only when nothing has been decoded yet, so a file with
         * several - a front cover, a back, an artist photo - costs one
         * decode rather than one per picture, and the first is the one
         * kept. Everything past the cap is stepped over instead.
         *
         * Either way the frame has to be walked past exactly, or every
         * tag after it - which is usually the title - is never reached.
         * That is why the seek happens whatever the outcome. */
        /* The attached picture, which is the cover.
         *
         * Noted, not read. Where it is costs two longs to remember and
         * nothing to find, since the frame is being walked anyway;
         * reading it costs a few hundred kilobytes off the card, and
         * this walk happens on the thread that opens the track, holding
         * the decoder lock. Fetching it here was a pause before every
         * track started - for a picture that is wanted after the music
         * is playing, if at all.
         *
         * Recorded whether or not anything wants it, so that turning the
         * cover card on mid-track has somewhere to look without walking
         * the tag a second time.
         *
         * The first one only: a file with a front cover, a back and an
         * artist photo should cost one fetch, and the front is the one
         * that comes first. Either way the frame is stepped over
         * exactly, or every tag after it - usually the title - is never
         * reached. */
        if (!memcmp(h, idLen == 3 ? "PIC" : "APIC", (size_t)idLen)) {
            if (s_artSize == 0 && size > 0) {
                if ((unsigned long)size <= ART_MAX_BYTES) {
                    s_artOffset = here + hdrLen;
                    s_artSize   = size;
                    s_artV22    = (idLen == 3);
                } else {
                    s_artReport.outcome = ART_TOO_BIG;
                    s_artReport.bytes   = (uint32_t)size;
                }
            }
            io_seek(here + hdrLen + size, SEEK_SET);
            continue;
        }

        char *dst = NULL;
        size_t cap = 0;
        if (!memcmp(h, idLen == 3 ? "TT2" : "TIT2", (size_t)idLen)) {
            dst = s_title;  cap = sizeof(s_title);
        } else if (!memcmp(h, idLen == 3 ? "TP1" : "TPE1", (size_t)idLen)) {
            dst = s_artist; cap = sizeof(s_artist);
        }

        if (dst && size < 1024) {
            unsigned char buf[1024];
            if (io_read(buf, (size_t)size) == (size_t)size)
                DecodeTextFrame(buf, (size_t)size, dst, cap);
            else break;
        } else {
            io_seek(size, SEEK_CUR);
        }
    }
}

/* ID3v1 lives in the last 128 bytes and is the only tag a surprising
 * number of files have. Used to fill whatever v2 did not provide, rather
 * than to override it - v1 is fixed-width, so its fields are truncated at
 * 30 characters and are the poorer source when both exist. */
static void ReadId3v1(void)
{
    if (s_sb) return;              /* streams carry no ID3v1 tag */
    if (s_fileSize < 128) return;
    if (s_title[0] && s_artist[0]) return;

    unsigned char t[128];
    long save = io_tell();
    io_seek(s_fileSize - 128, SEEK_SET);
    bool ok = io_read(t, sizeof(t)) == sizeof(t) && !memcmp(t, "TAG", 3);
    io_seek(save, SEEK_SET);
    if (!ok) return;

    struct { char *dst; size_t cap; int off; } kF[2] = {
        { s_title,  sizeof(s_title),  3  },
        { s_artist, sizeof(s_artist), 33 },
    };
    for (int i = 0; i < 2; i++) {
        if (kF[i].dst[0]) continue;
        size_t len = 0;
        kF[i].dst[0] = '\0';
        for (int k = 0; k < 30; k++) {
            unsigned char ch = t[kF[i].off + k];
            if (!ch) break;
            TextFold_Append(kF[i].dst, kF[i].cap, &len, ch);
        }
        while (len && kF[i].dst[len - 1] == ' ') kF[i].dst[--len] = '\0';
    }
}

/* Asks for the picture of a track that is already playing.
 *
 * Choosing the cover card while something is playing has to show that
 * track's cover, not the next one's. Where the picture is was recorded
 * when the tag was walked, whether or not anything wanted it at the
 * time, so this is only the request - no card is read on this thread and
 * nothing waits. */
bool Mp3Decoder_LoadArtNow(void)
{
    if (!s_opened) return false;
    if (s_artW) return true;                 /* already have it */

    RequestArt();
    return s_artSize > 0;
}

/* Looks for a Xing/Info (LAME et al) or VBRI (Fraunhofer) header inside
 * the first decoded frame. Without one, a VBR file's duration can only
 * be guessed from the first frame's bitrate - which is how "3:57" turns
 * into "6:12" on a file whose quiet intro encoded cheaply. */
static void ParseVbrHeader(const unsigned char *frame, size_t len,
                           const struct mad_header *h)
{
    if (len < 48) return;

    bool mpeg1 = (h->samplerate >= 32000);
    bool mono  = (h->mode == MAD_MODE_SINGLE_CHANNEL);
    size_t sideInfo = mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17);
    size_t off = 4 + sideInfo;

    /* VBRI always sits at a fixed offset instead of after the side info. */
    if (len >= 36 + 26 && memcmp(frame + 36, "VBRI", 4) == 0) {
        const unsigned char *p = frame + 36;
        s_vbrBytes  = ReadBE32(p + 10);
        s_vbrFrames = ReadBE32(p + 14);
        s_hasVbrHeader = s_vbrFrames > 0;
        s_isVbr = true;
        return;
    }

    if (off + 8 > len) return;

    const unsigned char *p = frame + off;
    bool isXing = memcmp(p, "Xing", 4) == 0;
    bool isInfo = memcmp(p, "Info", 4) == 0;
    if (!isXing && !isInfo) return;

    /* "Xing" means the encoder was in VBR mode, "Info" means CBR/ABR with
     * the same header layout. */
    s_isVbr = isXing;
    p += 4;

    uint32_t flags = ReadBE32(p);
    p += 4;
    const unsigned char *end = frame + len;

    if (flags & 0x1) {
        if (p + 4 > end) return;
        s_vbrFrames = ReadBE32(p);
        p += 4;
    }
    if (flags & 0x2) {
        if (p + 4 > end) return;
        s_vbrBytes = ReadBE32(p);
        p += 4;
    }
    if (flags & 0x4) {
        if (p + 100 > end) return;
        memcpy(s_toc, p, 100);
        s_hasToc = true;
        p += 100;
    }

    s_hasVbrHeader = s_vbrFrames > 0;
}

/* Fold both channels into one before the filter runs.
 *
 * Not a taste setting - a lever for finding out where the time goes. The
 * resampler is about a fifth of the cost of playing anything and it does
 * both channels in the same loop, so this halves the most expensive loop
 * the decoder has. If the stutter goes away with it on, the resampler is
/* Where the decoding time actually goes, in three parts.
 *
 * The first version of this started its clock after mad_synth_frame and
 * so measured the resampler alone - and reported fifteen percent, which
 * was then quoted as the whole decoder's load. It was not; it was the
 * cheapest third of it. Splitting the measurement is the point: "the
 * decoder is expensive" is not something anyone can act on, and "the
 * synthesis filter is two thirds of it" is.
 *
 * Huffman and requantisation, then the polyphase synthesis filter, then
 * the resampler - the three stages a frame passes through, each timed
 * where it happens, all averaged over half a second of output. */



/* The synthesis filter's window table, moved into tightly-coupled RAM.
 *
 * libmad reads D through a pointer now (see tools/build_libmad.sh), so
 * pointing it at a copy in ITCM is the whole of this: the same 2176
 * bytes, the same values, at an address the processor reaches in one
 * cycle without going through a cache it cannot fit in.
 *
 * Why it should matter here and nowhere else: one channel of filter
 * state is 2KB, there are two, and the ARM946 has 4KB of data cache. The
 * state alone fills it. D is another 2.2KB read straight through the
 * innermost loop, so for the length of every frame the two evict each
 * other - and the filter is the most expensive of the three stages. This
 * does not make the arithmetic cheaper; it stops the data getting in its
 * own way.
 *
 * Bit-exact by construction, which is why it is safe to leave on. It is
 * a switch anyway because moving things into TCM on this console has
 * produced a black screen before, and a switch is cheaper to reason
 * about at two in the morning than a rebuild. */
/* libmad reads its window table through this; see tools/build_libmad.sh.
 * The table itself has local linkage inside the library and cannot be
 * named here, which is why the original address is captured from the
 * pointer rather than taken from the array. */
extern mad_fixed_t const (*dsxp_Dbase)[32];

#ifdef ARM9
/* The buffer lives in madwindow.c; see the note there for why it cannot
 * live in this file. */
extern mad_fixed_t dsxp_windowItcm[17][32];
void Mp3Window_Load(const void *src);

static bool s_fastWindow = false;
static mad_fixed_t const (*s_windowMain)[32] = NULL;

void Mp3Decoder_SetFastWindow(bool on)
{
    DEC_LOCK();
    /* Whatever it pointed at before anything moved it. */
    if (!s_windowMain) s_windowMain = dsxp_Dbase;

    if (on) {
        Mp3Window_Load(s_windowMain);
        dsxp_Dbase = (mad_fixed_t const (*)[32])dsxp_windowItcm;
    } else {
        dsxp_Dbase = s_windowMain;
    }
    s_fastWindow = on;
    DEC_UNLOCK();
}

bool Mp3Decoder_FastWindow(void) { return s_fastWindow; }
#else
/* No tightly-coupled memory on the host, so there is nowhere to put it
 * and nothing to measure. The setting still exists so the tests and the
 * page can talk about it. */
static bool s_fastWindow = false;
void Mp3Decoder_SetFastWindow(bool on) { s_fastWindow = on; }
bool Mp3Decoder_FastWindow(void) { return s_fastWindow; }
#endif

/* Folds a stereo frame to one channel before the synthesis filter runs.
 *
 * The filter is linear, and that is the whole of why this works: the
 * synthesis of (L + R) is the sum of the syntheses, so adding the two
 * channels in the subband domain - thirty-six rows of thirty-two
 * coefficients, a thousand adds - produces exactly the mono the old path
 * produced by synthesising both channels in full and averaging the
 * output. The difference is what it costs.
 *
 * And the filter is the expensive stage. libmad's own notes put it above
 * the bit decoding, and this build already moved it into ITCM for that
 * reason. Halving it is worth more than anything else on this page.
 *
 * So this is the answer to "full rate without paying for it": the top of
 * the band is kept - every subband is still decoded and still
 * synthesised - and what is given up is the stereo image rather than the
 * treble. Half rate gives up the opposite. Which trade is better is a
 * matter of taste and headphones, which is why both are offered.
 *
 * The header is rewritten as well as the samples, because the number of
 * channels the synthesiser runs is read from it. */
static void FoldFrameToMono(struct mad_frame *frame)
{
    if (MAD_NCHANNELS(&frame->header) < 2) return;

    for (unsigned gr = 0; gr < 36; gr++)
        for (unsigned sb = 0; sb < 32; sb++)
            frame->sbsample[0][gr][sb] =
                (frame->sbsample[0][gr][sb] >> 1) +
                (frame->sbsample[1][gr][sb] >> 1);

    frame->header.mode = MAD_MODE_SINGLE_CHANNEL;
}

/* Whether anything is going to read the last frame's samples.
 *
 * Only the meter does. With a card or nothing on the top screen the copy
 * that feeds it is work done for no one - and because it happens inside
 * the resampler's clock it was being reported as resampler cost, which
 * is the kind of thing that sends somebody optimising the wrong loop. */

/* The two options libmad actually implements.
 *
 * Half rate is the large one: it takes the synthesis filter's short
 * path, which produces half as many samples at half the rate, so the
 * most expensive stage of decoding halves and the resampler is handed
 * half as much to chew on. What it costs is everything above about
 * eleven kilohertz - a real loss on cymbals, and the reason it is a
 * switch rather than the default.
 *
 * Ignoring CRC saves a little and gives up error detection on a stream
 * that is nearly always intact. The other options in mad.h - left
 * channel, right channel, single channel - sit inside an "#if 0 not yet
 * implemented" and do nothing whatever.
 *
 * Held here and pushed into the stream, because mad_frame_decode copies
 * the stream's options onto every frame as it goes - so a change lands
 * on the next frame without reopening anything. */
static bool s_halfRate = false, s_ignoreCrc = false;

static int MadOptions(void)
{
    return (s_halfRate  ? MAD_OPTION_HALFSAMPLERATE : 0) |
           (s_ignoreCrc ? MAD_OPTION_IGNORECRC : 0);
}

static void ApplyMadOptions(void)
{
    DEC_LOCK();
    if (s_opened) mad_stream_options(&s_stream, MadOptions());
    DEC_UNLOCK();
}

/* Relief's own half-rate changes, which leave it owning the setting. */
static void ReliefSetHalfRate(bool on) { s_halfRate = on; ApplyMadOptions(); }

void Mp3Decoder_SetHalfRate(bool on)
{
    /* An explicit setting takes the decision back.
     *
     * Relief and the rate-cut row drive the same flag from two different
     * places, and relief used to release by clearing it outright - so a
     * rate cut chosen by hand while relief happened to be engaged was
     * undone a few seconds later, with the row still reading what the
     * user had picked. Standing relief down here means the last word
     * belongs to whoever asked most recently, and that the row and the
     * decoder cannot disagree. */
    s_reliefOn = false;
    s_reliefEasySince = 0;

    s_halfRate = on;
    ApplyMadOptions();
}
void Mp3Decoder_SetIgnoreCrc(bool on) { s_ignoreCrc = on; ApplyMadOptions(); }

static bool RefillInput(void)
{
    size_t remaining = 0;

    if (s_stream.next_frame != NULL) {
        remaining = (size_t)(s_stream.bufend - s_stream.next_frame);
        if (remaining > INPUT_BUFFER_SIZE) remaining = INPUT_BUFFER_SIZE;
        memmove(s_inputBuf, s_stream.next_frame, remaining);
    }

    /* A full buffer that libmad consumed nothing out of means it is stuck
     * on something it cannot sync to (a free-format frame, or damage).
     * Throwing the block away guarantees the read position keeps moving
     * instead of the same bytes being re-offered forever. */
    /* Against the chunk in force, not the buffer: the buffer is sized for
     * the largest chunk anyone can select and is mostly unused at the
     * smaller ones. */
    if (remaining >= s_readChunk)
        remaining = 0;

    size_t want = s_readChunk - remaining;
    size_t got = io_read(s_inputBuf + remaining, want);

    if (got == 0) {
        /* Nothing new, and the leftovers are the same leftovers as last
         * time: libmad cannot make progress and never will. */
        if (remaining == 0 || remaining == s_prevRemaining) {
            s_inputEof = true;
            return false;
        }
        s_inputEof = true;
    }

    s_prevRemaining = remaining;

    size_t len = remaining + got;

    /* The guard bytes are only *counted* at end of file. Mid-stream they
     * must stay outside the length or libmad would try to decode eight
     * zero bytes as if they were audio; at EOF including them is what
     * lets it finish the final frame. This matches libmad's own
     * minimad.c. */
    if (s_inputEof) {
        memset(s_inputBuf + len, 0, MAD_BUFFER_GUARD);
        len += MAD_BUFFER_GUARD;
    }

    mad_stream_buffer(&s_stream, s_inputBuf, len);
    return true;
}

/* How much is pulled off the card per refill.
 *
 * Eight kilobytes at 192kbps is three reads a second, and on a flashcart
 * a card read is not silent: the SD lines sit next to the headphone amp
 * and each burst couples into it. Three a second is a repeating tick you
 * can hear on headphones and never on the console's speakers - which is
 * the shape of the complaint that led here.
 *
 * Reading more at once does not move fewer bytes, it moves them in fewer
 * bursts: thirty-two kilobytes is one read every one and a third
 * seconds at the same bitrate. Whether that is quieter is a question for
 * ears rather than for arithmetic, which is why it is a setting.
 *
 * The cost is a longer stall per read, absorbed by a ring holding a
 * second of audio, and the memory - which is static and already
 * reserved. */

void Mp3Decoder_SetReadChunk(unsigned bytes)
{
    if (bytes < 4096) bytes = 4096;
    if (bytes > INPUT_BUFFER_SIZE) bytes = INPUT_BUFFER_SIZE;
    DEC_LOCK();
    s_readChunk = bytes;
    DEC_UNLOCK();
}

unsigned Mp3Decoder_ReadChunk(void) { return (unsigned)s_readChunk; }

const char *Mp3Decoder_Title(void)  { return s_title; }
const char *Mp3Decoder_Artist(void) { return s_artist; }


/* ---- wrappers over the shared DSP module (dsp.c) ------------------- */

/* mad/synth-side load metering; the resampler's own share lives in dsp.c. */
static uint64_t s_madTicks = 0, s_synthTicks = 0;
static uint32_t s_mp3LoadFrames = 0;
static uint32_t s_madPct = 0, s_synthPct = 0;
void     Mp3Decoder_SetResampleMode(int mode)   { Dsp_SetResampleMode(mode); }
int      Mp3Decoder_ResampleMode(void)           { return Dsp_ResampleMode(); }
void     Mp3Decoder_SetHighQuality(bool high)    { Dsp_SetHighQuality(high); }
void     Mp3Decoder_SetUpsampleGuard(bool on)  { Dsp_SetUpsampleGuard(on); }
bool     Mp3Decoder_UpsampleGuard(void)           { return Dsp_UpsampleGuard(); }
void     Mp3Decoder_RateChanged(void)            { Dsp_RateChanged(); }
void     Mp3Decoder_SetMono(bool mono)           { Dsp_SetMono(mono); }
void     Mp3Decoder_SetWantSamples(bool want)    { Dsp_SetWantSamples(want); }
void     Mp3Decoder_SetTone(int b, int m, int t) { Dsp_SetTone(b, m, t); }
bool     Mp3Decoder_ToneActive(void)             { return Dsp_ToneActive(); }
void     Mp3Decoder_SetTrebleCut(unsigned hz)    { Dsp_SetTrebleCut(hz); }
unsigned Mp3Decoder_TrebleCut(void)              { return Dsp_TrebleCut(); }
void     Mp3Decoder_SetNoiseFilter(int level)    { Dsp_SetNoiseFilter(level); }
void     Mp3Decoder_SetEnhance(int level)       { Dsp_SetEnhance(level); }
int      Mp3Decoder_NoiseFilter(void)           { return Dsp_NoiseFilter(); }
int      Mp3Decoder_Enhance(void)               { return Dsp_Enhance(); }
int      Mp3Decoder_ShapeStops(void)            { return Dsp_ShapeStops(); }
int      Mp3Decoder_NoiseCutDb(void)            { return Dsp_NoiseCutDb(); }

uint32_t Mp3Decoder_LoadPercent(void)
{
    return s_madPct + s_synthPct + Dsp_LoadResamplePercent();
}

void Mp3Decoder_LoadSplit(uint32_t *mad, uint32_t *synth, uint32_t *resample)
{
    *mad = s_madPct; *synth = s_synthPct; *resample = Dsp_LoadResamplePercent();
}

const int16_t *Mp3Decoder_LastFrameSamples(int *outFrameCount)
{
    return Dsp_LastFrame(outFrameCount);
}

bool Mp3Decoder_Open(const char *path)
{
    Mp3Decoder_Close();

    DEC_LOCK();
    s_finished = false;

    s_file = fopen(path, "rb");
    if (!s_file) { DEC_UNLOCK(); return false; }

    fseek(s_file, 0, SEEK_END);
    s_fileSize = ftell(s_file);
    fseek(s_file, 0, SEEK_SET);

    if (s_fileSize <= 0) {
        fclose(s_file);
        s_file = NULL;
        DEC_UNLOCK();
        return false;
    }

    /* A new track starts at full quality. Relief is a response to this
     * passage being too much, not a verdict on the next file - and a
     * track opened after a hard one should not inherit its bandwidth. */
    if (s_reliefOn) {
        s_reliefOn = false;
        s_reliefEasySince = 0;
        s_halfRate = false;
    }

    /* And the clock that decides relief is reset with it, which it was
     * not.
     *
     * The worker boosts itself when the ring runs low and stands down
     * again - engaging relief - if half a second of boosting has not
     * refilled it. s_boostSince is when that boost began, and opening a
     * track left it pointing at the previous one. Every open empties the
     * ring, so the worker is almost always boosted across a track
     * change: skip twice in a row and the second track inherits a
     * stopwatch that is already most of the way through. It then trips
     * the stand-down on a file that was never struggling, drops to half
     * rate - everything above about 11kHz gone - and stays there for the
     * four seconds relief takes to release.
     *
     * Skipping through tracks is an ordinary thing to do, and this made
     * it cost audible bandwidth for no reason. The boost itself is left
     * running: the ring really is empty and the new track really does
     * need filling. It is the age of the boost that must not carry
     * over, and the cooldown from the old track's stand-down with it. */
    s_boostSince = tickGetCount();
    s_boostBlockUntil = 0;
    /* Counted per track, like the glitches it is shown beside: the row
     * says "this track, so far" and it has to mean that for both. */
    s_reliefCount = 0;

    s_title[0] = s_artist[0] = '\0';
    /* Before the tag is walked, so a track with no picture clears the one
     * the last track left in the frame rather than keeping it - and so
     * that anything fetching the previous track's cover sees the buffer
     * go unowned before it is written again. */
    ClearArt();
    s_artReport.outcome = ART_NONE;
    s_artReport.bytes = s_artReport.readMs = s_artReport.decodeMs = 0;
    s_artOffset = s_artSize = 0;
    s_artV22 = false;
    snprintf(s_artPath, sizeof(s_artPath), "%s", path);

    /* Sniffed from the file, not from the extension.
     *
     * The browser already decides what to list by extension, and that is
     * the right place for it - but what to *decode* has to come from the
     * bytes, or a mis-named file is played as noise through a speaker
     * somebody is wearing. */
    s_dataStart = SkipId3v2();
    ReadId3v1();                  /* fills whatever v2 did not */

    /* The tag walk noted where the picture is; fetching it is somebody
     * else's job and happens after this returns, so opening a track
     * costs nothing for a cover however large it is. */
    if (s_wantArt) RequestArt();

    io_seek(s_dataStart, SEEK_SET);

    mad_stream_init(&s_stream);
    /* Whatever was chosen on the Test page survives this. */
    mad_stream_options(&s_stream, MadOptions());
    mad_frame_init(&s_frame);
    mad_synth_init(&s_synth);

    s_opened        = true;
    s_inputEof      = false;
    s_decodeDone    = false;
    s_sawFirstFrame = false;
    s_prevRemaining = (size_t)-1;
    s_needRefill    = true;

    s_sampleRate      = 0;
    s_bitrate         = 0;
    s_channels        = 2;
    s_samplesPerFrame = 1152;

    s_hasVbrHeader = false;
    s_isVbr        = false;
    s_vbrFrames    = 0;
    s_vbrBytes     = 0;
    s_hasToc       = false;

    s_baseMs         = 0;
    s_totalMs        = 0;
    /* The resampler is configured from the first decoded frame, once the
     * real sample rate is known - configuring it here for a guessed rate
     * would build a filter table and then throw it away on every track. */
    Dsp_Reset();
    Audio_Reset();

    DEC_UNLOCK();
    return true;
}

/* Internet radio: same engine, but input comes from a network ring buffer
 * (s_sb) instead of a file. No tags, no album art, no known length, no
 * seeking - a live stream has none of those. The stream itself is owned by
 * the caller (radio.c), which closes it after Mp3Decoder_Close. */
bool Mp3Decoder_OpenStream(StreamBuf *sb)
{
    if (!sb) return false;

    Mp3Decoder_Close();

    DEC_LOCK();
    s_finished = false;

    s_sb          = sb;
    s_file        = NULL;
    s_fileSize    = 0;        /* unknown for a live stream */
    s_dataStart   = 0;
    s_reliefOn    = false;
    s_reliefEasySince = 0;
    s_halfRate    = false;
    s_boostSince = tickGetCount();
    s_boostBlockUntil = 0;
    s_reliefCount = 0;

    s_title[0] = s_artist[0] = '\0';
    ClearArt();
    s_artReport.outcome = ART_NONE;
    s_artPath[0] = '\0';

    mad_stream_init(&s_stream);
    mad_stream_options(&s_stream, MadOptions());
    mad_frame_init(&s_frame);
    mad_synth_init(&s_synth);

    s_opened        = true;
    s_inputEof      = false;
    s_decodeDone    = false;
    s_sawFirstFrame = false;
    s_prevRemaining = (size_t)-1;
    s_needRefill    = true;

    s_sampleRate      = 0;
    s_bitrate         = 0;
    s_channels        = 2;
    s_samplesPerFrame = 1152;

    s_hasVbrHeader = false;
    s_isVbr        = false;
    s_vbrFrames    = 0;
    s_vbrBytes     = 0;
    s_hasToc       = false;

    s_baseMs  = 0;
    s_totalMs = 0;

    Dsp_Reset();
    Audio_Reset();

    DEC_UNLOCK();
    return true;
}

void Mp3Decoder_Close(void)
{
    DEC_LOCK();
    s_finished = false;
    if (!s_opened) { DEC_UNLOCK(); return; }

    mad_synth_finish(&s_synth);
    mad_frame_finish(&s_frame);
    mad_stream_finish(&s_stream);

    if (s_file) {
        fclose(s_file);
        s_file = NULL;
    }
    s_sb = NULL;   /* the StreamBuf itself belongs to radio.c */

    s_opened = false;

    DEC_UNLOCK();
}

bool Mp3Decoder_IsOpen(void) { return s_opened; }

static bool PumpLocked(int maxFrames)
{
    if (!s_opened) return false;

    /* Two separate budgets: how many frames we are willing to decode in
     * one call, and how many times round the loop we will go trying. The
     * second one matters because a refill or a corrupt frame costs an
     * iteration without producing audio, and without a cap a damaged file
     * could hold the main loop indefinitely. */
    /* How much work this call may do is decided by the clock and by how
     * much audio is left, not by a fixed frame count.
     *
     * A fixed count cannot express the actual priority. Set it high and a
     * catch-up burst freezes the UI for a hundred milliseconds; set it low
     * and there is no headroom left to recover from a stall, which risks
     * the one thing that must never break. A budget does both: while the
     * buffer is healthy, stop as soon as the time is spent and let the UI
     * have the frame; when the buffer is running dry, ignore the clock and
     * decode until it is safe again. Audio first, UI second, decided per
     * call instead of guessed once. */
    const uint32_t kBudgetNormalUs = 2500;

    /* Below a quarter of the ring - about 125ms of audio left - catching
     * up matters more than the frame rate, and the clock is ignored
     * entirely until the buffer is healthy again.
     *
     * An earlier version gave this case a larger time budget instead of
     * no budget, which does not work: the deadline can only be checked
     * between frames, and one frame already costs about as long as the
     * whole "generous" budget. It bought a single extra frame, so a ring
     * that had drained could never refill and the underrun counter simply
     * climbed forever. A catch-up path has to be able to run long. */
    bool urgent = Audio_QueuedFrames() < BOOST_ON_BELOW;

    uint64_t deadline = tickGetCount() +
                        ((uint64_t)TICK_FREQ * kBudgetNormalUs) / 1000000u;

    /* How many frames one call may decode is the caller's to choose,
     * because it decides how long the decoder lock is held. */
    const int kMaxAttempts = 32;

    int decoded = 0;
    int attempts = 0;

    while (!s_decodeDone && decoded < maxFrames && attempts < kMaxAttempts) {
        attempts++;

        if (Audio_FreeFrames() < Dsp_MaxOutFrames())
            break;

        /* Checked after the first frame, never before it: one frame per
         * call has to happen regardless or a slow frame rate could stall
         * decoding entirely. Skipped completely while catching up. */
        if (!urgent && decoded > 0 && tickGetCount() >= deadline)
            break;

        if (s_needRefill) {
            if (!RefillInput()) {
                s_decodeDone = true;
                break;
            }
            s_needRefill = false;
        }

        const uint64_t tDecode0 = tickGetCount();

        if (mad_frame_decode(&s_frame, &s_stream) == -1) {
            if (s_stream.error == MAD_ERROR_BUFLEN) {
                s_needRefill = true;
                continue;                       /* need more bytes */
            }
            if (MAD_RECOVERABLE(s_stream.error))
                continue;                       /* libmad has resynced */
            s_decodeDone = true;                /* unrecoverable */
            break;
        }

        bool isHeaderFrame = false;

        const uint64_t tSynth0 = tickGetCount();
        s_madTicks += tSynth0 - tDecode0;

        if (!s_sawFirstFrame) {
            s_sawFirstFrame = true;
            s_sampleRate = s_frame.header.samplerate;
            s_bitrate    = (uint32_t)s_frame.header.bitrate;
            s_channels   = (s_frame.header.mode == MAD_MODE_SINGLE_CHANNEL) ? 1 : 2;

            if (Dsp_Mono()) FoldFrameToMono(&s_frame);
            mad_synth_frame(&s_synth, &s_frame);
            s_samplesPerFrame = s_synth.pcm.length ? s_synth.pcm.length : 1152;

            if (s_stream.this_frame && s_stream.next_frame > s_stream.this_frame) {
                size_t frameLen = (size_t)(s_stream.next_frame - s_stream.this_frame);
                ParseVbrHeader(s_stream.this_frame, frameLen, &s_frame.header);
            }

            Dsp_Configure(s_sampleRate, s_samplesPerFrame);
            ComputeTotalMs();

            /* A Xing/VBRI frame carries no music - it is a silent frame
             * whose payload is the header itself - so it is parsed and
             * then dropped rather than played. */
            isHeaderFrame = s_hasVbrHeader || s_hasToc;
        } else {
            if (Dsp_Mono()) FoldFrameToMono(&s_frame);
            mad_synth_frame(&s_synth, &s_frame);
        }


        struct mad_pcm *pcm = &s_synth.pcm;

        if (isHeaderFrame || pcm->length == 0)
            continue;

        /* Follow what libmad actually produced rather than what the
         * header said. Half rate halves it, and it can be turned on
         * while a track is playing. */
        /* Follow what libmad actually produced rather than what the
         * header said. Half rate halves it, and it can be turned on
         * while a track is playing. The rate lives in the dsp module;
         * reconfigure whenever the produced rate changes. */
        { static uint32_t s_pcmRate = 0;
          if (pcm->samplerate && pcm->samplerate != s_pcmRate) {
              s_pcmRate = pcm->samplerate;
              Dsp_Configure(pcm->samplerate, s_samplesPerFrame);
          } }

        const mad_fixed_t *left  = pcm->samples[0];
        const mad_fixed_t *right = (pcm->channels == 2) ? pcm->samples[1] : NULL;

        unsigned n = pcm->length;
        if (n > MAD_MAX_SAMPLES) n = MAD_MAX_SAMPLES;

        /* Convert to int16 and hand the block to the shared DSP module,
         * which resamples to the output rate, keeps the visualizer's copy
         * and runs the tone/cut/shaping stages. */
        for (unsigned i = 0; i < n; i++) {
            s_pcmL[i] = ScaleToS16(left[i]);
            s_pcmR[i] = right ? ScaleToS16(right[i]) : s_pcmL[i];
        }

        uint32_t outFrames = Dsp_ResampleFrame(s_pcmL, s_pcmR, n);
        if (outFrames) {
            Dsp_ApplyEffects(Dsp_Out(), outFrames);
            Audio_Write(Dsp_Out(), outFrames);
        }

        /* How much of real time this is costing.
         *
         * Ticks spent turning bytes into audio against the duration of
         * the audio that came out. Below a hundred there is headroom;
         * at a hundred there is none, and everything else the program
         * does has to come out of the ring - which is the whole story of
         * why scrolling seizes at 320 kbps and not at 192.
         *
         * Averaged over a windowful rather than reported per frame: one
         * frame is 26ms of audio and a handful of milliseconds of noise
         * either way, and a number that jumps between 60 and 140 tells
         * nobody anything. */
        s_mp3LoadFrames += outFrames;

        if (s_mp3LoadFrames >= Audio_OutputRate() / 2) {  /* half a second */
            const uint64_t realTicks =
                ((uint64_t)s_mp3LoadFrames * TICK_FREQ) / Audio_OutputRate();
            if (realTicks) {
                s_madPct   = (uint32_t)((s_madTicks   * 100u) / realTicks);
                s_synthPct = (uint32_t)((s_synthTicks * 100u) / realTicks);
            }
            s_madTicks = s_synthTicks = 0;
            s_mp3LoadFrames = 0;
        }

        decoded++;
    }

    /* Only report the track as over once the mixer has drained what was
     * already queued, otherwise the last half second of every song gets
     * cut off by the auto-advance. */
    if (s_decodeDone && Audio_QueuedFrames() == 0)
        return false;

    return true;
}

bool Mp3Decoder_Pump(void)
{
    DEC_LOCK();
    bool more = PumpLocked(MP3_MAX_FRAMES_PER_PUMP);
    DEC_UNLOCK();
    if (!more) s_finished = true;
    return more;
}

/* The main thread's backstop, and the reason it can no longer stall the
 * UI: if the worker already holds the lock then it is doing exactly this
 * work right now, and waiting behind it adds nothing but a frozen screen.
 *
 * That stall was real and it had a precise trigger. Below a quarter of
 * the ring the pump enters catch-up mode, where it ignores the clock and
 * decodes up to twelve frames in one go. At 128 kbps the ring never sinks
 * that far, so it never fired. At 320 kbps it does - and twelve frames at
 * ~18ms each is 216ms with the lock held, which the main thread then sat
 * behind. Hence a slowdown that only ever showed up on high-bitrate
 * files. */
/* On the console this no longer decodes anything, and that is the point.
 *
 * The main thread's stack is the 13.5KB that fits in DTCM below
 * __sp_usr, and a codec does not fit in it. FAAD2's channel_pair_element
 * takes 24320 bytes on its own and dr_flac has a 16384 frame, against
 * libmad's 7104 - so MP3 fitted, which is why this stood for as long as
 * MP3 was the only format. AAC ran off the bottom of DTCM and took the
 * console down with a data abort at 0x02feca70, which is __sp_usr less
 * about 29KB: the stack simply kept going past the end of DTCM.
 *
 * The worker's stack is 64KB, sized from those same measurements, so
 * decoding belongs there and only there. This was already described as
 * an opportunistic top-up rather than something playback depends on -
 * recovery is the boosted worker's job - so there is nothing to replace
 * it with. End of track is still noticed by the worker, which sets
 * s_finished once the ring has drained. */
bool Mp3Decoder_PumpIfIdle(void)
{
#ifdef ARM9
    return s_opened && !s_finished;
#else
    /* The host has no threads, so the tests drive the decoder from here
     * and this stays what it was. */
    bool more = PumpLocked(2);
    if (!more) s_finished = true;
    return more;
#endif
}

/* Whether the decoder is currently being given less to do, and how many
 * times that has happened. On the Test page, because "the sound went
 * dull for a moment" and "the sound broke up" are different faults and
 * the difference is not guessable from the outside. */
bool     Mp3Decoder_ReliefActive(void) { return s_reliefOn; }
uint32_t Mp3Decoder_ReliefCount(void)  { return s_reliefCount; }

bool Mp3Decoder_IsCatchingUp(void)
{
#ifdef ARM9
    return s_workerBoosted;
#else
    return false;
#endif
}

uint32_t Mp3Decoder_CatchUpCount(void)
{
#ifdef ARM9
    return s_boostCount;
#else
    return 0;
#endif
}

void Mp3Decoder_ResetCatchUpCount(void)
{
#ifdef ARM9
    s_boostCount = 0;
#endif
}

uint32_t Mp3Decoder_SeekUs(void)
{
#ifdef ARM9
    return s_seekUs;
#else
    return 0;
#endif
}


bool Mp3Decoder_Finished(void)
{
    return s_finished;
}

#ifdef ARM9
static int DecodeWorker(void *arg)
{
    (void)arg;

    for (;;) {
        bool worked = false;

        /* Cheap, unlocked, and checked every pass: the decision only
         * needs the ring's fill level, which the mixer publishes. */
        uint32_t queued = Audio_QueuedFrames();

        /* Never boosted while scrubbing.
         *
         * A seek empties the ring, so the buffer is always "at risk"
         * during one and the worker would sit above the UI for as long as
         * the button was held - preempting the very drawing the user is
         * watching to see where they have got to. There is no audio to
         * protect mid-scrub: it has already been thrown away and will be
         * refilled when they let go. */
        if (s_scrubbing || s_resuming) {
            if (s_workerBoosted) {
                s_workerBoosted = false;
                threadSetPrio(&s_worker, WORKER_PRIO_IDLE);
            }
        } else if (!s_workerBoosted && queued < BOOST_ON_BELOW &&
                   tickGetCount() >= s_boostBlockUntil) {
            s_workerBoosted = true;
            s_boostCount++;
            s_boostSince = tickGetCount();
            threadSetPrio(&s_worker, WORKER_PRIO_URGENT);
        } else if (s_workerBoosted && queued > BOOST_OFF_ABOVE) {
            s_workerBoosted = false;
            threadSetPrio(&s_worker, WORKER_PRIO_IDLE);
        } else if (s_workerBoosted &&
                   tickGetCount() - s_boostSince > BOOST_MAX_TICKS) {
            /* Held for half a second and the ring is still below the mark,
             * which means the decoder is not merely behind - it is slower
             * than the audio it is producing. Standing down here trades a
             * gap in the sound for a console that answers its buttons. */
            s_workerBoosted = false;
            s_boostBlockUntil = tickGetCount() + BOOST_COOLDOWN;
            threadSetPrio(&s_worker, WORKER_PRIO_IDLE);

            /* And make the work smaller, rather than only deciding who
             * gets to do it. Standing down without this is the cycle
             * described at RELIEF_RELEASE_TICKS: the gap in the sound
             * comes back every half second until the passage ends. */
            if (!s_reliefOn && !s_halfRate) {
                s_reliefOn = true;
                s_reliefCount++;
                ReliefSetHalfRate(true);
            }
        }

        /* Back up again once there is genuinely room, held long enough
         * that recovering is not itself the thing that starts the next
         * shortfall. */
        if (s_reliefOn) {
            if (queued > BOOST_OFF_ABOVE * 2) {
                if (!s_reliefEasySince) s_reliefEasySince = tickGetCount();
                else if (tickGetCount() - s_reliefEasySince > RELIEF_RELEASE_TICKS) {
                    s_reliefOn = false;
                    s_reliefEasySince = 0;
                    ReliefSetHalfRate(false);
                }
            } else {
                s_reliefEasySince = 0;
            }
        }

        /* Nothing to decode during a scrub.
         *
         * Every seek step resets the ring, so anything produced between
         * steps is thrown away unheard - and producing it means holding
         * the decoder lock for a whole MPEG frame, which is time the main
         * thread spends waiting instead of drawing. Standing down for the
         * length of the scrub gives the UI the CPU and the lock both. */
        if (s_scrubbing) {
            threadSleep(2000);
            continue;
        }

        /* The seek a scrub left behind, done here so the main thread
         * never waits for a card access. */
        Mp3Decoder_RunPendingSeek();

        /* Back to audible only once there is enough to play from without
         * immediately running dry again. */
        /* Half the ring - about 250ms - before sound comes back.
         *
         * This was a sixteenth, on the reasoning that a shorter wait
         * meant less silence. That was exactly backwards. A muted mixer
         * does not consume, so the ring refills at full decode speed and
         * waiting for a real cushion costs almost no wall time at all -
         * whereas unmuting at 30ms handed the mixer a buffer it drained
         * in 30ms, and playback then spent a second underrunning its way
         * back up. Those underruns are also what put a climbing "buffer"
         * count on the top screen after every seek.
         *
         * Silence for a moment is clean. Audio that stutters for a second
         * is not, and it costs more of both. */
        if (s_resuming && Audio_QueuedFrames() >= RESUME_READY_FRAMES) {
            s_resuming = false;
            Audio_SetMuted(false);
        }

        DEC_LOCK();
        if (s_opened && !s_finished) {
            if (s_decodeDone) {
                /* Last bytes are decoded; all that is left is to notice
                 * when the ring finally empties. Deliberately not a pump:
                 * pumping here would return "still playing" without doing
                 * any work, and the loop would spin at full tilt for the
                 * closing half second of every track. */
                if (Audio_QueuedFrames() == 0) s_finished = true;
            } else if (Audio_FreeFrames() >= Dsp_MaxOutFrames()) {
                /* One frame per acquisition, then straight back round the
                 * loop. Throughput is unchanged - the re-lock is free when
                 * nobody is contending - but the longest the main thread
                 * can ever wait for the decoder drops from a twelve-frame
                 * catch-up burst to a single frame. */
                if (!PumpLocked(1)) s_finished = true;
                worked = true;

            }
        }
        DEC_UNLOCK();

        /* Park when idle instead of spinning. Sleeping also releases the
         * CPU on the rare occasion the main thread is waiting on the lock,
         * and 2ms is far shorter than the ~500ms the ring holds, so the
         * buffer cannot drain during a nap. */
        if (!worked)
            threadSleep(2000);
    }

    return 0;   /* not reached: the worker lives as long as the program */
}

void Mp3Decoder_StartWorker(void)
{
    if (s_workerRunning) return;
    s_workerRunning = true;

    /* Mutex is a plain zero-initialised object in calico; the static
     * above is already in that state. */

    /* Starts below the main thread; DecodeWorker raises and lowers itself
     * from there according to how much audio is left in the ring. */
    threadPrepare(&s_worker, DecodeWorker, NULL,
                  &s_workerStack[sizeof(s_workerStack)], WORKER_PRIO_IDLE);
    threadStart(&s_worker);

    /* And the cover fetcher, below everything, started here so there is
     * one place that brings the decoder's threads up. */
    if (!s_artRunning) {
        s_artRunning = true;
        threadPrepare(&s_artThread, ArtWorker, NULL,
                      &s_artStack[sizeof(s_artStack)],
                      s_artPace == 0 ? ART_PRIO_PATIENT : ART_PRIO_ACTIVE);
        threadStart(&s_artThread);
    }
}
#else
void Mp3Decoder_StartWorker(void) {}
#endif

bool     Mp3Decoder_DurationIsExact(void) { return s_hasVbrHeader || !s_isVbr; }
uint32_t Mp3Decoder_SampleRate(void)      { return s_sampleRate; }
uint32_t Mp3Decoder_BitrateKbps(void)     { return s_bitrate / 1000; }
int      Mp3Decoder_Channels(void)        { return s_channels; }
bool     Mp3Decoder_IsVbr(void)           { return s_isVbr; }



void Mp3Decoder_Prefill(void)
{
    if (!s_opened) return;

    /* A quarter of the ring is ~125ms - enough that the mixer is never
     * chasing the decoder from a standing start, but short enough that
     * the pause before a track begins is not noticeable. The guard stops
     * this spinning on a track shorter than the target. */
    const uint32_t target = PREFILL_FRAMES;

#ifdef ARM9
    /* Waited for, not done here - see Mp3Decoder_PumpIfIdle for why the
     * main thread must not run a codec.
     *
     * Slept rather than yielded. The worker sits below this thread in
     * priority and calico only round-robins between equals, so a yield
     * hands control straight back and spins without the worker ever
     * running. A millisecond at a time lets it in; the guard caps the
     * wait at four hundred of them, after which playback starts with
     * whatever there is rather than not starting at all. */
    for (int guard = 0; guard < 400; guard++) {
        if (Audio_QueuedFrames() >= target) break;
        if (s_decodeDone || s_finished) break;
        threadSleep(1000);
    }
#else
    for (int guard = 0; guard < 400; guard++) {
        if (Audio_QueuedFrames() >= target) break;
        if (!Mp3Decoder_Pump()) break;
        if (s_decodeDone) break;
    }
#endif
}

uint32_t Mp3Decoder_ElapsedMs(void)
{
    if (!s_opened) return 0;

    /* Wherever the user has pointed, for as long as the file has not
     * caught up with them.
     *
     * That means until the worker has actually performed the seek, not
     * just until the button is released. Reporting the mixer's position
     * in between means reporting the old one - so the readout jumped back
     * to where the track had been and then forward again a moment later,
     * on both screens, every time. */
    if (s_scrubbing || s_seekPending) return s_scrubTargetMs;
    return s_baseMs + (uint32_t)(((uint64_t)Audio_PlayedFrames() * 1000) / Audio_OutputRate());
}

static void ComputeTotalMs(void)
{
    if (s_hasVbrHeader && s_sampleRate) {
        s_totalMs = (uint32_t)(((uint64_t)s_vbrFrames * s_samplesPerFrame * 1000) / s_sampleRate);
        return;
    }

    if (s_bitrate == 0) { s_totalMs = 0; return; }

    uint64_t audioBytes = (uint64_t)(s_fileSize - s_dataStart);
    s_totalMs = (uint32_t)((audioBytes * 8 * 1000) / s_bitrate);
}

uint32_t Mp3Decoder_TotalMs(void)
{
    return s_opened ? s_totalMs : 0;
}

/* Maps a time to a byte offset. With a Xing table of contents this is
 * accurate on VBR files too; without one it falls back to the first
 * frame's bitrate, which is exact for CBR and a guess otherwise. */
static long ByteOffsetForMs(uint32_t ms)
{
    uint32_t total = s_totalMs;

    if (s_hasToc && s_vbrBytes > 0 && total > 0) {
        if (ms > total) ms = total;

        /* Percentage position, interpolated between the two surrounding
         * TOC entries rather than snapped to the nearest whole percent
         * (each entry covers ~2.4s of a four minute track). */
        uint32_t permille = (uint32_t)(((uint64_t)ms * 1000) / total);
        if (permille > 999) permille = 999;

        int a = (int)(permille / 10);
        int b = (a < 99) ? a + 1 : 99;
        uint32_t frac = permille % 10;

        uint32_t va = s_toc[a];
        uint32_t vb = s_toc[b];
        uint32_t v = va + ((vb - va) * frac) / 10;

        return s_dataStart + (long)(((uint64_t)v * s_vbrBytes) / 256);
    }

    if (s_bitrate == 0) return s_dataStart;

    return s_dataStart + (long)(((uint64_t)ms * s_bitrate) / 8000);
}

/* The seek itself, with the lock already held and no refilling. */
static void SeekLocked(uint32_t ms)
{
    if (!s_opened || !s_file) return;

    uint32_t total = Mp3Decoder_TotalMs();
    if (total && ms > total) ms = total;

    long target = ByteOffsetForMs(ms);
    if (target < s_dataStart) target = s_dataStart;
    if (target > s_fileSize)  target = s_fileSize;

    /* Negative means the seek has already happened somewhere that owns
     * the handle; moving it here would undo that. */
    if (target >= 0 && fseek(s_file, target, SEEK_SET) != 0) return;

    mad_stream_finish(&s_stream);
    mad_stream_init(&s_stream);
    /* Whatever was chosen on the Test page survives this. */
    mad_stream_options(&s_stream, MadOptions());
    mad_frame_mute(&s_frame);
    mad_synth_mute(&s_synth);

    s_inputEof      = false;
    s_decodeDone    = false;
    s_prevRemaining = (size_t)-1;
    s_needRefill    = true;

    Dsp_Reset();
    /* The filters' memory is a couple of milliseconds of the audio they
     * just saw. Carried across a seek it is a click. */
    Dsp_ResetFilters();
    Audio_Reset();
    s_baseMs = ms;
    s_finished = false;
}

void Mp3Decoder_SeekToMs(uint32_t ms)
{
    /* While a scrub is running this only records where the user is
     * pointing - the file is not touched at all.
     *
     * Repositioning means an fseek, and on FAT that walks the cluster
     * chain from wherever it is to wherever it needs to be. Doing that
     * ten times a second to land on positions the user is about to leave
     * was the last real cost in a scrub, and by far the largest: every
     * other part of a seek is arithmetic and a few resets. The commit
     * happens once, when they let go. */
    if (s_scrubbing) {
        uint32_t total = Mp3Decoder_TotalMs();
        if (total && ms > total) ms = total;
        s_scrubTargetMs = ms;
        return;
    }

    DEC_LOCK();
    s_finished = false;
    if (!s_opened || !s_file) { DEC_UNLOCK(); return; }

    /* The one implementation, not a second copy of it.
     *
     * This used to repeat SeekLocked's body inline - the clamp, the byte
     * offset, the fseek, the four mad resets, the six flags. Two copies
     * of a seek is two places to teach anything new, and when a format
     * arrived whose position is a byte offset rather than an estimate,
     * only one of them learned: RunPendingSeek jumped correctly and this
     * path, which is the one every ordinary seek takes, did not. */
    SeekLocked(ms);

    DEC_UNLOCK();

    /* Outside the lock, and it has to be: Prefill drives Mp3Decoder_Pump,
     * which takes the same lock, and calico's Mutex is not recursive - a
     * seek would have deadlocked the moment it got here.
     *
     * Skipped entirely while scrubbing. One prefill is up to twelve MPEG
     * frames, around 180ms of decoding, and a held seek asks for another
     * every 150ms - so the main thread never gets back to drawing and the
     * position readout crawls. During a scrub the worker refills instead;
     * it raises itself above the UI when the ring runs low, so it
     * recovers on its own without blocking anything. */
    /* Not after a scrub commit: SetScrubbing follows this with the
     * lighter settle instead. */
    if (!s_scrubbing && !s_committing) Mp3Decoder_Prefill();
}

bool Mp3Decoder_IsScrubbing(void) { return s_scrubbing; }

/* Performs the seek a finished scrub left behind, if there is one.
 *
 * Called by the worker on hardware and directly by the tests, so both
 * exercise the same path - including the window between the button being
 * released and the file actually moving, which is where the position
 * readout used to fall back to the old value. */
void Mp3Decoder_RunPendingSeek(void)
{
    if (!s_seekPending) return;

#ifdef ARM9
    /* Timed, because this is the one part of a seek that happens on the
     * card and the one part whose cost cannot be reasoned about from
     * here - an fseek walks the FAT chain, and how long that takes
     * depends entirely on the flashcart. */
    uint64_t t0 = tickGetCount();
#endif
    DEC_LOCK();
    SeekLocked(s_scrubTargetMs);
    s_seekPending = false;
    DEC_UNLOCK();
#ifdef ARM9
    s_seekUs = (uint32_t)(((tickGetCount() - t0) * 1000000u) / TICK_FREQ);
#endif
}

void Mp3Decoder_SetScrubbing(bool on)
{
    if (on == s_scrubbing) return;

    if (on) {
        /* Start from where playback actually is, so the first nudge moves
         * from the current position rather than from zero. */
        s_scrubTargetMs = Mp3Decoder_ElapsedMs();
    }

    s_scrubbing = on;

    /* Muted on the way in; the worker unmutes once it has refilled, so
     * playback resumes at full buffer rather than from a scrape. */
    if (on) Audio_SetMuted(true);
    /* Letting go is where the single real seek happens, followed by the
     * top-up that keeps the first moment of playback from being fed out
     * of an empty ring. */
    if (!on && s_opened) {
        /* Handed to the worker rather than done here.
         *
         * Both halves of finishing a seek - the fseek, which walks the FAT
         * chain, and decoding enough to play from - were being done on the
         * main thread while it had a screen to keep drawing. Neither has
         * to be: the worker can do both, and the output stays muted until
         * it has caught up, so what the user hears is a clean gap rather
         * than the buffer being scraped. Nothing about the seek is on the
         * drawing thread's critical path any more. */
#ifdef ARM9
        s_seekPending = true;
        s_resuming = true;
#else
        /* No worker in this build, so the caller runs it - which is also
         * what lets a test look at the state in between. */
        s_seekPending = true;
        s_resuming = true;
#endif
    }
}

void Mp3Decoder_SeekBy(int32_t deltaMs)
{
    if (!s_opened) return;

    int64_t target = (int64_t)Mp3Decoder_ElapsedMs() + deltaMs;
    if (target < 0) target = 0;

    Mp3Decoder_SeekToMs((uint32_t)target);
}

/* ---- backend registration -------------------------------------------
 *
 * The facade (decoder.c) forwards MP3 straight to the Mp3Decoder_* engine
 * above; this struct exists so the facade has a uniform handle for the
 * format and so non-MP3 code can identify the active backend. */
DecoderBackend Mp3Backend = {
    .name = "mp3",
    .open = NULL,   /* the MP3 path is driven through Mp3Decoder_Open() */
    .close = NULL,
    .decodeFrame = NULL,
    .seekToMs = NULL,
    .totalMs = NULL,
    .durationExact = NULL,
    .sampleRate = 0, .bitrate = 0, .channels = 2, .vbr = false,
    .title = Mp3Decoder_Title,
    .artist = Mp3Decoder_Artist,
    .setRelief = NULL,
};

bool Mp3Decoder_IsStream(void)
{
    return s_opened && s_sb != NULL;
}
