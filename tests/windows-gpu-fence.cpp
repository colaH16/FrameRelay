// Build 28. Drives the production fence observer and the sampled GPU queries on
// the software device. Exit code 77 means that this system cannot run the test.
#include "../windows/gpu_fence.hpp"
#include "../windows/gpu_profile.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"failure at %d: %s\n",__LINE__,#x); std::exit(1); } } while(false)
using namespace fr::perf;
using Microsoft::WRL::ComPtr;

namespace {
constexpr int skipped=77;
constexpr UINT bytes=4*1024*1024;

struct Gpu {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Buffer> source, target;
    bool create() {
        const D3D_FEATURE_LEVEL level=D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,&level,1,D3D11_SDK_VERSION,
                                     device.GetAddressOf(),nullptr,context.GetAddressOf())))
            return false;
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth=bytes;
        desc.Usage=D3D11_USAGE_DEFAULT;
        desc.BindFlags=D3D11_BIND_VERTEX_BUFFER;
        CHECK(SUCCEEDED(device->CreateBuffer(&desc,nullptr,source.GetAddressOf())));
        desc.Usage=D3D11_USAGE_STAGING;
        desc.BindFlags=0;
        desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        CHECK(SUCCEEDED(device->CreateBuffer(&desc,nullptr,target.GetAddressOf())));
        return true;
    }
    void copy() { context->CopyResource(target.Get(),source.Get()); }
};

// Same order as Capture::submit.
GpuSubmission submit(Gpu& gpu,FenceObserver& fence,uint64_t id) {
    GpuSubmission s;
    s.job.id=id;
    gpu.copy();
    fence.signal(s);
    gpu.context->Flush();
    fence.watch(s);
    CHECK((s.signal==absent)==(s.fence_state==cell(FenceState::overflow)));
    return s;
}

// A lease can be busy while an earlier observer retires. Null after a bounded
// time means that slow retirements used up the slots, which is allowed.
std::unique_ptr<FenceObserver> open_when_free(Gpu& gpu) {
    const auto until=GetTickCount64()+8'000;
    for (;;) {
        FenceState state{};
        HRESULT hr=S_OK;
        auto fence=FenceObserver::open(gpu.device.Get(),gpu.context.Get(),state,hr);
        if (fence) {
            CHECK(state==FenceState::ready && SUCCEEDED(hr));
            return fence;
        }
        CHECK(state==FenceState::capacity && FAILED(hr));
        if (GetTickCount64()>=until) return nullptr;
        Sleep(1);
    }
}

// First in the process, so all slots are free.
bool exhaustion(Gpu& gpu) {
    std::vector<std::unique_ptr<FenceObserver>> held;
    for (;;) {
        FenceState state{};
        HRESULT hr=S_OK;
        auto fence=FenceObserver::open(gpu.device.Get(),gpu.context.Get(),state,hr);
        if (fence) {
            held.push_back(std::move(fence));
            CHECK(held.size()<=FenceBank::capacity && FenceObserver::leased()==held.size());
            continue;
        }
        CHECK(FAILED(hr));
        if (held.empty()) {
            CHECK(state==FenceState::unsupported || state==FenceState::setup_failed);
            std::printf("No fence on this device: state %d, hr 0x%08lX\n",static_cast<int>(state),
                        static_cast<unsigned long>(hr));
            return false;
        }
        CHECK(state==FenceState::capacity && held.size()==FenceBank::capacity);
        break;
    }
    held.clear();
    // Nothing was requested, so every slot becomes usable again.
    CHECK(open_when_free(gpu) && !FenceObserver::quarantined());
    return true;
}

