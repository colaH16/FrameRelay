#pragma once

namespace fr::perf {
struct Row;
struct Packet;

// Main thread only, before starting / after joining all senders.
void start_writer() noexcept;
void stop_writer() noexcept;
bool writer_self_test() noexcept;

// One active sender. Enqueue drops the sample if the writer falls behind.
bool enabled() noexcept;
void enqueue(const Row&) noexcept;
bool tracing_packets() noexcept;
void enqueue_packet(const Packet&) noexcept;
}
