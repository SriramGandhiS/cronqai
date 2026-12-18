#include "live_audio.h"
#include "common.h"
#include "com_support.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace cronq {
namespace live_audio {
namespace {

std::atomic<bool> g_running{false};
std::thread g_loopbackThread;
std::thread g_micThread;
std::mutex g_cbMutex;
AudioChunkCallback g_callback;

void CaptureEndpoint(EDataFlow flow, DWORD streamFlags, const char* label) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInit = SUCCEEDED(hr);

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    WAVEFORMATEX* pwfx = nullptr;

    do {
        hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              IID_PPV_ARGS(enumerator.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) break;
        hr = enumerator->GetDefaultAudioEndpoint(flow, eConsole, device.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
            LogErr("LIVE_AUDIO", "%s GetDefaultAudioEndpoint failed hr=0x%08lX", label, hr);
            break;
        }
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(client.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) break;
        hr = client->GetMixFormat(&pwfx);
        if (FAILED(hr) || !pwfx) break;

        const REFERENCE_TIME hnsBuffer = 1000000;  // 100 ms
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags, hnsBuffer, 0, pwfx, nullptr);
        if (FAILED(hr)) {
            LogErr("LIVE_AUDIO", "%s Initialize failed hr=0x%08lX", label, hr);
            break;
        }
        hr = client->GetService(IID_PPV_ARGS(capture.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) break;
        hr = client->Start();
        if (FAILED(hr)) break;

        const uint32_t srcRate = pwfx->nSamplesPerSec;
        const uint16_t channels = pwfx->nChannels;
        const bool isFloat = (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
                             (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && pwfx->wBitsPerSample == 32);
        const double step = static_cast<double>(srcRate) / 16000.0;
        double phase = 0.0;
        std::vector<int16_t> outBuf;
        outBuf.reserve(1600);

        Log("LIVE_AUDIO", "%s started (%u Hz, %u ch).", label, srcRate, channels);

        while (g_running.load(std::memory_order_relaxed)) {
            Sleep(20);
            UINT32 packetLength = 0;
            while (SUCCEEDED(capture->GetNextPacketSize(&packetLength)) && packetLength > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;

                outBuf.clear();
                if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && isFloat && data) {
                    const float* fdata = reinterpret_cast<const float*>(data);
                    while (phase < static_cast<double>(frames)) {
                        const uint32_t idx = static_cast<uint32_t>(phase);
                        float sum = 0.0f;
                        for (uint16_t c = 0; c < channels; ++c) {
                            sum += fdata[idx * channels + c];
                        }
                        float mono = sum / static_cast<float>(channels);
                        if (mono > 1.0f) mono = 1.0f;
                        if (mono < -1.0f) mono = -1.0f;
                        outBuf.push_back(static_cast<int16_t>(mono * 32767.0f));
                        phase += step;
                    }
                    phase -= static_cast<double>(frames);
                }
                capture->ReleaseBuffer(frames);

                if (!outBuf.empty()) {
                    std::lock_guard<std::mutex> lk(g_cbMutex);
                    if (g_callback) g_callback(outBuf.data(), outBuf.size());
                }
            }
        }
        client->Stop();
        Log("LIVE_AUDIO", "%s stopped.", label);
    } while (false);

    if (pwfx) CoTaskMemFree(pwfx);
    capture.Reset();
    client.Reset();
    device.Reset();
    enumerator.Reset();
    if (comInit) CoUninitialize();
}

}  // namespace

bool Start(AudioChunkCallback cb) {
    if (g_running.load()) return true;
    {
        std::lock_guard<std::mutex> lk(g_cbMutex);
        g_callback = std::move(cb);
    }
    g_running.store(true);
    // Stream a single clean 16kHz mono PCM source (Microphone) so two unsynchronized
    // WASAPI streams never interleave and corrupt the Deepgram WebSocket audio.
    g_micThread = std::thread([]() { CaptureEndpoint(eCapture, 0, "Microphone"); });
    return true;
}

void Stop() {
    g_running.store(false);
    if (g_loopbackThread.joinable()) g_loopbackThread.join();
    if (g_micThread.joinable()) g_micThread.join();
    std::lock_guard<std::mutex> lk(g_cbMutex);
    g_callback = nullptr;
}

bool IsRunning() { return g_running.load(); }

}  // namespace live_audio
}  // namespace cronq
