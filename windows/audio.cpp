#include "audio.hpp"
#include "../common/wire.hpp"

#include <windows.h>
#include <objbase.h>
#include <propsys.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <ks.h>
#include <ksmedia.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>

using Microsoft::WRL::ComPtr;
using audio_recovery::Endpoint;
using audio_recovery::State;

namespace {
struct Failure : std::runtime_error {
    State state;
    Failure(State why, const char* message) : std::runtime_error(message), state(why) {}
};

State reason(HRESULT hr)
{
    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) || hr == AUDCLNT_E_DEVICE_INVALIDATED)
        return State::Unavailable;
    return hr == AUDCLNT_E_UNSUPPORTED_FORMAT ? State::Unsupported : State::Error;
}

void check(HRESULT hr, const char* operation)
{
    if (FAILED(hr)) {
        char message[180]{};
        std::snprintf(message, sizeof message, "WASAPI: %s failed (0x%08lX)", operation,
                      static_cast<unsigned long>(hr));
        throw Failure(reason(hr), message);
    }
}

using Mix = std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)>;

std::wstring device_id(IMMDevice* device)
{
    LPWSTR raw = nullptr;
    if (FAILED(device->GetId(&raw)) || !raw) return {};
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> id(raw, &CoTaskMemFree);
    return id.get();
}

std::vector<unsigned char> mix_bytes(const WAVEFORMATEX& format)
{
    const auto* first = reinterpret_cast<const unsigned char*>(&format);
    return {first, first + sizeof(WAVEFORMATEX) + format.cbSize};
}

constexpr PROPERTYKEY engine_format{
    {0xf19f064d, 0x082c, 0x4e27, {0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c}}, 0};

std::vector<unsigned char> hardware_format(IMMDevice* device)
{
    ComPtr<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, store.GetAddressOf()))) return {};
    struct Property {
        PROPVARIANT value{};
        ~Property() { PropVariantClear(&value); }
    } property;
    auto& value = property.value;
    if (FAILED(store->GetValue(engine_format, &value)) || value.vt != VT_BLOB ||
        !value.blob.pBlobData || !value.blob.cbSize || value.blob.cbSize > 65536) return {};
    return {value.blob.pBlobData, value.blob.pBlobData + value.blob.cbSize};
}

// Current default playback device and mix. Parts that cannot be read stay empty.
Endpoint probe()
{
    Endpoint found;
    ComPtr<IMMDeviceEnumerator> devices;
    ComPtr<IMMDevice> device;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(devices.GetAddressOf())))) return found;
    const auto hr = devices->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf());
    if (FAILED(hr)) {
        found.absent = hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        return found;
    }
    found.hardware = hardware_format(device.Get());
    found.id = device_id(device.Get());
    ComPtr<IAudioClient> client;
    WAVEFORMATEX* raw = nullptr;
    if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                   reinterpret_cast<void**>(client.GetAddressOf()))) &&
        SUCCEEDED(client->GetMixFormat(&raw)) && raw) {
        Mix format(raw, &CoTaskMemFree);
        found.mix = mix_bytes(*format);
    }
    return found;
}

// Callbacks arrive on system threads, possibly after unregistration. They only
// touch state owned by the object itself and never call back into WASAPI.
template <class Interface> class Callback : public Interface {
public:
    virtual ~Callback() = default;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --references_;
        if (!left) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualIID(id, __uuidof(IUnknown)) && !IsEqualIID(id, __uuidof(Interface)))
            return E_NOINTERFACE;
        *out = static_cast<Interface*>(this);
        AddRef();
        return S_OK;
    }

private:
    std::atomic<ULONG> references_{1};
};

class SessionEvents final : public Callback<IAudioSessionEvents> {
public:
    std::atomic<bool> ended{false};

