#include "rt.h"
#include "jdsp.h"
#include "settings.h"
#include "hle/game.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <SDL3/SDL.h>
#include "jdsp/profiles.h"
#include "jdsp/fir_stereo.h"
#undef D8

// Frames, monotone within one boot. One guest writer and one endpoint reader.
// Capacity protects against bursts, it does not set the requested lead.
enum { CAP = 8192 };
static struct {
    int profile;
    Choice choices[256];
    V32History history[256];
    Fir8 surround;
    FirStereo stereo;
    float samples[CAP][4];
    atomic_uint tick, voices, pcm, guards, rear;
    uint64_t issued;
    bool owns, paced, low, stock_low, stereo_mode;
    atomic_bool active;
    atomic_uint video_decoders, movie_outputs;
    atomic_uint_fast64_t movie_until;
    unsigned period;
    atomic_uint_fast64_t written, read, demand, delivered;
    atomic_uint gaps;
    float gain;
} audio;

// Optional, bounded pre-volume counters. No audio recording or file I/O.
static bool measure;
static atomic_uint peaks[6], blocks, misses, late, movie_ticks, stereo_rear;
static atomic_uint movie_peak, movie_pcm_errors;
static atomic_uint_fast64_t movie_pcm_frames, movie_nonzero_frames, movie_muted_frames;
// Microsecond histograms are used only by the optional diagnostics.
// Bucket widths are one microsecond for fill and ten for clock estimates.
enum { BINS = 5001 };
typedef struct {
    atomic_uint bins[BINS], maximum;
    atomic_uint_fast64_t sum;
} Timing;
static Timing filling, release, modeled;

static void observe(Timing *t, unsigned us, unsigned width) {
    unsigned bucket = us / width;
    ++t->bins[bucket < BINS ? bucket : BINS - 1];
    t->sum += us;
    if (us > t->maximum)
        t->maximum = us;
}

static void report_timing(const char *label, Timing *t, unsigned width) {
    uint64_t n = 0, c = 0;
    unsigned p50 = 0, p95 = 0, p99 = 0;
    for (unsigned i = 0; i < BINS; i++)
        n += t->bins[i];
    if (!n)
        return;
    for (unsigned i = 0; i < BINS; i++) {
        c += t->bins[i];
        if (100 * c < 50 * n)
            p50 = i + 1;
        if (100 * c < 95 * n)
            p95 = i + 1;
        if (100 * c < 99 * n)
            p99 = i + 1;
    }
    LOG("[jdsp] %s us n %llu avg %.2f median %u p95 %u p99 %u max %u last bin %u\n", label, (unsigned long long)n,
        (double)t->sum / n, p50 * width, p95 * width, p99 * width, t->maximum, t->bins[BINS - 1]);
}

void jdsp_device_timing(unsigned us, double estimated) {
    observe(&release, us, 1);
    if (estimated >= 0 && estimated < 1000000)
        observe(&modeled, (unsigned)estimated, 10);
}
static void peak(unsigned ch, float sample) {
    unsigned v = (unsigned)__builtin_fabsf(sample);
    if (v > atomic_load(&peaks[ch]))
        atomic_store(&peaks[ch], v);
}

void jdsp_stock_meter(const short *s, unsigned frames, unsigned channels) {
    if (!measure || !s || channels > 6)
        return;
    for (unsigned i = 0; i < frames; i++)
        for (unsigned j = 0; j < channels; j++)
            peak(j, *s++);
    ++blocks;
}

// The decoder lifetime is authoritative for WebM movies. THP also has an
// extra guest callback; retain its activity across adjacent idle callbacks.
// A single idle callback is not the end of a film.
bool jdsp_movie_source(void) {
    return jdsp_active() && (atomic_load(&audio.video_decoders) != 0 ||
           atomic_load(&audio.written) < atomic_load(&audio.movie_until));
}

void jdsp_movie_video(bool start) {
    if (start) {
        if (atomic_fetch_add(&audio.video_decoders, 1) == 0 && jdsp_active())
            LOG("[jdsp] video started; complete guest movie audio selected\n");
    } else {
        unsigned n = atomic_load(&audio.video_decoders);
        while (n && !atomic_compare_exchange_weak(&audio.video_decoders, &n, n - 1)) {}
        if (n == 1 && jdsp_active())
            LOG("[jdsp] video stopped; draining movie audio before direct playback\n");
    }
}

