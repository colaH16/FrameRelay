#pragma once

#include <cstdint>
#include <memory>
#include <vector>

// Captures the primary monitor as 10-bit studio-range v210: BT.2020 PQ when HDR
// is active, BT.709 when it is a standard SDR desktop.
// Row stride is exactly ((width + 5) / 6) * 16 bytes, rows are top-down.
// Not thread safe: use an instance from one thread at a time.
// All failures throw std::runtime_error. After a throw from next() (for example
// on a mode change or HDR toggle), destroy the instance and create a new one.
class Capture {
public:
    // Validates the monitor and creates the device; no frame-sized allocations.
    Capture();
    ~Capture();
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;

    uint32_t width() const;
    uint32_t height() const;

    // True for BT.2020 PQ output, false for BT.709. Fixed at construction.
    bool hdr() const;

    // Selects dense 10-bit 4:2:0 output instead of v210. Call before the first
    // next(). Frames are row-major 16x2 tiles, ((width + 15) / 16) per row, with
    // the right edge clamped. Each 60-byte tile holds 20 bytes of top-row Y, 20 of
    // bottom-row Y and 20 of interleaved Cb/Cr. Throws if the height is odd.
    void set_packed420(bool enabled);

    // Never waits for a desktop frame or for the GPU. Returns true and fills
    // out with the newest finished frame, or returns false leaving out untouched.
    // The first call allocates the duplication and per-frame GPU resources.
    bool next(std::vector<uint8_t>& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Compiles all four conversion shaders (HDR/SDR, v210/4:2:0) without a GPU; throws std::runtime_error on failure.
void check_shader();
