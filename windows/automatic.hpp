#pragma once

#include "geometry.hpp"
#include <memory>
#include <stdexcept>
#include <vector>

namespace automatic {
enum class Result { Pending, Picture, Blocked, Reconfigure };

// AC-022/023. The driver object owns its GPU queue. Destroy both it and
// the CPU image on a change, even if the new source never produces pixels.
template<class Driver>
struct Video {
    std::unique_ptr<Driver> driver;
    const uint32_t width, height;
    const bool hdr, packed;
    Target opened{};
    Retry retry{};
    uint64_t started=0;
    std::vector<uint8_t> image;

    Video(std::unique_ptr<Driver> initial,bool use420)
        : driver(std::move(initial)), width(driver->width()), height(driver->height()),
          hdr(driver->hdr()), packed(use420) {}

    void discard() {
        driver.reset();
        image.clear();
        started=0;
    }

    // select() returns false if even the current scene cannot safely be sent.
    // Recheck after opening, GPU readback and any audio/network work.
    template<class Select>
    bool matches(Selector& selector,Select& select) {
        if (select() && opened==selector.target) return true;
        discard();
        return false;
    }

    template<class Select>
    Result poll(Selector& selector,Select& select,uint64_t ns,bool check_mode) {
        if (!select()) {
            discard();
            return selector.target && !selector.leave_at ? Result::Blocked : Result::Pending;
        }
        const Target wanted=selector.target;
        if (opened!=wanted) {
            discard();
            opened=wanted;
            retry={};
        }
        if (retry.waiting(wanted,ns)) return Result::Blocked;
        try {
            if (!driver) {
                if (wanted) driver=std::make_unique<Driver>(reinterpret_cast<void*>(wanted.handle));
                else driver=std::make_unique<Driver>();
            }
            if (!started) {
                if (driver->hdr()!=hdr || (!wanted &&
                    (driver->width()!=width || driver->height()!=height)))
                    return Result::Reconfigure;
                if (driver->width()!=width || driver->height()!=height)
                    throw std::runtime_error("Fullscreen capture dimensions changed.");
                driver->set_packed420(packed);
                started=ns;
                if (!matches(selector,select)) return Result::Pending;
            } else if (check_mode && !driver->source_current()) {
                throw std::runtime_error("Capture source changed.");
            }
            driver->next(image);
            if (image.empty() && ns-started>=3'000'000'000ULL)
                throw std::runtime_error("Waiting for the first frame.");
        } catch (const std::runtime_error&) {
            discard();
            if (!wanted) throw;
            retry.pause(wanted,ns);
            return Result::Blocked;
        }
        return image.empty() ? Result::Pending : Result::Picture;
    }
};
} // namespace automatic
