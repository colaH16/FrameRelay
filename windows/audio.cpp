#include "audio.hpp"
#include "../common/wire.hpp"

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

// Reject bad device metadata before allocation or transport validation.
// The caller can then mute this endpoint without losing the video session.
constexpr bool packet_ok(uint32_t frames, uint64_t qpc100ns)
{
    return frames && frames <= fr::sample_rate / 4 && qpc100ns && qpc100ns <= UINT64_MAX / 100;
}

// AC-003, AC-009. Windows also defines 8-channel layouts with front-wide speakers.
// A count alone cannot distinguish those from the OBS 7.1 surround layout.
bool supported(const WAVEFORMATEX& format)
{
    if (format.nSamplesPerSec != 48000 || format.wBitsPerSample != 32 ||
        format.nBlockAlign != format.nChannels * sizeof(float))
        return false;
    if (format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
        return format.nChannels == 2;
    if (format.wFormatTag != WAVE_FORMAT_EXTENSIBLE ||
        format.cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
        return false;
    const auto& ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(format);
    if (ext.Samples.wValidBitsPerSample != 32 ||
        !IsEqualGUID(ext.SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))
        return false;
    switch (format.nChannels) {
    case 2:
        return ext.dwChannelMask == 0 || ext.dwChannelMask == KSAUDIO_SPEAKER_STEREO;
    case 6:
        return ext.dwChannelMask == KSAUDIO_SPEAKER_5POINT1 ||
               ext.dwChannelMask == KSAUDIO_SPEAKER_5POINT1_SURROUND;
    case 8:
        return ext.dwChannelMask == KSAUDIO_SPEAKER_7POINT1_SURROUND;
    default:
        return false;
    }
}
} // namespace

struct Audio::Impl {
    uint32_t channels = 0;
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
            "WASAPI requires a 48 kHz float mix in stereo, 5.1 or 7.1 surround.");
    }
    impl_->channels = format->nChannels;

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

uint32_t Audio::channels() const
{
    return impl_->channels;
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
        if (!packet_ok(frames, qpc100ns))
            throw std::runtime_error("WASAPI: invalid packet size or timestamp.");
        if (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)
            throw std::runtime_error("WASAPI: playback device reported an invalid timestamp.");
        samples.resize(static_cast<size_t>(frames) * channels());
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

// AC-003, AC-009. The capture format check must reject silent channel-layout changes.
void check_audio_format()
{
    static_assert(packet_ok(12000, 1) && !packet_ok(12001, 1) && !packet_ok(0, 1));
    static_assert(!packet_ok(1, 0) && !packet_ok(1, UINT64_MAX));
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

    auto layout = [mix](WORD count, DWORD mask) mutable {
        mix.Format.nChannels = count;
        mix.Format.nBlockAlign = static_cast<WORD>(count * sizeof(float));
        mix.Format.nAvgBytesPerSec = mix.Format.nSamplesPerSec * mix.Format.nBlockAlign;
        mix.dwChannelMask = mask;
        return mix;
    };
    auto stereo = layout(2, 3);
    auto plain = stereo.Format;
    plain.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    plain.cbSize = 0;
    if (!supported(fmt) || !supported(layout(6, 0x3f).Format) ||
        !supported(layout(6, 0x60f).Format) || !supported(stereo.Format) ||
        !supported(layout(2, 0).Format) || !supported(plain))
        throw std::runtime_error("Valid WASAPI float mix was not accepted.");
    auto reject = [](const WAVEFORMATEXTENSIBLE& bad) {
        if (supported(bad.Format))
            throw std::runtime_error("Invalid audio layout was accepted.");
    };
    reject(layout(6, 0));
    reject(layout(2, 0x3f));
    reject(layout(4, 0x33));
    auto bad = mix;
    bad.Format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    reject(bad);
    bad = mix;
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
