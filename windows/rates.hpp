#pragma once

// AC-014/016/024/025/026. Remote changes of the rates and the capture mode
// from the allowed Mac. Only the server thread calls these; the tray owns
// persistence and the active settings.
#include <cstdint>
#include <stop_token>

struct SenderRates {
    uint32_t mbps, fps, revision;
    // Use app capture for fullscreen and borderless windows. Off sends the
    // full desktop, including overlays.
    bool app_capture = true;
};

// Snapshot of the active rates, capture mode and their revision.
SenderRates current_rates();

// Atomically applies new rates and capture mode when `expected` still
// matches the active rates, capture mode and revision and the persisted
// record is unchanged. The record (addresses, port, rates and capture mode) is
// written as one value. Returns true for an applied change or a no-op (same
// rates and mode); false for a conflict, invalid values, a save failure, or
// when `stop` shows this worker was superseded.
bool save_remote_rates(std::stop_token stop, SenderRates expected, uint32_t mbps, uint32_t fps,
                       bool app_capture);