    HRESULT STDMETHODCALLTYPE OnDisplayNameChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnIconPathChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnSimpleVolumeChanged(float, BOOL, LPCGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnChannelVolumeChanged(DWORD, float*, DWORD, LPCGUID) override
    {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnGroupingParamChanged(LPCGUID, LPCGUID) override { return S_OK; }
    // Inactive only means that nothing is playing.
    HRESULT STDMETHODCALLTYPE OnStateChanged(AudioSessionState) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnSessionDisconnected(AudioSessionDisconnectReason) override
    {
        ended = true;
        return S_OK;
    }
};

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
    Endpoint endpoint;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    ComPtr<IAudioSessionControl> session;
    ComPtr<SessionEvents> events;

    // The disconnect event is an early warning. Reads still report a lost device
    // where the endpoint does not offer it.
    void watch_session()
    {
        ComPtr<SessionEvents> sink;
        sink.Attach(new SessionEvents);
        if (SUCCEEDED(client->GetService(IID_PPV_ARGS(session.GetAddressOf()))) &&
            SUCCEEDED(session->RegisterAudioSessionNotification(sink.Get())))
            events = std::move(sink);
    }

    ~Impl()
    {
        if (events) session->UnregisterAudioSessionNotification(events.Get());
    }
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
    Mix format(raw, &CoTaskMemFree);
    if (!format || !supported(*format)) {
        throw Failure(State::Unsupported,
            "WASAPI requires a 48 kHz float mix in stereo, 5.1 or 7.1 surround.");
    }
    impl_->channels = format->nChannels;
    impl_->endpoint = {device_id(device.Get()), mix_bytes(*format), hardware_format(device.Get())};

    check(impl_->client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                    1000000, 0, format.get(), nullptr), "initialize loopback");
    check(impl_->client->GetService(IID_PPV_ARGS(impl_->capture.GetAddressOf())),
          "get capture client");
    impl_->watch_session();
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

const Endpoint& Audio::endpoint() const
{
    return impl_->endpoint;
}

bool Audio::next(std::vector<float>& samples, uint64_t& timestamp_ns)
{
    if (impl_->events && impl_->events->ended)
        throw Failure(State::Error, "WASAPI: playback session was disconnected.");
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

namespace {
// Kept alive by the device callback as well as by the pump.
struct Signal {
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::atomic<bool> changed{false};
    Signal() = default;
    Signal(const Signal&) = delete;
    Signal& operator=(const Signal&) = delete;
    ~Signal() { if (event) CloseHandle(event); }
    void wake() { SetEvent(event); }
    void notify()
    {
        changed = true;
        wake();
    }
};

// Notifications are hints. The worker compares the endpoint before acting.
class DeviceEvents final : public Callback<IMMNotificationClient> {
public:
    explicit DeviceEvents(std::shared_ptr<Signal> signal) : signal_(std::move(signal)) {}

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override
    {
        if (flow == eRender && role == eConsole) signal_->notify();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override
    {
        signal_->notify();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY key) override
    {
        // PKEY_AudioEngine_DeviceFormat, spelled out to need no extra library.
        if (IsEqualGUID(key.fmtid, engine_format.fmtid)) signal_->notify();
        return S_OK;
    }

private:
    std::shared_ptr<Signal> signal_;
};

// Without a registration the periodic check alone finds changes.
struct Watcher {
    ComPtr<IMMDeviceEnumerator> devices;
    ComPtr<DeviceEvents> events;

    void start(const std::shared_ptr<Signal>& signal)
    {
        if (events) return;
        devices.Reset();
        ComPtr<DeviceEvents> sink;
        sink.Attach(new DeviceEvents(signal));
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(devices.GetAddressOf()))) &&
            SUCCEEDED(devices->RegisterEndpointNotificationCallback(sink.Get())))
            events = std::move(sink);
    }
    ~Watcher() { if (events) devices->UnregisterEndpointNotificationCallback(events.Get()); }
};

struct Apartment {
    HRESULT hr = E_FAIL;
    void enter()
    {
        if (FAILED(hr)) hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        check(hr, "initialize COM");
    }
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

// Sleeps until woken or due. A default 15.6 ms tick would add avoidable delay to
// each packet, so reading uses a high resolution timer where there is one.
struct Waiter {
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_MODIFY_STATE | SYNCHRONIZE);
    ~Waiter() { if (timer) CloseHandle(timer); }

    void wait(HANDLE event, uint64_t ms)
    {
        DWORD result = WAIT_FAILED;
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(ms) * 10000;
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            const HANDLE handles[]{event, timer};
            result = WaitForMultipleObjects(2, handles, FALSE, static_cast<DWORD>(ms) + 50);
        } else {
            result = WaitForSingleObject(event, static_cast<DWORD>(ms));
        }
        if (result == WAIT_FAILED) Sleep(10);
    }
};

// Everything that touches a COM object lives and dies inside run().
class Worker {
public:
    Worker(audio_recovery::Queue& queue, std::shared_ptr<Signal> signal, const std::atomic<bool>& stop)
        : queue_(queue), signal_(std::move(signal)), stop_(stop)
    {
    }

    void run()
    {
        active_ = queue_.generation();
        schedule_.reset(GetTickCount64());
        while (!stop_) {
            if (signal_->changed.exchange(false)) schedule_.changed(GetTickCount64());
            if (const auto wanted = queue_.generation(); wanted != active_) {
                audio_.reset();
                active_ = wanted;
                schedule_.reset(GetTickCount64());
            }
            if (schedule_.should_open(GetTickCount64())) open();
            if (audio_) drain();
            if (schedule_.should_check(GetTickCount64()) && compare()) continue;
            const auto due = schedule_.wait(GetTickCount64());
            waiter_.wait(signal_->event, (std::min)(due, audio_ ? uint64_t{10} : uint64_t{1000}));
        }
    }

private:
    template <class Action> State attempt(Action&& action)
    {
        try {
            action();
            return State::Ready;
        } catch (const Failure& e) {
            return e.state;
        } catch (...) {
            return State::Error;
        }
    }