// A shadow stream owns this hold from the first movie descriptor until its
// SDL tail has drained (or that stream is closed). Never unmute the direct
// stream merely because the decoder has stopped.
void jdsp_movie_hold(bool start) {
    if (start) atomic_fetch_add(&audio.movie_outputs, 1);
    else atomic_fetch_sub(&audio.movie_outputs, 1);
}

uint64_t jdsp_delivered(void) { return atomic_load(&audio.delivered); }

void jdsp_movie_meter(const short *s, unsigned frames, unsigned channels, bool queued) {
    if (!measure) return;
    if (!queued || !s || !channels || channels > 6) {
        ++movie_pcm_errors;
        return;
    }
    movie_pcm_frames += frames;
    for (unsigned i = 0; i < frames; ++i) {
        unsigned maximum = 0;
        for (unsigned j = 0; j < channels; ++j) {
            int x = *s++;
            unsigned v = x < 0 ? (unsigned)-x : (unsigned)x;
            if (v > maximum) maximum = v;
        }
        if (maximum) ++movie_nonzero_frames;
        if (maximum > atomic_load(&movie_peak)) atomic_store(&movie_peak, maximum);
    }
}

static void jdsp_stats(void) {
    if (!measure)
        return;
    LOG("[jdsp] late device events %u, extra movie callbacks %u, stereo nonzero rear frames %u\n", late, movie_ticks,
        stereo_rear);
    LOG("[jdsp] movie PCM queued %llu nonzero %llu peak %u errors %u muted direct frames %llu\n",
        (unsigned long long)atomic_load(&movie_pcm_frames),
        (unsigned long long)atomic_load(&movie_nonzero_frames), movie_peak, movie_pcm_errors,
        (unsigned long long)atomic_load(&movie_muted_frames));
    report_timing("fill", &filling, 1);
    report_timing("request to release", &release, 1);
    report_timing("request to first frame clock model", &modeled, 10);
    LOG("[jdsp] pre-gain peaks %u %u %u %u %u %u blocks %u misses %u\n", peaks[0], peaks[1], peaks[2], peaks[3],
        peaks[4], peaks[5], blocks, misses);
}

// This historical guest ABI controls the DMA/scene schedule, not the
// user's buffering preference. Both HQ modes use the validated single-tick
// schedule. The allocation remains fixed until reboot even after fallback.
uint32_t rt_jdsp_low(void) { return audio.paced; }
const char *jdsp_profile_name(void) {
    if (!jdsp_active()) return "Stock Switch";
    if (audio.profile == AUDIO_QUALITY_ADAPTIVE) return "Wii HQ";
    if (audio.profile == AUDIO_QUALITY_CLARITY) return "Wii Clarity";
    return "Wii Classic+";
}
bool jdsp_low_latency(void) { return audio.low; }
bool jdsp_stock_low(void) { return audio.stock_low; }
bool jdsp_active(void) { return atomic_load(&audio.active); }
int jdsp_channels(void) { return jdsp_active() ? (audio.stereo_mode ? 2 : 6) : 0; }

#ifdef _WIN32
#include <windows.h>
static HANDLE wake, done;

// Only the audio worker threads, never the game or presenting thread.
static DWORD boot_thread;
static void prioritize(void) {
    static _Thread_local bool raised;
    if (raised || !audio.paced || GetCurrentThreadId() == boot_thread)
        return;
    int prior = GetThreadPriority(GetCurrentThread());
    if (prior >= THREAD_PRIORITY_LOWEST && prior < THREAD_PRIORITY_HIGHEST)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    raised = true;
}
#include "platform/jdsp_wasapi.h"
#include "jdsp/star_tail.h"

void jdsp_late(void) { ++late; }
void jdsp_device_lost(unsigned error) {
    atomic_store(&audio.active, false);
    if (wake)
        SetEvent(wake);
    LOG("[jdsp] device unavailable (%08x), compatibility playback via AudioOut\n", error);
}

