#pragma once
#include <memory>

namespace fr::perf {
struct Row;
struct Packet;
struct FrameTick;
struct GpuEvent;
class WgcChannel;
class EarlyWindowQueue;

// Main thread only, before starting / after joining all senders.
void start_writer(bool frame_trace, bool gpu_trace, bool wgc_trace, bool early_window_trace) noexcept;
void stop_writer() noexcept;
bool writer_self_test() noexcept;

// One active sender. Enqueue drops the sample if the writer falls behind.
bool enabled() noexcept;
void enqueue(const Row&) noexcept;
bool tracing_packets() noexcept;
void enqueue_packet(const Packet&) noexcept;
// AC-076. False unless requested and its own file could be created.
bool tracing_frames() noexcept;
void enqueue_frame(const FrameTick&) noexcept;
// Build 28. Same rules, with a separate file and failure boundary.
bool tracing_gpu() noexcept;
void enqueue_gpu(const GpuEvent&) noexcept;
// The sender copies the channel into callback state before registration.
// A late callback must never access the writer or a new capture's channel.
bool tracing_wgc() noexcept;
const std::shared_ptr<WgcChannel>& wgc_channel() noexcept;
// Build 38. Null unless requested and its own file could be created. The queue
// outlives every sender. Callbacks never see it.
bool tracing_early_window() noexcept;
EarlyWindowQueue* early_window_queue() noexcept;
// Keep tick and candidate ids even if only one sidecar could be opened.
inline bool tracing_ticks() noexcept {
    return tracing_frames() || tracing_gpu() || tracing_wgc() || tracing_early_window();
}
}
