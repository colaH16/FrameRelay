#pragma once

#include <cstdint>
#include <memory>
#include <vector>

// Create, drain and destroy on the same COM-initialized capture thread.
class Audio {
public:
    Audio();
    ~Audio();
    // One packet, 48 kHz interleaved FL FR FC LFE BL BR SL SR.
    // The timestamp is the first frame's QPC time in nanoseconds.
    bool next(std::vector<float>& samples, uint64_t& timestamp_ns);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// AC-003. Validate the Windows format gate without opening a device in CI.
void check_audio_format();
