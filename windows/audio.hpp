#pragma once

#include "audio_recovery.hpp"

#include <cstdint>
#include <memory>
#include <vector>

// Create, drain and destroy on the same COM-initialized capture thread.
class Audio {
public:
    Audio();
    ~Audio();
    uint32_t channels() const;
    // Device and mix this stream was opened on. In-memory comparison only.
    const audio_recovery::Endpoint& endpoint() const;
    // One 48 kHz packet, interleaved in the device's canonical channel order.
    // Stereo, 5.1 (rear or side pair) and 7.1 pass through without remixing.
    // The timestamp is the first frame's QPC time in nanoseconds. Silence is
    // false. A disconnected session or any read failure throws.
    bool next(std::vector<float>& samples, uint64_t& timestamp_ns);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// AC-174, AC-176. Owns a COM worker that opens, reads and closes Audio, and
// follows the default playback device. No member except the destructor waits for
// the audio driver. The destructor joins the worker.
class AudioPump {
public:
    AudioPump();
    ~AudioPump();
    AudioPump(const AudioPump&) = delete;
    AudioPump& operator=(const AudioPump&) = delete;

    // Discards queued audio and reopens in the background. From the moment this
    // returns, next(), channels() and state() only describe newer streams.
    void restart();
    // Oldest queued packet, with its own channel count. Never blocks on a device.
    bool next(std::vector<float>& samples, uint64_t& timestamp_ns, uint32_t& channels, uint32_t* epoch = nullptr);
    audio_recovery::Status status() const;
    uint32_t epoch() const;
    // Channels of the open stream, or 0 while there is none.
    uint32_t channels() const;
    // audio_recovery::State. Ready means open, not that anything is playing.
    uint32_t state() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// AC-003, AC-009. Validate the Windows format gate without opening a device in CI.
void check_audio_format();
