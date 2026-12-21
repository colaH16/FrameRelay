#pragma once

#include "profile.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace fr::perf {

// One instance per capture device, used only on its immediate-context thread.
// Results belong to the bucket in which they become readable. Destroying the
// driver drops outstanding results rather than carrying them to a new source.
class GpuProfile {
    using Query = Microsoft::WRL::ComPtr<ID3D11Query>;
    using Times = std::array<UINT64, 6>;
    struct Slot {
        Query disjoint;
        std::array<Query, 6> stamps;
        bool pending = false;
    };
    std::array<Slot, 4> slots{};
    Slot* recording = nullptr;
    unsigned int until_sample = 0;
    bool initialized = false;
    bool unavailable = false;

    static bool create(ID3D11Device* device, D3D11_QUERY type, Query& query) noexcept
    {
        const D3D11_QUERY_DESC desc{type, 0};
        return device->CreateQuery(&desc, query.GetAddressOf()) == S_OK && query.Get();
    }

    bool initialize(ID3D11Device* device) noexcept
    {
        for (auto& slot : slots) {
            if (!create(device, D3D11_QUERY_TIMESTAMP_DISJOINT, slot.disjoint)) return false;
            for (auto& stamp : slot.stamps)
                if (!create(device, D3D11_QUERY_TIMESTAMP, stamp)) return false;
        }
        return true;
    }

    static bool decode(const D3D11_QUERY_DATA_TIMESTAMP_DISJOINT& info,
                       const Times& ticks, std::array<uint64_t, 3>& ns) noexcept
    {
        if (info.Disjoint || !info.Frequency) return false;
        for (std::size_t i = 1; i < ticks.size(); ++i)
            if (ticks[i] < ticks[i - 1]) return false;
        for (std::size_t i = 0; i < ns.size(); ++i) {
            const double delta = static_cast<double>(ticks[2*i+1] - ticks[2*i]) * 1e9 /
                                 static_cast<double>(info.Frequency);
            // Reject corrupt timestamps before converting to integer nanoseconds.
            if (delta >= 0x1p64) return false;
            ns[i] = static_cast<uint64_t>(delta + 0.5);
        }
        return true;
    }

    static HRESULT read(ID3D11DeviceContext* context, Slot& slot, Bucket& stats) noexcept
    {
        constexpr UINT flags = D3D11_ASYNC_GETDATA_DONOTFLUSH;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT info{};
        HRESULT hr = context->GetData(slot.disjoint.Get(), &info, sizeof(info), flags);
        if (hr != S_OK) return hr;
        Times ticks{};
        for (std::size_t i = 0; i < ticks.size(); ++i) {
            hr = context->GetData(slot.stamps[i].Get(), &ticks[i], sizeof(UINT64), flags);
            if (hr != S_OK) return hr;
        }
        std::array<uint64_t, 3> ns{};
        if (decode(info, ticks, ns)) {
            stats.gpu_copy.add(ns[0]);
            stats.gpu_pack.add(ns[1]);
            stats.gpu_readback.add(ns[2]);
        } else {
            ++stats.gpu_invalid;
        }
        return S_OK;
    }

public:
    void poll(ID3D11Device* device, ID3D11DeviceContext* context, Bucket& stats) noexcept
    {
        if (unavailable) return;
        if (!initialized) {
            initialized = initialize(device);
            if (!initialized) {
                unavailable = true;
                ++stats.gpu_invalid;
            }
            return;
        }
        for (auto& slot : slots) {
            if (!slot.pending) continue;
            const HRESULT hr = read(context, slot, stats);
            if (hr == S_FALSE) continue; // No spin, no flush, no reuse until ready.
            slot.pending = false;
            if (hr != S_OK) {
                ++stats.gpu_invalid;
                unavailable = true;
                return;
            }
        }
    }

    // WGC can copy while staging is full. Never leave a query open across
    // ticks or match that copy with a later submission of a different frame.
    void begin_copy(ID3D11DeviceContext* context, Bucket& stats, bool can_submit) noexcept
    {
        if (until_sample) {
            --until_sample;
            return;
        }
        until_sample = 5;
        if (can_submit && initialized && !unavailable) {
            for (auto& slot : slots) {
                if (slot.pending) continue;
                recording = &slot;
                context->Begin(slot.disjoint.Get());
                stamp(context, 0);
                return;
            }
        }
        ++stats.gpu_skipped;
    }

    void stamp(ID3D11DeviceContext* context, std::size_t index) noexcept
    {
        if (recording) context->End(recording->stamps[index].Get());
    }

    void finish(ID3D11DeviceContext* context, bool submitted) noexcept
    {
        if (!recording) return;
        context->End(recording->disjoint.Get());
        recording->pending = submitted;
        recording = nullptr;
    }

    // Exercise validation in the existing hardware-independent shader test.
    static bool check_timing() noexcept
    {
        std::array<uint64_t, 3> ns{};
        Times ticks{5, 6, 10, 12, 18, 21};
        if (!decode({1'000'000, FALSE}, ticks, ns) ||
            ns != std::array<uint64_t, 3>{1000, 2000, 3000} ||
            decode({1'000'000, TRUE}, ticks, ns) || decode({0, FALSE}, ticks, ns))
            return false;
        ticks[3] = 9;
        return !decode({1'000'000, FALSE}, ticks, ns);
    }
};
} // namespace fr::perf