// DMA may issue one tick, then has to observe its publication before
// issuing another. Only the guest owns the decoder and sequencing state.
uint32_t rt_jdsp_wait(uint64_t running) {
    if (!jdsp_active() && !audio.owns)
        return 0;
    prioritize();
    while (jdsp_active()) {
        uint64_t end = atomic_load(&audio.written);
        if (!LD8(running))
            return 1;
        if (end < atomic_load(&audio.demand) && (!audio.owns || end != audio.issued)) {
            audio.issued = end;
            audio.owns = true;
            return 1;
        }
        if (WaitForSingleObject(wake, 50) != WAIT_OBJECT_0) {
            atomic_store(&audio.active, false);
            LOG("[jdsp] DMA timeout, reverting to AudioOut\n");
            break;
        }
    }
    bool resume = audio.owns;
    audio.owns = false;
    return resume;
}
uint32_t rt_jdsp_rearm(void) { return audio.owns && jdsp_active(); }

static uint64_t reserve_frames(void) { return audio.low ? 0 : 2ull * audio.period; }
static uint64_t startup_frames(void) { return audio.low ? 120 : audio.period + reserve_frames(); }

static unsigned fill(float *dst, unsigned n, unsigned channels, uint64_t position) {
    uint64_t started = measure ? SDL_GetTicksNS() : 0;
    memset(dst, 0, n * channels * sizeof(float));
    uint64_t read = atomic_load(&audio.read);
    if (!jdsp_active())
        return 0;
    // Publish the next device request in both modes, even if the ring
    // already has enough frames. Reserve changes lead, not the guest clock.
    atomic_store(&audio.demand, read + n + reserve_frames());
    SetEvent(wake);
    if (atomic_load(&audio.written) < read + n) {
        uint64_t start = SDL_GetTicksNS();
        while (atomic_load(&audio.written) < read + n && jdsp_active()) {
            uint64_t budget = (uint64_t)audio.period * 1000000 / 60; // 80% of a 48 kHz period
            if (SDL_GetTicksNS() - start >= budget || WaitForSingleObject(done, 1) == WAIT_FAILED)
                break;
        }
    }
    if (!jdsp_active())
        return 0;
    if (atomic_load(&audio.written) < read + n) {
        atomic_fetch_add(&audio.gaps, 1);
        return 0;
    }
    extern bool skip_running(void);
    bool movie = jdsp_movie_source() || atomic_load(&audio.movie_outputs) != 0;
    float gain = (movie || skip_running()) ? 0 : audio.gain * g_settings.volume / 32768.f;
    if (measure && movie) movie_muted_frames += n;
    for (unsigned i = 0; i < n; ++i) {
        const float *s = audio.samples[(read + i) % CAP];
        dst[0] = s[0] * gain;
        dst[1] = s[1] * gain;
        if (channels == 6) {
            dst[4] = s[2] * gain;
            dst[5] = s[3] * gain;
        }
        if (measure) {
            peak(0, s[0]);
            peak(1, s[1]);
            if (channels == 6) {
                peak(2, dst[2]);
                peak(3, dst[3]);
                peak(4, s[2]);
                peak(5, s[3]);
            }
        }
        dst += channels;
    }
    if (measure) {
        unsigned us = (unsigned)((SDL_GetTicksNS() - started) / 1000);
        ++blocks;
        observe(&filling, us, 1);
        if (us * 48ull > n * 1000ull)
            ++misses;
    }
    atomic_store(&audio.read, read + n);
    atomic_fetch_add(&audio.delivered, n);
    return n;
}

// Never release a partial guest descriptor. A shortage of shadow data
// cannot shorten the device request, including the first 0/128/448 frames.
JdspRoute jdsp_shadow(uint64_t end, volatile bool *quit) {
    uint64_t start = SDL_GetTicks();
    while (jdsp_active() && !*quit) {
        // A movie descriptor must be sent to SDL, not discarded or held
        // until the independent direct device has delivered its shadow.
        if (jdsp_movie_source()) return JDSP_ROUTE_MOVIE;
        if (end <= jdsp_delivered()) return JDSP_ROUTE_DIRECT;
        if (SDL_GetTicks() - start > 500) {
            atomic_store(&audio.active, false);
            SetEvent(wake);
            LOG("[jdsp] playback stalled, reverting to AudioOut\n");
            break;
        }
        SDL_Delay(1);
    }
    return JDSP_ROUTE_STOCK;
}

