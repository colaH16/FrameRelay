#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <type_traits>

namespace fr::rx {

inline constexpr std::size_t kMaxMediaBytes = 960'000'000;

// Counts the requested payload bytes of every live MediaBuffer allocation, across
// all sources in the plugin. Allocator overhead, the MediaBuffer objects themselves,
// and memory owned by the OS, codecs or the host are not counted.
inline std::atomic<std::size_t> g_media_bytes{0};

inline std::size_t media_bytes() noexcept {
    return g_media_bytes.load(std::memory_order_relaxed);
}

// A single instance is not thread-safe; separate instances may be used concurrently.
template <class T>
class MediaBuffer {
    static_assert(std::is_same_v<T, std::uint8_t> || std::is_same_v<T, std::uint16_t>,
                  "MediaBuffer supports only uint8_t and uint16_t");

public:
    MediaBuffer() noexcept = default;
    ~MediaBuffer() { clear(); }

    MediaBuffer(const MediaBuffer&) = delete;
    MediaBuffer& operator=(const MediaBuffer&) = delete;

    T* data() noexcept { return data_; }
    const T* data() const noexcept { return data_; }
    std::size_t size() const noexcept { return size_; }

    // Grow-only. Growth discards the contents and leaves new elements uninitialized.
    // Throws std::bad_alloc on failure, after which the buffer may be empty.
    void resize(std::size_t elements) {
        if (elements <= size_) return;
        if (elements > kMaxMediaBytes / sizeof(T)) throw std::bad_alloc();

        clear();
        const std::size_t bytes = elements * sizeof(T);
        if (!reserve(bytes)) throw std::bad_alloc();

        void* memory = std::malloc(bytes);
        if (!memory) {
            release(bytes);
            throw std::bad_alloc();
        }
        data_ = static_cast<T*>(memory);
        size_ = elements;
    }

    void clear() noexcept {
        if (!data_) return;
        // Free before releasing the reservation so the counter never understates usage.
        std::free(data_);
        release(size_ * sizeof(T));
        data_ = nullptr;
        size_ = 0;
    }

private:
    static bool reserve(std::size_t bytes) noexcept {
        std::size_t used = g_media_bytes.load(std::memory_order_relaxed);
        do {
            if (bytes > kMaxMediaBytes - used) return false;
        } while (!g_media_bytes.compare_exchange_weak(used, used + bytes,
                                                      std::memory_order_acq_rel,
                                                      std::memory_order_relaxed));
        return true;
    }

    static void release(std::size_t bytes) noexcept {
        g_media_bytes.fetch_sub(bytes, std::memory_order_acq_rel);
    }

    T* data_ = nullptr;
    std::size_t size_ = 0;
};

}  // namespace fr::rx
