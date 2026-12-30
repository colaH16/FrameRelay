#pragma once

#include "early_submit.hpp"
#include "readback_retry.hpp"
#include <cstdint>
#include <memory>
#include <vector>

// Captures the primary monitor (DXGI desktop duplication) or a single window
// (Windows.Graphics.Capture) as 10-bit studio-range v210: BT.2020 PQ when HDR
// is active on the source display, BT.709 when it is a standard SDR display.
// Row stride is exactly ((width + 5) / 6) * 16 bytes, rows are top-down.
// Not thread safe: use an instance from one thread at a time (except
// source_current(), see below).
// All failures throw std::runtime_error. After a throw from next() (for example
// on a mode change, HDR toggle, window resize or close), destroy the instance
// and create a new one.
class Capture {
public:
    // Primary display. Validates the monitor and creates the device; no
    // frame-sized allocations.
    Capture();

    // Single window. window must be a non-null HWND; null is rejected. Never
    // falls back to the desktop. The caller is responsible for choosing a
    // permitted, capturable window, keeping the handle valid, handling
    // minimize and source switches, and initializing the WinRT apartment
    // (MTA) on the calling thread beforehand. Size is the fullscreen client area. The
    // capture item can include extra borders. HDR follows the monitor.
    // The border uses the system default. The cursor defaults off for apps.
    explicit Capture(void* window);

    ~Capture();
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;

    uint32_t width() const;
    uint32_t height() const;

    // True for BT.2020 PQ output, false for BT.709. Fixed at construction.
    bool hdr() const;

    // AC-130. Configure before the first next(). Each change starts a fresh
    // driver to keep old pooled and queued frames out of a new selection.
    void set_cursor(bool enabled) noexcept;
    uint32_t cursor_status() const noexcept;

    // Selects dense 10-bit 4:2:0 output instead of v210. Call before the first
    // next(). Frames are row-major 16x2 tiles, ((width + 15) / 16) per row, with
    // the right edge clamped. Each 60-byte tile holds 20 bytes of top-row Y, 20 of
    // bottom-row Y and 20 of interleaved Cb/Cr. Throws if the height is odd.
    void set_packed420(bool enabled);

    // Borrowed auto-reset event. A wake is only a hint. The capture thread
    // can drain the pool once before the final check in next().
    void* arrival_event() const noexcept;
    uint64_t trace_generation() const noexcept;
    void prepare_window() noexcept;

    // Never waits for a desktop frame or for the GPU. Returns true and fills
    // out with the newest finished frame, or returns false leaving out untouched.
    // The first call allocates the duplication and per-frame GPU resources.
    bool next(std::vector<uint8_t>& out);

    // AC-073. Window capture only. After a next() without a finished frame,
    // checks the slots submitted by earlier calls once more, newest first and
    // without waiting. Works once per next(). Same result and errors as next().
    const fr::readback::Pass& readback_pass() const noexcept;
    bool retry_readback(std::vector<uint8_t>& out);
    // Build 33. Only while readback_pass().repeatable(), so at most once after a
    // retry that found its single older slot busy. Checks that slot once more.
    bool repeat_readback(std::vector<uint8_t>& out);

    // Build 35. Window capture only, on the capture thread between
    // prepare_window() and the following next(). capture_id() is unique in the
    // process and exists without diagnostics. submit_early() needs an empty
    // ring, rechecks the window placement and the held frame, and calls gate
    // directly before the copy. A late check preserves the candidate. Invalid
    // frames are cleared. Validation and copy errors surface in next().
    uint64_t capture_id() const noexcept;
    bool holds_frame() const noexcept;
    fr::early::Work early_work() const noexcept;
    fr::early::Skip submit_early(const fr::early::Gate& gate) noexcept;
    // Build 39. Depth of the job that submit_early() queued since the last
    // next(), also if it then failed. Zero if nothing was queued.
    unsigned early_depth() const noexcept;

    // Cheap-ish periodic check that the source still matches this instance:
    // primary display identity, size, rotation and color space for the desktop;
    // open state, item size, monitor and that monitor's color space for a
    // window. Never throws; returns false if anything changed or could not be
    // queried. Does not touch the GPU context, so it may run alongside next().
    bool source_current() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Compiles plain and pointer conversion shaders (HDR/SDR, v210/4:2:0) without a GPU; throws std::runtime_error on failure.
void check_shader();
