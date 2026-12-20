#pragma once

#include <cstdint>
#include <memory>
#include <vector>

// Captures the primary HDR monitor as BT.2020 PQ studio-range v210.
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

    // Never waits for a desktop frame or for the GPU. Returns true and fills
    // out with the newest finished frame, or returns false leaving out untouched.
    // The first call allocates the duplication and per-frame GPU resources.
    bool next(std::vector<uint8_t>& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Compiles the conversion shader without a GPU; throws std::runtime_error on failure.
void check_shader();
