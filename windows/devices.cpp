#include "devices.hpp"

#include <windows.h>
#include <objbase.h>
#include <initguid.h>
#include <propsys.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ks.h>
#include <ksmedia.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <functiondiscoverykeys_devpkey.h>

#include <cwchar>
#include <memory>
#include <stdexcept>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
std::wstring label(std::wstring name, const std::wstring& specs)
{
    for (auto& c : name)
        if (c < L' ') c = L' ';
    if (name.size() > 64) {
        name.resize(63);
        if (name.back() >= 0xd800 && name.back() <= 0xdbff) name.pop_back();
        name += L"…";
    }
    return name + L"\r\n" + specs;
}

// Match the primary GDI source to its active target. Never display device paths.
std::wstring monitor_name(const wchar_t* gdi)
{
    UINT32 count = 0, modes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &count, &modes) == ERROR_SUCCESS) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(count);
        std::vector<DISPLAYCONFIG_MODE_INFO> info(modes);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &count, paths.data(), &modes,
                               info.data(), nullptr) == ERROR_SUCCESS) {
            for (UINT32 i = 0; i < count; ++i) {
                const auto& path = paths[i];
                DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
                src.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(src),
                              path.sourceInfo.adapterId, path.sourceInfo.id};
                if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS ||
                    std::wcscmp(src.viewGdiDeviceName, gdi) != 0)
                    continue;
                DISPLAYCONFIG_TARGET_DEVICE_NAME dst{};
                dst.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(dst),
                              path.targetInfo.adapterId, path.targetInfo.id};
                if (DisplayConfigGetDeviceInfo(&dst.header) == ERROR_SUCCESS &&
                    dst.monitorFriendlyDeviceName[0])
                    return dst.monitorFriendlyDeviceName;
            }
        }
    }
    return L"Primary display (name unavailable)";
}

const wchar_t* display_mode(HMONITOR monitor)
{
    ComPtr<IDXGIFactory1> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) {
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf()) == S_OK; ++i) {
            ComPtr<IDXGIOutput> output;
            for (UINT j = 0; adapter->EnumOutputs(j, output.ReleaseAndGetAddressOf()) == S_OK; ++j) {
                ComPtr<IDXGIOutput6> current;
                DXGI_OUTPUT_DESC1 desc{};
                if (FAILED(output.As(&current)) || FAILED(current->GetDesc1(&desc)) ||
                    !desc.AttachedToDesktop || desc.Monitor != monitor)
                    continue;
                if (desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
                    return L"HDR (PQ)";
                if (desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)
                    return L"SDR";
            }
        }
    }
    return L"HDR status unavailable";
}

std::wstring display_specs(const DEVMODEW& mode, const wchar_t* color)
{
    std::wstring result = L"Resolution unavailable";
    if (mode.dmPelsWidth && mode.dmPelsHeight)
        result = std::to_wstring(mode.dmPelsWidth) + L" × " + std::to_wstring(mode.dmPelsHeight);
    result += mode.dmDisplayFrequency > 1
        ? L" / " + std::to_wstring(mode.dmDisplayFrequency) + L" Hz"
        : L" / Hz unavailable";
    return result + L" / " + color;
}

