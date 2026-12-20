#pragma once

// AC-014/016. Remote rate changes from the allowed Mac. Only the server
// thread calls these; the tray owns persistence and the active settings.
#include <cstdint>
#include <stop_token>

struct SenderRates {
    uint32_t mbps, fps, revision;
};

// Snapshot of the active rates and their revision.
SenderRates current_rates();

// Atomically applies new rates when `expected` still matches the active
// rates and revision and the persisted pair is unchanged. Returns true for
// an applied change or a no-op (same rates); false for a conflict, invalid
// values, a save failure, or when `stop` shows this worker was superseded.
bool save_remote_rates(std::stop_token stop, SenderRates expected, uint32_t mbps, uint32_t fps);