    void open()
    {
        const auto previous = queue_.state();
        const auto result = attempt([&] {
            apartment_.enter();
            watcher_.start(signal_);
            // Taken before opening, so that a change during a failed attempt is
            // seen as a difference by the next comparison.
            auto found = probe();
            // The retry can run before compare(). Give even two refused
            // endpoints distinct generations so the mix label follows them.
            if (previous != State::Opening && audio_recovery::changed_retry(target_, found))
                queue_.renew(active_);
            if (found.absent || !found.id.empty()) target_ = std::move(found);
            auto next = std::make_unique<Audio>();
            target_ = next->endpoint();
            audio_ = std::move(next);
        });
        if (audio_) schedule_.opened(GetTickCount64());
        else schedule_.failed(GetTickCount64());
        // Rejected when a restart arrived meanwhile. The loop then reopens.
        queue_.publish(active_, result, audio_ ? audio_->channels() : 0);
    }

    void drain()
    {
        const auto result = attempt([&] {
            // Bounded, so that a stop or restart is noticed while catching up.
            for (int i = 0; i < 64 && !stop_; ++i) {
                audio_recovery::Chunk chunk;
                if (!audio_->next(chunk.samples, chunk.timestamp_ns)) break;
                chunk.channels = audio_->channels();
                if (!queue_.push(active_, std::move(chunk))) break;
            }
        });
        if (result == State::Ready) return;
        // Hide the broken stream before the driver gets a chance to stall.
        queue_.renew(active_);
        audio_.reset();
        if (schedule_.lost(GetTickCount64())) queue_.publish(active_, result);
    }

    // True when the endpoint is no longer the one opened or last refused.
    bool compare()
    {
        Endpoint found;
        const auto result = attempt([&] { found = probe(); });
        schedule_.checked(GetTickCount64());
        if (result != State::Ready) return false;
        if (audio_) {
            if (!audio_recovery::moved(target_, found)) return false;
            queue_.renew(active_);
            audio_.reset();
        } else if (!audio_recovery::changed_retry(target_, found)) {
            return false;
        }
        schedule_.reset(GetTickCount64());
        return true;
    }

    audio_recovery::Queue& queue_;
    std::shared_ptr<Signal> signal_;
    const std::atomic<bool>& stop_;
    Apartment apartment_; // Destroyed after every COM object below.
    Watcher watcher_;
    Waiter waiter_;
    std::unique_ptr<Audio> audio_;
    Endpoint target_;
    audio_recovery::Schedule schedule_;
    uint64_t active_ = 0;
};
} // namespace

struct AudioPump::Impl {
    audio_recovery::Queue queue;
    std::shared_ptr<Signal> signal = std::make_shared<Signal>();
    std::atomic<bool> stop{false};
    std::mutex starting;
    std::thread thread;

    // Losing the worker mutes audio. It must not take the video session down.
    void start()
    {
        std::lock_guard lock(starting);
        if (thread.joinable()) return;
        const auto generation = queue.generation();
        if (signal->event) {
            try {
                thread = std::thread([this] { Worker(queue, signal, stop).run(); });
                return;
            } catch (const std::system_error&) {
            }
        }
        queue.publish(generation, State::Error);
    }

    ~Impl()
    {
        stop = true;
        signal->wake();
        if (thread.joinable()) thread.join();
    }
};

AudioPump::AudioPump() : impl_(std::make_unique<Impl>())
{
    impl_->start();
}

AudioPump::~AudioPump() = default;

void AudioPump::restart()
{
    impl_->queue.restart();
    impl_->start();
    impl_->signal->wake();
}

bool AudioPump::next(std::vector<float>& samples, uint64_t& timestamp_ns, uint32_t& channels, uint32_t* epoch)
{
    audio_recovery::Chunk chunk;
    if (!impl_->queue.next(chunk, epoch)) return false;
    samples = std::move(chunk.samples);
    timestamp_ns = chunk.timestamp_ns;
    channels = chunk.channels;
    return true;
}

audio_recovery::Status AudioPump::status() const
{
    return impl_->queue.status();
}

uint32_t AudioPump::epoch() const
{
    return status().epoch;
}

uint32_t AudioPump::channels() const
{
    return impl_->queue.channels();
}

uint32_t AudioPump::state() const
{
    return static_cast<uint32_t>(impl_->queue.state());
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
