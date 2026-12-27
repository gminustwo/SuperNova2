// Windows unit test. Uses the real filter and consumer without an endpoint.
#include <assert.h>
#include "../../runtime/jdsp.c"
Settings g_settings;
bool skip_running(void) { return false; }
void rt_log(const char *fmt, ...) {}
const GameInfo *game_info(void) { return NULL; }
int jdsp_open(JdspFill fn, unsigned *format) { return 1; }
void jdsp_cancel(void) {}
void jdsp_start(void) {}

int main(void) {
    wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    done = CreateEventW(NULL, FALSE, FALSE, NULL);
    assert(wake && done);
    for (int quality = AUDIO_QUALITY_CLASSIC; quality < AUDIO_QUALITY_COUNT; ++quality) {
        audio.profile = quality;
        for (unsigned period = 64; period <= 1024; period += 32) {
            audio.period = period;
            audio.low = false;
            const float (*table)[512][32] = music_table(audio.profile);
            assert(reserve_frames() == 2 * period);
            audio.low = true;
            assert(!reserve_frames() && table == music_table(audio.profile));
        }
    }
    audio.active = true;
    audio.gain = 1;
    audio.low = true;
    audio.paced = true;
    audio.period = 480;
    float dst[2048 * 6];
    unsigned sizes[] = {480, 480, 480, 64, 96, 128, 160, 441, 512, 1024};
    unsigned available[] = {0, 128, 448};
    uint64_t cursor = 0;
    for (unsigned j = 0; j < 1000; j++) {
        unsigned n = sizes[j % 10];
        while (audio.written < cursor + n) {
            uint64_t w = audio.written;
            for (int i = 0; i < 120; i++)
                for (int k = 0; k < 4; k++)
                    audio.samples[(w + i) % CAP][k] = (float)(((w + i) % 16384) + k + 1);
            audio.written += 120;
        }
        g_settings.volume = 0.5f * (j % 3);
        assert(fill(dst, n, 6, cursor) == n);
        for (int i = 0; i < n; i++) {
            const float *p = dst + i * 6;
            assert(!p[2] && !p[3]);
            for (int k = 0; k < 4; k++)
                assert(p[k < 2 ? k : k + 2] == (float)(((cursor + i) % 16384) + k + 1) * g_settings.volume / 32768.f);
        }
        if (j < 3) {
            volatile bool quit = false;
            assert(jdsp_shadow(cursor + available[j], &quit) == JDSP_ROUTE_DIRECT);
        }
        cursor += n;
        assert(audio.read == cursor && audio.delivered == cursor && !audio.gaps);
    }
    // Decoder lifecycle, not an idle THP branch, controls the movie route.
    volatile bool quit = false;
    jdsp_movie_video(true);
    jdsp_movie_video(true);
    assert(jdsp_shadow(cursor + CAP, &quit) == JDSP_ROUTE_MOVIE);
    jdsp_movie_video(false);
    assert(jdsp_movie_source());
    jdsp_movie_hold(true);
    jdsp_movie_video(false);
    assert(!jdsp_movie_source());
    while (audio.written < cursor + 480) audio.written += 120;
    assert(fill(dst, 480, 6, cursor) == 480);
    for (int i = 0; i < 480 * 6; i++) assert(!dst[i]);
    cursor += 480;
    jdsp_movie_hold(false);
    audio.active = false;
    assert(!fill(dst, 480, 6, cursor));
    for (int i = 0; i < 480 * 6; i++)
        assert(!dst[i]);
    assert(audio.read == cursor);
    // Same producer ABI, independent reserve. No need for the seven-tick
    // guest path in Standard. The hardware request is still its real size.
    memset(&audio, 0, sizeof audio);
    audio.active = true;
    audio.paced = true;
    audio.low = false;
    audio.period = 480;
    audio.gain = 1;
    g_settings.volume = 1;
    assert(rt_jdsp_low() && !jdsp_low_latency());
    assert(startup_frames() == 1440 && reserve_frames() == 960);
    for (unsigned j = 0; j < 1000; j++) {
        unsigned n = sizes[j % 10];
        uint64_t before = audio.read;
        while (audio.written < before + n + reserve_frames()) {
            uint64_t w = audio.written;
            for (int i = 0; i < 120; i++)
                for (int k = 0; k < 4; k++) audio.samples[(w + i) % CAP][k] = (float)(k + 1);
            audio.written += 120;
        }
        assert(fill(dst, n, 6, before) == n);
        assert(audio.demand == before + n + 960 && audio.read == before + n);
        assert(audio.written - audio.read >= 960 && audio.written - audio.read < 1080);
        for (unsigned i = 0; i < n; i++) {
            assert(dst[i*6] == 1.f/32768.f && dst[i*6+1] == 2.f/32768.f);
            assert(!dst[i*6+2] && !dst[i*6+3]);
            assert(dst[i*6+4] == 3.f/32768.f && dst[i*6+5] == 4.f/32768.f);
        }
    }
    assert(!audio.gaps);
    CloseHandle(wake);
    CloseHandle(done);
    puts("PASS: both HQ modes, variable requests, independent reserve, gain, channel order, partial shadow, movie lifetime/tail, disabled output");
}