std::wstring mix_specs(const WAVEFORMATEX& fmt)
{
    WORD bits = fmt.wBitsPerSample;
    bool pcm = fmt.wFormatTag == WAVE_FORMAT_PCM;
    bool floating = fmt.wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    DWORD mask = 0;
    if (fmt.wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        fmt.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const auto& ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(fmt);
        mask = ext.dwChannelMask;
        pcm = IsEqualGUID(ext.SubFormat, KSDATAFORMAT_SUBTYPE_PCM);
        floating = IsEqualGUID(ext.SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        if (pcm && ext.Samples.wValidBitsPerSample && ext.Samples.wValidBitsPerSample <= bits)
            bits = ext.Samples.wValidBitsPerSample;
    }
    std::wstring layout = std::to_wstring(fmt.nChannels) + L" ch";
    if (fmt.nChannels == 1) layout = L"Mono";
    if (fmt.nChannels == 2 && (!mask || mask == KSAUDIO_SPEAKER_STEREO)) layout = L"Stereo";
    if (fmt.nChannels == 6 && mask == KSAUDIO_SPEAKER_5POINT1) layout = L"5.1 (rear)";
    if (fmt.nChannels == 6 && mask == KSAUDIO_SPEAKER_5POINT1_SURROUND) layout = L"5.1 (side)";
    if (fmt.nChannels == 8 && mask == KSAUDIO_SPEAKER_7POINT1_SURROUND) layout = L"7.1";
    return layout + L" / " + std::to_wstring(fmt.nSamplesPerSec) + L" Hz / " +
           std::to_wstring(bits) + L"-bit " + (floating ? L"float" : pcm ? L"PCM" : L"unknown");
}

struct Apartment {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
};
} // namespace

std::wstring display_info()
{
    const HMONITOR primary = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!primary) return L"No primary display";
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(primary, reinterpret_cast<MONITORINFO*>(&info)))
        return L"Primary display unavailable";
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    // EnumDisplaySettings returns physical pixels even in a DPI-virtualized process.
    if (!EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode))
        mode = {};
    return label(monitor_name(info.szDevice), display_specs(mode, display_mode(primary)));
}

std::wstring audio_info()
{
    Apartment apartment;
    ComPtr<IMMDeviceEnumerator> devices;
    if (FAILED(apartment.hr) ||
        FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(devices.GetAddressOf()))))
        return L"Playback device query unavailable";
    ComPtr<IMMDevice> device;
    const auto hr = devices->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf());
    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) return L"No default playback device";
    if (FAILED(hr)) return L"Default playback device unavailable";

    std::wstring name = L"Default playback device (name unavailable)";
    ComPtr<IPropertyStore> store;
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, store.GetAddressOf()))) {
        PROPVARIANT value{};
        if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) &&
            value.vt == VT_LPWSTR && value.pwszVal && value.pwszVal[0])
            name = value.pwszVal;
        PropVariantClear(&value);
    }
    ComPtr<IAudioClient> client;
    WAVEFORMATEX* raw = nullptr;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(client.GetAddressOf()))) ||
        FAILED(client->GetMixFormat(&raw)) || !raw)
        return label(name, L"Mix format unavailable");
    std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> mix(raw, &CoTaskMemFree);
    return label(name, mix_specs(*mix));
}

// AC-010. No display or playback endpoint is required on the CI runner.
void check_device_labels()
{
    DEVMODEW mode{};
    mode.dmPelsWidth = 3440;
    mode.dmPelsHeight = 1440;
    mode.dmDisplayFrequency = 240;
    WAVEFORMATEXTENSIBLE mix{};
    mix.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    mix.Format.cbSize = static_cast<WORD>(sizeof(mix) - sizeof(mix.Format));
    mix.Format.nChannels = 8;
    mix.Format.nSamplesPerSec = 48000;
    mix.Format.wBitsPerSample = 32;
    mix.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    mix.dwChannelMask = 0x63f;
    if (display_specs(mode, L"HDR (PQ)") != L"3440 × 1440 / 240 Hz / HDR (PQ)" ||
        mix_specs(mix.Format) != L"7.1 / 48000 Hz / 32-bit float" ||
        label(L"A\nB", L"C") != L"A B\r\nC")
        throw std::runtime_error("Unexpected display or audio label.");
    mix.Format.nChannels = 6;
    mix.dwChannelMask = 0x60f;
    mix.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    mix.Samples.wValidBitsPerSample = 24;
    if (mix_specs(mix.Format) != L"5.1 (side) / 48000 Hz / 24-bit PCM")
        throw std::runtime_error("Incorrect PCM mix details.");
}