static void jdsp_stop(void) {
    atomic_store(&audio.active, false);
    if (wake)
        SetEvent(wake);
    jdsp_cancel();
    if (wake)
        CloseHandle(wake);
    if (done)
        CloseHandle(done);
    wake = done = NULL;
}

void jdsp_report(void) {
    jdsp_stats();
    if (!audio.tick && !jdsp_active())
        return;
    LOG("[jdsp] ticks %u voices %u pcm %u guards %u rear %u delivered %llu gaps %u\n", audio.tick, audio.voices,
        audio.pcm, audio.guards, audio.rear, (unsigned long long)atomic_load(&audio.delivered),
        atomic_load(&audio.gaps));
}

void jdsp_boot(const char *exefs) {
    measure = getenv("LARECOMP_JDSP_STATS") != NULL;
    memset(&audio, 0, sizeof audio);
    if (strcmp(game_info()->id, "smg2"))
        return;
    char path[1100], id[65];
    unsigned char header[96];
    snprintf(path, sizeof path, "%s/main", exefs);
    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    size_t n = fread(header, 1, sizeof header, f);
    fclose(f);
    if (n != sizeof header)
        return;
    for (int i = 0; i < 32; i++)
        snprintf(id + 2 * i, 3, "%02x", header[64 + i]);
    if (strcmp(id, "4c4513d976582b4a7a766401a8ea6dbf199e2769000000000000000000000000")) {
        LOG("[jdsp] unrecognized build, Stock Switch only\n");
        return;
    }
    audio.profile = g_settings.audio_quality;
    if (audio.profile <= AUDIO_QUALITY_STOCK || audio.profile >= AUDIO_QUALITY_COUNT) {
        audio.stock_low = g_settings.low_latency_audio;
        LOG("[jdsp] Stock Switch, reduced host buffering %d\n", audio.stock_low);
        return;
    }
    const char *mute = getenv("LARECOMP_NO_AUDIO");
    if (mute && strcmp(mute, "0"))
        return;
    unsigned spec[3];
    wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    done = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!wake || !done || g_settings.speakers == SPEAKERS_71 || !jdsp_open(fill, spec)) {
        LOG("[jdsp] unsupported endpoint or layout, Stock Switch / standard buffering\n");
        jdsp_stop();
        return;
    }
    LOG("[jdsp] period %u capacity %u\n", spec[0], spec[2]);
    audio.stereo_mode = spec[1] == 2 || g_settings.speakers == SPEAKERS_STEREO;
    audio.gain = getenv("LARECOMP_AUDIO_GAIN") ? (float)atof(getenv("LARECOMP_AUDIO_GAIN")) : 1.f;
    audio.low = g_settings.low_latency_audio;
    audio.paced = true;
    boot_thread = GetCurrentThreadId();
    audio.period = spec[0];
    atomic_store(&audio.demand, startup_frames());
    char bank[1400];
    int len = snprintf(bank, sizeof bank, "%s/../romfs/AudioRes/Waves/B74take_27.aw", exefs);
    if (len < 0 || (size_t)len >= sizeof bank || !star_load(bank, music_table(audio.profile)))
        LOG("[jdsp] Power Star bank unavailable or modified, keeping guest jingle duration\n");
    atomic_store(&audio.active, true);
    LOG("[jdsp] %s, low latency %d, mix %d, endpoint %u\n", jdsp_profile_name(), audio.low, audio.stereo_mode ? 2 : 4, spec[1]);
    LOG("[jdsp] audio fix 1: single-tick clock, reserve %llu frames, decoder-owned movie route\n",
        (unsigned long long)reserve_frames());
}
#else
void jdsp_boot(const char *exefs) {
    if (!strcmp(game_info()->id, "smg2"))
        LOG("[jdsp] Stock Switch, standard buffering on this backend\n");
}

void jdsp_report(void) {}
uint32_t rt_jdsp_wait(uint64_t running) { return 0; }
uint32_t rt_jdsp_rearm(void) { return 0; }
JdspRoute jdsp_shadow(uint64_t end, volatile bool *quit) { return JDSP_ROUTE_STOCK; }
#endif

