#pragma once

#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>

namespace automatic {
// AC-028. OBS logs Blocked notices. Only allow static labels and numbers
// across this boundary, never driver strings, compiler output or window data.
struct Label {
    const char* const text;
    consteval Label(const char* s) : text(s) {}
};

class CaptureError final : public std::runtime_error {
public:
    static std::string code_string(uint32_t hr) {
        char code[32];
        std::snprintf(code, sizeof code, " (HRESULT 0x%08lX)", static_cast<unsigned long>(hr));
        return code;
    }
    explicit CaptureError(Label label) : std::runtime_error(label.text) {}
    CaptureError(Label label, uint32_t hr) : std::runtime_error(std::string(label.text)+code_string(hr)) {}
    CaptureError(Label label, int64_t w, int64_t h, uint32_t expected_w, uint32_t expected_h)
        : std::runtime_error(std::string(label.text) + " " + std::to_string(w) + "x" +
              std::to_string(h) + ", expected " + std::to_string(expected_w) + "x" +
              std::to_string(expected_h)) {}
    std::string diagnostic() const { return what(); }
};
// AC-127. The HRESULT does not identify which desktop is active. Keep
// window capture diagnostics and the desktop reconnect path unchanged.
inline CaptureError desktop_error(Label stage, uint32_t hr)
{
    if (hr == 0x80070005u)
        return CaptureError("DXGI screen access denied. Windows may be locked or showing a secure screen. Retrying on reconnect", hr);
    return CaptureError(stage, hr);
}
} // namespace automatic
