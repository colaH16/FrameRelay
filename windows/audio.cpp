#include "audio.hpp"

#include <windows.h>
#include <objbase.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ks.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>

using Microsoft::WRL::ComPtr;

namespace {
void check(HRESULT hr, const char* operation)
{
    if (FAILED(hr)) {
        char message[180]{};
        std::snprintf(message, sizeof message, "WASAPI: %s failed (0x%08lX)", operation,
                      static_cast<unsigned long>(hr));
        throw std::runtime_error(message);
    }
}

// AC-003. Windows also defines 8-channel layouts with front-wide speakers.
// A count alone cannot distinguish those from the OBS 7.1 surround layout.
bool supported(const WAVEFORMATEX& format)
{
    if (format.wFormatTag != WAVE_FORMAT_EXTENSIBLE ||
        format.cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
        return false;
    const auto& ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(format);
    return format.nChannels == 8 && format.nSamplesPerSec == 48000 &&
           format.wBitsPerSample == 32 && format.nBlockAlign == 8 * sizeof(float) &&
           ext.Samples.wValidBitsPerSample == 32 &&
           ext.dwChannelMask == KSAUDIO_SPEAKER_7POINT1_SURROUND &&
           IsEqualGUID(ext.SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
}
} // namespace

struct Audio::Impl {
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
};

Audio::Audio() : impl_(std::make_unique<Impl>())
{
    ComPtr<IMMDeviceEnumerator> devices;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                           IID_PPV_ARGS(devices.GetAddressOf())), "create device enumerator");
    ComPtr<IMMDevice> device;
    check(devices->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf()),
          "find default playback device");
    check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(impl_->client.GetAddressOf())),
          "activate default playback device");

    WAVEFORMATEX* raw = nullptr;
    check(impl_->client->GetMixFormat(&raw), "get mix format");
    std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> format(raw, &CoTaskMemFree);
    if (!format || !supported(*format)) {
        throw std::runtime_error(
            "Set the default Windows playback device to 7.1 surround at 48 kHz "
            "(WASAPI float mix, speaker mask 0x63F).");
    }

    check(impl_->client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                    1000000, 0, format.get(), nullptr), "initialize loopback");
    check(impl_->client->GetService(IID_PPV_ARGS(impl_->capture.GetAddressOf())),
          "get capture client");
    check(impl_->client->Start(), "start loopback");
}

Audio::~Audio()
{
    impl_->client->Stop();
}

bool Audio::next(std::vector<float>& samples, uint64_t& timestamp_ns)
{
    BYTE* data = nullptr;
    UINT32 frames = 0;
    DWORD flags = 0;
    UINT64 qpc100ns = 0;
    auto* capture = impl_->capture.Get();
    const HRESULT hr = capture->GetBuffer(&data, &frames, &flags, nullptr, &qpc100ns);
    if (hr == AUDCLNT_S_BUFFER_EMPTY)
        return false;
    check(hr, "read loopback packet");

    // Never hold a WASAPI buffer across a socket write. Even allocation failure
    // or an unreliable device timestamp must release the outstanding packet.
    try {
        if (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)
            throw std::runtime_error("WASAPI: playback device reported an invalid timestamp.");
        samples.resize(static_cast<size_t>(frames) * 8);
        if (flags & AUDCLNT_BUFFERFLAGS_SILENT)
            std::fill(samples.begin(), samples.end(), 0.0f);
        else if (data)
            std::memcpy(samples.data(), data, samples.size() * sizeof(float));
        else
            throw std::runtime_error("WASAPI: missing audio data.");
        timestamp_ns = qpc100ns * 100;
    } catch (...) {
        capture->ReleaseBuffer(frames);
        throw;
    }
    check(capture->ReleaseBuffer(frames), "release loopback packet");
    return frames != 0;
}

// AC-003. The capture format check must reject silent channel-layout changes.
void check_audio_format()
{
    WAVEFORMATEXTENSIBLE mix{};
    auto& fmt = mix.Format;
    fmt.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt.cbSize = static_cast<WORD>(sizeof(mix) - sizeof(fmt));
    fmt.nChannels = 8;
    fmt.nSamplesPerSec = 48000;
    fmt.wBitsPerSample = 32;
    fmt.nBlockAlign = 32;
    fmt.nAvgBytesPerSec = fmt.nSamplesPerSec * fmt.nBlockAlign;
    mix.dwChannelMask = 0x63f;
    mix.Samples.wValidBitsPerSample = 32;
    mix.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

    if (!supported(fmt))
        throw std::runtime_error("7.1 float mix was not accepted.");
    auto reject = [](const WAVEFORMATEXTENSIBLE& bad) {
        if (supported(bad.Format))
            throw std::runtime_error("Invalid audio layout was accepted.");
    };
    auto bad = mix;
    bad.dwChannelMask = 0xff;
    reject(bad);
    bad = mix;
    bad.Format.nSamplesPerSec = 44100;
    reject(bad);
    bad = mix;
    bad.Format.nChannels = 2;
    reject(bad);
    bad = mix;
    bad.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    reject(bad);
    bad = mix;
    bad.Format.cbSize = 0;
    reject(bad);
}
