#pragma once

// AC-014/016/024/025/026/131. The tray owns persistence. The connected,
// allowed Mac can update only the rates, capture selection and cursor flags.
#include <cstdint>
#include <stop_token>

struct SenderRates {
    uint32_t mbps, fps, revision;
    bool app_capture = true;
    // AC-135. Bit 0 = DXGI, bit 1 = WGC. No stored value means desktop only.
    static constexpr uint32_t default_cursors = 1;
    uint32_t cursors = default_cursors;

    static constexpr bool cursor_enabled(uint32_t flags, bool window) noexcept
    {
        return (flags & (window ? 2u : 1u)) != 0;
    }
};

SenderRates current_rates();

// Apply the entire edit only if the active revision and persisted values
// still match. A superseded worker cannot commit. No-ops succeed.
bool save_remote_rates(std::stop_token stop, SenderRates expected, uint32_t mbps, uint32_t fps,
                       bool app_capture, uint32_t cursors);

// Legacy control records have no cursor field. Keep the current setting.
inline bool save_remote_rates(std::stop_token stop, SenderRates expected, uint32_t mbps,
                              uint32_t fps, bool app_capture)
{
    return save_remote_rates(stop, expected, mbps, fps, app_capture, expected.cursors);
}
