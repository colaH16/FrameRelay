#pragma once

#include "../third_party/lz4/lz4.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <vector>
#include <string_view>

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#define FR41_SSE2 1
#else
#define FR41_SSE2 0
#endif

namespace fr41 {

enum class Mode {
    Generate, Raw, Exact, Verify, Hevc422, Hevc420,
    Hevc420_8,                // AC-162. 8-bit PQ, integrated Intel GPU only.
    Vpl422, Vpl420, Vpl420_8  // AC-169. Recognized, but refused before any GPU work.
};

constexpr bool is_hevc(Mode mode) noexcept {
    return mode == Mode::Hevc422 || mode == Mode::Hevc420 || mode == Mode::Hevc420_8;
}
constexpr bool is_query(Mode mode) noexcept {
    return mode == Mode::Vpl422 || mode == Mode::Vpl420 || mode == Mode::Vpl420_8;
}
constexpr bool is_8bit(Mode mode) noexcept {
    return mode == Mode::Hevc420_8 || mode == Mode::Vpl420_8;
}
// These modes exist for PQ only. There is no SDR variant to fall back to.
constexpr bool is_hdr_only(Mode mode) noexcept { return is_8bit(mode) || is_query(mode); }

struct Options {
    Mode mode;
    bool hdr;
    unsigned seconds;
    unsigned adapter;
    int candidate = -1; // AC-165. No index preserves the original selection.
    bool pixels = false; // AC-166. Separate untimed in-memory sample.
};

struct Row {
    unsigned index;
    unsigned scene;
    unsigned bytes;
    bool key;
    long long due_us;
    long long begin_us;
    long long done_us;
};

namespace detail {

// One contiguous v210 frame.
inline constexpr std::size_t FrameBytes = 6'144'000;
inline constexpr unsigned FrameCount = 10'800;
inline constexpr unsigned KeyInterval = 60;
inline constexpr std::size_t PayloadCapacity =
    static_cast<std::size_t>(LZ4_COMPRESSBOUND(6'144'000));

using Buffer = std::unique_ptr<char[]>;

// Allocates once; the contents are deliberately left uninitialized.
inline bool ensureBuffer(Buffer& buffer, std::size_t bytes) noexcept {
    if (!buffer) buffer.reset(new (std::nothrow) char[bytes]);
    return static_cast<bool>(buffer);
}

// delta = raw ^ previous, then previous = raw. Each raw byte is read once.
// No pointer needs any particular alignment; the buffers must not overlap.
inline void xorAndStore(const char* raw, char* previous, char* delta,
                        std::size_t bytes) noexcept {
    std::size_t i = 0;
#if FR41_SSE2
    for (; bytes - i >= 16; i += 16) {
        const __m128i now = _mm_loadu_si128(reinterpret_cast<const __m128i*>(raw + i));
        const __m128i before =
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(previous + i));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(delta + i), _mm_xor_si128(now, before));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(previous + i), now);
    }
#endif
    for (; bytes - i >= 8; i += 8) {
        std::uint64_t now;
        std::uint64_t before;
        std::memcpy(&now, raw + i, 8);
        std::memcpy(&before, previous + i, 8);
        before ^= now;
        std::memcpy(delta + i, &before, 8);
        std::memcpy(previous + i, &now, 8);
    }
    for (; i < bytes; ++i) {
        const char now = raw[i];
        delta[i] = static_cast<char>(now ^ previous[i]);
        previous[i] = now;
    }
}

// target ^= delta, with the same alignment and overlap rules.
inline void xorInto(char* target, const char* delta, std::size_t bytes) noexcept {
    std::size_t i = 0;
#if FR41_SSE2
    for (; bytes - i >= 16; i += 16) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(target + i));
        const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(delta + i));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(target + i), _mm_xor_si128(a, b));
    }
#endif
    for (; bytes - i >= 8; i += 8) {
        std::uint64_t a;
        std::uint64_t b;
        std::memcpy(&a, target + i, 8);
        std::memcpy(&b, delta + i, 8);
        a ^= b;
        std::memcpy(target + i, &a, 8);
    }
    for (; i < bytes; ++i) target[i] = static_cast<char>(target[i] ^ delta[i]);
}