// The two decoder exits precede Nintendo's filter, envelope and effect sends.
static void voice(Cpu *c, bool pcm) {
    uint64_t j = c->x[19];
    if (!j) {
        audio.guards++;
        return;
    }
    unsigned slot = LD16(j + 0x7aa), pitch = LD16(j + 0x1284), phase = LD16(j + 0x12e0);
    unsigned len = (phase + pitch * 80u) >> 12;
    if (slot >= 256 || (pcm && (j != c->x[0] || c->x[2] != c->sp + 160 || len > 192 || len != c->x[16]))) {
        audio.guards++;
        return;
    }
    const int16_t *src = (const int16_t *)(uintptr_t)(pcm ? c->x[2] : c->sp);
    int16_t *dst = (int16_t *)(uintptr_t)c->x[pcm ? 1 : 20];
    V32History *history = audio.history + slot;
    const int restart = LD16(j + 0x1288) != 0;
    const int ok = audio.profile == AUDIO_QUALITY_ADAPTIVE
        ? adaptive_voice(history, &audio.choices[slot], audio.tick, pitch, phase, len, restart, pcm, src, dst)
        : v32_render_using(history, audio.tick, pitch, phase, len, restart, src, dst, music_table(audio.profile));
    if (!ok)
        audio.guards++;
    else if (pcm)
        audio.pcm++;
    else
        audio.voices++;
}

void rt_jdsp_tick(Cpu *c, uint32_t op) {
    if (!jdsp_active())
        return;
    // THP may alternate active and idle branches within a device block.
    // Keep its route alive for two periods after the last active callback;
    // WebM also has an explicit, independently tracked decoder lifetime.
    if (op >= 4) {
        if (op == 4) {
            if (measure) ++movie_ticks;
            atomic_store(&audio.movie_until, atomic_load(&audio.written) + 2ull * audio.period + 120);
        }
        return;
    }
#ifdef _WIN32
    if (op == 2 || op == 3)
        prioritize();
#endif
    if (op == 3)
        return;
    if (op < 2) {
        voice(c, op == 1);
        return;
    }
    uint64_t j = c->x[19], end = atomic_load(&audio.written);
    bool rear = LD64(j + 0x68) != 0;
    if (rear)
        ++audio.rear;
    if (end + 120 - atomic_load(&audio.read) > CAP) {
        atomic_store(&audio.active, false);
        LOG("[jdsp] overflow, reverting to AudioOut (written %llu read %llu demand %llu)\n",
            (unsigned long long)end, (unsigned long long)atomic_load(&audio.read),
            (unsigned long long)atomic_load(&audio.demand));
        return;
    }
    // Post-master S16. A null surround sink skips construction of the
    // stack buses, so never read them on that branch.
    short bus[320];
    float block[120][4];
    if (audio.stereo_mode) {
        float stereo[120][2];
        for (int i = 0; i < 80; i++) {
            if (measure && rear && (LD16(c->sp + 0xa0 + 2 * i) || LD16(c->sp + 2 * i)))
                ++stereo_rear;
            bus[2 * i] = LD16(j + 0xc70 + 2 * i);
            bus[2 * i + 1] = LD16(j + 0xd30 + 2 * i);
        }
        tick_stereo(&audio.stereo, bus, stereo);
        for (int i = 0; i < 120; i++) {
            block[i][0] = stereo[i][0];
            block[i][1] = stereo[i][1];
            block[i][2] = block[i][3] = 0;
        }
    } else {
        for (int i = 0; i < 80; i++) {
            bus[4 * i] = LD16(j + 0xd30 + 2 * i);
            bus[4 * i + 1] = LD16(j + 0xc70 + 2 * i);
            bus[4 * i + 2] = rear ? LD16(c->sp + 0xa0 + 2 * i) : 0;
            bus[4 * i + 3] = rear ? LD16(c->sp + 2 * i) : 0;
        }
        tick8(&audio.surround, bus, block);
    }
#ifdef _WIN32
    star_tail(block);
#endif
    for (int i = 0; i < 120; i++)
        memcpy(audio.samples[(end + i) % CAP], block[i], sizeof block[i]);
    ++audio.tick;
    atomic_store(&audio.written, end + 120);
#ifdef _WIN32
    SetEvent(wake);
    SetEvent(done);
    uint64_t start = startup_frames();
    if (end < start && end + 120 >= start)
        jdsp_start();
#endif
}
