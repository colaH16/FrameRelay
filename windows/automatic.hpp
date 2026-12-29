#pragma once

#include "capture_error.hpp"
#include "geometry.hpp"
#include "readback_retry.hpp"
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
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
    // AC-028. Why the current app target is blocked; empty otherwise.
    // Only fixed stage names and CaptureError::diagnostic() appear here,
    // never an arbitrary what() string.
    std::string reason;
    // AC-028. Failure recorded for retry.failed, restored while the retry
    // timer holds that same target. Cleared whenever the target changes.
    std::string failure;

    Video(std::unique_ptr<Driver> initial,bool use420)
        : driver(std::move(initial)), width(driver->width()), height(driver->height()),
          hdr(driver->hdr()), packed(use420) {}

    void discard() {
        driver.reset();
        image.clear();
        started=0;
    }

    // A setting change for the inactive source is deferred to its next open.
    // Drop both CPU and GPU images before any more work on the active source.
    bool discard_cursor_change(bool desktop_changed,bool app_changed) {
        if (!driver || !(opened ? app_changed : desktop_changed)) return false;
        discard();
        return true;
    }

    // Drops every captured pixel and holds this app target for the retry pause.
    void block(const char* stage,const std::exception& error,Target wanted,uint64_t ns) {
        discard();
        failure=stage;
        if (const auto* capture=dynamic_cast<const CaptureError*>(&error))
            failure+=" - "+capture->diagnostic();
        reason=failure;
        retry.pause(wanted,ns);
    }

    // AC-080. Delayed mode only, directly before retry_readback(). Waits at most
    // once and never touches the driver's queue.
    template<class Clock,class Stopped,class Wait>
    fr::readback::Delay delay_readback(uint64_t due,Clock read_clock,Stopped stopped,Wait wait,
                                       bool longer=false) const {
        if (!opened || !driver || image.empty()) return {};
        return fr::readback::delay(driver->readback_pass(),due,read_clock,stopped,wait,longer);
    }

    // AC-073. Call at most once after poll() returned Picture, then recheck
    // matches(). Only an app source with an image to repeat can qualify.
    // On error the caller must treat the tick as Blocked.
    template<class Clock>
    fr::readback::Outcome retry_readback(uint64_t due,uint64_t ns,Clock read_clock) {
        using fr::readback::Outcome;
        if (!opened || !driver || image.empty()) return Outcome::unavailable;
        const auto& pass=driver->readback_pass();
        if (!pass.missed()) return Outcome::fresh;
        if (!pass.prior()) return Outcome::no_prior;
        if (!fr::readback::has_slack(read_clock(),due)) return Outcome::deadline;
        return read_again(ns,[&] { return driver->retry_readback(image); });
    }

    // Build 33. Paired mode only, directly after retry_readback(). pass is the
    // driver's state before that retry. The same rules apply to an error.
    template<class Clock,class Stopped>
    fr::readback::Second second_readback(const fr::readback::Pass& pass,const fr::readback::Delay& pause,
                                         fr::readback::Outcome first,uint64_t due,uint64_t ns,
                                         Clock read_clock,Stopped stopped) {
        const bool ready=opened && driver && !image.empty() && driver->readback_pass().repeatable();
        return fr::readback::second_look(pass,pause,first,ready,due,read_clock,stopped,[&] {
            return read_again(ns,[&] { return driver->repeat_readback(image); });
        });
    }

    template<class Read>
    fr::readback::Outcome read_again(uint64_t ns,Read read) {
        using fr::readback::Outcome;
        try {
            return read() ? Outcome::success : Outcome::busy;
        } catch (const std::exception& error) {
            block("frame",error,opened,ns);
            return Outcome::error;
        }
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
        return poll(selector,select,ns,check_mode,[](Driver&,bool) {});
    }

    // Configure each newly selected driver before its first frame, including
    // the initial display, app/display transitions and retries after a block.
    template<class Select, class Setup>
    Result poll(Selector& selector,Select& select,uint64_t ns,bool check_mode,Setup setup) {
        if (!select()) {
            discard();
            if (selector.target && !selector.leave_at) {
                // AC-028. The current target could not be verified.
                reason="target lookup";
                return Result::Blocked;
            }
            reason.clear();
            return Result::Pending;
        }
        const Target wanted=selector.target;
        if (opened!=wanted) {
            discard();
            opened=wanted;
            retry={};
            failure.clear();
        }
        if (retry.waiting(wanted,ns)) {
            // AC-028. failure belongs to retry.failed, which equals wanted here.
            if (reason!=failure) reason=failure;
            return Result::Blocked;
        }
        const char* stage="open";
        try {
            if (!driver) {
                if (wanted) driver=std::make_unique<Driver>(reinterpret_cast<void*>(wanted.handle));
                else driver=std::make_unique<Driver>();
            }
            if (!started) {
                stage="setup";
                if (driver->hdr()!=hdr || (!wanted &&
                    (driver->width()!=width || driver->height()!=height))) {
                    reason.clear();
                    return Result::Reconfigure;
                }
                if (driver->width()!=width || driver->height()!=height)
                    throw CaptureError("Item size",driver->width(),driver->height(),width,height);
                setup(*driver,bool(wanted));
                driver->set_packed420(packed);
                started=ns;
                if (!matches(selector,select)) {
                    reason.clear();
                    return Result::Pending;
                }
            } else if (check_mode) {
                stage="source check";
                if (!driver->source_current())
                    throw std::runtime_error("Capture source changed.");
            }
            stage=image.empty() ? "first frame" : "frame";
            driver->next(image);
            if (image.empty() && ns-started>=3'000'000'000ULL) {
                stage="first frame timeout (3s)";
                throw std::runtime_error("Waiting for the first frame.");
            }
        } catch (const std::exception& error) {
            if (!wanted) {
                discard();
                reason.clear();
                throw;
            }
            block(stage,error,wanted,ns);
            return Result::Blocked;
        }
        // AC-028. clear() on an empty string does not allocate.
        reason.clear();
        return image.empty() ? Result::Pending : Result::Picture;
    }
    std::string notice() const {
        return "App capture paused - "+reason+". Retrying.";
    }
};
} // namespace automatic
