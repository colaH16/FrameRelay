#pragma once

#include <cstdint>
#include <memory>
#include <vector>

// Create, drain and destroy on the same COM-initialized capture thread.
class Audio {
public:
    Audio();
    ~Audio();
    uint32_t channels() const;
    // One 48 kHz packet, interleaved in the device's canonical channel order.
    // Stereo, 5.1 (rear or side pair) and 7.1 pass through without remixing.
    // The timestamp is the first frame's QPC time in nanoseconds.
    bool next(std::vector<float>& samples, uint64_t& timestamp_ns);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// AC-003, AC-009. Validate the Windows format gate without opening a device in CI.
void check_audio_format();
