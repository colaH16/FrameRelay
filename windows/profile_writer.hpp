#pragma once

namespace fr::perf {
struct Row;
struct Packet;
struct FrameTick;

// Main thread only, before starting / after joining all senders.
void start_writer(bool frame_trace) noexcept;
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
}
