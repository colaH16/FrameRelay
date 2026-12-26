#pragma once
// Build 28. Fence arm of the GPU trace. Windows only and optional at run time.
#include "gpu_trace.hpp"
#include "qpc.hpp"

#include <d3d11_4.h>
#include <process.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace fr::perf {

// One fence and one observer thread per capture, at most FenceBank::capacity
// in the process including those still retiring. The observer never uses a
// device context and the capture thread never waits for it.
//
// Each lease has a persistent auto-reset completion event that is never closed
// or handed to anyone else while the lease is held. A late notification of an
// earlier capture can only cause a spurious wake: completion is always decided
// by the value of this capture's own fence.
//
// After stop the observer keeps the fence, and through it the device, until
// all requested notifications are due, for at most linger_ms. Then it releases
// the device in any case. If a notification could still be pending, the slot
// stays quarantined until the process exits.
class FenceObserver {
    template<class T> using ComPtr=Microsoft::WRL::ComPtr<T>;
    // Longer than the default GPU timeout, which then reports a lost device.
    static constexpr DWORD linger_ms=5000;

    // Entries belong to the holder of the lease. No destructor closes them.
    static inline FenceBank bank_;
    static inline std::array<HANDLE,FenceBank::capacity> events_{}, threads_{};

    struct Shared {
        FenceLease lease; // Destroyed last, after the fence and its device.
        ComPtr<ID3D11Fence> fence;
        HANDLE completed=nullptr; // Borrowed from the lease.
        HANDLE stop=CreateEventW(nullptr,TRUE,FALSE,nullptr);
        FenceRing ring;
        Shared()=default;
        Shared(const Shared&)=delete;
        Shared& operator=(const Shared&)=delete;
        ~Shared() { if (stop) CloseHandle(stop); }
    };
    std::shared_ptr<Shared> shared_;
    ComPtr<ID3D11DeviceContext4> context_;
    FenceLane lane_;

    FenceObserver(std::shared_ptr<Shared> state,ComPtr<ID3D11DeviceContext4> immediate) noexcept
        : shared_(std::move(state)), context_(std::move(immediate)), lane_(shared_->ring) {}

    // The previous thread of a free slot must have ended completely, so that
    // the number of threads is bounded as well. Does not wait.
    static bool vacant(std::size_t slot) noexcept {
        auto& thread=threads_[slot];
        if (!thread) return true;
        if (WaitForSingleObject(thread,0)!=WAIT_OBJECT_0) return false;
        CloseHandle(thread);
        thread=nullptr;
        return true;
    }

    static void run(Shared& s) noexcept {
        const HANDLE handles[]={s.completed,s.stop};
        for (;;) {
            const auto result=WaitForMultipleObjects(2,handles,FALSE,INFINITE);
            if (result!=WAIT_OBJECT_0 && result!=WAIT_OBJECT_0+1) {
                // The capture sees this at its next submission. It may still
                // request a notification until then.
                s.lease.quarantine();
                s.ring.fail();
                return;
            }
            const auto value=s.fence->GetCompletedValue();
            s.ring.observe(value,qpc_ns());
            if (result==WAIT_OBJECT_0+1) break;
        }
        const auto until=GetTickCount64()+linger_ms;
        const bool settled=retire_fence(s.ring,[&] { return s.fence->GetCompletedValue(); },[&] {
            const auto now=GetTickCount64();
            return now<until &&
                WaitForSingleObject(s.completed,static_cast<DWORD>(until-now))==WAIT_OBJECT_0;
        });
        s.fence.Reset();
        if (!settled) s.lease.quarantine();
    }
    static unsigned __stdcall entry(void* argument) noexcept {
        const std::unique_ptr<std::shared_ptr<Shared>> state(static_cast<std::shared_ptr<Shared>*>(argument));
        run(**state);
        return 0;
    }
public:
    FenceObserver(const FenceObserver&)=delete;
    FenceObserver& operator=(const FenceObserver&)=delete;
    ~FenceObserver() { SetEvent(shared_->stop); }

    // Null if unavailable. state and hr then say why. Every early return gives
    // the lease back, because no notification was requested yet.
    static std::unique_ptr<FenceObserver> open(ID3D11Device* device,ID3D11DeviceContext* immediate,
                                               FenceState& state,HRESULT& hr) noexcept {
        state=FenceState::unsupported;
        ComPtr<ID3D11Device5> device5;
        ComPtr<ID3D11DeviceContext4> context4;
        hr=device->QueryInterface(IID_PPV_ARGS(device5.GetAddressOf()));
        if (SUCCEEDED(hr)) hr=immediate->QueryInterface(IID_PPV_ARGS(context4.GetAddressOf()));
        if (FAILED(hr)) return nullptr;

        state=FenceState::capacity;
        hr=HRESULT_FROM_WIN32(ERROR_BUSY);
        FenceLease lease(bank_,vacant);
        if (!lease) return nullptr;
        const auto slot=lease.slot();

        state=FenceState::setup_failed;
        hr=E_OUTOFMEMORY; // Also for the allocations below.
        try {
            if (!events_[slot]) events_[slot]=CreateEventW(nullptr,FALSE,FALSE,nullptr);
            if (!events_[slot]) return nullptr;
            auto created=std::make_shared<Shared>();
            created->lease=std::move(lease);
            created->completed=events_[slot];
            if (!created->stop) return nullptr;
            const auto made=device5->CreateFence(0,D3D11_FENCE_FLAG_NONE,
                                                 IID_PPV_ARGS(created->fence.GetAddressOf()));
            if (FAILED(made)) { hr=made; return nullptr; }
            auto argument=std::make_unique<std::shared_ptr<Shared>>(created);
            std::unique_ptr<FenceObserver> result(new FenceObserver(created,std::move(context4)));
            // This thread also holds the state, so the slot cannot be leased
            // again before its thread handle is stored.
            const auto thread=_beginthreadex(nullptr,0,entry,argument.get(),0,nullptr);
            if (!thread) return nullptr;
            argument.release(); // Now owned by the observer thread.
            threads_[slot]=reinterpret_cast<HANDLE>(thread);
            state=FenceState::ready;
            hr=S_OK;
            return result;
        } catch (...) { return nullptr; }
    }

    // Capture thread. signal() goes directly before the existing Flush and
    // watch() after it. Neither waits, flushes or maps. The time is taken only
    // if Signal is really called.
    void signal(GpuSubmission& s) noexcept {
        lane_.signal(s,[&](uint64_t value) {
            s.signal=cell(qpc_ns());
            return context_->Signal(shared_->fence.Get(),value);
        });
    }
    void watch(GpuSubmission& s) noexcept {
        lane_.watch(s,[&](uint64_t value) {
            return shared_->fence->SetEventOnCompletion(value,shared_->completed);
        });
    }
    template<class Emit> void harvest(Emit emit) noexcept { lane_.harvest(emit); }
    // Reports every open job once and stops the observer. Does not wait. Do not
    // submit afterwards.
    template<class Emit> FenceTotals close(Emit emit) noexcept {
        auto totals=lane_.close(emit);
        totals.abandoned=quarantined();
        SetEvent(shared_->stop);
        return totals;
    }
    // For the whole process. Together never more than FenceBank::capacity.
    static std::size_t leased() noexcept { return bank_.leased(); }
    static std::size_t quarantined() noexcept { return bank_.quarantined(); }
};
} // namespace fr::perf