// Rebuilds frames from payloads alone. The prior frame is always the decoder's
// own reconstruction, so an encoder reference error cannot be masked.
class ExactDecoder {
public:
    bool allocate() noexcept {
        return ensureBuffer(frame_, FrameBytes) && ensureBuffer(delta_, FrameBytes);
    }

    // True when a delta payload for this index has a usable prior frame.
    bool acceptsDelta(unsigned index) const noexcept {
        return valid_ && index < FrameCount && index % KeyInterval != 0 &&
               index == last_ + 1;
    }

    // Any failure discards the reference, so only a key frame can recover.
    bool decode(const void* payload, std::size_t bytes, unsigned index, bool key) noexcept {
        const bool usable = index < FrameCount && (key || acceptsDelta(index));
        valid_ = false;
        if (!usable || !payload || bytes == 0 || bytes > PayloadCapacity || !allocate())
            return false;

        char* output = key ? frame_.get() : delta_.get();
        const int decoded =
            LZ4_decompress_safe(static_cast<const char*>(payload), output,
                                static_cast<int>(bytes), static_cast<int>(FrameBytes));
        if (decoded != static_cast<int>(FrameBytes)) return false;

        if (!key) xorInto(frame_.get(), delta_.get(), FrameBytes);
        last_ = index;
        valid_ = true;
        return true;
    }

    // Compares every byte of the last decoded frame.
    bool matches(const void* raw) const noexcept {
        return valid_ && raw && std::memcmp(frame_.get(), raw, FrameBytes) == 0;
    }

    void reset() noexcept { valid_ = false; }

private:
    Buffer frame_;
    Buffer delta_;
    unsigned last_ = 0;
    bool valid_ = false;
};

} // namespace detail

// Lossless v210 codec: LZ4 over an XOR delta, with an independent key frame at
// every 60th index. A key is also emitted whenever the prior frame is unusable:
// first use, an index discontinuity, a previous failure, or verification being
// enabled part way through a sequence.
//
// `raw` must hold 6,144,000 readable bytes that stay unchanged during the call.
// Buffers are allocated on first use (about 18 MiB, or 30 MiB with verification)
// and reused. An instance must not be used from two threads at once.
class ExactCodec {
public:
    // On failure returns false with compressedBytes = 0 and key = false.
    bool process(const void* raw, unsigned index, bool verify, unsigned& compressedBytes,
                 bool& key) {
        compressedBytes = 0;
        key = false;
        if (!raw || index >= detail::FrameCount) return false;

        const bool continuous = valid_ && index == last_ + 1;
        valid_ = false;
        if (!detail::ensureBuffer(previous_, detail::FrameBytes) ||
            !detail::ensureBuffer(delta_, detail::FrameBytes) ||
            !detail::ensureBuffer(payload_, detail::PayloadCapacity) ||
            (verify && !decoder_.allocate()))
            return false;

        const bool isKey = index % detail::KeyInterval == 0 || !continuous ||
                           (verify && !decoder_.acceptsDelta(index));
        const char* source = previous_.get();
        if (isKey) {
            std::memcpy(previous_.get(), raw, detail::FrameBytes);
        } else {
            detail::xorAndStore(static_cast<const char*>(raw), previous_.get(), delta_.get(),
                                detail::FrameBytes);
            source = delta_.get();
        }

        const int written = LZ4_compress_default(source, payload_.get(),
                                                 static_cast<int>(detail::FrameBytes),
                                                 static_cast<int>(detail::PayloadCapacity));
        if (written <= 0) return false;

        if (verify) {
            if (!decoder_.decode(payload_.get(), static_cast<std::size_t>(written), index,
                                 isKey))
                return false;
            if (!decoder_.matches(raw)) {
                decoder_.reset();
                return false;
            }
        }

        last_ = index;
        valid_ = true;
        compressedBytes = static_cast<unsigned>(written);
        key = isKey;
        return true;
    }

private:
    detail::Buffer previous_;
    detail::Buffer delta_;
    detail::Buffer payload_;
    detail::ExactDecoder decoder_;
    unsigned last_ = 0;
    bool valid_ = false;
};

bool report(const Options&, const char* status, const std::vector<Row>& rows,
            double cpu_seconds, unsigned vendor, unsigned deviceId, std::string_view sample = {});

} // namespace fr41

#undef FR41_SSE2
