// AC-132. A desktop pointer is a separate layer over the unmodified DXGI
// image. Only its shape changes need a new upload. No positions or shape
// data leave the capture driver except as pixels in the outgoing image.
#pragma once

#include "../common/control.hpp"
#include <cstdint>
#include <span>
#include <vector>

namespace fr::cursor {

// Set before StartCapture, including on a replacement WGC session. Older
// projections and runtime versions must keep working without this property.
template<class Session, class Available>
CursorStatus configure_window(const Session& session, bool enabled, Available available) noexcept
{
    if constexpr (requires { session.IsCursorCaptureEnabled(); session.IsCursorCaptureEnabled(enabled); }) {
        try {
            if (!available()) return CursorUnsupported;
            session.IsCursorCaptureEnabled(enabled);
            return session.IsCursorCaptureEnabled() == enabled ? CursorApplied : CursorFailed;
        } catch (...) { return CursorFailed; }
    }
    return CursorUnsupported;
}

enum class Kind { color, masked, mono };
inline constexpr uint32_t maxSide = 1024;
inline constexpr uint32_t maxBytes = 4 * maxSide * maxSide;

struct Shape {
    uint32_t width{}, height{};
    bool masked{};
    // R8G8B8A8_UINT. For masked images A=0 means replace, A=255 means
    // XOR. For color images A is ordinary opacity.
    std::vector<uint32_t> pixels;
};

// DXGI's monochrome height includes both masks. Each scanline is padded
// to Pitch, with the most significant bit at the left. Convert the AND/XOR
// pair into the same two operations as a masked color pointer.
inline bool decode(Shape& out, Kind kind, uint32_t width, uint32_t rows,
                   uint32_t pitch, std::span<const uint8_t> data)
{
    const bool mono = kind == Kind::mono;
    if (mono && (rows & 1u)) return false;
    const uint32_t height = mono ? rows / 2 : rows;
    if (!width || !height || width > maxSide || height > maxSide ||
        pitch < (mono ? (width + 7) / 8 : width * 4) ||
        data.size() > maxBytes || rows > data.size() / pitch)
        return false;
    out.pixels.resize(width * height);
    for (uint32_t y = 0; y < height; ++y) {
        const auto* row = data.data() + y * pitch;
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t pixel;
            if (mono) {
                const unsigned bit = 0x80u >> (x % 8);
                const bool keep = (row[x / 8] & bit) != 0;
                const bool invert = (row[height * pitch + x / 8] & bit) != 0;
                pixel = (keep ? 0xff000000u : 0) | (invert ? 0xffffffu : 0);
            } else {
                const auto* p = row + 4 * x; // BGRA
                if (kind == Kind::masked && p[3] != 0 && p[3] != 255) return false;
                pixel = uint32_t(p[2]) | (uint32_t(p[1]) << 8) |
                        (uint32_t(p[0]) << 16) | (uint32_t(p[3]) << 24);
            }
            out.pixels[y * width + x] = pixel;
        }
    }
    out.width = width;
    out.height = height;
    out.masked = kind != Kind::color;
    return true;
}

// Position is already the upper-left pixel relative to this output. DXGI
// accounts for the hotspot. The shader clips a partially visible shape.
struct Layer {
    int32_t left{}, top{};
    bool draw{};

    // Return true even on hide or a failed shape change if an old pointer
    // needs erasing. Don't request another copy of the desktop just to move it.
    bool update(bool visible, int32_t x, int32_t y, bool shapeChanged,
                uint32_t width, uint32_t height, uint32_t screenW, uint32_t screenH) noexcept
    {
        const bool next = visible && width && height && x < int64_t(screenW) &&
            y < int64_t(screenH) && int64_t(x) + width > 0 && int64_t(y) + height > 0;
        const bool redraw = next != draw || (next && (shapeChanged || x != left || y != top));
        draw = next;
        left = x;
        top = y;
        return redraw;
    }
};

} // namespace fr::cursor