void observer(Gpu& gpu) {
    auto fence=open_when_free(gpu);
    CHECK(fence);

    std::map<uint64_t,Cell> open; // Job to the time before its Signal.
    uint64_t last=0;
    auto note=[&](const FenceNote& n) {
        const auto found=open.find(n.job.id);
        CHECK(found!=open.end() && n.job.id>last && n.result==FenceResult::observed);
        CHECK(cell(n.observed)>=found->second && n.batch>=1);
        last=n.job.id;
        open.erase(found);
    };
    uint64_t overflow=0;
    for (uint64_t id=1;id<=300;++id) {
        fence->harvest(note);
        const auto s=submit(gpu,*fence,id);
        if (s.fence_state==cell(FenceState::ready)) open.emplace(id,s.signal);
        else { CHECK(s.fence_state==cell(FenceState::overflow)); ++overflow; }
        if (id%7==0) Sleep(1);
    }
    // No further submission. Every completion must still arrive by itself.
    const auto until=GetTickCount64()+20'000;
    while (!open.empty() && GetTickCount64()<until) {
        Sleep(1);
        fence->harvest(note);
    }
    CHECK(open.empty());
    const auto totals=fence->close(note);
    CHECK(!totals.outstanding && !totals.failures && totals.overflow==overflow);
}

// Close with work in flight, then drop the capture's references at once.
void teardown() {
    for (int round=0;round<20;++round) {
        Gpu gpu;
        CHECK(gpu.create());
        auto fence=open_when_free(gpu);
        // In this order, a slot changing to quarantined is not counted twice.
        const auto blocked=FenceObserver::quarantined();
        CHECK(blocked+FenceObserver::leased()<=FenceBank::capacity);
        if (!fence) {
            std::printf("No free slot after %d rounds\n",round);
            break;
        }
        uint64_t expected=0, notes=0;
        auto note=[&](const FenceNote& n) {
            CHECK(n.job.id==++notes);
            CHECK(n.result==FenceResult::observed || n.result==FenceResult::unobserved);
        };
        for (uint64_t id=1;id<=8;++id) {
            CHECK(submit(gpu,*fence,id).fence_state==cell(FenceState::ready));
            ++expected;
        }
        // Some captures end without an explicit close.
        if (round%4!=3) {
            fence->close(note);
            CHECK(notes==expected);
        }
        fence.reset();
    }
    // Every observer ends on its own, by release or by quarantine.
    const auto until=GetTickCount64()+15'000;
    while (FenceObserver::leased() && GetTickCount64()<until) Sleep(1);
    CHECK(!FenceObserver::leased());
    std::printf("Quarantined slots: %zu\n",FenceObserver::quarantined());
}

// Each sampled job gets exactly one reading, whatever the timestamps say.
void samples(Gpu& gpu) {
    GpuProfile profile;
    Bucket stats{};
    std::map<uint64_t,int> readings;
    std::vector<uint64_t> sampled;
    auto report=[&](const GpuReading& r) { ++readings[r.job.id]; };
    profile.poll(gpu.device.Get(),gpu.context.Get(),stats,report);
    for (uint64_t id=1;id<=60;++id) {
        profile.poll(gpu.device.Get(),gpu.context.Get(),stats,report);
        const auto state=profile.begin_copy(gpu.context.Get(),stats,true);
        // The cadence is unchanged: every sixth copy is due.
        CHECK((state==SampleState::not_due)==((id-1)%6!=0));
        profile.stamp(gpu.context.Get(),1);
        profile.stamp(gpu.context.Get(),2);
        gpu.copy();
        for (std::size_t i=3;i<6;++i) profile.stamp(gpu.context.Get(),i);
        profile.finish(gpu.context.Get(),true,{id});
        gpu.context->Flush();
        if (state==SampleState::sampled) sampled.push_back(id);
        Sleep(1);
    }
    profile.close(report);
    CHECK(readings.size()==sampled.size());
    for (auto id:sampled) CHECK(readings[id]==1);
    std::printf("GPU samples: %zu\n",sampled.size());
}
} // namespace

int main() {
    CHECK(GpuProfile::check_timing());
    Gpu gpu;
    if (!gpu.create()) {
        std::puts("No software device");
        return skipped;
    }
    samples(gpu);
    if (!exhaustion(gpu)) return skipped;
    observer(gpu);
    teardown();
    std::puts("GPU fence checks passed");
}
