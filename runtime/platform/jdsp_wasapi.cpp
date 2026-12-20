// Separate Windows transport. One COM apartment owns device, render and clock interfaces.

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <wrl/client.h>
#include "jdsp_wasapi.h"
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
using Microsoft::WRL::ComPtr;
using U = uint32_t;
using Q = uint64_t;
struct State {
    HANDLE quit, ready, go, thread;
    JdspFill fill;
    volatile LONG result;
    U period, channels, capacity;
};
static State g{};
struct Resources {
    HANDLE ev = nullptr, mm = nullptr;
    WAVEFORMATEX *mix = nullptr;
    LPWSTR id = nullptr;
    ~Resources() {
        if (mm)
            AvRevertMmThreadCharacteristics(mm);
        if (ev)
            CloseHandle(ev);
        CoTaskMemFree(id);
        CoTaskMemFree(mix);
    }
};
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        HRESULT hr = (x);                                                                                              \
        if (FAILED(hr))                                                                                                \
            return hr;                                                                                                 \
    } while (0)
static HRESULT run() {
    Resources r;
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioClient3> c;
    CHECK(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)));
    CHECK(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev));
    CHECK(dev->GetId(&r.id));
    CHECK(dev->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr, &c));
    CHECK(c->GetMixFormat(&r.mix));
    auto f = (WAVEFORMATEXTENSIBLE *)r.mix;
    if (r.mix->wFormatTag != WAVE_FORMAT_EXTENSIBLE || r.mix->cbSize < 22 || r.mix->nSamplesPerSec != 48000 ||
        r.mix->wBitsPerSample != 32 || f->SubFormat.Data1 != 3 ||
        !((r.mix->nChannels == 6 && (f->dwChannelMask == 0x60f || f->dwChannelMask == 0x3f)) ||
          (r.mix->nChannels == 2 && f->dwChannelMask == 3)))
        return E_INVALIDARG;
    U def, base, lo, hi, now, cap;
    CHECK(c->GetSharedModeEnginePeriod(r.mix, &def, &base, &lo, &hi));
    CHECK(c->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, lo, r.mix, nullptr));
    WAVEFORMATEX *cur = nullptr;
    CHECK(c->GetCurrentSharedModeEnginePeriod(&cur, &now));
    CoTaskMemFree(cur);
    CHECK(c->GetBufferSize(&cap));
    if (now < 64 || now > 1024 || now > cap)
        return E_INVALIDARG;
    r.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!r.ev)
        return E_FAIL;
    CHECK(c->SetEventHandle(r.ev));
    ComPtr<IAudioRenderClient> out;
    ComPtr<IAudioClock> clock;
    CHECK(c->GetService(IID_PPV_ARGS(&out)));
    CHECK(c->GetService(IID_PPV_ARGS(&clock)));
    Q freq;
    CHECK(clock->GetFrequency(&freq));
    if (!freq)
        return E_FAIL;
    g.period = now;
    g.channels = r.mix->nChannels;
    g.capacity = cap;
    InterlockedExchange(&g.result, 1);
    SetEvent(g.ready);
    HANDLE handles[] = {g.quit, g.go};
    if (WaitForMultipleObjects(2, handles, FALSE, INFINITE) != WAIT_OBJECT_0 + 1)
        return S_OK;
    DWORD task = 0;
    r.mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    handles[1] = r.ev;
    const bool stats = std::getenv("LARECOMP_JDSP_STATS") != nullptr;
    Q frames = 0;
    U tick = 0, target = now;
    LARGE_INTEGER last = {}, fq;
    QueryPerformanceFrequency(&fq);
    for (;;) {
        if (tick) {
            DWORD rc = WaitForMultipleObjects(2, handles, FALSE, 500);
            if (rc == WAIT_OBJECT_0)
                break;
            if (rc != WAIT_OBJECT_0 + 1)
                return E_FAIL;
        }
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        Q pos = 0, stamp = 0;
        HRESULT status = clock->GetPosition(&pos, &stamp);
        if (FAILED(status) && tick)
            return status;
        U pad;
        CHECK(c->GetCurrentPadding(&pad));
        if (pad > cap)
            return E_FAIL;
        if (tick && (q.QuadPart - last.QuadPart) * 48000 > fq.QuadPart * now * 3 / 2) {
            jdsp_late();
        }
        last = q;
        U n = target > pad ? target - pad : 0;

        if (n) {
            BYTE *dst;
            CHECK(out->GetBuffer(n, &dst));
            LARGE_INTEGER request, released;
            if (stats)
                QueryPerformanceCounter(&request);
            U filled = g.fill((float *)dst, n, g.channels, frames);
            CHECK(out->ReleaseBuffer(n, filled == n ? 0 : AUDCLNT_BUFFERFLAGS_SILENT));
            if (stats && filled == n && tick && status == S_OK) {
                QueryPerformanceCounter(&released);
                // IAudioClock timestamps are QPC in units of 100 ns.
                double first =
                    stamp / 10.0 - request.QuadPart * 1e6 / fq.QuadPart + frames * 1e6 / 48000 - pos * 1e6 / freq;
                jdsp_device_timing((unsigned)((released.QuadPart - request.QuadPart) * 1e6 / fq.QuadPart), first);
            }
            frames += n;
        }
        if (!tick)
            CHECK(c->Start());
        if (++tick % 128 == 0) {
            ComPtr<IMMDevice> selected;
            CHECK(en->GetDefaultAudioEndpoint(eRender, eConsole, &selected));
            LPWSTR id = nullptr;
            CHECK(selected->GetId(&id));
            bool same = !wcscmp(r.id, id);
            CoTaskMemFree(id);
            if (!same)
                return AUDCLNT_E_DEVICE_INVALIDATED;
        }
    }
    c->Stop();
    return S_OK;
}
static DWORD WINAPI worker(void *) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        hr = run();
        CoUninitialize();
    }
    if (FAILED(hr)) {
        jdsp_device_lost((U)hr);
        InterlockedExchange(&g.result, -1);
        SetEvent(g.ready);
    }
    return 0;
}
int jdsp_open(JdspFill fill, unsigned *spec) {
    g = {};
    g.fill = fill;
    g.quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g.ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g.go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g.quit || !g.ready || !g.go)
        return 0;
    g.thread = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
    if (!g.thread || WaitForSingleObject(g.ready, 4000) != WAIT_OBJECT_0 || g.result != 1)
        return 0;
    spec[0] = g.period;
    spec[1] = g.channels;
    spec[2] = g.capacity;
    return 1;
}
void jdsp_start(void) { SetEvent(g.go); }
// A failed open never leaves a callback using the guest's transport.
void jdsp_cancel(void) {
    if (g.quit)
        SetEvent(g.quit);
    if (g.thread && WaitForSingleObject(g.thread, 4000) != WAIT_OBJECT_0)
        return;
    for (auto h : {g.thread, g.quit, g.ready, g.go})
        if (h)
            CloseHandle(h);
    g = {};
}
